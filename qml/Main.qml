pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
// Selected at startup by QQuickStyle; importing it here also lets windeployqt
// deploy the style.
import QtQuick.Controls.FluentWinUI3
import QtQuick.Layouts
import QtQuick.Dialogs as NativeDialogs
import QtCore

ApplicationWindow {
    id: root

    objectName: "appWindow"
    width: 1440
    height: 900
    minimumWidth: 1100
    minimumHeight: 700
    visible: true
    title: qsTr("FS Dedup Cleaner")
    color: FluentTheme.canvas
    font.family: FluentTheme.fontFamily

    // Context properties are supplied by the composition root and the QML UI test fixture.
    // qmllint disable unqualified
    readonly property var controller: appController
    readonly property var tray: trayController
    // qmllint enable unqualified

    readonly property bool canEditTrashMarks: controller.canEditTrashMarks
    readonly property real workspaceHandleSize: 8
    readonly property real minimumResultsWidth: 760
    readonly property real sidebarMaximumWidth:
        Math.max(250, Math.min(420, workspace.width
                              - root.minimumResultsWidth
                              - root.workspaceHandleSize))
    readonly property bool discoveringFiles: controller.scanning
                                               && controller.scanPhase === 1
    property bool databaseCandidateSelectionPending: false
    readonly property string databaseCandidatePathForUi:
        controller.candidateDatabasePath
    readonly property string databaseCandidateWarningForUi:
        controller.candidateDatabaseWarning

    Settings {
        id: workspaceLayoutSettings
        category: "WorkspaceLayoutV1"
        property real sidebarWidth: 300
        property real resultsTopRatio: 0.42
    }

    function clampSidebarWidth(value) {
        return Math.max(250, Math.min(root.sidebarMaximumWidth, value))
    }

    function clampResultsRatio(value) {
        return Math.max(0.24, Math.min(0.72, value))
    }

    function adjustSidebarWidth(delta) {
        const nextWidth = root.clampSidebarWidth(scopeSidebar.width + delta)
        scopeSidebar.SplitView.preferredWidth = nextWidth
        workspaceLayoutSettings.sidebarWidth = nextWidth
    }

    function resetSidebarWidth() {
        const defaultWidth = root.clampSidebarWidth(300)
        scopeSidebar.SplitView.preferredWidth = defaultWidth
        workspaceLayoutSettings.sidebarWidth = defaultWidth
    }

    function availableResultsSplitHeight() {
        return Math.max(1, resultsSplit.height - root.workspaceHandleSize)
    }

    function applyResultsRatio() {
        if (resultsSplit.height <= 0)
            return
        const available = root.availableResultsSplitHeight()
        const minimumTop = groupsPane.SplitView.minimumHeight
        const maximumTop = Math.max(minimumTop,
                                    available - selectedFilesPane.SplitView.minimumHeight)
        groupsPane.SplitView.preferredHeight =
            Math.max(minimumTop,
                     Math.min(maximumTop,
                              available * root.clampResultsRatio(
                                  workspaceLayoutSettings.resultsTopRatio)))
    }

    function saveResultsRatio() {
        if (resultsSplit.height <= 0)
            return
        workspaceLayoutSettings.resultsTopRatio =
            root.clampResultsRatio(groupsPane.height / root.availableResultsSplitHeight())
    }

    function adjustResultsSplit(delta) {
        const available = root.availableResultsSplitHeight()
        const minimumTop = groupsPane.SplitView.minimumHeight
        const maximumTop = Math.max(minimumTop,
                                    available - selectedFilesPane.SplitView.minimumHeight)
        const nextHeight =
            Math.max(minimumTop, Math.min(maximumTop, groupsPane.height + delta))
        groupsPane.SplitView.preferredHeight = nextHeight
        workspaceLayoutSettings.resultsTopRatio =
            root.clampResultsRatio(nextHeight / available)
    }

    function resetResultsSplit() {
        workspaceLayoutSettings.resultsTopRatio = 0.42
        root.applyResultsRatio()
    }

    function handleApplicationExitRequest() {
        if (controller.shutdownPhase !== 0) {
            // Keep an already-running controlled shutdown visible and
            // actionable when the user presses X/Alt+F4 again.
            controlledShutdownDialog.open()
            return
        }
        tray.restoreWindow()
        if (controller.closeGuardRequired) {
            applicationExitGuardDialog.open()
            return
        }
        controller.beginControlledShutdown()
    }

    function displayRollingSlotState(state, stateCode) {
        const labels = ["", qsTr("Reserving"), qsTr("Preparing"),
                        qsTr("Validating"), qsTr("Sealed"),
                        qsTr("Commit queued"), qsTr("Committing"),
                        qsTr("Committed"), qsTr("Returning"), qsTr("Aborted")]
        if (stateCode > 0 && stateCode < labels.length)
            return labels[stateCode]
        if (!state || state.length === 0)
            return ""
        return state.charAt(0).toUpperCase() + state.slice(1)
    }

    function controllerValue(name, fallback) {
        const value = controller[name]
        return value === undefined || value === null ? fallback : value
    }

    function focusScanCacheLocationReview() {
        settingsDialog.focusScanCacheLocationReview()
    }

    function requestReturnDatabaseToDefault() {
        root.databaseCandidateSelectionPending = true
        root.controller.returnDatabaseToDefault()
    }

    // Prefer authoritative snapshot-bound discovered/planned values; fall back
    // to the basic counters for a controller that does not expose them.
    readonly property bool hasExtendedScanProgress:
        controller["scanPlannedTotal"] !== undefined
        || controller["scanDiscoveredCandidates"] !== undefined
        || controller["scanChecked"] !== undefined
        || controller["scanEstimatedRemainingMs"] !== undefined
    readonly property real scanChecked: {
        const operationProcessed = Math.max(0, Number(controller.scanProcessed || 0) || 0)
        const displayChecked = Number(root.controllerValue("scanDisplayChecked", -1))
        if (isFinite(displayChecked) && displayChecked >= 0)
            return displayChecked
        const checked = Number(root.controllerValue("scanChecked", -1))
        return isFinite(checked) && checked >= 0 ? checked : operationProcessed
    }
    readonly property bool scanDisplayCheckedKnown: {
        if (controller["scanDisplayCheckedKnown"] !== undefined)
            return Boolean(root.controllerValue("scanDisplayCheckedKnown", false))
        if (controller["scanUniqueCheckedCountKnown"] !== undefined)
            return Boolean(root.controllerValue("scanUniqueCheckedCountKnown", false))
        // A controller without unique-snapshot availability is treated as known.
        return true
    }
    readonly property real scanDiscoveredCandidates: {
        const fallback = Number(controller.scanTotal || 0)
        const discovered = Number(root.controllerValue(
                                      "scanDiscoveredCandidates", fallback)) || 0
        const checkedFloor = root.scanDisplayCheckedKnown ? root.scanChecked : 0
        return Math.max(checkedFloor, discovered)
    }
    readonly property real scanPlannedTotal: {
        const fallback = Number(controller.scanTotal || 0)
        const planned = Number(root.controllerValue("scanPlannedTotal", fallback))
        if (controller["scanPlannedTotal"] !== undefined)
            return Math.max(0, planned || 0)
        return Math.max(root.scanChecked, planned || 0)
    }
    readonly property bool scanPlannedTotalFinal:
        root.hasExtendedScanProgress
        ? Boolean(root.controllerValue("scanPlannedTotalFinal", false))
        : true
    // Discovery has settled except for folders waiting on a traversal retry.
    // The total is then a good estimate, so show it as "about" rather than
    // leaving the remaining count and time left in a counting state.
    readonly property bool scanPlannedTotalProvisional:
        !root.scanPlannedTotalFinal
        && Boolean(root.controllerValue("scanPlannedTotalProvisional", false))
    readonly property bool scanPlannedTotalUsable:
        root.scanPlannedTotalFinal || root.scanPlannedTotalProvisional
    readonly property real scanRemainingKnown: {
        // A growing discovery maximum is not a complete plan. Keep the
        // numeric value for controller telemetry, but do not present it as a
        // trustworthy remaining count until discovery has closed.
        if (!root.scanPlannedTotalUsable)
            return -1
        if (root.hasExtendedScanProgress && !root.scanDisplayCheckedKnown)
            return -1
        const value = Number(root.controllerValue("scanRemainingKnown", -1))
        if (value >= 0)
            return value
        return Math.max(0, root.scanPlannedTotal - root.scanChecked)
    }
    readonly property real scanProgressValue: {
        const total = root.scanPlannedTotal
        if (root.hasExtendedScanProgress && root.scanPlannedTotalUsable
                && root.scanDisplayCheckedKnown && total > 0)
            return Math.max(0, Math.min(1, root.scanChecked / total))
        return Number(controller.progress || 0)
    }
    readonly property real scanElapsedMs:
        Math.max(0, Number(root.controllerValue(
                              "scanElapsedMs", 0)) || 0)
    readonly property real scanEstimatedRemainingMs:
        Number(root.controllerValue("scanEstimatedRemainingMs", -1))
    readonly property bool scanEtaStable:
        Boolean(root.controllerValue("scanEtaStable", false))

    function formatScanEta(milliseconds) {
        if (!root.scanPlannedTotalUsable || !root.scanDisplayCheckedKnown
                || !root.scanEtaStable
                || Number(controller.scanProgressSecondsSinceUpdate || 0) >= 15
                || !isFinite(milliseconds) || milliseconds < 0)
            return ""
        // Rounding 30 seconds to "about 1 min" is misleading.  Keep the
        // sub-minute estimate explicit, then round only values that are at
        // least one minute long.
        if (milliseconds < 60000)
            return qsTr("less than a minute left")
        const totalMinutes = Math.max(1, Math.round(milliseconds / 60000))
        if (totalMinutes < 60)
            return qsTr("about %1 min left").arg(totalMinutes)
        const hours = Math.floor(totalMinutes / 60)
        const minutes = totalMinutes % 60
        return minutes === 0
                ? qsTr("about %1 h left").arg(hours)
                : qsTr("about %1 h %2 min left").arg(hours).arg(minutes)
    }

    // Short, plain progress line for the main strip.  When called with the
    // inactive-telemetry flag (Scan Details / copied diagnostics) it keeps the
    // complete historical format so support output does not change.
    function scanUserProgressSummary(includePausedTelemetry, includeInactiveTelemetry) {
        if (Boolean(includeInactiveTelemetry))
            return root.scanDiagnosticProgressSummary(includePausedTelemetry,
                                                      includeInactiveTelemetry)
        const checked = root.scanChecked
        const paused = Boolean(controller.scanPaused)
                || Number(controller.scanPauseState || 0) === 1
                || Number(controller.scanPauseState || 0) === 2
        const showPausedTelemetry = Boolean(includePausedTelemetry)
        const checkedText = checked === 1
                ? qsTr("1 file checked")
                : qsTr("%1 files checked").arg(controller.formatCountForUi(checked))
        var parts = []
        if (root.hasExtendedScanProgress && !root.scanPlannedTotalUsable) {
            // The total is still growing; show it so the user can judge how
            // far along the scan is without presenting it as final.
            const found = root.scanDiscoveredCandidates
            if (checked <= 0 && found > 0) {
                parts.push(found === 1
                           ? qsTr("1 file found so far")
                           : qsTr("%1 files found so far")
                             .arg(controller.formatCountForUi(found)))
            } else {
                parts.push(checkedText)
                if (found > checked)
                    parts.push(qsTr("%1 found so far")
                               .arg(controller.formatCountForUi(found)))
            }
        } else if (root.hasExtendedScanProgress && !root.scanDisplayCheckedKnown) {
            parts.push(qsTr("%1 files to check")
                       .arg(controller.formatCountForUi(root.scanPlannedTotal)))
        } else {
            const total = root.scanPlannedTotal
            const percent = total > 0
                    ? Math.max(0, Math.min(100, Math.floor(checked * 100 / total)))
                    : -1
            const provisional = root.scanPlannedTotalProvisional
            parts.push(percent >= 0
                       ? (provisional ? qsTr("%1 of about %2 files (%3%)")
                                      : qsTr("%1 of %2 files (%3%)"))
                         .arg(controller.formatCountForUi(checked))
                         .arg(controller.formatCountForUi(total))
                         .arg(percent)
                       : (provisional ? qsTr("%1 of about %2 files")
                                      : qsTr("%1 of %2 files"))
                         .arg(controller.formatCountForUi(checked))
                         .arg(controller.formatCountForUi(total)))
        }
        if (paused && !showPausedTelemetry)
            return parts.join(qsTr(" · "))
        const eta = !Boolean(controller.scanning) || paused
                ? "" : root.formatScanEta(root.scanEstimatedRemainingMs)
        if (eta.length > 0)
            parts.push(eta)
        return parts.join(qsTr(" · "))
    }

    function scanDiagnosticProgressSummary(includePausedTelemetry, includeInactiveTelemetry) {
        const checked = root.scanChecked
        const paused = Boolean(controller.scanPaused)
                || Number(controller.scanPauseState || 0) === 1
                || Number(controller.scanPauseState || 0) === 2
        const showPausedTelemetry = Boolean(includePausedTelemetry)
        const showInactiveTelemetry = Boolean(includeInactiveTelemetry)
        const liveTelemetry = Boolean(controller.scanning) || showInactiveTelemetry
        const rate = Number(controller.scanValidationFilesPerSecond || 0)
        var parts = []
        if (!root.hasExtendedScanProgress) {
            parts.push(qsTr("%1 of %2 files processed")
                       .arg(controller.formatCountForUi(checked))
                       .arg(controller.formatCountForUi(root.scanPlannedTotal)))
        } else if (!root.scanPlannedTotalUsable) {
            const discoverySummary = qsTr("%1 checked · at least %2 files found")
                    .arg(controller.formatCountForUi(checked))
                    .arg(controller.formatCountForUi(root.scanDiscoveredCandidates))
            parts.push(liveTelemetry
                       ? discoverySummary + qsTr(" · counting…")
                       : discoverySummary)
        } else {
            const provisional = root.scanPlannedTotalProvisional
            if (root.scanDisplayCheckedKnown) {
                parts.push((provisional ? qsTr("%1 of about %2 files checked")
                                        : qsTr("%1 of %2 files checked"))
                           .arg(controller.formatCountForUi(checked))
                           .arg(controller.formatCountForUi(root.scanPlannedTotal)))
                if (root.scanRemainingKnown >= 0)
                    parts.push((provisional ? qsTr("about %1 remaining")
                                            : qsTr("%1 remaining"))
                               .arg(controller.formatCountForUi(root.scanRemainingKnown)))
            } else {
                parts.push(qsTr("%1 checks completed · %2 files total")
                           .arg(controller.formatCountForUi(checked))
                           .arg(controller.formatCountForUi(root.scanPlannedTotal)))
            }
        }
        // A paused scan keeps its last counters, but its rate and ETA are no
        // longer current.  Keep those live-work hints out of the main strip;
        // the Details view retains the diagnostic samples for inspection.
        const eta = !liveTelemetry || (paused && !showPausedTelemetry)
                ? "" : root.formatScanEta(root.scanEstimatedRemainingMs)
        if (eta.length > 0)
            parts.push(eta)
        if (liveTelemetry && (!paused || showPausedTelemetry) && rate > 0
                && Number(controller.scanProgressSecondsSinceUpdate || 0) < 15)
            parts.push(qsTr("%1 files/s").arg(rate.toFixed(1)))
        return parts.join(qsTr(" · "))
    }

    // Manual full verification is foreground work and must remain visible in
    // the main strip even when the Cache health dialog is closed.  Automatic
    // slices intentionally do not use this path; they remain a quiet
    // background service unless the controller reports an actionable wait.
    readonly property bool manualCacheVerificationActive: {
        const mode = Number(root.controllerValue("cacheVerificationMode", 0))
        const state = Number(root.controllerValue("cacheVerificationState", 0))
        return mode === 1
                && (Boolean(root.controllerValue(
                               "cacheHealthVerificationInProgress", false))
                    || (state >= 1 && state <= 6))
    }

    function manualCacheVerificationSummary() {
        const checked = Math.max(0, Number(root.controllerValue(
                                      "cacheVerificationChecked", 0)) || 0)
        const total = Number(root.controllerValue("cacheVerificationTotal", -1))
        var parts = []
        if (total >= 0) {
            parts.push(qsTr("%1 of %2 files checked")
                       .arg(controller.formatCountForUi(checked))
                       .arg(controller.formatCountForUi(total)))
        } else {
            parts.push(qsTr("%1 files checked")
                       .arg(controller.formatCountForUi(checked)))
        }
        // Remaining count and current folder stay available in Check saved
        // results; the main strip keeps one short progress line.
        const waitReason = String(root.controllerValue("cacheVerificationWaitReason", ""))
        if (waitReason.length > 0)
            parts.push(waitReason)
        return parts.join(qsTr(" · "))
    }

    // Full verification progress for copied diagnostics (unchanged format).
    function manualCacheVerificationDiagnosticSummary() {
        const checked = Math.max(0, Number(root.controllerValue(
                                      "cacheVerificationChecked", 0)) || 0)
        const total = Number(root.controllerValue("cacheVerificationTotal", -1))
        const remaining = Number(root.controllerValue(
                                    "cacheVerificationRemaining", -1))
        var parts = []
        if (total >= 0) {
            parts.push(qsTr("%1 of %2 files checked")
                       .arg(controller.formatCountForUi(checked))
                       .arg(controller.formatCountForUi(total)))
        } else {
            parts.push(qsTr("%1 files checked")
                       .arg(controller.formatCountForUi(checked)))
        }
        if (remaining >= 0)
            parts.push(qsTr("%1 remaining").arg(controller.formatCountForUi(remaining)))
        const scope = String(root.controllerValue("cacheVerificationCurrentScope", ""))
        if (scope.length > 0)
            parts.push(scope)
        const waitReason = String(root.controllerValue("cacheVerificationWaitReason", ""))
        if (waitReason.length > 0)
            parts.push(waitReason)
        return parts.join(qsTr(" · "))
    }

    readonly property bool automaticMaintenanceNeedsAttention: {
        const explicit = controller["backgroundCleanupNeedsAttention"]
        if (explicit !== undefined && explicit !== null)
            return Boolean(explicit)
        const text = String(root.controllerValue("backgroundCleanupInfo", ""))
        // Routine slice text is deliberately not promoted to the main strip.
        // Errors and waits remain visible so a user can act on them.
        return /(error|failed|unavailable|waiting|retry|deferred|blocked)/i.test(text)
    }

    function scopeIssueCount(scope) {
        return Number(scope.activeIssues === undefined || scope.activeIssues === null
                      ? scope.directoriesRejected || 0 : scope.activeIssues || 0)
    }

    function detailedScopeSummary(scope) {
        const activeIssues = root.scopeIssueCount(scope)
        if (scope.state === "deferred")
            return qsTr("Slow to respond · will retry")
        if (scope.state === "attention")
            return activeIssues === 1
                    ? qsTr("1 problem found")
                    : qsTr("%1 problems found")
                      .arg(controller.formatCountForUi(activeIssues))
        if (scope.state === "reconciling")
            return qsTr("Checking for changes")
        if (scope.state === "complete")
            return qsTr("Done")
        return qsTr("Scanning")
    }

    function compactScopeSummary(scope) {
        return qsTr("%1: %2")
                .arg(scope.locator)
                .arg(root.detailedScopeSummary(scope))
    }

    function volumeDisplayName(volume) {
        const label = String(volume && (volume.label || volume.volumeKey) || "")
        const drive = /^([A-Za-z]:)/.exec(label)
        return drive ? drive[1].toUpperCase() : label
    }

    function volumeSpaceCritical(volume) {
        return !!volume && (volume.sourceSpaceWarning === true
                            || volume.freeSpaceCritical === true
                            || volume.lowFreeSpace === true
                            || volume.spaceCritical === true)
    }

    function volumeStorageWarning(volume) {
        if (!volume)
            return ""
        // Source-volume health is exposed by AppController as
        // sourceSpaceWarning/sourceWarning.  Keep the aliases used by older
        // controller builds as well, but prefer the explicit space warning so
        // a critically-full volume is not presented as a traversal issue.
        const explicit = volume.freeSpaceWarning || volume.storageWarning
                || volume.lowSpaceReason || ""
        if (volume.sourceSpaceWarning === true)
            return volume.sourceWarning && String(volume.sourceWarning).length > 0
                    ? String(volume.sourceWarning)
                    : qsTr("Critical free space")
        if (String(explicit).length > 0)
            return String(explicit)
        if (volume.freeSpaceCritical === true || volume.lowFreeSpace === true
                || volume.spaceCritical === true) {
            const bytes = volume.freeSpaceBytes !== undefined
                    && volume.freeSpaceBytes !== null
                    ? volume.freeSpaceBytes : volume.freeBytes
            return bytes === undefined || bytes === null
                    ? qsTr("Critical free space")
                    : qsTr("Critical free space · %1 remaining")
                      .arg(controller.formatBytesForUi(bytes))
        }
        return ""
    }

    function scanVolumeDiagnosticState(volume) {
        if (!volume)
            return { technicalDetails: "" }

        // Per-volume validator telemetry is deliberately kept out of the
        // operation strip.  It is advanced, copied diagnostic context for
        // explaining a slow location or an adaptive limit trial.
        const hasTelemetryFields = volume.metadataValidationLimit !== undefined
                || volume.metadataValidationBestLimit !== undefined
                || volume.activeMetadataValidations !== undefined
                || volume.queuedValidations !== undefined
                || volume.metadataValidationTrialActive !== undefined
                || volume.metadataValidationDecisionReason !== undefined
                || volume.metadataValidationTelemetryAvailable !== undefined
        if (!hasTelemetryFields)
            return { technicalDetails: "" }

        // Without an availability bit, infer availability from the validator fields.
        // Production packets carry the bit; unavailable snapshots must not reuse
        // stale active/trial values.
        const telemetryAvailable = volume.metadataValidationTelemetryAvailable === undefined
                ? true : Boolean(volume.metadataValidationTelemetryAvailable)
        if (!telemetryAvailable)
            return { technicalDetails: qsTr("Metadata validator telemetry unavailable") }

        const active = Math.max(0, Number(volume.activeMetadataValidations || 0))
        const queued = Math.max(0, Number(volume.queuedValidations || 0))
        const limit = Math.max(0, Number(volume.metadataValidationLimit || 0))
        const best = Math.max(0, Number(volume.metadataValidationBestLimit || 0))
        const trial = Boolean(volume.metadataValidationTrialActive)
        const rawReason = volume.metadataValidationDecisionReason === undefined
                || volume.metadataValidationDecisionReason === null
                ? "" : String(volume.metadataValidationDecisionReason)
        const reason = rawReason.slice(0, 256)
        const meaningfulReason = reason.length > 0
                && reason !== "awaiting validation samples"
        const showTelemetry = Boolean(controller.scanning)
                || active > 0 || queued > 0 || trial || limit !== best
                || Number(volume.metadataP95Ms || 0) > 0 || meaningfulReason
        if (!showTelemetry)
            return { technicalDetails: "" }

        var lines = []
        lines.push(qsTr("Metadata validators: %1 active · %2 queued · limit %3 · best %4")
                   .arg(controller.formatCountForUi(active))
                   .arg(controller.formatCountForUi(queued))
                   .arg(controller.formatCountForUi(limit))
                   .arg(controller.formatCountForUi(best)))
        if (trial)
            lines.push(qsTr("Validator limit trial in progress"))
        if (reason.length > 0)
            lines.push(qsTr("Validator decision: %1").arg(reason))
        return { technicalDetails: lines.join("\n") }
    }

    function volumeSummaryData(volume) {
        var summary = ""
        var technicalDetails = root.scanVolumeDiagnosticState(volume).technicalDetails
        function appendTechnicalDetails(detail) {
            if (!detail || String(detail).length === 0)
                return
            technicalDetails = technicalDetails.length > 0
                    ? technicalDetails + "\n" + String(detail)
                    : String(detail)
        }
        if (volume.state === "deferred") {
            summary = qsTr("Slow to respond · will retry")
        } else if (volume.state === "slow") {
            summary = qsTr("Responding slowly")
        } else if (root.volumeStorageWarning(volume).length > 0) {
            summary = root.volumeSpaceCritical(volume)
                    ? qsTr("Almost full")
                    : root.volumeStorageWarning(volume)
            appendTechnicalDetails(volume.storageWarningDetails
                                   || volume.freeSpaceDetails || "")
        } else if (volume.journalFallbackReason
                   && volume.journalFallbackReason.length > 0) {
            summary = qsTr("Checking every folder (slower)")
            appendTechnicalDetails(volume.journalFallbackReason)
        } else if (volume.sourceWarning && volume.sourceWarning.length > 0) {
            summary = qsTr("Needs attention · see technical details")
            appendTechnicalDetails(volume.sourceWarning)
        } else if (controller.scanPhase === 3 || controller.scanPhase === 4) {
            summary = qsTr("Checking for changes")
        } else if (controller.scanPhase === 2
                   && ((volume.filesProcessed || 0) > 0
                       || (volume.filesPending || 0) > 0
                       || (volume.queuedValidations || 0) > 0)) {
            summary = Number(volume.filesProcessed || 0) === 1
                    ? qsTr("1 file checked")
                    : qsTr("%1 files checked")
                      .arg(controller.formatCountForUi(volume.filesProcessed || 0))
        }
        // live: wording that only describes a running scan (an empty summary reads "Active").
        return { summary: summary, technicalDetails: technicalDetails,
                 live: summary.length === 0 || summary === qsTr("Checking for changes") }
    }

    function displayCancellationStep(step) {
        const labels = ["", qsTr("cancellation requested"),
                        qsTr("stopping new work"),
                        qsTr("waiting for filesystem calls"),
                        qsTr("saving the current batch"),
                        qsTr("returning the next batch"),
                        qsTr("loading committed results"), qsTr("complete")]
        return step > 0 && step < labels.length ? labels[step] : ""
    }

    function showValidatedDatabaseCandidate() {
        if (!root.databaseCandidateSelectionPending)
            return
        if (root.databaseCandidatePathForUi.length > 0
                || root.databaseCandidateWarningForUi.length > 0) {
            root.databaseCandidateSelectionPending = false
            databaseDecisionDialog.open()
        }
    }

    onDatabaseCandidatePathForUiChanged: showValidatedDatabaseCandidate()
    onDatabaseCandidateWarningForUiChanged: showValidatedDatabaseCandidate()

    readonly property string terminalScanAction: !controller.scanning
        && !controller.databaseInitializing && !controller.scanIndexResetInProgress
        && !controller.scanIndexResetRequired
        && !root.manualCacheVerificationActive && !root.automaticMaintenanceNeedsAttention
        && !(controller.scanStartPhase > 0)
        ? root.controllerValue("scanTerminalWaitDetail", "") : ""

    // Plain-language version of the stop reason for the strip.  The exact
    // worker text stays available in Details and copied diagnostics.
    function friendlyTerminalScanAction(detail) {
        const text = String(detail || "")
        if (/database reserve|storage reserve|database volume/i.test(text)) {
            const match = /Free at least (.+?) on the database volume/i.exec(text)
            return match
                    ? qsTr("Not enough free disk space to save progress. Free up at least %1, then start the scan again.")
                      .arg(match[1])
                    : qsTr("Not enough free disk space to save progress. Free up some space, then start the scan again.")
        }
        return text
    }

    // Keep the banner compact through Finalizing and Idle. The exact worker
    // diagnosis is retained separately for the visible Details body and Copy.
    readonly property string terminalScanFailureAction: !controller.scanning
        && Number(controller.scanTerminationReason || 0) === 9
        && Number(controller.shutdownPhase || 0) === 0
        && controller.statusMessage.length > 0
        && controller.statusMessage.indexOf("Scan failed:") === 0
        && controller.statusMessage !== "Ready"
        ? controller.statusMessage : ""

    readonly property string operationTitle: {
        // A running Recycle Bin move is the current work; show its live stage.
        if (controller.trashOperationInProgress && controller.trashMoveStage.length > 0)
            return controller.trashMoveStage
        if (controller.scanIndexResetInProgress)
            return qsTr("Clearing saved scan data")
        if (controller.scanIndexResetRequired)
            return qsTr("Saved scan data needs to be cleared")
        if (!controller.scanning
                && controller.scanStartPhase !== undefined
                && controller.scanStartPhase > 0) {
            if (controller.scanStartPhase === 2)
                return qsTr("Preparing scan")
            if (controller.scanStartPhase === 3)
                return qsTr("Preparing scan")
            if (controller.scanStartPhase === 4)
                return qsTr("Preparing scan")
            if (controller.scanStartPhase === 5)
                return qsTr("Starting scan")
            if (controller.scanStartPhase === 6)
                return qsTr("Can't start scan")
            return qsTr("Preparing scan")
        }
        if (root.terminalScanFailureAction.length > 0)
            return qsTr("Scan failed")
        if (root.terminalScanAction.length > 0)
            return qsTr("Scan stopped · progress saved")
        if (controller.scanning || controller.scanPhase !== 0) {
            if (controller.scanning && controller.scanPauseState === 1)
                return qsTr("Pausing")
            if (controller.scanning && controller.scanPauseState === 2)
                return qsTr("Paused")
            if (controller.scanning && controller.scanPauseState === 3)
                return qsTr("Resuming")
            // Compatibility fallback for a controller from before the typed
            // pause-state property was introduced.
            if (controller.scanning && controller.scanPaused)
                return qsTr("Paused")
            // A later plan generation checks again the files this scan
            // already counted; say so instead of looking like a restart.
            if (Boolean(root.controllerValue("scanRecheckPass", false))
                    && (controller.scanPhase === 1 || controller.scanPhase === 2
                        || controller.scanPhase === 5))
                return qsTr("Re-checking files")
            switch (controller.scanPhase) {
            case 1: return qsTr("Scanning")
            case 2:
                return qsTr("Scanning")
            case 3: return qsTr("Updating results")
            case 4: return qsTr("Updating results")
            case 5: return qsTr("Scanning")
            case 6: return qsTr("Finishing")
            case 7: return qsTr("Stopping scan")
                default: return qsTr("Scanning")
            }
        }
        if (root.manualCacheVerificationActive)
            return qsTr("Checking saved results")
        if (root.automaticMaintenanceNeedsAttention)
            return qsTr("Updating saved results")
        if (controller.partialResultsAvailable)
            return controller.statusMessage.length > 0
                    && controller.statusMessage !== "Ready"
                    ? controller.statusMessage : qsTr("Results so far")
        if (controller.showingPreviousResults)
            return controller.statusMessage.length > 0
                    && controller.statusMessage !== "Ready"
                    ? controller.statusMessage : qsTr("Saved scan results")
        if (retainedScanDiagnostics.length > 0
                && (controller.statusMessage.length === 0
                    || controller.statusMessage === "Ready"
                    || controller.statusMessage.indexOf("Ready.") === 0))
            return qsTr("Last scan")
        return controller.statusMessage
    }
    // Keep the full pipeline narrative for Scan Details and copied
    // diagnostics only.  The normal OperationStrip uses operationDetail,
    // which intentionally contains user-facing progress and actionable
    // waits without slot, writer, reservation, or frontier terminology.
    readonly property string operationFullDetail: {
        if (controller.scanIndexResetRequired || controller.scanIndexResetInProgress)
            return qsTr("%1 of scan-cache data will be removed. The separate profile configuration and Recycle Bin recovery records are preserved.")
                    .arg(controller.formatBytesForUi(controller.scanIndexCacheBytes))
        if (!controller.scanning
                && controller.scanStartPhase !== undefined
                && controller.scanStartPhase > 0)
            return controller.scanStartPhase === 6
                    ? controller.scanStartBlockReason.length > 0
                      ? controller.scanStartBlockReason
                      : qsTr("Scan could not be started. Try again.")
                    : controller.scanStartBlockReason.length > 0
                      ? controller.scanStartBlockReason
                      : qsTr("Preparing the requested scan. Background cache verification is paused until the scan starts.")
        if (controller.scanning || controller.scanPhase !== 0) {
            if (controller.scanPhase === 1 || controller.scanPhase === 5)
                return controller.currentScanDirectory.length > 0
                        ? qsTr("%1 directories completed · %2 pending · reading %3 · %4 entries inspected · %5 candidate files")
                          .arg(controller.formatCountForUi(controller.directoriesCompleted))
                          .arg(controller.formatCountForUi(controller.directoriesPending))
                          .arg(controller.currentScanDirectory)
                          .arg(controller.formatCountForUi(controller.currentDirectoryEntriesProcessed))
                          .arg(controller.formatCountForUi(controller.currentDirectoryFilesDiscovered))
                        : qsTr("%1 directories completed · %2 pending · preparing next directory")
                          .arg(controller.formatCountForUi(controller.directoriesCompleted))
                          .arg(controller.formatCountForUi(controller.directoriesPending))
            if (controller.scanPhase === 3 || controller.scanPhase === 4)
                return qsTr("%1 changes processed · %2 pending · committed groups are read-only")
                        .arg(controller.formatCountForUi(controller.changedFilesProcessed))
                        .arg(controller.formatCountForUi(controller.changedFilesPending))
            var workParts = []
            // Details retain the terminal rate/ETA as history even after the
            // worker has finished and a results reload is still settling.
            workParts.push(root.scanUserProgressSummary(true, true))
            if (controller.scanValidatedCandidates > 0) {
                var hashedCount = controller.scanContentHashedFiles
                var reusedCount = controller.scanReusedHashes
                workParts.push(qsTr("%1 validated (%2 reused, %3 content-hashed)")
                               .arg(controller.formatCountForUi(controller.scanValidatedCandidates))
                               .arg(controller.formatCountForUi(reusedCount))
                               .arg(controller.formatCountForUi(hashedCount)))
            }
            if (controller.scanValidationFilesPerSecond > 0
                    && Number(controller.scanProgressSecondsSinceUpdate || 0) < 15)
                workParts.push(qsTr("%1 files/s")
                               .arg(controller.scanValidationFilesPerSecond.toFixed(1)))
            if (controller.scanContentHashedBytes > 0)
                workParts.push(qsTr("%1 hashed")
                               .arg(controller.formatBytesForUi(
                                        controller.scanContentHashedBytes)))
            if (controller.scanRollingValidatedUncommitted > 0)
                workParts.push(qsTr("%1 validated, waiting for durable save")
                               .arg(controller.formatCountForUi(controller.scanRollingValidatedUncommitted)))
            if (controller.scanStageRowsCommitted > 0)
                workParts.push(qsTr("%1 committed")
                               .arg(controller.formatCountForUi(controller.scanStageRowsCommitted)))
            var rollingSlotParts = []
            if (controller.scanRollingHeadSlotStateCode > 0
                    || controller.scanRollingHeadSlotState.length > 0) {
                var headLabel = controller.scanRollingHeadSlotSequence > 0
                        ? qsTr("slot %1").arg(controller.formatCountForUi(
                                                  controller.scanRollingHeadSlotSequence))
                        : qsTr("current slot")
                rollingSlotParts.push(qsTr("%1 %2")
                                      .arg(headLabel)
                                      .arg(root.displayRollingSlotState(
                                               controller.scanRollingHeadSlotState,
                                               controller.scanRollingHeadSlotStateCode)))
            }
            if (controller.scanRollingPreparedSlotStateCode > 0
                    || controller.scanRollingPreparedSlotState.length > 0) {
                var preparedLabel = controller.scanRollingPreparedSlotSequence > 0
                        ? qsTr("slot %1").arg(controller.formatCountForUi(
                                                  controller.scanRollingPreparedSlotSequence))
                        : qsTr("next slot")
                rollingSlotParts.push(qsTr("%1 %2")
                                      .arg(preparedLabel)
                                      .arg(root.displayRollingSlotState(
                                               controller.scanRollingPreparedSlotState,
                                               controller.scanRollingPreparedSlotStateCode)))
            }
            if (rollingSlotParts.length > 0)
                workParts.push(rollingSlotParts.join(qsTr("; ")))
            if (controller.scanProgressSecondsSinceUpdate >= 15)
                workParts.push(qsTr("last telemetry %1 s ago")
                               .arg(controller.formatCountForUi(
                                        controller.scanProgressSecondsSinceUpdate)))
            if (controller.scanRollingCommitMetricsValid)
                workParts.push(qsTr("last completed save %1 ms")
                               .arg(controller.formatCountForUi(
                                         controller.scanRollingCommitDurationMs)))
            if (controller.scanRollingWriterQueueDelayMs > 0)
                workParts.push(qsTr("writer wait %1 ms")
                               .arg(controller.formatCountForUi(
                                        controller.scanRollingWriterQueueDelayMs)))
            if (controller.scanRollingAdaptiveTargetCandidates > 0)
                workParts.push(qsTr("next reservation target %1")
                               .arg(controller.formatCountForUi(controller.scanRollingAdaptiveTargetCandidates)))
            if (controller.scanWaitDetail.length > 0)
                workParts.push(controller.scanWaitDetail)
            if (controller.scanPhase === 7 && controller.scanCancellationStep > 0)
                workParts.push(root.displayCancellationStep(controller.scanCancellationStep))
            if (controller.scanHashMiBPerSecond > 0)
                workParts.push(qsTr("%1 MiB/s hash")
                               .arg(controller.scanHashMiBPerSecond.toFixed(1)))
            if (controller.scanDeviceReadMiBPerSecond > 0)
                workParts.push(qsTr("%1 MiB/s device")
                               .arg(controller.scanDeviceReadMiBPerSecond.toFixed(1)))
            const occupancy = root.controllerValue("scanMetadataUtilization", {})
            if (occupancy.available)
                workParts.push(qsTr("metadata occupancy %1% while work available; availability %2% of window")
                               .arg(Number(occupancy.utilizationPercent).toFixed(1))
                               .arg(Number(occupancy.workAvailablePercent).toFixed(1)))
            if (controller.scanPlateauReason.length > 0)
                workParts.push(controller.scanPlateauReason)
            workParts.push(qsTr("%1 committed duplicate group(s)")
                           .arg(controller.formatCountForUi(controller.duplicateGroupTotalCount)))
            return workParts.join(" · ")
        }
        if (root.manualCacheVerificationActive)
            return root.manualCacheVerificationDiagnosticSummary()
        if (root.automaticMaintenanceNeedsAttention)
            return root.controllerValue("backgroundCleanupInfo", qsTr("Saved results need attention"))
        if (controller.partialResultsAvailable)
            return controller.lastScanCommitSummary.length > 0
                    ? qsTr("Incomplete coverage. %1 Displayed matches are rechecked before recycling.")
                      .arg(controller.lastScanCommitSummary)
                    : qsTr("Incomplete coverage: displayed matches were fully hashed and rechecked before recycling.")
        if (controller.showingPreviousResults)
            return qsTr("Saved committed matches can be reviewed and are strictly rechecked before recycling.")
        return root.automaticMaintenanceNeedsAttention
                ? root.controllerValue("backgroundCleanupInfo", qsTr("Saved results need attention"))
                : controller.statusMessage
    }
    readonly property string operationDetail: {
        // The live stage is the whole status; the pane shows the count and elapsed time.
        if (controller.trashOperationInProgress && controller.trashMoveStage.length > 0)
            return ""
        if (root.terminalScanAction.length > 0)
            return root.friendlyTerminalScanAction(root.terminalScanAction)
        if (controller.scanIndexResetInProgress)
            return qsTr("This may take a moment")
        if (controller.scanIndexResetRequired) {
            if (controller.statusMessage.length > 0
                    && controller.statusMessage !== "Ready")
                return controller.statusMessage
            return qsTr("Clear saved scan data to keep scanning. Your files are not affected.")
        }
        if (!controller.scanning
                && controller.scanStartPhase !== undefined
                && controller.scanStartPhase > 0)
            return controller.scanStartPhase === 6
                    ? controller.scanStartBlockReason.length > 0
                      ? controller.scanStartBlockReason
                      : qsTr("Scan could not be started. Try again.")
                    : controller.scanStartBlockReason.length > 0
                      ? controller.scanStartBlockReason
                      : qsTr("Getting ready…")
        if (root.terminalScanFailureAction.length > 0)
            return controller.showingPreviousResults || controller.partialResultsAvailable
                    ? qsTr("Your earlier results are still here. See Details.")
                    : qsTr("See Details for why.")
        if (root.manualCacheVerificationActive)
            return root.manualCacheVerificationSummary()
        if (controller.scanning || controller.scanPhase !== 0) {
            if (controller.scanPhase === 1 || controller.scanPhase === 5) {
                // Show file progress once it exists; otherwise a plain
                // folder count.  Pending counts stay in Scan Details.
                var discoveryParts = [root.hasExtendedScanProgress
                                      ? root.scanUserProgressSummary()
                                      : qsTr("%1 folders checked")
                                        .arg(controller.formatCountForUi(
                                                 controller.directoriesCompleted))]
                const discoveryWait = root.compactScanWaitSummary
                if (discoveryWait.length > 0)
                    discoveryParts.push(discoveryWait)
                return discoveryParts.join(qsTr(" · "))
            }
            if (controller.scanPhase === 3 || controller.scanPhase === 4)
                return qsTr("%1 changes checked")
                        .arg(controller.formatCountForUi(controller.changedFilesProcessed))
            var userParts = [root.scanUserProgressSummary()]
            const waitSummary = root.compactScanWaitSummary
            if (waitSummary.length > 0)
                userParts.push(waitSummary)
            return userParts.join(qsTr(" · "))
        }
        if (controller.partialResultsAvailable)
            return controller.lastScanCommitSummary.length > 0
                    ? qsTr("Some files weren't checked yet. %1 Matches are rechecked before removal.")
                      .arg(controller.lastScanCommitSummary)
                    : qsTr("Some files weren't checked yet. Matches are rechecked before removal.")
        if (controller.showingPreviousResults)
            return qsTr("Showing results from your last scan. Matches are rechecked before removal.")
        if (retainedScanDiagnostics.length > 0
                && !root.automaticMaintenanceNeedsAttention
                && !controller.partialResultsAvailable
                && !controller.showingPreviousResults
                && (controller.statusMessage.length === 0
                    || controller.statusMessage === "Ready"
                    || controller.statusMessage.indexOf("Ready.") === 0))
            return qsTr("Scan details are available.")
        return root.automaticMaintenanceNeedsAttention
                ? root.controllerValue("backgroundCleanupInfo", qsTr("Saved results need attention"))
                : controller.statusMessage
    }
    readonly property string compactRollingSlotStatus: {
        const headReserved = Number(controller.scanRollingHeadReservedCandidates || 0)
        const preparedReserved = Number(controller.scanRollingPreparedReservedCandidates || 0)
        const nextTarget = Number(controller.scanRollingAdaptiveTargetCandidates || 0)
        if (headReserved <= 0 && preparedReserved <= 0 && nextTarget <= 0)
            return ""

        var parts = []
        if (headReserved > 0)
            parts.push(qsTr("Head %1").arg(controller.formatCountForUi(headReserved)))
        if (preparedReserved > 0)
            parts.push(qsTr("Prepared %1").arg(controller.formatCountForUi(preparedReserved)))

        if (nextTarget > 0) {
            if (nextTarget === 8192 && headReserved < 8192
                    && preparedReserved < 8192) {
                parts.push(qsTr("Next trial %1")
                           .arg(controller.formatCountForUi(nextTarget)))
            } else if (headReserved === 2048 && nextTarget === 4096) {
                parts.push(qsTr("Retrying %1 next boundary")
                           .arg(controller.formatCountForUi(nextTarget)))
            } else {
                parts.push(qsTr("Next %1")
                           .arg(controller.formatCountForUi(nextTarget)))
            }
        }
        return parts.join(qsTr(" · "))
    }
    readonly property string compactScanWaitSummary: {
        // Once the worker has finished, the terminal duplicate-group reload
        // may keep scanPhase non-idle for a while.  Its saved validator state
        // is historical, not a live wait, so keep it out of the main strip.
        if (!controller.scanning)
            return ""
        const paused = Boolean(controller.scanPaused)
                || Number(controller.scanPauseState || 0) === 1
                || Number(controller.scanPauseState || 0) === 2
        if (paused)
            return ""
        const waitReason = Number(controller.scanWaitReason || 0)
        const headState = String(controller.scanRollingHeadSlotState || "").toLowerCase()
        const preparedState = String(controller.scanRollingPreparedSlotState || "").toLowerCase()
        const validatorsActive = Number(controller.scanActiveValidationWorkers || 0) > 0
                || controller.scanRollingHeadSlotStateCode === 3
                || controller.scanRollingPreparedSlotStateCode === 3
                || headState === "validating" || headState === "checking"
                || preparedState === "validating" || preparedState === "checking"
        const progressAge = Number(controller.scanProgressSecondsSinceUpdate || 0)
        // A slot may still report its previous committing state while a
        // newer typed blocker identifies why useful work cannot proceed.
        // Preserve that actionable reason even after recent discovery.
        switch (waitReason) {
        case 3: return qsTr("Waiting for system resources")
        case 4: return qsTr("Waiting for the drive")
        case 5: return qsTr("Waiting for a slow folder")
        }
        const writerActive = waitReason === 1 || waitReason === 2 || waitReason === 7
                || waitReason === 9
                || controller.scanRollingHeadSlotStateCode === 5
                || controller.scanRollingHeadSlotStateCode === 6
                || headState === "commit queued" || headState === "committing"
        // A durable discovery boundary is useful work even when the writer
        // is briefly saving the preceding batch.  Keep the strip in its
        // ordinary Scanning state until that movement has gone quiet; do not
        // manufacture activity from an open plan or a heartbeat alone.  Keep
        // other typed waits (filesystem/capacity/slow location) actionable.
        if (Boolean(controller.scanDiscoveryRecentlyMoved) && writerActive)
            return ""
        // A commit and the next validation slot are deliberately overlapped.
        // Keep the normal strip focused on the work still moving; "Saving
        // progress" is reserved for a writer boundary that is actually
        // holding up the scan.  A validator that has gone quiet for the
        // plateau threshold is handled by the explicit stall message below.
        if (validatorsActive && progressAge < 15)
            return qsTr("Checking files")

        if (writerActive)
            return qsTr("Saving progress")

        switch (waitReason) {
        case 1: return qsTr("Saving progress")
        case 2: return qsTr("Saving progress")
        case 3: return qsTr("Waiting for system resources")
        case 4: return qsTr("Waiting for the drive")
        case 5: return qsTr("Waiting for a slow folder")
        case 6: return qsTr("Finishing scan")
        case 7: return qsTr("Saving progress before stopping")
        case 8: return qsTr("Preparing results")
        case 9: return qsTr("Saving progress")
            default:
            return progressAge >= 15
                    && controller.scanPlateauReason.length > 0
                    ? qsTr("No progress lately — see Details") : ""
        }
    }
    readonly property string operationProgressBreakdown: {
        if (!controller.scanning && controller.scanPhase === 0)
            return controller.hasDeferredScanVolumes
                    ? controller.deferredScanSummary : ""
        if (controller.scanPhase === 6
                && controller.scanRollingHeadSlotStateCode === 0
                && controller.scanRollingPreparedSlotStateCode === 0
                && controller.scanRollingHeadSlotState.length === 0
                && controller.scanRollingPreparedSlotState.length === 0)
            return ""
        var parts = []
        var shownScopes = 0
        var enabledScopeCount = 0
        for (var enabledScopeIndex = 0;
             enabledScopeIndex < controller.scanScopeProgress.length;
             ++enabledScopeIndex) {
            if (controller.scanScopeProgress[enabledScopeIndex].enabled)
                ++enabledScopeCount
        }
        for (var scopeIndex = 0;
             scopeIndex < controller.scanScopeProgress.length && shownScopes < 2;
             ++scopeIndex) {
            var scope = controller.scanScopeProgress[scopeIndex]
            if (!scope.enabled)
                continue
            var activeIssueCount =
                    scope.activeIssues === undefined || scope.activeIssues === null
                    ? scope.directoriesRejected : scope.activeIssues
            var scopeState = scope.state === "deferred"
                    ? qsTr("deferred · %1 file(s) saved for retry · %2")
                      .arg(controller.formatCountForUi(scope.filesDeferred || scope.filesPending || 0))
                      .arg(scope.deferralReason || qsTr("source metadata is responding too slowly"))
                    : scope.state === "attention"
                    ? qsTr("%1 done, %2 pending · %3 active issue(s)")
                      .arg(controller.formatCountForUi(scope.directoriesCompleted))
                      .arg(controller.formatCountForUi(scope.directoriesPending))
                      .arg(controller.formatCountForUi(activeIssueCount))
                    : scope.state === "reconciling"
                      ? qsTr("reconciling")
                      : scope.state === "complete"
                        ? qsTr("complete")
                        : qsTr("%1 done, %2 pending")
                          .arg(controller.formatCountForUi(scope.directoriesCompleted))
                          .arg(controller.formatCountForUi(scope.directoriesPending))
            parts.push(qsTr("%1 — %2").arg(scope.locator).arg(scopeState))
            ++shownScopes
        }
        if (enabledScopeCount > shownScopes)
            parts.push(qsTr("+%1 more location(s)")
                       .arg(controller.formatCountForUi(enabledScopeCount - shownScopes)))
        for (var volumeIndex = 0;
             volumeIndex < controller.scanVolumeProgress.length;
             ++volumeIndex) {
            var volume = controller.scanVolumeProgress[volumeIndex]
            var volumeState = ""
            if (volume.state === "deferred")
                volumeState = qsTr("deferred · %1 file(s) retained · %2")
                        .arg(controller.formatCountForUi(volume.filesDeferred || volume.filesPending || 0))
                        .arg(volume.deferralReason || qsTr("slow metadata response"))
            else if (volume.state === "slow")
                volumeState = qsTr("slow metadata · p95 %1 s · %2 files/s · %3 queued")
                        .arg((volume.metadataP95Ms / 1000).toFixed(1))
                        .arg(Number(volume.metadataThroughputPerSecond || 0).toFixed(1))
                        .arg(controller.formatCountForUi(volume.queuedValidations || 0))
            else if (volume.journalFallbackReason
                     && volume.journalFallbackReason.length > 0)
                volumeState = qsTr("filesystem journal unavailable · %1 · full consistency traversal")
                        .arg(volume.journalFallbackReason)
            else if (root.volumeStorageWarning(volume).length > 0)
                volumeState = root.volumeStorageWarning(volume)
            else if (volume.sourceWarning && volume.sourceWarning.length > 0)
                volumeState = volume.sourceWarning
            else if (controller.scanPhase === 3 || controller.scanPhase === 4)
                volumeState = volume.journalSupported
                        ? qsTr("journal %1 of %2 · %3 change(s) pending")
                          .arg(controller.formatCountForUi(volume.cursorUsn))
                          .arg(controller.formatCountForUi(volume.fenceUsn))
                          .arg(controller.formatCountForUi(volume.changesPending))
                        : qsTr("consistency traversal · %1 directories pending")
                          .arg(controller.formatCountForUi(volume.directoriesPending))
            else if (controller.scanPhase === 2
                     && ((volume.filesProcessed || 0) > 0
                         || (volume.filesPending || 0) > 0
                         || (volume.queuedValidations || 0) > 0))
                volumeState = qsTr("%1 files processed · %2 pending · %3 files/s · p95 %4 s · %5 queued")
                        .arg(controller.formatCountForUi(volume.filesProcessed || 0))
                        .arg(controller.formatCountForUi(volume.filesPending || 0))
                        .arg(Number(volume.metadataThroughputPerSecond || 0).toFixed(1))
                        .arg((Number(volume.metadataP95Ms || 0) / 1000).toFixed(1))
                        .arg(controller.formatCountForUi(volume.queuedValidations || 0))
            if (volumeState.length > 0 && volume.lastProgressSecondsAgo !== undefined)
                volumeState += qsTr(" · last progress %1 s ago")
                        .arg(controller.formatCountForUi(
                                 volume.lastProgressSecondsAgo))
            if (volumeState.length > 0)
                parts.push(qsTr("%1 — %2").arg(volume.label).arg(volumeState))
        }
        return parts.join("  ·  ")
    }
    readonly property var operationStripScopeSummaries: {
        if (!controller.scanning && controller.scanPhase === 0)
            return []
        // Healthy folders are not listed; only ones that need a note.
        var summaries = []
        for (var index = 0; index < controller.scanScopeProgress.length; ++index) {
            const scope = controller.scanScopeProgress[index]
            if (!scope.enabled)
                continue
            if (scope.state !== "deferred" && scope.state !== "attention")
                continue
            const summary = root.compactScopeSummary(scope)
            summaries.push({
                summary: summary,
                accessibleText: qsTr("%1. %2")
                                .arg(scope.locator)
                                .arg(root.detailedScopeSummary(scope))
            })
        }
        return summaries
    }
    readonly property string operationStripConciseAlert: {
        if (!controller.scanning && controller.scanPhase === 0)
            return ""
        var activeIssueCount = 0
        for (var scopeIndex = 0;
             scopeIndex < controller.scanScopeProgress.length; ++scopeIndex) {
            const scope = controller.scanScopeProgress[scopeIndex]
            if (scope.enabled)
                activeIssueCount += root.scopeIssueCount(scope)
        }
        for (var volumeIndex = 0;
             volumeIndex < controller.scanVolumeProgress.length; ++volumeIndex) {
            const volume = controller.scanVolumeProgress[volumeIndex]
            if (root.volumeSpaceCritical(volume))
                return qsTr("Drive %1 is almost full")
                        .arg(root.volumeDisplayName(volume))
            if (volume.state === "deferred" || volume.state === "slow")
                return qsTr("%1 is responding slowly")
                        .arg(root.volumeDisplayName(volume))
            if (volume.sourceWarning && volume.sourceWarning.length > 0)
                return qsTr("%1 needs attention")
                        .arg(root.volumeDisplayName(volume))
        }
        if (activeIssueCount > 0)
            return activeIssueCount === 1
                    ? qsTr("1 problem found")
                    : qsTr("%1 problems found")
                      .arg(controller.formatCountForUi(activeIssueCount))
        // Typed waits and active validators already describe the state.  Do
        // not replace them with a generic plateau alert, and never expose a
        // stale rate/warning during the normal sub-15-second quiet interval.
        const compactWaitSummary = root.compactScanWaitSummary
        if (compactWaitSummary.length > 0
                && compactWaitSummary !== qsTr("No progress lately — see Details"))
            return ""
        if (Number(controller.scanProgressSecondsSinceUpdate || 0) >= 15
                && controller.scanPlateauReason.length > 0)
            return qsTr("No progress lately — see Details")
        return ""
    }
    readonly property string operationStripSummary: {
        if (!controller.scanning && controller.scanPhase === 0)
            return controller.hasDeferredScanVolumes
                    ? controller.deferredScanSummary : ""
        // During a scan the title, progress line and alert say enough.
        // Per-folder counts remain in Scan Details.
        return ""
    }
    readonly property bool scanOperationActive: controller.scanning || controller.scanPhase !== 0
    readonly property var liveScanOverview: ({
         processed: root.scanChecked,
         displayCheckedKnown: root.scanDisplayCheckedKnown,
         eventChecked: Number(controller.scanChecked || 0),
         provisionalChecked: Number(root.controllerValue(
                                      "scanProvisionalCheckedCount", 0)) || 0,
         total: root.scanPlannedTotal,
         knownTotal: root.scanDiscoveredCandidates,
         totalFinal: root.scanPlannedTotalFinal,
         totalProvisional: root.scanPlannedTotalProvisional,
         remainingKnown: root.scanRemainingKnown,
        remainingLabel: root.scanRemainingKnown < 0
                         ? qsTr("counting…")
                         : root.scanPlannedTotalProvisional
                           ? qsTr("about %1").arg(
                                 controller.formatCountForUi(root.scanRemainingKnown))
                           : controller.formatCountForUi(root.scanRemainingKnown),
        etaLabel: root.formatScanEta(root.scanEstimatedRemainingMs),
        elapsedMs: root.scanElapsedMs,
        // Hash and device rates are retained as diagnostic samples while a
        // scan is pausing, paused, or resuming.  Keep that distinction in the
        // structured details model so the dialog cannot present them as live
        // throughput.
        ratesAreHistorical: root.scanOperationActive
                            && (Boolean(controller.scanPaused)
                                || Number(controller.scanPauseState || 0) === 1
                                || Number(controller.scanPauseState || 0) === 2
                                || Number(controller.scanPauseState || 0) === 3),
        validated: controller.scanValidatedCandidates,
        reused: controller.scanReusedHashes,
        contentHashed: controller.scanContentHashedFiles,
        filesPerSecond: controller.scanValidationFilesPerSecond,
        bytesHashed: controller.scanContentHashedBytes,
        hashMiBPerSecond: controller.scanHashMiBPerSecond,
        deviceMiBPerSecond: controller.scanDeviceReadMiBPerSecond,
        committedGroups: controller.duplicateGroupTotalCount
    })
    readonly property var liveScanPipeline: {
        const headState = root.displayRollingSlotState(
                            controller.scanRollingHeadSlotState,
                            controller.scanRollingHeadSlotStateCode)
        const preparedState = root.displayRollingSlotState(
                                controller.scanRollingPreparedSlotState,
                                controller.scanRollingPreparedSlotStateCode)
        return {
            head: headState.length > 0
                  ? (controller.scanRollingHeadSlotSequence > 0
                     ? qsTr("Slot %1 · %2")
                       .arg(controller.formatCountForUi(
                                controller.scanRollingHeadSlotSequence))
                       .arg(headState) : headState) : "",
            prepared: preparedState.length > 0
                      ? (controller.scanRollingPreparedSlotSequence > 0
                         ? qsTr("Slot %1 · %2")
                           .arg(controller.formatCountForUi(
                                    controller.scanRollingPreparedSlotSequence))
                           .arg(preparedState) : preparedState) : "",
            headCandidates: controller.scanRollingActiveCandidates,
            preparedCandidates: controller.scanRollingPreparedCandidates,
            sealedCandidates: controller.scanRollingSealedCandidates,
            validatedUncommitted: controller.scanRollingValidatedUncommitted,
             commitDurationMs: controller.scanRollingCommitDurationMs,
             commitMetricsValid: controller.scanRollingCommitMetricsValid,
             lastCompletedHeadSlotSequence:
                 controller.scanRollingLastCompletedHeadSlotSequence,
             writerQueueDelayMs: controller.scanRollingWriterQueueDelayMs,
             commitQueueDepth: root.controllerValue("scanRollingCommitQueueDepth", 0),
             producerBlockedOnCommitMs: root.controllerValue(
                                           "scanRollingProducerWaitMs",
                                           root.controllerValue(
                                               "scanRollingProducerBlockedOnCommitMs", 0)),
             overlapCoverage: root.controllerValue(
                                  "scanRollingCommitOverlapPercent",
                                  root.controllerValue("scanRollingOverlapCoverage", -1)),
             preparedBufferCapacity: root.controllerValue(
                                         "scanRollingPreparedCapacity",
                                         root.controllerValue(
                                             "scanRollingPreparedBufferCapacity", 0)),
            // The adaptive target is the next reservation target.  The
            // immutable sizes below are reported independently so a policy
            // transition cannot make a currently running slot appear to have
            // changed size.
            headReservedCandidates: controller.scanRollingHeadReservedCandidates,
            preparedReservedCandidates: controller.scanRollingPreparedReservedCandidates,
            discoveredCandidates: root.scanDiscoveredCandidates,
            plannedTotal: root.scanPlannedTotal,
            plannedTotalFinal: root.scanPlannedTotalFinal,
            plannedTotalProvisional: root.scanPlannedTotalProvisional,
            remainingKnown: root.scanRemainingKnown,
            activeValidationWorkers: controller.scanActiveValidationWorkers,
            contentReaderLimit: controller.scanContentReaderLimit,
            metadataUtilization: root.controllerValue("scanMetadataUtilization", {}),
            stageRowsPending: controller.scanStageRowsPending,
            nextTargetCandidates: controller.scanRollingAdaptiveTargetCandidates,
            adaptiveTargetCandidates: controller.scanRollingAdaptiveTargetCandidates,
            committedFilesPerSecond: controller.scanRollingCommittedFilesPerSecond,
            predictedWalBytes: controller.scanRollingPredictedWalBytes,
            predictedCandidateMemoryBytes:
                controller.scanRollingPredictedCandidateMemoryBytes,
            adaptiveDecisionReason: controller.scanRollingAdaptiveDecisionReason,
            adaptiveState: root.controllerValue("scanRollingAdaptiveState", ""),
            adaptiveStateCode: root.controllerValue("scanRollingAdaptiveStateCode", 0),
            evaluatedSlotCandidates: root.controllerValue(
                                         "scanRollingEvaluatedSlotCandidates", 0),
            waitReason: controller.scanWaitDetail.length > 0
                        ? controller.scanWaitDetail : root.compactScanWaitSummary,
            plateauReason: controller.scanPlateauReason,
            terminationReason: controller.scanTerminationReason,
            terminationLabel: controller.scanTerminationDescription,
            cancellationOrigin: controller.scanCancellationOrigin
        }
    }
    readonly property var liveScanScopeRows: {
        var rows = []
        for (var index = 0; index < controller.scanScopeProgress.length; ++index) {
            const scope = controller.scanScopeProgress[index]
            if (!scope.enabled)
                continue
            rows.push({ locator: scope.locator,
                        state: scope.state,
                        summary: root.detailedScopeSummary(scope) })
        }
        return rows
    }
    readonly property var liveScanVolumeRows: {
        var rows = []
        for (var index = 0; index < controller.scanVolumeProgress.length; ++index) {
            const volume = controller.scanVolumeProgress[index]
            const state = root.volumeSummaryData(volume)
            rows.push({
                label: volume.label || volume.volumeKey || qsTr("Volume"),
                summary: state.summary.length > 0 ? state.summary : qsTr("Active"),
                technicalDetails: state.technicalDetails,
                state: volume.state,
                live: state.live
            })
        }
        return rows
    }
    property string retainedScanTitle: ""
    property string retainedScanDiagnostics: ""
    property string retainedScanProgressBreakdown: ""
    property var retainedScanOverview: ({})
    property var retainedScanPipeline: ({})
    property var retainedScanScopeRows: []
    property var retainedScanVolumeRows: []
    property string retainedScanLatestCommitSummary: ""
    property string retainedScanFailureText: ""
    readonly property string scanDetailsFailureText: controller.scanning ? ""
        : terminalScanFailureAction.length > 0 ? terminalScanFailureAction
        : retainedScanFailureText

    function retainScanFailure() {
        // Read the controller's scanning state as well as the cached binding:
        // starting a scan clears history before all status signals settle.
        if (!controller.scanning && terminalScanFailureAction.length > 0)
            retainedScanFailureText = terminalScanFailureAction
    }

    onTerminalScanFailureActionChanged: {
        retainScanFailure()
        retainScanDiagnostics()
    }

    function scanDetailsDiagnostics() {
        const diagnostics = scanOperationActive ? currentScanDiagnostics()
                                                : retainedScanDiagnostics
        if (scanDetailsFailureText.length === 0)
            return diagnostics
        const failureSection = qsTr("Scan failure") + "\n" + scanDetailsFailureText
        return diagnostics.length > 0 ? failureSection + "\n\n" + diagnostics
                                      : failureSection
    }

    function cloneMap(source) {
        var copy = {}
        if (!source)
            return copy
        const keys = Object.keys(source)
        for (var index = 0; index < keys.length; ++index)
            copy[keys[index]] = source[keys[index]]
        return copy
    }

    function cloneRows(source) {
        var rows = []
        for (var index = 0; source && index < source.length; ++index)
            rows.push(root.cloneMap(source[index]))
        return rows
    }

    function adaptiveDiagnosticSection(pipeline) {
        if (!pipeline || Object.keys(pipeline).length === 0)
            return ""
        const count = function(key) {
            const value = pipeline[key]
            return value === undefined || value === null ? "—"
                                                         : controller.formatCountForUi(value)
        }
        const bytes = function(key) {
            const value = pipeline[key]
            return value === undefined || value === null ? "—"
                                                         : controller.formatBytesForUi(value)
        }
        var lines = []
        lines.push(qsTr("Adaptive mode: %1 · Evaluated slot: %2 · Head reserved: %3 · Prepared reserved: %4 · Next target: %5")
                   .arg(pipeline.adaptiveState || qsTr("Normal 4,096"))
                   .arg(count("evaluatedSlotCandidates"))
                   .arg(count("headReservedCandidates"))
                   .arg(count("preparedReservedCandidates"))
                   .arg(count("nextTargetCandidates")))
        lines.push(qsTr("Committed rate: %1 files/s · Predicted WAL: %2 · Predicted slot memory: %3")
                   .arg(Number(pipeline.committedFilesPerSecond || 0).toLocaleString(
                            Qt.locale(), "f", 1))
                   .arg(bytes("predictedWalBytes"))
                   .arg(bytes("predictedCandidateMemoryBytes")))
        if (pipeline.adaptiveDecisionReason)
            lines.push(qsTr("Adaptive decision: %1").arg(pipeline.adaptiveDecisionReason))
        return lines.join("\n")
    }

    function currentScanDiagnostics() {
        var sections = []
        if (operationFullDetail.length > 0
                && operationFullDetail !== terminalScanFailureAction)
            sections.push(qsTr("Work and pipeline") + "\n" + operationFullDetail)
        var progressDetails = operationProgressBreakdown.length > 0
                ? operationProgressBreakdown : retainedScanProgressBreakdown
        if (progressDetails.length > 0)
            sections.push(qsTr("Locations and volumes") + "\n" + progressDetails)
        const volumeRows = scanOperationActive && liveScanVolumeRows.length > 0
                ? liveScanVolumeRows : retainedScanVolumeRows
        var volumeTechnicalDetails = []
        for (var volumeIndex = 0;
             volumeIndex < volumeRows.length;
             ++volumeIndex) {
            const row = volumeRows[volumeIndex]
            if (!row || !row.technicalDetails || String(row.technicalDetails).length === 0)
                continue
            volumeTechnicalDetails.push(qsTr("%1 — %2")
                                        .arg(row.label || qsTr("Volume"))
                                        .arg(String(row.technicalDetails)))
        }
        if (volumeTechnicalDetails.length > 0)
            sections.push(qsTr("Volume technical details") + "\n"
                          + volumeTechnicalDetails.join("\n"))
        const pipeline = scanOperationActive ? liveScanPipeline : retainedScanPipeline
        const adaptiveDetails = root.adaptiveDiagnosticSection(pipeline)
        if (adaptiveDetails.length > 0)
            sections.push(qsTr("Adaptive rolling slots") + "\n" + adaptiveDetails)
        if (controller.lastScanCommitSummary.length > 0)
            sections.push(qsTr("Latest committed result") + "\n"
                          + controller.lastScanCommitSummary)
        return sections.join("\n\n")
    }

    function retainScanDiagnostics() {
        if (!scanOperationActive)
            return
        if (operationProgressBreakdown.length > 0)
            retainedScanProgressBreakdown = operationProgressBreakdown
        retainedScanTitle = operationTitle
        retainedScanDiagnostics = currentScanDiagnostics()
        retainedScanOverview = root.cloneMap(liveScanOverview)
        retainedScanPipeline = root.cloneMap(liveScanPipeline)
        // A cancel resets live progress to empty before the scan ends: keep the last rows.
        if (liveScanScopeRows.length > 0)
            retainedScanScopeRows = root.cloneRows(liveScanScopeRows)
        if (liveScanVolumeRows.length > 0)
            retainedScanVolumeRows = root.cloneRows(liveScanVolumeRows)
        retainedScanLatestCommitSummary = controller.lastScanCommitSummary
    }

    onScanOperationActiveChanged: {
        if (scanOperationActive) {
            retainedScanTitle = ""
            retainedScanDiagnostics = ""
            retainedScanProgressBreakdown = ""
            retainedScanOverview = ({})
            retainedScanPipeline = ({})
            retainedScanScopeRows = []
            retainedScanVolumeRows = []
            retainedScanLatestCommitSummary = ""
            retainedScanFailureText = ""
            retainScanDiagnostics()
        } else if (Object.keys(retainedScanPipeline).length > 0) {
            var pipeline = root.cloneMap(retainedScanPipeline)
            pipeline.terminationReason = controller.scanTerminationReason
            pipeline.terminationLabel = controller.scanTerminationDescription
            pipeline.cancellationOrigin = controller.scanCancellationOrigin
            retainedScanPipeline = pipeline
            // The retained snapshot is history: no live ETA, no location still "Scanning".
            const overview = root.cloneMap(retainedScanOverview)
            overview.etaLabel = scanDetailsDialog.emptyValue
            // Nothing is counting any more: an open plan's remaining count stays unknown.
            if (Number(overview.remainingKnown) < 0)
                overview.remainingLabel = scanDetailsDialog.emptyValue
            overview.terminal = true
            retainedScanOverview = overview
            // ScanTerminationReason Completed (1) and PartialCoverage (2, the end was reached but
            // some folders were rejected) finished their walk; anything else stopped early.
            const reason = Number(controller.scanTerminationReason || 0)
            const finished = reason === 1 || reason === 2
            const scopeRows = root.cloneRows(retainedScanScopeRows)
            for (let index = 0; index < scopeRows.length; ++index) {
                const scopeState = scopeRows[index].state
                if (scopeState !== "deferred" && scopeState !== "attention")
                    scopeRows[index].summary = scopeState === "complete" || finished
                            ? qsTr("Done") : qsTr("Stopped")
            }
            retainedScanScopeRows = scopeRows
            const volumeRows = root.cloneRows(retainedScanVolumeRows)
            for (let volumeIndex = 0; volumeIndex < volumeRows.length; ++volumeIndex) {
                if (volumeRows[volumeIndex].live)
                    volumeRows[volumeIndex].summary =
                            volumeRows[volumeIndex].state === "complete" || finished
                            ? qsTr("Done") : qsTr("Stopped")
            }
            retainedScanVolumeRows = volumeRows
        }
    }
    onOperationFullDetailChanged: retainScanDiagnostics()
    onOperationProgressBreakdownChanged: retainScanDiagnostics()
    onOperationTitleChanged: retainScanDiagnostics()
    onLiveScanOverviewChanged: retainScanDiagnostics()
    onLiveScanPipelineChanged: retainScanDiagnostics()
    onLiveScanScopeRowsChanged: retainScanDiagnostics()
    onLiveScanVolumeRowsChanged: retainScanDiagnostics()
    readonly property string firstDeferredVolumeKey: {
        for (var index = 0; index < controller.scanVolumeProgress.length; ++index) {
            var volume = controller.scanVolumeProgress[index]
            if (volume.deferred && volume.volumeKey && volume.volumeKey.length > 0)
                return volume.volumeKey
        }
        return ""
    }
    readonly property bool operationVisible: controller.scanning
                                                 || controller.scanPhase !== 0
                                                 || (controller.scanStartPhase !== undefined
                                                     && controller.scanStartPhase !== 0)
                                                 || controller.scanIndexResetRequired
                                                 || controller.scanIndexResetInProgress
                                                 || root.automaticMaintenanceNeedsAttention
                                                 || root.manualCacheVerificationActive
                                                 || controller.trashOperationInProgress
                                                || controller.hasDeferredScanVolumes
                                                || controller.partialResultsAvailable
                                                || controller.showingPreviousResults
                                                || root.retainedScanDiagnostics.length > 0
                                                || root.retainedScanFailureText.length > 0
                                                || (controller.statusMessage.length > 0
                                                    && controller.statusMessage !== "Ready"
                                                    && controller.statusMessage.indexOf("Ready.") !== 0)

    onClosing: function(close) {
        close.accepted = false
        if (root.controller.shutdownReady) {
            close.accepted = true
            return
        }
        if (root.controller.shutdownPhase !== 0) {
            controlledShutdownDialog.open()
            return
        }
        if (root.tray.minimizeToTray && root.tray.hideToTray())
            return
        root.controller.requestApplicationExit()
    }

    Shortcut {
        sequence: "F5"
        enabled: root.controller.canRequestScanStart !== undefined
                 ? root.controller.canRequestScanStart
                 : !root.controller.scanning
                   && root.controller.scanPhase === 0
                   && !root.controller.trashOperationInProgress
                   && !root.controller.scanIndexResetRequired
                   && !root.controller.scanIndexResetInProgress
                   && root.controller.enabledScopes.length > 0
        onActivated: root.controller.startScan()
    }

    Shortcut {
        sequence: "Ctrl+P"
        enabled: root.controller.scanning
                 && (root.controller.scanPauseState === 0
                     || root.controller.scanPauseState === 1
                     || root.controller.scanPauseState === 2)
        onActivated: {
            if (root.controller.scanPauseState === 1
                    || root.controller.scanPauseState === 2)
                root.controller.resumeScan()
            else if (root.controller.scanPauseState === 0)
                root.controller.pauseScan()
        }
    }

    NativeDialogs.FolderDialog {
        id: addScopeDialog
        title: qsTr("Choose a folder or drive to scan")
        onAccepted: root.controller.addScopeUrl(selectedFolder)
    }

    NativeDialogs.FolderDialog {
        id: addExcludedScopeDialog
        title: qsTr("Choose a folder to skip")
        onAccepted: root.controller.addExcludedScopeUrl(selectedFolder)
    }

    NativeDialogs.FolderDialog {
        id: databaseFolderDialog
        title: qsTr("Choose a folder for saved scan data")
        onAccepted: {
            root.databaseCandidateSelectionPending = true
            root.controller.validateDatabaseDirectoryUrl(selectedFolder)
        }
        onRejected: root.databaseCandidateSelectionPending = false
    }

    DatabaseLocationRecoveryDialog {
        id: databaseLocationRecoveryDialog
        controller: root.controller
        onRequestDatabaseFolderPicker: databaseFolderDialog.open()
        onRequestReturnDatabaseToDefault: root.requestReturnDatabaseToDefault()
    }

    DatabaseDecisionDialog {
        id: databaseDecisionDialog
        controller: root.controller
    }

    SettingsDialog {
        id: settingsDialog
        controller: root.controller
        minimizeToTray: root.tray.minimizeToTray
        trayAvailable: root.tray.trayAvailable
        onMinimizeToTrayToggled: function(enabled) {
            root.tray.minimizeToTray = enabled
        }
        onRequestDatabaseFolderPicker: databaseFolderDialog.open()
        onRequestReturnDatabaseToDefault: root.requestReturnDatabaseToDefault()
        onRequestResetScanCache: resetScanCacheDialog.open()
        onRequestOpenScanIssues: function(scope) {
            scanIssuesDialog.openForRetainedScope(scope)
        }
        onRequestOpenUnresolvedTrashHistory: unresolvedTrashHistoryDialog.open()
        onRequestRejectDatabaseDecision: {
            if (databaseDecisionDialog.visible)
                databaseDecisionDialog.reject()
        }
    }

    ScanIssuesDialog {
        id: scanIssuesDialog
        controller: root.controller
    }

    CacheHealthDialog {
        id: cacheHealthDialog
        controller: root.controller
    }

    ScanDetailsDialog {
        id: scanDetailsDialog
        controller: root.controller
        scanTitle: root.scanOperationActive ? root.operationTitle : root.retainedScanTitle
        terminalFailureText: root.scanDetailsFailureText
        diagnosticText: root.scanDetailsDiagnostics()
        latestCommitSummary: root.scanOperationActive
                             ? root.controller.lastScanCommitSummary
                             : root.retainedScanLatestCommitSummary
        overview: root.scanOperationActive ? root.liveScanOverview
                                           : root.retainedScanOverview
        pipeline: root.scanOperationActive ? root.liveScanPipeline
                                           : root.retainedScanPipeline
        // A cancel empties the live rows while the scan still winds down: show the kept ones.
        scopeRows: root.scanOperationActive && root.liveScanScopeRows.length > 0
                   ? root.liveScanScopeRows : root.retainedScanScopeRows
        volumeRows: root.scanOperationActive && root.liveScanVolumeRows.length > 0
                    ? root.liveScanVolumeRows : root.retainedScanVolumeRows
    }

    Dialog {
        id: applicationExitGuardDialog
        objectName: "applicationExitGuardDialog"
        parent: Overlay.overlay
        modal: true
        closePolicy: Popup.CloseOnEscape
        standardButtons: Dialog.NoButton
        width: Math.min(580, parent ? parent.width - 32 : 580)
        x: parent ? Math.round((parent.width - width) / 2) : 0
        y: parent ? Math.round((parent.height - height) / 2) : 0
        title: qsTr("Quit while saving?")

        footer: RowLayout {
            spacing: FluentTheme.space8
            Item { Layout.fillWidth: true }
            FluentButton {
                id: keepApplicationRunningButton
                objectName: "keepApplicationRunningButton"
                text: qsTr("Keep running")
                kind: "primary"
                focus: applicationExitGuardDialog.visible
                accessibleDescription: qsTr("Keep the app running")
                onClicked: applicationExitGuardDialog.close()
            }
            FluentButton {
                objectName: "quitApplicationSafelyButton"
                text: qsTr("Quit safely")
                kind: "danger"
                accessibleDescription: qsTr("Save progress, then quit")
                onClicked: {
                    applicationExitGuardDialog.close()
                    root.controller.beginControlledShutdown()
                }
            }
        }

        contentItem: ColumnLayout {
            width: applicationExitGuardDialog.width - FluentTheme.space16 * 2
            spacing: FluentTheme.space12

            Text {
                Layout.fillWidth: true
                text: qsTr("The app is still saving your progress.")
                color: FluentTheme.textPrimary
                font.family: FluentTheme.strongFontFamily
                font.pixelSize: 14
                wrapMode: Text.Wrap
                Accessible.name: text
            }

            Repeater {
                model: root.controller.closeGuardReasons
                delegate: Text {
                    required property string modelData
                    Layout.fillWidth: true
                    text: qsTr("• %1").arg(modelData)
                    color: FluentTheme.textSecondary
                    font.family: FluentTheme.fontFamily
                    wrapMode: Text.Wrap
                    Accessible.name: modelData
                }
            }

            Text {
                Layout.fillWidth: true
                text: qsTr("Quit safely saves your progress first. Your files are not affected.")
                color: FluentTheme.warning
                font.family: FluentTheme.fontFamily
                wrapMode: Text.Wrap
                Accessible.name: text
            }
        }
    }

    Dialog {
        id: controlledShutdownDialog
        objectName: "controlledShutdownDialog"
        parent: Overlay.overlay
        modal: true
        closePolicy: Popup.NoAutoClose
        standardButtons: Dialog.NoButton
        visible: root.controller.shutdownPhase === 1
                 || root.controller.shutdownPhase === 2
                 || root.controller.shutdownPhase === 4
        width: Math.min(520, parent ? parent.width - 32 : 520)
        x: parent ? Math.round((parent.width - width) / 2) : 0
        y: parent ? Math.round((parent.height - height) / 2) : 0
        title: qsTr("Stopping safely")

        contentItem: ColumnLayout {
            width: controlledShutdownDialog.width - FluentTheme.space16 * 2
            spacing: FluentTheme.space12
            BusyIndicator {
                Layout.alignment: Qt.AlignHCenter
                running: controlledShutdownDialog.visible
                Accessible.name: qsTr("Stopping safely")
            }
            Text {
                objectName: "controlledShutdownStatusText"
                Layout.fillWidth: true
                text: root.controller.shutdownStatus
                color: FluentTheme.textPrimary
                font.family: FluentTheme.fontFamily
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
                Accessible.name: text
            }

            Text {
                objectName: "controlledShutdownWaitOwnerText"
                Layout.fillWidth: true
                visible: root.controller.shutdownWaitOwnerLabel !== undefined
                         && String(root.controller.shutdownWaitOwnerLabel).length > 0
                text: root.controller.shutdownWaitOwnerLabel === undefined
                      ? "" : qsTr("Waiting for: %1").arg(root.controller.shutdownWaitOwnerLabel)
                color: FluentTheme.textSecondary
                font.family: FluentTheme.strongFontFamily
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
                Accessible.name: text
            }

            Text {
                objectName: "controlledShutdownElapsedText"
                Layout.fillWidth: true
                text: root.controller.shutdownElapsedMs === undefined
                      ? "" : qsTr("Elapsed: %1 s").arg(
                                Math.floor(Number(root.controller.shutdownElapsedMs) / 1000))
                color: FluentTheme.textSecondary
                font.family: FluentTheme.fontFamily
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
                Accessible.name: text
            }

            ColumnLayout {
                objectName: "controlledShutdownBlockerDetails"
                Layout.fillWidth: true
                spacing: FluentTheme.space4
                visible: root.controller.shutdownBlockerDetails !== undefined
                         && root.controller.shutdownBlockerDetails.length > 0

                Repeater {
                    model: root.controller.shutdownBlockerDetails === undefined
                           ? [] : root.controller.shutdownBlockerDetails
                    delegate: Text {
                        required property string modelData
                        Layout.fillWidth: true
                        text: qsTr("• %1").arg(modelData)
                        color: FluentTheme.textSecondary
                        font.family: FluentTheme.fontFamily
                        wrapMode: Text.Wrap
                        Accessible.name: modelData
                    }
                }
            }

            Text {
                objectName: "controlledShutdownForceHintText"
                Layout.fillWidth: true
                visible: root.controller.shutdownForceExitAvailable === true
                text: qsTr("This is taking longer than usual. You can quit now; unfinished work is restored next time.")
                color: FluentTheme.warning
                font.family: FluentTheme.fontFamily
                wrapMode: Text.Wrap
                Accessible.name: text
            }
        }

        footer: ColumnLayout {
            width: controlledShutdownDialog.width - FluentTheme.space16 * 2
            spacing: FluentTheme.space8

            FluentButton {
                id: keepAppOpenDuringShutdownButton
                objectName: "keepAppOpenDuringShutdownButton"
                Layout.fillWidth: true
                text: qsTr("Keep app open")
                kind: "primary"
                enabled: root.controller.shutdownCancelAvailable === undefined
                         ? false : root.controller.shutdownCancelAvailable
                focus: controlledShutdownDialog.visible
                       && root.controller.shutdownCancelAvailable === true
                accessibleDescription: qsTr("Cancel quitting and keep the app open")
                onClicked: {
                    root.controller.cancelControlledShutdown()
                    controlledShutdownDialog.close()
                }
            }

            FluentButton {
                id: forceApplicationExitButton
                objectName: "forceApplicationExitButton"
                Layout.fillWidth: true
                visible: root.controller.shutdownForceExitAvailable === true
                text: qsTr("Quit now")
                kind: "danger"
                accessibleDescription: qsTr("Quit without waiting")
                onClicked: forceApplicationExitDialog.open()
            }
        }
    }

    Dialog {
        id: forceApplicationExitDialog
        objectName: "forceApplicationExitDialog"
        parent: Overlay.overlay
        modal: true
        closePolicy: Popup.CloseOnEscape
        standardButtons: Dialog.NoButton
        width: Math.min(520, parent ? parent.width - 32 : 520)
        x: parent ? Math.round((parent.width - width) / 2) : 0
        y: parent ? Math.round((parent.height - height) / 2) : 0
        title: qsTr("Quit without waiting?")

        contentItem: ColumnLayout {
            width: forceApplicationExitDialog.width - FluentTheme.space16 * 2
            spacing: FluentTheme.space12
            Text {
                Layout.fillWidth: true
                text: qsTr("Still waiting for %1. If you quit now, unfinished work is restored next time you open the app.")
                      .arg(root.controller.shutdownWaitOwnerLabel === undefined
                           ? qsTr("current work") : root.controller.shutdownWaitOwnerLabel)
                color: FluentTheme.textPrimary
                font.family: FluentTheme.fontFamily
                wrapMode: Text.Wrap
                Accessible.name: text
            }
            Text {
                Layout.fillWidth: true
                text: qsTr("Your files are not affected.")
                color: FluentTheme.warning
                font.family: FluentTheme.fontFamily
                wrapMode: Text.Wrap
                Accessible.name: text
            }
        }

        footer: ColumnLayout {
            width: forceApplicationExitDialog.width - FluentTheme.space16 * 2
            spacing: FluentTheme.space8
            FluentButton {
                id: keepWaitingForSafeExitButton
                objectName: "keepWaitingForSafeExitButton"
                Layout.fillWidth: true
                text: qsTr("Keep waiting")
                kind: "primary"
                focus: forceApplicationExitDialog.visible
                accessibleDescription: qsTr("Keep waiting for the app to finish saving")
                onClicked: forceApplicationExitDialog.close()
            }
            FluentButton {
                id: confirmForceApplicationExitButton
                objectName: "confirmForceApplicationExitButton"
                Layout.fillWidth: true
                text: qsTr("Quit now")
                kind: "danger"
                enabled: root.controller.shutdownForceExitAvailable === true
                accessibleDescription: qsTr("Quit now. Unfinished work is restored next time.")
                onClicked: {
                    forceApplicationExitDialog.close()
                    root.controller.forceControlledShutdown()
                }
            }
        }
    }

    Dialog {
        id: restartScanConfirmDialog
        objectName: "restartScanConfirmDialog"
        parent: Overlay.overlay
        modal: true
        closePolicy: Popup.CloseOnEscape
        standardButtons: Dialog.NoButton
        width: Math.min(520, parent ? parent.width - 32 : 520)
        x: parent ? Math.round((parent.width - width) / 2) : 0
        y: parent ? Math.round((parent.height - height) / 2) : 0
        title: qsTr("Start the scan over?")

        footer: RowLayout {
            spacing: FluentTheme.space8
            Item { Layout.fillWidth: true }
            FluentButton {
                id: keepScanProgressButton
                objectName: "keepScanProgressButton"
                text: qsTr("Keep progress")
                kind: "primary"
                focus: restartScanConfirmDialog.visible
                accessibleDescription: qsTr("Keep the saved scan progress")
                onClicked: restartScanConfirmDialog.close()
            }
            FluentButton {
                objectName: "confirmRestartScanButton"
                text: qsTr("Start over")
                kind: "danger"
                accessibleDescription: qsTr("Discard saved scan progress and scan every folder again")
                onClicked: {
                    restartScanConfirmDialog.close()
                    root.controller.restartScan()
                }
            }
        }

        contentItem: ColumnLayout {
            width: restartScanConfirmDialog.width - FluentTheme.space16 * 2
            spacing: FluentTheme.space12

            Text {
                Layout.fillWidth: true
                text: qsTr("Saved scan progress is discarded and every folder is scanned again from the start.")
                color: FluentTheme.textPrimary
                font.family: FluentTheme.fontFamily
                wrapMode: Text.Wrap
                Accessible.name: text
            }
            Text {
                Layout.fillWidth: true
                text: qsTr("Unchanged files are not read again. Your files are not affected.")
                color: FluentTheme.warning
                font.family: FluentTheme.fontFamily
                wrapMode: Text.Wrap
                Accessible.name: text
            }
        }
    }

    Dialog {
        id: scanIndexResetDialog
        objectName: "scanIndexResetDialog"
        property bool automaticPromptSuppressed: false
        parent: Overlay.overlay
        implicitWidth: 540
        x: Math.round((parent.width - width) / 2)
        y: Math.round((parent.height - height) / 2)
        title: qsTr("Clear saved scan data?")
        modal: true
        standardButtons: Dialog.Yes | Dialog.No
        closePolicy: Popup.CloseOnEscape
        onAccepted: {
            automaticPromptSuppressed = true
            root.controller.confirmScanIndexReset()
        }
        onRejected: {
            automaticPromptSuppressed = true
            root.controller.declineScanIndexReset()
        }

        contentItem: ColumnLayout {
            width: 492
            spacing: FluentTheme.space12

            Text {
                Layout.fillWidth: true
                text: qsTr("To keep scanning, %1 of saved scan data needs to be cleared once.")
                      .arg(root.controller.formatBytesForUi(root.controller.scanIndexCacheBytes))
                color: FluentTheme.textPrimary
                font.family: FluentTheme.strongFontFamily
                font.pixelSize: 14
                wrapMode: Text.Wrap
            }

            Text {
                Layout.fillWidth: true
                text: qsTr("Your files and settings are not affected. If you choose No, scanning and cleanup stay off until you clear it.")
                color: FluentTheme.textSecondary
                font.family: FluentTheme.fontFamily
                font.pixelSize: 12
                wrapMode: Text.Wrap
            }
        }
    }

    Dialog {
        id: resetScanCacheDialog
        objectName: "resetScanCacheDialog"
        parent: Overlay.overlay
        implicitWidth: 560
        x: Math.round((parent.width - width) / 2)
        y: Math.round((parent.height - height) / 2)
        title: qsTr("Clear saved scan data?")
        modal: true
        standardButtons: Dialog.Yes | Dialog.No
        closePolicy: Popup.CloseOnEscape
        onAccepted: root.controller.resetScanCache()

        contentItem: ColumnLayout {
            width: 512
            spacing: FluentTheme.space12

            Text {
                Layout.fillWidth: true
                text: qsTr("This clears saved scan results. Your files are not affected.")
                color: FluentTheme.textPrimary
                font.family: FluentTheme.strongFontFamily
                font.pixelSize: 14
                wrapMode: Text.Wrap
            }

            Text {
                Layout.fillWidth: true
                text: qsTr("Your folders and settings are kept. Run a new scan to find duplicates again.")
                color: FluentTheme.textSecondary
                font.family: FluentTheme.fontFamily
                font.pixelSize: 12
                wrapMode: Text.Wrap
            }
        }
    }

    Connections {
        target: root.controller
        function onExitRequested() {
            root.handleApplicationExitRequest()
        }
        function onScanCommitSummaryChanged() {
            root.retainScanDiagnostics()
        }
        function onScanIndexResetStateChanged() {
            if (root.controller.scanIndexResetRequired
                    && !root.controller.scanIndexResetInProgress
                    && !scanIndexResetDialog.automaticPromptSuppressed)
                scanIndexResetDialog.open()
            else
                scanIndexResetDialog.close()
        }
        function onScanCacheResetReviewChanged() {
            if (root.controller.scanCacheResetReviewRequired === true) {
                cacheHealthDialog.close()
                root.focusScanCacheLocationReview()
            }
        }
    }

    Component.onCompleted: {
        root.retainScanFailure()
        if (root.controller.scanIndexResetRequired
                && !root.controller.scanIndexResetInProgress
                && !scanIndexResetDialog.automaticPromptSuppressed)
            scanIndexResetDialog.open()
        if (root.controller.scanCacheResetReviewRequired === true)
            root.focusScanCacheLocationReview()
    }

    Dialog {
        id: trashConfirmDialog
        objectName: "trashConfirmDialog"
        parent: Overlay.overlay
        implicitWidth: 480
        x: Math.round((parent.width - width) / 2)
        y: Math.round((parent.height - height) / 2)
        title: qsTr("Move marked files to Recycle Bin?")
        modal: true
        standardButtons: Dialog.Ok | Dialog.Cancel
        closePolicy: Popup.CloseOnEscape
        onAccepted: root.controller.moveMarkedToTrash()

        contentItem: ColumnLayout {
            width: 432
            spacing: FluentTheme.space12

            Text {
                Layout.fillWidth: true
                text: qsTr("Move %1 file(s) to the Recycle Bin?")
                      .arg(root.controller.formatCountForUi(
                               root.controller.markedForTrashCount))
                color: FluentTheme.textPrimary
                font.family: FluentTheme.strongFontFamily
                font.pixelSize: 14
                wrapMode: Text.Wrap
            }

            Text {
                Layout.fillWidth: true
                text: qsTr("Files go to the Recycle Bin. Each one is checked again first, and one copy is always kept.")
                color: FluentTheme.textSecondary
                font.family: FluentTheme.fontFamily
                font.pixelSize: 12
                wrapMode: Text.Wrap
            }
        }
    }

    Dialog {
        id: unresolvedTrashHistoryDialog
        objectName: "unresolvedTrashHistoryDialog"
        parent: Overlay.overlay
        implicitWidth: 560
        x: Math.round((parent.width - width) / 2)
        y: Math.round((parent.height - height) / 2)
        modal: true
        padding: FluentTheme.space16
        standardButtons: Dialog.NoButton
        closePolicy: Popup.CloseOnEscape

        background: Rectangle {
            color: FluentTheme.surface
            radius: FluentTheme.surfaceRadius
            border.color: FluentTheme.stroke
            border.width: 1
        }

        header: Rectangle {
            implicitHeight: 64
            color: FluentTheme.surfaceSecondary
            radius: FluentTheme.surfaceRadius

            Text {
                anchors.fill: parent
                anchors.margins: FluentTheme.space16
                text: qsTr("Review Recycle Bin history?")
                color: FluentTheme.textPrimary
                font.family: FluentTheme.strongFontFamily
                font.pixelSize: 18
                wrapMode: Text.Wrap
                verticalAlignment: Text.AlignVCenter
            }
        }

        footer: Rectangle {
            implicitHeight: 68
            color: FluentTheme.surfaceSecondary
            radius: FluentTheme.surfaceRadius

            RowLayout {
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                anchors.rightMargin: FluentTheme.space16
                spacing: FluentTheme.space8

                FluentButton {
                    objectName: "cancelTrashHistoryButton"
                    text: qsTr("Cancel")
                    accessibleDescription: qsTr("Close without changes")
                    onClicked: unresolvedTrashHistoryDialog.reject()
                }

                FluentButton {
                    objectName: "confirmTrashHistoryButton"
                    text: qsTr("Check and continue")
                    kind: "danger"
                    enabled: root.controller.canAcknowledgeUnresolvedTrashHistory
                    accessibleDescription: qsTr("Check the history and continue")
                    onClicked: {
                        if (settingsDialog.visible)
                            settingsDialog.recoveryReviewRequested = true
                        unresolvedTrashHistoryDialog.accept()
                        root.controller.acknowledgeUnresolvedTrashHistory()
                    }
                }
            }
        }

        contentItem: ColumnLayout {
            width: 512
            spacing: FluentTheme.space12

            Text {
                Layout.fillWidth: true
                text: qsTr("The app isn't sure what happened to %1 file(s) sent to the Recycle Bin earlier. Continuing checks them again.")
                      .arg(root.controller.formatCountForUi(
                               root.controller.unresolvedTrashHistoryCount))
                color: FluentTheme.textPrimary
                font.family: FluentTheme.strongFontFamily
                font.pixelSize: 14
                wrapMode: Text.Wrap
            }

            Text {
                Layout.fillWidth: true
                text: qsTr("No files are deleted. A file may be put back if it's still waiting to be moved.")
                color: FluentTheme.textSecondary
                font.family: FluentTheme.fontFamily
                font.pixelSize: 12
                wrapMode: Text.Wrap
            }

            Text {
                Layout.fillWidth: true
                text: qsTr("If something can't be checked, cleanup stays paused until it's resolved.")
                color: FluentTheme.warning
                font.family: FluentTheme.fontFamily
                font.pixelSize: 12
                wrapMode: Text.Wrap
            }
        }
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        // Command bar: scan commands on the left, destinations on the right.
        // The window title already names the app, so the bar carries no title.
        Rectangle {
            id: titleCommandBar
            objectName: "titleCommandBar"
            // Below this width the labelled secondary commands overflow the
            // window; they collapse to icons (text stays name and tooltip).
            readonly property bool compactSecondaryCommands: width < 1400
            Layout.fillWidth: true
            Layout.preferredHeight: FluentTheme.commandBarHeight
            color: FluentTheme.canvas

            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: FluentTheme.space12
                anchors.rightMargin: FluentTheme.space12
                spacing: FluentTheme.space4

                FluentButton {
                    id: startScanButton
                    objectName: "startScanButton"
                    visible: !root.controller.scanning
                    iconGlyph: FluentTheme.glyphPlay
                    text: root.controller.scanStartPhase !== undefined
                          && root.controller.scanStartPhase > 0
                          && root.controller.scanStartPhase < 6
                          ? qsTr("Preparing scan...")
                          : root.controller.scanKind === 1
                          ? qsTr("Resume scan")
                          : root.controller.scanKind === 2
                            ? qsTr("Scan changes")
                            : root.controller.scanKind === 3
                              ? qsTr("Rescan folders")
                              : qsTr("Start scan")
                    kind: "primary"
                    enabled: root.controller.canRequestScanStart !== undefined
                             ? root.controller.canRequestScanStart
                             : !root.controller.trashOperationInProgress
                               && root.controller.scanPhase === 0
                               && !root.controller.scanIndexResetRequired
                               && !root.controller.scanIndexResetInProgress
                               && root.controller.enabledScopes.length > 0
                    accessibleDescription: root.controller.scanStartBlockReason !== undefined
                                           && root.controller.scanStartBlockReason.length > 0
                                           ? root.controller.scanStartBlockReason
                                           : root.controller.enabledScopes.length === 0
                                           ? qsTr("Add a folder to scan first")
                                           : root.controller.scanIndexResetRequired
                                             ? qsTr("Clear saved scan data first")
                                             : root.controller.scanKind === 1
                                               ? qsTr("Continue where the last scan stopped")
                                               : root.controller.scanKind === 2
                                                 ? qsTr("Check only what changed since the last scan")
                                                 : root.controller.scanKind === 3
                                                   ? qsTr("Scan the affected folders again")
                                                   : qsTr("Scan all your folders for duplicates")
                    onClicked: root.controller.startScan()
                }

                FluentButton {
                    objectName: "restartScanButton"
                    visible: !root.controller.scanning && root.controller.scanKind === 1
                    iconGlyph: FluentTheme.glyphRefresh
                    text: qsTr("Restart scan")
                    kind: "standard"
                    enabled: startScanButton.enabled
                    accessibleDescription: root.controller.scanStartBlockReason !== undefined
                                           && root.controller.scanStartBlockReason.length > 0
                                           ? root.controller.scanStartBlockReason
                                           : qsTr("Start over and scan all your folders again")
                    onClicked: restartScanConfirmDialog.open()
                }

                FluentButton {
                    objectName: "pauseResumeButton"
                    visible: root.controller.scanning
                    iconGlyph: root.controller.scanPauseState === 0
                               ? FluentTheme.glyphPause : FluentTheme.glyphPlay
                    text: root.controller.scanPauseState === 1
                          ? qsTr("Resume")
                          : root.controller.scanPauseState === 2
                            ? qsTr("Resume")
                            : root.controller.scanPauseState === 3
                              ? qsTr("Resuming...")
                              : qsTr("Pause")
                    kind: "standard"
                    enabled: root.controller.scanPauseState === 0
                             || root.controller.scanPauseState === 1
                             || root.controller.scanPauseState === 2
                    accessibleDescription: root.controller.scanPauseState === 1
                                           ? qsTr("Keep scanning")
                                           : root.controller.scanPauseState === 2
                                             ? qsTr("Continue scanning")
                                             : root.controller.scanPauseState === 3
                                               ? qsTr("Resuming the scan")
                                               : qsTr("Pause the scan")
                    onClicked: {
                        if (root.controller.scanPauseState === 1
                                || root.controller.scanPauseState === 2)
                            root.controller.resumeScan()
                        else if (root.controller.scanPauseState === 0)
                            root.controller.pauseScan()
                    }
                }

                FluentButton {
                    objectName: "cancelScanButton"
                    visible: root.controller.scanning
                    iconGlyph: FluentTheme.glyphCancel
                    text: qsTr("Cancel")
                    kind: "standard"
                    enabled: !root.controller.trashOperationInProgress
                    accessibleDescription: qsTr("Stop the scan. Results found so far are kept.")
                    onClicked: root.controller.cancelScan()
                }

                Item {
                    Layout.fillWidth: true
                }

                FluentButton {
                    objectName: "resetScanIndexButton"
                    visible: root.controller.scanIndexResetRequired
                    text: qsTr("Clear saved scan data")
                    kind: "primary"
                    enabled: !root.controller.scanIndexResetInProgress
                             && !root.controller.databaseInitializing
                    accessibleDescription: qsTr("Clear saved scan data so you can keep scanning")
                    onClicked: {
                        scanIndexResetDialog.automaticPromptSuppressed = false
                        scanIndexResetDialog.open()
                    }
                }

                FluentButton {
                    objectName: "unmarkAllButton"
                    text: qsTr("Unmark all")
                    kind: "subtle"
                    enabled: root.controller.canEditTrashMarks
                             && (root.controller.markedForTrashCount > 0
                                 || root.controller.bulkMarkInProgress
                                 || root.controller.groupVerificationInProgress)
                    accessibleDescription: qsTr("Unmark all files in every group")
                    onClicked: {
                        groupsPane.preserveScrollPosition()
                        root.controller.clearMarkedForTrashEverywhere()
                    }
                }

                FluentButton {
                    objectName: "scanIssuesButton"
                    iconGlyph: FluentTheme.glyphWarning
                    iconOnly: titleCommandBar.compactSecondaryCommands
                    text: root.controller.directoryIssueActiveCount > 0
                          ? qsTr("Problems (%1)")
                            .arg(root.controller.formatCountForUi(root.controller.directoryIssueActiveCount))
                          : qsTr("Problems")
                    kind: root.controller.directoryIssueActiveCount > 0
                          ? "standard" : "subtle"
                    accessibleDescription: root.controller.directoryIssueActiveCount > 0
                        ? qsTr("See files and folders that couldn't be checked")
                        : qsTr("No problems found")
                    onClicked: scanIssuesDialog.open()
                }

                FluentButton {
                    objectName: "cacheHealthButton"
                    iconGlyph: FluentTheme.glyphHealth
                    iconOnly: titleCommandBar.compactSecondaryCommands
                    text: qsTr("Check saved results")
                    kind: root.controller.cacheHealthUnavailableCount > 0
                          || root.controller.cacheHealthUnresolvedCount > 0
                          ? "standard" : "subtle"
                    accessibleDescription:
                        root.controller.cacheHealthUnavailableCount > 0
                        || root.controller.cacheHealthUnresolvedCount > 0
                        ? qsTr("Some saved results need a check")
                        : qsTr("Make sure saved results are still up to date")
                    onClicked: cacheHealthDialog.open()
                }

                FluentButton {
                    objectName: "settingsButton"
                    iconGlyph: FluentTheme.glyphSettings
                    iconOnly: titleCommandBar.compactSecondaryCommands
                    text: qsTr("Settings")
                    kind: "subtle"
                    accessibleDescription: qsTr("Open settings")
                    onClicked: settingsDialog.open()
                }
            }
        }

        OperationStrip {
            id: operationStrip
            objectName: "operationStrip"
            Layout.fillWidth: true
            visible: root.operationVisible
            title: root.operationTitle
            detail: root.operationDetail
            wrapDetail: root.terminalScanAction.length > 0
            secondaryDetail: root.operationStripSummary
            scopeSummaries: root.operationStripScopeSummaries
            conciseAlert: root.operationStripConciseAlert
            tone: root.terminalScanFailureAction.length > 0
                  || root.controller.partialResultsAvailable
                  || root.controller.hasDeferredScanVolumes
                  || root.controller.scanIndexResetRequired
                  || root.controller.showingPreviousResults
                  ? "warning" : root.controller.databaseInitializing
                                || root.controller.scanning
                                || root.controller.scanPhase !== 0
                                || root.automaticMaintenanceNeedsAttention
                                ? "accent" : "info"
            busy: root.controller.databaseInitializing
                  || root.controller.scanIndexResetInProgress
                  || root.controller.scanning
                  || root.controller.scanPhase !== 0
                  || root.automaticMaintenanceNeedsAttention
                  || root.manualCacheVerificationActive
                  || root.controller.trashOperationInProgress
            progressVisible: busy
                             && !(root.controller.scanning
                                  && Number(root.controller.scanPauseState || 0) === 2)
            indeterminate: root.controller.databaseInitializing
                           || root.controller.scanIndexResetInProgress
                           || root.automaticMaintenanceNeedsAttention
                           // The selected-files pane carries the exact Recycle Bin count.
                           || root.controller.trashOperationInProgress
                           || (root.manualCacheVerificationActive
                               && Number(root.controllerValue(
                                             "cacheVerificationTotal", -1)) < 0)
                           || (root.controller.scanPhase === 6
                               && !root.scanPlannedTotalUsable)
                           // A closed membership fence is determinate even
                           // if the worker still reports its discovery phase.
                           || (root.controller.scanning
                               && (!root.scanPlannedTotalUsable
                                   || (!root.hasExtendedScanProgress
                                       && root.controller.scanTotal === 0)))
            progress: root.manualCacheVerificationActive
                      ? (Number(root.controllerValue("cacheVerificationTotal", -1)) > 0
                         ? Math.max(0, Math.min(1,
                             Number(root.controllerValue("cacheVerificationChecked", 0))
                             / Number(root.controllerValue("cacheVerificationTotal", 1))))
                         : 0)
                      : root.scanProgressValue
            actionVisible: !root.controller.scanning
                           && root.controller.scanPhase === 0
                           && root.firstDeferredVolumeKey.length > 0
            actionEnabled: !root.controller.databaseInitializing
                           && !root.automaticMaintenanceNeedsAttention
                           && !root.controller.trashOperationInProgress
            actionText: qsTr("Retry slow folder")
            onActionTriggered: root.controller.retrySlowScope(root.firstDeferredVolumeKey)
            detailsVisible: root.scanOperationActive
                            || root.manualCacheVerificationActive
                            || root.retainedScanDiagnostics.length > 0
                            || root.scanDetailsFailureText.length > 0
            detailsEnabled: detailsVisible
            detailsText: qsTr("Details")
            onDetailsTriggered: scanDetailsDialog.open()
        }

        SplitView {
            id: workspace
            objectName: "workspaceSplitView"
            Layout.fillWidth: true
            Layout.fillHeight: true
            orientation: Qt.Horizontal
            handle: Rectangle {
                id: workspaceHandle
                objectName: "workspaceSidebarSplitterHandle"
                implicitWidth: root.workspaceHandleSize
                color: "transparent"
                activeFocusOnTab: true
                Accessible.role: Accessible.Splitter
                Accessible.name: qsTr("Resize scan locations sidebar")
                Accessible.description: qsTr("Use Left and Right arrows to resize. Hold Shift for larger steps. Press Home or double-click to reset.")

                HoverHandler {
                    cursorShape: Qt.SplitHCursor
                }

                TapHandler {
                    acceptedButtons: Qt.LeftButton
                    onDoubleTapped: root.resetSidebarWidth()
                }

                Keys.onPressed: function(event) {
                    const step = event.modifiers & Qt.ShiftModifier ? 40 : 10
                    if (event.key === Qt.Key_Left) {
                        root.adjustSidebarWidth(-step)
                        event.accepted = true
                    } else if (event.key === Qt.Key_Right) {
                        root.adjustSidebarWidth(step)
                        event.accepted = true
                    } else if (event.key === Qt.Key_Home) {
                        root.resetSidebarWidth()
                        event.accepted = true
                    }
                }

                // The results layer edge already separates the panes; the
                // handle only shows itself while it is being used.
                Rectangle {
                    anchors.centerIn: parent
                    width: workspaceHandle.activeFocus || workspaceHandle.SplitHandle.pressed ? 2 : 1
                    height: parent.height
                    visible: workspaceHandle.activeFocus
                             || workspaceHandle.SplitHandle.hovered
                             || workspaceHandle.SplitHandle.pressed
                    color: workspaceHandle.activeFocus || workspaceHandle.SplitHandle.pressed
                           ? FluentTheme.accent : FluentTheme.strokeStrong
                }
            }

            onResizingChanged: {
                if (!resizing)
                    workspaceLayoutSettings.sidebarWidth =
                        root.clampSidebarWidth(scopeSidebar.width)
            }

            ScopeSidebar {
                id: scopeSidebar
                controller: root.controller
                SplitView.preferredWidth:
                    root.clampSidebarWidth(workspaceLayoutSettings.sidebarWidth)
                SplitView.minimumWidth: 250
                SplitView.maximumWidth: root.sidebarMaximumWidth
                onAddScopeRequested: addScopeDialog.open()
                onAddExcludedScopeRequested: addExcludedScopeDialog.open()
            }

            SplitView {
                id: resultsSplit
                objectName: "resultsVerticalSplitView"
                SplitView.fillWidth: true
                orientation: Qt.Vertical

                // The raised content layer of a WinUI window: rounded where it
                // meets the command bar and sidebar, flush with the window edge.
                background: Rectangle {
                    width: resultsSplit.width + 1
                    height: resultsSplit.height
                    color: FluentTheme.layer
                    topLeftRadius: FluentTheme.surfaceRadius
                    border.width: 1
                    border.color: FluentTheme.stroke
                }

                handle: Rectangle {
                    id: resultsSplitterHandle
                    objectName: "resultsPaneSplitterHandle"
                    implicitHeight: root.workspaceHandleSize
                    color: "transparent"
                    activeFocusOnTab: true
                    Accessible.role: Accessible.Splitter
                    Accessible.name: qsTr("Resize duplicate groups and selected files")
                    Accessible.description: qsTr("Use Up and Down arrows to resize. Hold Shift for larger steps. Press Home or double-click to reset.")

                    HoverHandler {
                        cursorShape: Qt.SplitVCursor
                    }

                    TapHandler {
                        acceptedButtons: Qt.LeftButton
                        onDoubleTapped: root.resetResultsSplit()
                    }

                    Keys.onPressed: function(event) {
                        const step = event.modifiers & Qt.ShiftModifier ? 40 : 10
                        if (event.key === Qt.Key_Up) {
                            root.adjustResultsSplit(-step)
                            event.accepted = true
                        } else if (event.key === Qt.Key_Down) {
                            root.adjustResultsSplit(step)
                            event.accepted = true
                        } else if (event.key === Qt.Key_Home) {
                            root.resetResultsSplit()
                            event.accepted = true
                        }
                    }

                    Rectangle {
                        anchors.verticalCenter: parent.verticalCenter
                        width: parent.width
                        height: resultsSplitterHandle.activeFocus
                                || resultsSplitterHandle.SplitHandle.pressed ? 2 : 1
                        color: resultsSplitterHandle.activeFocus
                               || resultsSplitterHandle.SplitHandle.pressed
                               ? FluentTheme.accent
                               : resultsSplitterHandle.SplitHandle.hovered
                                 ? FluentTheme.strokeStrong : FluentTheme.stroke
                    }
                }

                onHeightChanged: {
                    if (!resizing)
                        Qt.callLater(root.applyResultsRatio)
                }
                onResizingChanged: {
                    if (!resizing)
                        root.saveResultsRatio()
                }

                DuplicateGroupsPane {
                    id: groupsPane
                    controller: root.controller
                    canEditTrashMarks: root.canEditTrashMarks
                    discoveringFiles: root.discoveringFiles
                    SplitView.fillWidth: true
                    SplitView.preferredHeight:
                        root.availableResultsSplitHeight()
                        * root.clampResultsRatio(workspaceLayoutSettings.resultsTopRatio)
                    SplitView.minimumHeight: 190
                }

                SelectedFilesPane {
                    id: selectedFilesPane
                    controller: root.controller
                    canEditTrashMarks: root.canEditTrashMarks
                    availableWidth: Math.max(0, root.width - scopeSidebar.width
                                             - root.workspaceHandleSize)
                    SplitView.fillWidth: true
                    SplitView.fillHeight: true
                    SplitView.minimumHeight:
                        root.controller.selectedGroupKey.length === 0 ? 150 : 240
                    onConfirmTrashRequested: trashConfirmDialog.open()
                    onResolveTrashHistoryRequested: unresolvedTrashHistoryDialog.open()
                    onPreserveGroupScrollRequested: groupsPane.preserveScrollPosition()
                }
            }
        }

        // Status bar: the configured scope at a glance.  Scan progress lives
        // in the operation strip and result counts in the pane headers.
        Rectangle {
            objectName: "appStatusBar"
            Layout.fillWidth: true
            Layout.preferredHeight: FluentTheme.statusBarHeight
            color: FluentTheme.canvas

            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: FluentTheme.space16
                anchors.rightMargin: FluentTheme.space16
                spacing: FluentTheme.space16

                Text {
                    objectName: "statusBarLocationsText"
                    text: root.controller.scopes.length === 0
                          ? qsTr("No folders to scan")
                          : qsTr("%1 of %2 folders")
                            .arg(root.controller.formatCountForUi(
                                     root.controller.enabledScopes.length))
                            .arg(root.controller.formatCountForUi(
                                     root.controller.scopes.length))
                    color: FluentTheme.textSecondary
                    font.family: FluentTheme.fontFamily
                    font.pixelSize: FluentTheme.fontCaption
                }

                Text {
                    objectName: "statusBarExclusionsText"
                    visible: root.controller.excludedScopes.length > 0
                    text: root.controller.enabledExcludedScopes.length
                          === root.controller.excludedScopes.length
                          ? qsTr("%1 skipped folders")
                            .arg(root.controller.formatCountForUi(
                                     root.controller.excludedScopes.length))
                          : qsTr("%1 of %2 skipped folders")
                            .arg(root.controller.formatCountForUi(
                                     root.controller.enabledExcludedScopes.length))
                            .arg(root.controller.formatCountForUi(
                                     root.controller.excludedScopes.length))
                    color: FluentTheme.textSecondary
                    font.family: FluentTheme.fontFamily
                    font.pixelSize: FluentTheme.fontCaption
                }

                Item {
                    Layout.fillWidth: true
                }
            }
        }
    }
}
