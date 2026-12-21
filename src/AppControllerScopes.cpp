#include "AppController.h"
#include "AppControllerInternal.h"

#include "AppVariantListModel.h"
#include "DbWriteCoordinator.h"
#include "Diagnostics.h"
#include "DurableScanState.h"
#include "IntrinsicPathPolicy.h"
#include "MaintenanceService.h"
#include "PathUtils.h"
#include "ScopeRepository.h"

#include <QtConcurrent/QtConcurrent>
#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonObject>
#include <QtCore/QMetaObject>
#include <QtCore/QPointer>
#include <QtCore/QSet>
#include <QtCore/QSettings>
#include <QtCore/QStorageInfo>
#include <QtSql/QSqlDatabase>
#include <algorithm>
#include <utility>

using app_controller_internal::directoryIssueWriterRunner;
using app_controller_internal::logDirectoryIssueRecovery;
using app_controller_internal::clearContainer;
using app_controller_internal::appendApplicationDirectoryProtection;
using app_controller_internal::discoveryConfigurationForAuthorization;
using app_controller_internal::classifyApplicationScanConfiguration;
using app_controller_internal::countPhraseForStatus;

namespace {

constexpr qint64 kScanStartDirectoryIssueRecoveryBudgetMs = 3'000;

void applyHealthFromSourceVolumeStatus(QVariantMap& entry, const QVariantMap& volumeStatus)
{
  int healthState = static_cast<int>(dedup::SourceVolumeHealthState::Unknown);
  const QString stateStr = volumeStatus.value(QStringLiteral("sourceHealth")).toString();
  if (stateStr == QStringLiteral("healthy"))
  {
    healthState = static_cast<int>(dedup::SourceVolumeHealthState::Healthy);
  }
  else if (stateStr == QStringLiteral("warning"))
  {
    healthState = static_cast<int>(dedup::SourceVolumeHealthState::Warning);
  }
  else if (stateStr == QStringLiteral("unhealthy"))
  {
    healthState = static_cast<int>(dedup::SourceVolumeHealthState::Unhealthy);
  }
  entry.insert(QStringLiteral("healthState"), healthState);
  entry.insert(
    QStringLiteral("healthWarning"),
    volumeStatus.value(QStringLiteral("sourceWarning")).toString());
}

}  // namespace

bool AppController::deferScopeMutationDuringForegroundWork()
{
  if (m_scanIndexResetRequired || m_scanIndexResetInProgress)
  {
    setStatus(QStringLiteral("Confirm the one-time reset before changing folders."));
    return true;
  }

  if (m_trashOperationInProgress || m_trashRecoveryInProgress)
  {
    setStatus(QStringLiteral("Wait for the Recycle Bin move to finish first."));
    return true;
  }

  if (m_directoryIssueRetryInProgress || m_directoryIssueRetryWatcher.isRunning())
  {
    setStatus(QStringLiteral("Wait for folder repair to finish first."));
    return true;
  }

  if (
    m_scanning || m_scanFinishing || m_partialPersistenceInProgress || m_scanWatcher.isRunning()
    || m_scanStartPendingAfterCleanup || m_excludedWorkRepairWatcher.isRunning())
  {
  setStatus(QStringLiteral("Wait for the scan to stop before changing folders."));
    return true;
  }

  if (m_manualCacheVerification
      && (m_cacheVerificationState == CacheVerificationState::Preparing
          || m_cacheVerificationState == CacheVerificationState::Running
          || m_cacheVerificationState == CacheVerificationState::Pausing
          || m_cacheVerificationState == CacheVerificationState::Paused
          || m_cacheVerificationState == CacheVerificationState::Cancelling))
  {
    setStatus(QStringLiteral("Pause the saved results check before changing folders."));
    return true;
  }
  if (m_manualCacheVerification
      && (m_cacheVerificationState == CacheVerificationState::Interrupted
          || m_cacheVerificationState == CacheVerificationState::Completed
          || m_cacheVerificationState == CacheVerificationState::CompletedWithIssues))
  {
    m_cacheVerificationSavedRunCompatible = false;
    setCacheVerificationState(
      CacheVerificationState::Superseded,
      QStringLiteral("The saved verification was superseded by a scope change."));
  }

  if (m_backgroundMaintenanceIdleTimer.isActive())
  {
    m_backgroundMaintenanceIdleTimer.stop();
  }

  if (m_backgroundCleanupWatcher.isRunning() || m_backgroundCleanupRequested)
  {
    if (m_backgroundCleanupCancelToken)
    {
      m_backgroundCleanupCancelToken->store(true);
    }
    m_pendingBackgroundMaintenance = false;
    m_backgroundCleanupRequested = false;
    setBackgroundCleanupInfo(QStringLiteral("Cache cleanup stopping for scope change..."));
  }

  return false;
}

QStringList AppController::scopes() const
{
  return m_scopes;
}

QStringList AppController::excludedScopes() const
{
  return m_excludedScopes;
}

QStringList AppController::enabledScopes() const
{
  return m_enabledScopes;
}

QStringList AppController::enabledExcludedScopes() const
{
  return m_enabledExcludedScopes;
}

QStringList AppController::quarantinedScopes() const
{
  return m_quarantinedScopes;
}

QVariantMap AppController::scopeStorageInfo() const
{
  return m_scopeStorageInfo;
}

void AppController::refreshScopeStorageInfo()
{
  const quint64 generation = ++m_scopeStorageProbeGeneration;
  if (m_shuttingDown || m_controlledShutdownRequested)
  {
    return;
  }

  const QStringList scopes = m_scopes;
  if (scopes.isEmpty())
  {
    if (!m_scopeStorageInfo.isEmpty())
    {
      m_scopeStorageInfo.clear();
      emit scopeStorageInfoChanged();
    }
    return;
  }

  QPointer<AppController> controller(this);
  (void)QtConcurrent::run([controller, generation, scopes]() {
    QVariantMap probed;
    QSet<QString> seenRoots;
    for (const QString& scope : scopes)
    {
      const QString rootKey = dedup::SourceVolumeHealthProbe::normalizedRoot(scope);
      if (rootKey.isEmpty() || seenRoots.contains(rootKey))
      {
        continue;
      }
      seenRoots.insert(rootKey);

      const QStorageInfo storage(rootKey);
      const bool valid = storage.isValid() && storage.isReady();
      const qint64 totalBytes = valid ? qMax<qint64>(0, storage.bytesTotal()) : qint64{0};
      const qint64 freeBytes = valid ? qMax<qint64>(0, storage.bytesAvailable()) : qint64{0};
      const QString label = valid ? storage.name().trimmed() : QString();

      QVariantMap entry;
      entry.insert(QStringLiteral("label"), label);
      entry.insert(QStringLiteral("freeBytes"), freeBytes);
      entry.insert(QStringLiteral("totalBytes"), totalBytes);
      entry.insert(QStringLiteral("valid"), valid);
      entry.insert(
        QStringLiteral("healthState"),
        static_cast<int>(dedup::SourceVolumeHealthState::Unknown));
      entry.insert(QStringLiteral("healthWarning"), QString());
      probed.insert(rootKey, std::move(entry));
    }

    if (QCoreApplication* const app = QCoreApplication::instance())
    {
      QMetaObject::invokeMethod(
        app,
        [controller, generation, probed = std::move(probed)]() mutable {
          if (
            controller.isNull() || controller->m_shuttingDown
            || controller->m_controlledShutdownRequested
            || controller->m_scopeStorageProbeGeneration != generation)
          {
            return;
          }
          controller->applyScopeStorageProbeResult(std::move(probed));
        },
        Qt::QueuedConnection);
    }
  });
}

void AppController::applyScopeStorageProbeResult(QVariantMap probed)
{
  for (auto it = probed.begin(); it != probed.end(); ++it)
  {
    const auto statusIt = m_sourceVolumeStatusByRoot.constFind(it.key());
    if (statusIt != m_sourceVolumeStatusByRoot.cend())
    {
      QVariantMap entry = it.value().toMap();
      applyHealthFromSourceVolumeStatus(entry, statusIt.value());
      it.value() = std::move(entry);
    }
  }
  if (m_scopeStorageInfo != probed)
  {
    m_scopeStorageInfo = std::move(probed);
    emit scopeStorageInfoChanged();
  }
}

void AppController::mergeSourceVolumeHealthIntoScopeStorageInfo()
{
  if (m_scopeStorageInfo.isEmpty())
  {
    return;
  }
  bool changed = false;
  for (auto it = m_scopeStorageInfo.begin(); it != m_scopeStorageInfo.end(); ++it)
  {
    const auto statusIt = m_sourceVolumeStatusByRoot.constFind(it.key());
    if (statusIt == m_sourceVolumeStatusByRoot.cend())
    {
      continue;
    }
    QVariantMap entry = it.value().toMap();
    const QVariant oldState = entry.value(QStringLiteral("healthState"));
    const QVariant oldWarning = entry.value(QStringLiteral("healthWarning"));
    applyHealthFromSourceVolumeStatus(entry, statusIt.value());
    if (
      entry.value(QStringLiteral("healthState")) != oldState
      || entry.value(QStringLiteral("healthWarning")) != oldWarning)
    {
      it.value() = std::move(entry);
      changed = true;
    }
  }
  if (changed)
  {
    emit scopeStorageInfoChanged();
  }
}

void AppController::beginExcludedWorkRepairForScan()
{
  if (m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending
      || m_excludedWorkRepairWatcher.isRunning() || m_excludedWorkRepairCompletionPending)
  {
    return;
  }

  if (m_dbWriteCoordinator == nullptr || !m_dbWriteCoordinator->ready())
  {
    rejectScanStart(QStringLiteral(
      "Scan cannot start because the database writer is unavailable for excluded-work repair."));
    return;
  }

  constexpr int kExcludedWorkRepairBatchSize = 4096;
  const QByteArray expectedConfigurationDigest = m_scanStartExpectedConfigurationDigest;
  const quint64 requestGeneration = m_scanStartRequestGeneration;
  const quint64 requestDataEpoch = m_scanStartRequestDataEpoch;
  if (expectedConfigurationDigest.size() != 32)
  {
    rejectScanStart(QStringLiteral(
      "Scan cannot start because the current authorized scan configuration is unavailable."));
    return;
  }
  const std::shared_ptr<DbWriteCoordinator> coordinator = m_dbWriteCoordinator;
  const auto cancelToken = std::make_shared<std::atomic_bool>(false);
  m_excludedWorkRepairCancelToken = cancelToken;
  m_excludedWorkRepairCompletionPending = true;
  m_excludedWorkRepairError.clear();
  setStatus(QStringLiteral("Getting ready to scan..."));
  m_excludedWorkRepairWatcher.setFuture(
    QtConcurrent::run([
      coordinator,
      cancelToken,
      expectedConfigurationDigest,
      requestGeneration,
      requestDataEpoch]() {
      ExcludedWorkRepairControllerResult result;
      result.requestGeneration = requestGeneration;
      result.dataEpoch = requestDataEpoch;
      result.configurationDigest = expectedConfigurationDigest;
      try
      {
        if (cancelToken->load(std::memory_order_acquire))
        {
          result.errorMessage = QStringLiteral("Excluded scan-work repair was cancelled.");
          return result;
        }
        const auto resolution =
          coordinator
            ->submit([expectedConfigurationDigest](QSqlDatabase& database) {
              QString error;
              const auto resolved = dedup::DurableScanState::resolveExcludedWorkRepairSession(
                database, expectedConfigurationDigest, &error);
              return std::pair{resolved, error};
            })
            .get();
        if (!resolution.first.has_value())
        {
          result.errorMessage =
            resolution.second.isEmpty()
              ? QStringLiteral("The current scan configuration could not be matched to a durable session.")
              : resolution.second;
          return result;
        }
        if (resolution.first->status == dedup::ExcludedWorkRepairSessionStatus::NotApplicable)
        {
          result.notApplicable = true;
          return result;
        }
        if (!resolution.first->ready())
        {
          result.errorMessage = resolution.first->detail.isEmpty()
                                  ? QStringLiteral(
                                      "The current scan configuration has no unambiguous repair session.")
                                  : resolution.first->detail;
          return result;
        }
        const qint64 sessionId = resolution.first->session->id;
        result.sessionId = sessionId;
        if (!cancelToken->load(std::memory_order_acquire))
        {
          const auto repair =
            coordinator
              ->submit([sessionId, expectedConfigurationDigest](QSqlDatabase& database) {
                QString error;
                const auto repaired = dedup::DurableScanState::repairExcludedWork(
                  database,
                  sessionId,
                  expectedConfigurationDigest,
                  kExcludedWorkRepairBatchSize,
                  &error);
                return std::pair{repaired, error};
              })
              .get();
          if (!repair.first.has_value())
          {
            result.errorMessage =
              repair.second.isEmpty()
                ? QStringLiteral("Excluded scan work could not be repaired safely.")
                : repair.second;
            return result;
          }
          result.rowsRetired += repair.first->rowsRetired;
          result.excludedWorkMoreRemaining = repair.first->moreRemaining;
        }

        // Re-probe archived directory issues within a bounded time budget.
        // Probes run on this worker thread, never on the writer; each pass
        // visits a row once and rotates still-failing rows to the back, so a
        // large archive drains across dispatches without delaying a scan.
        if (!cancelToken->load(std::memory_order_acquire))
        {
          dedup::DirectoryIssueRecoveryPass pass;
          QString recoveryError;
          const auto recovered = dedup::DurableScanState::recoverDirectoryIssues(
            directoryIssueWriterRunner(coordinator),
            sessionId,
            pass,
            {},
            dedup::DirectoryIssueRecoveryBudget{
              .batchRows = 64, .maximumElapsedMs = kScanStartDirectoryIssueRecoveryBudgetMs},
            [cancelToken]() { return cancelToken->load(std::memory_order_acquire); },
            &recoveryError);
          if (!recovered.has_value())
          {
            result.errorMessage =
              recoveryError.isEmpty()
                ? QStringLiteral("Directory issue recovery could not be completed safely.")
                : recoveryError;
          }
          else
          {
            logDirectoryIssueRecovery(QStringLiteral("scan_start"), *recovered);
            result.directoryIssuesRetried = recovered->retried - recovered->replaced;
            result.directoryIssuesReplaced = recovered->replaced;
            result.directoryIssuesMissing = recovered->missing;
            result.directoryIssuesSuperseded = recovered->superseded;
            result.directoryIssuesMoreRemaining = recovered->moreRemaining;
            result.directoryIssueCircuitScopes = recovered->circuitBrokenScopes;
            result.directoryIssueUnavailableScopes = recovered->unavailableScopes;
          }
        }
      }
      catch (const std::exception& error)
      {
        result.errorMessage = QString::fromUtf8(error.what());
      }
      return result;
    }));
  emit shutdownStateChanged();
}

void AppController::onExcludedWorkRepairFinished()
{
  const ExcludedWorkRepairControllerResult result = m_excludedWorkRepairWatcher.result();
  m_excludedWorkRepairCancelToken.reset();
  m_excludedWorkRepairCompletionPending = false;
  if (m_shuttingDown || m_scanCacheResetDrainActive
      || m_scanCacheResetReinitializationPending)
  {
    // The watcher and cancellation token are settled before this guard.  A
    // reset must discard any repair result and leave no queued scan-start
    // continuation that could write to the replacement cache.
    m_scanStartRequestPending = false;
    m_scanStartRestartFromBeginning = false;
    m_scanStartPendingAfterCleanup = false;
    m_excludedWorkRepairReadySessionId = 0;
    m_excludedWorkRepairReadyDigest.clear();
    m_directoryIssueRecoveryReadySessionId = 0;
    m_excludedWorkRepairError.clear();
    return;
  }
  if (result.directoryIssuesMissing + result.directoryIssuesReplaced > 0
      || !result.errorMessage.isEmpty())
  {
    // Missing or replaced directories prune cached files without a group
    // report; a failed pass may have committed such a batch before failing.
    invalidateGroupsSummary();
  }
  if (
    result.requestGeneration != m_scanStartRequestGeneration
    || result.dataEpoch != m_scanStartRequestDataEpoch || result.dataEpoch != m_dataEpoch
    || result.configurationDigest != m_scanStartExpectedConfigurationDigest
    || result.configurationDigest.size() != 32)
  {
    m_scanStartRequestPending = false;
    m_scanStartRestartFromBeginning = false;
    m_scanStartPendingAfterCleanup = false;
    m_excludedWorkRepairReadySessionId = 0;
    m_excludedWorkRepairReadyDigest.clear();
    m_directoryIssueRecoveryReadySessionId = 0;
    m_excludedWorkRepairError.clear();
    setScanStartState(
      ScanStartPhase::Blocked,
      QStringLiteral("Scan configuration changed while excluded work was being checked."));
    setStatus(QStringLiteral("Scan settings changed. Start the scan again."));
    requestDirectoryIssueCountRefresh();
    refreshIdleScanContract();
    return;
  }
  if (!result.errorMessage.isEmpty())
  {
    m_scanStartRequestPending = false;
    m_scanStartRestartFromBeginning = false;
    m_scanStartPendingAfterCleanup = false;
    m_excludedWorkRepairReadySessionId = 0;
    m_excludedWorkRepairReadyDigest.clear();
    m_directoryIssueRecoveryReadySessionId = 0;
    m_excludedWorkRepairError = result.errorMessage;
    setScanStartState(
      ScanStartPhase::Blocked,
      QStringLiteral("Excluded scan-work repair was rejected: %1").arg(result.errorMessage));
    qCWarning(dedup::diagnostics::scan).noquote()
      << "Scan cannot start because excluded scan work could not be repaired:"
      << result.errorMessage;
    setStatus(QStringLiteral("Couldn't prepare the scan. Try again."));
    requestDirectoryIssueCountRefresh();
    refreshIdleScanContract();
    return;
  }

  if (result.excludedWorkMoreRemaining)
  {
    if (!m_scanStartRequestPending)
    {
      setScanStartState(ScanStartPhase::Idle);
      return;
    }
    setScanStartState(
      ScanStartPhase::Repairing,
      QStringLiteral("Repairing excluded scan work; more bounded work remains."));
    setStatus(QStringLiteral("Getting ready to scan..."));
    QMetaObject::invokeMethod(
      this,
      &AppController::beginExcludedWorkRepairForScan,
      Qt::QueuedConnection);
    return;
  }

  m_excludedWorkRepairReadyDigest = result.configurationDigest;
  m_excludedWorkRepairError.clear();
  requestDirectoryIssueCountRefresh();
  refreshIdleScanContract();
  // A not-applicable result is authoritative for the requested digest, but
  // deliberately has no matching durable session id.  During a configuration
  // change the controller may still expose the newest session from the old
  // digest, so recording result.sessionId (zero) would make every deferred
  // retry look stale and repeat repair forever.  Anchor this safe no-session
  // proof to the session view refreshed above.  A real repair result keeps its
  // durable session id so a replacement racing the callback is rejected by
  // the next preflight.
  const qint64 readySessionId = result.notApplicable
                                  ? m_directoryIssueSessionId
                                  : result.sessionId;
  m_excludedWorkRepairReadySessionId = readySessionId;
  m_directoryIssueRecoveryReadySessionId = readySessionId;
  if (result.notApplicable)
  {
    setScanStartState(ScanStartPhase::Dispatching);
    setStatus(QStringLiteral("Starting scan..."));
  }
  else
  {
    QStringList parts;
    if (result.rowsRetired > 0)
    {
      parts.push_back(
        QStringLiteral("repaired %1 excluded row(s)").arg(formatCountForUi(result.rowsRetired)));
    }
    if (result.directoryIssuesMissing > 0)
    {
      parts.push_back(QStringLiteral("dropped %1 issue(s) for folders that no longer exist")
                        .arg(formatCountForUi(result.directoryIssuesMissing)));
    }
    if (result.directoryIssuesReplaced > 0)
    {
      parts.push_back(QStringLiteral("rescanning %1 replaced folder(s)")
                        .arg(formatCountForUi(result.directoryIssuesReplaced)));
    }
    if (result.directoryIssuesSuperseded > 0)
    {
      parts.push_back(QStringLiteral("closed %1 outdated issue(s)")
                        .arg(formatCountForUi(result.directoryIssuesSuperseded)));
    }
    if (result.directoryIssuesRetried > 0)
    {
      parts.push_back(QStringLiteral("requeued %1 directory issue(s)")
                        .arg(formatCountForUi(result.directoryIssuesRetried)));
    }
    if (!result.directoryIssueUnavailableScopes.isEmpty())
    {
      parts.push_back(
        QStringLiteral("%1 scan location(s) were unreachable, so their issues stay active")
          .arg(result.directoryIssueUnavailableScopes.size()));
    }
    if (!result.directoryIssueCircuitScopes.isEmpty())
    {
      parts.push_back(
        QStringLiteral("automatic retry paused after 16 identical failures in %1 location(s)")
          .arg(result.directoryIssueCircuitScopes.size()));
    }
    if (result.directoryIssuesMoreRemaining)
    {
      parts.push_back(QStringLiteral("more issues will be checked before the next scan"));
    }
    if (parts.isEmpty())
    {
      setStatus(
        QStringLiteral("Starting scan..."));
    }
    else
    {
      QString summary = parts.join(QStringLiteral("; "));
      summary[0] = summary.at(0).toUpper();
      qCInfo(dedup::diagnostics::scan).noquote() << summary;
      const qsizetype unreachableFolders = result.directoryIssueUnavailableScopes.size();
      setStatus(
        unreachableFolders > 0
          ? QStringLiteral("Starting scan. %1 couldn't be reached.")
              .arg(countPhraseForStatus(unreachableFolders, QStringLiteral("folder"),
                                        QStringLiteral("folders")))
          : QStringLiteral("Starting scan..."));
    }
  }
  QPointer<AppController> controller(this);
  QMetaObject::invokeMethod(
    this,
    [controller]() {
      if (controller != nullptr)
      {
        controller->continuePendingScanStart();
      }
    },
    Qt::QueuedConnection);
}

void AppController::addScope(const QString& path)
{
  if (!ensureDatabaseReady(
        QStringLiteral("Wait for saved scan data to load before changing folders.")))
  {
    return;
  }
  if (deferScopeMutationDuringForegroundWork())
  {
    return;
  }

  const QString normalized = canonicalScopePath(path);
  if (normalized.isEmpty())
  {
    setStatus(QStringLiteral("That folder can't be found or opened."));
    return;
  }
  if (dedup::isIntrinsicProtectedRootFilesystemPath(dedup::nativePath(normalized), true))
  {
    setStatus(QStringLiteral("That folder is protected and can't be scanned."));
    return;
  }

  const dedup::ScopeAuthorizationResult newAuthorization = authorizeScopes(
    QVector<dedup::PersistedScope>{{dedup::PersistedScopeKind::Included, normalized}}, m_dataEpoch, true);
  if (!newAuthorization.allAuthorized() || newAuthorization.authorizedScopes().empty())
  {
    setStatus(QStringLiteral("That folder can't be added. Choose a regular folder."));
    return;
  }

  bool removedNestedScopes = false;
  QStringList updatedScopes;
  updatedScopes.reserve(m_scopes.size() + 1);
  for (const QString& existing : m_scopes)
  {
    const dedup::ScopeAuthorizationResult existingAuthorization = authorizeScopes(
      QVector<dedup::PersistedScope>{{dedup::PersistedScopeKind::Included, existing}}, m_dataEpoch, true);
    if (existingAuthorization.allAuthorized() && !existingAuthorization.authorizedScopes().empty())
    {
      if (dedup::authorizedScopePhysicallyContains(
            existingAuthorization.authorizedScopes().front(),
            newAuthorization.authorizedScopes().front()))
      {
        qCInfo(dedup::diagnostics::scan).noquote() << "Scope is already covered by:" << existing;
        setStatus(QStringLiteral("That folder is already included."));
        return;
      }
      if (dedup::authorizedScopePhysicallyContains(
            newAuthorization.authorizedScopes().front(),
            existingAuthorization.authorizedScopes().front()))
      {
        removedNestedScopes = true;
        continue;
      }
    }
    updatedScopes.push_back(existing);
  }
  updatedScopes.push_back(normalized);

  std::sort(updatedScopes.begin(), updatedScopes.end(), [](const QString& lhs, const QString& rhs) {
    return lhs.compare(rhs, Qt::CaseSensitive) < 0;
  });

  updatedScopes.erase(
    std::unique(
      updatedScopes.begin(),
      updatedScopes.end(),
      [](const QString& lhs, const QString& rhs) {
        return lhs.compare(rhs, Qt::CaseSensitive) == 0;
      }),
    updatedScopes.end());

  if (updatedScopes == m_scopes)
  {
    return;
  }

  QStringList updatedEnabledScopes;
  updatedEnabledScopes.reserve(updatedScopes.size());
  for (const QString& scope : std::as_const(updatedScopes))
  {
    if (scope == normalized || m_enabledScopes.contains(scope, Qt::CaseSensitive))
    {
      updatedEnabledScopes.push_back(scope);
    }
  }

  if (!advanceDataEpoch())
  {
    return;
  }
  if (!persistScopes(updatedScopes))
  {
    return;
  }
  m_scopes = updatedScopes;
  m_enabledScopes = updatedEnabledScopes;
  refreshScopeAuthorizationHealth();
  emit scopesChanged();
  emit enabledScopesChanged();
  clearGroupFileCaches(true);

  refreshGroupsAfterEffectiveScopeMutation();

  if (removedNestedScopes)
  {
    setStatus(QStringLiteral("Folder added. Folders inside it were merged."));
  }
  else
  {
    setStatus(QStringLiteral("Folder added."));
  }
  scheduleBackgroundMaintenance();
}

void AppController::addScopeUrl(const QUrl& folderUrl)
{
  addScope(folderUrl.toLocalFile());
}

void AppController::addExcludedScope(const QString& path)
{
  if (!ensureDatabaseReady(
        QStringLiteral("Wait for saved scan data to load before changing folders.")))
  {
    return;
  }

  if (deferScopeMutationDuringForegroundWork())
  {
    return;
  }

  const QString normalized = canonicalScopePath(path);
  if (normalized.isEmpty())
  {
    setStatus(QStringLiteral("That folder can't be found or opened."));
    return;
  }
  if (dedup::isIntrinsicProtectedRootFilesystemPath(dedup::nativePath(normalized), true))
  {
    setStatus(QStringLiteral("That folder is protected and already skipped."));
    return;
  }

  const dedup::ScopeAuthorizationResult newAuthorization = authorizeScopes(
    QVector<dedup::PersistedScope>{{dedup::PersistedScopeKind::Excluded, normalized}}, m_dataEpoch, true);
  if (!newAuthorization.allAuthorized() || newAuthorization.authorizedScopes().empty())
  {
    setStatus(QStringLiteral("That folder can't be skipped. Choose a regular folder."));
    return;
  }

  bool coveredByIncludedScope = false;
  for (const QString& includeScope : m_scopes)
  {
    if (dedup::pathContains(includeScope, normalized))
    {
      coveredByIncludedScope = true;
      break;
    }
  }

  if (!coveredByIncludedScope)
  {
    setStatus(QStringLiteral("A skipped folder must be inside a scanned folder."));
    return;
  }

  for (const QString& existing : m_excludedScopes)
  {
    if (dedup::pathContains(existing, normalized))
    {
      qCInfo(dedup::diagnostics::scan).noquote()
        << "Excluded scope is already covered by:" << existing;
      setStatus(QStringLiteral("That folder is already skipped."));
      return;
    }
  }

  bool removedNestedScopes = false;
  QStringList updatedExcludedScopes;
  updatedExcludedScopes.reserve(m_excludedScopes.size() + 1);
  for (const QString& existing : m_excludedScopes)
  {
    if (dedup::pathContains(normalized, existing))
    {
      removedNestedScopes = true;
      continue;
    }
    updatedExcludedScopes.push_back(existing);
  }
  updatedExcludedScopes.push_back(normalized);

  std::sort(
    updatedExcludedScopes.begin(),
    updatedExcludedScopes.end(),
    [](const QString& lhs, const QString& rhs) { return lhs.compare(rhs, Qt::CaseSensitive) < 0; });

  updatedExcludedScopes.erase(
    std::unique(
      updatedExcludedScopes.begin(),
      updatedExcludedScopes.end(),
      [](const QString& lhs, const QString& rhs) {
        return lhs.compare(rhs, Qt::CaseSensitive) == 0;
      }),
    updatedExcludedScopes.end());

  if (updatedExcludedScopes == m_excludedScopes)
  {
    return;
  }

  QStringList updatedEnabledExcludedScopes;
  updatedEnabledExcludedScopes.reserve(updatedExcludedScopes.size());
  for (const QString& scope : std::as_const(updatedExcludedScopes))
  {
    if (scope == normalized || m_enabledExcludedScopes.contains(scope, Qt::CaseSensitive))
    {
      updatedEnabledExcludedScopes.push_back(scope);
    }
  }

  if (!advanceDataEpoch())
  {
    return;
  }
  if (!persistExcludedScopes(updatedExcludedScopes))
  {
    return;
  }

  m_excludedScopes = updatedExcludedScopes;
  m_enabledExcludedScopes = updatedEnabledExcludedScopes;
  retainConfiguredLocatorOnlyExclusions();
  refreshScopeAuthorizationHealth();
  emit excludedScopesChanged();
  emit enabledExcludedScopesChanged();
  clearGroupFileCaches(true);
  clearGroupMarkStateCache(true);

  refreshGroupsAfterEffectiveScopeMutation();
  startExcludedScopeCachePrune({normalized});

  QString statusMessage;
  if (removedNestedScopes)
  {
    statusMessage = QStringLiteral("Folder will be skipped. Skipped folders inside it were merged.");
  }
  else
  {
    statusMessage = QStringLiteral("Folder will be skipped.");
  }
  setStatus(statusMessage);
  scheduleBackgroundMaintenance();
}

void AppController::addExcludedScopeUrl(const QUrl& folderUrl)
{
  addExcludedScope(folderUrl.toLocalFile());
}

void AppController::removeScope(const QString& path)
{
  if (!ensureDatabaseReady(
        QStringLiteral("Wait for saved scan data to load before changing folders.")))
  {
    return;
  }

  if (deferScopeMutationDuringForegroundWork())
  {
    return;
  }

  const QString normalized = canonicalScopePath(path);
  const QString compareTarget = normalized.isEmpty() ? path : normalized;

  QStringList updatedScopes = m_scopes;
  const auto oldSize = updatedScopes.size();
  updatedScopes.erase(
    std::remove_if(
      updatedScopes.begin(),
      updatedScopes.end(),
      [&](const QString& scope) { return scope == compareTarget; }),
    updatedScopes.end());

  if (updatedScopes.size() == oldSize)
  {
    return;
  }

  QStringList updatedEnabledScopes;
  updatedEnabledScopes.reserve(updatedScopes.size());
  for (const QString& scope : std::as_const(updatedScopes))
  {
    if (m_enabledScopes.contains(scope, Qt::CaseSensitive))
    {
      updatedEnabledScopes.push_back(scope);
    }
  }

  bool excludedChanged = false;
  QStringList retainedExcludedScopes;
  retainedExcludedScopes.reserve(m_excludedScopes.size());
  const auto isMissingScope = [](const dedup::ScopeAuthorizationResult& auth) {
    return auth.completion == dedup::ScopeAuthorizationCompletion::Completed
           && auth.authorizedScopes().empty() && auth.quarantinedScopes.size() == 1
           && auth.quarantinedScopes.constFirst().reason
                == dedup::ScopeQuarantineReason::MissingPath;
  };
  std::vector<dedup::ScopeAuthorizationResult> includeAuthorizations;
  includeAuthorizations.reserve(static_cast<std::size_t>(updatedScopes.size()));
  QStringList missingIncludedScopes;
  if (!m_excludedScopes.isEmpty())
  {
    for (const QString& includeScope : std::as_const(updatedScopes))
    {
      dedup::ScopeAuthorizationResult authorization = authorizeScopes(
        QVector<dedup::PersistedScope>{{dedup::PersistedScopeKind::Included, includeScope}},
        m_dataEpoch, true);
      if (authorization.allAuthorized() && authorization.authorizedScopes().size() == 1)
      {
        includeAuthorizations.push_back(std::move(authorization));
      }
      else if (isMissingScope(authorization))
      {
        missingIncludedScopes.push_back(includeScope);
      }
      else
      {
        setStatus(QStringLiteral("Couldn't remove the folder. Try again."));
        return;
      }
    }
  }
  std::optional<dedup::ScopeAuthorizationResult> removedScopeAuthorization;
  const auto removedScopePhysicallyContainedInRetained = [&]() -> PhysicalContainment {
    if (includeAuthorizations.empty())
    {
      return PhysicalContainment::NotContained;
    }
    if (!removedScopeAuthorization.has_value())
    {
      removedScopeAuthorization.emplace(authorizeScopes(
        QVector<dedup::PersistedScope>{{dedup::PersistedScopeKind::Included, compareTarget}},
        m_dataEpoch, true));
    }
    if (isMissingScope(*removedScopeAuthorization))
    {
      return PhysicalContainment::NotContained;
    }
    if (
      !removedScopeAuthorization->allAuthorized()
      || removedScopeAuthorization->authorizedScopes().size() != 1)
    {
      return PhysicalContainment::Indeterminate;
    }
    for (const dedup::ScopeAuthorizationResult& includeAuthorization : includeAuthorizations)
    {
      const PhysicalContainment containment =
        authorizedPhysicalContainment(includeAuthorization, *removedScopeAuthorization);
      if (containment == PhysicalContainment::Indeterminate)
      {
        return PhysicalContainment::Indeterminate;
      }
      if (containment == PhysicalContainment::Contained)
      {
        return PhysicalContainment::Contained;
      }
    }
    return PhysicalContainment::NotContained;
  };
  for (const QString& excludedPath : m_excludedScopes)
  {
    if (const auto* locatorOnly = locatorOnlyExclusionForPath(excludedPath))
    {
      const QString anchorKey =
        dedup::normalizePathForCompare(locatorOnly->anchorScope);
      const bool anchorRetained = std::ranges::any_of(
        updatedScopes, [&anchorKey](const QString& scope) {
          return dedup::normalizePathForCompare(scope) == anchorKey;
        });
      if (anchorRetained)
      {
        retainedExcludedScopes.push_back(excludedPath);
      }
      else
      {
        excludedChanged = true;
      }
      continue;
    }
    bool stillCovered = false;
    const dedup::ScopeAuthorizationResult excludedAuthorization = authorizeScopes(
      QVector<dedup::PersistedScope>{{dedup::PersistedScopeKind::Excluded, excludedPath}},
      m_dataEpoch, true);
    if (isMissingScope(excludedAuthorization))
    {
      const bool lexicallyUnderRetained = std::ranges::any_of(
        updatedScopes, [&excludedPath](const QString& includeScope) {
          return dedup::pathContains(includeScope, excludedPath);
        });
      if (lexicallyUnderRetained)
      {
        stillCovered = true;
      }
      else if (updatedScopes.isEmpty())
      {
        stillCovered = false;
      }
      else if (!dedup::pathContains(compareTarget, excludedPath))
      {
        stillCovered = true;
      }
      else
      {
        const PhysicalContainment removedContainment = removedScopePhysicallyContainedInRetained();
        if (removedContainment == PhysicalContainment::Indeterminate)
        {
          setStatus(QStringLiteral("Couldn't remove the folder. Try again."));
          return;
        }
        stillCovered = removedContainment == PhysicalContainment::Contained;
      }
    }
    else if (
      !excludedAuthorization.allAuthorized()
      || excludedAuthorization.authorizedScopes().size() != 1)
    {
      setStatus(QStringLiteral("Couldn't remove the folder. Try again."));
      return;
    }
    else
    {
      for (const dedup::ScopeAuthorizationResult& includeAuthorization : includeAuthorizations)
      {
        const PhysicalContainment containment =
          authorizedPhysicalContainment(includeAuthorization, excludedAuthorization);
        if (containment == PhysicalContainment::Indeterminate)
        {
          setStatus(QStringLiteral("Couldn't remove the folder. Try again."));
          return;
        }
        if (containment == PhysicalContainment::Contained)
        {
          stillCovered = true;
        }
      }
      if (!stillCovered)
      {
        stillCovered = std::ranges::any_of(
          missingIncludedScopes, [&excludedPath](const QString& missingInclude) {
            return dedup::pathContains(missingInclude, excludedPath);
          });
      }
    }

    if (stillCovered)
    {
      retainedExcludedScopes.push_back(excludedPath);
    }
    else
    {
      excludedChanged = true;
    }
  }

  if (!advanceDataEpoch())
  {
    return;
  }
  if (!persistScopeConfiguration(updatedScopes, retainedExcludedScopes))
  {
    return;
  }
  if (excludedChanged)
  {
    m_excludedScopes = retainedExcludedScopes;
    retainConfiguredLocatorOnlyExclusions();
    QStringList retainedEnabledExcludedScopes;
    retainedEnabledExcludedScopes.reserve(retainedExcludedScopes.size());
    for (const QString& excludedPath : std::as_const(retainedExcludedScopes))
    {
      if (m_enabledExcludedScopes.contains(excludedPath, Qt::CaseSensitive))
      {
        retainedEnabledExcludedScopes.push_back(excludedPath);
      }
    }
    m_enabledExcludedScopes = retainedEnabledExcludedScopes;
    emit excludedScopesChanged();
    emit enabledExcludedScopesChanged();
  }

  m_scopes = updatedScopes;
  m_enabledScopes = updatedEnabledScopes;
  refreshScopeAuthorizationHealth();
  emit scopesChanged();
  emit enabledScopesChanged();
  clearGroupFileCaches(true);
  clearGroupMarkStateCache(true);

  refreshGroupsAfterEffectiveScopeMutation();
  setStatus(QStringLiteral("Folder removed."));
  scheduleBackgroundMaintenance();
}

void AppController::removeExcludedScope(const QString& path)
{
  if (!ensureDatabaseReady(
        QStringLiteral("Wait for saved scan data to load before changing folders.")))
  {
    return;
  }

  if (deferScopeMutationDuringForegroundWork())
  {
    return;
  }

  const QString normalized = canonicalScopePath(path);
  const QString compareTarget = normalized.isEmpty() ? path : normalized;

  QStringList updatedExcludedScopes = m_excludedScopes;
  const auto oldSize = updatedExcludedScopes.size();
  updatedExcludedScopes.erase(
    std::remove_if(
      updatedExcludedScopes.begin(),
      updatedExcludedScopes.end(),
      [&](const QString& scope) { return scope == compareTarget; }),
    updatedExcludedScopes.end());

  if (updatedExcludedScopes.size() == oldSize)
  {
    return;
  }

  if (m_excludedScopePruneCancelToken)
  {
    m_excludedScopePruneCancelToken->store(true, std::memory_order_release);
  }
  m_pendingExcludedScopePruneScopes.removeAll(compareTarget);
  QStringList updatedEnabledExcludedScopes;
  updatedEnabledExcludedScopes.reserve(updatedExcludedScopes.size());
  for (const QString& scope : std::as_const(updatedExcludedScopes))
  {
    if (m_enabledExcludedScopes.contains(scope, Qt::CaseSensitive))
    {
      updatedEnabledExcludedScopes.push_back(scope);
    }
  }

  if (!advanceDataEpoch())
  {
    return;
  }
  if (!persistExcludedScopes(updatedExcludedScopes))
  {
    return;
  }

  m_excludedScopes = updatedExcludedScopes;
  m_enabledExcludedScopes = updatedEnabledExcludedScopes;
  retainConfiguredLocatorOnlyExclusions();
  refreshScopeAuthorizationHealth();
  emit excludedScopesChanged();
  emit enabledExcludedScopesChanged();
  clearGroupFileCaches(true);
  clearGroupMarkStateCache(true);

  refreshGroupsAfterEffectiveScopeMutation();
  setStatus(QStringLiteral("Skipped folder removed."));
  scheduleBackgroundMaintenance();
}

void AppController::setScopeEnabled(const QString& path, const bool enabled)
{
  if (!ensureDatabaseReady(
        QStringLiteral("Wait for saved scan data to load before changing folders.")))
  {
    return;
  }
  if (deferScopeMutationDuringForegroundWork())
  {
    return;
  }

  const QString normalized = canonicalScopePath(path);
  const QString compareTarget = normalized.isEmpty() ? path : normalized;
  const auto configured = std::find(m_scopes.cbegin(), m_scopes.cend(), compareTarget);
  if (configured == m_scopes.cend())
  {
    setStatus(QStringLiteral("That folder is no longer in the list."));
    return;
  }
  const QString& configuredPath = *configured;
  const bool currentlyEnabled = m_enabledScopes.contains(configuredPath, Qt::CaseSensitive);
  if (currentlyEnabled == enabled)
  {
    return;
  }
  if (!advanceDataEpoch())
  {
    return;
  }
  if (!persistScopeEnabled(configuredPath, enabled, false))
  {
    return;
  }
  if (enabled)
  {
    m_enabledScopes.push_back(configuredPath);
    std::sort(
      m_enabledScopes.begin(), m_enabledScopes.end(), [](const QString& lhs, const QString& rhs) {
        return lhs.compare(rhs, Qt::CaseSensitive) < 0;
      });
  }
  else
  {
    m_enabledScopes.removeAll(configuredPath);
  }
  emit enabledScopesChanged();
  refreshScopeAuthorizationHealth();
  clearGroupFileCaches(true);
  clearGroupMarkStateCache(true);
  refreshGroupsAfterEffectiveScopeMutation();
  setStatus(
    enabled ? QStringLiteral("Folder will be scanned.") : QStringLiteral("Folder paused."));
}

void AppController::setExcludedScopeEnabled(const QString& path, const bool enabled)
{
  if (!ensureDatabaseReady(
        QStringLiteral("Wait for saved scan data to load before changing folders.")))
  {
    return;
  }
  if (deferScopeMutationDuringForegroundWork())
  {
    return;
  }

  const QString normalized = canonicalScopePath(path);
  const QString compareTarget = normalized.isEmpty() ? path : normalized;
  const auto configured =
    std::find(m_excludedScopes.cbegin(), m_excludedScopes.cend(), compareTarget);
  if (configured == m_excludedScopes.cend())
  {
    setStatus(QStringLiteral("That skipped folder is no longer in the list."));
    return;
  }
  const QString& configuredPath = *configured;
  const bool currentlyEnabled = m_enabledExcludedScopes.contains(configuredPath, Qt::CaseSensitive);
  if (currentlyEnabled == enabled)
  {
    return;
  }
  if (!enabled)
  {
    if (m_excludedScopePruneCancelToken)
    {
      m_excludedScopePruneCancelToken->store(true, std::memory_order_release);
    }
    m_pendingExcludedScopePruneScopes.removeAll(configuredPath);
  }
  if (!advanceDataEpoch())
  {
    return;
  }
  if (!persistScopeEnabled(configuredPath, enabled, true))
  {
    return;
  }
  if (enabled)
  {
    m_enabledExcludedScopes.push_back(configuredPath);
    std::sort(
      m_enabledExcludedScopes.begin(),
      m_enabledExcludedScopes.end(),
      [](const QString& lhs, const QString& rhs) {
        return lhs.compare(rhs, Qt::CaseSensitive) < 0;
      });
  }
  else
  {
    m_enabledExcludedScopes.removeAll(configuredPath);
  }
  emit enabledExcludedScopesChanged();
  refreshScopeAuthorizationHealth();
  clearGroupFileCaches(true);
  clearGroupMarkStateCache(true);
  refreshGroupsAfterEffectiveScopeMutation();
  if (enabled)
  {
    startExcludedScopeCachePrune({configuredPath});
  }
  setStatus(enabled ? QStringLiteral("Folder will be skipped.") : QStringLiteral("Folder will no longer be skipped."));
}

QString AppController::canonicalScopePath(const QString& path) const
{
  const auto locator = dedup::parseWindowsAbsoluteLocator(QStringView(path));
  if (!locator)
  {
    return {};
  }
  return locator->lexical();
}

bool AppController::persistScopes(const QStringList& scopes)
{
  if (!m_databaseReady)
  {
    return false;
  }
  const dedup::OperationContext context{
    dedup::diagnostics::createOperationId(QStringLiteral("scope-save")), m_dataEpoch, {}};
  const ScopeRepository::Result result =
    ScopeRepository::saveIncluded(m_profileStatePath, scopes, context);
  if (!result)
  {
    qCWarning(dedup::diagnostics::database).noquote()
      << "Failed to persist scopes:" << result.error().message;
    setStatus(QStringLiteral("Couldn't save your folder list. Try again."));
    return false;
  }
  refreshProfileStateMetrics();
  emit databaseStorageChanged();
  return true;
}

bool AppController::persistExcludedScopes(const QStringList& scopes)
{
  if (!m_databaseReady)
  {
    return false;
  }
  const dedup::OperationContext context{
    dedup::diagnostics::createOperationId(QStringLiteral("excluded-scope-save")), m_dataEpoch, {}};
  const ScopeRepository::Result result =
    ScopeRepository::saveExcluded(m_profileStatePath, scopes, context);
  if (!result)
  {
    qCWarning(dedup::diagnostics::database).noquote()
      << "Failed to persist excluded scopes:" << result.error().message;
    setStatus(QStringLiteral("Couldn't save your folder list. Try again."));
    return false;
  }
  refreshProfileStateMetrics();
  emit databaseStorageChanged();
  return true;
}

bool AppController::persistScopeConfiguration(
  const QStringList& scopes, const QStringList& excludedScopes)
{
  if (!m_databaseReady)
  {
    return false;
  }
  const dedup::OperationContext context{
    dedup::diagnostics::createOperationId(QStringLiteral("scope-configuration-save")),
    m_dataEpoch,
    {}};
  const ScopeRepository::Result result =
    ScopeRepository::saveConfiguration(m_profileStatePath, scopes, excludedScopes, context);
  if (!result)
  {
    qCWarning(dedup::diagnostics::database).noquote()
      << "Failed to persist scope configuration:" << result.error().message;
    setStatus(QStringLiteral("Couldn't save your folder list. Try again."));
    return false;
  }
  refreshProfileStateMetrics();
  emit databaseStorageChanged();
  return true;
}

bool AppController::persistScopeEnabled(
  const QString& path, const bool enabled, const bool excluded)
{
  if (!m_databaseReady)
  {
    return false;
  }
  const dedup::OperationContext context{
    dedup::diagnostics::createOperationId(QStringLiteral("scope-state-save")), m_dataEpoch, {}};
  const ScopeRepository::Result result =
    excluded ? ScopeRepository::setExcludedEnabled(m_profileStatePath, path, enabled, context)
             : ScopeRepository::setIncludedEnabled(m_profileStatePath, path, enabled, context);
  if (!result)
  {
    qCWarning(dedup::diagnostics::database).noquote()
      << "Failed to persist scope state:" << result.error().message;
    setStatus(QStringLiteral("Couldn't save your folder list. Try again."));
    return false;
  }
  refreshProfileStateMetrics();
  emit databaseStorageChanged();
  return true;
}

QStringList AppController::activeScopes() const
{
  return m_enabledScopes;
}

QStringList AppController::resultScopes() const
{
  // Included-scope switches control discovery, not access to the retained index.
  return m_scopes;
}

QStringList AppController::resultExcludedScopes() const
{
  QStringList result = m_enabledExcludedScopes;
  appendApplicationDirectoryProtection(resultScopes(), &result);
  return result;
}

QStringList AppController::activeExcludedScopes() const
{
  QStringList result = m_enabledExcludedScopes;
  appendApplicationDirectoryProtection(activeScopes(), &result);
  return result;
}

const DatabaseManager::ScopeLocatorExclusion*
AppController::locatorOnlyExclusionForPath(const QString& path) const
{
  const QString key = dedup::normalizePathForCompare(path);
  for (const DatabaseManager::ScopeLocatorExclusion& exclusion :
       m_scopeLocatorExclusions)
  {
    if (dedup::normalizePathForCompare(exclusion.path) == key)
    {
      return &exclusion;
    }
  }
  return nullptr;
}

QStringList AppController::activeLocatorOnlyExcludedScopes() const
{
  QStringList result;
  for (const QString& excluded : m_enabledExcludedScopes)
  {
    if (locatorOnlyExclusionForPath(excluded) != nullptr
        && !dedup::isIntrinsicProtectedRootFilesystemPath(dedup::nativePath(excluded), true))
    {
      result.push_back(excluded);
    }
  }
  return result;
}

QStringList AppController::activeIntrinsicExcludedScopes() const
{
  QStringList result;
  appendApplicationDirectoryProtection(activeScopes(), &result);
  return result;
}

QStringList AppController::activeContractOnlyExcludedScopes() const
{
  QStringList result = activeLocatorOnlyExcludedScopes();
  const QStringList intrinsic = activeIntrinsicExcludedScopes();
  for (const QString& locator : intrinsic)
  {
    const QString locatorKey = dedup::normalizePathForCompare(locator);
    const bool alreadyPresent = std::ranges::any_of(result, [&](const QString& existing) {
      return dedup::normalizePathForCompare(existing) == locatorKey;
    });
    if (!alreadyPresent)
    {
      result.push_back(locator);
    }
  }
  return result;
}

QStringList AppController::activePhysicalExcludedScopes() const
{
  QStringList result;
  result.reserve(m_enabledExcludedScopes.size());
  for (const QString& excluded : m_enabledExcludedScopes)
  {
    if (locatorOnlyExclusionForPath(excluded) == nullptr
        && !dedup::isIntrinsicProtectedRootFilesystemPath(dedup::nativePath(excluded), true))
    {
      result.push_back(excluded);
    }
  }
  return result;
}

void AppController::retainConfiguredLocatorOnlyExclusions()
{
  m_scopeLocatorExclusions.erase(
    std::remove_if(
      m_scopeLocatorExclusions.begin(),
      m_scopeLocatorExclusions.end(),
      [this](const DatabaseManager::ScopeLocatorExclusion& exclusion) {
        return !m_excludedScopes.contains(exclusion.path, Qt::CaseSensitive);
      }),
    m_scopeLocatorExclusions.end());
}

void AppController::clearDuplicateResultsForNoConfiguredScopes()
{
  const bool hadGroups = !m_duplicateGroupModel->isEmpty() || !m_duplicateGroupData.isEmpty();
  const bool matchingCountChanged = !m_matchingDuplicateGroupTotalCountKnown
                                    || m_matchingDuplicateGroupTotalCount != 0;
  const bool hadSelectedFiles = !m_selectedFileModel->isEmpty();
  const bool hadSelection = !m_selectedGroupKey.isEmpty();
  resetLocationGroupingSessionState();
  ++m_selectedGroupSelectionRevision;
  m_selectedGroupDetailsLoading = false;
  m_selectedGroupDetailsError.clear();
  m_selectedFilesWaitingForMaintenance = false;
  setSelectedGroupLoadState(SelectedGroupLoadPhase::Idle);
  m_pendingSelectedFilesLoad = SelectedFilesLoadRequest();
  clearContainer(m_duplicateGroupData, true);
  m_duplicateGroupCompanionKey.clear();
  m_matchingDuplicateGroupTotalCount = 0;
  m_matchingDuplicateGroupTotalCountKnown = true;
  setOverviewMetrics({});
  m_duplicateGroupModel->clear(true);
  m_duplicateGroupProvenance = DuplicateGroupProvenance::None;
  m_selectedFileModel->clear(true);
  m_selectedGroupKey.clear();
  setDuplicateGroupsLoadState(DuplicateGroupsLoadPhase::Idle);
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
  setShowingPreviousResults(false);
  if (!m_markedForTrash.isEmpty())
  {
    clearAllMarkedForTrash();
    notifyMarkedForTrashChanged();
  }
  if (hadGroups || matchingCountChanged)
  {
    emit duplicateGroupsChanged();
  }
  if (hadSelectedFiles)
  {
    emit selectedFilesChanged();
  }
  if (hadSelection)
  {
    emit selectedGroupChanged();
  }
  emit selectedGroupDetailsStateChanged();
  notifyCanMoveMarkedToTrashDependencyChanged();
}

void AppController::refreshGroupsAfterEffectiveScopeMutation()
{
  m_duplicateGroupPageOffset = 0;
  if (resultScopes().isEmpty())
  {
    clearDuplicateResultsForNoConfiguredScopes();
    return;
  }
  if (shouldReloadGroupsAfterScopeMutation())
  {
    refreshGroupsFromDatabase();
  }
}

dedup::ScopeAuthorizationResult AppController::authorizeScopes(
  const QVector<dedup::PersistedScope>& scopes, const quint64 authorizationEpoch,
  const bool allowCloudReadTraversal) const
{
  if (m_scopeAuthorizationResolver)
  {
    return m_scopeAuthorizationResolver(scopes, authorizationEpoch);
  }

  dedup::ScopeAuthorizationOptions options;
  dedup::FileInspectionPolicy policy;
  if (allowCloudReadTraversal)
    policy.reparseAccess = dedup::ReparseAccessPolicy::AllowCloudReadTraversal;
  return dedup::authorizePersistedScopes(std::move(options), scopes, authorizationEpoch, {}, policy);
}

AppController::PhysicalContainment AppController::authorizedPhysicalContainment(
  const dedup::ScopeAuthorizationResult& parent, const dedup::ScopeAuthorizationResult& child)
{
  if (
    !parent.allAuthorized() || !child.allAuthorized() || parent.authorizedScopes().size() != 1
    || child.authorizedScopes().size() != 1)
  {
    return PhysicalContainment::Indeterminate;
  }
  return dedup::authorizedScopePhysicallyContains(
           parent.authorizedScopes().front(), child.authorizedScopes().front())
           ? PhysicalContainment::Contained
           : PhysicalContainment::NotContained;
}

void AppController::refreshScopeAuthorizationHealth()
{
  const QStringList enabledScopes = activeScopes();
  const QStringList enabledExcludedScopes = activePhysicalExcludedScopes();
  QVector<dedup::PersistedScope> persistedScopes;
  persistedScopes.reserve(enabledScopes.size() + enabledExcludedScopes.size());
  for (const QString& scope : enabledScopes)
  {
    persistedScopes.push_back(dedup::PersistedScope{dedup::PersistedScopeKind::Included, scope});
  }
  for (const QString& scope : enabledExcludedScopes)
  {
    persistedScopes.push_back(dedup::PersistedScope{dedup::PersistedScopeKind::Excluded, scope});
  }
  const dedup::ScopeAuthorizationResult authorization =
    authorizeScopes(persistedScopes, m_dataEpoch);
  const bool healthy = authorization.allAuthorized();
  QStringList updatedQuarantinedScopes;
  updatedQuarantinedScopes.reserve(authorization.quarantinedScopes.size());
  for (const dedup::QuarantinedScope& quarantined : authorization.quarantinedScopes)
  {
    if (!quarantined.locator.isEmpty()
        && !updatedQuarantinedScopes.contains(quarantined.locator, Qt::CaseSensitive))
    {
      updatedQuarantinedScopes.push_back(quarantined.locator);
    }
  }
  std::sort(
    updatedQuarantinedScopes.begin(),
    updatedQuarantinedScopes.end(),
    [](const QString& lhs, const QString& rhs) {
      return lhs.compare(rhs, Qt::CaseSensitive) < 0;
    });
  const bool healthChanged = m_scopeAuthorizationHealthy != healthy;
  const bool quarantinedChanged = m_quarantinedScopes != updatedQuarantinedScopes;
  m_scopeAuthorizationHealthy = healthy;
  m_quarantinedScopes = std::move(updatedQuarantinedScopes);
  if (quarantinedChanged)
  {
    emit quarantinedScopesChanged();
  }
  if (healthChanged || quarantinedChanged)
  {
    for (const dedup::QuarantinedScope& quarantined : authorization.quarantinedScopes)
    {
      qCWarning(dedup::diagnostics::scan).noquote()
        << QStringLiteral("Persisted %1 scope quarantined (%2): %3")
             .arg(
               quarantined.kind == dedup::PersistedScopeKind::Excluded
                 ? QStringLiteral("excluded")
                 : QStringLiteral("included"),
               dedup::scopeQuarantineReasonName(quarantined.reason),
               dedup::diagnostics::pathForLog(quarantined.locator));
    }
    notifyCanMoveMarkedToTrashDependencyChanged();
  }
  if (healthChanged)
  {
    setBackgroundCleanupInfo(
      healthy
        ? QStringLiteral("Scope authorization restored after deliberate correction.")
        : QStringLiteral(
            "Some scopes are unavailable. Scanning preserves and skips unavailable included "
            "roots; recycle actions remain disabled until authorization is restored."));
  }
  if (
    m_databaseReady && !m_scanning && !m_scanFinishing && !m_partialPersistenceInProgress
    && !m_scanIndexResetRequired && !m_scanIndexResetInProgress)
  {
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
}

bool AppController::shouldReloadGroupsAfterScopeMutation()
{
  if (m_scanning || resultScopes().isEmpty())
  {
    return false;
  }

  if (m_sessionResultsAvailable)
  {
    return true;
  }

  if (!m_database.hasCompletedScanRuns())
  {
    return false;
  }

  m_sessionResultsAvailable = true;
  return true;
}

void AppController::startExcludedScopeCachePrune(QStringList scopes)
{
  if (m_scanCacheResetDrainActive)
  {
    return;
  }
  scopes.erase(
    std::remove_if(
      scopes.begin(),
      scopes.end(),
      [this](const QString& scope) {
        return scope.trimmed().isEmpty() || !m_excludedScopes.contains(scope, Qt::CaseSensitive)
               || !m_enabledExcludedScopes.contains(scope, Qt::CaseSensitive);
      }),
    scopes.end());
  scopes.removeDuplicates();
  if (scopes.isEmpty() || !m_databaseReady)
  {
    return;
  }

  if (m_excludedScopePruneWatcher.isRunning())
  {
    m_pendingExcludedScopePruneScopes.append(scopes);
    m_pendingExcludedScopePruneScopes.removeDuplicates();
    return;
  }

  const std::shared_ptr<DbWriteCoordinator> writeCoordinator = m_dbWriteCoordinator;
  if (!writeCoordinator || !writeCoordinator->ready())
  {
    return;
  }

  auto cancelToken = std::make_shared<std::atomic_bool>(false);
  m_excludedScopePruneCancelToken = cancelToken;
  setBackgroundCleanupInfo(QStringLiteral("Excluded-scope cache cleanup queued..."));

  dedup::MaintenanceService::ScopePruneRequest pruneRequest;
  pruneRequest.writeCoordinator = writeCoordinator;
  pruneRequest.scopes = std::move(scopes);
  pruneRequest.context = dedup::OperationContext{
    dedup::diagnostics::createOperationId(QStringLiteral("maintenance-prune")),
    m_dataEpoch,
    cancelToken};
  QFuture<ScopeCachePruneResult> future =
    QtConcurrent::run([request = std::move(pruneRequest)]() mutable {
      return dedup::MaintenanceService::pruneScopes(std::move(request));
    });
  m_excludedScopePruneWatcher.setFuture(future);
  emit shutdownStateChanged();
}

void AppController::onExcludedScopeCachePruneFinished()
{
  const ScopeCachePruneResult result = m_excludedScopePruneWatcher.result();
  m_excludedScopePruneCancelToken.reset();

  const bool currentEpoch = result.dataEpoch == m_dataEpoch;
  if (!m_shuttingDown && currentEpoch)
  {
    if (!result.cancelled && result.errorMessage.isEmpty() && result.deletedRows > 0)
    {
      setBackgroundCleanupInfo(
        QStringLiteral("Excluded-scope cache cleanup pruned %1 cached row(s).")
          .arg(result.deletedRows));
    }
    else if (!result.cancelled && !result.errorMessage.isEmpty())
    {
      setBackgroundCleanupInfo(
        QStringLiteral("Excluded-scope cache cleanup paused: %1").arg(result.errorMessage));
    }
  }

  if (currentEpoch && result.moreRemaining && !result.cancelled && result.errorMessage.isEmpty())
  {
    m_pendingExcludedScopePruneScopes.append(result.scopes);
    m_pendingExcludedScopePruneScopes.removeDuplicates();
  }

  if (!m_pendingExcludedScopePruneScopes.isEmpty())
  {
    QStringList pendingScopes = std::move(m_pendingExcludedScopePruneScopes);
    m_pendingExcludedScopePruneScopes.clear();
    if (!m_shuttingDown)
    {
      startExcludedScopeCachePrune(std::move(pendingScopes));
    }
  }
}
