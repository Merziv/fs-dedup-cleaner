#include "AppController.h"
#include "AppControllerInternal.h"

#include "DbWriteCoordinator.h"
#include "Diagnostics.h"
#include "ResourceGovernor.h"
#include "SourceVolumeHealth.h"
#include "WorkScheduler.h"

#include <QtCore/QJsonObject>
#include <cstdlib>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using app_controller_internal::scanTerminationReasonName;
using app_controller_internal::scanCancellationOriginName;
using app_controller_internal::logScanDiagnosticEvent;

namespace {

constexpr qint64 kControlledShutdownForceExitDelayMs = 5'000;

QString shutdownWaitOwnerLabel(const AppController::ShutdownWaitOwner owner)
{
  switch (owner)
  {
    case AppController::ShutdownWaitOwner::Scan:
      return QStringLiteral("Scan");
    case AppController::ShutdownWaitOwner::ScanFinalization:
      return QStringLiteral("Scan finalization");
    case AppController::ShutdownWaitOwner::Trash:
      return QStringLiteral("Recycle Bin operation");
    case AppController::ShutdownWaitOwner::TrashRecovery:
      return QStringLiteral("Recycle Bin recovery");
    case AppController::ShutdownWaitOwner::DatabaseInitialization:
      return QStringLiteral("Database initialization");
    case AppController::ShutdownWaitOwner::DatabaseStorage:
      return QStringLiteral("Database storage operation");
    case AppController::ShutdownWaitOwner::ScanIndexReset:
      return QStringLiteral("Scan-index reset");
    case AppController::ShutdownWaitOwner::CacheVerification:
      return QStringLiteral("Full cache verification");
    case AppController::ShutdownWaitOwner::BackgroundMaintenance:
      return QStringLiteral("Background cache maintenance");
    case AppController::ShutdownWaitOwner::SelectedFiles:
      return QStringLiteral("Selected-file query");
    case AppController::ShutdownWaitOwner::SelectedLocation:
      return QStringLiteral("Location query");
    case AppController::ShutdownWaitOwner::DuplicateGroups:
      return QStringLiteral("Duplicate-group query");
    case AppController::ShutdownWaitOwner::BulkMark:
      return QStringLiteral("Bulk marking");
    case AppController::ShutdownWaitOwner::DirectoryIssues:
      return QStringLiteral("Directory-issue query");
    case AppController::ShutdownWaitOwner::ScopeRepair:
      return QStringLiteral("Scope repair");
    case AppController::ShutdownWaitOwner::SourceVolumeHealth:
      return QStringLiteral("Source-volume health probe");
    case AppController::ShutdownWaitOwner::Scheduler:
      return QStringLiteral("Filesystem workers");
    case AppController::ShutdownWaitOwner::DatabaseWriter:
      return QStringLiteral("Database writer");
    case AppController::ShutdownWaitOwner::None:
    default:
      return QStringLiteral("Application");
  }
}

}  // namespace

bool AppController::closeGuardRequired() const
{
  return !closeGuardReasons().isEmpty();
}

QStringList AppController::closeGuardReasons() const
{
  QStringList reasons;
  if (m_scanning || m_scanPaused || m_scanWatcher.isRunning())
  {
    reasons.append(QStringLiteral("A scan is running and validated work may still need saving."));
  }
  if (m_scanFinishing || m_partialPersistenceInProgress || m_scanResultsReloadPending)
  {
    reasons.append(QStringLiteral("Saved scan results are being finalized or reloaded."));
  }
  if (m_manualCacheVerification
      && (m_cacheVerificationState == CacheVerificationState::Preparing
          || m_cacheVerificationState == CacheVerificationState::Running
          || m_cacheVerificationState == CacheVerificationState::Pausing
          || m_cacheVerificationState == CacheVerificationState::Paused
          || m_cacheVerificationState == CacheVerificationState::Cancelling))
  {
    reasons.append(QStringLiteral(
      "Full cache verification is active or paused; its durable cursor must be preserved."));
  }
  if (m_trashOperationInProgress)
  {
    reasons.append(QStringLiteral("A recycle operation is verifying or moving files."));
  }
  if (m_trashRecoveryInProgress || m_trashHistoryAcknowledgementInProgress)
  {
    reasons.append(QStringLiteral("Trash recovery or acknowledgement is in progress."));
  }
  if (m_databaseInitializing || m_databaseInitWatcher.isRunning())
  {
    reasons.append(QStringLiteral("The database is starting or recovering."));
  }
  if (m_scanIndexResetInProgress || m_scanIndexResetWatcher.isRunning())
  {
    reasons.append(QStringLiteral("The scan index is being reset."));
  }
  if (m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending)
  {
    reasons.append(QStringLiteral("The confirmed scan-cache reset is reaching a safe boundary."));
  }
  if (databaseStorageOperationInProgress())
  {
    reasons.append(QStringLiteral("The database is being relocated or activated."));
  }
  if (storageMaintenanceInProgress())
  {
    reasons.append(QStringLiteral("Storage maintenance is stopping or rebuilding the cache."));
  }
  if (m_excludedScopePruneWatcher.isRunning() || m_excludedWorkRepairWatcher.isRunning())
  {
    reasons.append(QStringLiteral("Scope or exclusion changes are being applied."));
  }
  // Automatic cache cleanup is restartable and intentionally remains outside
  // the close guard.  Once the user confirms shutdown, the coordinator still
  // drains its reader, but an idle cleanup must not force a warning dialog.
  // Selected-file/location/group queries, bulk marking, directory-issue
  // readers, and source-volume health are read-only or restartable.  They are
  // still named blockers after the user confirms shutdown so their readers
  // can drain, but they must not make the initial close guard unnecessarily
  // modal.
  if (m_databaseCandidateWatcher.isRunning())
  {
    reasons.append(QStringLiteral("A database-location candidate is being validated."));
  }
  if (m_directoryIssueClearInProgress || m_directoryIssueClearWatcher.isRunning())
  {
    reasons.append(QStringLiteral("Directory issue history is being cleared."));
  }
  return reasons;
}

int AppController::shutdownPhase() const
{
  return static_cast<int>(m_shutdownPhase);
}

QString AppController::shutdownStatus() const
{
  return m_shutdownStatus;
}

bool AppController::shutdownReady() const
{
  return m_shutdownPhase == ShutdownPhase::Ready;
}

int AppController::shutdownWaitOwner() const
{
  return static_cast<int>(m_shutdownWaitOwner);
}

QString AppController::shutdownWaitOwnerLabel() const
{
  return ::shutdownWaitOwnerLabel(m_shutdownWaitOwner);
}

QStringList AppController::shutdownBlockerDetails() const
{
  return m_shutdownBlockerDetails;
}

qint64 AppController::shutdownElapsedMs() const
{
  if (m_shutdownElapsedTimer.isValid() && m_controlledShutdownRequested)
  {
    return qMax<qint64>(m_shutdownElapsedMs, m_shutdownElapsedTimer.elapsed());
  }
  return m_shutdownElapsedMs;
}

bool AppController::shutdownCancelAvailable() const
{
  return m_controlledShutdownRequested && !m_shutdownIrreversible
         && m_shutdownPhase != ShutdownPhase::Ready;
}

bool AppController::shutdownForceExitAvailable() const
{
  return m_controlledShutdownRequested && m_shutdownPhase != ShutdownPhase::Idle
         && m_shutdownPhase != ShutdownPhase::Ready
         && shutdownElapsedMs() >= kControlledShutdownForceExitDelayMs;
}

void AppController::requestApplicationExit()
{
  if (m_shutdownPhase != ShutdownPhase::Idle)
  {
    // A second close request while the coordinator is already stopping is
    // intentionally not allowed to enqueue another exit.  The stopping
    // dialog is kept authoritative by QML and exposes the reversible abort
    // action while the process still owns all of its resources.
    emit shutdownStateChanged();
    return;
  }
  emit exitRequested();
}

void AppController::beginControlledShutdown()
{
  if (m_shutdownPhase != ShutdownPhase::Idle)
  {
    return;
  }

  m_controlledShutdownRequested = true;
  m_shutdownIrreversible = false;
  m_shutdownWaitOwner = ShutdownWaitOwner::None;
  m_shutdownBlockerDetails.clear();
  m_shutdownElapsedMs = 0;
  m_shutdownElapsedTimer.start();
  // Retire any in-flight diagnostics result before the shutdown poll starts;
  // its reader lease is part of the safe drain and its eventual completion
  // must not republish a snapshot after the close request.
  ++m_storageDiagnosticsGeneration;
  m_storageDiagnosticsRefreshPending = false;
  if (m_storageDiagnosticsCancelToken != nullptr)
  {
    m_storageDiagnosticsCancelToken->store(true, std::memory_order_release);
  }
  setShutdownPhase(
    ShutdownPhase::Stopping,
    QStringLiteral("Stopping safely. Waiting for active work to reach a durable boundary..."));
  qCInfo(dedup::diagnostics::startup)
    << "Controlled shutdown requested; reversible shutdown window started";
  requestControlledShutdownCancellations();
  advanceControlledShutdown();
}

void AppController::cancelControlledShutdown()
{
  if (!m_controlledShutdownRequested || m_shutdownIrreversible
      || m_shutdownPhase == ShutdownPhase::Ready)
  {
    return;
  }

  m_controlledShutdownRequested = false;
  m_controlledShutdownTimer.stop();
  m_shutdownElapsedMs = shutdownElapsedMs();
  m_shutdownElapsedTimer.invalidate();
  m_shutdownWaitOwner = ShutdownWaitOwner::None;
  m_shutdownBlockerDetails.clear();

  // Cancellation requests already sent to workers are deliberately not
  // undone.  They must finish their normal durable boundaries before a new
  // scan can be admitted, but the user is free to keep the application open.
  if (m_scanning || m_scanWatcher.isRunning() || m_scanFinishing
      || m_partialPersistenceInProgress)
  {
    setScanStartState(
      ScanStartPhase::WaitingForResults,
      QStringLiteral("Waiting for the current scan cancellation to finish."));
    setStatus(QStringLiteral("Quit cancelled. The scan is still stopping."));
  }
  else
  {
    setScanStartState(ScanStartPhase::Idle);
    setStatus(QStringLiteral("Quit cancelled."));
  }
  setShutdownPhase(ShutdownPhase::Idle);
  // Shutdown cancelled the location index, and a cancelled result never clears its loading flag.
  if (m_selectedGroupLocationsLoading)
  {
    retrySelectedGroupLocations();
  }
  scheduleDatabaseStorageMetricsRefresh(true);
  qCInfo(dedup::diagnostics::startup)
    << "Controlled shutdown aborted before irreversible resource closure";
  emit shutdownStateChanged();
}

void AppController::forceApplicationExit()
{
  forceControlledShutdown();
}

void AppController::forceControlledShutdown()
{
  if (!shutdownForceExitAvailable())
  {
    return;
  }

  // This is deliberately the final, lock-free escape hatch. In particular,
  // do not log, flush diagnostics, emit signals, close writers, or run QObject
  // destruction here: any one of those operations may own the exact mutex or
  // native I/O wait that made controlled shutdown exceed its deadline.
  // Startup recovery owns WAL, partial-scan, and Trash-journal reconciliation.
  if (m_forceProcessTerminationForTesting)
  {
    m_forceProcessTerminationForTesting();
    return;
  }
#ifdef Q_OS_WIN
  static_cast<void>(::TerminateProcess(::GetCurrentProcess(), 0xE001U));
#else
  std::_Exit(EXIT_FAILURE);
#endif
}

void AppController::requestControlledShutdownCancellations()
{
  m_pendingBackgroundMaintenance = false;
  m_scanStartPendingAfterCleanup = false;
  m_scanStartRequestPending = false;
  m_scanStartRestartFromBeginning = false;
  m_scanStartDeferredForDatabaseReader = false;
  m_scanStartExpectedConfigurationDigest.clear();
  setScanStartState(ScanStartPhase::Blocked, QStringLiteral("The app is closing."));
  cancelDuplicateReconciliation();
  m_backgroundMaintenanceIdleTimer.stop();
  m_backgroundCleanupProgressTimer.stop();
  m_databaseStorageMetricsTimer.stop();
  m_databaseStorageMetricsStaleTimer.stop();

  if (m_scanning && m_scanControl)
  {
    const ScanControl::State state = m_scanControl->state();
    if (state == ScanControl::State::Running || state == ScanControl::State::CancelRequested)
    {
      m_scanControl->requestShutdown();
      const dedup::ScanTerminationReason terminationReason =
        m_scanControl->terminationReason();
      const dedup::ScanCancellationOrigin cancellationOrigin =
        m_scanControl->cancellationOrigin();
      setScanTermination(terminationReason, cancellationOrigin);
      if (!m_cancelScanDiagnosticPublished)
      {
        m_cancelScanDiagnosticPublished = true;
        QJsonObject fields;
        fields.insert(
          QStringLiteral("cancellation_origin"), scanCancellationOriginName(cancellationOrigin));
        fields.insert(
          QStringLiteral("termination_reason"),
          scanTerminationReasonName(terminationReason));
        logScanDiagnosticEvent(
          m_activeScanOperationId,
          m_activeScanSchedulingMode,
          QStringLiteral("scan_cancel_requested"),
          std::move(fields));
        // Once per scan: later 50 ms shutdown ticks must not overwrite the worker's step.
        setScanPauseState(ScanPauseState::Running);
        setScanPhase(ScanPhase::Cancelling);
        setScanCancellationStep(ScanCancellationStep::Requested);
        setStatus(QStringLiteral("Stopping the scan before closing..."));
      }
    }
  }
  if (m_trashOperationInProgress)
  {
    cancelMoveMarkedToTrash();
  }

  const auto cancel = [](const std::shared_ptr<std::atomic_bool>& token) {
    if (token)
    {
      token->store(true, std::memory_order_release);
    }
  };
  cancel(m_databaseInitCancelToken);
  cancel(m_databaseStorageCancelToken);
  cancel(m_storageDiagnosticsCancelToken);
  cancel(m_storageMaintenanceCancelToken);
  cancel(m_trashRecoveryCancelToken);
  if (m_manualCacheVerification
      && (m_cacheVerificationState == CacheVerificationState::Running
          || m_cacheVerificationState == CacheVerificationState::Preparing))
  {
    m_manualCacheVerificationPauseRequested = true;
    m_manualCacheVerificationCancelRequested = false;
    setCacheVerificationState(
      CacheVerificationState::Pausing,
      QStringLiteral("Saving a resumable verification boundary for application exit."));
  }
  cancel(m_duplicateReconciliationCancelToken);
  cancel(m_backgroundCleanupCancelToken);
  cancel(m_cacheHealthSummaryCancelToken);
  cancel(m_sourceVolumeHealthCancelToken);
  cancel(m_selectedFilesLoadCancelToken);
  cancel(m_selectedLocationIndexCancelToken);
  cancel(m_selectedLocationPageCancelToken);
  cancel(m_duplicateGroupsLoadCancelToken);
  cancel(m_partialResultsRefreshCancelToken);
  cancel(m_excludedScopePruneCancelToken);
  cancel(m_bulkMarkCancelToken);
  cancel(m_excludedWorkRepairCancelToken);
  cancel(m_directoryIssuesLoadCancelToken);
  cancel(m_directoryIssueCountCancelToken);
  cancel(m_directoryIssueExclusionPreviewCancelToken);
  cancel(m_directoryIssueClearCancelToken);
  cancel(m_directoryIssueRetryCancelToken);
  cancel(m_databaseCandidateCancelToken);
  if (m_databaseInitControl != nullptr)
  {
    m_databaseInitControl->requestShutdown();
  }
}

bool AppController::controlledShutdownWorkPending() const
{
  return m_scanning || m_scanFinishing || m_partialPersistenceInProgress
         || m_scanWatcher.isRunning() || m_trashOperationInProgress || m_trashRecoveryInProgress
         || m_trashMoveWatcher.isRunning() || m_trashRecoveryWatcher.isRunning()
         || m_databaseInitializing || m_databaseInitWatcher.isRunning()
         || m_scanIndexResetInProgress || m_scanIndexResetWatcher.isRunning()
         || m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending
         || m_databaseStorageWatcher.isRunning() || m_pendingDatabaseStorageActivation.has_value()
         || m_databaseStoragePhase != DatabaseStoragePhase::Idle
         || m_databaseStorageMetricsWatcher.isRunning()
         || m_databaseStorageMetricsCompletionPending
         || m_storageDiagnosticsWatcher.isRunning() || m_storageDiagnosticsLoading
         || m_storageMaintenanceWatcher.isRunning() || m_storageMaintenanceInProgress
         || m_manualCacheVerificationRunWatcher.isRunning()
         || (m_manualCacheVerification
             && (m_cacheVerificationState == CacheVerificationState::Preparing
                 || m_cacheVerificationState == CacheVerificationState::Running
                 || m_cacheVerificationState == CacheVerificationState::Pausing
                 || m_cacheVerificationState == CacheVerificationState::Cancelling))
         || m_excludedScopePruneWatcher.isRunning() || m_excludedWorkRepairWatcher.isRunning()
         || m_excludedWorkRepairCompletionPending
         || m_directoryIssueClearInProgress || m_directoryIssueClearWatcher.isRunning()
         || m_directoryIssueRetryInProgress || m_directoryIssueRetryWatcher.isRunning()
         || m_duplicateReconciliationWatcher.isRunning()
         || m_duplicateReconciliationCompletionPending
         || m_backgroundCleanupWatcher.isRunning() || m_backgroundCleanupInProgress
         || m_selectedFilesLoadWatcher.isRunning()
         || m_selectedFilesLoadCompletionPending
         || m_selectedLocationIndexWatcher.isRunning()
         || m_selectedLocationPageWatcher.isRunning()
         || m_selectedLocationIndexCompletionPending
         || m_selectedLocationPageCompletionPending
         || m_duplicateGroupsLoadWatcher.isRunning() || m_duplicateGroupsLoadCompletionPending
         || m_partialResultsRefreshWatcher.isRunning() || m_partialResultsRefreshCompletionPending
         || m_bulkMarkWatcher.isRunning()
         || m_directoryIssuesLoadWatcher.isRunning() || m_directoryIssueCountWatcher.isRunning()
         || m_directoryIssueExclusionPreviewWatcher.isRunning()
         || m_databaseCandidateWatcher.isRunning() || m_sourceVolumeHealthWatcher.isRunning()
         || m_sourceVolumeHealthCompletionPending;
}

void AppController::updateControlledShutdownDiagnostics()
{
  if (!m_controlledShutdownRequested)
  {
    return;
  }

  const ShutdownWaitOwner previousOwner = m_shutdownWaitOwner;
  const QStringList previousDetails = m_shutdownBlockerDetails;
  const qint64 previousElapsedMs = m_shutdownElapsedMs;
  if (m_shutdownElapsedTimer.isValid())
  {
    m_shutdownElapsedMs = qMax<qint64>(0, m_shutdownElapsedTimer.elapsed());
  }

  ShutdownWaitOwner owner = ShutdownWaitOwner::None;
  QStringList details;
  const auto add = [&](const ShutdownWaitOwner candidate, const QString& detail) {
    if (owner == ShutdownWaitOwner::None)
    {
      owner = candidate;
    }
    if (!detail.isEmpty() && !details.contains(detail))
    {
      details.append(detail);
    }
  };

  if (m_scanning || m_scanWatcher.isRunning())
  {
    add(ShutdownWaitOwner::Scan,
        QStringLiteral("The active scan is stopping at its next durable boundary."));
  }
  if (m_scanFinishing || m_partialPersistenceInProgress || m_scanResultsReloadPending)
  {
    add(ShutdownWaitOwner::ScanFinalization,
        QStringLiteral("Committed scan results are being finalized or reloaded."));
  }
  if (m_trashOperationInProgress || m_trashMoveWatcher.isRunning())
  {
    add(ShutdownWaitOwner::Trash,
        QStringLiteral("The Recycle Bin operation is completing its safety checks."));
  }
  if (m_trashRecoveryInProgress || m_trashRecoveryWatcher.isRunning()
      || m_trashHistoryAcknowledgementInProgress)
  {
    add(ShutdownWaitOwner::TrashRecovery,
        QStringLiteral("The Trash journal is being recovered or acknowledged."));
  }
  if (m_databaseInitializing || m_databaseInitWatcher.isRunning())
  {
    add(ShutdownWaitOwner::DatabaseInitialization,
        QStringLiteral("Database initialization or recovery is still active."));
  }
  if (m_databaseStorageWatcher.isRunning() || m_pendingDatabaseStorageActivation.has_value()
      || m_databaseStoragePhase != DatabaseStoragePhase::Idle)
  {
    add(ShutdownWaitOwner::DatabaseStorage,
        QStringLiteral("Database relocation or activation is at an atomic boundary."));
  }
  if (m_databaseCandidateWatcher.isRunning())
  {
    add(ShutdownWaitOwner::DatabaseStorage,
        QStringLiteral("Database-location validation is finishing safely."));
  }
  if (m_databaseStorageMetricsWatcher.isRunning()
      || m_databaseStorageMetricsCompletionPending)
  {
    add(ShutdownWaitOwner::DatabaseStorage,
        QStringLiteral("Database storage metrics are finishing their filesystem probe."));
  }
  if (m_storageDiagnosticsWatcher.isRunning() || m_storageDiagnosticsLoading)
  {
    add(ShutdownWaitOwner::DatabaseStorage,
        QStringLiteral("Storage diagnostics are closing their database reader."));
  }
  if (m_scanIndexResetInProgress || m_scanIndexResetWatcher.isRunning())
  {
    add(ShutdownWaitOwner::ScanIndexReset,
        QStringLiteral("The scan index reset is finishing safely."));
  }
  if (m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending)
  {
    add(ShutdownWaitOwner::ScanIndexReset,
        QStringLiteral("The confirmed scan-cache reset is draining readers before replacement."));
  }
  if (m_manualCacheVerificationRunWatcher.isRunning()
      || (m_manualCacheVerification
          && (m_cacheVerificationState == CacheVerificationState::Preparing
              || m_cacheVerificationState == CacheVerificationState::Running
              || m_cacheVerificationState == CacheVerificationState::Pausing
              || m_cacheVerificationState == CacheVerificationState::Cancelling)))
  {
    add(ShutdownWaitOwner::CacheVerification,
        QStringLiteral("Full cache verification is saving a resumable cursor."));
  }
  if (m_duplicateReconciliationWatcher.isRunning() || m_duplicateReconciliationCompletionPending)
    add(ShutdownWaitOwner::CacheVerification, QStringLiteral("Duplicate result checks are finishing safely."));
  if (m_backgroundCleanupWatcher.isRunning() || m_backgroundCleanupInProgress)
  {
    add(ShutdownWaitOwner::BackgroundMaintenance,
        QStringLiteral("Background cache maintenance is closing its reader."));
  }
  if (m_cacheHealthSummaryWatcher.isRunning())
  {
    add(ShutdownWaitOwner::BackgroundMaintenance,
        QStringLiteral("The cache-health summary reader is closing."));
  }
  if (m_selectedFilesLoadWatcher.isRunning() || m_selectedFilesLoadCompletionPending)
  {
    add(ShutdownWaitOwner::SelectedFiles,
        QStringLiteral("Selected-file results are closing their database reader."));
  }
  if (m_selectedLocationIndexWatcher.isRunning() || m_selectedLocationPageWatcher.isRunning()
      || m_selectedLocationIndexCompletionPending || m_selectedLocationPageCompletionPending)
  {
    add(ShutdownWaitOwner::SelectedLocation,
        QStringLiteral("Selected-location indexing or paging is being drained."));
  }
  if (m_duplicateGroupsLoadWatcher.isRunning() || m_duplicateGroupsLoadCompletionPending
      || m_partialResultsRefreshWatcher.isRunning() || m_partialResultsRefreshCompletionPending)
  {
    add(ShutdownWaitOwner::DuplicateGroups,
        QStringLiteral("Duplicate-group results are closing their database reader."));
  }
  if (m_bulkMarkWatcher.isRunning())
  {
    add(ShutdownWaitOwner::BulkMark,
        QStringLiteral("Bulk marking is finishing its read-only query."));
  }
  if (m_directoryIssuesLoadWatcher.isRunning()
      || m_directoryIssueCountWatcher.isRunning()
      || m_directoryIssueExclusionPreviewWatcher.isRunning()
      || m_directoryIssueClearWatcher.isRunning() || m_directoryIssueRetryWatcher.isRunning()
      || m_directoryIssueClearInProgress || m_directoryIssueRetryInProgress)
  {
    add(ShutdownWaitOwner::DirectoryIssues,
        QStringLiteral("Directory-issue data is being read or reconciled."));
  }
  if (m_excludedScopePruneWatcher.isRunning() || m_excludedWorkRepairWatcher.isRunning()
      || m_excludedWorkRepairCompletionPending)
  {
    add(ShutdownWaitOwner::ScopeRepair,
        QStringLiteral("Scope and exclusion repair is finishing its bounded writer batch."));
  }
  if (m_sourceVolumeHealthWatcher.isRunning() || m_sourceVolumeHealthCompletionPending)
  {
    add(ShutdownWaitOwner::SourceVolumeHealth,
        QStringLiteral("Source-volume health probing is still returning."));
  }
  if (m_shuttingDown)
  {
    add(ShutdownWaitOwner::DatabaseWriter,
        QStringLiteral("The database writer is draining its final atomic boundary."));
  }

  m_shutdownWaitOwner = owner;
  m_shutdownBlockerDetails = std::move(details);

  // The shutdown timer runs at a finer cadence than the UI needs.  Notify
  // only when the displayed second, owner, or blocker details change so the
  // elapsed-time label stays live without causing a QML update storm.
  if (previousElapsedMs / 1000 != m_shutdownElapsedMs / 1000
      || previousOwner != m_shutdownWaitOwner
      || previousDetails != m_shutdownBlockerDetails)
  {
    emit shutdownStateChanged();
  }
}

void AppController::setShutdownPhase(const ShutdownPhase phase, const QString& status)
{
  const QString effectiveStatus = status.isEmpty() ? m_shutdownStatus : status;
  if (m_shutdownPhase == phase && m_shutdownStatus == effectiveStatus)
  {
    return;
  }
  m_shutdownPhase = phase;
  m_shutdownStatus = effectiveStatus;
  emit shutdownStateChanged();
}

void AppController::advanceControlledShutdown()
{
  if (!m_controlledShutdownRequested || m_shutdownPhase == ShutdownPhase::Ready)
  {
    return;
  }

  requestControlledShutdownCancellations();
  updateControlledShutdownDiagnostics();

  // Once the ingress gate has been closed the operation cannot be safely
  // resumed.  Keep polling only the final writer boundary; importantly, do
  // not run the pre-close cancellation path again or present the operation as
  // abortable.
  if (m_shuttingDown)
  {
    const qint64 oldElapsedMs = m_shutdownElapsedMs;
    const bool oldForceAvailable = shutdownForceExitAvailable();
    if (m_shutdownElapsedTimer.isValid())
    {
      m_shutdownElapsedMs = qMax<qint64>(m_shutdownElapsedMs, m_shutdownElapsedTimer.elapsed());
    }
    const bool forceAvailable = shutdownForceExitAvailable();
    if (oldElapsedMs / 1000 != m_shutdownElapsedMs / 1000 || oldForceAvailable != forceAvailable)
    {
      emit shutdownStateChanged();
    }
    if (m_dbWriteCoordinator != nullptr
        && !m_dbWriteCoordinator->close(std::chrono::milliseconds(50)))
    {
      m_shutdownWaitOwner = ShutdownWaitOwner::DatabaseWriter;
      m_shutdownBlockerDetails = {
        QStringLiteral("The database writer is draining its final atomic boundary.")};
      QString status = QStringLiteral("Stopping safely. Waiting for the database writer to close.");
      if (shutdownForceExitAvailable())
      {
        status += QStringLiteral(" Force exit is available after confirmation.");
      }
      setShutdownPhase(ShutdownPhase::WaitingForAtomicBoundary, status);
      if (!m_controlledShutdownTimer.isActive())
      {
        m_controlledShutdownTimer.start();
      }
      return;
    }

    m_controlledShutdownTimer.stop();
    m_shutdownWaitOwner = ShutdownWaitOwner::None;
    m_shutdownBlockerDetails.clear();
    setShutdownPhase(ShutdownPhase::Ready, QStringLiteral("Safe to close."));
    emit controlledShutdownReady();
    return;
  }

  if (controlledShutdownWorkPending())
  {
    const QString owner = shutdownWaitOwnerLabel();
    QString status = owner == QStringLiteral("Application")
                       ? QStringLiteral(
                           "Stopping safely. Waiting for active work to reach a durable boundary...")
                       : QStringLiteral("Stopping safely. Waiting for %1 to reach a durable boundary...")
                           .arg(owner);
    if (shutdownForceExitAvailable())
    {
      status += QStringLiteral(" Force exit is available after confirmation.");
    }
    setShutdownPhase(
      ShutdownPhase::WaitingForAtomicBoundary,
      status);
    if (!m_controlledShutdownTimer.isActive())
    {
      m_controlledShutdownTimer.start();
    }
    return;
  }

  // Cache-health summaries are read-only and therefore do not trigger the
  // close guard. Once shutdown has been confirmed, still wait for the
  // coordinator lease to close before closing the writer/database.
  if (m_cacheHealthSummaryWatcher.isRunning())
  {
    setShutdownPhase(
      ShutdownPhase::WaitingForAtomicBoundary,
      QStringLiteral("Stopping safely. Closing the cache-health reader..."));
    if (!m_controlledShutdownTimer.isActive())
    {
      m_controlledShutdownTimer.start();
    }
    return;
  }

  // No watcher can now enqueue new writer work. Close the asynchronous ingress
  // before asking the single writer to drain and close its SQLite connection.
  m_controlledShutdownTimer.stop();
  m_shutdownIrreversible = true;
  setShutdownPhase(
    ShutdownPhase::IrreversibleClosing,
    QStringLiteral("Stopping safely. Closing worker admissions and preserving atomic state..."));
  m_shuttingDown = true;
  m_asyncCallbackGate->closed.store(true, std::memory_order_release);
  m_scanProgressMailbox->close();
  m_resourceGovernor->close();
  m_workScheduler->cancelPending();
  m_workScheduler->close();

  if (m_dbWriteCoordinator != nullptr
      && !m_dbWriteCoordinator->close(std::chrono::milliseconds(50)))
  {
    m_shutdownWaitOwner = ShutdownWaitOwner::DatabaseWriter;
    m_shutdownBlockerDetails = {
      QStringLiteral("The database writer is draining its final atomic boundary.")};
    QString status = QStringLiteral("Stopping safely. Waiting for the database writer to close.");
    if (shutdownForceExitAvailable())
    {
      status += QStringLiteral(" Force exit is available after confirmation.");
    }
    setShutdownPhase(
      ShutdownPhase::WaitingForAtomicBoundary,
      status);
    m_controlledShutdownTimer.start();
    return;
  }

  m_shutdownWaitOwner = ShutdownWaitOwner::None;
  m_shutdownBlockerDetails.clear();
  setShutdownPhase(ShutdownPhase::Ready, QStringLiteral("Safe to close."));
  emit controlledShutdownReady();
}
