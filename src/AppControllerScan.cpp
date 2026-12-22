#include "AppController.h"
#include "AppControllerInternal.h"

#include "AppVariantListModel.h"
#include "DbWriteCoordinator.h"
#include "Diagnostics.h"
#include "DuplicateQueryService.h"
#include "DurableScanState.h"
#include "PathUtils.h"
#include "ResourceGovernor.h"
#include "ScanCoordinator.h"
#include "SourceVolumeHealth.h"
#include "WorkScheduler.h"

#include <QtConcurrent/QtConcurrent>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonObject>
#include <QtCore/QMetaObject>
#include <QtCore/QPointer>
#include <QtCore/QScopeGuard>
#include <QtCore/QSettings>
#include <QtCore/QStorageInfo>
#include <QtCore/QVariantMap>
#include <algorithm>
#include <limits>
#include <utility>

using app_controller_internal::checkedCountWithBaseline;
using app_controller_internal::isPauseAcknowledgementStage;
using app_controller_internal::releaseDatabaseReadBarrierSession;
using app_controller_internal::scanTerminationReasonName;
using app_controller_internal::scanCancellationOriginName;
using app_controller_internal::scanSchedulingModeName;
using app_controller_internal::logScanDiagnosticEvent;
using app_controller_internal::clearContainer;
using app_controller_internal::discoveryConfigurationForAuthorization;
using app_controller_internal::classifyApplicationScanConfiguration;
using app_controller_internal::countPhraseForStatus;

namespace {

static_assert(
  static_cast<int>(AppController::ScanPhase::Cancelling)
  == static_cast<int>(dedup::ScanPhase::Cancelling));

static_assert(
  static_cast<int>(AppController::ScanKind::FallbackTraversal)
  == static_cast<int>(dedup::ScanKind::FallbackTraversal));

static_assert(
  static_cast<int>(AppController::RollingSlotState::Aborted)
  == static_cast<int>(dedup::RollingSlotState::Aborted));

static_assert(
  static_cast<int>(AppController::ScanWaitReason::ExternalDatabaseReaderRetry)
  == static_cast<int>(dedup::ScanWaitReason::ExternalDatabaseReaderRetry));

static_assert(
  static_cast<int>(AppController::ScanCancellationStep::Complete)
  == static_cast<int>(dedup::ScanCancellationStep::Complete));

constexpr int kDeferredScanReaderRetryMs = 50;

bool scanProgressReportsRestartedPlan(const ScanProgress& progress) noexcept
{
  if (progress.kind == dedup::ScanKind::FallbackTraversal
      || progress.phase == dedup::ScanPhase::FallbackTraversal)
  {
    return true;
  }
  for (const ScanVolumeProgress& volume : progress.volumeProgress)
  {
    if (volume.state == 1)
    {
      return true;
    }
  }
  for (const ScanScopeProgress& scope : progress.scopeProgress)
  {
    if (scope.enabled && scope.volumeState == 1)
    {
      return true;
    }
  }
  return false;
}

constexpr qsizetype kMaxFinalSchedulerTelemetryDevices = 64;

bool uniqueCheckedSnapshotIsKnown(const ScanUniqueCheckedSnapshot& snapshot) noexcept
{
  return snapshot.authoritative && snapshot.known && snapshot.sessionId > 0
         && snapshot.generation > 0;
}

qint64 saturatedNonNegativeAdd(const qint64 left, const qint64 right) noexcept
{
  const qint64 safeLeft = qMax<qint64>(0, left);
  const qint64 safeRight = qMax<qint64>(0, right);
  return safeRight > std::numeric_limits<qint64>::max() - safeLeft
           ? std::numeric_limits<qint64>::max()
           : safeLeft + safeRight;
}

qint64 uniqueCheckedSnapshotValue(
  const ScanUniqueCheckedSnapshot& snapshot,
  const qint64 fallback,
  const bool plannedTotalFinal,
  const qint64 plannedTotal) noexcept
{
  if (!uniqueCheckedSnapshotIsKnown(snapshot))
  {
    return fallback;
  }

  const qint64 value = saturatedNonNegativeAdd(snapshot.count, snapshot.provisionalCount);
  if (!plannedTotalFinal || plannedTotal < 0)
  {
    return value;
  }
  return qMin(value, qMax<qint64>(0, plannedTotal));
}

bool sameScanScopeProgress(
  const ScanScopeProgress& left, const ScanScopeProgress& right) noexcept
{
  return left.ordinal == right.ordinal
    && left.locator == right.locator
    && left.enabled == right.enabled
    && left.journalSupported == right.journalSupported
    && left.volumeState == right.volumeState
    && left.directoriesCompleted == right.directoriesCompleted
    && left.directoriesPending == right.directoriesPending
    && left.directoriesRejected == right.directoriesRejected
    && left.activeIssues == right.activeIssues
    && left.volumeDeferred == right.volumeDeferred
    && left.deferralReason == right.deferralReason
    && left.filesProcessed == right.filesProcessed
    && left.filesPending == right.filesPending
    && left.filesDeferred == right.filesDeferred;
}

bool sameScanVolumeProgress(
  const ScanVolumeProgress& left, const ScanVolumeProgress& right) noexcept
{
  return left.volumeKey == right.volumeKey
    && left.sampleLocator == right.sampleLocator
    && left.includedScopeCount == right.includedScopeCount
    && left.journalSupported == right.journalSupported
    && left.state == right.state
    && left.cursorUsn == right.cursorUsn
    && left.fenceUsn == right.fenceUsn
    && left.directoriesCompleted == right.directoriesCompleted
    && left.directoriesPending == right.directoriesPending
    && left.directoriesRejected == right.directoriesRejected
    && left.activeIssues == right.activeIssues
    && left.changesProcessed == right.changesProcessed
    && left.changesPending == right.changesPending
    && left.filesProcessed == right.filesProcessed
    && left.filesPending == right.filesPending
    && left.filesDeferred == right.filesDeferred
    && left.deferred == right.deferred
    && left.deferralReason == right.deferralReason
    && left.deferredMs == right.deferredMs
    && left.metadataP95Ms == right.metadataP95Ms
    && left.metadataThroughputPerSecond == right.metadataThroughputPerSecond
    && left.deferralRetryCount == right.deferralRetryCount
    && left.metadataValidationTelemetryAvailable
         == right.metadataValidationTelemetryAvailable
    && left.metadataValidationLimit == right.metadataValidationLimit
    && left.metadataValidationBestLimit == right.metadataValidationBestLimit
    && left.activeMetadataValidations == right.activeMetadataValidations
    && left.queuedValidations == right.queuedValidations
    && left.metadataValidationTrialActive == right.metadataValidationTrialActive
    && left.metadataPathological == right.metadataPathological
    && left.metadataValidationDecisionReason == right.metadataValidationDecisionReason
    && left.journalFallbackReason == right.journalFallbackReason
    && left.schedulerDeviceSlot == right.schedulerDeviceSlot;
}

bool sameScanBreakdown(
  const QVector<ScanScopeProgress>& leftScopes,
  const QVector<ScanVolumeProgress>& leftVolumes,
  const QVector<ScanScopeProgress>& rightScopes,
  const QVector<ScanVolumeProgress>& rightVolumes) noexcept
{
  if (leftScopes.size() != rightScopes.size() || leftVolumes.size() != rightVolumes.size())
  {
    return false;
  }
  for (qsizetype index = 0; index < leftScopes.size(); ++index)
  {
    if (!sameScanScopeProgress(leftScopes.at(index), rightScopes.at(index)))
    {
      return false;
    }
  }
  for (qsizetype index = 0; index < leftVolumes.size(); ++index)
  {
    if (!sameScanVolumeProgress(leftVolumes.at(index), rightVolumes.at(index)))
    {
      return false;
    }
  }
  return true;
}

// A bounded durable-frontier take deliberately reports this hand-off after its
// transaction commits, then ScanWorker immediately begins the next take on the
// same worker future.  It is not terminal finalization: presenting it as such
// made a healthy continuation look like the UI was waiting on its own result
// reload.
bool isDurableFrontierContinuationStage(const QString& stage)
{
  return stage.startsWith(QStringLiteral("Validated batch committed."));
}

QString scanTerminationReasonLabel(const dedup::ScanTerminationReason reason)
{
  switch (reason)
  {
    case dedup::ScanTerminationReason::Completed:
      return QStringLiteral("Completed");
    case dedup::ScanTerminationReason::PartialCoverage:
      return QStringLiteral("Partial coverage blocked");
    case dedup::ScanTerminationReason::PartialCoverageBlocked:
      return QStringLiteral("Partial coverage: a database reader prevented a safe checkpoint");
    case dedup::ScanTerminationReason::UserCancellation:
      return QStringLiteral("Cancelled by user");
    case dedup::ScanTerminationReason::InternalAbort:
      return QStringLiteral("Stopped by an internal safety abort");
    case dedup::ScanTerminationReason::Shutdown:
      return QStringLiteral("Stopped for application shutdown");
    case dedup::ScanTerminationReason::AuthorizationInvalidation:
      return QStringLiteral("Stopped because scan authorization changed");
    case dedup::ScanTerminationReason::PreparedSlotTimeout:
      return QStringLiteral("Prepared slot returned after its readiness deadline");
    case dedup::ScanTerminationReason::AutomaticConsistencyContinuation:
      return QStringLiteral("Final consistency traversal required");
    case dedup::ScanTerminationReason::Error:
      return QStringLiteral("Failed");
    case dedup::ScanTerminationReason::None:
      break;
  }
  return QStringLiteral("No terminal reason");
}

AppController::ScanWaitReason inferredScanWaitReason(
  const AppController::ScanPhase phase,
  const AppController::RollingSlotState headState,
  const qint64 writerQueueDelayMs,
  const qint64 stageRowsPending)
{
  if (phase == AppController::ScanPhase::Cancelling)
    return AppController::ScanWaitReason::CancellationPersistence;
  if (phase == AppController::ScanPhase::Finalizing)
    return AppController::ScanWaitReason::Finalization;
  if (headState == AppController::RollingSlotState::Committing)
    return AppController::ScanWaitReason::DatabaseCommit;
  // `stageRowsPending` includes records that are still being collected in a
  // producer buffer.  It is useful advanced telemetry, but it does not mean
  // that the SQLite writer is holding up the scan.  Inferring a writer wait
  // from it made the normal strip claim "Saving progress" while discovery or
  // validation was still moving.  Only an observed queue delay is evidence
  // that the writer is the current bottleneck.
  Q_UNUSED(stageRowsPending);
  if (writerQueueDelayMs > 0)
    return AppController::ScanWaitReason::WriterBackpressure;
  return AppController::ScanWaitReason::None;
}

QString scanStartPhaseName(const AppController::ScanStartPhase phase)
{
  switch (phase)
  {
    case AppController::ScanStartPhase::Idle:
      return QStringLiteral("idle");
    case AppController::ScanStartPhase::Requested:
      return QStringLiteral("requested");
    case AppController::ScanStartPhase::StoppingMaintenance:
      return QStringLiteral("stopping_maintenance");
    case AppController::ScanStartPhase::Repairing:
      return QStringLiteral("repairing");
    case AppController::ScanStartPhase::WaitingForResults:
      return QStringLiteral("waiting_for_results");
    case AppController::ScanStartPhase::Dispatching:
      return QStringLiteral("dispatching");
    case AppController::ScanStartPhase::Blocked:
      return QStringLiteral("blocked");
  }
  return QStringLiteral("unknown");
}

void logFinalSchedulerReadTelemetry(
  const QString& operationId, const dedup::WorkScheduler::TelemetrySnapshot& telemetry)
{
  if (operationId.isEmpty())
  {
    return;
  }
  const dedup::diagnostics::OperationScope operation(operationId);
  const qsizetype emittedDeviceCount =
    qMin(telemetry.devices.size(), kMaxFinalSchedulerTelemetryDevices);
  for (qsizetype index = 0; index < emittedDeviceCount; ++index)
  {
    const dedup::WorkScheduler::DeviceTelemetry& device = telemetry.devices.at(index);
    qCInfo(dedup::diagnostics::scheduler).noquote()
      << QStringLiteral(
           "scan_final device_slot=%1 class=%2 readers=%3 sampled_read_bytes=%4 "
           "sampled_read_ns=%5 p95_ns_per_mib=%6 io_failures=%7 "
           "recent_throughput_bps=%8 scope_count=%9")
           .arg(device.slot)
           .arg(static_cast<int>(device.volumeClass))
           .arg(device.readerLimit)
           .arg(device.sampledReadBytes)
           .arg(device.sampledReadNanoseconds)
           .arg(device.p95NanosecondsPerMiB)
           .arg(device.ioFailures)
           .arg(device.recentReadBytesPerSecond)
           .arg(device.scopeCount);
  }
  if (telemetry.devices.size() > emittedDeviceCount)
  {
    qCInfo(dedup::diagnostics::scheduler).noquote()
      << QStringLiteral("scan_final telemetry_truncated=%1")
           .arg(telemetry.devices.size() - emittedDeviceCount);
  }
}

}  // namespace

bool AppController::scanning() const
{
  return m_scanning;
}

int AppController::scanPhase() const
{
  return static_cast<int>(m_scanPhase);
}

bool AppController::canRequestScanStart() const
{
  if (m_shuttingDown || m_controlledShutdownRequested || m_scanStartRequestPending)
  {
    return false;
  }
  if (!m_databaseReady || m_databaseInitializing || m_scanIndexResetRequired
      || m_scanIndexResetInProgress || !m_durableScanRecoveryHealthy
      || m_scanCacheResetReviewRequired || m_scanCacheResetDrainActive
      || m_scanCacheResetReinitializationPending
      || m_trashOperationInProgress || m_scanning
      || m_scanFinishing
      || m_scanWatcher.isRunning() || m_partialPersistenceInProgress
      || m_scanResultsReloadPending || m_directoryIssueRetryInProgress
      || m_directoryIssueRetryWatcher.isRunning())
  {
    return false;
  }
  if (activeScopes().isEmpty())
  {
    return false;
  }
  return !databaseFreeSpaceBelowMinimum();
}

int AppController::scanStartPhase() const
{
  return static_cast<int>(m_scanStartPhase);
}

QString AppController::scanStartBlockReason() const
{
  if (m_shuttingDown || m_controlledShutdownRequested)
  {
    return QStringLiteral("The app is closing.");
  }
  if (m_databaseInitializing || !m_databaseReady)
  {
    // Once initialization has settled unsuccessfully, preserve the terminal
    // rejection instead of replacing its actionable detail with the generic
    // startup message.  While initialization is still running, the dynamic
    // wait reason remains more useful to the user.
    if (!m_databaseInitializing && m_scanStartPhase == ScanStartPhase::Blocked
        && !m_scanStartBlockReason.isEmpty())
    {
      return m_scanStartBlockReason;
    }
    return QStringLiteral("The app is still starting up.");
  }
  if (m_scanIndexResetRequired || m_scanIndexResetInProgress)
  {
    return QStringLiteral("Clear saved scan data first.");
  }
  if (m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending)
  {
    return QStringLiteral("Saved scan data is still being cleared.");
  }
  if (m_scanCacheResetReviewRequired)
  {
    return QStringLiteral("Check where scan data is saved in Settings first.");
  }
  if (!m_durableScanRecoveryHealthy)
  {
    return QStringLiteral("The last scan needs to be recovered first.");
  }
  if (m_trashOperationInProgress)
  {
    return QStringLiteral("Files are still moving to the Recycle Bin.");
  }
  if (m_scanResultsReloadPending)
  {
    return QStringLiteral("Loading saved results...");
  }
  if (m_directoryIssueRetryInProgress || m_directoryIssueRetryWatcher.isRunning())
  {
    return QStringLiteral("Folders are still being rechecked.");
  }
  if (m_scanning || m_scanFinishing || m_scanWatcher.isRunning()
      || m_partialPersistenceInProgress)
  {
    return QStringLiteral("The previous scan is still finishing.");
  }
  if (activeScopes().isEmpty())
  {
    return QStringLiteral("Turn on at least one scan location.");
  }
  if (databaseFreeSpaceBelowMinimum())
  {
    return lowFreeDiskSpaceScanBlockReason();
  }
  if (
    !m_scanStartBlockReason.isEmpty()
    && (m_scanStartPhase == ScanStartPhase::Blocked || !canRequestScanStart()))
  {
    return m_scanStartBlockReason;
  }
  return {};
}

int AppController::scanKind() const
{
  return static_cast<int>(m_scanKind);
}

bool AppController::baselineCoverageComplete() const
{
  return m_baselineCoverageComplete;
}

qint64 AppController::directoriesCompleted() const
{
  return m_directoriesCompleted;
}

qint64 AppController::directoriesPending() const
{
  return m_directoriesPending;
}

QString AppController::currentScanDirectory() const
{
  return m_currentScanDirectory;
}

qint64 AppController::currentDirectoryEntriesProcessed() const
{
  return m_currentDirectoryEntriesProcessed;
}

qint64 AppController::currentDirectoryFilesDiscovered() const
{
  return m_currentDirectoryFilesDiscovered;
}

qint64 AppController::changedFilesProcessed() const
{
  return m_changedFilesProcessed;
}

qint64 AppController::changedFilesPending() const
{
  return m_changedFilesPending;
}

QVariantList AppController::scanScopeProgress() const
{
  return m_scanScopeProgress;
}

QVariantList AppController::scanVolumeProgress() const
{
  return m_scanVolumeProgress;
}

bool AppController::hasDeferredScanVolumes() const
{
  return m_deferredScanVolumeCount > 0;
}

QString AppController::deferredScanSummary() const
{
  return m_deferredScanSummary;
}

double AppController::progress() const
{
  return m_progress;
}

int AppController::scanProcessed() const
{
  return m_scanProcessed;
}

qint64 AppController::scanChecked() const
{
  return checkedCountWithBaseline(m_scanProcessed, m_scanProcessedBaseline);
}

qint64 AppController::scanDisplayChecked() const
{
  return uniqueCheckedSnapshotValue(
    m_scanUniqueChecked,
    scanChecked(),
    m_scanPlannedTotalFinal,
    m_scanPlannedTotal);
}

bool AppController::scanDisplayCheckedKnown() const
{
  return uniqueCheckedSnapshotIsKnown(m_scanUniqueChecked);
}

bool AppController::scanRecheckPass() const
{
  return m_scanRecheckPass;
}

qint64 AppController::scanProvisionalCheckedCount() const
{
  return scanDisplayCheckedKnown() ? qMax<qint64>(0, m_scanUniqueChecked.provisionalCount) : 0;
}

qint64 AppController::scanUniqueCheckedCount() const
{
  return scanUniqueCheckedCountKnown() ? m_scanUniqueChecked.count : 0;
}

bool AppController::scanUniqueCheckedCountKnown() const
{
  return m_scanUniqueChecked.authoritative && m_scanUniqueChecked.known;
}

int AppController::scanTotal() const
{
  return m_scanTotal;
}

qint64 AppController::scanDiscoveredCandidates() const
{
  return m_scanDiscoveredCandidates;
}

qint64 AppController::scanPlannedTotal() const
{
  return m_scanPlannedTotal;
}

bool AppController::scanPlannedTotalFinal() const
{
  return m_scanPlannedTotalFinal;
}

bool AppController::scanPlannedTotalProvisional() const
{
  return !m_scanPlannedTotalFinal && m_scanPlannedTotalProvisional;
}

qint64 AppController::scanRemainingKnown() const
{
  return m_scanRemainingKnown;
}

qint64 AppController::scanElapsedMs() const
{
  return m_scanElapsedMs;
}

bool AppController::scanDiscoveryRecentlyMoved() const
{
  return m_scanDiscoveryRecentlyMoved;
}

qint64 AppController::scanEstimatedRemainingMs() const
{
  return m_scanEstimatedRemainingMs;
}

bool AppController::scanEtaStable() const
{
  return m_scanEtaStable;
}

qint64 AppController::scanValidatedCandidates() const
{
  return m_scanValidatedCandidates;
}

qint64 AppController::scanReusedHashes() const
{
  return m_scanReusedHashes;
}

qint64 AppController::scanContentHashedFiles() const
{
  return m_scanContentHashedFiles;
}

qint64 AppController::scanContentHashedBytes() const
{
  return m_scanContentHashedBytes;
}

double AppController::scanValidationFilesPerSecond() const
{
  return wallClockScanRate();
}

double AppController::scanHashMiBPerSecond() const
{
  return m_scanHashMiBPerSecond;
}

int AppController::scanActiveValidationWorkers() const
{
  return m_scanActiveValidationWorkers;
}

int AppController::scanContentReaderLimit() const
{
  return m_scanContentReaderLimit;
}

qint64 AppController::scanDatabaseWaitMs() const
{
  return m_scanDatabaseWaitMs;
}

qint64 AppController::scanStageRowsPending() const
{
  return m_scanStageRowsPending;
}

qint64 AppController::scanStageRowsCommitted() const
{
  return m_scanStageRowsCommitted;
}

double AppController::scanDeviceReadMiBPerSecond() const
{
  return m_scanDeviceReadMiBPerSecond;
}

quint64 AppController::scanRollingHeadSlotSequence() const
{
  return m_scanRollingHeadSlotSequence;
}

quint64 AppController::scanRollingPreparedSlotSequence() const
{
  return m_scanRollingPreparedSlotSequence;
}

QString AppController::scanRollingHeadSlotState() const
{
  return m_scanRollingHeadSlotState;
}

QString AppController::scanRollingPreparedSlotState() const
{
  return m_scanRollingPreparedSlotState;
}

qint64 AppController::scanRollingActiveCandidates() const
{
  return m_scanRollingActiveCandidates;
}

qint64 AppController::scanRollingPreparedCandidates() const
{
  return m_scanRollingPreparedCandidates;
}

qint64 AppController::scanRollingSealedCandidates() const
{
  return m_scanRollingSealedCandidates;
}

qint64 AppController::scanRollingValidatedUncommitted() const
{
  return m_scanRollingValidatedUncommitted;
}

qint64 AppController::scanRollingWriterQueueDelayMs() const
{
  return m_scanRollingWriterQueueDelayMs;
}

qint64 AppController::scanRollingStageWriteDurationMs() const
{
  return m_scanRollingStageWriteDurationMs;
}

qint64 AppController::scanRollingCommitDurationMs() const
{
  return m_scanRollingCommitDurationMs;
}

bool AppController::scanRollingCommitMetricsValid() const
{
  return m_scanRollingCommitMetricsValid;
}

quint64 AppController::scanRollingLastCompletedHeadSlotSequence() const
{
  return m_scanRollingLastCompletedHeadSlotSequence;
}

qint64 AppController::scanRollingValidatorIdleMs() const
{
  return m_scanRollingValidatorIdleMs;
}

int AppController::scanRollingCommitQueueDepth() const
{
  const auto ownsWriterSlot = [](const RollingSlotState state) {
    return state == RollingSlotState::CommitQueued || state == RollingSlotState::Committing;
  };
  return (ownsWriterSlot(m_scanRollingHeadSlotStateCode) ? 1 : 0)
         + (ownsWriterSlot(m_scanRollingPreparedSlotStateCode) ? 1 : 0);
}

qint64 AppController::scanRollingProducerWaitMs() const
{
  return m_scanRollingValidatorIdleMs;
}

double AppController::scanRollingCommitOverlapPercent() const
{
  if (m_scanRollingCommitDurationMs <= 0)
  {
    return 0.0;
  }
  const qint64 overlapMs = qBound<qint64>(
    0, m_scanRollingCommitOverlapMs, m_scanRollingCommitDurationMs);
  return 100.0 * static_cast<double>(overlapMs)
         / static_cast<double>(m_scanRollingCommitDurationMs);
}

qint64 AppController::scanRollingPreparedCapacity() const
{
  return m_scanRollingPreparedReservedCandidates > 0
           ? m_scanRollingPreparedReservedCandidates
           : m_scanRollingAdaptiveTargetCandidates;
}

qint64 AppController::scanRollingAdaptiveTargetCandidates() const
{
  return m_scanRollingAdaptiveTargetCandidates;
}

qint64 AppController::scanRollingHeadReservedCandidates() const
{
  return m_scanRollingHeadReservedCandidates;
}

qint64 AppController::scanRollingPreparedReservedCandidates() const
{
  return m_scanRollingPreparedReservedCandidates;
}

double AppController::scanRollingCommittedFilesPerSecond() const
{
  return m_scanRollingCommittedFilesPerSecond;
}

qint64 AppController::scanRollingPredictedWalBytes() const
{
  return m_scanRollingPredictedWalBytes;
}

qint64 AppController::scanRollingPredictedCandidateMemoryBytes() const
{
  return m_scanRollingPredictedCandidateMemoryBytes;
}

QString AppController::scanRollingAdaptiveDecisionReason() const
{
  return m_scanRollingAdaptiveDecisionReason;
}

int AppController::scanRollingHeadSlotStateCode() const
{
  return static_cast<int>(m_scanRollingHeadSlotStateCode);
}

int AppController::scanRollingPreparedSlotStateCode() const
{
  return static_cast<int>(m_scanRollingPreparedSlotStateCode);
}

int AppController::scanWaitReason() const
{
  return static_cast<int>(m_scanWaitReason);
}

QString AppController::scanWaitDetail() const
{
  return m_scanWaitDetail;
}

int AppController::scanCancellationStep() const
{
  return static_cast<int>(m_scanCancellationStep);
}

int AppController::scanTerminationReason() const
{
  return static_cast<int>(m_scanTerminationReason);
}

QString AppController::scanCancellationOrigin() const
{
  return m_scanCancellationOrigin;
}

QString AppController::scanTerminationDescription() const
{
  return scanTerminationReasonLabel(m_scanTerminationReason);
}

QString AppController::scanTerminalWaitDetail() const
{
  if (m_scanTerminalWaitDetail.isEmpty()
      || m_scanTerminalWaitDetailStatusRevision != m_statusRevision)
  {
    return {};
  }
  return m_scanTerminalWaitDetail;
}

quint64 AppController::scanTelemetryRevision() const
{
  return m_scanTelemetryRevision;
}

QString AppController::scanPlateauReason() const
{
  if (!m_scanning)
  {
    return {};
  }
  if (m_scanWaitReason != ScanWaitReason::None && !m_scanWaitDetail.isEmpty())
  {
    return m_scanWaitDetail;
  }
  const qint64 secondsSinceProgress = scanProgressSecondsSinceUpdate();
  // A short native/database boundary is normal.  Only surface a plateau
  // after fifteen seconds so the main strip does not flash a stale warning
  // between ordinary validation batches.
  if (secondsSinceProgress >= 15)
  {
    if (m_scanRollingHeadSlotState.compare(QStringLiteral("committing"), Qt::CaseInsensitive)
        == 0)
    {
      return QStringLiteral(
               "The database commit has not reported for %1 s; waiting for the SQLite writer.")
        .arg(secondsSinceProgress);
    }
    return QStringLiteral(
             "No new scan-worker telemetry for %1 s; waiting for a native filesystem or database operation.")
      .arg(secondsSinceProgress);
  }
  for (const QVariant& variant : m_scanVolumeProgress)
  {
    const QVariantMap volume = variant.toMap();
    const QString label = volume.value(QStringLiteral("label")).toString();
    if (volume.value(QStringLiteral("deferred")).toBool())
    {
      return QStringLiteral("%1 is deferred; healthy locations continue.")
        .arg(label.isEmpty() ? QStringLiteral("A source volume") : label);
    }
    if (volume.value(QStringLiteral("metadataPathological")).toBool())
    {
      return QStringLiteral("%1 metadata validation is slow; healthy locations continue.")
        .arg(label.isEmpty() ? QStringLiteral("A source volume") : label);
    }
  }
  if (isDurableFrontierContinuationStage(m_statusMessage))
  {
    return QStringLiteral(
      "The validated batch is committed; preparing the next durable scan batch.");
  }
  if (m_scanRollingHeadSlotState.compare(QStringLiteral("committing"), Qt::CaseInsensitive) == 0)
  {
    if (m_scanRollingPreparedSlotState.compare(
          QStringLiteral("validating"), Qt::CaseInsensitive)
        == 0)
    {
      return QStringLiteral(
        "Saving verified progress while the next bounded batch continues validating.");
    }
    return QStringLiteral("Saving a bounded validated batch to the database.");
  }
  if (m_scanRollingPreparedSlotState.compare(QStringLiteral("validating"), Qt::CaseInsensitive) == 0)
  {
    return QStringLiteral("Preparing the next bounded batch while validation continues.");
  }
  // A nonzero cumulative writer wait or a staged prefix is not a current
  // writer blocker. Both normally remain present while validation resumes;
  // treating either as an active save leaves Details contradicting the live
  // "Checking files" state after every commit. Typed waits and the current
  // committing slot above are the authoritative evidence for a save.
  if (m_duplicateGroupsLoadWatcher.isRunning())
  {
    return QStringLiteral("Refreshing committed duplicate groups in the background.");
  }
  return {};
}

qint64 AppController::scanProgressSecondsSinceUpdate() const
{
  if (!m_scanning || m_lastScanProgressAtMs <= 0)
  {
    return 0;
  }
  return qMax<qint64>(
    0,
    (QDateTime::currentMSecsSinceEpoch() - m_lastScanProgressAtMs) / 1000);
}

void AppController::resetScanRateBaseline()
{
  const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
  m_scanRateSamples.clear();
  m_scanRateLastProcessed = qMax<qint64>(0, m_scanProcessed);
  m_scanRateSamples.push_back(ScanRateSample{nowMs, m_scanRateLastProcessed});
  m_scanResumeEtaOverride = true;
  m_scanResumeRateWarmupPending = true;
  m_scanResumeRateUsefulSamples = 0;
}

void AppController::recordScanRateSample(const qint64 wallTimeMs, const qint64 processed)
{
  const qint64 boundedProcessed = qMax<qint64>(0, processed);
  if (!m_scanRateSamples.isEmpty()
      && boundedProcessed < m_scanRateLastProcessed)
  {
    return;
  }

  if (m_scanRateSamples.isEmpty())
  {
    m_scanRateSamples.push_back(ScanRateSample{wallTimeMs, boundedProcessed});
    m_scanRateLastProcessed = boundedProcessed;
    return;
  }

  // Worker telemetry can arrive much more frequently than the UI needs to
  // repaint.  Keep at most one progress sample per second, replacing the
  // most recent sample with the newest monotonic count inside that interval.
  // This keeps the 60-second window bounded without changing its wall-clock
  // denominator.
  ScanRateSample& newest = m_scanRateSamples.last();
  if (boundedProcessed == m_scanRateLastProcessed)
  {
    return;
  }
  if (wallTimeMs - newest.wallTimeMs < 1'000)
  {
    newest.processed = boundedProcessed;
    m_scanRateLastProcessed = boundedProcessed;
    return;
  }

  m_scanRateSamples.push_back(ScanRateSample{wallTimeMs, boundedProcessed});
  m_scanRateLastProcessed = boundedProcessed;
  if (m_scanResumeEtaOverride
      && m_scanPauseState != ScanPauseState::Pausing
      && m_scanPauseState != ScanPauseState::Paused)
  {
    ++m_scanResumeRateUsefulSamples;
  }
  if (m_scanResumeRateWarmupPending && m_scanRateSamples.size() >= 2)
  {
    m_scanResumeRateWarmupPending = false;
  }
  const qint64 cutoffMs = wallTimeMs - 60'000;
  while (m_scanRateSamples.size() > 2
         && m_scanRateSamples.at(1).wallTimeMs < cutoffMs)
  {
    m_scanRateSamples.remove(0);
  }
}

double AppController::wallClockScanRate(const bool allowWarmup) const
{
  // The worker's rate is retained as the compatibility/final-result value.
  // During a live scan prefer a controller-side rate whose denominator is
  // wall-clock time.  That denominator includes native metadata waits and
  // ordered database commits, and therefore cannot leave an old burst rate
  // on screen while the operation is actually paused.
  if (!m_scanning)
  {
    return m_scanValidationFilesPerSecond;
  }
  if (m_scanPauseState == ScanPauseState::Pausing
      || m_scanPauseState == ScanPauseState::Paused)
  {
    return 0.0;
  }
  if (m_scanResumeRateWarmupPending && !allowWarmup)
  {
    return 0.0;
  }
  if (m_scanRateSamples.size() < 2)
  {
    return m_scanValidationFilesPerSecond;
  }

  const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
  const qint64 cutoffMs = nowMs - 60'000;
  qsizetype firstIndex = 0;
  while (firstIndex + 1 < m_scanRateSamples.size()
         && m_scanRateSamples.at(firstIndex + 1).wallTimeMs <= cutoffMs)
  {
    ++firstIndex;
  }

  const ScanRateSample& oldest = m_scanRateSamples.at(firstIndex);
  const ScanRateSample& newest = m_scanRateSamples.constLast();
  if (newest.processed <= oldest.processed || newest.wallTimeMs < oldest.wallTimeMs)
  {
    return 0.0;
  }
  const qint64 elapsedMs = qMax<qint64>(1, nowMs - oldest.wallTimeMs);
  const qint64 completed = newest.processed - oldest.processed;
  const double rate = static_cast<double>(completed) * 1000.0
                      / static_cast<double>(elapsedMs);
  return qBound(0.0, rate, 1'000'000.0);
}

QVariantMap AppController::scanMetadataUtilization() const
{
  return m_scanMetadataUtilization;
}

void AppController::recordMetadataUtilization(
  qint64 elapsedMs, quint64 busyNs, quint64 capacityNs, quint64 availableNs,
  quint64 active, quint64 queued, unsigned workers)
{
  // These integrals measure task occupancy, not CPU usage. Capacity accrues
  // only while metadata work is queued or running; report that fraction of
  // wall time separately so an empty feeder cannot masquerade as utilization.
  if (m_metadataUtilizationOperationId != m_activeScanOperationId
      || m_metadataUtilizationEpoch != m_dataEpoch
      || (!m_metadataUtilizationSamples.isEmpty()
          && (elapsedMs < m_metadataUtilizationSamples.constLast().elapsedMs
              || busyNs < m_metadataUtilizationSamples.constLast().busyNs
              || capacityNs < m_metadataUtilizationSamples.constLast().capacityNs
              || availableNs < m_metadataUtilizationSamples.constLast().availableNs)))
  {
    m_metadataUtilizationSamples.clear();
  }
  m_metadataUtilizationOperationId = m_activeScanOperationId;
  m_metadataUtilizationEpoch = m_dataEpoch;
  if (!m_metadataUtilizationSamples.isEmpty()
      && m_metadataUtilizationSamples.constLast().elapsedMs == elapsedMs)
  {
    m_metadataUtilizationSamples.removeLast();
  }
  m_metadataUtilizationSamples.push_back({elapsedMs, busyNs, capacityNs, availableNs});
  while (m_metadataUtilizationSamples.size() > 64
         || (m_metadataUtilizationSamples.size() > 2
             && m_metadataUtilizationSamples.at(1).elapsedMs < elapsedMs - 60'000))
  {
    m_metadataUtilizationSamples.removeFirst();
  }
  const auto& first = m_metadataUtilizationSamples.constFirst();
  const qint64 windowMs = elapsedMs - first.elapsedMs;
  const quint64 capacityDelta = capacityNs - first.capacityNs;
  const bool measured = windowMs >= 1'000 && capacityDelta > 0;
  const double utilization = measured
    ? qBound(0.0, 100.0 * static_cast<double>(busyNs - first.busyNs)
                    / static_cast<double>(capacityDelta), 100.0) : -1.0;
  const double workAvailable = windowMs > 0
    ? qBound(0.0, static_cast<double>(availableNs - first.availableNs)
                    / (static_cast<double>(windowMs) * 10'000.0), 100.0) : -1.0;
  m_scanMetadataUtilization = {
    {QStringLiteral("available"), measured},
    {QStringLiteral("utilizationPercent"), utilization},
    {QStringLiteral("workAvailablePercent"), workAvailable},
    {QStringLiteral("windowMs"), windowMs},
    {QStringLiteral("active"), QVariant::fromValue(active)},
    {QStringLiteral("queued"), QVariant::fromValue(queued)},
    {QStringLiteral("workers"), workers},
    {QStringLiteral("busyNs"), QVariant::fromValue(busyNs)},
    {QStringLiteral("capacityNs"), QVariant::fromValue(capacityNs)},
    {QStringLiteral("workAvailableNs"), QVariant::fromValue(availableNs)}
  };
}

void AppController::recordNativeReadProgress(const quint64 sampledReadBytes)
{
  if (!m_scanning || m_activeScanOperationId.isEmpty())
  {
    return;
  }
  const bool sameOperation = m_nativeReadProgressOperationId == m_activeScanOperationId
                             && m_nativeReadProgressEpoch == m_dataEpoch;
  if (sameOperation && sampledReadBytes > m_scanSampledReadBytes)
  {
    // A multi-gigabyte file can be read for minutes before its candidate
    // completes. Actual successful read samples are work, unlike a timer,
    // a retained throughput value, or a worker merely remaining active.
    // This must not invent a checked/discovered file or a rate/ETA sample.
    m_lastScanProgressAtMs = QDateTime::currentMSecsSinceEpoch();
  }
  m_nativeReadProgressOperationId = m_activeScanOperationId;
  m_nativeReadProgressEpoch = m_dataEpoch;
  m_scanSampledReadBytes = sampledReadBytes;
}

void AppController::logScanProgressSnapshot(const bool oneSecondHeartbeat)
{
  if (!m_scanning || m_activeScanOperationId.isEmpty())
  {
    return;
  }
  if (!oneSecondHeartbeat
      && m_scanDiagnosticSnapshotOperationId == m_activeScanOperationId
      && m_scanDiagnosticSnapshotTimer.isValid()
      && m_scanDiagnosticSnapshotTimer.elapsed() < 1'000)
  {
    return;
  }
  m_scanDiagnosticSnapshotOperationId = m_activeScanOperationId;
  m_scanDiagnosticSnapshotTimer.start();

  if (m_workScheduler)
  {
    const auto occupancy = m_workScheduler->metadataUtilizationSnapshot();
    if (occupancy.configured && !occupancy.closed)
    {
      recordNativeReadProgress(occupancy.sampledReadBytes);
      recordMetadataUtilization(m_scanLifecycleTimer.isValid()
          ? qMax(m_scanElapsedMs, m_scanLifecycleTimer.elapsed()) : m_scanElapsedMs,
        occupancy.metadataValidatorBusyNanoseconds,
        occupancy.metadataValidatorCapacityNanoseconds,
        occupancy.metadataWorkAvailableNanoseconds,
        occupancy.activeMetadataValidations, occupancy.queuedMetadataValidations,
        occupancy.workerCount);
      const auto blockerLabel = [](const dedup::WorkScheduler::MetadataDispatchBlocker blocker) {
        using Blocker = dedup::WorkScheduler::MetadataDispatchBlocker;
        switch (blocker)
        {
        case Blocker::None: return QStringLiteral("none");
        case Blocker::MetadataValidationLimit: return QStringLiteral("validator limit");
        case Blocker::GlobalAdmissionBudget: return QStringLiteral("global resource budget");
        case Blocker::DeviceAdmissionBudget: return QStringLiteral("device resource budget");
        case Blocker::ReaderPermit: return QStringLiteral("reader permit");
        case Blocker::VolumeAdmission: return QStringLiteral("volume admission");
        case Blocker::FifoHeadTask: return QStringLiteral("queue head");
        }
        return QStringLiteral("unknown");
      };
      QVariantList devices;
      devices.reserve(occupancy.devices.size());
      for (const auto& device : occupancy.devices)
      {
        devices.push_back(QVariantMap{
          {QStringLiteral("slot"), static_cast<qlonglong>(device.slot)},
          {QStringLiteral("active"), device.activeMetadataValidations},
          {QStringLiteral("queued"), static_cast<qulonglong>(device.queuedMetadataValidations)},
          {QStringLiteral("limit"), device.metadataValidationLimit},
          {QStringLiteral("blocker"), static_cast<int>(device.metadataDispatchBlocker)},
          {QStringLiteral("blockerLabel"), blockerLabel(device.metadataDispatchBlocker)},
          {QStringLiteral("lastBlocker"), static_cast<int>(device.metadataLastDispatchBlocker)},
          {QStringLiteral("blockCount"), static_cast<qulonglong>(device.metadataDispatchBlockCount)},
          {QStringLiteral("blockedMs"), static_cast<qulonglong>(device.metadataDispatchBlockedNanoseconds / 1'000'000ULL)},
          {QStringLiteral("blockerAgeMs"), static_cast<qulonglong>(device.metadataDispatchBlockerAgeNanoseconds / 1'000'000ULL)},
          {QStringLiteral("busyNs"), static_cast<qulonglong>(device.metadataValidatorBusyNanoseconds)},
          {QStringLiteral("capacityNs"), static_cast<qulonglong>(device.metadataValidatorCapacityNanoseconds)},
          {QStringLiteral("workAvailableNs"), static_cast<qulonglong>(device.metadataWorkAvailableNanoseconds)},
          {QStringLiteral("queuedDemandNs"), static_cast<qulonglong>(device.metadataQueuedDemandNanoseconds)},
          {QStringLiteral("queuedDemandBusyNs"), static_cast<qulonglong>(device.metadataQueuedDemandBusyNanoseconds)},
          {QStringLiteral("queuedDemandCapacityNs"), static_cast<qulonglong>(device.metadataQueuedDemandCapacityNanoseconds)},
        });
      }
      // One entry per physical device on the existing one-second snapshot;
      // never walk candidate queues or infer an admission failure here.
      m_scanMetadataUtilization.insert(QStringLiteral("devices"), devices);
    }
    else
    {
      m_metadataUtilizationSamples.clear();
      m_scanMetadataUtilization.clear();
    }
  }
  else
  {
    m_metadataUtilizationSamples.clear();
    m_scanMetadataUtilization.clear();
  }

  // Log the same accepted, generation-checked state exposed to the UI, not
  // raw Head/Prepared packets or inferred commit counts. This bounded numeric
  // snapshot makes reuse, content hashing and real idle intervals observable
  // without polling SQLite, copying scheduler queues or logging file paths.
  QJsonObject fields;
  fields.insert(QStringLiteral("schema_version"), 1);
  fields.insert(QStringLiteral("scan_generation"), static_cast<qint64>(m_scanGeneration));
  fields.insert(QStringLiteral("candidate_plan_generation"), m_scanCandidatePlanGeneration);
  fields.insert(QStringLiteral("candidate_plan_invalidated"), m_scanCandidatePlanInvalidated);
  fields.insert(QStringLiteral("invalidated_plan_generation"), m_scanInvalidatedPlanGeneration);
  fields.insert(QStringLiteral("processed"), m_scanProcessed);
  fields.insert(QStringLiteral("checked"), scanDisplayChecked());
  fields.insert(QStringLiteral("validation_event_checked"), scanChecked());
  fields.insert(QStringLiteral("display_checked_known"), scanDisplayCheckedKnown());
  fields.insert(QStringLiteral("unique_checked_known"), scanUniqueCheckedCountKnown());
  fields.insert(QStringLiteral("unique_checked"), scanUniqueCheckedCount());
  fields.insert(QStringLiteral("unique_checked_provisional"), scanProvisionalCheckedCount());
  fields.insert(QStringLiteral("unique_checked_session"), m_scanUniqueChecked.sessionId);
  fields.insert(QStringLiteral("unique_checked_generation"), m_scanUniqueChecked.generation);
  fields.insert(QStringLiteral("unique_checked_revision"), static_cast<qint64>(m_scanUniqueChecked.revision));
  fields.insert(QStringLiteral("processed_baseline"), m_scanProcessedBaseline);
  fields.insert(QStringLiteral("processed_baseline_known"), m_scanProcessedBaselineKnown);
  fields.insert(QStringLiteral("discovered_candidates"), m_scanDiscoveredCandidates);
  fields.insert(QStringLiteral("planned_total"), m_scanPlannedTotal);
  fields.insert(QStringLiteral("planned_total_final"), m_scanPlannedTotalFinal);
  fields.insert(QStringLiteral("planned_total_provisional"), m_scanPlannedTotalProvisional);
  fields.insert(QStringLiteral("remaining_known"), m_scanRemainingKnown);
  fields.insert(QStringLiteral("elapsed_ms"), m_scanLifecycleTimer.isValid()
                  ? qMax(m_scanElapsedMs, m_scanLifecycleTimer.elapsed()) : m_scanElapsedMs);
  fields.insert(QStringLiteral("estimated_remaining_ms"), m_scanEstimatedRemainingMs);
  fields.insert(QStringLiteral("eta_stable"), m_scanEtaStable);
  fields.insert(QStringLiteral("validated_candidates"), m_scanValidatedCandidates);
  fields.insert(QStringLiteral("reused_hashes"), m_scanReusedHashes);
  fields.insert(QStringLiteral("content_hashed_files"), m_scanContentHashedFiles);
  fields.insert(QStringLiteral("content_hashed_bytes"), m_scanContentHashedBytes);
  fields.insert(QStringLiteral("active_validation_workers"), m_scanActiveValidationWorkers);
  fields.insert(QStringLiteral("content_reader_limit"), m_scanContentReaderLimit);
  fields.insert(QStringLiteral("phase"), static_cast<int>(m_scanPhase));
  fields.insert(QStringLiteral("pause_state"), static_cast<int>(m_scanPauseState));
  fields.insert(QStringLiteral("wait_reason"), static_cast<int>(m_scanWaitReason));
  fields.insert(QStringLiteral("rolling_head_slot"), static_cast<qint64>(m_scanRollingHeadSlotSequence));
  fields.insert(QStringLiteral("rolling_prepared_slot"), static_cast<qint64>(m_scanRollingPreparedSlotSequence));
  fields.insert(QStringLiteral("commit_metrics_valid"), m_scanRollingCommitMetricsValid);
  fields.insert(QStringLiteral("last_completed_head_slot"),
                static_cast<qint64>(m_scanRollingLastCompletedHeadSlotSequence));
  fields.insert(QStringLiteral("commit_duration_ms"), m_scanRollingCommitDurationMs);
  fields.insert(QStringLiteral("commit_overlap_ms"), m_scanRollingCommitOverlapMs);
  fields.insert(QStringLiteral("writer_queue_delay_ms"), m_scanRollingWriterQueueDelayMs);
  fields.insert(QStringLiteral("metadata_utilization"),
                QJsonObject::fromVariantMap(m_scanMetadataUtilization));
  // Correlate durable volume backlog with physical scheduler slots without
  // querying SQLite or logging locators, volume identities or free-form
  // errors. A volume ordinal is local to this snapshot; several volumes may
  // legitimately share one physical scheduler slot. Never sum per-scope
  // counters here: overlapping scopes can repeat a volume's file counts.
  const bool breakdownCurrent = m_scanBreakdownSampleElapsedMs >= 0
    && m_scanBreakdownSampleOperationId == m_activeScanOperationId
    && m_scanBreakdownSampleEpoch == m_dataEpoch;
  const qint64 observedElapsedMs = m_scanLifecycleTimer.isValid()
    ? qMax(m_scanElapsedMs, m_scanLifecycleTimer.elapsed()) : m_scanElapsedMs;
  // Age is since controller acceptance, not a fresh database probe. The
  // worker can retain a durable snapshot while later validation is active.
  fields.insert(QStringLiteral("volume_work_source"),
                QStringLiteral("last-accepted-durable-breakdown"));
  fields.insert(QStringLiteral("volume_work_age_basis"),
                QStringLiteral("controller-acceptance"));
  fields.insert(QStringLiteral("volume_work_sample_elapsed_ms"),
                breakdownCurrent ? m_scanBreakdownSampleElapsedMs : qint64{-1});
  fields.insert(
    QStringLiteral("volume_work_snapshot_revision"),
    breakdownCurrent ? static_cast<qint64>(m_scanBreakdownSampleRevision) : qint64{0});
  fields.insert(QStringLiteral("volume_work_age_ms"), breakdownCurrent
    ? qMax<qint64>(0, observedElapsedMs - m_scanBreakdownSampleElapsedMs) : qint64{-1});
  QJsonArray volumeWork;
  if (breakdownCurrent)
  {
    for (qsizetype ordinal = 0; ordinal < m_scanBreakdownSampleVolumes.size(); ++ordinal)
    {
      const ScanVolumeProgress& volume = m_scanBreakdownSampleVolumes.at(ordinal);
      volumeWork.push_back(QJsonObject{
        {QStringLiteral("volumeOrdinal"), static_cast<qint64>(ordinal)},
        {QStringLiteral("slot"), volume.metadataValidationTelemetryAvailable
          ? static_cast<qint64>(volume.schedulerDeviceSlot) : qint64{-1}},
        {QStringLiteral("filesPending"), qMax<qint64>(0, volume.filesPending)},
        {QStringLiteral("filesProcessed"), qMax<qint64>(0, volume.filesProcessed)},
        {QStringLiteral("filesDeferred"), qMax<qint64>(0, volume.filesDeferred)},
        {QStringLiteral("directoriesPending"), qMax<qint64>(0, volume.directoriesPending)},
        {QStringLiteral("changesPending"), qMax<qint64>(0, volume.changesPending)},
        {QStringLiteral("deferred"), volume.deferred},
        {QStringLiteral("metadataTelemetryAvailable"), volume.metadataValidationTelemetryAvailable}
      });
    }
  }
  fields.insert(QStringLiteral("volume_work"), volumeWork);
  fields.insert(QStringLiteral("native_sampled_read_bytes"),
                static_cast<qint64>(qMin<quint64>(
                  m_scanSampledReadBytes, std::numeric_limits<qint64>::max())));
  logScanDiagnosticEvent(m_activeScanOperationId, m_activeScanSchedulingMode,
                        QStringLiteral("scan_progress_snapshot"), std::move(fields));
}

void AppController::flushScanProgressUi(const bool oneSecondHeartbeat)
{
  logScanProgressSnapshot(oneSecondHeartbeat);
  if (!m_scanProgressUiNotificationPending && !m_scanProgressUiProgressPending
      && !m_scanProgressUiStatusPending)
  {
    // Emit the telemetry notifier once per heartbeat while a scan is active
    // so QML reevaluates the wall-clock rate as it naturally decays during a
    // quiet native or writer interval.
    if (m_scanning)
    {
      emit scanProgressCountsChanged();
      emit scanTelemetryChanged();
      emit scanPlateauDiagnosticsChanged();
    }
    return;
  }

  const bool progressPending = m_scanProgressUiProgressPending;
  const bool statusPending = m_scanProgressUiStatusPending;
  const QString pendingStatus = m_scanProgressUiPendingStatus;
  m_scanProgressUiNotificationPending = false;
  m_scanProgressUiProgressPending = false;
  m_scanProgressUiStatusPending = false;
  m_scanProgressUiPendingStatus.clear();
  emit scanStateChanged();
  emit scanFrontierProgressChanged();
  emit scanProgressCountsChanged();
  emit scanTelemetryChanged();
  emit scanPlateauDiagnosticsChanged();
  if (progressPending)
  {
    emit progressChanged();
  }
  if (statusPending)
  {
    setStatus(pendingStatus);
  }
}

bool AppController::hashDuringDiscoveryEnabled() const
{
  return m_hashDuringDiscoveryEnabled;
}

bool AppController::scanPaused() const
{
  return m_scanPaused;
}

int AppController::scanPauseState() const
{
  return static_cast<int>(m_scanPauseState);
}

bool AppController::canResumePausedScan() const
{
  return m_scanning
         && (m_scanPauseState == ScanPauseState::Pausing
             || m_scanPauseState == ScanPauseState::Paused)
         && !databaseFreeSpaceBelowMinimum();
}

QString AppController::resumePausedScanBlockReason() const
{
  if (m_scanning
      && (m_scanPauseState == ScanPauseState::Pausing
          || m_scanPauseState == ScanPauseState::Paused)
      && databaseFreeSpaceBelowMinimum())
  {
    return lowFreeDiskSpaceScanBlockReason();
  }
  return {};
}

void AppController::startScan()
{
  requestScanStart(false);
}

void AppController::restartScan()
{
  if (!m_scanStartRequestPending
      && (m_scanKind != ScanKind::ResumeBaseline || !canRequestScanStart()))
  {
    const QString reason = scanStartBlockReason();
    setStatus(reason.isEmpty()
                ? QStringLiteral("Nothing to restart yet. Start a new scan.")
                : reason);
    return;
  }
  requestScanStart(true);
}

void AppController::requestScanStart(const bool requestedRestart)
{
  const bool continuation = m_scanStartContinuationInvocation;
  if (!m_scanStartRequestPending)
  {
    m_scanStartRestartFromBeginning = requestedRestart;
    ++m_scanStartRequestGeneration;
    m_scanStartRequestDataEpoch = m_dataEpoch;
    m_scanStartRequestPending = true;
    m_scanStartOperationId =
      dedup::diagnostics::createOperationId(QStringLiteral("scan-start"));
    QJsonObject requestedFields;
    requestedFields.insert(
      QStringLiteral("request_generation"),
      static_cast<qint64>(m_scanStartRequestGeneration));
    requestedFields.insert(QStringLiteral("data_epoch"), static_cast<qint64>(m_dataEpoch));
    requestedFields.insert(QStringLiteral("gate"), QStringLiteral("user_request"));
    requestedFields.insert(QStringLiteral("restart_from_beginning"), requestedRestart);
    logScanDiagnosticEvent(
      m_scanStartOperationId,
      nextScanSchedulingMode(),
      QStringLiteral("scan_start_requested"),
      std::move(requestedFields));
    setScanStartState(ScanStartPhase::Requested);
  }
  else if (!continuation)
  {
    const QString detail = m_scanStartBlockReason.isEmpty()
                             ? QStringLiteral("A scan request is already being prepared.")
                             : m_scanStartBlockReason;
    QJsonObject duplicateFields;
    duplicateFields.insert(
      QStringLiteral("request_generation"),
      static_cast<qint64>(m_scanStartRequestGeneration));
    duplicateFields.insert(
      QStringLiteral("data_epoch"), static_cast<qint64>(m_scanStartRequestDataEpoch));
    duplicateFields.insert(QStringLiteral("gate"), QStringLiteral("duplicate_request"));
    duplicateFields.insert(
      QStringLiteral("reason"), dedup::diagnostics::sanitizeMessage(detail).left(512));
    logScanDiagnosticEvent(
      m_scanStartOperationId,
      nextScanSchedulingMode(),
      QStringLiteral("scan_start_rejected"),
      std::move(duplicateFields));
    setStatus(detail);
    return;
  }

  if (m_controlledShutdownRequested)
  {
    rejectScanStart(QStringLiteral("The app is closing."));
    return;
  }
  if (!ensureDatabaseReady(
        QStringLiteral("Wait for saved scan data to load before scanning.")))
  {
    setScanStartState(
      ScanStartPhase::WaitingForResults,
      QStringLiteral("Waiting for database initialization to finish."));
    return;
  }
  if (storageMaintenanceInProgress())
  {
    rejectScanStart(QStringLiteral("Saved scan data is being tidied up. Try again shortly."));
    return;
  }
  if (m_backgroundMaintenanceIdleTimer.isActive())
  {
    m_backgroundMaintenanceIdleTimer.stop();
  }

  if (m_scanIndexResetRequired || m_scanIndexResetInProgress)
  {
    rejectScanStart(QStringLiteral("Clear saved scan data first."));
    return;
  }
  if (m_scanCacheResetDrainActive)
  {
    rejectScanStart(QStringLiteral("Saved scan data is still being cleared."));
    return;
  }
  if (!m_durableScanRecoveryHealthy)
  {
    rejectScanStart(QStringLiteral("The last scan needs to be recovered first."));
    return;
  }

  if (m_trashOperationInProgress)
  {
    rejectScanStart(QStringLiteral("Files are still moving to the Recycle Bin."));
    return;
  }

  if (m_directoryIssueRetryInProgress || m_directoryIssueRetryWatcher.isRunning())
  {
    rejectScanStart(QStringLiteral("Folders are still being rechecked."));
    return;
  }

  if (m_scanning || m_scanFinishing || m_scanWatcher.isRunning())
  {
    rejectScanStart(QStringLiteral("The previous scan is still finishing."));
    return;
  }

  const QStringList scanScopes = activeScopes();
  const QStringList scanExcludedScopes = activeExcludedScopes();
  if (scanScopes.isEmpty())
  {
    rejectScanStart(QStringLiteral("Turn on at least one scan location."));
    return;
  }
  if (databaseFreeSpaceBelowMinimum())
  {
    m_scanStartBlockedByLowDiskSpace = true;
    rejectScanStart(lowFreeDiskSpaceScanBlockReason());
    return;
  }

  // Stop idle cache verification before synchronous scope authorization and
  // contract resolution. Both paths use the same writer/readers, so doing the
  // expensive checks first can make Restart appear to do nothing.
  if (m_backgroundCleanupWatcher.isRunning())
  {
    if (m_manualCacheVerification)
    {
      m_manualCacheVerificationPauseRequested = true;
      m_manualCacheVerificationCancelRequested = false;
      setCacheVerificationState(
        CacheVerificationState::Pausing,
        QStringLiteral("Pausing full verification before starting the scan."));
    }
    if (m_backgroundCleanupCancelToken)
    {
      m_backgroundCleanupCancelToken->store(true, std::memory_order_release);
    }
    if (m_cacheHealthSummaryCancelToken)
    {
      m_cacheHealthSummaryCancelToken->store(true, std::memory_order_release);
    }
    m_scanStartPendingAfterCleanup = true;
    setScanStartState(
      ScanStartPhase::StoppingMaintenance,
      QStringLiteral("Stopping cache verification before starting the scan."));
    setBackgroundCleanupInfo(QStringLiteral("Stopping cache verification for scan start..."));
    setStatus(QStringLiteral("Getting ready to scan: pausing the saved results check..."));
    return;
  }
  if (m_backgroundCleanupInProgress)
  {
    if (m_manualCacheVerification)
    {
      m_manualCacheVerificationPauseRequested = true;
      setCacheVerificationState(
        CacheVerificationState::Paused,
        QStringLiteral("Full verification paused before the scan started."));
    }
    setBackgroundCleanupInProgress(false);
    m_backgroundCleanupRequested = false;
    m_backgroundCleanupCancelToken.reset();
    clearRoutineBackgroundCleanupPresentation();
  }

  m_scanStartRequestDataEpoch = m_dataEpoch;

  QVector<dedup::PersistedScope> persistedScanConfiguration;
  persistedScanConfiguration.reserve(scanScopes.size());
  for (const QString& scope : scanScopes)
  {
    persistedScanConfiguration.push_back(
      dedup::PersistedScope{dedup::PersistedScopeKind::Included, scope});
  }
  const dedup::ScopeAuthorizationResult scanConfigurationAuthorization = authorizeScopes(
    persistedScanConfiguration, m_dataEpoch, true);
  const auto scanConfiguration = discoveryConfigurationForAuthorization(
    scanConfigurationAuthorization,
    scanExcludedScopes,
    dedup::MediaMode::Both,
    m_dataEpoch);
  // Included roots that are currently unavailable remain configured and are
  // safely skipped by the scan. They cannot participate in a contract-bound
  // excluded-work repair, so leave the digest empty and let the scan worker's
  // existing authorization path handle them fail-closed.
  m_scanStartExpectedConfigurationDigest = scanConfiguration.has_value()
                                             ? scanConfiguration->configurationDigest
                                             : QByteArray{};

  // Re-evaluate the current authorized roots immediately before dispatch so a
  // root replacement or configuration rollback cannot leave the button's
  // previously displayed contract stale.
  refreshIdleScanContract();
  m_scanStartRestartFromBeginning =
    m_scanStartRestartFromBeginning || m_discardSingleMediaScan;
  if (m_excludedWorkRepairWatcher.isRunning())
  {
    setScanStartState(
      ScanStartPhase::Repairing,
      QStringLiteral("Waiting for excluded scan-work repair to finish."));
    setStatus(QStringLiteral("Getting ready to scan..."));
    return;
  }
  // Exclusion repair remains required whenever path exclusions are
  // configured.  Directory-issue recovery is only a scan-start gate when the
  // authoritative current-session count says there is active issue work to
  // probe.  A scope enable/disable mutation can invalidate the generic
  // readiness token even when no issue rows exist; in that case there is no
  // recovery work to wait for and scanning must remain synchronous.
  const bool excludedWorkRepairProofSessionMatches =
    m_excludedWorkRepairReadySessionId == m_directoryIssueSessionId
    && m_directoryIssueRecoveryReadySessionId == m_directoryIssueSessionId;
  const bool excludedWorkRepairRequired =
    !m_discardSingleMediaScan
    && (!scanExcludedScopes.isEmpty() || m_directoryIssueActiveCount > 0)
    && m_scanStartExpectedConfigurationDigest.size() == 32
    && (m_excludedWorkRepairReadyDigest != m_scanStartExpectedConfigurationDigest
        || !excludedWorkRepairProofSessionMatches);
  if (excludedWorkRepairRequired)
  {
    setScanStartState(
      ScanStartPhase::Repairing,
      QStringLiteral("Checking excluded scan work and directory issues before scanning."));
    beginExcludedWorkRepairForScan();
    return;
  }
  if (m_backgroundCleanupCancelToken)
  {
    m_backgroundCleanupCancelToken->store(true);
  }
  if (m_cacheHealthSummaryCancelToken)
  {
    m_cacheHealthSummaryCancelToken->store(true, std::memory_order_release);
  }
  m_scanStartPendingAfterCleanup = false;

  // Any application-owned read snapshot can pin the WAL after the scan writer
  // starts growing it.  A low WAL at this instant is not a safe admission
  // proof: the reader may already be executing a long aggregate and can turn
  // the first few commits into a pinned checkpoint.  Cancel registered readers
  // and wait for their leases to leave before dispatching the scan, regardless
  // of the current WAL size.
  if (!databaseReadersIdle())
  {
    if (m_duplicateGroupsLoadCancelToken)
    {
      markDuplicateGroupsLoadPreemptedByScan();
      m_duplicateGroupsLoadCancelToken->store(true, std::memory_order_release);
    }
    if (m_partialResultsRefreshCancelToken)
    {
      m_partialResultsRefreshCancelToken->store(true, std::memory_order_release);
    }
    if (m_cacheHealthSummaryCancelToken)
    {
      m_cacheHealthSummaryCancelToken->store(true, std::memory_order_release);
    }
    if (m_storageDiagnosticsCancelToken)
    {
      m_storageDiagnosticsCancelToken->store(true, std::memory_order_release);
    }
    if (m_selectedFilesLoadCancelToken)
    {
      m_selectedFilesLoadCancelToken->store(true, std::memory_order_release);
    }
    if (m_selectedLocationIndexCancelToken)
    {
      m_selectedLocationIndexCancelToken->store(true, std::memory_order_release);
    }
    if (m_selectedLocationPageCancelToken)
    {
      m_selectedLocationPageCancelToken->store(true, std::memory_order_release);
    }
    if (m_excludedScopePruneCancelToken)
    {
      m_excludedScopePruneCancelToken->store(true, std::memory_order_release);
    }
    if (m_bulkMarkCancelToken)
    {
      m_bulkMarkCancelToken->store(true, std::memory_order_release);
    }
    if (m_duplicateReconciliationCancelToken)
    {
      m_duplicateReconciliationCancelToken->store(true, std::memory_order_release);
    }
    if (m_directoryIssuesLoadCancelToken)
    {
      m_directoryIssuesLoadCancelToken->store(true, std::memory_order_release);
    }
    if (m_directoryIssueCountCancelToken)
    {
      m_directoryIssueCountCancelToken->store(true, std::memory_order_release);
    }
    if (m_directoryIssueExclusionPreviewCancelToken)
    {
      m_directoryIssueExclusionPreviewCancelToken->store(true, std::memory_order_release);
    }
    if (m_databaseReadCoordinator)
    {
      // Callbacks only request cooperative cancellation; they do not wait on
      // SQLite from the UI thread.  The lease count is checked again by the
      // deferred continuation before admitting the writer.
      static_cast<void>(m_databaseReadCoordinator->cancelActiveReaders());
    }
    if (m_pendingDuplicateGroupsLoad.valid
        && m_pendingDuplicateGroupsLoad.progressiveResultsRefresh)
    {
      m_pendingDuplicateGroupsLoad = DuplicateGroupsLoadRequest();
    }
    setStatus(QStringLiteral("Getting ready to scan..."));
    setScanStartState(
      ScanStartPhase::WaitingForResults,
      QStringLiteral("Waiting for current database readers to finish closing."));
    if (!m_scanStartDeferredForDatabaseReader)
    {
      m_scanStartDeferredForDatabaseReader = true;
      QTimer::singleShot(
        kDeferredScanReaderRetryMs,
        this,
        &AppController::resumeDeferredScanStartAfterDatabaseReader);
    }
    return;
  }
  m_scanStartDeferredForDatabaseReader = false;

  // Consume the proof only after the reader-drain gate has actually opened.
  // A deferred retry re-enters startScan(); clearing it before that gate
  // succeeds causes the retry to schedule a second repair pass forever while
  // the first pass's reader is being cancelled.
  m_excludedWorkRepairReadySessionId = 0;
  m_excludedWorkRepairReadyDigest.clear();
  m_directoryIssueRecoveryReadySessionId = 0;

  if (!advanceDataEpoch())
  {
    rejectScanStart(QStringLiteral("The previous scan is finishing; wait before starting another."));
    return;
  }
  setScanStartState(ScanStartPhase::Dispatching);
  const bool restartFromBeginning = std::exchange(m_scanStartRestartFromBeginning, false);
  m_scanStartRequestPending = false;
  m_scanStartRequestDataEpoch = 0;
  // Grouping and folder disclosure are intentionally session-only review
  // state. A new scan starts a new result session even when hashes are reused.
  resetLocationGroupingSessionState();
  selectGroup(QString());
  m_activeScanSchedulingMode = nextScanSchedulingMode();
  m_activeHashDuringDiscovery = m_hashDuringDiscoveryEnabled;
  refreshSourceVolumeStatus(scanScopes);
  m_scanning = true;
  emit storageDiagnosticsChanged();
  clearRoutineBackgroundCleanupPresentation();
  // Start the no-progress clock at accepted dispatch rather than waiting for
  // the first worker packet.  Bootstrap, reader admission, or native-open
  // stalls before that packet must still become visible to the user.
  m_lastScanProgressAtMs = QDateTime::currentMSecsSinceEpoch();
  const ScanKind startingKind = restartFromBeginning ? ScanKind::NewBaseline : m_scanKind;
  const ScanPhase startingPhase =
    startingKind == ScanKind::JournalDelta
      ? ScanPhase::DeltaApplying
      : (startingKind == ScanKind::FallbackTraversal ? ScanPhase::FallbackTraversal
                                                     : ScanPhase::BaselineDiscovery);
  applyScanState(
    startingPhase,
    startingKind,
    startingKind == ScanKind::JournalDelta && m_baselineCoverageComplete,
    restartFromBeginning ? 0 : m_directoriesCompleted,
    restartFromBeginning ? 0 : m_directoriesPending,
    0,
    restartFromBeginning ? 0 : m_changedFilesPending);
  m_resultsReadyForTrash = false;
  setScanPauseState(ScanPauseState::Running);
  m_progress = 0.0;
  m_scanProcessed = 0;
  m_scanUniqueChecked = {};
  m_scanUniqueCheckedSessionFloor = 0;
  m_scanUniqueCheckedGenerationFloor = 0;
  m_scanProcessedBaseline = 0;
  m_scanProcessedBaselineKnown = false;
  m_scanTotal = 0;
  m_scanDiscoveredCandidates = 0;
  m_scanPlannedTotal = 0;
  m_scanPlannedTotalFinal = false;
  m_scanPlannedTotalProvisional = false;
  m_scanCandidatePlanGeneration = 0;
  m_scanRecheckPass =
    !restartFromBeginning && m_durableSessionFallbackTraversal
    && !m_durableSessionFallbackDigest.isEmpty()
    && m_durableSessionFallbackDigest == m_scanStartExpectedConfigurationDigest;
  m_scanCandidatePlanInvalidated = false;
  m_scanInvalidatedPlanGeneration = 0;
  m_scanRemainingKnown = 0;
  m_scanElapsedMs = 0;
  clearRecentScanDiscoveryMovement();
  m_scanEstimatedRemainingMs = -1;
  m_scanEtaStable = false;
  m_scanRateSamples.clear();
  m_scanRateLastProcessed = 0;
  m_scanResumeEtaOverride = false;
  m_scanResumeRateWarmupPending = false;
  m_scanResumeRateUsefulSamples = 0;
  m_scanRateSamples.push_back(
    ScanRateSample{QDateTime::currentMSecsSinceEpoch(), 0});
  m_scanProgressUiBatching = false;
  m_scanProgressUiNotificationPending = false;
  m_scanProgressUiProgressPending = false;
  m_scanProgressUiPendingStatus.clear();
  m_scanProgressUiStatusPending = false;
  m_lastCommittedResultsGenerationRequested = 0;
  m_scanPlateauHeartbeatTimer.start();
  m_latestCommittedResultsGenerationObserved = 0;
  m_lastAcceptedWorkerTelemetryRevision = 0;
  setScanCancellationStep(ScanCancellationStep::None);
  setScanTermination(dedup::ScanTerminationReason::None);
  m_volumeLastProgressAtMs.clear();
  m_volumeLastProgressWork.clear();
  applyScanTelemetry(ScanProgress{});
  m_scanStartingDuplicateGroupTotalCount = m_duplicateGroupTotalCount;
  m_scanStartingDuplicateGroupTotalCountKnown = m_duplicateGroupTotalCountKnown;
  m_pendingScanCommittedFileResults = 0;
  m_scanCommitSummaryPending = true;
  if (!m_lastScanCommitSummary.isEmpty())
  {
    m_lastScanCommitSummary.clear();
    emit scanCommitSummaryChanged();
  }
  m_duplicateGroupPageOffset = 0;
  if (
    m_duplicateGroupsCanLoadMore || m_duplicateGroupsCanLoadPrevious
    || m_duplicateGroupsLoadingMore)
  {
    m_duplicateGroupsCanLoadMore = false;
    m_duplicateGroupsCanLoadPrevious = false;
    m_duplicateGroupsLoadingMore = false;
    emit duplicateGroupPaginationChanged();
  }
  m_restorePersistedResultsAfterIncompleteScan = m_sessionResultsAvailable;
  const bool retainCommittedGroups =
    (m_duplicateGroupProvenance == DuplicateGroupProvenance::Committed
     || m_duplicateGroupProvenance == DuplicateGroupProvenance::Partial)
    && !m_duplicateGroupData.isEmpty() && !m_duplicateGroupModel->isEmpty();
  setShowingPreviousResults(retainCommittedGroups);
  const bool hadDuplicateGroupVariants = !m_duplicateGroupModel->isEmpty();
  const bool hadSelectedFileVariants = !m_selectedFileModel->isEmpty();
  if (!retainCommittedGroups)
  {
    clearContainer(m_duplicateGroupData, true);
    m_duplicateGroupModel->clear(true);
    m_duplicateGroupProvenance = DuplicateGroupProvenance::None;
    setOverviewMetrics({});
  }
  clearGroupFileCaches(true);
  clearGroupMarkStateCache(true);
  m_selectedFileModel->clear(true);
  m_cancelScanDiagnosticPublished = false;
  m_activeSelectedFilesLoadGroupKey.clear();
  m_pendingSelectedFilesLoad = SelectedFilesLoadRequest();
  m_activeDuplicateGroupsLoadRequest = DuplicateGroupsLoadRequest();
  m_pendingDuplicateGroupsLoad = DuplicateGroupsLoadRequest();
  m_sessionResultsAvailable = false;
  if (!m_markedForTrash.isEmpty())
  {
    clearAllMarkedForTrash();
    notifyMarkedForTrashChanged();
  }
  if (retainCommittedGroups)
  {
    // The group identities remain useful context while discovery runs, but stale marks and
    // selected-file details must not cross the scan epoch. Rebuilding also moves thumbnail
    // requests to the new data epoch so older preview jobs are cancelled.
    rebuildGroupVariantsFromData();
  }

  emit scanningChanged();
  notifyCanMoveMarkedToTrashDependencyChanged();
  emit progressChanged();
  emit scanProgressCountsChanged();
  if (hadDuplicateGroupVariants && !retainCommittedGroups)
  {
    emit duplicateGroupsChanged();
  }
  if (hadSelectedFileVariants)
  {
    emit selectedFilesChanged();
  }

  setStatus(restartFromBeginning ? QStringLiteral("Starting over from the beginning...")
                                : QStringLiteral("Starting scan..."));

  ScanRequest request;
  request.restartFromBeginning = restartFromBeginning;
  request.databasePath = m_database.databasePath();
  request.scopes = scanScopes;
  request.retainedCacheScopes = resultScopes();
  request.excludedScopes = scanExcludedScopes;
  request.locatorOnlyExcludedScopes = scanExcludedScopes;
  request.mediaMode = dedup::MediaMode::Both;
  request.schedulingMode = m_activeScanSchedulingMode;
  request.hashDuringDiscovery = m_activeHashDuringDiscovery;
  request.retryDeferredVolumeKeys = m_retryDeferredVolumeKeys;
  request.writeCoordinator = m_dbWriteCoordinator;
  request.resourceGovernor = m_resourceGovernor;
  request.workScheduler = m_workScheduler;
  if (m_scanRequestConfiguratorForTesting)
  {
    m_scanRequestConfiguratorForTesting(request);
  }

  m_scanControl = std::make_shared<ScanControl>(m_dataEpoch);
  m_activeScanOperationId = dedup::diagnostics::createOperationId(QStringLiteral("scan"));
  request.context.operationId = m_activeScanOperationId;
  request.context.dataEpoch = m_dataEpoch;
  // ScanControl is the sole cancellation/publication arbiter. Do not expose a
  // writable alias through OperationContext, which would bypass CommitOwned.
  request.context.cancellationToken.reset();

  releaseDatabaseReadBarrierSession(m_databaseReadBarrierSession);
  m_databaseReadBarrierSession = std::make_shared<DatabaseReadBarrierSession>();
  const std::shared_ptr<DatabaseReadCoordinator> readCoordinator = m_databaseReadCoordinator;
  const std::shared_ptr<DatabaseReadBarrierSession> readBarrierSession =
    m_databaseReadBarrierSession;
  const QString readBarrierOperationId = m_activeScanOperationId;
  const dedup::ScanSchedulingMode readBarrierMode = m_activeScanSchedulingMode;
  if (!request.rollingReaderBarrier)
  {
    request.rollingReaderBarrier =
      [readCoordinator,
       readBarrierSession,
       readBarrierOperationId,
       readBarrierMode](const RollingReaderBarrierRequest& barrierRequest) {
        RollingReaderBarrierResult result;
        if (!readCoordinator || !readBarrierSession)
        {
          result.outcome = RollingReaderBarrierOutcome::Failed;
          result.detail = QStringLiteral("The database reader coordinator is unavailable.");
          return result;
        }

        std::shared_ptr<DatabaseReadBarrier> barrier;
        bool alreadyDrained = false;
        {
          std::lock_guard lock(readBarrierSession->mutex);
          if (!readBarrierSession->barrier)
          {
            readBarrierSession->barrier = std::make_shared<DatabaseReadBarrier>(
              readCoordinator->beginBarrier(QStringLiteral("rolling WAL checkpoint")));
            readBarrierSession->appReadersDrained = false;
          }
          readBarrierSession->request = barrierRequest;
          barrier = readBarrierSession->barrier;
          alreadyDrained = readBarrierSession->appReadersDrained;
        }

        if (alreadyDrained)
        {
          result.outcome = RollingReaderBarrierOutcome::ExternalPinned;
          result.detail = QStringLiteral(
            "Waiting for an external database reader before saving verified progress.");
          return result;
        }

        const QVector<DatabaseReadOwner> owners = readCoordinator->activeReaders();
        QJsonObject startFields;
        startFields.insert(QStringLiteral("attempt"), barrierRequest.attempt);
        startFields.insert(QStringLiteral("target_candidates"), barrierRequest.targetCandidates);
        startFields.insert(QStringLiteral("active_readers"), owners.size());
        if (!owners.isEmpty())
        {
          const DatabaseReadOwner& oldest = owners.front();
          startFields.insert(QStringLiteral("reader_kind"), databaseReadKindName(oldest.kind));
          startFields.insert(QStringLiteral("reader_operation_id"), oldest.operationId);
          startFields.insert(QStringLiteral("reader_age_ms"), oldest.ageMs);
          startFields.insert(QStringLiteral("reader_process_id"), oldest.processId);
        }
        logScanDiagnosticEvent(
          readBarrierOperationId,
          readBarrierMode,
          QStringLiteral("database_reader_barrier_started"),
          std::move(startFields));

        const DatabaseReadBarrierResult drained =
          barrier->cancelAndWait(DatabaseReadCoordinator::kDefaultDrainTimeout);
        result.waitedMs = drained.waitedMs;
        if (!drained.drained)
        {
          result.outcome = RollingReaderBarrierOutcome::ExternalPinned;
          result.detail = QStringLiteral(
            "Waiting for an application database reader to close before saving.");
          QJsonObject failureFields;
          failureFields.insert(QStringLiteral("waited_ms"), drained.waitedMs);
          failureFields.insert(QStringLiteral("remaining_readers"), drained.activeReaders);
          if (!drained.remainingOwners.isEmpty())
          {
            const DatabaseReadOwner& oldest = drained.remainingOwners.front();
            failureFields.insert(QStringLiteral("reader_kind"), databaseReadKindName(oldest.kind));
            failureFields.insert(QStringLiteral("reader_operation_id"), oldest.operationId);
            failureFields.insert(QStringLiteral("reader_age_ms"), oldest.ageMs);
            failureFields.insert(QStringLiteral("reader_process_id"), oldest.processId);
          }
          logScanDiagnosticEvent(
            readBarrierOperationId,
            readBarrierMode,
            QStringLiteral("database_reader_barrier_timeout"),
            std::move(failureFields));
          return result;
        }

        {
          std::lock_guard lock(readBarrierSession->mutex);
          readBarrierSession->appReadersDrained = true;
        }
        result.outcome = RollingReaderBarrierOutcome::Drained;
        result.detail = QStringLiteral(
          "Waiting for duplicate-results reader to close before saving.");
        QJsonObject drainedFields;
        drainedFields.insert(QStringLiteral("waited_ms"), drained.waitedMs);
        drainedFields.insert(QStringLiteral("cancel_requested"), drained.cancellationIssued);
        logScanDiagnosticEvent(
          readBarrierOperationId,
          readBarrierMode,
          QStringLiteral("database_reader_barrier_drained"),
          std::move(drainedFields));
        return result;
      };
  }
  if (!request.rollingReaderBarrierReleased)
  {
    request.rollingReaderBarrierReleased =
      [readBarrierSession,
       readBarrierOperationId,
       readBarrierMode](const RollingReaderBarrierRequest& barrierRequest) {
        releaseDatabaseReadBarrierSession(readBarrierSession);
        QJsonObject fields;
        fields.insert(QStringLiteral("attempt"), barrierRequest.attempt);
        fields.insert(QStringLiteral("target_candidates"), barrierRequest.targetCandidates);
        logScanDiagnosticEvent(
          readBarrierOperationId,
          readBarrierMode,
          QStringLiteral("database_reader_barrier_released"),
          std::move(fields));
      };
  }

  m_scanGeneration += 1;
  const quint64 scanGeneration = m_scanGeneration;
  m_partialPersistenceInProgress = false;
  m_pendingPartialPersistenceResult.reset();
  m_partialPersistenceOperationId = m_activeScanOperationId;
  m_partialPersistenceDataEpoch = m_dataEpoch;
  m_partialPersistenceScanGeneration = scanGeneration;
  const QPointer<AppController> partialPersistenceController(this);
  const std::shared_ptr<AsyncCallbackGate> partialPersistenceGate = m_asyncCallbackGate;
  const QString partialPersistenceOperationId = m_activeScanOperationId;
  const quint64 partialPersistenceDataEpoch = m_dataEpoch;
  request.partialPersistenceFinished =
    [partialPersistenceController,
     partialPersistenceGate,
     partialPersistenceOperationId,
     partialPersistenceDataEpoch,
     scanGeneration](const PartialScanPersistenceResult& persistenceResult) {
      if (
        !partialPersistenceController || !partialPersistenceGate
        || partialPersistenceGate->closed.load(std::memory_order_acquire))
      {
        return;
      }
      QMetaObject::invokeMethod(
        partialPersistenceController,
        [partialPersistenceController,
         partialPersistenceGate,
         persistenceResult,
         partialPersistenceOperationId,
         partialPersistenceDataEpoch,
         scanGeneration]() mutable {
          if (
            !partialPersistenceController || !partialPersistenceGate
            || partialPersistenceGate->closed.load(std::memory_order_acquire))
          {
            return;
          }
          partialPersistenceController->handlePartialScanPersistenceFinished(
            std::move(persistenceResult),
            partialPersistenceOperationId,
            partialPersistenceDataEpoch,
            scanGeneration);
        },
        Qt::QueuedConnection);
    };
  if (!m_scanProgressMailbox->beginEpoch(scanGeneration))
  {
    m_scanPlateauHeartbeatTimer.stop();
    m_scanControl.reset();
    m_activeScanOperationId.clear();
    m_scanning = false;
    clearRecentScanDiscoveryMovement();
    emit storageDiagnosticsChanged();
    m_sessionResultsAvailable = retainCommittedGroups;
    m_restorePersistedResultsAfterIncompleteScan = false;
    setShowingPreviousResults(false);
    if (retainCommittedGroups)
    {
      rebuildGroupVariantsFromData();
    }
    setScanStartState(
      ScanStartPhase::Blocked,
      QStringLiteral("The scan progress channel could not be initialized."));
    setStatus(QStringLiteral("Couldn't start the scan. Try again."));
    emit scanningChanged();
    notifyCanMoveMarkedToTrashDependencyChanged();
    return;
  }
  const auto progressProducer = m_scanProgressMailbox->producer();
  m_scanLifecycleTimer.start();
  QJsonObject startFields;
  startFields.insert(QStringLiteral("elapsed_ns"), qint64{0});
  startFields.insert(
    QStringLiteral("hash_during_discovery"),
    !m_activeHashDuringDiscovery
      ? QStringLiteral("off")
      : m_activeScanSchedulingMode == dedup::ScanSchedulingMode::Cleanup
      ? QStringLiteral("suppressed_by_cleanup")
      : QStringLiteral("on"));
  logScanDiagnosticEvent(
    m_activeScanOperationId,
    m_activeScanSchedulingMode,
    QStringLiteral("scan_mode"),
    std::move(startFields));
  QJsonObject dispatchFields;
  dispatchFields.insert(
    QStringLiteral("request_generation"),
    static_cast<qint64>(m_scanStartRequestGeneration));
  dispatchFields.insert(QStringLiteral("data_epoch"), static_cast<qint64>(m_dataEpoch));
  dispatchFields.insert(QStringLiteral("included_scopes"), scanScopes.size());
  dispatchFields.insert(QStringLiteral("user_physical_exclusions"), 0);
  dispatchFields.insert(
    QStringLiteral("contract_only_exclusions"), scanExcludedScopes.size());
  dispatchFields.insert(QStringLiteral("gate"), QStringLiteral("worker_dispatch"));
  logScanDiagnosticEvent(
    m_scanStartOperationId,
    m_activeScanSchedulingMode,
    QStringLiteral("scan_start_dispatched"),
    std::move(dispatchFields));
  QFuture<ScanResult> future = ScanCoordinator::start(
    request, m_scanControl,
    [progressProducer, scanGeneration,
     operationId = request.context.operationId,
     dataEpoch = request.context.dataEpoch](const ScanProgress& progressPacket) {
      ScanProgress boundProgress = progressPacket;
      boundProgress.operationId = operationId;
      boundProgress.dataEpoch = dataEpoch;
      static_cast<void>(progressProducer.publish(scanGeneration, std::move(boundProgress)));
    });
  m_scanWatcher.setFuture(future);
  // Preparation has completed.  Keep the scan's own phase authoritative from
  // this point onward; the start coordinator must not remain in Dispatching
  // while the worker is running or after it finishes.
  setScanStartState(ScanStartPhase::Idle);
  m_scanStartOperationId.clear();
  m_retryDeferredVolumeKeys.clear();
}

void AppController::cancelScan()
{
  if (!m_scanning || !m_scanControl)
  {
    return;
  }

  if (!ScanCoordinator::cancel(m_scanControl))
  {
    // An aborting scan (shutdown, changed locations, safety abort) is stopping, not finishing.
    const bool aborting = m_scanControl->state() == ScanControl::State::AbortRequested;
    setScanPhase(aborting ? ScanPhase::Cancelling : ScanPhase::Finalizing);
    setStatus(
      aborting ? QStringLiteral("Cancelling scan...") : QStringLiteral("Finishing scan..."));
    return;
  }

  if (!m_cancelScanDiagnosticPublished)
  {
    m_cancelScanDiagnosticPublished = true;
    QJsonObject fields;
    fields.insert(QStringLiteral("cancellation_origin"), QStringLiteral("user"));
    fields.insert(
      QStringLiteral("termination_reason"),
      scanTerminationReasonName(dedup::ScanTerminationReason::UserCancellation));
    logScanDiagnosticEvent(
      m_activeScanOperationId,
      m_activeScanSchedulingMode,
      QStringLiteral("scan_cancel_requested"),
      std::move(fields));
  }
  setScanTermination(
    dedup::ScanTerminationReason::UserCancellation, dedup::ScanCancellationOrigin::User);
  setScanPauseState(ScanPauseState::Running);

  setScanPhase(ScanPhase::Cancelling);
  setScanCancellationStep(ScanCancellationStep::Requested);
  setStatus(QStringLiteral("Cancelling scan..."));
}

void AppController::pauseScan()
{
  if (
    !m_scanning || m_scanPauseState != ScanPauseState::Running || m_scanPaused
    || !m_scanControl)
  {
    return;
  }

  ScanCoordinator::pause(m_scanControl);
  m_scanEstimatedRemainingMs = -1;
  m_scanEtaStable = false;
  emit scanProgressCountsChanged();
  setScanPauseState(ScanPauseState::Pausing);
  setStatus(QStringLiteral("Pausing..."));
}

void AppController::resumeScan()
{
  if (
    !m_scanning
    || (m_scanPauseState != ScanPauseState::Pausing
        && m_scanPauseState != ScanPauseState::Paused)
    || !m_scanControl)
  {
    return;
  }
  if (databaseFreeSpaceBelowMinimum())
  {
    setStatus(lowFreeDiskSpaceScanBlockReason());
    return;
  }

  // A pause can last longer than the plateau threshold.  Start a fresh
  // no-progress window when the user resumes so the old pre-pause age cannot
  // immediately surface as a stale "No recent progress" warning while the
  // worker is acknowledging the resume request.  Publish the reset before
  // the pause-state signal: QML observes that signal synchronously and must
  // never render the pre-pause age for the first Resuming frame.
  m_lastScanProgressAtMs = QDateTime::currentMSecsSinceEpoch();
  emit scanPlateauDiagnosticsChanged();
  resetScanRateBaseline();
  m_scanValidationFilesPerSecond = 0.0;
  m_scanEstimatedRemainingMs = -1;
  m_scanEtaStable = false;
  // The compatibility worker rate and ETA are both operation telemetry.  A
  // long pause must not leave either pre-pause value visible while the first
  // post-resume packet is still in flight.
  emit scanProgressCountsChanged();
  emit scanTelemetryChanged();
  ScanCoordinator::resume(m_scanControl);
  setScanPauseState(ScanPauseState::Resuming);
  setStatus(QStringLiteral("Resuming scan..."));
}

void AppController::retrySlowScope(const QString& volumeKeyHex)
{
  if (m_scanning || m_scanPhase != ScanPhase::Idle || !m_databaseReady)
  {
    setStatus(QStringLiteral("Wait a moment, then retry the slow folder."));
    return;
  }
  const QByteArray normalizedHex = volumeKeyHex.trimmed().toLatin1().toLower();
  const QByteArray volumeKey = QByteArray::fromHex(normalizedHex);
  if (volumeKey.isEmpty() || volumeKey.toHex() != normalizedHex)
  {
    setStatus(QStringLiteral("Couldn't retry that folder. Try again."));
    return;
  }
  if (!m_retryDeferredVolumeKeys.contains(volumeKey))
  {
    m_retryDeferredVolumeKeys.push_back(volumeKey);
  }
  setStatus(QStringLiteral("Retrying the slow folder..."));
  QMetaObject::invokeMethod(this, &AppController::startScan, Qt::QueuedConnection);
}

void AppController::setHashDuringDiscoveryEnabled(const bool enabled)
{
  if (enabled == m_hashDuringDiscoveryEnabled)
  {
    return;
  }

  // The running scan keeps the order it started with; the worker request is
  // immutable once dispatched.
  if (
    m_scanning || m_scanFinishing || m_partialPersistenceInProgress
    || m_scanWatcher.isRunning() || m_scanIndexResetRequired
    || m_scanIndexResetInProgress)
  {
    setStatus(QStringLiteral("This setting can only be changed before a scan starts."));
    return;
  }

  m_hashDuringDiscoveryEnabled = enabled;
  QSettings settings;
  settings.setValue(QStringLiteral("Scan/HashDuringDiscovery"), enabled);
  settings.sync();
  emit hashDuringDiscoveryEnabledChanged();
  setStatus(
    enabled ? QStringLiteral("Files will be checked while the scan is still finding them.")
            : QStringLiteral("The scan will find all files first, then check them."));
}

dedup::ScanSchedulingMode AppController::nextScanSchedulingMode() const noexcept
{
  return m_cleanupModeEnabled ? dedup::ScanSchedulingMode::Cleanup
                              : dedup::ScanSchedulingMode::Deduplicate;
}

void AppController::setScanStartState(
  const ScanStartPhase phase, const QString& blockReason)
{
  const QString boundedReason = blockReason.trimmed();
  if (m_scanStartPhase == phase && m_scanStartBlockReason == boundedReason)
  {
    return;
  }
  const ScanStartPhase previousPhase = m_scanStartPhase;
  m_scanStartPhase = phase;
  m_scanStartBlockReason = boundedReason;
  if (phase != ScanStartPhase::Blocked)
  {
    m_scanStartBlockedByLowDiskSpace = false;
  }
  emit scanStartStateChanged();
  emit storageDiagnosticsChanged();
  notifyCanMoveMarkedToTrashDependencyChanged();

  QJsonObject transitionFields;
  transitionFields.insert(
    QStringLiteral("request_generation"),
    static_cast<qint64>(m_scanStartRequestGeneration));
  transitionFields.insert(
    QStringLiteral("data_epoch"), static_cast<qint64>(m_scanStartRequestDataEpoch));
  transitionFields.insert(QStringLiteral("from"), scanStartPhaseName(previousPhase));
  transitionFields.insert(QStringLiteral("to"), scanStartPhaseName(phase));
  transitionFields.insert(QStringLiteral("gate"), scanStartPhaseName(phase));
  transitionFields.insert(QStringLiteral("request_pending"), m_scanStartRequestPending);
  if (!boundedReason.isEmpty())
  {
    transitionFields.insert(
      QStringLiteral("reason"), dedup::diagnostics::sanitizeMessage(boundedReason).left(512));
  }
  logScanDiagnosticEvent(
    m_scanStartOperationId,
    nextScanSchedulingMode(),
    QStringLiteral("scan_start_phase_changed"),
    transitionFields);
  if (phase == ScanStartPhase::Blocked)
  {
    transitionFields.insert(QStringLiteral("gate"), QStringLiteral("terminal_rejection"));
    logScanDiagnosticEvent(
      m_scanStartOperationId,
      nextScanSchedulingMode(),
      QStringLiteral("scan_start_rejected"),
      std::move(transitionFields));
    m_scanStartOperationId.clear();
  }
  else if (phase != ScanStartPhase::Idle && !m_scanStartInvariantCheckPending)
  {
    m_scanStartInvariantCheckPending = true;
    QTimer::singleShot(0, this, &AppController::verifyScanStartInvariant);
  }
  else if (phase == ScanStartPhase::Idle)
  {
    m_scanStartOperationId.clear();
  }
}

void AppController::rejectScanStart(const QString& reason)
{
  m_scanStartRequestPending = false;
  m_scanStartRestartFromBeginning = false;
  m_scanStartPendingAfterCleanup = false;
  m_scanStartDeferredForDatabaseReader = false;
  m_scanStartRequestDataEpoch = 0;
  m_scanStartExpectedConfigurationDigest.clear();
  setScanStartState(ScanStartPhase::Blocked, reason);
  if (!reason.isEmpty())
  {
    setStatus(reason);
  }
}

void AppController::invalidatePendingScanStart(const QString& reason)
{
  if (!m_scanStartRequestPending || m_scanStartContinuationInvocation)
  {
    return;
  }
  m_scanStartRequestPending = false;
  m_scanStartRestartFromBeginning = false;
  m_scanStartPendingAfterCleanup = false;
  m_scanStartRequestDataEpoch = 0;
  m_scanStartExpectedConfigurationDigest.clear();
  setScanStartState(
    ScanStartPhase::Blocked,
    reason.isEmpty() ? QStringLiteral("Scan configuration changed; request cancelled.") : reason);
  if (!reason.isEmpty())
  {
    setStatus(reason);
  }
}

void AppController::continuePendingScanStart()
{
  if (!m_scanStartRequestPending || m_shuttingDown)
  {
    return;
  }
  m_scanStartContinuationInvocation = true;
  startScan();
  m_scanStartContinuationInvocation = false;
}

void AppController::verifyScanStartInvariant()
{
  m_scanStartInvariantCheckPending = false;
  if (m_scanStartPhase == ScanStartPhase::Idle || m_scanStartPhase == ScanStartPhase::Blocked)
  {
    return;
  }

  const bool owned =
    m_scanStartRequestPending || m_scanStartPendingAfterCleanup
    || m_scanStartDeferredForDatabaseReader || m_scanning || m_scanFinishing
    || m_scanWatcher.isRunning() || m_partialPersistenceInProgress
    || m_scanResultsReloadPending || m_excludedWorkRepairWatcher.isRunning()
    || m_backgroundCleanupWatcher.isRunning();
  if (owned)
  {
    return;
  }

  QJsonObject invariantFields;
  invariantFields.insert(
    QStringLiteral("request_generation"),
    static_cast<qint64>(m_scanStartRequestGeneration));
  invariantFields.insert(QStringLiteral("phase"), scanStartPhaseName(m_scanStartPhase));
  invariantFields.insert(QStringLiteral("gate"), QStringLiteral("orphaned_non_terminal_phase"));
  logScanDiagnosticEvent(
    m_scanStartOperationId,
    nextScanSchedulingMode(),
    QStringLiteral("scan_start_invariant_failed"),
    std::move(invariantFields));
  rejectScanStart(QStringLiteral("Scan preparation stopped before dispatch. Try again."));
}

void AppController::setScanPauseState(const ScanPauseState state)
{
  const bool pausedOrPausing =
    state == ScanPauseState::Pausing || state == ScanPauseState::Paused;
  const bool stateChanged = m_scanPauseState != state;
  const bool pausedFlagChanged = m_scanPaused != pausedOrPausing;
  if (!stateChanged && !pausedFlagChanged)
  {
    return;
  }

  if (state == ScanPauseState::Pausing || state == ScanPauseState::Paused)
  {
    clearRecentScanDiscoveryMovement();
  }
  m_scanPauseState = state;
  // The boolean scanPaused property drives the QML pause affordances: a
  // pause request is already a non-runnable state, while Resuming is not.
  m_scanPaused = pausedOrPausing;
  if (stateChanged)
  {
    emit scanPauseStateChanged();
  }
  if (pausedFlagChanged)
  {
    emit scanPausedChanged();
  }
}

void AppController::clearRecentScanDiscoveryMovement()
{
  if (!m_scanDiscoveryRecentlyMoved && m_scanDiscoveryLastMovedAtMs == 0)
  {
    return;
  }
  m_scanDiscoveryRecentlyMoved = false;
  m_scanDiscoveryLastMovedAtMs = 0;
  if (m_scanProgressUiBatching)
  {
    m_scanProgressUiNotificationPending = true;
  }
  else
  {
    emit scanTelemetryChanged();
  }
}

void AppController::setScanPhase(const ScanPhase phase)
{
  // Cancellation is intentionally sticky. Late worker progress is useful for
  // telemetry, but it must never make the controls look runnable again while
  // cancellation persistence or the authoritative result reload is pending.
  const ScanPhase effectivePhase =
    m_scanning && m_scanPhase == ScanPhase::Cancelling && phase != ScanPhase::Cancelling
      ? ScanPhase::Cancelling
      : phase;
  if (m_scanPhase == effectivePhase)
  {
    return;
  }
  m_scanPhase = effectivePhase;
  emit scanStateChanged();
  notifyCanMoveMarkedToTrashDependencyChanged();
}

void AppController::setScanKind(const ScanKind kind)
{
  if (m_scanKind == kind)
  {
    return;
  }
  m_scanKind = kind;
  emit scanStateChanged();
}

void AppController::applyScanState(
  const ScanPhase phase,
  const ScanKind kind,
  const bool coverageComplete,
  const qint64 directoriesCompleted,
  const qint64 directoriesPending,
  const qint64 changedFilesProcessed,
  const qint64 changedFilesPending)
{
  const ScanPhase effectivePhase =
    m_scanning && m_scanPhase == ScanPhase::Cancelling && phase != ScanPhase::Cancelling
      ? ScanPhase::Cancelling
      : phase;
  const bool stateChanged =
    m_scanPhase != effectivePhase || m_scanKind != kind
    || m_baselineCoverageComplete != coverageComplete;
  const bool frontierChanged =
    m_directoriesCompleted != qMax<qint64>(0, directoriesCompleted)
    || m_directoriesPending != qMax<qint64>(0, directoriesPending)
    || m_changedFilesProcessed != qMax<qint64>(0, changedFilesProcessed)
    || m_changedFilesPending != qMax<qint64>(0, changedFilesPending);
  m_scanPhase = effectivePhase;
  m_scanKind = kind;
  m_baselineCoverageComplete = coverageComplete;
  m_directoriesCompleted = qMax<qint64>(0, directoriesCompleted);
  m_directoriesPending = qMax<qint64>(0, directoriesPending);
  m_changedFilesProcessed = qMax<qint64>(0, changedFilesProcessed);
  m_changedFilesPending = qMax<qint64>(0, changedFilesPending);
  if (stateChanged)
  {
    if (m_scanProgressUiBatching)
    {
      m_scanProgressUiNotificationPending = true;
    }
    else
    {
      emit scanStateChanged();
    }
    notifyCanMoveMarkedToTrashDependencyChanged();
  }
  if (frontierChanged)
  {
    if (m_scanProgressUiBatching)
    {
      m_scanProgressUiNotificationPending = true;
    }
    else
    {
      emit scanFrontierProgressChanged();
    }
  }
}

void AppController::resetScanProgressState()
{
  // Like processed/plan counts, the committed membership snapshot survives
  // idle UI/reader settlement. New operations and plan invalidation reset it.
  m_scanBreakdownSampleElapsedMs = -1;
  m_scanBreakdownSampleOperationId.clear();
  m_scanBreakdownSampleEpoch = 0;
  m_scanBreakdownSampleRevision = 0;
  m_scanBreakdownSampleScopes.clear();
  m_scanBreakdownSampleVolumes.clear();
  m_metadataUtilizationSamples.clear();
  m_scanMetadataUtilization.clear();
  m_metadataUtilizationOperationId.clear();
  m_scanSampledReadBytes = 0;
  m_nativeReadProgressOperationId.clear();
  m_nativeReadProgressEpoch = 0;
  m_lastScanProgressAtMs = 0;
  m_lastAcceptedWorkerTelemetryRevision = 0;
  m_scanRateSamples.clear();
  m_scanRateLastProcessed = 0;
  m_scanResumeEtaOverride = false;
  m_scanResumeRateWarmupPending = false;
  m_scanResumeRateUsefulSamples = 0;
  m_scanCandidatePlanInvalidated = false;
  m_scanInvalidatedPlanGeneration = 0;
  m_scanProgressUiBatching = false;
  m_scanProgressUiNotificationPending = false;
  m_scanProgressUiProgressPending = false;
  m_scanProgressUiPendingStatus.clear();
  m_scanProgressUiStatusPending = false;
  clearRecentScanDiscoveryMovement();
  m_scanRollingCommitMetricsResetPending = true;
  setScanCancellationStep(ScanCancellationStep::None);
  applyScanState(
    ScanPhase::Idle,
    m_baselineCoverageComplete
      ? ScanKind::JournalDelta
      : (m_scanKind == ScanKind::FallbackTraversal
           ? ScanKind::FallbackTraversal
           : (m_hasDurableScanSession ? ScanKind::ResumeBaseline : ScanKind::NewBaseline)),
    m_baselineCoverageComplete,
    0,
    0,
    0,
    0);
  applyCurrentDirectoryProgress({}, 0, 0);
  applyScanProgressBreakdown({}, {});
  applyScanTelemetry(ScanProgress{});
}

void AppController::applyScanTelemetry(const ScanProgress& progress)
{
  const qint64 validatedCandidates = qMax<qint64>(0, progress.validatedCandidates);
  const qint64 reusedHashes = qBound<qint64>(0, progress.reusedHashes, validatedCandidates);
  const qint64 contentHashedFiles = qMax<qint64>(0, progress.contentHashedFiles);
  const qint64 contentHashedBytes = qMax<qint64>(0, progress.contentHashedBytes);
  const double validationFilesPerSecond = qMax(0.0, progress.validationFilesPerSecond);
  const double hashMiBPerSecond = qMax(0.0, progress.hashMiBPerSecond);
  const int activeValidationWorkers = qMax(0, progress.activeValidationWorkers);
  const int contentReaderLimit = qMax(0, progress.contentReaderLimit);
  const qint64 databaseWaitMs = qMax<qint64>(0, progress.databaseWaitMs);
  const qint64 stageRowsPending = qMax<qint64>(0, progress.stageRowsPending);
  const qint64 stageRowsCommitted = qMax<qint64>(0, progress.stageRowsCommitted);
  const double deviceReadMiBPerSecond = qMax(0.0, progress.deviceReadMiBPerSecond);
  const quint64 rollingHeadSlotSequence =
    static_cast<quint64>(qMax<qint64>(0, progress.rollingHeadSlotSequence));
  const quint64 rollingPreparedSlotSequence =
    static_cast<quint64>(qMax<qint64>(0, progress.rollingPreparedSlotSequence));
  const QString rollingHeadSlotState = progress.rollingHeadSlotState;
  const QString rollingPreparedSlotState = progress.rollingPreparedSlotState;
  const qint64 rollingActiveCandidates = qMax<qint64>(0, progress.rollingActiveCandidates);
  const qint64 rollingPreparedCandidates = qMax<qint64>(0, progress.rollingPreparedCandidates);
  const qint64 rollingSealedCandidates = qMax<qint64>(0, progress.rollingSealedCandidates);
  const qint64 rollingValidatedUncommitted =
    qMax<qint64>(0, progress.rollingValidatedUncommitted);
  const qint64 rollingWriterQueueDelayMs = qMax<qint64>(0, progress.rollingWriterQueueDelayMs);
  const qint64 rollingStageWriteDurationMs =
    qMax<qint64>(0, progress.rollingStageWriteDurationMs);
  const bool incomingRollingCommitMetricsValid =
    progress.rollingCommitMetricsValid
    && progress.rollingLastCompletedHeadSlotSequence > 0;
  const quint64 incomingLastCompletedHeadSlotSequence =
    static_cast<quint64>(qMax<qint64>(0, progress.rollingLastCompletedHeadSlotSequence));
  const bool rollingCommitMetricsOperationChanged =
    m_scanRollingCommitMetricsGeneration != m_scanGeneration;
  // Commit duration/overlap are historical Head metrics. Prepared packets
  // are explicitly non-authoritative, and an older completed Head identity
  // must not regress the sample already displayed for this operation.
  const bool acceptRollingCommitMetrics =
    progress.rollingCommitMetricsAuthoritative
    && (m_scanRollingCommitMetricsResetPending
        || (rollingCommitMetricsOperationChanged && !progress.rollingCommitMetricsValid)
        || (incomingRollingCommitMetricsValid
            && (rollingCommitMetricsOperationChanged
                || m_scanRollingLastCompletedHeadSlotSequence == 0
                || incomingLastCompletedHeadSlotSequence
                     >= m_scanRollingLastCompletedHeadSlotSequence)));
  const qint64 rollingCommitDurationMs = acceptRollingCommitMetrics
                                           ? qMax<qint64>(0, progress.rollingCommitDurationMs)
                                           : m_scanRollingCommitDurationMs;
  const qint64 rollingCommitOverlapMs = acceptRollingCommitMetrics
                                         ? qMax<qint64>(0, progress.rollingCommitOverlapMs)
                                         : m_scanRollingCommitOverlapMs;
  const bool rollingCommitMetricsValid = acceptRollingCommitMetrics
                                           ? incomingRollingCommitMetricsValid
                                           : m_scanRollingCommitMetricsValid;
  const quint64 rollingLastCompletedHeadSlotSequence = acceptRollingCommitMetrics
                                                        ? (incomingRollingCommitMetricsValid
                                                             ? incomingLastCompletedHeadSlotSequence
                                                             : 0)
                                                        : m_scanRollingLastCompletedHeadSlotSequence;
  const quint64 rollingCommitMetricsGeneration = acceptRollingCommitMetrics
                                                  ? m_scanGeneration
                                                  : m_scanRollingCommitMetricsGeneration;
  const qint64 rollingValidatorIdleMs = qMax<qint64>(0, progress.rollingValidatorIdleMs);
  const qint64 rollingAdaptiveTargetCandidates =
    qMax<qint64>(0, progress.rollingAdaptiveTargetCandidates);
  const qint64 rollingHeadReservedCandidates =
    qMax<qint64>(0, progress.rollingHeadReservedCandidates);
  const qint64 rollingPreparedReservedCandidates =
    qMax<qint64>(0, progress.rollingPreparedReservedCandidates);
  const double rollingCommittedFilesPerSecond =
    qMax(0.0, progress.rollingCommittedFilesPerSecond);
  const qint64 rollingPredictedWalBytes = qMax<qint64>(0, progress.rollingPredictedWalBytes);
  const qint64 rollingPredictedCandidateMemoryBytes =
    qMax<qint64>(0, progress.rollingPredictedCandidateMemoryBytes);
  const QString rollingAdaptiveDecisionReason = progress.rollingAdaptiveDecisionReason;
  const auto typedHeadSlotState = static_cast<RollingSlotState>(progress.rollingHeadSlotStateCode);
  const auto typedPreparedSlotState =
    static_cast<RollingSlotState>(progress.rollingPreparedSlotStateCode);
  // Workers always publish the typed slot code beside its display text.
  const RollingSlotState rollingHeadSlotStateCode =
    typedHeadSlotState <= RollingSlotState::Aborted ? typedHeadSlotState : RollingSlotState::Empty;
  const RollingSlotState rollingPreparedSlotStateCode =
    typedPreparedSlotState <= RollingSlotState::Aborted ? typedPreparedSlotState
                                                        : RollingSlotState::Empty;
  const auto typedWaitReason = static_cast<ScanWaitReason>(progress.waitReason);
  const ScanWaitReason scanWaitReason =
    typedWaitReason <= ScanWaitReason::ExternalDatabaseReaderRetry
    && (typedWaitReason != ScanWaitReason::None || !progress.waitDetail.isEmpty())
      ? typedWaitReason
      : inferredScanWaitReason(
          m_scanPhase,
          rollingHeadSlotStateCode,
          rollingWriterQueueDelayMs,
          stageRowsPending);
  QString scanWaitDetail = progress.waitDetail;
  if (scanWaitDetail.isEmpty())
  {
    switch (scanWaitReason)
    {
      case ScanWaitReason::DatabaseCommit:
        scanWaitDetail = QStringLiteral("Saving the sealed Head slot to the database.");
        break;
      case ScanWaitReason::WriterBackpressure:
        scanWaitDetail = QStringLiteral("Waiting for the ordered database writer.");
        break;
      case ScanWaitReason::Finalization:
        scanWaitDetail = QStringLiteral("Waiting for terminal scan work to drain.");
        break;
      case ScanWaitReason::CancellationPersistence:
        scanWaitDetail = QStringLiteral("Stopping work and preserving the current committed boundary.");
        break;
      case ScanWaitReason::AppDatabaseReaderDrain:
        scanWaitDetail = QStringLiteral(
          "Waiting for duplicate-results reader to close before saving.");
        break;
      case ScanWaitReason::ExternalDatabaseReaderRetry:
        scanWaitDetail = QStringLiteral(
          "Retrying a safe database checkpoint while an external reader is active.");
        break;
      default:
        break;
    }
  }
  const auto typedCancellationStep =
    static_cast<ScanCancellationStep>(progress.cancellationStep);
  const ScanCancellationStep cancellationStep =
    m_scanPhase == ScanPhase::Cancelling && typedCancellationStep == ScanCancellationStep::None
      ? m_scanCancellationStep
      : (typedCancellationStep <= ScanCancellationStep::Complete
      ? typedCancellationStep
      : m_scanCancellationStep);
  // Preserve the worker's operation-wide ordering token when present. The
  // controller still advances its own token for compatibility packets from an
  // older worker that did not populate telemetryRevision.
  const quint64 nextTelemetryRevision =
    progress.telemetryRevision != 0
      ? progress.telemetryRevision
      : (m_scanTelemetryRevision == std::numeric_limits<quint64>::max()
           ? m_scanTelemetryRevision
           : m_scanTelemetryRevision + 1);

  if (
    m_scanValidatedCandidates == validatedCandidates && m_scanReusedHashes == reusedHashes
    && m_scanContentHashedFiles == contentHashedFiles
    && m_scanContentHashedBytes == contentHashedBytes
    && qFuzzyCompare(m_scanValidationFilesPerSecond + 1.0, validationFilesPerSecond + 1.0)
    && qFuzzyCompare(m_scanHashMiBPerSecond + 1.0, hashMiBPerSecond + 1.0)
    && m_scanActiveValidationWorkers == activeValidationWorkers
    && m_scanContentReaderLimit == contentReaderLimit && m_scanDatabaseWaitMs == databaseWaitMs
    && m_scanStageRowsPending == stageRowsPending
    && m_scanStageRowsCommitted == stageRowsCommitted
    && qFuzzyCompare(m_scanDeviceReadMiBPerSecond + 1.0, deviceReadMiBPerSecond + 1.0)
    && m_scanRollingHeadSlotSequence == rollingHeadSlotSequence
    && m_scanRollingPreparedSlotSequence == rollingPreparedSlotSequence
    && m_scanRollingHeadSlotState == rollingHeadSlotState
    && m_scanRollingPreparedSlotState == rollingPreparedSlotState
    && m_scanRollingActiveCandidates == rollingActiveCandidates
    && m_scanRollingPreparedCandidates == rollingPreparedCandidates
    && m_scanRollingSealedCandidates == rollingSealedCandidates
    && m_scanRollingValidatedUncommitted == rollingValidatedUncommitted
    && m_scanRollingWriterQueueDelayMs == rollingWriterQueueDelayMs
    && m_scanRollingStageWriteDurationMs == rollingStageWriteDurationMs
    && m_scanRollingCommitDurationMs == rollingCommitDurationMs
    && m_scanRollingCommitOverlapMs == rollingCommitOverlapMs
    && m_scanRollingCommitMetricsValid == rollingCommitMetricsValid
    && m_scanRollingLastCompletedHeadSlotSequence == rollingLastCompletedHeadSlotSequence
    && m_scanRollingCommitMetricsGeneration == rollingCommitMetricsGeneration
    && !m_scanRollingCommitMetricsResetPending
    && m_scanRollingValidatorIdleMs == rollingValidatorIdleMs
    && m_scanRollingAdaptiveTargetCandidates == rollingAdaptiveTargetCandidates
    && m_scanRollingHeadReservedCandidates == rollingHeadReservedCandidates
    && m_scanRollingPreparedReservedCandidates == rollingPreparedReservedCandidates
    && qFuzzyCompare(
      m_scanRollingCommittedFilesPerSecond + 1.0,
      rollingCommittedFilesPerSecond + 1.0)
    && m_scanRollingPredictedWalBytes == rollingPredictedWalBytes
    && m_scanRollingPredictedCandidateMemoryBytes == rollingPredictedCandidateMemoryBytes
    && m_scanRollingAdaptiveDecisionReason == rollingAdaptiveDecisionReason
    && m_scanRollingHeadSlotStateCode == rollingHeadSlotStateCode
    && m_scanRollingPreparedSlotStateCode == rollingPreparedSlotStateCode
    && m_scanWaitReason == scanWaitReason && m_scanWaitDetail == scanWaitDetail
    && m_scanCancellationStep == cancellationStep
    && (progress.telemetryRevision == 0 || m_scanTelemetryRevision == nextTelemetryRevision))
  {
    return;
  }

  m_scanValidatedCandidates = validatedCandidates;
  m_scanReusedHashes = reusedHashes;
  m_scanContentHashedFiles = contentHashedFiles;
  m_scanContentHashedBytes = contentHashedBytes;
  m_scanValidationFilesPerSecond = validationFilesPerSecond;
  m_scanHashMiBPerSecond = hashMiBPerSecond;
  m_scanActiveValidationWorkers = activeValidationWorkers;
  m_scanContentReaderLimit = contentReaderLimit;
  m_scanDatabaseWaitMs = databaseWaitMs;
  m_scanStageRowsPending = stageRowsPending;
  m_scanStageRowsCommitted = stageRowsCommitted;
  m_scanDeviceReadMiBPerSecond = deviceReadMiBPerSecond;
  m_scanRollingHeadSlotSequence = rollingHeadSlotSequence;
  m_scanRollingPreparedSlotSequence = rollingPreparedSlotSequence;
  m_scanRollingHeadSlotState = rollingHeadSlotState;
  m_scanRollingPreparedSlotState = rollingPreparedSlotState;
  m_scanRollingActiveCandidates = rollingActiveCandidates;
  m_scanRollingPreparedCandidates = rollingPreparedCandidates;
  m_scanRollingSealedCandidates = rollingSealedCandidates;
  m_scanRollingValidatedUncommitted = rollingValidatedUncommitted;
  m_scanRollingWriterQueueDelayMs = rollingWriterQueueDelayMs;
  m_scanRollingStageWriteDurationMs = rollingStageWriteDurationMs;
  m_scanRollingCommitDurationMs = rollingCommitDurationMs;
  m_scanRollingCommitOverlapMs = rollingCommitOverlapMs;
  m_scanRollingCommitMetricsValid = rollingCommitMetricsValid;
  m_scanRollingLastCompletedHeadSlotSequence = rollingLastCompletedHeadSlotSequence;
  m_scanRollingCommitMetricsGeneration = rollingCommitMetricsGeneration;
  m_scanRollingValidatorIdleMs = rollingValidatorIdleMs;
  m_scanRollingAdaptiveTargetCandidates = rollingAdaptiveTargetCandidates;
  m_scanRollingHeadReservedCandidates = rollingHeadReservedCandidates;
  m_scanRollingPreparedReservedCandidates = rollingPreparedReservedCandidates;
  m_scanRollingCommittedFilesPerSecond = rollingCommittedFilesPerSecond;
  m_scanRollingPredictedWalBytes = rollingPredictedWalBytes;
  m_scanRollingPredictedCandidateMemoryBytes = rollingPredictedCandidateMemoryBytes;
  m_scanRollingAdaptiveDecisionReason = std::move(rollingAdaptiveDecisionReason);
  m_scanRollingHeadSlotStateCode = rollingHeadSlotStateCode;
  m_scanRollingPreparedSlotStateCode = rollingPreparedSlotStateCode;
  m_scanWaitReason = scanWaitReason;
  m_scanWaitDetail = std::move(scanWaitDetail);
  m_scanCancellationStep = cancellationStep;
  m_scanTelemetryRevision = nextTelemetryRevision;
  if (progress.rollingCommitMetricsAuthoritative)
  {
    m_scanRollingCommitMetricsResetPending = false;
  }
  if (m_scanProgressUiBatching)
  {
    m_scanProgressUiNotificationPending = true;
  }
  else
  {
    emit scanTelemetryChanged();
    emit scanPlateauDiagnosticsChanged();
  }
}

void AppController::setScanCancellationStep(const ScanCancellationStep step)
{
  if (m_scanCancellationStep == step)
  {
    return;
  }
  m_scanCancellationStep = step;
  ++m_scanTelemetryRevision;
  emit scanTelemetryChanged();
}

void AppController::setScanTermination(
  const dedup::ScanTerminationReason reason, const dedup::ScanCancellationOrigin origin)
{
  const QString originName = scanCancellationOriginName(origin);
  const bool terminalDetailAllowed =
    reason == dedup::ScanTerminationReason::PartialCoverage
    || reason == dedup::ScanTerminationReason::PartialCoverageBlocked;
  const bool detailChanged = !terminalDetailAllowed && !m_scanTerminalWaitDetail.isEmpty();
  if (m_scanTerminationReason == reason && m_scanCancellationOrigin == originName
      && !detailChanged)
  {
    return;
  }
  m_scanTerminationReason = reason;
  m_scanCancellationOrigin = originName;
  if (detailChanged)
  {
    m_scanTerminalWaitDetail.clear();
    m_scanTerminalWaitDetailStatusRevision = 0;
  }
  emit scanTerminationChanged();
}

void AppController::setScanTerminalWaitDetail(const QString& detail)
{
  const QString boundedDetail = detail.trimmed();
  if (boundedDetail.isEmpty())
  {
    if (m_scanTerminalWaitDetail.isEmpty() && m_scanTerminalWaitDetailStatusRevision == 0)
    {
      return;
    }
    m_scanTerminalWaitDetail.clear();
    m_scanTerminalWaitDetailStatusRevision = 0;
    emit scanTerminationChanged();
    return;
  }
  if (m_scanTerminalWaitDetail == boundedDetail
      && m_scanTerminalWaitDetailStatusRevision == m_statusRevision)
  {
    return;
  }
  m_scanTerminalWaitDetail = boundedDetail;
  m_scanTerminalWaitDetailStatusRevision = m_statusRevision;
  emit scanTerminationChanged();
}

void AppController::markScanTerminalWaitDetailStatusCurrent()
{
  if (m_scanTerminalWaitDetail.isEmpty()
      || m_scanTerminalWaitDetailStatusRevision == m_statusRevision)
  {
    return;
  }
  m_scanTerminalWaitDetailStatusRevision = m_statusRevision;
  emit scanTerminationChanged();
}

void AppController::refreshSourceVolumeStatus(const QStringList& scopeLocators)
{
  if (m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending)
  {
    m_pendingSourceVolumeHealthLocators.clear();
    return;
  }
  m_sourceVolumeStatusByRoot.clear();
  for (const QString& locator : scopeLocators)
  {
    const QString key = dedup::SourceVolumeHealthProbe::normalizedRoot(locator);
    // Storage fields arrive with the health probe: QStorageInfo blocks on a
    // disconnected network share for the redirector timeout.
    QVariantMap status;
    status.insert(QStringLiteral("filesystem"), QString());
    status.insert(QStringLiteral("freeBytes"), qint64{0});
    status.insert(QStringLiteral("totalBytes"), qint64{0});
    status.insert(QStringLiteral("sourceUnavailable"), false);
    status.insert(QStringLiteral("sourceSpaceWarning"), false);
    status.insert(QStringLiteral("sourceHealth"), QStringLiteral("unknown"));
    status.insert(QStringLiteral("sourceHealthWarning"), false);
    status.insert(QStringLiteral("sourceHealthOperationalStatus"), QStringList{});
    status.insert(QStringLiteral("sourceWarning"), QString());
    m_sourceVolumeStatusByRoot.insert(key, std::move(status));
  }

  // A controlled shutdown owns the remaining operation lifecycle.  A status
  // refresh can still arrive from a late scope/configuration callback, but it
  // must not hand a new locator batch back to the health worker after the
  // shutdown cancellation boundary has been requested.  Otherwise the
  // finished callback below can immediately start another probe and keep the
  // shutdown coordinator waiting indefinitely.
  if (m_controlledShutdownRequested || m_shuttingDown)
  {
    m_pendingSourceVolumeHealthLocators.clear();
    return;
  }

  m_pendingSourceVolumeHealthLocators = scopeLocators;
  if (!m_sourceVolumeHealthWatcher.isRunning())
  {
    beginSourceVolumeHealthProbe();
  }
}

void AppController::beginSourceVolumeHealthProbe()
{
  if (
    m_controlledShutdownRequested || m_shuttingDown || m_scanCacheResetDrainActive
    || m_scanCacheResetReinitializationPending || m_sourceVolumeHealthWatcher.isRunning()
    || m_sourceVolumeHealthCompletionPending || m_pendingSourceVolumeHealthLocators.isEmpty())
  {
    return;
  }
  const QStringList locators = std::exchange(m_pendingSourceVolumeHealthLocators, {});
  const SourceVolumeHealthResolver resolver = m_sourceVolumeHealthResolver;
  const bool useRestrictedHelper = !m_sourceVolumeHealthResolverOverridden;
  const auto cancellationToken = std::make_shared<std::atomic_bool>(false);
  const quint64 generation = ++m_sourceVolumeHealthGeneration;
  m_sourceVolumeHealthCancelToken = cancellationToken;
  m_sourceVolumeHealthCompletionPending = true;
  m_sourceVolumeHealthWatcher.setFuture(
    QtConcurrent::run([resolver, locators, useRestrictedHelper, cancellationToken, generation]() {
      SourceVolumeHealthProbeControllerResult result;
      result.generation = generation;
      if (cancellationToken->load(std::memory_order_acquire))
      {
        result.probe.errorMessage = QStringLiteral("Source-volume health probing was cancelled.");
        return result;
      }
      for (const QString& locator : locators)
      {
        if (cancellationToken->load(std::memory_order_acquire))
        {
          break;
        }
        const QStorageInfo storage(locator);
        QVariantMap status;
        status.insert(QStringLiteral("filesystem"), QString::fromLatin1(storage.fileSystemType()));
        status.insert(QStringLiteral("freeBytes"), qMax<qint64>(0, storage.bytesAvailable()));
        status.insert(QStringLiteral("totalBytes"), qMax<qint64>(0, storage.bytesTotal()));
        const bool unavailable = !storage.isValid() || !storage.isReady();
        const bool criticallyLow =
          !unavailable && storage.bytesTotal() > 0
          && (storage.bytesAvailable() < 1024LL * 1024LL * 1024LL
              || storage.bytesAvailable() <= storage.bytesTotal() / 100);
        status.insert(QStringLiteral("sourceUnavailable"), unavailable);
        status.insert(QStringLiteral("sourceSpaceWarning"), criticallyLow);
        status.insert(
          QStringLiteral("sourceWarning"),
          unavailable
            ? QStringLiteral("The source volume is not currently ready.")
            : (criticallyLow
                 ? QStringLiteral("The source volume has critically low free space; scanning remains available.")
                 : QString()));
        result.storageByRoot.insert(
          dedup::SourceVolumeHealthProbe::normalizedRoot(locator), std::move(status));
      }
      if (!useRestrictedHelper)
      {
        result.probe = resolver(locators);
        return result;
      }
      dedup::SourceVolumeHealthHelperClient helper;
      const dedup::SourceVolumeHealthHelperClient::Result helperResult =
        helper.run(locators, cancellationToken.get());
      if (helperResult.success || !helperResult.probe.volumesByRoot.isEmpty())
      {
        result.probe = helperResult.probe;
        return result;
      }
      result.probe = helperResult.probe;
      if (result.probe.errorMessage.isEmpty())
      {
        result.probe.errorMessage = helperResult.errorMessage;
      }
      return result;
    }));
}

void AppController::onSourceVolumeHealthProbeFinished()
{
  const SourceVolumeHealthProbeControllerResult result = m_sourceVolumeHealthWatcher.result();
  m_sourceVolumeHealthCancelToken.reset();
  m_sourceVolumeHealthCompletionPending = false;
  if (m_controlledShutdownRequested || m_shuttingDown || m_scanCacheResetDrainActive
      || m_scanCacheResetReinitializationPending
      || result.generation != m_sourceVolumeHealthGeneration)
  {
    // Do not retain a late configuration handoff for the next completion
    // callback.  Shutdown/reset cancellation is terminal for this probe batch;
    // normal status refresh resumes only after the request is aborted.
    m_pendingSourceVolumeHealthLocators.clear();
    return;
  }
  if (!m_pendingSourceVolumeHealthLocators.isEmpty())
  {
    beginSourceVolumeHealthProbe();
    return;
  }
  // Storage first: the health merge below appends to sourceWarning.
  for (auto it = result.storageByRoot.cbegin(); it != result.storageByRoot.cend(); ++it)
  {
    const auto status = m_sourceVolumeStatusByRoot.find(it.key());
    if (status != m_sourceVolumeStatusByRoot.end())
    {
      status->insert(it.value());
    }
  }
  for (auto it = result.probe.volumesByRoot.cbegin();
       it != result.probe.volumesByRoot.cend();
       ++it)
  {
    if (!m_sourceVolumeStatusByRoot.contains(it.key()))
    {
      continue;
    }
    QVariantMap status = m_sourceVolumeStatusByRoot.value(it.key());
    const dedup::SourceVolumeHealth& health = it.value();
    QString state = QStringLiteral("unknown");
    switch (health.state)
    {
      case dedup::SourceVolumeHealthState::Healthy:
        state = QStringLiteral("healthy");
        break;
      case dedup::SourceVolumeHealthState::Warning:
        state = QStringLiteral("warning");
        break;
      case dedup::SourceVolumeHealthState::Unhealthy:
        state = QStringLiteral("unhealthy");
        break;
      case dedup::SourceVolumeHealthState::Unknown:
        break;
    }
    const bool healthWarning =
      health.state == dedup::SourceVolumeHealthState::Warning
      || health.state == dedup::SourceVolumeHealthState::Unhealthy;
    status.insert(QStringLiteral("sourceHealth"), state);
    status.insert(QStringLiteral("sourceHealthWarning"), healthWarning);
    status.insert(
      QStringLiteral("sourceHealthOperationalStatus"), health.operationalStatus);
    if (healthWarning && !health.warningMessage.isEmpty())
    {
      const QString existing = status.value(QStringLiteral("sourceWarning")).toString();
      status.insert(
        QStringLiteral("sourceWarning"),
        existing.isEmpty()
          ? health.warningMessage
          : QStringLiteral("%1 %2").arg(existing, health.warningMessage));
    }
    m_sourceVolumeStatusByRoot.insert(it.key(), std::move(status));
  }
  mergeSourceVolumeHealthIntoScopeStorageInfo();
  applyScanProgressBreakdown(m_lastScanScopeProgress, m_lastScanVolumeProgress);
}

void AppController::applyScanProgressBreakdown(
  const QVector<ScanScopeProgress>& scopes, const QVector<ScanVolumeProgress>& volumes)
{
  m_lastScanScopeProgress = scopes;
  m_lastScanVolumeProgress = volumes;
  const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
  QVariantList scopeVariants;
  scopeVariants.reserve(scopes.size());
  for (const ScanScopeProgress& scope : scopes)
  {
    QString state = QStringLiteral("waiting");
    if (!scope.enabled)
    {
      state = QStringLiteral("disabled");
    }
    else if (scope.volumeDeferred)
    {
      state = QStringLiteral("deferred");
    }
    else if (scope.activeIssues > 0)
    {
      state = QStringLiteral("attention");
    }
    else if (scope.directoriesPending > 0)
    {
      state = QStringLiteral("discovering");
    }
    else if (scope.volumeState == 2)
    {
      state = QStringLiteral("reconciling");
    }
    else if (scope.volumeState == 3)
    {
      state = QStringLiteral("complete");
    }
    QVariantMap item;
    item.insert(QStringLiteral("ordinal"), scope.ordinal);
    item.insert(QStringLiteral("locator"), scope.locator);
    item.insert(QStringLiteral("enabled"), scope.enabled);
    item.insert(QStringLiteral("journalSupported"), scope.journalSupported);
    item.insert(QStringLiteral("state"), state);
    item.insert(QStringLiteral("directoriesCompleted"), scope.directoriesCompleted);
    item.insert(QStringLiteral("directoriesPending"), scope.directoriesPending);
    item.insert(QStringLiteral("directoriesRejected"), scope.directoriesRejected);
    item.insert(QStringLiteral("activeIssues"), scope.activeIssues);
    item.insert(QStringLiteral("deferred"), scope.volumeDeferred);
    item.insert(QStringLiteral("deferralReason"), scope.deferralReason);
    item.insert(QStringLiteral("filesProcessed"), scope.filesProcessed);
    item.insert(QStringLiteral("filesPending"), scope.filesPending);
    item.insert(QStringLiteral("filesDeferred"), scope.filesDeferred);
    const QVariantMap sourceStatus =
      m_sourceVolumeStatusByRoot.value(
        dedup::SourceVolumeHealthProbe::normalizedRoot(scope.locator));
    for (auto sourceIt = sourceStatus.cbegin(); sourceIt != sourceStatus.cend(); ++sourceIt)
    {
      item.insert(sourceIt.key(), sourceIt.value());
    }
    scopeVariants.push_back(item);
  }

  QVariantList volumeVariants;
  volumeVariants.reserve(volumes.size());
  for (qsizetype index = 0; index < volumes.size(); ++index)
  {
    const ScanVolumeProgress& volume = volumes[index];
    const QString progressKey = volume.volumeKey.isEmpty()
                                  ? volume.sampleLocator
                                  : QString::fromLatin1(volume.volumeKey.toHex());
    const qint64 completedWork = qMax<qint64>(0, volume.directoriesCompleted)
                                  + qMax<qint64>(0, volume.filesProcessed)
                                  + qMax<qint64>(0, volume.changesProcessed);
    if (!m_volumeLastProgressWork.contains(progressKey)
        || m_volumeLastProgressWork.value(progressKey) != completedWork)
    {
      m_volumeLastProgressWork.insert(progressKey, completedWork);
      m_volumeLastProgressAtMs.insert(progressKey, nowMs);
    }
    const qint64 lastProgressAtMs = m_volumeLastProgressAtMs.value(progressKey, nowMs);
    QString state = QStringLiteral("waiting");
    if (volume.deferred)
    {
      state = QStringLiteral("deferred");
    }
    else if (volume.metadataPathological)
    {
      state = QStringLiteral("slow");
    }
    else if (volume.activeIssues > 0)
    {
      state = QStringLiteral("attention");
    }
    else if (volume.directoriesPending > 0)
    {
      state = QStringLiteral("discovering");
    }
    else if (volume.state == 2)
    {
      state = QStringLiteral("reconciling");
    }
    else if (volume.state == 3)
    {
      state = QStringLiteral("complete");
    }
    QVariantMap item;
    item.insert(
      QStringLiteral("label"),
      volume.sampleLocator.isEmpty()
        ? QStringLiteral("Volume %1").arg(index + 1)
        : volume.sampleLocator);
    item.insert(QStringLiteral("includedScopeCount"), volume.includedScopeCount);
    item.insert(QStringLiteral("journalSupported"), volume.journalSupported);
    item.insert(QStringLiteral("state"), state);
    item.insert(QStringLiteral("cursorUsn"), volume.cursorUsn);
    item.insert(QStringLiteral("fenceUsn"), volume.fenceUsn);
    item.insert(QStringLiteral("directoriesCompleted"), volume.directoriesCompleted);
    item.insert(QStringLiteral("directoriesPending"), volume.directoriesPending);
    item.insert(QStringLiteral("directoriesRejected"), volume.directoriesRejected);
    item.insert(QStringLiteral("activeIssues"), volume.activeIssues);
    item.insert(QStringLiteral("changesProcessed"), volume.changesProcessed);
    item.insert(QStringLiteral("changesPending"), volume.changesPending);
    item.insert(QStringLiteral("volumeKey"), QString::fromLatin1(volume.volumeKey.toHex()));
    item.insert(QStringLiteral("filesProcessed"), volume.filesProcessed);
    item.insert(QStringLiteral("filesPending"), volume.filesPending);
    item.insert(QStringLiteral("filesDeferred"), volume.filesDeferred);
    item.insert(QStringLiteral("deferred"), volume.deferred);
    item.insert(QStringLiteral("deferralReason"), volume.deferralReason);
    item.insert(QStringLiteral("deferredMs"), volume.deferredMs);
    item.insert(QStringLiteral("metadataP95Ms"), volume.metadataP95Ms);
    item.insert(
      QStringLiteral("metadataThroughputPerSecond"), volume.metadataThroughputPerSecond);
    item.insert(QStringLiteral("deferralRetryCount"), volume.deferralRetryCount);
    item.insert(
      QStringLiteral("metadataValidationTelemetryAvailable"),
      volume.metadataValidationTelemetryAvailable);
    item.insert(QStringLiteral("metadataValidationLimit"), volume.metadataValidationLimit);
    item.insert(
      QStringLiteral("metadataValidationBestLimit"), volume.metadataValidationBestLimit);
    item.insert(
      QStringLiteral("activeMetadataValidations"), volume.activeMetadataValidations);
    item.insert(QStringLiteral("queuedValidations"), volume.queuedValidations);
    item.insert(
      QStringLiteral("metadataValidationTrialActive"), volume.metadataValidationTrialActive);
    item.insert(QStringLiteral("metadataPathological"), volume.metadataPathological);
    item.insert(
      QStringLiteral("metadataValidationDecisionReason"),
      volume.metadataValidationDecisionReason);
    item.insert(QStringLiteral("journalFallbackReason"), volume.journalFallbackReason);
    item.insert(
      QStringLiteral("lastProgressSecondsAgo"),
      qMax<qint64>(0, (nowMs - lastProgressAtMs) / 1000));
    const QVariantMap sourceStatus =
      m_sourceVolumeStatusByRoot.value(
        dedup::SourceVolumeHealthProbe::normalizedRoot(volume.sampleLocator));
    for (auto sourceIt = sourceStatus.cbegin(); sourceIt != sourceStatus.cend(); ++sourceIt)
    {
      item.insert(sourceIt.key(), sourceIt.value());
    }
    volumeVariants.push_back(item);
  }

  // An empty volume snapshot is a meaningful reset (for example after a
  // cancelled scan or when the durable session is cleared).  Recompute the
  // deferred summary on every packet instead of leaving the previous
  // volume's warning visible indefinitely.
  QStringList deferredLabels;
  for (const ScanVolumeProgress& volume : volumes)
  {
    if (volume.deferred)
    {
      deferredLabels.push_back(
        volume.sampleLocator.isEmpty() ? QStringLiteral("A source volume") : volume.sampleLocator);
    }
  }
  m_deferredScanVolumeCount = deferredLabels.size();
  m_deferredScanSummary =
    deferredLabels.isEmpty()
      ? QString()
      : QStringLiteral("%1 deferred location(s): %2")
          .arg(deferredLabels.size())
          .arg(deferredLabels.join(QStringLiteral(", ")));

  if (scopeVariants == m_scanScopeProgress && volumeVariants == m_scanVolumeProgress)
  {
    refreshCacheHealthPresentation();
    return;
  }
  m_scanScopeProgress = std::move(scopeVariants);
  m_scanVolumeProgress = std::move(volumeVariants);
  if (m_scanProgressUiBatching)
  {
    m_scanProgressUiNotificationPending = true;
  }
  else
  {
    emit scanFrontierProgressChanged();
    emit scanPlateauDiagnosticsChanged();
  }
  refreshCacheHealthPresentation();
}

void AppController::noteScanConfigurationChanged(const bool includedScopesOnly)
{
  m_durableSessionFallbackTraversal = false;
  m_durableSessionFallbackDigest.clear();
  if (!m_hasDurableScanSession)
  {
    applyScanState(ScanPhase::Idle, ScanKind::NewBaseline, false, 0, 0, 0, 0);
    return;
  }
  applyScanState(
    ScanPhase::Idle,
    includedScopesOnly ? ScanKind::ResumeBaseline : ScanKind::FallbackTraversal,
    false,
    0,
    0,
    0,
    0);
}

void AppController::applyCurrentDirectoryProgress(
  QString directory, const qint64 entriesProcessed, const qint64 filesDiscovered)
{
  const qint64 boundedEntries = qMax<qint64>(0, entriesProcessed);
  const qint64 boundedFiles = qMax<qint64>(0, filesDiscovered);
  if (
    m_currentScanDirectory == directory
    && m_currentDirectoryEntriesProcessed == boundedEntries
    && m_currentDirectoryFilesDiscovered == boundedFiles)
  {
    return;
  }
  m_currentScanDirectory = std::move(directory);
  m_currentDirectoryEntriesProcessed = boundedEntries;
  m_currentDirectoryFilesDiscovered = boundedFiles;
  if (m_scanProgressUiBatching)
  {
    m_scanProgressUiNotificationPending = true;
  }
  else
  {
    emit scanFrontierProgressChanged();
  }
}

bool AppController::scanCancellationRequested() const
{
  return m_scanControl != nullptr && m_scanControl->cancellationRequested();
}

void AppController::refreshIdleScanContract()
{
  if (
    !m_databaseReady || m_scanning || m_scanFinishing || m_partialPersistenceInProgress
    || m_scanIndexResetRequired || m_scanIndexResetInProgress)
  {
    return;
  }

  QVector<dedup::PersistedScope> persistedScopes;
  const QStringList includedScopes = activeScopes();
  persistedScopes.reserve(includedScopes.size());
  for (const QString& scope : includedScopes)
  {
    persistedScopes.push_back(
      dedup::PersistedScope{dedup::PersistedScopeKind::Included, scope});
  }
  const dedup::ScopeAuthorizationResult authorization =
    authorizeScopes(persistedScopes, m_dataEpoch, true);
  const auto desired =
    discoveryConfigurationForAuthorization(
      authorization, activeExcludedScopes(), dedup::MediaMode::Both, m_dataEpoch);
  if (!desired.has_value())
  {
    noteScanConfigurationChanged(false);
    return;
  }
  QString error;
  const auto status = classifyApplicationScanConfiguration(m_database, *desired, &error);
  if (status.has_value())
  {
    applyDurableConfigurationStatus(*status);
  }
  else
  {
    noteScanConfigurationChanged(false);
    if (!error.isEmpty())
    {
      setBackgroundCleanupInfo(
        QStringLiteral("Scan-state compatibility check will be retried: %1").arg(error));
    }
  }
}

void AppController::applyDurableConfigurationStatus(
  const dedup::DiscoveryConfigurationStatus& status)
{
  m_discardSingleMediaScan =
    status.session.has_value() && status.session->mediaMode != dedup::MediaMode::Both;
  m_hasDurableScanSession = status.session.has_value();
  m_durableSessionFallbackTraversal =
    status.session.has_value()
    && status.session->state == dedup::DiscoverySessionState::FallbackTraversal;
  m_durableSessionFallbackDigest =
    m_durableSessionFallbackTraversal ? status.session->configurationDigest : QByteArray{};
  setDirectoryIssueSessionId(
    status.session.has_value()
        && status.session->state != dedup::DiscoverySessionState::Failed
      ? status.session->id
      : 0);
  ScanKind kind = ScanKind::NewBaseline;
  bool coverageComplete = false;
  switch (status.compatibility)
  {
    case dedup::DiscoveryConfigurationCompatibility::NoSession:
      break;
    case dedup::DiscoveryConfigurationCompatibility::ResumeCompatible:
      kind = ScanKind::ResumeBaseline;
      break;
    case dedup::DiscoveryConfigurationCompatibility::CompleteCompatible:
      kind = ScanKind::JournalDelta;
      coverageComplete = true;
      break;
    case dedup::DiscoveryConfigurationCompatibility::RestartAffected:
      kind = ScanKind::FallbackTraversal;
      break;
  }
  applyScanState(ScanPhase::Idle, kind, coverageComplete, 0, 0, 0, 0);
}

void AppController::onScanFinished()
{
  m_scanPlateauHeartbeatTimer.stop();
  const qint64 scanElapsedNanoseconds =
    m_scanLifecycleTimer.isValid() ? qMax<qint64>(1, m_scanLifecycleTimer.nsecsElapsed()) : 0;
  m_scanLifecycleTimer.invalidate();
  const ScanResult result = m_scanWatcher.result();
  releaseDatabaseReadBarrierSession(m_databaseReadBarrierSession);
  const dedup::ScanTerminationReason terminationReason = result.terminationReason;
  const bool originlessCancellation =
    result.cancelled && result.cancellationOrigin == dedup::ScanCancellationOrigin::None
    && !result.automaticConsistencyContinuation;
  const dedup::ScanTerminationReason effectiveTerminationReason =
    originlessCancellation
      ? dedup::ScanTerminationReason::Error
      : (result.automaticConsistencyContinuation
           && terminationReason == dedup::ScanTerminationReason::None
           ? dedup::ScanTerminationReason::AutomaticConsistencyContinuation
           : terminationReason);
  const QString effectiveScanError =
    originlessCancellation
      ? QStringLiteral(
          "The scan worker reported cancellation without a termination reason. "
          "The operation was stopped as an internal failure; committed results remain safe.")
      : result.errorMessage;
  const dedup::ScanCancellationOrigin effectiveCancellationOrigin =
    originlessCancellation ? dedup::ScanCancellationOrigin::InternalSafetyAbort
                           : result.cancellationOrigin;
  setScanTermination(
    effectiveTerminationReason, effectiveCancellationOrigin);
  if (effectiveTerminationReason == dedup::ScanTerminationReason::PartialCoverage
      || effectiveTerminationReason == dedup::ScanTerminationReason::PartialCoverageBlocked)
  {
    setScanTerminalWaitDetail(result.waitDetail);
  }
  else
  {
    setScanTerminalWaitDetail({});
  }
  m_scanFinishing = true;
  m_scanning = false;
  clearRecentScanDiscoveryMovement();
  emit storageDiagnosticsChanged();
  if (m_scanCancellationStep != ScanCancellationStep::None)
  {
    setScanCancellationStep(ScanCancellationStep::ReloadingCommittedResults);
  }
  const qint64 terminalDirectoriesCompleted = result.directoriesSnapshotAuthoritative
                                                ? result.directoriesCompleted
                                                : m_directoriesCompleted;
  const qint64 terminalDirectoriesPending = result.directoriesSnapshotAuthoritative
                                              ? result.directoriesPending
                                              : m_directoriesPending;
  applyScanState(
    ScanPhase::Finalizing,
    static_cast<ScanKind>(static_cast<std::uint8_t>(result.kind)),
    result.baselineCoverageComplete,
    terminalDirectoriesCompleted,
    terminalDirectoriesPending,
    result.changedFilesProcessed,
    result.changedFilesPending);
  // Scan history reads these before the terminal snapshot: it can be empty
  // and it restarts the idle clocks.
  const QVector<ScanVolumeProgress> liveVolumes = m_lastScanVolumeProgress;
  const QHash<QString, qint64> volumeLastProgressAtMs = m_volumeLastProgressAtMs;
  applyScanProgressBreakdown(result.scopeProgress, result.volumeProgress);
  const bool preFailureDuplicateGroupsLoadActive =
    m_duplicateGroupsLoadCompletionPending || m_activeDuplicateGroupsLoadRequest.valid
    || m_pendingDuplicateGroupsLoad.valid;
  const quint64 preFailureDuplicateGroupsLoadGeneration =
    m_activeDuplicateGroupsLoadRequest.valid ? m_activeDuplicateGroupsLoadRequest.generation : 0;
  setShowingPreviousResults(false);
  m_scanControl.reset();
  static_cast<void>(m_scanProgressMailbox->cancel(m_scanGeneration));

  setScanPauseState(ScanPauseState::Running);
  if (m_shuttingDown)
  {
    m_scanFinishing = false;
    emit storageDiagnosticsChanged();
    setScanPhase(ScanPhase::Idle);
    return;
  }
  const bool currentOperation = !m_activeScanOperationId.isEmpty()
                                && result.operationId == m_activeScanOperationId
                                && result.dataEpoch == m_dataEpoch;
  // A cancellation can finish the worker from a local bounded take while
  // the controller has already accepted a larger durable discovery snapshot
  // through the progress mailbox.  Keep that same-generation high-water in
  // the terminal view; otherwise scan_finished briefly (and persistently in
  // the status model) rewinds a live count such as 471,420 to the last local
  // 12,288-row take.  An explicit plan invalidation is the one boundary where
  // the earlier lower bound is intentionally retired and must not be revived.
  const int terminalPlanGeneration = qMax(0, result.candidatePlanGeneration);
  // An invalidation marker retires the current membership plan, but the
  // worker that owned the old rolling slot can still finish afterwards.  Its
  // terminal result may have a newer telemetry revision and a final-looking
  // denominator, so revision ordering alone cannot make it authoritative.
  // Treat a same/older generation result as retired until a strictly newer
  // replacement generation has been accepted.  A generationless terminal
  // packet is also retired while this boundary is sticky.
  const bool terminalOlderSession = result.uniqueChecked.authoritative
    && result.uniqueChecked.dataEpoch == m_dataEpoch
    && result.uniqueChecked.sessionId > 0
    && (result.uniqueChecked.sessionId < m_scanUniqueCheckedSessionFloor
        || (result.uniqueChecked.sessionId == m_scanUniqueCheckedSessionFloor
            && result.uniqueChecked.generation < m_scanUniqueCheckedGenerationFloor));
  const bool terminalOlderPlan = terminalOlderSession || (terminalPlanGeneration > 0
                                  && m_scanCandidatePlanGeneration > 0
                                  && terminalPlanGeneration < m_scanCandidatePlanGeneration);
  // A retired slot may carry its own invalidation marker.  That marker cannot
  // retire a newer plan already accepted from this operation.
  const bool terminalPlanInvalidationAccepted =
    result.candidatePlanInvalidated && !terminalOlderPlan;
  const bool terminalNewerPlanAfterInvalidation =
    m_scanCandidatePlanInvalidated && !terminalPlanInvalidationAccepted
    && !terminalOlderPlan && terminalPlanGeneration > 0
    && (m_scanInvalidatedPlanGeneration <= 0
        || terminalPlanGeneration > m_scanInvalidatedPlanGeneration);
  const bool terminalRetiredPlan = terminalOlderPlan || (
    m_scanCandidatePlanInvalidated && !terminalPlanInvalidationAccepted
    && !terminalNewerPlanAfterInvalidation
    && (terminalPlanGeneration <= 0
        || m_scanInvalidatedPlanGeneration <= 0
        || terminalPlanGeneration <= m_scanInvalidatedPlanGeneration));
  const bool terminalPlanGenerationCompatible =
    !terminalPlanInvalidationAccepted && !terminalRetiredPlan
    && (terminalPlanGeneration == 0
        || m_scanCandidatePlanGeneration == 0
        || terminalPlanGeneration == m_scanCandidatePlanGeneration);
  if (currentOperation && terminalPlanInvalidationAccepted)
  {
    m_scanUniqueChecked = {};
  }
  else if (currentOperation && !terminalRetiredPlan
           && result.uniqueChecked.dataEpoch == result.dataEpoch
           && result.uniqueChecked.sessionId >= m_scanUniqueCheckedSessionFloor
           && (terminalPlanGeneration > 0
                 ? result.uniqueChecked.generation == terminalPlanGeneration
                 : (m_scanCandidatePlanGeneration <= 0
                    || result.uniqueChecked.generation == m_scanCandidatePlanGeneration)))
  {
    if (mergeScanUniqueCheckedSnapshot(m_scanUniqueChecked, result.uniqueChecked))
    {
      m_scanUniqueCheckedSessionFloor = m_scanUniqueChecked.sessionId;
      m_scanUniqueCheckedGenerationFloor = m_scanUniqueChecked.generation;
    }
  }
  // A terminal local take can belong to a retired rolling plan.  Its issue
  // aggregate must not overwrite the newer count already accepted from the
  // current operation; only a compatible terminal snapshot may close the
  // live badge update stream.
  if (currentOperation && terminalPlanGenerationCompatible
      && result.activeDirectoryIssues >= 0)
  {
    const qint64 activeCount = qMax<qint64>(0, result.activeDirectoryIssues);
    if (m_directoryIssueActiveCount != activeCount)
    {
      m_directoryIssueActiveCount = activeCount;
      emit directoryIssuesChanged();
    }
  }
  // Prepared rolling telemetry can already have been accepted by the UI when
  // cancellation retires that slot.  The terminal ScanResult then contains
  // only the committed Head/local prefix and may be smaller than the checked
  // count the user just saw.  Retain the accepted count only for this exact
  // operation and compatible plan; an explicit invalidation/new generation
  // is the boundary at which the old count must be discarded.
  const bool preserveAcceptedProcessed = currentOperation
                                         && (terminalPlanGenerationCompatible
                                             || terminalRetiredPlan);
  const bool preserveAcceptedRetiredPlan = currentOperation && terminalRetiredPlan;
  const qint64 terminalProcessed = preserveAcceptedProcessed
                                     ? qMax<qint64>(
                                         qMax<qint64>(0, static_cast<qint64>(result.processed)),
                                         qMax<qint64>(0, static_cast<qint64>(m_scanProcessed)))
                                     : qMax<qint64>(0, static_cast<qint64>(result.processed));
  const bool terminalProcessedBaselineKnown = !terminalPlanInvalidationAccepted
    && (preserveAcceptedRetiredPlan
          ? m_scanProcessedBaselineKnown
          : ((preserveAcceptedProcessed && m_scanProcessedBaselineKnown)
             || result.processedBaselineKnown));
  const qint64 terminalProcessedBaseline = terminalProcessedBaselineKnown
    ? (preserveAcceptedRetiredPlan
         ? qMax<qint64>(0, m_scanProcessedBaseline)
         : preserveAcceptedProcessed && m_scanProcessedBaselineKnown
         ? m_scanProcessedBaseline : qMax<qint64>(0, result.processedBaseline))
    : 0;
  const qint64 terminalEventChecked = checkedCountWithBaseline(
    terminalProcessed, terminalProcessedBaseline);
  const bool terminalUniqueCheckedKnown = currentOperation && !terminalRetiredPlan
                                           && uniqueCheckedSnapshotIsKnown(
                                             m_scanUniqueChecked);
  const qint64 terminalChecked = terminalUniqueCheckedKnown
                                   ? uniqueCheckedSnapshotValue(
                                       m_scanUniqueChecked,
                                       terminalEventChecked,
                                       false,
                                       -1)
                                   : terminalEventChecked;
  const int terminalScanTotal = static_cast<int>(qMin<qint64>(
    std::numeric_limits<int>::max(),
    qMax<qint64>(
      terminalProcessed,
      preserveAcceptedRetiredPlan
        ? qMax<qint64>(0, m_scanDiscoveredCandidates)
        : qMax<qint64>(0, static_cast<qint64>(result.total)))));
  const bool preserveAcceptedFinalPlan =
    terminalPlanGenerationCompatible && m_scanPlannedTotalFinal;
  const qint64 terminalDiscoveredCandidates = preserveAcceptedRetiredPlan
    ? qMax<qint64>(qMax<qint64>(0, m_scanDiscoveredCandidates), terminalChecked)
    : qMax<qint64>(
        qMax<qint64>(0, result.discoveredCandidates),
        terminalPlanGenerationCompatible
          ? qMax<qint64>(0, m_scanDiscoveredCandidates)
          : qint64{0});
  const bool terminalPlannedTotalFinal =
    !terminalPlanInvalidationAccepted
    && (preserveAcceptedRetiredPlan
          ? m_scanPlannedTotalFinal
          : result.plannedTotalFinal || preserveAcceptedFinalPlan);
  // Keep terminal diagnostics on the same effective snapshot as the model.
  // A cancelled local take may report a smaller planned/remaining pair than
  // the accepted discovery high-water, while a final fenced plan remains
  // authoritative and is allowed to shrink after reconciliation.
  const qint64 terminalPlannedTotal = preserveAcceptedRetiredPlan
                                        ? qMax<qint64>(
                                            qMax<qint64>(0, m_scanPlannedTotal),
                                            terminalDiscoveredCandidates)
                                        : preserveAcceptedFinalPlan
                                        ? (result.candidatePlanCountSessionWide
                                             ? qMax<qint64>(0, m_scanPlannedTotal)
                                             : qMax<qint64>(
                                                 qMax<qint64>(0, m_scanPlannedTotal),
                                                 terminalChecked))
                                        : result.plannedTotalFinal
                                            ? (result.candidatePlanCountSessionWide
                                                 ? qMax<qint64>(0, result.plannedTotal)
                                                 : qMax<qint64>(
                                                     qMax<qint64>(0, result.plannedTotal),
                                                     terminalChecked))
                                            : qMax<qint64>(
                                                qMax<qint64>(
                                                  qMax<qint64>(0, result.plannedTotal),
                                                    terminalPlanGenerationCompatible
                                                      ? terminalDiscoveredCandidates
                                                      : qint64{0}),
                                                qMax<qint64>(
                                                  static_cast<qint64>(result.total),
                                                  terminalChecked));
  const qint64 terminalRemainingKnown = qMax<qint64>(
    0, terminalPlannedTotal - terminalChecked);
  const bool terminalEtaStable = preserveAcceptedRetiredPlan
                                   ? m_scanEtaStable
                                   : !terminalPlanInvalidationAccepted && result.etaStable
                                       && (!terminalPlannedTotalFinal
                                           || terminalUniqueCheckedKnown)
                                       && result.estimatedRemainingMs >= 0;
  const qint64 terminalEstimatedRemainingMs = !terminalEtaStable
    ? -1
    : preserveAcceptedRetiredPlan ? m_scanEstimatedRemainingMs : result.estimatedRemainingMs;
  if (currentOperation)
  {
    if (m_workScheduler)
    {
      logFinalSchedulerReadTelemetry(result.operationId, m_workScheduler->telemetrySnapshot());
    }
    QJsonObject fields;
    const bool stoppedWithPartialCoverage =
      effectiveTerminationReason == dedup::ScanTerminationReason::PartialCoverage
      || effectiveTerminationReason == dedup::ScanTerminationReason::PartialCoverageBlocked;
    const QString outcome =
      !effectiveScanError.isEmpty()
        ? QStringLiteral("failed")
        : stoppedWithPartialCoverage
            ? QStringLiteral("partial-coverage-blocked")
            : result.automaticConsistencyContinuation
                ? QStringLiteral("consistency-continuation-required")
                : result.cancelled ? QStringLiteral("cancelled") : QStringLiteral("completed");
    fields.insert(QStringLiteral("outcome"), outcome);
    fields.insert(
      QStringLiteral("termination_reason"),
        scanTerminationReasonName(effectiveTerminationReason));
    fields.insert(
      QStringLiteral("termination_reason_code"),
      static_cast<int>(effectiveTerminationReason));
    fields.insert(
      QStringLiteral("cancellation_origin"),
      scanCancellationOriginName(effectiveCancellationOrigin));
    fields.insert(QStringLiteral("processed"), terminalProcessed);
    fields.insert(QStringLiteral("checked"), terminalChecked);
    fields.insert(QStringLiteral("validation_event_checked"), terminalEventChecked);
    fields.insert(QStringLiteral("display_checked_known"), terminalUniqueCheckedKnown);
    fields.insert(QStringLiteral("unique_checked_provisional"), scanProvisionalCheckedCount());
    fields.insert(QStringLiteral("processed_baseline"), terminalProcessedBaseline);
    fields.insert(QStringLiteral("processed_baseline_known"), terminalProcessedBaselineKnown);
    fields.insert(QStringLiteral("terminal_worker_processed"), result.processed);
    fields.insert(QStringLiteral("total"), result.total);
    fields.insert(QStringLiteral("discovered_candidates"), terminalDiscoveredCandidates);
    fields.insert(QStringLiteral("planned_total"), terminalPlannedTotal);
    fields.insert(QStringLiteral("planned_total_final"), terminalPlannedTotalFinal);
    fields.insert(QStringLiteral("remaining_known"), terminalRemainingKnown);
    fields.insert(QStringLiteral("estimated_remaining_ms"), terminalEstimatedRemainingMs);
    fields.insert(QStringLiteral("eta_stable"), terminalEtaStable);
    fields.insert(QStringLiteral("validated_candidates"), result.validatedCandidates);
    fields.insert(QStringLiteral("reused_hashes"), result.reusedHashes);
    fields.insert(QStringLiteral("content_hashed_files"), result.contentHashedFiles);
    fields.insert(QStringLiteral("content_hashed_bytes"), result.contentHashedBytes);
    fields.insert(QStringLiteral("skipped_cloud_files"), result.skippedCloudFiles);
    fields.insert(QStringLiteral("skipped_unreadable_files"), result.skippedUnreadableFiles);
    fields.insert(QStringLiteral("skipped_directories"), result.skippedDirectories);
    fields.insert(QStringLiteral("skipped_invalid_entries"), result.skippedInvalidEntries);
    fields.insert(QStringLiteral("skipped_scopes"), result.skippedScopes);
    fields.insert(QStringLiteral("elapsed_ns"), scanElapsedNanoseconds);
    QJsonArray drives;
    const qint64 finishedAtMs = QDateTime::currentMSecsSinceEpoch();
    for (const ScanVolumeProgress& volume :
         result.volumeProgress.isEmpty() ? liveVolumes : result.volumeProgress)
    {
      const QString volumeKey = QString::fromLatin1(volume.volumeKey.toHex());
      // Never sampleLocator, the volume key, the fallback reason or a warning text:
      // they hold paths or a stable drive identity.
      QJsonObject drive;
      drive.insert(
        QStringLiteral("file_system"),
        m_sourceVolumeStatusByRoot
          .value(dedup::SourceVolumeHealthProbe::normalizedRoot(volume.sampleLocator))
          .value(QStringLiteral("filesystem"))
          .toString());
      drive.insert(QStringLiteral("journal"), volume.journalSupported);
      drive.insert(QStringLiteral("state"), volume.state);
      drive.insert(QStringLiteral("folders_done"), volume.directoriesCompleted);
      drive.insert(QStringLiteral("folders_pending"), volume.directoriesPending);
      drive.insert(QStringLiteral("files_processed"), volume.filesProcessed);
      drive.insert(QStringLiteral("files_pending"), volume.filesPending);
      drive.insert(
        QStringLiteral("idle_s"),
        volumeLastProgressAtMs.contains(volumeKey)
          ? qMax<qint64>(0, (finishedAtMs - volumeLastProgressAtMs.value(volumeKey)) / 1000)
          : qint64{-1});
      drives.push_back(drive);
    }
    QJsonObject history = fields;
    // History file only: the scan_finished line stays operation-wide.
    history.insert(QStringLiteral("drives"), drives);
    history.insert(QStringLiteral("operation_id"), result.operationId);
    history.insert(QStringLiteral("mode"), scanSchedulingModeName(m_activeScanSchedulingMode));
    dedup::diagnostics::appendScanHistory(history);
    logScanDiagnosticEvent(
      result.operationId,
      m_activeScanSchedulingMode,
      QStringLiteral("scan_finished"),
      std::move(fields));
  }
  m_activeScanOperationId.clear();
  if (!currentOperation)
  {
    m_restorePersistedResultsAfterIncompleteScan = false;
    m_scanFinishing = false;
    emit storageDiagnosticsChanged();
    resetScanProgressState();
    emit scanningChanged();
    scheduleBackgroundMaintenance();
    return;
  }
  const bool hasScanError = !effectiveScanError.isEmpty();
  const bool partialCoverageBlocked =
    effectiveTerminationReason == dedup::ScanTerminationReason::PartialCoverage
    || effectiveTerminationReason == dedup::ScanTerminationReason::PartialCoverageBlocked;
  const bool wasCancelled =
    result.cancelled && !partialCoverageBlocked
    && effectiveTerminationReason != dedup::ScanTerminationReason::AutomaticConsistencyContinuation;
  m_pendingScanCommittedFileResults = result.committedFileResults;
  const bool partialPersistencePending =
    wasCancelled && !hasScanError && result.partialPersistenceScheduled;
  const bool cancelledCommittedResultsAvailable =
    wasCancelled && !hasScanError && !partialPersistencePending
    && result.committedResultsAvailable;
  m_partialPersistenceInProgress = partialPersistencePending;
  if ((!hasScanError && !wasCancelled) || cancelledCommittedResultsAvailable)
  {
    // Answered by the terminal groups load when one starts; if no groups load
    // follows, refreshPartialResultsFlagIfPending() answers it off the GUI thread.
    m_partialResultsRefreshPending = true;
  }
  if (partialPersistencePending)
  {
    setPartialResultsAvailable(true);
    if (!m_markedForTrash.isEmpty())
    {
      clearAllMarkedForTrash();
      notifyMarkedForTrashChanged();
    }
  }
  // Keep scan completion independent of excluded-source availability. The
  // existing destructive health is retained; an explicit recycle request
  // refreshes its physical authority before any files can be moved.
  const bool retainedCommittedModelVisible =
    m_sessionResultsAvailable
    && m_duplicateGroupProvenance == DuplicateGroupProvenance::Committed
    && !m_duplicateGroupData.isEmpty() && !m_duplicateGroupModel->isEmpty();
  // `processed` and `committedResultsAvailable` are not publication proofs:
  // journal-only takes can advertise an available committed session without
  // publishing a file row.  Only the operation-level accepted counters and
  // staging/persistence flags can prove that this failure left no newly
  // published result row requiring an authoritative terminal reload.  Other
  // namespace/journal state may still have changed, so any retained view is
  // deliberately read-only until a later authoritative load.
  const bool noNewDurableScanWork = result.committedFileResults == 0
                                    && result.stageRowsCommitted == 0
                                    && !result.partialPersistenceScheduled;
  // A failure after this scan already published rows must reload them even
  // without an earlier session to restore (e.g. the first scan after a cache
  // reset); otherwise the visible groups are cleared and nothing reloads them.
  const bool failedScanPublishedResults = hasScanError && !noNewDurableScanWork;
  const bool noPublicationScanFailure =
    hasScanError && !wasCancelled && !partialCoverageBlocked
    && m_restorePersistedResultsAfterIncompleteScan && noNewDurableScanWork;
  const bool invalidatePreFailureDuplicateGroupsLoad =
    noPublicationScanFailure && preFailureDuplicateGroupsLoadActive;
  if (invalidatePreFailureDuplicateGroupsLoad)
  {
    // Any group reader still active or queued when this scan failed observed a
    // pre-failure snapshot.  It can complete successfully after cancellation
    // on the same data epoch, so fence its generation before scheduling any
    // ordinary post-failure restoration.  Drop any request queued behind that
    // reader as well; it belongs to the same stale pre-failure view and will be
    // replaced below by a fresh request.
    if (m_duplicateGroupsLoadCancelToken)
    {
      m_duplicateGroupsLoadCancelToken->store(true, std::memory_order_release);
    }
    if (preFailureDuplicateGroupsLoadGeneration != 0
        && m_duplicateGroupsLoadCancellationMarker.generation == 0)
    {
      m_duplicateGroupsLoadCancellationMarker.generation =
        preFailureDuplicateGroupsLoadGeneration;
      m_duplicateGroupsLoadCancellationMarker.reason =
        DuplicateGroupsLoadCancellationReason::ScanPreemption;
    }
    ++m_duplicateGroupsLoadGeneration;
    m_pendingDuplicateGroupsLoad = DuplicateGroupsLoadRequest();
  }
  const bool preserveCommittedModelAfterScanFailure =
    noPublicationScanFailure && retainedCommittedModelVisible;
  const bool queueOrdinaryRestoreAfterScanFailure =
    noPublicationScanFailure && !retainedCommittedModelVisible;
  const bool restorePersistedAfterIncompleteScan = (hasScanError || wasCancelled)
                                                   && !partialPersistencePending
                                                   && m_restorePersistedResultsAfterIncompleteScan
                                                   && !preserveCommittedModelAfterScanFailure;
  const bool shouldRefreshPersistedResults =
    (!hasScanError && !wasCancelled) || cancelledCommittedResultsAvailable
    || (restorePersistedAfterIncompleteScan && !queueOrdinaryRestoreAfterScanFailure)
    || failedScanPublishedResults;
  const bool ordinaryRefreshAfterUserCancellation =
    shouldRefreshPersistedResults && wasCancelled && !hasScanError
    && !partialPersistencePending
    && effectiveTerminationReason == dedup::ScanTerminationReason::UserCancellation
    && effectiveCancellationOrigin == dedup::ScanCancellationOrigin::User;
  const qint64 finalPlannedTotal = terminalPlannedTotal;
  // ScanResult.processed counts only this invocation's validation events, so
  // a successor traversal can close an exact plan one event short of the
  // committed membership (e.g. 832 events for an 833-file plan). A scan that
  // completed its final plan publishes the authoritative unique-checked count
  // instead; cancelled, failed, partial-coverage and continuation outcomes
  // keep the event high-water because the plan was not exhausted.
  const bool completedWithAuthoritativeCount =
    !hasScanError && !result.cancelled && !partialCoverageBlocked
    && !result.automaticConsistencyContinuation && terminalPlannedTotalFinal
    && terminalUniqueCheckedKnown;
  const qint64 completedChecked = completedWithAuthoritativeCount
                                    ? uniqueCheckedSnapshotValue(
                                        m_scanUniqueChecked,
                                        terminalChecked,
                                        true,
                                        finalPlannedTotal)
                                    : terminalChecked;
  QString skippedSummary;
  if (result.skippedCloudFiles > 0)
  {
    skippedSummary += QStringLiteral(" Skipped %1.").arg(countPhraseForStatus(
      result.skippedCloudFiles, QStringLiteral("cloud-only file"),
      QStringLiteral("cloud-only files")));
  }
  if (result.skippedUnreadableFiles > 0)
  {
    skippedSummary += QStringLiteral(" Skipped %1.").arg(countPhraseForStatus(
      result.skippedUnreadableFiles, QStringLiteral("unreadable file"),
      QStringLiteral("unreadable files")));
  }
  if (result.skippedDirectories > 0)
  {
    skippedSummary += QStringLiteral(" %1 couldn't be opened; see Problems.")
                        .arg(countPhraseForStatus(result.skippedDirectories,
                                                  QStringLiteral("folder"),
                                                  QStringLiteral("folders")));
  }
  if (result.skippedInvalidEntries > 0)
  {
    skippedSummary += QStringLiteral(" Skipped %1.").arg(countPhraseForStatus(
      result.skippedInvalidEntries, QStringLiteral("unreadable item"),
      QStringLiteral("unreadable items")));
  }
  if (result.skippedScopes > 0)
  {
    skippedSummary += QStringLiteral(" Skipped %1; saved results kept.")
                        .arg(countPhraseForStatus(result.skippedScopes,
                                                  QStringLiteral("unavailable folder"),
                                                  QStringLiteral("unavailable folders")));
  }

  // Keep the worker's terminal admission diagnosis visible in the UI.  The
  // generic partial-coverage wording is useful context, but replacing an
  // actionable low-space or WAL/read-barrier reason here leaves users without
  // a way to understand why progress stopped.
  const QString partialCoverageDetail = result.waitDetail.isEmpty()
                                          ? QString()
                                          : QStringLiteral(" %1").arg(result.waitDetail);

  if (hasScanError)
  {
    const bool restoringPreviousResults =
      restorePersistedAfterIncompleteScan && !queueOrdinaryRestoreAfterScanFailure;
    setStatus(
      QStringLiteral("Scan failed: %1").arg(effectiveScanError)
      + (restoringPreviousResults ? QStringLiteral(" Showing previous results.")
         : failedScanPublishedResults ? QStringLiteral(" Showing results saved so far.")
                                      : QString()));
  }
  else if (partialCoverageBlocked)
  {
    setStatus(
      QStringLiteral(
        "Scan stopped: some files couldn't be checked. Results so far are kept.")
      + partialCoverageDetail
      + skippedSummary);
  }
  else if (result.automaticConsistencyContinuation)
  {
    setStatus(
        QStringLiteral("First pass saved (%1 of %2). A final check is needed; loading results...")
          .arg(terminalChecked)
          .arg(countPhraseForStatus(finalPlannedTotal, QStringLiteral("file"), QStringLiteral("files")))
      + skippedSummary);
  }
  else if (result.cancelled)
  {
    if (partialPersistencePending)
    {
      setStatus(
        QStringLiteral("Scan cancelled after %1 of %2. Saving results...")
          .arg(terminalChecked)
          .arg(countPhraseForStatus(finalPlannedTotal, QStringLiteral("file"), QStringLiteral("files")))
        + skippedSummary);
    }
    else if (cancelledCommittedResultsAvailable)
    {
      setStatus(
        QStringLiteral("Scan stopped after %1 of %2. Loading saved progress...")
          .arg(terminalChecked)
          .arg(countPhraseForStatus(finalPlannedTotal, QStringLiteral("file"), QStringLiteral("files")))
        + skippedSummary);
    }
    else
    {
      setStatus(
        QStringLiteral("Scan stopped after %1 of %2. No new progress was saved.")
          .arg(terminalChecked)
          .arg(countPhraseForStatus(finalPlannedTotal, QStringLiteral("file"), QStringLiteral("files")))
        + (restorePersistedAfterIncompleteScan && !queueOrdinaryRestoreAfterScanFailure
             ? QStringLiteral(" Showing previous results.")
             : QString())
        + skippedSummary);
    }
  }
  else
  {
    setStatus(
      QStringLiteral("Scan completed. Checked %1.")
        .arg(countPhraseForStatus(completedChecked, QStringLiteral("file"), QStringLiteral("files")))
      + skippedSummary);
  }
  markScanTerminalWaitDetailStatusCurrent();

  // The authoritative group reload must not erase a terminal outcome that
  // still requires user attention or explains incomplete coverage.  In
  // particular, an automatic consistency continuation and temporarily
  // unavailable scopes are successful durable boundaries, but replacing
  // their message with the generic "Results ready" text hides the work that
  // remains or the scope that was skipped.
  const bool preserveTerminalOutcomeStatus =
    hasScanError || partialCoverageBlocked || result.automaticConsistencyContinuation
    || !skippedSummary.isEmpty();
  m_scanResultsReloadCompletionStatus =
    shouldRefreshPersistedResults && preserveTerminalOutcomeStatus
        && !ordinaryRefreshAfterUserCancellation
      ? m_statusMessage
      : QString();

  if (terminalPlannedTotalFinal && finalPlannedTotal > 0 && terminalUniqueCheckedKnown)
  {
    m_progress = static_cast<double>(completedChecked) / static_cast<double>(finalPlannedTotal);
  }
  else
  {
    m_progress = result.cancelled || !result.errorMessage.isEmpty() ? 0.0 : 1.0;
  }
  // Keep scanChecked() == baseline + processed equal to the completed
  // authoritative count so the event-based properties cannot contradict the
  // displayed count after a successor traversal.
  const qint64 publishedProcessed = completedWithAuthoritativeCount
                                      ? qMax<qint64>(0, completedChecked - terminalProcessedBaseline)
                                      : terminalProcessed;
  m_scanProcessed = static_cast<int>(
    qMin<qint64>(std::numeric_limits<int>::max(), publishedProcessed));
  m_scanProcessedBaseline = terminalProcessedBaseline;
  m_scanProcessedBaselineKnown = terminalProcessedBaselineKnown;
  m_scanTotal = qMax(terminalScanTotal, m_scanProcessed);
  m_scanDiscoveredCandidates = result.candidatePlanCountSessionWide
                                 ? terminalDiscoveredCandidates
                                 : qMax<qint64>(terminalDiscoveredCandidates, terminalChecked);
  m_scanPlannedTotal = terminalPlannedTotalFinal
                         ? (result.candidatePlanCountSessionWide
                              ? qMax<qint64>(0, finalPlannedTotal)
                              : qMax<qint64>(terminalChecked, finalPlannedTotal))
                         : qMax<qint64>(finalPlannedTotal, m_scanDiscoveredCandidates);
  m_scanPlannedTotalFinal = terminalPlannedTotalFinal;
  m_scanPlannedTotalProvisional = false;
  m_scanCandidatePlanGeneration = terminalPlanInvalidationAccepted
                                    ? qMax(0, result.candidatePlanGeneration)
                                    : qMax(
                                        m_scanCandidatePlanGeneration,
                                        qMax(0, result.candidatePlanGeneration));
  if (terminalPlanInvalidationAccepted)
  {
    // Keep the boundary alive until the terminal result has been accepted by
    // the controller and any committed-results reload has settled.
    m_scanCandidatePlanInvalidated = true;
    m_scanInvalidatedPlanGeneration = qMax(0, result.candidatePlanGeneration);
  }
  else if (terminalNewerPlanAfterInvalidation)
  {
    m_scanCandidatePlanInvalidated = false;
    m_scanInvalidatedPlanGeneration = 0;
  }
  m_scanRemainingKnown = terminalPlannedTotalFinal && terminalUniqueCheckedKnown
                           ? qMax<qint64>(0, m_scanPlannedTotal - completedChecked)
                           : qint64{-1};
  m_scanElapsedMs = preserveAcceptedRetiredPlan
                      ? qMax<qint64>(m_scanElapsedMs, qMax<qint64>(0, result.elapsedMs))
                      : qMax<qint64>(0, result.elapsedMs);
  m_scanEstimatedRemainingMs = terminalEstimatedRemainingMs;
  m_scanEtaStable = terminalEtaStable;
  ScanProgress finalTelemetry;
  finalTelemetry.validatedCandidates = result.validatedCandidates;
  finalTelemetry.reusedHashes = result.reusedHashes;
  finalTelemetry.contentHashedFiles = result.contentHashedFiles;
  finalTelemetry.contentHashedBytes = result.contentHashedBytes;
  finalTelemetry.activeDirectoryIssues = result.activeDirectoryIssues;
  finalTelemetry.validationFilesPerSecond = result.validationFilesPerSecond;
  finalTelemetry.hashMiBPerSecond = result.hashMiBPerSecond;
  finalTelemetry.activeValidationWorkers = result.activeValidationWorkers;
  finalTelemetry.contentReaderLimit = result.contentReaderLimit;
  finalTelemetry.databaseWaitMs = result.databaseWaitMs;
  finalTelemetry.stageRowsPending = result.stageRowsPending;
  finalTelemetry.stageRowsCommitted = result.stageRowsCommitted;
  finalTelemetry.deviceReadMiBPerSecond = result.deviceReadMiBPerSecond;
  finalTelemetry.rollingHeadSlotSequence = result.rollingHeadSlotSequence;
  finalTelemetry.rollingPreparedSlotSequence = result.rollingPreparedSlotSequence;
  finalTelemetry.rollingHeadSlotState = result.rollingHeadSlotState;
  finalTelemetry.rollingPreparedSlotState = result.rollingPreparedSlotState;
  finalTelemetry.rollingHeadSlotStateCode = result.rollingHeadSlotStateCode;
  finalTelemetry.rollingPreparedSlotStateCode = result.rollingPreparedSlotStateCode;
  finalTelemetry.waitReason = result.waitReason;
  finalTelemetry.waitDetail = result.waitDetail;
  finalTelemetry.cancellationStep = result.cancellationStep;
  finalTelemetry.telemetryRevision = result.telemetryRevision;
  finalTelemetry.rollingActiveCandidates = result.rollingActiveCandidates;
  finalTelemetry.rollingPreparedCandidates = result.rollingPreparedCandidates;
  finalTelemetry.rollingSealedCandidates = result.rollingSealedCandidates;
  finalTelemetry.rollingValidatedUncommitted = result.rollingValidatedUncommitted;
  finalTelemetry.rollingWriterQueueDelayMs = result.rollingWriterQueueDelayMs;
  finalTelemetry.rollingStageWriteDurationMs = result.rollingStageWriteDurationMs;
  finalTelemetry.rollingCommitDurationMs = result.rollingCommitDurationMs;
  finalTelemetry.rollingCommitOverlapMs = result.rollingCommitOverlapMs;
  finalTelemetry.rollingCommitMetricsAuthoritative = true;
  finalTelemetry.rollingCommitMetricsValid = result.rollingCommitMetricsValid;
  finalTelemetry.rollingLastCompletedHeadSlotSequence =
    result.rollingLastCompletedHeadSlotSequence;
  finalTelemetry.rollingValidatorIdleMs = result.rollingValidatorIdleMs;
  finalTelemetry.rollingAdaptiveTargetCandidates = result.rollingAdaptiveTargetCandidates;
  finalTelemetry.rollingHeadReservedCandidates = result.rollingHeadReservedCandidates;
  finalTelemetry.rollingPreparedReservedCandidates = result.rollingPreparedReservedCandidates;
  finalTelemetry.rollingCommittedFilesPerSecond = result.rollingCommittedFilesPerSecond;
  finalTelemetry.rollingPredictedWalBytes = result.rollingPredictedWalBytes;
  finalTelemetry.rollingPredictedCandidateMemoryBytes =
    result.rollingPredictedCandidateMemoryBytes;
  finalTelemetry.rollingAdaptiveDecisionReason = result.rollingAdaptiveDecisionReason;
  applyScanTelemetry(finalTelemetry);
  emit progressChanged();
  emit scanProgressCountsChanged();

  clearGroupMarkStateCache(true);
  if (partialPersistencePending)
  {
    m_sessionResultsAvailable =
      m_restorePersistedResultsAfterIncompleteScan || !m_duplicateGroupData.isEmpty();
    setShowingPreviousResults(!m_duplicateGroupData.isEmpty());
    m_duplicateGroupProvenance = m_duplicateGroupData.isEmpty() ? DuplicateGroupProvenance::None
                                                                : DuplicateGroupProvenance::Partial;
    rebuildGroupVariantsFromData();
    rebuildSelectedFiles();
  }
  else if (ordinaryRefreshAfterUserCancellation)
  {
    m_resultsReadyForTrash = false;
    clearGroupFileCaches(true);
    m_sessionResultsAvailable = true;
    rebuildGroupVariantsFromData();
    setStatus(QStringLiteral("Scan cancelled \u00b7 progress saved.") + skippedSummary);
  }
  else if (shouldRefreshPersistedResults)
  {
    clearGroupFileCaches(true);
    m_sessionResultsAvailable = true;
    // Live rows were built while scanning. Restore their thumbnail URLs immediately instead of
    // leaving blank previews while a large committed-group refresh is still running.
    rebuildGroupVariantsFromData();
    if (!m_scanResultsReloadCompletionStatus.isEmpty())
    {
      setStatus(m_scanResultsReloadCompletionStatus);
    }
    else
    {
      setStatus(
        partialCoverageBlocked
          ? QStringLiteral("Progress saved, but some files still need checking. Loading results...")
            + partialCoverageDetail
          : result.automaticConsistencyContinuation
          ? QStringLiteral("First pass saved. Loading results before a final check...")
          : wasCancelled
          ? QStringLiteral("Cancellation saved. Loading results...")
          : QStringLiteral("Scan finished. Loading results..."));
    }
    m_scanResultsReloadPending = true;
    emit scanStartStateChanged();
    refreshGroupsFromDatabase();
    // A terminal reload must always have an owner.  The refresh helper can
    // decline synchronously while a reset is draining, the database is not
    // ready, or the effective scope/path set is empty.  In that case no
    // finished callback can clear Finalizing, so settle safely with the old
    // committed model left read-only and let an explicit retry reload it.
    if (
      m_scanResultsReloadPending && !m_duplicateGroupsLoadCompletionPending
      && !m_duplicateGroupsLoadWatcher.isRunning()
      && !m_activeDuplicateGroupsLoadRequest.valid && !m_pendingDuplicateGroupsLoad.valid)
    {
      settleScanResultsReloadWithoutDispatch(
        QStringLiteral(
          "Couldn't load the new results. Showing previous results."));
    }
    // Keep the terminal coverage diagnosis visible even when the database is still initializing
    // and the reload cannot yet start.  The durable reload completion may replace this later, but
    // it must not erase the reason that caused the operation to stop.
    if (m_scanResultsReloadPending && partialCoverageBlocked)
    {
      setStatus(
        QStringLiteral("Progress saved, but some files still need checking. Loading results...")
        + partialCoverageDetail);
    }
    else if (m_scanResultsReloadPending && result.automaticConsistencyContinuation)
    {
      setStatus(
        QStringLiteral("First pass saved. Loading results before a final check..."));
    }
    if (m_scanResultsReloadPending)
    {
      // These finalization messages are still owned by the terminal scan
      // boundary.  Renew the detail only while the queued reload remains
      // current; a later reload error is handled by the callback above and
      // must be allowed to supersede the old wait diagnosis.
      markScanTerminalWaitDetailStatusCurrent();
    }
  }
  else if (preserveCommittedModelAfterScanFailure)
  {
    // A failed scan that published neither staged nor canonical rows has no
    // new result publication requiring a global terminal COUNT/group reload.
    // Keep the existing view read-only while exposing the primary failure
    // immediately; later authoritative browsing can reconcile any unrelated
    // journal or namespace changes.
    m_sessionResultsAvailable = true;
    setShowingPreviousResults(true);
  }
  else
  {
    clearGroupFileCaches(true);
    // An empty visible model can still have a persisted session that needs a
    // cancellable ordinary restoration query after a zero-publication
    // failure.  Keep the session marker alive for that query; otherwise its
    // successful result would be treated as an unsolicited page load.
    m_sessionResultsAvailable = queueOrdinaryRestoreAfterScanFailure;
    clearContainer(m_duplicateGroupData, true);
    m_duplicateGroupProvenance = DuplicateGroupProvenance::None;
    setOverviewMetrics({});
    m_duplicateGroupModel->clear(true);
    m_selectedFileModel->clear(true);
    m_selectedGroupKey.clear();
    emit duplicateGroupsChanged();
    emit selectedFilesChanged();
    emit selectedGroupChanged();
  }
  if (noPublicationScanFailure)
  {
    m_resultsReadyForTrash = false;
    notifyCanMoveMarkedToTrashDependencyChanged();
  }
  rebuildSelectedFiles();
  m_restorePersistedResultsAfterIncompleteScan = false;

  if (partialPersistencePending)
  {
    emit scanningChanged();
    if (m_pendingPartialPersistenceResult.has_value())
    {
      const PartialScanPersistenceResult persistenceResult =
        std::move(*m_pendingPartialPersistenceResult);
      m_pendingPartialPersistenceResult.reset();
      applyPartialScanPersistenceResult(persistenceResult);
    }
    return;
  }

  m_pendingPartialPersistenceResult.reset();
  m_partialPersistenceOperationId.clear();
  m_partialPersistenceDataEpoch = 0;
  m_partialPersistenceScanGeneration = 0;
  if (!m_scanResultsReloadPending)
  {
    // No authoritative results reload remains. Leave Finalizing before
    // releasing queued best-effort maintenance so the foreground-work guard
    // does not requeue the same request indefinitely.
    m_scanFinishing = false;
    emit storageDiagnosticsChanged();
    refreshIdleScanContract();
    maybeStartDeferredStorageDiagnostics();
    requestDirectoryIssueCountRefresh();
    if (!shouldRefreshPersistedResults || ordinaryRefreshAfterUserCancellation)
    {
      resetScanProgressState();
    }
    if (ordinaryRefreshAfterUserCancellation)
    {
      emit scanStartStateChanged();
      refreshGroupsAfterUserCancellation();
    }
    else if (queueOrdinaryRestoreAfterScanFailure)
    {
      // This restoration is ordinary foreground browsing, not a terminal
      // scan-finalization gate.  Settle Finalizing first so a subsequent scan
      // can cancel/drain this reader through the normal coordinator barrier.
      const QString scanFailureStatus = m_statusMessage;
      refreshGroupsFromDatabase();
      if (!scanFailureStatus.isEmpty())
      {
        // Keep the primary scan failure visible while the cancellable
        // restoration query runs.  Its request status revision is now stale,
        // so the ordinary reader cannot replace this actionable diagnosis.
        setStatus(scanFailureStatus);
      }
    }
    if (m_pendingBackgroundMaintenance)
    {
      startBackgroundMaintenance();
    }
    else
    {
      scheduleBackgroundMaintenance();
    }
  }
  refreshPartialResultsFlagIfPending();
  emit scanningChanged();
}

void AppController::handlePartialScanPersistenceFinished(
  PartialScanPersistenceResult persistenceResult,
  QString operationId,
  const quint64 dataEpoch,
  const quint64 scanGeneration)
{
  if (
    m_shuttingDown || m_asyncCallbackGate->closed.load(std::memory_order_acquire)
    || operationId != m_partialPersistenceOperationId || dataEpoch != m_partialPersistenceDataEpoch
    || scanGeneration != m_partialPersistenceScanGeneration)
  {
    return;
  }

  if (m_scanning || m_scanWatcher.isRunning() || !m_partialPersistenceInProgress)
  {
    m_pendingPartialPersistenceResult = std::move(persistenceResult);
    return;
  }
  applyPartialScanPersistenceResult(persistenceResult);
}

void AppController::applyPartialScanPersistenceResult(
  const PartialScanPersistenceResult& persistenceResult)
{
  if (!m_partialPersistenceInProgress)
  {
    return;
  }

  // Partial persistence is the terminal writer boundary for a cancelled
  // operation.  The worker publishes the membership receipt only after its
  // bounded merge has committed, so accept that receipt before clearing the
  // operation/epoch context below.  In particular, do not let a same-plan
  // receipt from an older epoch repopulate the UI after a reset or a newer
  // scan has taken ownership of the controller.
  bool uniqueCheckedChanged = false;
  const ScanUniqueCheckedSnapshot incomingUniqueChecked = persistenceResult.uniqueChecked;
  const bool uniqueCheckedContextMatches =
    incomingUniqueChecked.authoritative
    && incomingUniqueChecked.dataEpoch == m_partialPersistenceDataEpoch
    && incomingUniqueChecked.dataEpoch == m_dataEpoch
    && incomingUniqueChecked.sessionId > 0
    && incomingUniqueChecked.generation > 0
    && (m_scanUniqueCheckedSessionFloor <= 0
        || incomingUniqueChecked.sessionId > m_scanUniqueCheckedSessionFloor
        || (incomingUniqueChecked.sessionId == m_scanUniqueCheckedSessionFloor
            && incomingUniqueChecked.generation >= m_scanUniqueCheckedGenerationFloor))
    && (m_scanCandidatePlanGeneration <= 0
        || incomingUniqueChecked.generation == m_scanCandidatePlanGeneration)
    && (!m_scanCandidatePlanInvalidated
        || (m_scanInvalidatedPlanGeneration > 0
            && incomingUniqueChecked.generation > m_scanInvalidatedPlanGeneration));
  if (uniqueCheckedContextMatches)
  {
    const ScanUniqueCheckedSnapshot priorUniqueChecked = m_scanUniqueChecked;
    if (mergeScanUniqueCheckedSnapshot(m_scanUniqueChecked, incomingUniqueChecked))
    {
      m_scanUniqueCheckedSessionFloor = m_scanUniqueChecked.sessionId;
      m_scanUniqueCheckedGenerationFloor = m_scanUniqueChecked.generation;
      uniqueCheckedChanged = m_scanUniqueChecked != priorUniqueChecked;
      if (m_scanCandidatePlanGeneration <= 0)
      {
        m_scanCandidatePlanGeneration = m_scanUniqueChecked.generation;
      }
      if (m_scanCandidatePlanInvalidated
          && m_scanUniqueChecked.generation > m_scanInvalidatedPlanGeneration)
      {
        m_scanCandidatePlanInvalidated = false;
        m_scanInvalidatedPlanGeneration = 0;
      }
      if (m_scanPlannedTotalFinal && m_scanPlannedTotal >= 0
          && uniqueCheckedSnapshotIsKnown(m_scanUniqueChecked))
      {
        const qint64 displayedChecked = uniqueCheckedSnapshotValue(
          m_scanUniqueChecked, m_scanProcessed, true, m_scanPlannedTotal);
        m_scanRemainingKnown = qMax<qint64>(0, m_scanPlannedTotal - displayedChecked);
        if (m_scanPlannedTotal > 0)
        {
          m_progress = qBound(
            0.0,
            static_cast<double>(displayedChecked)
              / static_cast<double>(m_scanPlannedTotal),
            1.0);
        }
      }
    }
  }
  const bool terminalWaitDetailOwned =
    !m_scanTerminalWaitDetail.isEmpty()
    && m_scanTerminalWaitDetailStatusRevision == m_statusRevision;
  const bool ordinaryRefreshAfterUserCancellation =
    persistenceResult.errorMessage.isEmpty()
    && m_scanTerminationReason == dedup::ScanTerminationReason::UserCancellation
    && m_scanCancellationOrigin == scanCancellationOriginName(dedup::ScanCancellationOrigin::User);
  bool refreshCancelledResults = false;
  if (ordinaryRefreshAfterUserCancellation)
  {
    m_resultsReadyForTrash = false;
  }
  m_partialPersistenceInProgress = false;
  m_pendingPartialPersistenceResult.reset();
  m_partialPersistenceOperationId.clear();
  m_partialPersistenceDataEpoch = 0;
  m_partialPersistenceScanGeneration = 0;

  if (uniqueCheckedChanged)
  {
    emit scanProgressCountsChanged();
    emit progressChanged();
  }

  m_partialResultsRefreshPending = true;

  clearGroupMarkStateCache(true);
  if (!m_markedForTrash.isEmpty())
  {
    clearAllMarkedForTrash();
    notifyMarkedForTrashChanged();
  }
  clearGroupFileCaches(true);

  if (!persistenceResult.errorMessage.isEmpty())
  {
    qCWarning(dedup::diagnostics::scan).noquote()
      << "Scan cancelled. Validated rows could not yet be finalized:"
      << persistenceResult.errorMessage;
    setStatus(QStringLiteral(
      "Scan cancelled. Progress will be saved later. Previous results are kept."));
  }
  else if (persistenceResult.persistedRows > 0)
  {
    m_pendingScanCommittedFileResults =
      persistenceResult.persistedRows
          > std::numeric_limits<qint64>::max() - m_pendingScanCommittedFileResults
        ? std::numeric_limits<qint64>::max()
        : m_pendingScanCommittedFileResults + persistenceResult.persistedRows;
    m_sessionResultsAvailable = true;
    m_duplicateGroupProvenance = DuplicateGroupProvenance::Partial;
    // The partial merge is complete; the following database load is the only
    // source that may become actionable.  Do not retain a stale live snapshot
    // under the previous-results policy after cancellation.
    setShowingPreviousResults(false);
    if (ordinaryRefreshAfterUserCancellation)
    {
      setStatus(QStringLiteral("Scan cancelled \u00b7 progress saved."));
      refreshCancelledResults = true;
    }
    else
    {
      setStatus(
        QStringLiteral("Scan cancelled. Saved progress for %1. Loading results...")
          .arg(countPhraseForStatus(
            persistenceResult.persistedRows, QStringLiteral("file"), QStringLiteral("files"))));
      m_scanResultsReloadPending = true;
      emit scanStartStateChanged();
      refreshGroupsFromDatabase();
    }
  }
  else
  {
    const bool completedRuns = m_database.hasCompletedScanRuns();
    m_sessionResultsAvailable = completedRuns && !resultScopes().isEmpty();
    if (!completedRuns)
    {
      // No finished run means no partial run; no reload follows to clear the flag.
      m_partialResultsRefreshPending = false;
      ++m_partialResultsRefreshGeneration;
      setPartialResultsAvailable(false);
    }
    setShowingPreviousResults(false);
    setStatus(QStringLiteral("Scan cancelled. Previous results are kept."));
    if (m_sessionResultsAvailable)
    {
      if (ordinaryRefreshAfterUserCancellation)
      {
        refreshCancelledResults = true;
      }
      else
      {
        setStatus(QStringLiteral("Cancellation saved. Loading results..."));
        m_scanResultsReloadPending = true;
        emit scanStartStateChanged();
        refreshGroupsFromDatabase();
      }
    }
  }

  if (terminalWaitDetailOwned && persistenceResult.errorMessage.isEmpty())
  {
    markScanTerminalWaitDetailStatusCurrent();
  }
  if (!m_scanResultsReloadPending)
  {
    m_scanFinishing = false;
    emit storageDiagnosticsChanged();
    refreshIdleScanContract();
    maybeStartDeferredStorageDiagnostics();
    requestDirectoryIssueCountRefresh();
    if (ordinaryRefreshAfterUserCancellation
        || (!m_duplicateGroupsLoadWatcher.isRunning() && !m_pendingDuplicateGroupsLoad.valid))
    {
      resetScanProgressState();
    }
    if (ordinaryRefreshAfterUserCancellation)
    {
      emit scanStartStateChanged();
      notifyCanMoveMarkedToTrashDependencyChanged();
      if (refreshCancelledResults)
      {
        refreshGroupsAfterUserCancellation();
      }
    }
    if (m_pendingBackgroundMaintenance)
    {
      startBackgroundMaintenance();
    }
    else
    {
      scheduleBackgroundMaintenance();
    }
  }
  refreshPartialResultsFlagIfPending();
}

void AppController::noteCommittedResultsProgress(const ScanProgress& progressPacket)
{
  if (!progressPacket.committedResultsAvailable
      || progressPacket.committedResultsGeneration <= m_latestCommittedResultsGenerationObserved)
  {
    return;
  }

  invalidateGroupsSummary();
  if (m_latestCommittedResultsGenerationObserved == 0 && !m_groupsSummaryCacheTag.isEmpty())
  {
    // The scan's first commit changes the results revision, so no persisted summary is adoptable.
    DuplicateQueryService::pruneGroupsSummaries(
      m_groupsSummaryCacheTag,
      {m_activeDuplicateGroupsLoadRequest.groupsSummaryPath,
       m_pendingDuplicateGroupsLoad.groupsSummaryPath},
      0);
  }
  // No group reader starts here: this runs only while scanning, and the terminal reload shows it.
  m_latestCommittedResultsGenerationObserved = progressPacket.committedResultsGeneration;
}

void AppController::resumeDeferredScanStartAfterDatabaseReader()
{
  if (!m_scanStartDeferredForDatabaseReader)
  {
    return;
  }
  if (m_shuttingDown || m_scanning || m_scanFinishing)
  {
    m_scanStartDeferredForDatabaseReader = false;
    if (m_scanStartRequestPending && !m_scanning)
    {
      rejectScanStart(QStringLiteral("The previous scan is still finishing."));
    }
    return;
  }
  if (!databaseReadersIdle())
  {
    if (m_duplicateGroupsLoadCancelToken)
    {
      m_duplicateGroupsLoadCancelToken->store(true, std::memory_order_release);
    }
    if (m_partialResultsRefreshCancelToken)
    {
      m_partialResultsRefreshCancelToken->store(true, std::memory_order_release);
    }
    if (m_cacheHealthSummaryCancelToken)
    {
      m_cacheHealthSummaryCancelToken->store(true, std::memory_order_release);
    }
    if (m_storageDiagnosticsCancelToken)
    {
      m_storageDiagnosticsCancelToken->store(true, std::memory_order_release);
    }
    if (m_selectedFilesLoadCancelToken)
    {
      m_selectedFilesLoadCancelToken->store(true, std::memory_order_release);
    }
    if (m_selectedLocationIndexCancelToken)
    {
      m_selectedLocationIndexCancelToken->store(true, std::memory_order_release);
    }
    if (m_selectedLocationPageCancelToken)
    {
      m_selectedLocationPageCancelToken->store(true, std::memory_order_release);
    }
    if (m_excludedScopePruneCancelToken)
    {
      m_excludedScopePruneCancelToken->store(true, std::memory_order_release);
    }
    if (m_bulkMarkCancelToken)
    {
      m_bulkMarkCancelToken->store(true, std::memory_order_release);
    }
    if (m_duplicateReconciliationCancelToken)
    {
      m_duplicateReconciliationCancelToken->store(true, std::memory_order_release);
    }
    if (m_directoryIssuesLoadCancelToken)
    {
      m_directoryIssuesLoadCancelToken->store(true, std::memory_order_release);
    }
    if (m_directoryIssueCountCancelToken)
    {
      m_directoryIssueCountCancelToken->store(true, std::memory_order_release);
    }
    if (m_directoryIssueExclusionPreviewCancelToken)
    {
      m_directoryIssueExclusionPreviewCancelToken->store(true, std::memory_order_release);
    }
    if (m_databaseReadCoordinator)
    {
      static_cast<void>(m_databaseReadCoordinator->cancelActiveReaders());
    }
    QTimer::singleShot(
      kDeferredScanReaderRetryMs,
      this,
      &AppController::resumeDeferredScanStartAfterDatabaseReader);
    return;
  }

  m_scanStartDeferredForDatabaseReader = false;
  continuePendingScanStart();
}

void AppController::handleScanProgress(ScanProgress progressPacket, quint64 scanGeneration)
{
  if (
    m_shuttingDown || m_asyncCallbackGate->closed.load(std::memory_order_acquire) || !m_scanning
    || scanGeneration != m_scanGeneration)
  {
    return;
  }
  // Production delivery binds the original operation and epoch at dispatch.
  // A reset/cancellation can advance the data epoch before the scan generation
  // retires; never relabel those late packets as belonging to the new state.
  // Unbound packets come from direct in-process callers without a dispatch
  // binding.
  if (!progressPacket.operationId.isEmpty()
      && (progressPacket.operationId != m_activeScanOperationId
          || progressPacket.dataEpoch != m_dataEpoch))
  {
    return;
  }
  if (progressPacket.uniqueChecked.authoritative
      && progressPacket.uniqueChecked.dataEpoch == progressPacket.dataEpoch
      && progressPacket.uniqueChecked.sessionId > 0
      && (progressPacket.uniqueChecked.sessionId < m_scanUniqueCheckedSessionFloor
          || (progressPacket.uniqueChecked.sessionId == m_scanUniqueCheckedSessionFloor
              && progressPacket.uniqueChecked.generation < m_scanUniqueCheckedGenerationFloor)))
  {
    // Generation numbers are comparable only inside their owning session.
    // An old session with a numerically higher generation cannot reset a
    // newer session's plan or repopulate its invalidated membership count.
    return;
  }

  // Worker telemetry may arrive in a burst while a large validation slot is
  // being drained.  Keep the model monotonic, but publish the accepted
  // snapshot on the one-second heartbeat so the main strip does not repaint
  // once per worker packet.  Direct/unit-test calls still flush at scope exit
  // when the heartbeat is not running.
  m_scanProgressUiBatching = true;
  const auto uiBatchGuard = qScopeGuard([this]() {
    m_scanProgressUiBatching = false;
    if (!m_scanPlateauHeartbeatTimer.isActive())
    {
      flushScanProgressUi();
    }
  });
  // The mailbox may already contain a packet from a superseded rolling slot.
  // Discovery-only packets deliberately carry processed == 0, and a stale
  // Prepared packet may have a lower processed count than the committed Head.
  // Their plan counters are still useful, so merge those counters before
  // deciding whether the rest of the packet is current enough to apply.
  const bool telemetryRevisionIsStale =
    progressPacket.telemetryRevision != 0
    && progressPacket.telemetryRevision <= m_lastAcceptedWorkerTelemetryRevision;
  const bool telemetryRevisionIsCurrent = !telemetryRevisionIsStale;
  if (progressPacket.telemetryRevision != 0 && telemetryRevisionIsCurrent)
  {
    m_lastAcceptedWorkerTelemetryRevision = progressPacket.telemetryRevision;
  }

  const int newProcessed = qMax(0, progressPacket.processed);
  const int newTotal = qMax(m_scanTotal, qMax(newProcessed, progressPacket.total));
  const bool processedCountIsCurrent = newProcessed >= m_scanProcessed;
  const int reportedPlanGeneration = qMax(0, progressPacket.candidatePlanGeneration);
  const int packetPlanGeneration = progressPacket.candidatePlanCountSessionWide
                                     ? reportedPlanGeneration
                                     : 0;
  const bool startsNewPlanGeneration = telemetryRevisionIsCurrent
                                       && packetPlanGeneration > 0
                                       && packetPlanGeneration > m_scanCandidatePlanGeneration;
  const bool stalePlanGeneration = packetPlanGeneration > 0
                                   && m_scanCandidatePlanGeneration > 0
                                   && packetPlanGeneration < m_scanCandidatePlanGeneration;
  // Durable invalidation can reuse the same session generation.  The marker
  // is emitted once, while Prepared callbacks from the retired plan may
  // arrive later with a newer telemetry revision, so remember the boundary
  // in the controller instead of treating those packets as a new snapshot.
  const bool newerPlanGenerationAfterInvalidation =
    telemetryRevisionIsCurrent && !progressPacket.candidatePlanInvalidated
    && m_scanCandidatePlanInvalidated && reportedPlanGeneration > 0
    && (m_scanInvalidatedPlanGeneration <= 0
        || reportedPlanGeneration > m_scanInvalidatedPlanGeneration);
  if (startsNewPlanGeneration || newerPlanGenerationAfterInvalidation)
  {
    m_scanCandidatePlanInvalidated = false;
    m_scanInvalidatedPlanGeneration = 0;
  }
  const bool planInvalidationAccepted = progressPacket.candidatePlanInvalidated
                                         && telemetryRevisionIsCurrent
                                         && !stalePlanGeneration;
  if (planInvalidationAccepted)
  {
    m_scanCandidatePlanInvalidated = true;
    m_scanInvalidatedPlanGeneration = reportedPlanGeneration > 0
                                        ? reportedPlanGeneration
                                        : m_scanCandidatePlanGeneration;
  }
  const bool sameGenerationRetiredPlan =
    m_scanCandidatePlanInvalidated && !startsNewPlanGeneration && !planInvalidationAccepted
    && (packetPlanGeneration == 0
        || m_scanInvalidatedPlanGeneration <= 0
        || packetPlanGeneration <= m_scanInvalidatedPlanGeneration);
  const bool stalePlanInvalidationMarker =
    progressPacket.candidatePlanInvalidated && !telemetryRevisionIsCurrent;
  const bool planDataIsStale =
    stalePlanGeneration || sameGenerationRetiredPlan || stalePlanInvalidationMarker;
  const ScanUniqueCheckedSnapshot priorUniqueChecked = m_scanUniqueChecked;
  if (planInvalidationAccepted || startsNewPlanGeneration)
  {
    m_scanUniqueChecked = {};
  }
  if (!planDataIsStale && !planInvalidationAccepted
      && progressPacket.uniqueChecked.dataEpoch == progressPacket.dataEpoch
      && progressPacket.uniqueChecked.sessionId >= m_scanUniqueCheckedSessionFloor
      && (reportedPlanGeneration <= 0
          || progressPacket.uniqueChecked.generation == reportedPlanGeneration)
      && (m_scanCandidatePlanGeneration <= 0 || startsNewPlanGeneration
          || newerPlanGenerationAfterInvalidation
          || progressPacket.uniqueChecked.generation == m_scanCandidatePlanGeneration))
  {
    if (mergeScanUniqueCheckedSnapshot(m_scanUniqueChecked, progressPacket.uniqueChecked))
    {
      m_scanUniqueCheckedSessionFloor = m_scanUniqueChecked.sessionId;
      m_scanUniqueCheckedGenerationFloor = m_scanUniqueChecked.generation;
    }
  }
  const bool uniqueCheckedChanged = m_scanUniqueChecked != priorUniqueChecked;
  const bool uniqueCheckedMoved = m_scanUniqueChecked.authoritative && m_scanUniqueChecked.known
    && (!priorUniqueChecked.authoritative || !priorUniqueChecked.known
        || m_scanUniqueChecked.sessionId != priorUniqueChecked.sessionId
        || m_scanUniqueChecked.generation != priorUniqueChecked.generation
        || m_scanUniqueChecked.count != priorUniqueChecked.count
        || m_scanUniqueChecked.provisionalCount != priorUniqueChecked.provisionalCount);
  const bool baselineGenerationCompatible =
    m_scanCandidatePlanGeneration <= 0 || startsNewPlanGeneration
    || (packetPlanGeneration > 0
        && packetPlanGeneration == m_scanCandidatePlanGeneration);
  const bool resetProcessedBaseline = !planDataIsStale
                                      && (startsNewPlanGeneration
                                          || (telemetryRevisionIsCurrent
                                              && progressPacket.candidatePlanInvalidated));
  qint64 newProcessedBaseline = resetProcessedBaseline ? 0 : m_scanProcessedBaseline;
  bool newProcessedBaselineKnown = !resetProcessedBaseline && m_scanProcessedBaselineKnown;
  if (!planDataIsStale && baselineGenerationCompatible && telemetryRevisionIsCurrent
      && !progressPacket.candidatePlanInvalidated && progressPacket.processedBaselineKnown
      && !newProcessedBaselineKnown)
  {
    newProcessedBaseline = qMax<qint64>(0, progressPacket.processedBaseline);
    newProcessedBaselineKnown = true;
  }
  const qint64 packetChecked = checkedCountWithBaseline(newProcessed, newProcessedBaseline);
  const qint64 acceptedChecked = checkedCountWithBaseline(m_scanProcessed, newProcessedBaseline);
  // The unique snapshot is the only safe source for the user-facing checked
  // value once it is authoritative.  Do not let repeated validation events
  // raise a session-wide discovery lower bound or an exact plan denominator.
  const bool packetUniqueCheckedKnown = !planDataIsStale && !planInvalidationAccepted
                                        && uniqueCheckedSnapshotIsKnown(m_scanUniqueChecked);
  const qint64 packetUniqueChecked = packetUniqueCheckedKnown
                                       ? uniqueCheckedSnapshotValue(
                                           m_scanUniqueChecked, packetChecked, false, -1)
                                       : packetChecked;
  const qint64 packetDiscovered = progressPacket.discoveredCandidates > 0
                                    ? progressPacket.discoveredCandidates
                                    : (planInvalidationAccepted
                                         ? packetChecked
                                         : static_cast<qint64>(newTotal));
  const qint64 packetDiscoveredFloor = progressPacket.candidatePlanCountSessionWide
                                         ? (packetUniqueCheckedKnown
                                              ? qMax(packetDiscovered, packetUniqueChecked)
                                              : packetDiscovered)
                                         : qMax<qint64>(
                                             packetDiscovered,
                                             packetUniqueCheckedKnown
                                               ? packetUniqueChecked : packetChecked);
  const qint64 acceptedDiscoveryFloor = progressPacket.candidatePlanCountSessionWide
                                          ? (packetUniqueCheckedKnown
                                               ? packetUniqueChecked : qint64{0})
                                          : acceptedChecked;
  // The invalidation marker only retires the old membership plan; its
  // counters may have been copied from an in-flight Head/Prepared packet by
  // the latest-only mailbox.  Keep the already accepted checked prefix, not
  // any discovered/planned value carried alongside the marker.
  const qint64 invalidationPlanFloor = qMax(packetChecked, acceptedChecked);
  const qint64 retiredPlanFloor = qMax(m_scanDiscoveredCandidates, packetChecked);
  const qint64 candidateDiscovered = planInvalidationAccepted
                                       ? invalidationPlanFloor
                                       : planDataIsStale
                                           ? (sameGenerationRetiredPlan
                                                ? retiredPlanFloor
                                                : m_scanDiscoveredCandidates)
                                           : (startsNewPlanGeneration
                                                ? qMax(packetDiscoveredFloor, acceptedDiscoveryFloor)
                                                : qMax<qint64>(
                                                    m_scanDiscoveredCandidates,
                                                    packetDiscoveredFloor));
  // Before discovery closes, the plan is a growing lower bound and must not
  // move backwards.  The first current, authoritative closure packet is
  // different: its planned total is the fenced snapshot membership and may
  // be smaller than the last lower bound (for example, journal removals can
  // delete candidates after they were discovered).  Keep discovered work
  // monotonic, but let that packet replace the planned denominator.  Once the
  // final latch is set, later packets remain unable to rewrite it.
  const bool acceptsFinalPlan = !planDataIsStale
                                && (!m_scanPlannedTotalFinal || startsNewPlanGeneration)
                                && telemetryRevisionIsCurrent
                                && progressPacket.plannedTotalFinal;
  // A final zero is meaningful: the closed membership fence may contain no
  // candidates after journal reconciliation.  For non-final packets, retain
  // the bounded int total when the extended field is not populated.
  const qint64 packetPlanned = acceptsFinalPlan
                                 ? qMax<qint64>(0, progressPacket.plannedTotal)
                                 : (progressPacket.plannedTotal > 0
                                      ? progressPacket.plannedTotal
                                      : static_cast<qint64>(newTotal));
  const qint64 candidatePlanned = planInvalidationAccepted
                                    ? invalidationPlanFloor
                                    : planDataIsStale
                                        ? (sameGenerationRetiredPlan
                                             ? qMax(m_scanPlannedTotal, packetChecked)
                                             : m_scanPlannedTotal)
                                        : (acceptsFinalPlan
                                             ? (progressPacket.candidatePlanCountSessionWide
                                                  ? packetPlanned
                                                  : qMax<qint64>(
                                                      qMax<qint64>(
                                                        acceptedChecked,
                                                        packetChecked),
                                                      packetPlanned))
                                             : (startsNewPlanGeneration
                                                  ? qMax<qint64>(packetPlanned, candidateDiscovered)
                                                  : (progressPacket.candidatePlanCountSessionWide
                                                       ? qMax<qint64>(
                                                           m_scanPlannedTotal,
                                                           qMax<qint64>(
                                                             packetPlanned,
                                                             candidateDiscovered))
                                                       : qMax<qint64>(
                                                           m_scanPlannedTotal,
                                                           qMax<qint64>(
                                                             packetPlanned,
                                                             candidateDiscovered)))));
  // Once discovery has closed, its total is a snapshot boundary.  A late
  // rolling-slot packet may still carry a larger local spool count, but it
  // cannot mutate that confirmed total (or make an already calculated ETA
  // look valid against a different denominator).  Keep the packet available
  // for diagnostics, while ignoring all of its mutable telemetry below.
  const bool planGrewAfterFinal =
    !startsNewPlanGeneration && !planDataIsStale && !planInvalidationAccepted
    && m_scanPlannedTotalFinal
    && (candidateDiscovered > m_scanDiscoveredCandidates
        || candidatePlanned > m_scanPlannedTotal);
  const qint64 newDiscovered = planGrewAfterFinal
                                 ? m_scanDiscoveredCandidates
                                 : candidateDiscovered;
  const qint64 newPlanned = planGrewAfterFinal ? m_scanPlannedTotal : candidatePlanned;
  if (planGrewAfterFinal)
  {
    QJsonObject fields;
    fields.insert(QStringLiteral("previous_discovered"), m_scanDiscoveredCandidates);
    fields.insert(QStringLiteral("previous_planned"), m_scanPlannedTotal);
    fields.insert(QStringLiteral("packet_discovered"), candidateDiscovered);
    fields.insert(QStringLiteral("packet_planned"), candidatePlanned);
    fields.insert(
      QStringLiteral("telemetry_revision"), static_cast<qint64>(progressPacket.telemetryRevision));
    fields.insert(QStringLiteral("telemetry_current"), telemetryRevisionIsCurrent);
    logScanDiagnosticEvent(
      m_activeScanOperationId,
      m_activeScanSchedulingMode,
      QStringLiteral("scan_plan_growth_after_final_ignored"),
      std::move(fields));
  }
  // Plan closure is an operation-level fact, independent of the processed
  // count carried by a rolling slot.  Discovery can close after the last
  // committed Head packet, so an authoritative closure packet may carry
  // processed == 0 (or a lower Prepared count).  Telemetry revision is the
  // freshness gate for this plan fact; once accepted it remains latched for
  // this scan operation and stale discovery packets cannot reopen it.
  const bool newPlannedFinal = stalePlanGeneration
                                 ? m_scanPlannedTotalFinal
                                 : (startsNewPlanGeneration
                                      ? telemetryRevisionIsCurrent
                                          && progressPacket.plannedTotalFinal
                                      : planDataIsStale
                                          ? m_scanPlannedTotalFinal
                                          : planInvalidationAccepted
                                              ? false
                                              : m_scanPlannedTotalFinal
                                                  || (telemetryRevisionIsCurrent
                                                      && progressPacket.plannedTotalFinal));
  const bool applyMutablePacket = telemetryRevisionIsCurrent && processedCountIsCurrent
                                  && !planGrewAfterFinal && !stalePlanGeneration;
  // A provisional total is an estimate only while the plan is open; stale
  // packets keep the accepted marker rather than toggling it.
  const bool newPlannedProvisional =
    !newPlannedFinal && !planInvalidationAccepted
    && ((stalePlanGeneration || planDataIsStale || !telemetryRevisionIsCurrent)
          ? m_scanPlannedTotalProvisional
          : progressPacket.plannedTotalProvisional);
  const qint64 effectiveChecked = packetUniqueCheckedKnown
                                    ? uniqueCheckedSnapshotValue(
                                        m_scanUniqueChecked,
                                        applyMutablePacket ? packetChecked : acceptedChecked,
                                        newPlannedFinal,
                                        newPlanned)
                                    : (applyMutablePacket ? packetChecked : acceptedChecked);
  const qint64 newRemaining = newPlannedFinal
                                ? (packetUniqueCheckedKnown
                                     ? qMax<qint64>(0, newPlanned - effectiveChecked)
                                     : qMax<qint64>(
                                         0,
                                         newPlanned
                                           - (applyMutablePacket
                                                ? packetChecked : acceptedChecked)))
                                : qMax<qint64>(
                                    0,
                                    newPlanned
                                      - (applyMutablePacket ? packetChecked : acceptedChecked));
  const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
  const qint64 newElapsed = qMax<qint64>(m_scanElapsedMs, progressPacket.elapsedMs);
  // An older-generation packet must not disturb the ETA belonging to the
  // current plan.  A packet that opens a newer generation, however, cannot
  // reuse an estimate calculated against the retired denominator when its
  // processed prefix is not current enough to apply.
  const bool preserveEtaForStalePacket =
    planDataIsStale && !planInvalidationAccepted;
  const bool resumeRateWindowReady =
    m_scanResumeEtaOverride && m_scanPauseState != ScanPauseState::Pausing
    && m_scanPauseState != ScanPauseState::Paused && applyMutablePacket
    && !planGrewAfterFinal
    && !sameGenerationRetiredPlan && !progressPacket.candidatePlanInvalidated
    && newPlannedFinal && packetUniqueCheckedKnown && newPlanned > 0
    && m_scanResumeRateUsefulSamples >= 3
    && !m_scanRateSamples.isEmpty()
    && nowMs - m_scanRateSamples.constFirst().wallTimeMs >= 10'000;
  const double freshResumeRate = resumeRateWindowReady ? wallClockScanRate(true) : 0.0;
  const bool freshResumeEtaAvailable = freshResumeRate > 0.0 && newRemaining > 0;
  qint64 freshResumeEtaMs = -1;
  if (freshResumeEtaAvailable)
  {
    const long double estimatedMs =
      static_cast<long double>(newRemaining) * 1'000.0L
      / static_cast<long double>(freshResumeRate);
    freshResumeEtaMs = estimatedMs >= static_cast<long double>(std::numeric_limits<qint64>::max())
                         ? std::numeric_limits<qint64>::max()
                         : qMax<qint64>(1, static_cast<qint64>(estimatedMs));
  }
  const bool newEtaStable = preserveEtaForStalePacket
                              ? m_scanEtaStable
                              : m_scanResumeEtaOverride
                                  ? (resumeRateWindowReady && freshResumeEtaAvailable)
                              : applyMutablePacket && !planGrewAfterFinal
                                  && !sameGenerationRetiredPlan
                                  && !progressPacket.candidatePlanInvalidated
                                  && (!newPlannedFinal || packetUniqueCheckedKnown)
                                  && progressPacket.etaStable
                                  && progressPacket.estimatedRemainingMs >= 0;
  const qint64 newEta = preserveEtaForStalePacket
                          ? m_scanEstimatedRemainingMs
                          : m_scanResumeEtaOverride
                              ? (resumeRateWindowReady && freshResumeEtaAvailable
                                   ? freshResumeEtaMs
                                   : qint64{-1})
                          : applyMutablePacket
                             ? (newEtaStable ? progressPacket.estimatedRemainingMs : -1)
                                  : (startsNewPlanGeneration
                                   || progressPacket.candidatePlanInvalidated)
                                  ? qint64{-1}
                                  : m_scanEstimatedRemainingMs;
  const bool discoveryCountMoved =
    telemetryRevisionIsCurrent && !planDataIsStale
    && progressPacket.candidatePlanCountSessionWide
    && newDiscovered > m_scanDiscoveredCandidates;
  const bool planCountersChanged =
    newDiscovered != m_scanDiscoveredCandidates || newPlanned != m_scanPlannedTotal
    || newPlannedFinal != m_scanPlannedTotalFinal
    || newPlannedProvisional != m_scanPlannedTotalProvisional
    || newRemaining != m_scanRemainingKnown
    || newElapsed != m_scanElapsedMs || newEta != m_scanEstimatedRemainingMs
    || newEtaStable != m_scanEtaStable
    || newProcessedBaseline != m_scanProcessedBaseline
    || newProcessedBaselineKnown != m_scanProcessedBaselineKnown
    || (startsNewPlanGeneration
        && packetPlanGeneration != m_scanCandidatePlanGeneration);
  const bool planWorkMoved =
    newDiscovered != m_scanDiscoveredCandidates || newPlanned != m_scanPlannedTotal
    || newPlannedFinal != m_scanPlannedTotalFinal || newRemaining != m_scanRemainingKnown
    || (startsNewPlanGeneration
        && packetPlanGeneration != m_scanCandidatePlanGeneration);
  // A fresh telemetry revision is a heartbeat, not evidence of work.  Track
  // only candidate/discovery movement or a typed scheduler/writer transition
  // so elapsed-time and rate-only packets cannot postpone the 15-second
  // plateau warning indefinitely.
  const bool directorySnapshotMoved =
    progressPacket.directoriesSnapshotAuthoritative
    && (qMax<qint64>(0, progressPacket.directoriesCompleted) != m_directoriesCompleted
        || qMax<qint64>(0, progressPacket.directoriesPending) != m_directoriesPending);
  const bool frontierOrDirectoryMoved =
    directorySnapshotMoved
    || qMax<qint64>(0, progressPacket.changedFilesProcessed) != m_changedFilesProcessed
    || qMax<qint64>(0, progressPacket.changedFilesPending) != m_changedFilesPending
    || progressPacket.currentDirectory != m_currentScanDirectory
    || qMax<qint64>(0, progressPacket.currentDirectoryEntriesProcessed)
         != m_currentDirectoryEntriesProcessed
    || qMax<qint64>(0, progressPacket.currentDirectoryFilesDiscovered)
         != m_currentDirectoryFilesDiscovered;
  const bool schedulerOrWriterMoved =
    qMax(0, progressPacket.activeValidationWorkers) != m_scanActiveValidationWorkers
    || qMax(0, progressPacket.contentReaderLimit) != m_scanContentReaderLimit
    || qMax<qint64>(0, progressPacket.databaseWaitMs) != m_scanDatabaseWaitMs
    || qMax<qint64>(0, progressPacket.stageRowsPending) != m_scanStageRowsPending
    || qMax<qint64>(0, progressPacket.stageRowsCommitted) != m_scanStageRowsCommitted
    || qMax<qint64>(0, progressPacket.rollingHeadSlotSequence)
         != static_cast<qint64>(m_scanRollingHeadSlotSequence)
    || qMax<qint64>(0, progressPacket.rollingPreparedSlotSequence)
         != static_cast<qint64>(m_scanRollingPreparedSlotSequence)
    || progressPacket.rollingHeadSlotState != m_scanRollingHeadSlotState
    || progressPacket.rollingPreparedSlotState != m_scanRollingPreparedSlotState
    || qMax<qint64>(0, progressPacket.rollingActiveCandidates)
         != m_scanRollingActiveCandidates
    || qMax<qint64>(0, progressPacket.rollingPreparedCandidates)
         != m_scanRollingPreparedCandidates
    || qMax<qint64>(0, progressPacket.rollingSealedCandidates)
         != m_scanRollingSealedCandidates
    || qMax<qint64>(0, progressPacket.rollingValidatedUncommitted)
         != m_scanRollingValidatedUncommitted
    || static_cast<ScanWaitReason>(progressPacket.waitReason) != m_scanWaitReason
    || static_cast<ScanCancellationStep>(progressPacket.cancellationStep)
         != m_scanCancellationStep;
  const bool phaseMoved =
    (progressPacket.phase != dedup::ScanPhase::Idle
     && static_cast<ScanPhase>(static_cast<std::uint8_t>(progressPacket.phase)) != m_scanPhase)
    || static_cast<ScanKind>(static_cast<std::uint8_t>(progressPacket.kind)) != m_scanKind
    || progressPacket.baselineCoverageComplete != m_baselineCoverageComplete;
  const bool candidateCountMoved =
    applyMutablePacket && (newProcessed != m_scanProcessed || newTotal != m_scanTotal);
  const bool pauseAcknowledgement = isPauseAcknowledgementStage(progressPacket.stage);
  const bool discoveryDirectoryCompleted =
    telemetryRevisionIsCurrent && !planDataIsStale
    && progressPacket.directoriesSnapshotAuthoritative
    && qMax<qint64>(0, progressPacket.directoriesCompleted) > m_directoriesCompleted;
  const bool discoveryMovementAccepted =
    !pauseAcknowledgement && m_scanPauseState != ScanPauseState::Pausing
    && m_scanPauseState != ScanPauseState::Paused
    && (discoveryCountMoved || discoveryDirectoryCompleted);
  if (discoveryMovementAccepted)
  {
    const bool wasInactive = !m_scanDiscoveryRecentlyMoved;
    m_scanDiscoveryRecentlyMoved = true;
    m_scanDiscoveryLastMovedAtMs = nowMs;
    if (wasInactive)
    {
      if (m_scanProgressUiBatching)
      {
        m_scanProgressUiNotificationPending = true;
      }
      else
      {
        emit scanTelemetryChanged();
      }
    }
  }
  if (applyMutablePacket)
  {
    recordScanRateSample(nowMs, newProcessed);
  }

  // ScanWorker carries the aggregate from its authoritative durable progress
  // snapshot.  It is valid even when a discovery-only packet has not advanced
  // file processing, but stale telemetry must not replace a newer aggregate.
  bool issueCountChanged = false;
  if (telemetryRevisionIsCurrent && !stalePlanGeneration && !sameGenerationRetiredPlan
      && progressPacket.activeDirectoryIssuesAuthoritative
      && progressPacket.activeDirectoryIssues >= 0)
  {
    ++m_directoryIssueCountProgressRevision;
    const qint64 activeCount = qMax<qint64>(0, progressPacket.activeDirectoryIssues);
    if (m_directoryIssueActiveCount != activeCount)
    {
      m_directoryIssueActiveCount = activeCount;
      issueCountChanged = true;
      emit directoryIssuesChanged();
    }
  }

  const bool restartedPlanReported =
    telemetryRevisionIsCurrent && !stalePlanGeneration && !sameGenerationRetiredPlan
    && scanProgressReportsRestartedPlan(progressPacket);
  const bool nextRecheckPass =
    m_scanRecheckPass
    || (startsNewPlanGeneration && m_scanCandidatePlanGeneration > 0)
    || restartedPlanReported;
  const bool recheckPassChanged = nextRecheckPass != m_scanRecheckPass;

  if (candidateCountMoved || planCountersChanged || uniqueCheckedChanged || recheckPassChanged)
  {
    if (applyMutablePacket)
    {
      m_scanProcessed = newProcessed;
      m_scanTotal = newTotal;
    }
    m_scanDiscoveredCandidates = newDiscovered;
    m_scanProcessedBaseline = newProcessedBaseline;
    m_scanProcessedBaselineKnown = newProcessedBaselineKnown;
    m_scanPlannedTotal = newPlanned;
    m_scanPlannedTotalFinal = newPlannedFinal;
    m_scanPlannedTotalProvisional = newPlannedProvisional;
    // A later generation inside one operation or a restarted plan reported by
    // the worker/durable session checks files already counted, so title it as a re-check.
    m_scanRecheckPass = nextRecheckPass;
    if (startsNewPlanGeneration)
    {
      m_scanCandidatePlanGeneration = packetPlanGeneration;
    }
    m_scanRemainingKnown = newRemaining;
    m_scanElapsedMs = newElapsed;
    m_scanEstimatedRemainingMs = newEta;
    m_scanEtaStable = newEtaStable;
    if (m_scanProgressUiBatching)
    {
      m_scanProgressUiNotificationPending = true;
    }
    else
    {
      emit scanProgressCountsChanged();
    }
  }

  if (
    candidateCountMoved || planWorkMoved || issueCountChanged || uniqueCheckedMoved
    || (applyMutablePacket
        && (frontierOrDirectoryMoved || schedulerOrWriterMoved || phaseMoved)))
  {
    m_lastScanProgressAtMs = nowMs;
  }

  // Stale packets may advance the known plan, but they cannot move the phase,
  // status, telemetry, or current-directory details backwards. A control
  // acknowledgement from this operation is handled separately below.
  // This is also the discovery-only fast path.
  if (!applyMutablePacket)
  {
    if ((m_scanPlannedTotalFinal || m_scanPlannedTotalProvisional)
        && m_scanPlannedTotal > 0 && planCountersChanged)
    {
      const double newProgress = scanDisplayCheckedKnown()
                                   ? qBound(
                                       0.0,
                                       static_cast<double>(scanDisplayChecked())
                                         / static_cast<double>(m_scanPlannedTotal),
                                       1.0)
                                   : m_progress;
      if (!qFuzzyCompare(newProgress, m_progress))
      {
        m_progress = newProgress;
        if (m_scanProgressUiBatching)
        {
          m_scanProgressUiProgressPending = true;
        }
        else
        {
          emit progressChanged();
        }
      }
    }
    // A pause acknowledgement is a control boundary, not ordinary telemetry.
    // It may legitimately carry the last packet from the retiring worker slot
    // (lower processed count or an older telemetry revision), so accept the
    // state transition before the monotonic telemetry gate returns.  Without
    // this, the UI can remain in Pausing forever even though the worker has
    // reached its safe point.
    if (m_scanPauseState == ScanPauseState::Pausing && pauseAcknowledgement)
    {
      setScanPauseState(ScanPauseState::Paused);
      // A heartbeat may still hold the status from the packet that preceded
      // this acknowledgement.  Do not let that deferred text overwrite the
      // terminal pause message on the next heartbeat.
      m_scanProgressUiPendingStatus.clear();
      m_scanProgressUiStatusPending = false;
      m_lastScanProgressAtMs = nowMs;
      setStatus(QStringLiteral("Scan paused. Resume to continue."));
    }
    return;
  }

  if (m_scanPauseState == ScanPauseState::Pausing && pauseAcknowledgement)
  {
    setScanPauseState(ScanPauseState::Paused);
  }
  else if (m_scanPauseState == ScanPauseState::Resuming && !pauseAcknowledgement)
  {
    // The worker protocol has no separate resume packet.  The first ordinary
    // progress packet after the resume request is its
    // acknowledgement; until then the button remains in Resuming state.
    setScanPauseState(ScanPauseState::Running);
  }

  const ScanPauseState pauseStateAtPacket = m_scanPauseState;
  const bool nonAuthoritativePacket = !progressPacket.activeDirectoryIssuesAuthoritative;
  const bool pausePacketWithoutBreakdown =
    pauseAcknowledgement && progressPacket.scopeProgress.isEmpty()
    && progressPacket.volumeProgress.isEmpty();
  const bool hasBreakdownPayload =
    !progressPacket.scopeProgress.isEmpty() || !progressPacket.volumeProgress.isEmpty();
  // The issue-count authority belongs to a different aggregate than the
  // durable discovery breakdown.  Prepared packets may therefore carry a
  // current durable scope/volume snapshot while deliberately withholding an
  // issue-count aggregate.  Packets opt into this independently via
  // directoriesSnapshotAuthoritative; a revision-zero packet (no committed
  // durable breakdown yet, or a direct in-process caller) is classified here.
  const bool unversionedBreakdownAuthoritative =
    progressPacket.durableBreakdownRevision == 0
    && (progressPacket.directoriesSnapshotAuthoritative
        || (!nonAuthoritativePacket
            && (hasBreakdownPayload || !pausePacketWithoutBreakdown))
        // An unversioned Prepared packet may be the first breakdown ever
        // observed.  Accept that one snapshot, but once a sample has been
        // recorded its unknown revision is no longer allowed to restamp or
        // replace it.
        || (nonAuthoritativePacket
            && m_scanBreakdownSampleElapsedMs < 0
            && hasBreakdownPayload));
  const bool breakdownAuthoritative =
    progressPacket.directoriesSnapshotAuthoritative || unversionedBreakdownAuthoritative;
  const bool breakdownContentChanged = !sameScanBreakdown(
    progressPacket.scopeProgress,
    progressPacket.volumeProgress,
    m_scanBreakdownSampleScopes,
    m_scanBreakdownSampleVolumes);
  const bool breakdownRevisionAccepted =
    breakdownAuthoritative
    && (progressPacket.durableBreakdownRevision > 0
          ? progressPacket.durableBreakdownRevision > m_scanBreakdownSampleRevision
          : m_scanBreakdownSampleRevision == 0
              && (m_scanBreakdownSampleElapsedMs < 0 || breakdownContentChanged));
  ScanPhase incomingPhase =
    progressPacket.phase == dedup::ScanPhase::Idle
      ? m_scanPhase
      : static_cast<ScanPhase>(static_cast<std::uint8_t>(progressPacket.phase));
  // Prepared rolling telemetry and a pause acknowledgement are not ordering
  // points for the active Head slot.  Keep the current phase while the scan
  // is active so a successor packet cannot make a commit/finalization boundary
  // appear to move backwards.  The existing durable-continuation
  // normalization below still maps an internal Finalizing packet to the
  // visible baseline state when appropriate.
  if ((nonAuthoritativePacket || pauseAcknowledgement)
      && m_scanPhase != ScanPhase::Idle)
  {
    incomingPhase = m_scanPhase;
  }
  // ScanWorker uses Finalizing internally to close one atomic durable take.
  // Its run() loop immediately redispatches the next take; only the terminal
  // QFuture completion enters AppController::onScanFinished().  Keep the UI
  // in its active baseline state so it neither claims finalization nor hides
  // useful cached-validation telemetry during that hand-off.
  if (
    m_scanning && incomingPhase == ScanPhase::Finalizing
    && isDurableFrontierContinuationStage(progressPacket.stage))
  {
    incomingPhase = ScanPhase::BaselineHashing;
  }
  // Directory counters are part of the durable discovery snapshot, not the
  // issue-count aggregate.  Unversioned arrays may still be accepted for
  // display, but without this explicit authority marker they cannot rewrite the global
  // frontier counters.
  const bool directorySnapshotAccepted =
    breakdownRevisionAccepted && progressPacket.directoriesSnapshotAuthoritative;
  const qint64 packetDirectoriesCompleted = directorySnapshotAccepted
                                               ? progressPacket.directoriesCompleted
                                               : m_directoriesCompleted;
  const qint64 packetDirectoriesPending = directorySnapshotAccepted
                                             ? progressPacket.directoriesPending
                                             : m_directoriesPending;
  applyScanState(
    incomingPhase,
    static_cast<ScanKind>(static_cast<std::uint8_t>(progressPacket.kind)),
    progressPacket.baselineCoverageComplete,
    packetDirectoriesCompleted,
    packetDirectoriesPending,
    progressPacket.changedFilesProcessed,
    progressPacket.changedFilesPending);
  // Prepared rolling-slot telemetry may still carry a valid newer durable
  // breakdown even when its issue-count aggregate is non-authoritative.  Use
  // the independent durable revision gate above; repeated/cached snapshots
  // never restamp the sample age, and an older revision cannot replace it.
  if (breakdownRevisionAccepted)
  {
    applyScanProgressBreakdown(progressPacket.scopeProgress, progressPacket.volumeProgress);
    m_scanBreakdownSampleElapsedMs = m_scanLifecycleTimer.isValid()
      ? qMax(m_scanElapsedMs, m_scanLifecycleTimer.elapsed()) : m_scanElapsedMs;
    m_scanBreakdownSampleOperationId = m_activeScanOperationId;
    m_scanBreakdownSampleEpoch = m_dataEpoch;
    m_scanBreakdownSampleRevision = progressPacket.durableBreakdownRevision;
    m_scanBreakdownSampleScopes = progressPacket.scopeProgress;
    m_scanBreakdownSampleVolumes = progressPacket.volumeProgress;
  }
  applyScanTelemetry(progressPacket);
  applyCurrentDirectoryProgress(
    std::move(progressPacket.currentDirectory),
    progressPacket.currentDirectoryEntriesProcessed,
    progressPacket.currentDirectoryFilesDiscovered);

  if ((m_scanPlannedTotalFinal || m_scanPlannedTotalProvisional)
      && m_scanPlannedTotal > 0 && scanDisplayCheckedKnown())
  {
    const double newProgress = qBound(
      0.0,
      static_cast<double>(scanDisplayChecked()) / static_cast<double>(m_scanPlannedTotal),
      1.0);
    if (!qFuzzyCompare(newProgress, m_progress))
    {
      m_progress = newProgress;
      if (m_scanProgressUiBatching)
      {
        m_scanProgressUiProgressPending = true;
      }
      else
      {
        emit progressChanged();
      }
    }
  }

  QString progressStatus;
  if (pauseStateAtPacket == ScanPauseState::Pausing)
  {
    // The worker may still publish an in-flight discovery packet after the
    // request.  Keep the request visible instead of replacing it with a
    // misleading discovery/hash status.
    progressStatus = QStringLiteral("Pausing...");
  }
  else if (pauseStateAtPacket == ScanPauseState::Paused)
  {
    progressStatus = QStringLiteral("Scan paused. Resume to continue.");
  }
  else if (pauseStateAtPacket == ScanPauseState::Resuming)
  {
    progressStatus = QStringLiteral("Resuming scan...");
  }
  else if (progressPacket.stage.isEmpty())
  {
    progressStatus = QStringLiteral("Scanning... %1 / %2")
                       .arg(progressPacket.processed)
                       .arg(progressPacket.total);
  }
  else if (progressPacket.total > 0)
  {
    progressStatus = QStringLiteral("%1 %2 / %3")
                       .arg(progressPacket.stage)
                       .arg(progressPacket.processed)
                       .arg(progressPacket.total);
  }
  else
  {
    progressStatus = progressPacket.stage;
  }
  if (m_scanProgressUiBatching)
  {
    m_scanProgressUiPendingStatus = std::move(progressStatus);
    m_scanProgressUiStatusPending = true;
  }
  else
  {
    setStatus(progressStatus);
  }

  noteCommittedResultsProgress(progressPacket);
  if (progressPacket.committedResultsAvailable || progressPacket.stageRowsCommitted > 0)
  {
    scheduleDatabaseStorageMetricsRefresh(true);
  }

  return;
}
