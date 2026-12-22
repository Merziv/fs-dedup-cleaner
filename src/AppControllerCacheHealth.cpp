#include "AppController.h"
#include "AppControllerInternal.h"

#include "DatabaseSchema.h"
#include "DbWriteCoordinator.h"
#include "Diagnostics.h"
#include "DuplicateSelection.h"
#include "IntrinsicPathPolicy.h"
#include "MaintenanceService.h"
#include "PathUtils.h"

#include <QtConcurrent/QtConcurrent>
#include <QtCore/QCoreApplication>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonObject>
#include <QtCore/QMetaObject>
#include <QtCore/QPointer>
#include <QtCore/QScopeGuard>
#include <QtCore/QSettings>
#include <QtCore/QStandardPaths>
#include <QtCore/QThread>
#include <QtCore/QTimeZone>
#include <QtCore/QUuid>
#include <QtCore/QVariantMap>
#include <QtSql/QSqlDatabase>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <algorithm>
#include <limits>
#include <utility>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using app_controller_internal::kBackgroundMaintenanceIdleDelayMs;
using app_controller_internal::kBackgroundMaintenanceCompletedPassDelayMs;
using app_controller_internal::acquireDatabaseQueryReadLease;

namespace {

constexpr int kManualVerificationReaderRetryMs = 250;

bool isRoutineBackgroundCleanupPresentation(const QString& message)
{
  const QString normalized = message.trimmed();
  return normalized.startsWith(QStringLiteral("Cache cleanup running"))
         || normalized.startsWith(QStringLiteral("Cache cleanup continuing"))
         || (normalized.startsWith(QStringLiteral("Cache cleanup checked"))
             && normalized.contains(QStringLiteral("continuing"), Qt::CaseInsensitive));
}

QString cacheValidationStateKey(const DatabaseManager::CacheValidationSweepState state)
{
  switch (state)
  {
    case DatabaseManager::CacheValidationSweepState::Running:
      return QStringLiteral("running");
    case DatabaseManager::CacheValidationSweepState::Complete:
      return QStringLiteral("complete");
    case DatabaseManager::CacheValidationSweepState::Idle:
    default:
      return QStringLiteral("idle");
  }
}

QString cacheValidationStateLabel(const DatabaseManager::CacheValidationSweepState state)
{
  switch (state)
  {
    case DatabaseManager::CacheValidationSweepState::Running:
      return QStringLiteral("Verifying");
    case DatabaseManager::CacheValidationSweepState::Complete:
      return QStringLiteral("Verified");
    case DatabaseManager::CacheValidationSweepState::Idle:
    default:
      return QStringLiteral("Not verified");
  }
}

QString cacheValidationRunStateLabel(const DatabaseManager::CacheValidationRunState state)
{
  switch (state)
  {
    case DatabaseManager::CacheValidationRunState::Preparing:
      return QStringLiteral("Preparing");
    case DatabaseManager::CacheValidationRunState::Running:
      return QStringLiteral("Verifying");
    case DatabaseManager::CacheValidationRunState::Pausing:
      return QStringLiteral("Pausing");
    case DatabaseManager::CacheValidationRunState::Paused:
      return QStringLiteral("Paused");
    case DatabaseManager::CacheValidationRunState::Cancelling:
      return QStringLiteral("Cancelling");
    case DatabaseManager::CacheValidationRunState::Interrupted:
      return QStringLiteral("Interrupted");
    case DatabaseManager::CacheValidationRunState::Completed:
      return QStringLiteral("Complete");
    case DatabaseManager::CacheValidationRunState::CompletedWithIssues:
      return QStringLiteral("Complete with issues");
    case DatabaseManager::CacheValidationRunState::Failed:
      return QStringLiteral("Failed");
    case DatabaseManager::CacheValidationRunState::Superseded:
      return QStringLiteral("Superseded");
    case DatabaseManager::CacheValidationRunState::Idle:
    default:
      return QStringLiteral("Queued");
  }
}

QString cacheValidationTimestamp(const qint64 epochMs)
{
  return epochMs > 0
           ? QDateTime::fromMSecsSinceEpoch(epochMs, QTimeZone::UTC).toString(Qt::ISODateWithMs)
           : QString();
}

QByteArray cacheVerificationConfigurationDigest(
  QStringList scopes, QStringList excludedScopes)
{
  std::sort(scopes.begin(), scopes.end(), [](const QString& lhs, const QString& rhs) {
    return dedup::normalizePathForCompare(lhs) < dedup::normalizePathForCompare(rhs);
  });
  std::sort(excludedScopes.begin(), excludedScopes.end(), [](const QString& lhs, const QString& rhs) {
    return dedup::normalizePathForCompare(lhs) < dedup::normalizePathForCompare(rhs);
  });
  QCryptographicHash hash(QCryptographicHash::Sha256);
  hash.addData(QByteArrayLiteral("cache-verification-config-v1"));
  const std::string_view policyTag = dedup::intrinsicPathPolicyVersionTag();
  hash.addData(QByteArrayLiteral("intrinsic-policy="));
  hash.addData(QByteArray(policyTag.data(), static_cast<qsizetype>(policyTag.size())));
  hash.addData(QByteArrayLiteral("\0"));
  hash.addData(dedup::intrinsicPathPolicyCompatibilityIdentity());
  hash.addData(QByteArrayLiteral("\0"));
  for (const QString& scope : scopes)
  {
    hash.addData(QByteArrayLiteral("I\0"));
    hash.addData(dedup::normalizePathForCompare(scope).toUtf8());
    hash.addData(QByteArrayLiteral("\0"));
  }
  for (const QString& scope : excludedScopes)
  {
    hash.addData(QByteArrayLiteral("E\0"));
    hash.addData(dedup::normalizePathForCompare(scope).toUtf8());
    hash.addData(QByteArrayLiteral("\0"));
  }
  return hash.result();
}

}  // namespace

QString AppController::backgroundCleanupInfo() const
{
  return m_backgroundCleanupInfo;
}

bool AppController::backgroundCleanupNeedsAttention() const
{
  if (m_manualCacheVerification)
  {
    return true;
  }
  if (m_cacheHealthPhase == CacheHealthPhase::Error)
  {
    return true;
  }
  return m_cacheHealthPhase == CacheHealthPhase::WaitingForFilesystem
         && !m_cacheHealthWaitReason.isEmpty() && cacheHealthProgressAgeMs() >= 5'000;
}

bool AppController::backgroundCleanupInProgress() const
{
  return m_backgroundCleanupInProgress;
}

QVariantList AppController::cacheHealthScopeRows() const
{
  QVariantList rows;
  rows.reserve(m_cacheHealthScopeRows.size());
  for (const QVariantMap& row : m_cacheHealthScopeRows)
  {
    rows.push_back(row);
  }
  return rows;
}

qint64 AppController::cacheHealthConfirmedStaleCount() const
{
  return m_cacheHealthConfirmedStaleCount;
}

qint64 AppController::cacheHealthChangedCount() const
{
  return m_cacheHealthChangedCount;
}

qint64 AppController::cacheHealthUnavailableCount() const
{
  return m_cacheHealthUnavailableCount;
}

qint64 AppController::cacheHealthUnresolvedCount() const
{
  return m_cacheHealthUnresolvedCount;
}

bool AppController::cacheHealthVerificationInProgress() const
{
  return m_cacheHealthVerificationInProgress;
}

int AppController::cacheHealthPhase() const
{
  return static_cast<int>(m_cacheHealthPhase);
}

QString AppController::cacheHealthPhaseLabel() const
{
  switch (m_cacheHealthPhase)
  {
    case CacheHealthPhase::Queued:
      return QStringLiteral("Queued");
    case CacheHealthPhase::AuthorizingScope:
      return QStringLiteral("Authorizing scope");
    case CacheHealthPhase::OpeningDatabase:
      return QStringLiteral("Opening database");
    case CacheHealthPhase::CheckingFiles:
      return QStringLiteral("Checking files");
    case CacheHealthPhase::SavingResults:
      return QStringLiteral("Saving results");
    case CacheHealthPhase::WaitingForFilesystem:
      return QStringLiteral("Waiting for filesystem");
    case CacheHealthPhase::Complete:
      return QStringLiteral("Complete");
    case CacheHealthPhase::Interrupted:
      return QStringLiteral("Interrupted");
    case CacheHealthPhase::Error:
      return QStringLiteral("Error");
    case CacheHealthPhase::Idle:
    default:
      return QStringLiteral("Idle");
  }
}

QString AppController::cacheHealthCurrentScope() const
{
  return m_cacheHealthCurrentScope;
}

qint64 AppController::cacheHealthCheckedThisRun() const
{
  return m_cacheHealthCheckedThisRun;
}

QString AppController::cacheHealthWaitReason() const
{
  return m_cacheHealthWaitReason;
}

qint64 AppController::cacheHealthProgressAgeMs() const
{
  return m_cacheHealthProgressClock.isValid() ? m_cacheHealthProgressClock.elapsed() : 0;
}

QString AppController::cacheHealthLastStarted() const
{
  return m_cacheHealthLastStarted;
}

QString AppController::cacheHealthStatus() const
{
  return m_cacheHealthStatus;
}

QString AppController::cacheHealthLastRun() const
{
  return m_cacheHealthLastRun;
}

bool AppController::cacheHealthCanVerify() const
{
  if (m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending)
  {
    return false;
  }
  if (m_manualCacheVerification
      && (m_cacheVerificationState == CacheVerificationState::Paused
          || m_cacheVerificationState == CacheVerificationState::Interrupted))
  {
    return cacheVerificationCanResume();
  }
  if (m_manualCacheVerification
      && (m_cacheVerificationState == CacheVerificationState::Preparing
          || m_cacheVerificationState == CacheVerificationState::Running
          || m_cacheVerificationState == CacheVerificationState::Pausing
          || m_cacheVerificationState == CacheVerificationState::Cancelling))
  {
    return false;
  }
  return m_databaseReady && !m_scanning && !m_scanFinishing && !m_partialPersistenceInProgress
         && !m_scanResultsReloadPending && !m_trashOperationInProgress
         && !m_trashRecoveryInProgress && !m_scanIndexResetInProgress
         && !databaseStorageOperationInProgress() && !m_shuttingDown
         && !m_backgroundCleanupInProgress && !m_cacheHealthSummaryWatcher.isRunning()
         && !m_manualCacheVerificationRunWatcher.isRunning();
}

QString AppController::cacheVerificationRunId() const
{
  return m_cacheVerificationRunId;
}

int AppController::cacheVerificationMode() const
{
  return static_cast<int>(m_cacheVerificationMode);
}

int AppController::cacheVerificationState() const
{
  return static_cast<int>(m_cacheVerificationState);
}

int AppController::cacheVerificationOrder() const
{
  return static_cast<int>(m_cacheVerificationOrder);
}

bool AppController::cacheVerificationPrioritizeOldest() const
{
  return m_cacheVerificationPrioritizeOldest;
}

qint64 AppController::cacheVerificationTotal() const
{
  return m_cacheVerificationTotal;
}

qint64 AppController::cacheVerificationChecked() const
{
  return m_cacheVerificationChecked;
}

qint64 AppController::cacheVerificationRemaining() const
{
  return m_cacheVerificationRemaining;
}

qint64 AppController::cacheVerificationRemoved() const
{
  return m_cacheVerificationRemoved;
}

qint64 AppController::cacheVerificationChangedCount() const
{
  return m_cacheVerificationChanged;
}

qint64 AppController::cacheVerificationUnresolved() const
{
  return m_cacheVerificationUnresolved;
}

qint64 AppController::cacheVerificationElapsedMs() const
{
  if (m_cacheVerificationClock.isValid()
      && (m_cacheVerificationState == CacheVerificationState::Running
          || m_cacheVerificationState == CacheVerificationState::Pausing
          || m_cacheVerificationState == CacheVerificationState::Cancelling))
  {
    return m_cacheVerificationClock.elapsed();
  }
  return m_cacheVerificationElapsedMs;
}

QString AppController::cacheVerificationCurrentScope() const
{
  return m_cacheVerificationCurrentScope;
}

QString AppController::cacheVerificationWaitReason() const
{
  return m_cacheVerificationWaitReason;
}

bool AppController::cacheVerificationSavedRunCompatible() const
{
  return m_cacheVerificationSavedRunCompatible;
}

bool AppController::cacheVerificationCanStart() const
{
  return m_databaseReady && m_dbWriteCoordinator && m_dbWriteCoordinator->ready()
         && !m_scopes.isEmpty()
         && !m_shuttingDown && !m_scanCacheResetDrainActive
         && !m_scanCacheResetReinitializationPending && !m_scanning && !m_scanFinishing
         // Startup recovery owns this watcher before the controller has a
         // user-facing manual run.  A Verify-all request is safe to queue
         // behind that bounded recovery; a second reservation is not.
         && (!m_manualCacheVerificationRunWatcher.isRunning()
             || m_manualCacheVerificationRecovering)
         && !m_trashOperationInProgress && !m_scanIndexResetInProgress
         && !databaseStorageOperationInProgress()
         && !storageMaintenanceInProgress()
         && (m_cacheVerificationState == CacheVerificationState::Idle
             || m_cacheVerificationState == CacheVerificationState::Completed
             || m_cacheVerificationState == CacheVerificationState::CompletedWithIssues
             || m_cacheVerificationState == CacheVerificationState::Failed
             || (m_cacheVerificationState == CacheVerificationState::Interrupted
                 && (!m_manualCacheVerification || !m_cacheVerificationSavedRunCompatible
                     || m_cacheVerificationNumericRunId <= 0
                     || m_cacheVerificationRemaining == 0))
             || m_cacheVerificationState == CacheVerificationState::Superseded);
}

bool AppController::cacheVerificationCanPause() const
{
  return !m_scanCacheResetDrainActive && !m_scanCacheResetReinitializationPending
         && m_manualCacheVerification
         && (m_cacheVerificationState == CacheVerificationState::Preparing
             || m_cacheVerificationState == CacheVerificationState::Running);
}

bool AppController::cacheVerificationCanResume() const
{
  return !m_scanCacheResetDrainActive && !m_scanCacheResetReinitializationPending
         && m_manualCacheVerification
         && (m_cacheVerificationState == CacheVerificationState::Paused
             || m_cacheVerificationState == CacheVerificationState::Interrupted)
         && m_cacheVerificationRemaining != 0;
}

bool AppController::cacheVerificationCanCancel() const
{
  return m_manualCacheVerification
         && (m_cacheVerificationState == CacheVerificationState::Preparing
             || m_cacheVerificationState == CacheVerificationState::Running
             || m_cacheVerificationState == CacheVerificationState::Pausing
             || m_cacheVerificationState == CacheVerificationState::Paused);
}

bool AppController::cacheVerificationCanRestart() const
{
  return !m_shuttingDown && !m_scanCacheResetDrainActive
         && !m_scanCacheResetReinitializationPending && !m_cacheVerificationRunId.isEmpty()
         && (m_cacheVerificationState == CacheVerificationState::Paused
             || m_cacheVerificationState == CacheVerificationState::Interrupted
             || m_cacheVerificationState == CacheVerificationState::Completed
             || m_cacheVerificationState == CacheVerificationState::CompletedWithIssues
             || m_cacheVerificationState == CacheVerificationState::Failed);
}

void AppController::setCacheVerificationState(
  const CacheVerificationState state, const QString& reason)
{
  const bool changed = m_cacheVerificationState != state
                    || m_cacheVerificationWaitReason != reason;
  m_cacheVerificationState = state;
  m_cacheVerificationWaitReason = reason;
  if (state == CacheVerificationState::Running)
  {
    if (!m_cacheVerificationClock.isValid())
    {
      m_cacheVerificationClock.start();
    }
  }
  else if (state == CacheVerificationState::Paused
           || state == CacheVerificationState::Interrupted
           || state == CacheVerificationState::Completed
           || state == CacheVerificationState::CompletedWithIssues
           || state == CacheVerificationState::Failed
           || state == CacheVerificationState::Superseded)
  {
    if (m_cacheVerificationClock.isValid())
    {
      m_cacheVerificationElapsedMs = m_cacheVerificationClock.elapsed();
    }
  }
  if (m_cacheVerificationNumericRunId > 0 && !m_manualCacheVerificationRecovering)
  {
    const auto durableState = static_cast<DatabaseManager::CacheValidationRunState>(
      qBound(0, static_cast<int>(state),
             static_cast<int>(DatabaseManager::CacheValidationRunState::Superseded)));
    persistManualCacheVerificationRun(durableState, reason);
  }
  persistCacheVerificationState();
  if (changed)
  {
    emit cacheVerificationChanged();
    emit cacheHealthChanged();
  }
}

void AppController::loadCacheVerificationState()
{
  QSettings settings;
  m_cacheVerificationPrioritizeOldest =
    settings.value(QStringLiteral("CacheVerification/PrioritizeOldest"), true).toBool();
  m_cacheVerificationOrder = m_cacheVerificationPrioritizeOldest
                               ? CacheVerificationOrder::OldestFirst
                               : CacheVerificationOrder::Canonical;
  // Run identity, cursors and counters are durable database state, never
  // QSettings values.
  m_manualCacheVerification = false;
  m_manualCacheVerificationRecovering = false;
  m_manualCacheVerificationResumeAfterAutomaticCleanup = false;
  m_manualCacheVerificationStartAfterSummary = false;
  m_cacheVerificationSavedRunCompatible = false;
  m_cacheVerificationCurrentScope.clear();
  m_cacheVerificationState = CacheVerificationState::Idle;
}

void AppController::persistCacheVerificationState() const
{
  QSettings settings;
  settings.setValue(
    QStringLiteral("CacheVerification/PrioritizeOldest"), m_cacheVerificationPrioritizeOldest);
  settings.sync();
}

void AppController::reserveManualCacheVerificationRun()
{
  const std::shared_ptr<DbWriteCoordinator> writer = m_dbWriteCoordinator;
  if (!writer || !writer->ready())
  {
    m_manualCacheVerificationRunWatcher.setFuture(QtConcurrent::run([] {
      ManualCacheVerificationRunOperationResult result;
      result.errorMessage = QStringLiteral("The database writer is not ready.");
      return result;
    }));
    return;
  }

  DatabaseManager::CacheValidationRunRecord record;
  record.configurationDigest = cacheVerificationConfigurationDigest(m_scopes, m_excludedScopes);
  m_cacheVerificationConfigurationDigest = record.configurationDigest;
  record.targetGeneration = static_cast<qint64>(m_scanGeneration);
  record.mode = DatabaseManager::CacheValidationRunMode::ManualFull;
  record.ordering = m_cacheVerificationOrder == CacheVerificationOrder::OldestFirst
                      ? DatabaseManager::CacheValidationRunOrdering::OldestFirst
                      : DatabaseManager::CacheValidationRunOrdering::Canonical;
  record.state = DatabaseManager::CacheValidationRunState::Preparing;
  record.createdMs = QDateTime::currentDateTimeUtc().toMSecsSinceEpoch();
  record.updatedMs = record.createdMs;
  record.remainingCount = -1;

  const QStringList scopes = m_scopes;
  m_manualCacheVerificationRunWatcher.setFuture(QtConcurrent::run(
    [writer, record, scopes]() mutable {
      ManualCacheVerificationRunOperationResult result;
      try
      {
        result = writer->execute([record, scopes](QSqlDatabase& database) mutable {
          ManualCacheVerificationRunOperationResult operation;
          QString error;
          if (!database.transaction())
          {
            operation.errorMessage = database.lastError().text();
            return operation;
          }
          QSqlQuery generationQuery(database);
          if (!generationQuery.exec(QStringLiteral(
                "SELECT COALESCE(MAX(id),0) FROM scan_runs WHERE finished_ms>0")))
          {
            database.rollback();
            operation.errorMessage = generationQuery.lastError().text();
            return operation;
          }
          record.targetGeneration = generationQuery.next()
                                      ? generationQuery.value(0).toLongLong()
                                      : 0;
          qint64 runId = 0;
          if (!DatabaseManager::createCacheValidationRunToDatabase(
                database, record, &runId, &error))
          {
            database.rollback();
            operation.errorMessage = error;
            return operation;
          }
          for (const QString& locator : scopes)
          {
            const auto key = dedup::binaryPathKeyForDatabase(QStringView(locator));
            if (!key.has_value())
            {
              database.rollback();
              operation.errorMessage =
                QStringLiteral("The configured scope has no canonical path identity: %1")
                  .arg(locator);
              return operation;
            }
            DatabaseManager::CacheValidationRunScopeRecord scope;
            scope.runId = runId;
            scope.scopePathKey = *key;
            scope.scopeLocator = locator;
            scope.state = DatabaseManager::CacheValidationRunState::Preparing;
            scope.remainingCount = -1;
            if (!DatabaseManager::upsertCacheValidationRunScopeToDatabase(
                  database, scope, &error, false))
            {
              database.rollback();
              operation.errorMessage = error;
              return operation;
            }
          }
          if (!database.commit())
          {
            const QString commitError = database.lastError().text();
            // A failed SQLite commit may leave the transaction active (for
            // example after a transient busy/WAL failure).  Explicitly roll
            // it back before returning to the writer coordinator so the next
            // reservation cannot inherit a poisoned connection.
            database.rollback();
            operation.errorMessage = commitError;
            return operation;
          }

          // The reservation is committed before target counting so the
          // expensive count queries do not hold the writer transaction open.
          // If preparation fails after that boundary, settle the durable run
          // immediately; otherwise startup recovery would later resurrect a
          // run that never reached its first verification slice.
          const auto settlePreparedRun = [&](const QString& failure) {
            QString settlementError;
            const qint64 settledMs = QDateTime::currentDateTimeUtc().toMSecsSinceEpoch();
            if (!database.transaction())
            {
              settlementError = database.lastError().text();
            }
            else
            {
              QSqlQuery runUpdate(database);
              if (!runUpdate.prepare(QStringLiteral(
                    "UPDATE cache_validation_runs SET state=?, updated_ms=?, finished_ms=?, "
                    "last_error=? WHERE id=?")))
              {
                settlementError = runUpdate.lastError().text();
              }
              else
              {
                runUpdate.bindValue(0, static_cast<int>(
                                       DatabaseManager::CacheValidationRunState::Failed));
                runUpdate.bindValue(1, settledMs);
                runUpdate.bindValue(2, settledMs);
                runUpdate.bindValue(3, failure);
                runUpdate.bindValue(4, runId);
                if (!runUpdate.exec())
                {
                  settlementError = runUpdate.lastError().text();
                }
              }

              if (settlementError.isEmpty())
              {
                QSqlQuery scopeUpdate(database);
                if (!scopeUpdate.prepare(QStringLiteral(
                      "UPDATE cache_validation_run_scopes SET state=?, completed_ms=?, "
                      "last_error=? WHERE run_id=? AND state NOT IN (?,?,?,?)")))
                {
                  settlementError = scopeUpdate.lastError().text();
                }
                else
                {
                  scopeUpdate.bindValue(0, static_cast<int>(
                                           DatabaseManager::CacheValidationRunState::Failed));
                  scopeUpdate.bindValue(1, settledMs);
                  scopeUpdate.bindValue(2, failure);
                  scopeUpdate.bindValue(3, runId);
                  scopeUpdate.bindValue(4, static_cast<int>(
                                           DatabaseManager::CacheValidationRunState::Completed));
                  scopeUpdate.bindValue(5, static_cast<int>(
                                           DatabaseManager::CacheValidationRunState::CompletedWithIssues));
                  scopeUpdate.bindValue(6, static_cast<int>(
                                           DatabaseManager::CacheValidationRunState::Failed));
                  scopeUpdate.bindValue(7, static_cast<int>(
                                           DatabaseManager::CacheValidationRunState::Superseded));
                  if (!scopeUpdate.exec())
                  {
                    settlementError = scopeUpdate.lastError().text();
                  }
                }
              }

              if (settlementError.isEmpty())
              {
                if (!database.commit())
                {
                  const QString commitError = database.lastError().text();
                  // SQLite may leave a failed COMMIT transaction active.  Do
                  // not return a poisoned writer connection to the shared
                  // coordinator.
                  database.rollback();
                  settlementError = commitError;
                }
              }
              else
              {
                database.rollback();
              }
            }
            operation.errorMessage = settlementError.isEmpty()
                                      ? failure
                                      : QStringLiteral("%1 (the prepared run could not be "
                                                       "settled: %2)")
                                          .arg(failure, settlementError);
          };
          // Count only after the short reservation transaction has committed.
          // Use the same lane/scope predicates as the helper, so the target
          // describes this run rather than the entire multi-volume cache.
          qint64 totalRows = 0;
          bool countSucceeded = true;
          for (const QString& locator : scopes)
          {
            const auto key = dedup::binaryPathKeyForDatabase(QStringView(locator));
            if (!key.has_value())
            {
              countSucceeded = false;
              error = QStringLiteral("The configured scope has no canonical path identity: %1")
                        .arg(locator);
              break;
            }
            QByteArray prefix = *key;
            if (prefix.size() < 2 || prefix.at(prefix.size() - 2) != '/'
                || prefix.at(prefix.size() - 1) != '\0')
            {
              prefix.append('/');
              prefix.append('\0');
            }
            QVector<QByteArray> excludedScopePrefixes;
            for (const QString& candidate : scopes)
            {
              if (candidate.compare(locator, Qt::CaseInsensitive) == 0
                  || !dedup::pathContains(locator, candidate))
              {
                continue;
              }
              const auto candidateKey =
                dedup::binaryPathKeyForDatabase(QStringView(candidate));
              if (!candidateKey.has_value())
              {
                countSucceeded = false;
                error = QStringLiteral("The configured scope has no canonical path identity: %1")
                          .arg(candidate);
                break;
              }
              QByteArray candidatePrefix = *candidateKey;
              if (candidatePrefix.size() < 2
                  || candidatePrefix.at(candidatePrefix.size() - 2) != '/'
                  || candidatePrefix.at(candidatePrefix.size() - 1) != '\0')
              {
                candidatePrefix.append('/');
                candidatePrefix.append('\0');
              }
              excludedScopePrefixes.push_back(std::move(candidatePrefix));
            }
            if (!countSucceeded)
            {
              break;
            }
            const std::array<std::pair<DatabaseManager::CacheValidationOrderingLane,
                                       DatabaseManager::CacheValidationTimestampLane>,
                             3>
              orderedLanes{{
                {DatabaseManager::CacheValidationOrderingLane::Untracked,
                 DatabaseManager::CacheValidationTimestampLane::NeverSuccessfullyVerified},
                {DatabaseManager::CacheValidationOrderingLane::Timestamped,
                 DatabaseManager::CacheValidationTimestampLane::NeverSuccessfullyVerified},
                {DatabaseManager::CacheValidationOrderingLane::Timestamped,
                 DatabaseManager::CacheValidationTimestampLane::SuccessfullyVerified},
              }};
            // Oldest-first partitions the same eligible set across three
            // disjoint indexed lanes. Canonical order reads the complete set
            // once through the path-key lane.
            const int orderedLaneCount =
              record.ordering == DatabaseManager::CacheValidationRunOrdering::OldestFirst ? 3 : 1;
            qint64 scopeRows = 0;
            for (int laneIndex = 0; laneIndex < orderedLaneCount; ++laneIndex)
            {
              DatabaseManager::CacheValidationCountRequest request;
              request.runId = runId;
              request.targetGeneration = record.targetGeneration;
              request.lane = orderedLanes[static_cast<std::size_t>(laneIndex)].first;
              request.untrackedOnly =
                record.ordering == DatabaseManager::CacheValidationRunOrdering::OldestFirst
                && request.lane == DatabaseManager::CacheValidationOrderingLane::Untracked;
              request.timestampLane = orderedLanes[static_cast<std::size_t>(laneIndex)].second;
              request.scopePathKeyPrefix = prefix;
              request.excludedScopePathKeyPrefixes = excludedScopePrefixes;
              const auto counted =
                DatabaseManager::countCacheValidationEligibleRowsFromDatabase(database, request);
              if (!counted.complete)
              {
                countSucceeded = false;
                error = counted.errorMessage;
                break;
              }
              scopeRows += counted.count;
            }
            if (!countSucceeded)
            {
              break;
            }
            totalRows += scopeRows;
            QSqlQuery scopeTarget(database);
            if (!scopeTarget.prepare(QStringLiteral(
                  "UPDATE cache_validation_run_scopes SET remaining_count=? "
                  "WHERE run_id=? AND scope_path_key=?")))
            {
              countSucceeded = false;
              error = scopeTarget.lastError().text();
              break;
            }
            scopeTarget.bindValue(0, scopeRows);
            scopeTarget.bindValue(1, runId);
            scopeTarget.bindValue(2, *key);
            if (!scopeTarget.exec())
            {
              countSucceeded = false;
              error = scopeTarget.lastError().text();
              break;
            }
          }
          if (countSucceeded)
          {
            operation.totalRows = totalRows;
            // Keep the prepared target durable as well. Recovery must not
            // reconstruct the total from a transient controller snapshot.
            QSqlQuery target(database);
            target.prepare(QStringLiteral(
              "UPDATE cache_validation_runs SET remaining_count=?, updated_ms=? WHERE id=?"));
            target.addBindValue(operation.totalRows);
            target.addBindValue(QDateTime::currentDateTimeUtc().toMSecsSinceEpoch());
            target.addBindValue(runId);
            if (!target.exec())
            {
              settlePreparedRun(target.lastError().text());
              return operation;
            }
          }
          else
          {
            settlePreparedRun(
              error.isEmpty() ? QStringLiteral("Unable to prepare the verification target count.")
                              : error);
            return operation;
          }
          operation.success = true;
          operation.runId = runId;
          operation.run.id = runId;
          operation.run.targetGeneration = record.targetGeneration;
          return operation;
        });
      }
      catch (const std::exception& error)
      {
        result.success = false;
        result.errorMessage = QString::fromUtf8(error.what());
      }
      return result;
    }));
}

void AppController::recoverManualCacheVerificationRuns()
{
  if (!m_databaseReady || !m_dbWriteCoordinator || !m_dbWriteCoordinator->ready()
      || m_manualCacheVerificationRunWatcher.isRunning())
  {
    return;
  }
  const std::shared_ptr<DbWriteCoordinator> writer = m_dbWriteCoordinator;
  m_manualCacheVerificationRecovering = true;
  m_manualCacheVerificationRunWatcher.setFuture(QtConcurrent::run([writer] {
    ManualCacheVerificationRunOperationResult result;
    try
    {
      result = writer->execute([](QSqlDatabase& database) {
        ManualCacheVerificationRunOperationResult operation;
        QString error;
        if (!DatabaseManager::markAbandonedCacheValidationRunsInterrupted(database, &error))
        {
          operation.errorMessage = error;
          return operation;
        }
        QSqlQuery query(database);
        if (!query.exec(QStringLiteral(
              "SELECT id FROM cache_validation_runs WHERE mode=1 AND state IN (4,6) "
              "ORDER BY id DESC LIMIT 1")))
        {
          operation.errorMessage = query.lastError().text();
          return operation;
        }
        if (!query.next())
        {
          operation.success = true;
          return operation;
        }
        const qint64 runId = query.value(0).toLongLong();
        auto run = DatabaseManager::loadCacheValidationRunFromDatabase(database, runId, &error);
        if (!run.has_value())
        {
          operation.errorMessage = error.isEmpty()
                                     ? QStringLiteral("Saved cache verification run was not found.")
                                     : error;
          return operation;
        }
        operation.success = true;
        operation.recovered = true;
        operation.runId = run->id;
        operation.run = *run;
        auto runScopes = DatabaseManager::loadCacheValidationRunScopesFromDatabase(
          database, run->id, &error);
        if (!error.isEmpty())
        {
          operation.success = false;
          operation.errorMessage = error;
          return operation;
        }

        // A crash can leave the top-level run and one or more scope rows at
        // different durable boundaries.  A scope with no remaining work is
        // already terminal even if its old state is Running/Interrupted (or
        // carries stale retry text). Normalize that scope before publishing
        // the recovered run so a later resume cannot reopen an exhausted lane.
        bool normalizedScope = false;
        const qint64 normalizationNow = QDateTime::currentDateTimeUtc().toMSecsSinceEpoch();
        for (auto& scope : runScopes)
        {
          if (scope.remainingCount != 0)
          {
            continue;
          }
          const bool scopeHasIssues = scope.unresolvedCount > 0;
          scope.state = scopeHasIssues
                          ? DatabaseManager::CacheValidationRunState::CompletedWithIssues
                          : DatabaseManager::CacheValidationRunState::Completed;
          if (scope.completedMs <= 0)
          {
            scope.completedMs = normalizationNow;
          }
          if (!scopeHasIssues)
          {
            scope.lastError.clear();
          }
          normalizedScope = true;
        }
        if (normalizedScope)
        {
          if (!database.transaction())
          {
            operation.success = false;
            operation.errorMessage = database.lastError().text();
            return operation;
          }
          for (const auto& scope : runScopes)
          {
            if (scope.remainingCount != 0)
            {
              continue;
            }
            if (!DatabaseManager::updateCacheValidationRunScopeToDatabase(
                  database, scope, &error, false))
            {
              database.rollback();
              operation.success = false;
              operation.errorMessage = error;
              return operation;
            }
          }
          if (!database.commit())
          {
            operation.success = false;
            operation.errorMessage = database.lastError().text();
            database.rollback();
            return operation;
          }
        }
        operation.runScopes = runScopes;
        if (!runScopes.isEmpty())
        {
          // Scope cursors and counters are committed in the same transaction as
          // each verified page.  The top-level row is a presentation summary
          // written afterward and can legitimately lag if the process exits at
          // that boundary.  Reconstruct it from the durable scope rows so
          // restart never regresses already-checkpointed progress.
          auto saturatingAdd = [](const qint64 current, const qint64 value) {
            const qint64 bounded = qMax<qint64>(0, value);
            return current > std::numeric_limits<qint64>::max() - bounded
                     ? std::numeric_limits<qint64>::max()
                     : current + bounded;
          };
          qint64 checked = 0;
          qint64 remaining = 0;
          qint64 removed = 0;
          qint64 changed = 0;
          qint64 unresolved = 0;
          bool remainingUnknown = false;
          for (const auto& scope : runScopes)
          {
            checked = saturatingAdd(checked, scope.checkedCount);
            removed = saturatingAdd(removed, scope.removedCount);
            changed = saturatingAdd(changed, scope.changedCount);
            unresolved = saturatingAdd(unresolved, scope.unresolvedCount);
            if (scope.remainingCount < 0)
            {
              remainingUnknown = true;
            }
            else
            {
              remaining = saturatingAdd(remaining, scope.remainingCount);
            }
          }
          operation.run.checkedCount = checked;
          operation.run.remainingCount = remainingUnknown ? -1 : remaining;
          operation.run.removedCount = removed;
          operation.run.changedCount = changed;
          operation.run.unresolvedCount = unresolved;
        }
        if (operation.run.remainingCount < 0)
        {
          operation.totalRows = -1;
        }
        else
        {
          operation.totalRows =
            operation.run.checkedCount
                > std::numeric_limits<qint64>::max() - operation.run.remainingCount
              ? std::numeric_limits<qint64>::max()
              : operation.run.checkedCount + operation.run.remainingCount;
        }
        operation.hasIssues = std::any_of(
          runScopes.cbegin(), runScopes.cend(), [](const auto& scope) {
            return scope.state
                     == DatabaseManager::CacheValidationRunState::CompletedWithIssues
                   || scope.unresolvedCount > 0;
          });
        return operation;
      });
    }
    catch (const std::exception& error)
    {
      result.errorMessage = QString::fromUtf8(error.what());
    }
    return result;
  }));
}

void AppController::onManualCacheVerificationRunReserved()
{
  const ManualCacheVerificationRunOperationResult result =
    m_manualCacheVerificationRunWatcher.result();
  const bool recovering = m_manualCacheVerificationRecovering;
  const bool startAfterRecovery = m_manualCacheVerificationStartAfterRecovery;
  m_manualCacheVerificationRecovering = false;
  m_manualCacheVerificationStartAfterRecovery = false;
  if (!result.success)
  {
    if (recovering)
    {
      if (startAfterRecovery)
      {
        m_manualCacheVerification = false;
        m_cacheHealthVerificationInProgress = false;
        setCacheVerificationState(
          CacheVerificationState::Failed,
          result.errorMessage.isEmpty()
            ? QStringLiteral("Saved cache-verification recovery failed before Verify all now could start.")
            : result.errorMessage);
      }
      setBackgroundCleanupInfo(
        QStringLiteral("Saved cache verification could not be recovered: %1")
          .arg(result.errorMessage));
      // Recovery is a restartable background operation.  If it fails before
      // a resumable run is attached, release the maintenance lane so the
      // ordinary verifier can still make progress.
      scheduleBackgroundMaintenance();
      emit cacheVerificationChanged();
      emit cacheHealthChanged();
      return;
    }
    m_manualCacheVerification = false;
    m_cacheVerificationSavedRunCompatible = false;
    setCacheVerificationState(
      CacheVerificationState::Failed,
      result.errorMessage.isEmpty() ? QStringLiteral("Could not reserve a verification run.")
                                    : result.errorMessage);
    m_cacheHealthVerificationInProgress = false;
    scheduleBackgroundMaintenance();
    emit cacheHealthChanged();
    return;
  }
  if (recovering)
  {
    m_cacheVerificationRunScopes = result.runScopes;
    m_cacheVerificationCurrentScope.clear();
    if (!result.runScopes.isEmpty())
    {
      const auto currentScope = std::find_if(
        result.runScopes.cbegin(), result.runScopes.cend(), [&](const auto& scope) {
          return !result.run.currentScopePathKey.isEmpty()
                 && scope.scopePathKey == result.run.currentScopePathKey;
        });
      const auto firstPending = std::find_if(
        result.runScopes.cbegin(), result.runScopes.cend(), [](const auto& scope) {
          return scope.remainingCount != 0;
        });
      const auto selectedScope = currentScope != result.runScopes.cend()
                                   ? currentScope
                                   : (firstPending != result.runScopes.cend()
                                        ? firstPending
                                        : result.runScopes.cbegin());
      m_cacheVerificationCurrentScope = selectedScope->scopeLocator;
      m_cacheHealthCurrentScope = m_cacheVerificationCurrentScope;
    }
    if (!result.recovered)
    {
      if (startAfterRecovery)
      {
        // No resumable run was found; the accepted request can now reserve
        // its own ManualFull run without requiring another click.
        m_manualCacheVerification = true;
        m_cacheVerificationMode = CacheVerificationMode::ManualFull;
        setCacheVerificationState(CacheVerificationState::Preparing);
        updateCacheHealthPhase(CacheHealthPhase::Queued);
        setBackgroundCleanupInfo(QStringLiteral("Preparing full cache verification..."));
        emit cacheHealthChanged();
        QTimer::singleShot(0, this, &AppController::continueStartingFullCacheVerification);
        return;
      }
      emit cacheVerificationChanged();
      emit cacheHealthChanged();
      scheduleBackgroundMaintenance();
      return;
    }
    if (startAfterRecovery)
    {
      // A saved interrupted run was recovered while a fresh Verify-all
      // request was waiting.  Keep the request authoritative and supersede
      // the recovered run before reserving a new snapshot.
      const auto& recoveredRun = result.run;
      m_manualCacheVerification = true;
      m_cacheVerificationNumericRunId = recoveredRun.id;
      m_cacheVerificationRunId = QString::number(recoveredRun.id);
      m_cacheVerificationTargetGeneration = recoveredRun.targetGeneration;
      m_cacheVerificationConfigurationDigest = recoveredRun.configurationDigest;
      setCacheVerificationState(
        CacheVerificationState::Superseded,
        QStringLiteral("The saved verification was superseded by Verify all now."));
      m_cacheVerificationNumericRunId = 0;
      m_cacheVerificationRunId.clear();
      m_cacheVerificationTargetGeneration = 0;
      m_cacheVerificationSavedRunCompatible = false;
      m_manualCacheVerification = true;
      m_cacheVerificationMode = CacheVerificationMode::ManualFull;
      setCacheVerificationState(CacheVerificationState::Preparing);
      updateCacheHealthPhase(CacheHealthPhase::Queued);
      setBackgroundCleanupInfo(QStringLiteral("Preparing full cache verification..."));
      emit cacheHealthChanged();
      QTimer::singleShot(0, this, &AppController::continueStartingFullCacheVerification);
      return;
    }
    const auto& run = result.run;
    if (run.targetGeneration <= 0)
    {
      // A run without an immutable scan-run snapshot would query current
      // rows while retaining the old target, so checked_count could exceed
      // that target and later rows could leak into the pass. Retire it
      // instead of dispatching an unbounded zero-generation helper request.
      m_manualCacheVerification = true;
      m_cacheVerificationNumericRunId = run.id;
      m_cacheVerificationRunId = QString::number(run.id);
      m_cacheVerificationTargetGeneration = run.targetGeneration;
      m_cacheVerificationConfigurationDigest = run.configurationDigest;
      m_cacheVerificationSavedRunCompatible = false;
      setCacheVerificationState(
        CacheVerificationState::Superseded,
        QStringLiteral(
          "The saved verification has no bounded snapshot; start a fresh full pass."));
      m_manualCacheVerification = false;
      m_cacheHealthVerificationInProgress = false;
      setBackgroundCleanupInfo(QStringLiteral(
        "An unbounded full verification was retired safely; Verify all now will create a fresh snapshot."));
      scheduleBackgroundMaintenance();
      return;
    }
    const QByteArray expectedDigest =
      cacheVerificationConfigurationDigest(m_scopes, m_excludedScopes);
    if (run.configurationDigest != expectedDigest)
    {
      // A saved run from a different scope/exclusion configuration is never
      // resumed against this database snapshot.  Persist the explicit
      // superseded state, then leave automatic maintenance available.
      m_manualCacheVerification = true;
      m_cacheVerificationNumericRunId = run.id;
      m_cacheVerificationRunId = QString::number(run.id);
      m_cacheVerificationConfigurationDigest = run.configurationDigest;
      m_cacheVerificationSavedRunCompatible = false;
      setCacheVerificationState(
        CacheVerificationState::Superseded,
        QStringLiteral("The saved verification no longer matches the configured scopes."));
      m_manualCacheVerification = false;
      setBackgroundCleanupInfo(QStringLiteral(
        "A saved full verification was superseded because the configured scopes changed."));
      scheduleBackgroundMaintenance();
      return;
    }
    m_manualCacheVerification = true;
    m_cacheVerificationMode = CacheVerificationMode::ManualFull;
    m_cacheVerificationNumericRunId = run.id;
    m_cacheVerificationRunId = QString::number(run.id);
    m_cacheVerificationTargetGeneration = run.targetGeneration;
    m_cacheVerificationConfigurationDigest = run.configurationDigest;
    m_cacheVerificationOrder = run.ordering == DatabaseManager::CacheValidationRunOrdering::OldestFirst
                                 ? CacheVerificationOrder::OldestFirst
                                 : CacheVerificationOrder::Canonical;
    m_cacheVerificationPrioritizeOldest =
      m_cacheVerificationOrder == CacheVerificationOrder::OldestFirst;
    m_cacheVerificationChecked = run.checkedCount;
    m_cacheVerificationTotal = result.totalRows;
    m_cacheVerificationRemaining = run.remainingCount;
    m_cacheVerificationRemoved = run.removedCount;
    m_cacheVerificationChanged = run.changedCount;
    m_cacheVerificationUnresolved = run.unresolvedCount;
    m_cacheVerificationEncounteredIssues = result.hasIssues || run.unresolvedCount > 0;
    m_cacheVerificationSavedRunCompatible = true;
    if (m_cacheVerificationRemaining == 0)
    {
      // A pause/cancel can race the final durable scope checkpoint. The
      // immutable target is already exhausted, so reopening the helper would
      // repeat an ordering lane and corrupt the checked/target invariant.
      const bool completedWithIssues = m_cacheVerificationEncounteredIssues;
      setCacheVerificationState(
        completedWithIssues ? CacheVerificationState::CompletedWithIssues
                            : CacheVerificationState::Completed,
        completedWithIssues
          ? QStringLiteral("Completed with unavailable or unresolved paths.")
          : QString());
      m_manualCacheVerification = false;
      m_cacheVerificationSavedRunCompatible = false;
      m_cacheHealthVerificationInProgress = false;
      m_cacheHealthLastRun = QDateTime::currentDateTime().toString(Qt::ISODateWithMs);
      updateCacheHealthPhase(
        completedWithIssues ? CacheHealthPhase::Error : CacheHealthPhase::Complete);
      setBackgroundCleanupInfo(
        completedWithIssues ? QStringLiteral("Full cache verification completed with issues.")
                            : QStringLiteral("Full cache verification completed."));
      requestCacheHealthSummary();
      scheduleBackgroundMaintenance();
      return;
    }
    setCacheVerificationState(
      run.state == DatabaseManager::CacheValidationRunState::Paused
        ? CacheVerificationState::Paused
        : CacheVerificationState::Interrupted,
      QStringLiteral("A previous full verification can be resumed."));
    requestCacheHealthSummary();
    return;
  }
  m_cacheVerificationNumericRunId = result.runId;
  m_cacheVerificationRunId = QString::number(result.runId);
  m_cacheVerificationTargetGeneration = result.run.targetGeneration;
  m_cacheVerificationTotal = result.totalRows;
  m_cacheVerificationRemaining = result.totalRows;
  m_cacheVerificationSavedRunCompatible = true;
  m_cacheVerificationEncounteredIssues = false;
  m_cacheVerificationWaitReason.clear();

  // Pause/cancel/restart may be requested while the durable reservation is
  // still being created.  There is no helper token to cancel yet, so settle
  // the freshly reserved run here instead of silently starting its first
  // slice after the user's request.
  if (m_manualCacheVerificationRestartPending)
  {
    m_manualCacheVerificationRestartPending = false;
    m_manualCacheVerificationCancelRequested = false;
    m_manualCacheVerificationPauseRequested = false;
    setCacheVerificationState(
      CacheVerificationState::Superseded,
      QStringLiteral("The prepared verification run was superseded before scanning began."));
    m_cacheHealthVerificationInProgress = false;
    m_manualCacheVerification = false;
    m_cacheVerificationRunId.clear();
    m_cacheVerificationNumericRunId = 0;
    m_cacheVerificationTargetGeneration = 0;
    m_cacheVerificationSavedRunCompatible = false;
    updateCacheHealthPhase(CacheHealthPhase::Interrupted);
    emit cacheHealthChanged();
    QTimer::singleShot(0, this, &AppController::startFullCacheVerification);
    return;
  }
  if (m_manualCacheVerificationCancelRequested || m_manualCacheVerificationPauseRequested)
  {
    const bool cancelled = m_manualCacheVerificationCancelRequested;
    m_manualCacheVerificationCancelRequested = false;
    m_manualCacheVerificationPauseRequested = false;
    setCacheVerificationState(
      cancelled ? CacheVerificationState::Interrupted : CacheVerificationState::Paused,
      cancelled ? QStringLiteral("Full cache verification was cancelled before its first slice.")
                 : QStringLiteral("Full cache verification is paused at its reservation boundary."));
    m_cacheHealthVerificationInProgress = false;
    updateCacheHealthPhase(CacheHealthPhase::Interrupted);
    setBackgroundCleanupInfo(
      cancelled ? QStringLiteral("Full cache verification cancelled; progress was saved.")
                : QStringLiteral("Full cache verification paused."));
    if (cancelled)
    {
      scheduleBackgroundMaintenance();
    }
    emit cacheHealthChanged();
    return;
  }
  setCacheVerificationState(CacheVerificationState::Running);
  m_cacheHealthVerificationInProgress = true;
  emit cacheHealthChanged();
  QTimer::singleShot(0, this, &AppController::dispatchNextManualCacheVerificationSlice);
}

void AppController::persistManualCacheVerificationRun(
  const DatabaseManager::CacheValidationRunState state, const QString& errorMessage)
{
  if (m_shuttingDown || m_cacheVerificationNumericRunId <= 0 || !m_dbWriteCoordinator
      || !m_dbWriteCoordinator->ready())
  {
    return;
  }
  DatabaseManager::CacheValidationRunRecord run;
  run.id = m_cacheVerificationNumericRunId;
  run.state = state;
  run.mode = DatabaseManager::CacheValidationRunMode::ManualFull;
  run.ordering = m_cacheVerificationOrder == CacheVerificationOrder::OldestFirst
                   ? DatabaseManager::CacheValidationRunOrdering::OldestFirst
                   : DatabaseManager::CacheValidationRunOrdering::Canonical;
  run.targetGeneration = m_cacheVerificationTargetGeneration;
  run.checkedCount = m_cacheVerificationChecked;
  run.remainingCount = m_cacheVerificationRemaining;
  run.removedCount = m_cacheVerificationRemoved;
  run.changedCount = m_cacheVerificationChanged;
  run.unresolvedCount = m_cacheVerificationUnresolved;
  run.currentScopePathKey = dedup::binaryPathKeyForDatabase(
                              QStringView(m_cacheVerificationCurrentScope))
                              .value_or(QByteArray{});
  run.lastError = errorMessage;
  const qint64 wallClockNow = QDateTime::currentDateTimeUtc().toMSecsSinceEpoch();
  // Several state transitions can be emitted in one event-loop turn. Give
  // every snapshot a strictly increasing durable revision so writer tasks
  // cannot tie and apply an older terminal/Running state after a newer one.
  const qint64 now = qMax(wallClockNow, m_cacheVerificationLastPersistRevisionMs + 1);
  m_cacheVerificationLastPersistRevisionMs = now;
  run.updatedMs = now;
  run.finishedMs = (state == DatabaseManager::CacheValidationRunState::Completed
                    || state == DatabaseManager::CacheValidationRunState::CompletedWithIssues
                    || state == DatabaseManager::CacheValidationRunState::Failed
                    || state == DatabaseManager::CacheValidationRunState::Interrupted
                    || state == DatabaseManager::CacheValidationRunState::Superseded)
                     ? now
                     : 0;
  const auto writer = m_dbWriteCoordinator;
  const auto persistenceFuture = QtConcurrent::run([writer, run] {
    try
    {
      writer->execute([run](QSqlDatabase& database) {
        QString error;
        const auto existing = DatabaseManager::loadCacheValidationRunFromDatabase(
          database, run.id, &error);
        if (!existing.has_value())
        {
          qCWarning(dedup::diagnostics::database)
            << "Unable to persist manual cache verification state" << run.id << error;
          return;
        }
        DatabaseManager::CacheValidationRunRecord next = *existing;
        next.state = run.state;
        next.checkedCount = run.checkedCount;
        next.remainingCount = run.remainingCount;
        next.removedCount = run.removedCount;
        next.changedCount = run.changedCount;
        next.unresolvedCount = run.unresolvedCount;
        next.currentScopePathKey = run.currentScopePathKey;
        next.lastError = run.lastError;
        next.updatedMs = run.updatedMs;
        next.finishedMs = run.finishedMs;
        if (!DatabaseManager::updateCacheValidationRunToDatabase(
              database, next, &error))
        {
          qCWarning(dedup::diagnostics::database)
            << "Unable to persist manual cache verification state" << run.id << error;
        }
      });
    }
    catch (...)
    {
    }
  });
  Q_UNUSED(persistenceFuture);
}

void AppController::refreshCacheHealthPresentation()
{
  QVector<QVariantMap> nextRows;
  nextRows.reserve(m_scopes.size());
  qint64 unavailable = 0;
  qint64 unresolved = 0;
  qint64 removed = 0;
  qint64 changedRows = 0;

  QHash<QString, DatabaseManager::CacheValidationScopeSummary> summariesByScope;
  if (m_cacheHealthSummaryLoaded && m_cacheHealthSummarySchemaAvailable)
  {
    summariesByScope.reserve(m_cacheHealthSummaries.size());
    for (const DatabaseManager::CacheValidationScopeSummary& summary :
         std::as_const(m_cacheHealthSummaries))
    {
      const QString scope = dedup::normalizePathForCompare(summary.scopeLocator);
      if (!scope.isEmpty())
      {
        summariesByScope.insert(scope, summary);
      }
    }
  }
  QHash<QString, DatabaseManager::CacheValidationRunScopeRecord> manualRunByScope;
  manualRunByScope.reserve(m_cacheVerificationRunScopes.size());
  for (const auto& scope : std::as_const(m_cacheVerificationRunScopes))
  {
    const QString locator = dedup::normalizePathForCompare(scope.scopeLocator);
    if (!locator.isEmpty())
    {
      manualRunByScope.insert(locator, scope);
    }
  }
  const bool authoritative = m_cacheHealthSummaryLoaded && m_cacheHealthSummarySchemaAvailable;

  for (const QString& scope : m_scopes)
  {
    QVariantMap row;
    row.insert(QStringLiteral("scope"), scope);
    row.insert(QStringLiteral("enabled"), m_enabledScopes.contains(scope));
    row.insert(QStringLiteral("state"), QStringLiteral("not verified"));
    row.insert(QStringLiteral("stateLabel"), QStringLiteral("Not verified"));
    row.insert(QStringLiteral("checked"), 0);
    row.insert(QStringLiteral("removed"), 0);
    row.insert(QStringLiteral("changed"), 0);
    row.insert(QStringLiteral("unavailable"), false);
    row.insert(QStringLiteral("unresolved"), 0);
    row.insert(QStringLiteral("lastVerified"), m_cacheHealthLastRun);
    row.insert(QStringLiteral("lastStarted"), QString());
    row.insert(QStringLiteral("lastCompleted"), QString());
    row.insert(QStringLiteral("cursorPathKey"), QString());
    row.insert(QStringLiteral("cursorRowId"), 0);
    row.insert(QStringLiteral("scopePathKey"), QString());
    row.insert(QStringLiteral("authoritative"), authoritative);
    row.insert(QStringLiteral("reason"), QString());
    row.insert(QStringLiteral("manualRun"), false);
    row.insert(QStringLiteral("runStateLabel"), QString());
    row.insert(QStringLiteral("runChecked"), 0);
    row.insert(QStringLiteral("runTotal"), -1);
    row.insert(QStringLiteral("runRemaining"), -1);
    row.insert(QStringLiteral("runUnresolved"), 0);
    row.insert(QStringLiteral("runWithIssues"), false);

    if (authoritative)
    {
      const auto summaryIt = summariesByScope.constFind(dedup::normalizePathForCompare(scope));
      if (summaryIt != summariesByScope.cend())
      {
        const DatabaseManager::CacheValidationScopeSummary& summary = summaryIt.value();
        const qint64 activeFindings = qMax<qint64>(0, summary.activeFindingCount);
        const QString state = cacheValidationStateKey(summary.state);
        const bool scopeAvailable = summary.available;
        const QString reason = summary.lastError.trimmed().isEmpty() && !scopeAvailable
                                 ? QStringLiteral(
                                     "Scope is unavailable; reconnect it and verify again.")
                                 : summary.lastError;
        row.insert(
          QStringLiteral("state"), scopeAvailable ? state : QStringLiteral("unavailable"));
        row.insert(
          QStringLiteral("stateLabel"),
          scopeAvailable ? cacheValidationStateLabel(summary.state)
                         : QStringLiteral("Unavailable"));
        row.insert(QStringLiteral("checked"), qMax<qint64>(0, summary.checkedCount));
        row.insert(QStringLiteral("removed"), qMax<qint64>(0, summary.removedCount));
        row.insert(QStringLiteral("changed"), qMax<qint64>(0, summary.changedCount));
        row.insert(QStringLiteral("unresolved"), activeFindings);
        row.insert(QStringLiteral("activeFindingCount"), activeFindings);
        row.insert(QStringLiteral("unavailable"), !scopeAvailable);
        row.insert(QStringLiteral("lastStarted"), cacheValidationTimestamp(summary.lastStartedMs));
        row.insert(
          QStringLiteral("lastCompleted"), cacheValidationTimestamp(summary.lastCompletedMs));
        row.insert(QStringLiteral("lastVerified"), cacheValidationTimestamp(summary.lastCompletedMs));
        row.insert(
          QStringLiteral("cursorPathKey"), QString::fromLatin1(summary.cursorPathKey.toHex()));
        row.insert(QStringLiteral("cursorRowId"), summary.cursorRowId);
        row.insert(
          QStringLiteral("scopePathKey"), QString::fromLatin1(summary.scopePathKey.toHex()));
        row.insert(QStringLiteral("reason"), reason);
        removed += qMax<qint64>(0, summary.removedCount);
        changedRows += qMax<qint64>(0, summary.changedCount);
        unresolved += activeFindings;
        unavailable += scopeAvailable ? 0 : 1;
      }
    }
    else
    {
      // Until the cache-health summary has been loaded, show scan progress.
      // Once the sweep summary is available, scan progress is deliberately
      // not used as cache-health evidence.
      for (const QVariant& progressVariant : m_scanScopeProgress)
      {
        const QVariantMap progress = progressVariant.toMap();
        if (progress.value(QStringLiteral("locator")).toString().compare(
              scope, Qt::CaseInsensitive)
            != 0)
        {
          continue;
        }

        const QString state = progress.value(QStringLiteral("state")).toString();
        const qint64 activeIssues =
          qMax<qint64>(0, progress.value(QStringLiteral("activeIssues")).toLongLong());
        const bool sourceUnavailable =
          progress.value(QStringLiteral("sourceHealthWarning")).toBool()
          || state == QStringLiteral("attention");
        const QString reason = progress.value(QStringLiteral("deferralReason")).toString().isEmpty()
                                 ? progress.value(QStringLiteral("journalFallbackReason"))
                                     .toString()
                                 : progress.value(QStringLiteral("deferralReason")).toString();

        row.insert(QStringLiteral("state"), state);
        row.insert(
          QStringLiteral("stateLabel"),
          state == QStringLiteral("complete")
            ? QStringLiteral("Verified")
            : state == QStringLiteral("attention") ? QStringLiteral("Needs verification")
                                                    : QStringLiteral("Pending verification"));
        row.insert(QStringLiteral("checked"), progress.value(QStringLiteral("filesProcessed")));
        row.insert(QStringLiteral("unresolved"), activeIssues);
        row.insert(QStringLiteral("unavailable"), sourceUnavailable);
        row.insert(QStringLiteral("reason"), reason);
        unresolved += activeIssues;
        unavailable += sourceUnavailable ? 1 : 0;
        break;
      }
    }
    const auto runScopeIt = manualRunByScope.constFind(dedup::normalizePathForCompare(scope));
    if (runScopeIt != manualRunByScope.cend())
    {
      const auto& runScope = runScopeIt.value();
      const bool withIssues =
        runScope.state == DatabaseManager::CacheValidationRunState::CompletedWithIssues;
      row.insert(QStringLiteral("manualRun"), true);
      row.insert(QStringLiteral("runStateLabel"), cacheValidationRunStateLabel(runScope.state));
      const qint64 runChecked = qMax<qint64>(0, runScope.checkedCount);
      const qint64 runRemaining = runScope.remainingCount;
      const qint64 runTotal = runRemaining < 0
                                ? -1
                                : (runChecked
                                     > std::numeric_limits<qint64>::max()
                                         - qMax<qint64>(0, runRemaining)
                                     ? std::numeric_limits<qint64>::max()
                                     : runChecked + qMax<qint64>(0, runRemaining));
      row.insert(QStringLiteral("runChecked"), runChecked);
      row.insert(QStringLiteral("runTotal"), runTotal);
      row.insert(QStringLiteral("runRemaining"), runScope.remainingCount);
      row.insert(QStringLiteral("runUnresolved"), qMax<qint64>(0, runScope.unresolvedCount));
      row.insert(QStringLiteral("runWithIssues"), withIssues);
      if (row.value(QStringLiteral("reason")).toString().isEmpty()
          && !runScope.lastError.isEmpty())
      {
        row.insert(QStringLiteral("reason"), runScope.lastError);
      }
    }
    nextRows.push_back(std::move(row));
  }

  QString nextStatus = m_cacheHealthStatus;
  if (!m_backgroundCleanupInfo.isEmpty())
  {
    nextStatus = m_backgroundCleanupInfo;
  }
  else if (!m_cacheHealthSummaryError.isEmpty())
  {
    nextStatus = QStringLiteral("Couldn't load the summary.");
  }
  else if (m_cacheHealthSummaryLoaded && !m_cacheHealthSummarySchemaAvailable)
  {
    nextStatus = QStringLiteral("Summary not available.");
  }
  else if (authoritative)
  {
    if (m_cacheHealthVerificationInProgress)
    {
      nextStatus = QStringLiteral("%1%2 · checked %3")
                     .arg(cacheHealthPhaseLabel())
                     .arg(m_cacheHealthCurrentScope.isEmpty()
                            ? QString()
                            : QStringLiteral(" (%1)").arg(m_cacheHealthCurrentScope))
                     .arg(formatCountForUi(m_cacheHealthCheckedThisRun));
      if (!m_cacheHealthWaitReason.isEmpty())
      {
        nextStatus += QStringLiteral(" · %1").arg(m_cacheHealthWaitReason);
      }
    }
    else
    {
      nextStatus = QStringLiteral("Up to date.");
    }
  }
  const bool presentationChanged = nextRows != m_cacheHealthScopeRows
                       || removed != m_cacheHealthConfirmedStaleCount
                       || changedRows != m_cacheHealthChangedCount
                       || unavailable != m_cacheHealthUnavailableCount
                       || unresolved != m_cacheHealthUnresolvedCount
                       || nextStatus != m_cacheHealthStatus;
  if (authoritative)
  {
    m_cacheHealthConfirmedStaleCount = removed;
    m_cacheHealthChangedCount = changedRows;
  }
  m_cacheHealthUnavailableCount = unavailable;
  m_cacheHealthUnresolvedCount = unresolved;
  m_cacheHealthStatus = nextStatus;
  m_cacheHealthScopeRows = std::move(nextRows);
  if (presentationChanged)
  {
    emit cacheHealthChanged();
  }
}

void AppController::requestCacheHealthSummary()
{
  if (m_shuttingDown
      || m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending
      || !m_databaseReady
      || m_database.databasePath().isEmpty())
  {
    return;
  }
  if (m_cacheHealthSummaryWatcher.isRunning())
  {
    m_cacheHealthSummaryRefreshPending = true;
    return;
  }
  if (m_databaseReadCoordinator && !m_databaseReadCoordinator->admissionOpen())
  {
    // A scan checkpoint/reader barrier owns the admission boundary. Keep the
    // last durable summary visible and coalesce this refresh for the next
    // safe boundary instead of opening a new SQLite snapshot.
    m_cacheHealthSummaryRefreshPending = true;
    return;
  }
  startCacheHealthSummaryLoad();
}

void AppController::startCacheHealthSummaryLoad()
{
  if (m_shuttingDown
      || m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending
      || !m_databaseReady
      || m_database.databasePath().isEmpty())
  {
    return;
  }

  const QString databasePath = m_database.databasePath();
  const quint64 requestGeneration = ++m_cacheHealthSummaryGeneration;
  const quint64 dataEpoch = m_dataEpoch;
  const qint64 manualRunId = m_cacheVerificationNumericRunId;
  const auto cancellationToken = std::make_shared<std::atomic_bool>(false);
  const std::shared_ptr<DatabaseReadCoordinator> readCoordinator = m_databaseReadCoordinator;
  m_cacheHealthSummaryCancelToken = cancellationToken;
  m_cacheHealthSummaryRefreshPending = false;
  emit cacheHealthChanged();

  QFuture<CacheHealthSummaryLoadResult> future = QtConcurrent::run(
    [databasePath, cancellationToken, requestGeneration, dataEpoch, manualRunId, readCoordinator]() {
      CacheHealthSummaryLoadResult result;
      result.requestGeneration = requestGeneration;
      result.dataEpoch = dataEpoch;
      result.manualRunId = manualRunId;

      if (cancellationToken->load(std::memory_order_acquire))
      {
        return result;
      }

      const dedup::OperationContext context{
        dedup::diagnostics::createOperationId(QStringLiteral("cache-health-summary")),
        dataEpoch,
        cancellationToken};
      auto readLease = acquireDatabaseQueryReadLease(
        readCoordinator, DatabaseReadKind::Other, context);
      if (!readLease.has_value())
      {
        result.summary.errorMessage =
          QStringLiteral("Cache-health summary was deferred while the database is saving.");
        return result;
      }

      const QString connectionName =
        QStringLiteral("cache_health_summary_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
      QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
      database.setDatabaseName(databasePath);
      database.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
      if (!database.open())
      {
        result.summary.errorMessage = database.lastError().text();
        database = QSqlDatabase();
        QSqlDatabase::removeDatabase(connectionName);
        return result;
      }
      QString foreignKeyError;
      if (!dedup::enableAndVerifyForeignKeys(database, &foreignKeyError))
      {
        result.summary.errorMessage = foreignKeyError;
        database.close();
        database = QSqlDatabase();
        QSqlDatabase::removeDatabase(connectionName);
        return result;
      }

      result.summary = DatabaseManager::loadCacheValidationScopeSummariesFromDatabase(
        database, cancellationToken.get());
      if (manualRunId > 0 && !cancellationToken->load(std::memory_order_acquire))
      {
        result.manualRunScopes = DatabaseManager::loadCacheValidationRunScopesFromDatabase(
          database, manualRunId, &result.manualRunScopesError);
      }
      database.close();
      database = QSqlDatabase();
      QSqlDatabase::removeDatabase(connectionName);
      return result;
    });
  m_cacheHealthSummaryWatcher.setFuture(std::move(future));
  // cacheVerificationCanStart() deliberately waits for this short read lease
  // so a manual run cannot begin while a summary snapshot is still open.
  // Its Q_PROPERTY uses cacheVerificationChanged as the notifier, therefore
  // both edges of the watcher lifecycle must invalidate that binding.
  emit cacheVerificationChanged();
}

void AppController::onCacheHealthSummaryFinished()
{
  const CacheHealthSummaryLoadResult result = m_cacheHealthSummaryWatcher.result();
  m_cacheHealthSummaryCancelToken.reset();
  const auto resumeDeferredScan = qScopeGuard([this]() {
    if (m_scanStartDeferredForDatabaseReader)
    {
      QTimer::singleShot(0, this, &AppController::resumeDeferredScanStartAfterDatabaseReader);
    }
  });
  emit cacheVerificationChanged();
  emit cacheHealthChanged();

  if (m_shuttingDown)
  {
    m_manualCacheVerificationStartAfterSummary = false;
    return;
  }
  if (m_manualCacheVerificationStartAfterSummary)
  {
    // A direct user request owns the foreground maintenance lane. Do not
    // launch a coalesced summary successor after its cancelled reader closes;
    // the manual run publishes a fresh durable summary at its next boundary.
    m_manualCacheVerificationStartAfterSummary = false;
    m_cacheHealthSummaryRefreshPending = false;
    QTimer::singleShot(0, this, &AppController::continueStartingFullCacheVerification);
    return;
  }
  if (
    result.dataEpoch != m_dataEpoch || result.requestGeneration != m_cacheHealthSummaryGeneration)
  {
    if (m_cacheHealthSummaryRefreshPending)
    {
      m_cacheHealthSummaryRefreshPending = false;
      requestCacheHealthSummary();
    }
    return;
  }

  if (result.summary.errorMessage.startsWith(QStringLiteral("Cache-health summary was deferred")))
  {
    m_cacheHealthSummaryRefreshPending = true;
    return;
  }

  if (result.summary.errorMessage.isEmpty())
  {
    m_cacheHealthSummaryLoaded = true;
    m_cacheHealthSummarySchemaAvailable = result.summary.schemaAvailable;
    m_cacheHealthSummaries = result.summary.scopes;
    m_cacheHealthSummaryError.clear();
  }
  else if (!m_cacheHealthSummaryLoaded)
  {
    // No prior snapshot exists, so allow the compatibility presentation to
    // explain why authoritative summaries are unavailable.
    m_cacheHealthSummaryLoaded = true;
    m_cacheHealthSummarySchemaAvailable = false;
    m_cacheHealthSummaries.clear();
  }
  if (result.manualRunId == m_cacheVerificationNumericRunId
      && result.manualRunScopesError.isEmpty())
  {
    m_cacheVerificationRunScopes = result.manualRunScopes;
  }
  if (!result.summary.errorMessage.isEmpty())
  {
    m_cacheHealthSummaryError = result.summary.errorMessage;
  }
  refreshCacheHealthPresentation();

  if (m_cacheHealthSummaryRefreshPending)
  {
    m_cacheHealthSummaryRefreshPending = false;
    requestCacheHealthSummary();
  }
}

void AppController::verifyCacheHealth()
{
  startFullCacheVerification();
}

void AppController::setCacheVerificationOrder(const int order)
{
  const CacheVerificationOrder next = order == static_cast<int>(CacheVerificationOrder::Canonical)
                                        ? CacheVerificationOrder::Canonical
                                        : CacheVerificationOrder::OldestFirst;
  if (m_cacheVerificationOrder == next)
  {
    return;
  }
  if (m_manualCacheVerification
      && (m_cacheVerificationState == CacheVerificationState::Preparing
          || m_cacheVerificationState == CacheVerificationState::Running
          || m_cacheVerificationState == CacheVerificationState::Pausing
          || m_cacheVerificationState == CacheVerificationState::Paused
          || m_cacheVerificationState == CacheVerificationState::Cancelling
          || m_cacheVerificationState == CacheVerificationState::Interrupted))
  {
    setBackgroundCleanupInfo(QStringLiteral(
      "Restart the saved full verification before changing its ordering."));
    emit cacheHealthChanged();
    return;
  }
  m_cacheVerificationOrder = next;
  m_cacheVerificationPrioritizeOldest = next == CacheVerificationOrder::OldestFirst;
  QSettings().setValue(
    QStringLiteral("CacheVerification/PrioritizeOldest"), m_cacheVerificationPrioritizeOldest);
  emit cacheVerificationChanged();
  emit cacheHealthChanged();
}

void AppController::setCacheVerificationPrioritizeOldest(const bool enabled)
{
  setCacheVerificationOrder(
    enabled ? static_cast<int>(CacheVerificationOrder::OldestFirst)
            : static_cast<int>(CacheVerificationOrder::Canonical));
}

void AppController::startFullCacheVerification()
{
  if (m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending)
  {
    setStatus(QStringLiteral("Wait for saved scan data to finish clearing."));
    return;
  }
  if (m_manualCacheVerification
      && (m_cacheVerificationState == CacheVerificationState::Paused
          || m_cacheVerificationState == CacheVerificationState::Interrupted))
  {
    if (m_cacheVerificationRemaining != 0)
    {
      resumeFullCacheVerification();
      return;
    }

    // A pause/cancel can race the final scope checkpoint.  The saved target
    // is already exhausted, so reopening it would re-enter an ordering lane
    // and let the checked count exceed the immutable target.  Finish the old
    // run while its durable identity is still attached, then let this click
    // create a fresh snapshot below.
    const bool completedWithIssues =
      m_cacheVerificationEncounteredIssues || m_cacheVerificationUnresolved > 0;
    setCacheVerificationState(
      completedWithIssues ? CacheVerificationState::CompletedWithIssues
                          : CacheVerificationState::Completed,
      completedWithIssues
        ? QStringLiteral("Completed with unavailable or unresolved paths.")
        : QString());
    m_manualCacheVerification = false;
    m_cacheVerificationSavedRunCompatible = false;
  }
  if (!cacheVerificationCanStart())
  {
    setCacheVerificationState(
      CacheVerificationState::Failed,
      QStringLiteral("Verification is unavailable while foreground work is active."));
    m_cacheHealthVerificationInProgress = false;
    updateCacheHealthPhase(CacheHealthPhase::Error, m_cacheVerificationWaitReason);
    setBackgroundCleanupInfo(
      QStringLiteral("Cache health verification is unavailable while foreground work is active."));
    emit cacheHealthChanged();
    return;
  }

  m_manualCacheVerification = true;
  const bool recoveryPending = m_manualCacheVerificationRecovering;
  if (m_manualCacheVerificationRunWatcher.isRunning() && !recoveryPending)
  {
    m_manualCacheVerification = false;
    setCacheVerificationState(
      CacheVerificationState::Failed,
      QStringLiteral("A saved verification run is still being recovered."));
    return;
  }
  m_manualCacheVerificationCancelRequested = false;
  m_manualCacheVerificationPauseRequested = false;
  m_manualCacheVerificationRestartPending = false;
  m_manualCacheVerificationResumeAfterAutomaticCleanup = false;
  m_manualCacheVerificationStartAfterSummary = false;
  m_manualCacheVerificationStartAfterRecovery = recoveryPending;
  m_cacheVerificationMode = CacheVerificationMode::ManualFull;
  m_cacheVerificationRunId.clear();
  m_cacheVerificationNumericRunId = 0;
  m_cacheVerificationRunScopes.clear();
  m_cacheVerificationTargetGeneration = 0;
  m_cacheVerificationSavedRunCompatible = false;
  m_backgroundCleanupResumeAfterPathKey.clear();
  m_cacheVerificationTotal = -1;
  m_cacheVerificationChecked = 0;
  m_cacheVerificationRemaining = -1;
  m_cacheVerificationRemoved = 0;
  m_cacheVerificationChanged = 0;
  m_cacheVerificationUnresolved = 0;
  m_cacheVerificationEncounteredIssues = false;
  m_cacheHealthLastStarted =
    QDateTime::currentDateTime().toString(Qt::ISODateWithMs);
  m_cacheHealthCheckedThisRun = 0;
  m_cacheHealthCurrentScope = m_scopes.isEmpty() ? QString() : m_scopes.constFirst();
  m_cacheVerificationCurrentScope = m_cacheHealthCurrentScope;
  m_cacheHealthVerificationInProgress = true;
  m_cacheVerificationClock.start();
  setCacheVerificationState(CacheVerificationState::Preparing);
  updateCacheHealthPhase(CacheHealthPhase::Queued);
  setBackgroundCleanupInfo(QStringLiteral("Preparing full cache verification..."));
  emit cacheHealthChanged();

  // Claim every restartable maintenance lane immediately. A summary reader
  // may still need to settle first, but the already-running automatic slice
  // must receive its cancellation signal from this same user action.
  if (m_backgroundCleanupWatcher.isRunning())
  {
    m_manualCacheVerificationResumeAfterAutomaticCleanup = true;
    if (m_backgroundCleanupCancelToken)
    {
      m_backgroundCleanupCancelToken->store(true, std::memory_order_release);
    }
  }
  if (recoveryPending)
  {
    updateCacheHealthPhase(
      CacheHealthPhase::Queued,
      QStringLiteral("Waiting for saved cache-verification recovery to finish."));
    setBackgroundCleanupInfo(
      QStringLiteral("Preparing full cache verification after saved-run recovery..."));
    emit cacheHealthChanged();
    return;
  }
  continueStartingFullCacheVerification();
}

void AppController::continueStartingFullCacheVerification()
{
  if (m_shuttingDown || m_scanCacheResetDrainActive
      || m_scanCacheResetReinitializationPending || !m_manualCacheVerification
      || m_cacheVerificationState != CacheVerificationState::Preparing
      || m_cacheVerificationNumericRunId > 0)
  {
    m_manualCacheVerificationStartAfterSummary = false;
    return;
  }

  if (m_manualCacheVerificationRecovering)
  {
    m_manualCacheVerificationStartAfterRecovery = true;
    updateCacheHealthPhase(
      CacheHealthPhase::Queued,
      QStringLiteral("Waiting for saved cache-verification recovery to finish."));
    setBackgroundCleanupInfo(
      QStringLiteral("Preparing full cache verification after saved-run recovery..."));
    emit cacheHealthChanged();
    return;
  }
  if (m_manualCacheVerificationRunWatcher.isRunning())
  {
    if (m_manualCacheVerificationRecovering || m_manualCacheVerificationStartAfterRecovery)
    {
      m_manualCacheVerificationStartAfterRecovery = true;
      updateCacheHealthPhase(
        CacheHealthPhase::Queued,
        QStringLiteral("Waiting for saved cache-verification recovery to finish."));
      setBackgroundCleanupInfo(
        QStringLiteral("Preparing full cache verification after saved-run recovery..."));
      emit cacheHealthChanged();
    }
    return;
  }
  m_manualCacheVerificationStartAfterRecovery = false;

  // A summary query is a low-priority, restartable read. Accept the user's
  // request immediately, cancel that reader, and reserve the durable run only
  // after its watcher has settled. This prevents WAL-reader overlap without
  // making Verify all now require a second click.
  if (m_cacheHealthSummaryWatcher.isRunning())
  {
    m_manualCacheVerificationStartAfterSummary = true;
    if (m_cacheHealthSummaryCancelToken)
    {
      m_cacheHealthSummaryCancelToken->store(true, std::memory_order_release);
    }
    updateCacheHealthPhase(
      CacheHealthPhase::Queued,
      QStringLiteral("Waiting for the cache-health summary reader to close."));
    setBackgroundCleanupInfo(
      QStringLiteral("Closing the cache-health summary before full verification..."));
    emit cacheHealthChanged();
    return;
  }
  m_manualCacheVerificationStartAfterSummary = false;

  // Manual verification has priority over the restartable automatic slice,
  // but both use the same watcher/writer lane.  Stop the automatic work at its
  // current durable boundary before reserving the manual run.  The finished
  // callback below resumes this accepted request; no second click is needed.
  if (m_backgroundCleanupWatcher.isRunning())
  {
    m_manualCacheVerificationResumeAfterAutomaticCleanup = true;
    updateCacheHealthPhase(
      CacheHealthPhase::Queued,
      QStringLiteral("Waiting for automatic cache cleanup to stop safely."));
    setBackgroundCleanupInfo(
      QStringLiteral("Stopping automatic cache cleanup before full verification..."));
    if (m_backgroundCleanupCancelToken)
    {
      m_backgroundCleanupCancelToken->store(true, std::memory_order_release);
    }
    emit cacheHealthChanged();
    return;
  }
  // Reserve the durable run before leasing any verification page.  The
  // reservation callback sets the real SQLite run id and only then admits the
  // first helper slice.
  reserveManualCacheVerificationRun();
}

void AppController::pauseFullCacheVerification()
{
  if (!cacheVerificationCanPause())
  {
    return;
  }
  m_manualCacheVerificationPauseRequested = true;
  setCacheVerificationState(
    CacheVerificationState::Pausing,
    QStringLiteral("Finishing the current verification boundary..."));
  if (m_backgroundCleanupCancelToken)
  {
    m_backgroundCleanupCancelToken->store(true, std::memory_order_release);
  }
  if (!m_backgroundCleanupWatcher.isRunning() && !m_backgroundCleanupInProgress
      && !m_manualCacheVerificationRunWatcher.isRunning())
  {
    m_manualCacheVerificationPauseRequested = false;
    setCacheVerificationState(
      CacheVerificationState::Paused,
      QStringLiteral("Full cache verification is paused at a durable boundary."));
    m_cacheHealthVerificationInProgress = false;
    updateCacheHealthPhase(CacheHealthPhase::Interrupted);
    setBackgroundCleanupInfo(QStringLiteral("Full cache verification paused."));
    emit cacheHealthChanged();
    return;
  }
  setBackgroundCleanupInfo(QStringLiteral("Pausing full cache verification at a safe boundary..."));
  emit cacheHealthChanged();
}

void AppController::resumeFullCacheVerification()
{
  if (m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending)
  {
    setStatus(QStringLiteral("Wait for saved scan data to finish clearing."));
    return;
  }
  if (!cacheVerificationCanResume())
  {
    return;
  }
  if (!m_cacheVerificationSavedRunCompatible && m_cacheVerificationNumericRunId <= 0)
  {
    // A Verify-all request may have been paused while it was still handing
    // ownership over from AutomaticSlice.  No durable ManualFull run exists
    // yet, so resume preparation rather than treating the empty run identity
    // as an incompatible saved run.
    m_manualCacheVerificationPauseRequested = false;
    m_manualCacheVerificationCancelRequested = false;
    m_cacheHealthVerificationInProgress = true;
    setCacheVerificationState(CacheVerificationState::Preparing);
    updateCacheHealthPhase(CacheHealthPhase::Queued);
    setBackgroundCleanupInfo(QStringLiteral("Preparing full cache verification..."));
    emit cacheHealthChanged();
    QTimer::singleShot(0, this, &AppController::continueStartingFullCacheVerification);
    return;
  }
  if (!m_cacheVerificationSavedRunCompatible)
  {
    setCacheVerificationState(
      CacheVerificationState::Failed,
      QStringLiteral("The saved verification no longer matches the configured scopes."));
    // The saved run is no longer resumable, so release the manual ownership
    // gate and let periodic maintenance continue independently.
    scheduleBackgroundMaintenance();
    return;
  }
  if (m_backgroundCleanupWatcher.isRunning())
  {
    // A cancelled manual run deliberately releases the lane to automatic
    // cleanup.  Resume must reclaim it deterministically instead of treating
    // the already-running automatic slice as a manual one.
    m_manualCacheVerificationResumeAfterAutomaticCleanup = true;
    setBackgroundCleanupInfo(QStringLiteral(
      "Stopping automatic cache cleanup before resuming full verification..."));
    if (m_backgroundCleanupCancelToken)
    {
      m_backgroundCleanupCancelToken->store(true, std::memory_order_release);
    }
    emit cacheHealthChanged();
    return;
  }
  if (m_backgroundCleanupInProgress)
  {
    // The watcher is the authoritative owner of an active cleanup boundary.
    // A stale in-progress bit can survive a rejected/settled dispatch without
    // a finished callback; treating that bit as a live worker leaves Resume
    // waiting forever for a callback that cannot arrive.
    setBackgroundCleanupInProgress(false);
    m_backgroundCleanupRequested = false;
    m_backgroundCleanupCancelToken.reset();
    clearRoutineBackgroundCleanupPresentation();
  }
  m_manualCacheVerificationPauseRequested = false;
  m_manualCacheVerificationCancelRequested = false;
  m_cacheHealthVerificationInProgress = true;
  setCacheVerificationState(CacheVerificationState::Running);
  updateCacheHealthPhase(CacheHealthPhase::Queued);
  setBackgroundCleanupInfo(QStringLiteral("Resuming full cache verification..."));
  emit cacheHealthChanged();
  const BackgroundMaintenanceDispatch dispatch = dispatchBackgroundMaintenance();
  if (dispatch == BackgroundMaintenanceDispatch::Rejected)
  {
    setCacheVerificationState(
      CacheVerificationState::Failed,
      QStringLiteral("The verifier could not be resumed because database services rejected it."));
    m_cacheHealthVerificationInProgress = false;
    // A rejected resume must not keep automatic maintenance suppressed.  The
    // durable interrupted run remains available for a later explicit retry.
    scheduleBackgroundMaintenance();
    emit cacheHealthChanged();
  }
}

void AppController::cancelFullCacheVerification()
{
  if (!cacheVerificationCanCancel())
  {
    // A reset may cancel the owning AutomaticSlice and receive its finished
    // callback before the next reset-drain turn.  The controller is then left
    // in Cancelling with no watcher that can produce another boundary.  Make
    // the cancellation operation idempotent and settle that already-finished
    // boundary so callers such as the scan-cache reset can continue safely.
    if (m_manualCacheVerification
        && m_cacheVerificationState == CacheVerificationState::Cancelling
        && !m_backgroundCleanupWatcher.isRunning() && !m_backgroundCleanupInProgress
        && !m_manualCacheVerificationRunWatcher.isRunning())
    {
      m_manualCacheVerificationCancelRequested = false;
      m_manualCacheVerificationPauseRequested = false;
      m_manualCacheVerification = false;
      m_cacheHealthVerificationInProgress = false;
      setCacheVerificationState(
        CacheVerificationState::Interrupted,
        QStringLiteral("Full cache verification was cancelled at its durable boundary."));
      updateCacheHealthPhase(CacheHealthPhase::Interrupted);
      setBackgroundCleanupInfo(QStringLiteral(
        "Full cache verification cancelled; its saved run can be resumed later."));
      scheduleBackgroundMaintenance();
      emit cacheHealthChanged();
    }
    return;
  }
  m_manualCacheVerificationCancelRequested = true;
  m_manualCacheVerificationPauseRequested = false;
  if (m_cacheVerificationState == CacheVerificationState::Paused)
  {
    m_manualCacheVerificationCancelRequested = false;
    setCacheVerificationState(
      CacheVerificationState::Interrupted,
      QStringLiteral("Full cache verification was cancelled at its saved boundary."));
    setBackgroundCleanupInfo(QStringLiteral(
      "Full cache verification cancelled; its saved run can be resumed later."));
    scheduleBackgroundMaintenance();
    emit cacheHealthChanged();
    return;
  }
  if (!m_backgroundCleanupWatcher.isRunning() && !m_backgroundCleanupInProgress
      && !m_manualCacheVerificationRunWatcher.isRunning())
  {
    m_manualCacheVerificationCancelRequested = false;
    setCacheVerificationState(
      CacheVerificationState::Interrupted,
      QStringLiteral("Full cache verification was cancelled at its saved boundary."));
    m_cacheHealthVerificationInProgress = false;
    updateCacheHealthPhase(CacheHealthPhase::Interrupted);
    setBackgroundCleanupInfo(QStringLiteral(
      "Full cache verification cancelled; its saved run can be resumed later."));
    scheduleBackgroundMaintenance();
    emit cacheHealthChanged();
    return;
  }
  setCacheVerificationState(
    CacheVerificationState::Cancelling,
    QStringLiteral("Finishing the current verification boundary..."));
  if (m_backgroundCleanupCancelToken)
  {
    m_backgroundCleanupCancelToken->store(true, std::memory_order_release);
  }
  setBackgroundCleanupInfo(QStringLiteral("Stopping full cache verification safely..."));
  emit cacheHealthChanged();
}

void AppController::restartFullCacheVerification()
{
  if (m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending)
  {
    setStatus(QStringLiteral("Wait for saved scan data to finish clearing."));
    return;
  }
  if (m_manualCacheVerificationRunWatcher.isRunning())
  {
    m_manualCacheVerification = true;
    m_manualCacheVerificationRestartPending = true;
    m_manualCacheVerificationCancelRequested = true;
    m_manualCacheVerificationPauseRequested = false;
    setCacheVerificationState(
      CacheVerificationState::Cancelling,
      QStringLiteral("Finishing verification reservation before restarting from the beginning..."));
    setBackgroundCleanupInfo(QStringLiteral(
      "Preparing a fresh full cache verification run..."));
    emit cacheHealthChanged();
    return;
  }
  if (m_backgroundCleanupWatcher.isRunning())
  {
    m_manualCacheVerification = true;
    m_manualCacheVerificationRestartPending = true;
    m_manualCacheVerificationCancelRequested = true;
    m_manualCacheVerificationPauseRequested = false;
    // The automatic watcher owns the boundary.  Its completion callback must
    // continue the restart handoff after returning that work, rather than
    // leaving the request stuck in Cancelling with no successor reservation.
    m_manualCacheVerificationResumeAfterAutomaticCleanup = true;
    setCacheVerificationState(
      CacheVerificationState::Cancelling,
      QStringLiteral("Finishing the current boundary before restarting from the beginning..."));
    if (m_backgroundCleanupCancelToken)
    {
      m_backgroundCleanupCancelToken->store(true, std::memory_order_release);
    }
    return;
  }
  if (m_backgroundCleanupInProgress)
  {
    // The watcher is the authoritative owner of an automatic-cleanup
    // boundary.  Clear a stale presentation flag instead of waiting for a
    // finished callback that cannot arrive.
    setBackgroundCleanupInProgress(false);
    m_backgroundCleanupRequested = false;
    m_backgroundCleanupCancelToken.reset();
    clearRoutineBackgroundCleanupPresentation();
  }
  if (!m_manualCacheVerification)
  {
    startFullCacheVerification();
    return;
  }
  persistManualCacheVerificationRun(
    DatabaseManager::CacheValidationRunState::Superseded,
    QStringLiteral("Superseded by a new full verification requested by the user."));
  m_cacheVerificationRunId.clear();
  m_cacheVerificationNumericRunId = 0;
  m_cacheVerificationTargetGeneration = 0;
  m_backgroundCleanupResumeAfterPathKey.clear();
  m_cacheVerificationSavedRunCompatible = true;
  m_manualCacheVerificationRestartPending = false;
  m_cacheVerificationState = CacheVerificationState::Superseded;
  persistCacheVerificationState();
  startFullCacheVerification();
}

void AppController::refreshCacheHealth()
{
  refreshCacheHealthPresentation();
  requestCacheHealthSummary();
}

void AppController::copyCacheHealthSummary() const
{
  QStringList lines;
  lines.reserve(m_cacheHealthScopeRows.size() + 4);
  lines.append(QStringLiteral("Cache health"));
  lines.append(QStringLiteral("Status: %1").arg(m_cacheHealthStatus));
  lines.append(QStringLiteral("Last completed verification: %1").arg(m_cacheHealthLastRun));
  lines.append(QStringLiteral("Latest verification started: %1").arg(m_cacheHealthLastStarted));
  lines.append(
    QStringLiteral("Confirmed stale: %1; changed: %2; unavailable scopes: %3; unresolved: %4")
      .arg(formatCountForUi(m_cacheHealthConfirmedStaleCount))
      .arg(formatCountForUi(m_cacheHealthChangedCount))
      .arg(formatCountForUi(m_cacheHealthUnavailableCount))
      .arg(formatCountForUi(m_cacheHealthUnresolvedCount)));
  for (const QVariantMap& row : m_cacheHealthScopeRows)
  {
    lines.append(
      QStringLiteral("%1 | %2 | checked %3 | removed %4 | changed %5 | unresolved %6 | last %7 | %8")
        .arg(row.value(QStringLiteral("scope")).toString())
        .arg(row.value(QStringLiteral("stateLabel")).toString())
        .arg(formatCountForUi(row.value(QStringLiteral("checked")).toLongLong()))
        .arg(formatCountForUi(row.value(QStringLiteral("removed")).toLongLong()))
        .arg(formatCountForUi(row.value(QStringLiteral("changed")).toLongLong()))
        .arg(formatCountForUi(row.value(QStringLiteral("unresolved")).toLongLong()))
        .arg(row.value(QStringLiteral("lastCompleted")).toString())
        .arg(row.value(QStringLiteral("reason")).toString()));
  }
  copyTextToClipboard(lines.join(QLatin1Char('\n')));
}

void AppController::openCacheHealthScope(const QString& scope) const
{
  const QString normalized = scope.trimmed();
  if (!normalized.isEmpty())
  {
    openContainingFolder(normalized);
  }
}

bool AppController::startBackgroundStaleCleanup()
{
  if (m_scanCacheResetDrainActive)
  {
    return false;
  }
  const bool manualSlice =
    m_manualCacheVerification
    && (m_cacheVerificationState == CacheVerificationState::Preparing
        || m_cacheVerificationState == CacheVerificationState::Running
        || m_cacheVerificationState == CacheVerificationState::Pausing
        || m_cacheVerificationState == CacheVerificationState::Cancelling);
  if (m_shuttingDown || m_scanning || m_scanWatcher.isRunning() || m_trashOperationInProgress)
  {
    return false;
  }

  // Do not let a stale presentation flag block the next bounded slice.  A
  // finished watcher is still allowed to deliver its result through the
  // queued callback; only an unowned idle state is cleared immediately.
  if (reconcileIdleBackgroundCleanup())
  {
    return true;
  }

  if (!ensureDatabaseReady(QStringLiteral("Loading saved scan data...")))
  {
    return false;
  }

  if (m_backgroundCleanupWatcher.isRunning())
  {
    return true;
  }

  const std::shared_ptr<DbWriteCoordinator> writeCoordinator = m_dbWriteCoordinator;
  if (!writeCoordinator || !writeCoordinator->ready())
  {
    return false;
  }
  const QString databasePath = m_database.databasePath();
  if (databasePath.isEmpty())
  {
    return false;
  }

  if (m_idleStorageDataEpoch != m_dataEpoch || m_idleStorageScanGeneration != m_scanGeneration
      || normalizePathForCompare(m_idleStorageDatabasePath) != normalizePathForCompare(databasePath))
  {
    m_idleStorageContinuation = {};
    m_idleStoragePending = true;
    m_idleStorageRetryAfterMs = 0;
    m_idleStorageDataEpoch = m_dataEpoch;
    m_idleStorageScanGeneration = m_scanGeneration;
    m_idleStorageDatabasePath = databasePath;
  }
  const qint64 maintenanceNow = QDateTime::currentMSecsSinceEpoch();
  const bool storageOnly = !manualSlice && m_idleStoragePending
    && maintenanceNow >= m_idleStorageRetryAfterMs
    && maintenanceNow < m_nextAutomaticVerificationMs;
  m_backgroundCleanupActiveStorageOnly = storageOnly;
  auto cancelToken = std::make_shared<std::atomic_bool>(false);
  m_backgroundCleanupCancelToken = cancelToken;
  const quint64 cleanupGeneration = ++m_backgroundCleanupGeneration;
  m_backgroundCleanupCompletionHandled = false;
  m_backgroundCleanupCompletionCallbackQueued = false;
  m_backgroundCleanupLastCheckedPaths.store(0, std::memory_order_release);
  m_backgroundCleanupLastRemovedPaths.store(0, std::memory_order_release);
  m_backgroundCleanupProgressUpdateQueued.store(false, std::memory_order_release);
  if (!storageOnly && !m_backgroundCleanupPassActive)
  {
    m_backgroundCleanupPassActive = true;
    m_backgroundCleanupPassCheckedPaths = 0;
    m_backgroundCleanupPassRemovedPaths = 0;
  }
  if (!storageOnly)
  {
    setBackgroundCleanupInfo(
      m_backgroundCleanupPassCheckedPaths > 0
        ? QStringLiteral("Cache cleanup continuing: checked %1 entries in this pass.")
            .arg(m_backgroundCleanupPassCheckedPaths)
        : QStringLiteral("Cache cleanup running in background..."));
    updateCacheHealthPhase(CacheHealthPhase::OpeningDatabase);
    if (m_cacheHealthCurrentScope.isEmpty() && !m_scopes.isEmpty())
    {
      m_cacheHealthCurrentScope = m_scopes.constFirst();
    }
    startCacheHealthProgressWatchdog();
  }
  QPointer<AppController> controller(this);
  auto callbackGate = m_asyncCallbackGate;

  dedup::MaintenanceService::CleanupRequest cleanupRequest;
  cleanupRequest.databasePath = databasePath;
  cleanupRequest.writeCoordinator = writeCoordinator;
  cleanupRequest.readCoordinator = m_databaseReadCoordinator;
  cleanupRequest.protectedScopes = m_scopes;
  cleanupRequest.configuredScopes = m_scopes;
  // All enabled skipped folders, on purpose. Do not narrow this to
  // activeLocatorOnlyExcludedScopes(): the helper has no identity check.
  cleanupRequest.lexicalExcludedScopes = m_enabledExcludedScopes;
  cleanupRequest.resumeAfterPathKey = m_backgroundCleanupResumeAfterPathKey;
  cleanupRequest.maxCheckedPaths = manualSlice ? 4096 : kBackgroundCleanupMaxCheckedPathsPerSlice;
  cleanupRequest.maxElapsedMs = manualSlice ? 2000 : kBackgroundCleanupMaxSliceMs;
  cleanupRequest.useQueryHelper = true;
  cleanupRequest.storageMaintenanceOnly = storageOnly;
  cleanupRequest.attachedStorageMaintenanceAllowed = maintenanceNow >= m_idleStorageRetryAfterMs;
  cleanupRequest.storageContinuation = m_idleStorageContinuation;
  // Helper startup and cooperative cancellation grace sit outside the slice
  // budget, so always give the helper wall timeout at least 1 s of headroom
  // beyond its cooperative slice budget.
  cleanupRequest.queryHelperWallTimeoutMs =
    manualSlice ? 3500 : kBackgroundCleanupQueryHelperWallTimeoutMs;
  cleanupRequest.context = dedup::OperationContext{
    dedup::diagnostics::createOperationId(QStringLiteral("maintenance-cleanup")),
    m_dataEpoch,
    cancelToken};
  m_backgroundCleanupOperationId = cleanupRequest.context.operationId;
  cleanupRequest.progressCallback =
    [controller, cancelToken, callbackGate, cleanupGeneration](
      const dedup::MaintenanceService::ProgressUpdate& update) {
      QCoreApplication* app = QCoreApplication::instance();
      if (
        cancelToken->load(std::memory_order_acquire)
        || callbackGate->closed.load(std::memory_order_acquire) || app == nullptr)
      {
        return;
      }
      QMetaObject::invokeMethod(
        app,
        [controller, cancelToken, callbackGate, cleanupGeneration, update]() {
          if (
            controller != nullptr && !cancelToken->load(std::memory_order_acquire)
            && !callbackGate->closed.load(std::memory_order_acquire))
          {
            controller->requestBackgroundCleanupProgress(update, cleanupGeneration);
          }
        },
        Qt::QueuedConnection);
    };

  QFuture<BackgroundCleanupResult> future;
  if (manualSlice)
  {
    dedup::MaintenanceService::ManualVerificationRequest manualRequest;
    manualRequest.cleanup = std::move(cleanupRequest);
    manualRequest.order = m_cacheVerificationOrder == CacheVerificationOrder::OldestFirst
                            ? dedup::MaintenanceService::CacheVerificationOrder::OldestFirst
                            : dedup::MaintenanceService::CacheVerificationOrder::Canonical;
    manualRequest.runId = qMax<qint64>(1, m_cacheVerificationNumericRunId);
    manualRequest.targetScanGeneration = static_cast<quint64>(
      qMax<qint64>(0, m_cacheVerificationTargetGeneration));
    manualRequest.sliceRows = 4096;
    manualRequest.sliceElapsedMs = 2000;
    manualRequest.prioritizeOldest = m_cacheVerificationPrioritizeOldest;
    future = QtConcurrent::run(
      [request = std::move(manualRequest)]() mutable {
        return dedup::MaintenanceService::runManualVerificationSlice(std::move(request)).slice;
      });
  }
  else
  {
    future = QtConcurrent::run([request = std::move(cleanupRequest)]() mutable {
      return dedup::MaintenanceService::cleanupStaleCache(std::move(request));
    });
  }

  m_backgroundCleanupActiveManualSlice = manualSlice;
  setBackgroundCleanupInProgress(true);
  m_backgroundCleanupWatcher.setFuture(future);
  return true;
}

void AppController::requestBackgroundCleanupProgress(
  const dedup::MaintenanceService::ProgressUpdate& update,
  const quint64 generation)
{
  Q_ASSERT(QThread::currentThread() == thread());
  if (
    m_shuttingDown || m_asyncCallbackGate->closed.load(std::memory_order_acquire)
    || generation != m_backgroundCleanupGeneration || !m_backgroundCleanupWatcher.isRunning()
    || m_scanning || m_trashOperationInProgress)
  {
    return;
  }

  m_backgroundCleanupLastCheckedPaths.store(qMax(
    m_backgroundCleanupLastCheckedPaths.load(std::memory_order_relaxed), update.checkedPaths));
  m_backgroundCleanupLastRemovedPaths.store(qMax(
    m_backgroundCleanupLastRemovedPaths.load(std::memory_order_relaxed), update.removedPaths));

  // The count-only callback carries no scope.  Keep a truthful generic scope
  // and phase until the richer per-scope callback is available; never leave
  // the UI in the pre-dispatch "Verifying" state while a worker is active.
  bool manualVerificationScopeChanged = false;
  if (m_cacheHealthVerificationInProgress)
  {
    const QString previousScope = m_cacheHealthCurrentScope;
    if (!update.scope.isEmpty())
    {
      m_cacheHealthCurrentScope = update.scope;
      if (m_backgroundCleanupActiveManualSlice
          && m_cacheVerificationCurrentScope != update.scope)
      {
        m_cacheVerificationCurrentScope = update.scope;
        manualVerificationScopeChanged = true;
      }
    }
    else if (m_cacheHealthCurrentScope.isEmpty() && !m_scopes.isEmpty())
    {
      m_cacheHealthCurrentScope = m_scopes.constFirst();
      if (m_backgroundCleanupActiveManualSlice
          && m_cacheVerificationCurrentScope != m_cacheHealthCurrentScope)
      {
        m_cacheVerificationCurrentScope = m_cacheHealthCurrentScope;
        manualVerificationScopeChanged = true;
      }
    }
    const CacheHealthPhase previousPhase = m_cacheHealthPhase;
    const QString previousWaitReason = m_cacheHealthWaitReason;
    switch (update.phase)
    {
      case dedup::MaintenanceService::ProgressPhase::OpeningDatabase:
        updateCacheHealthPhase(CacheHealthPhase::OpeningDatabase, update.waitReason);
        break;
      case dedup::MaintenanceService::ProgressPhase::AuthorizingScope:
        updateCacheHealthPhase(CacheHealthPhase::AuthorizingScope, update.waitReason);
        break;
      case dedup::MaintenanceService::ProgressPhase::CheckingFiles:
        updateCacheHealthPhase(CacheHealthPhase::CheckingFiles);
        break;
      case dedup::MaintenanceService::ProgressPhase::WaitingForFilesystem:
        updateCacheHealthPhase(
          CacheHealthPhase::WaitingForFilesystem,
          update.currentPath.isEmpty() ? update.waitReason
                                       : QStringLiteral("Opening %1").arg(update.currentPath));
        break;
      case dedup::MaintenanceService::ProgressPhase::SavingResults:
        updateCacheHealthPhase(CacheHealthPhase::SavingResults, update.waitReason);
        break;
    }
    m_cacheHealthProgressClock.restart();
    if (m_cacheHealthCurrentScope != previousScope
        && m_cacheHealthPhase == previousPhase
        && m_cacheHealthWaitReason == previousWaitReason)
    {
      emit cacheHealthChanged();
    }
  }
  if (manualVerificationScopeChanged)
  {
    emit cacheVerificationChanged();
  }

  m_backgroundCleanupProgressUpdateQueued.store(true, std::memory_order_release);
  if (!m_backgroundCleanupProgressTimer.isActive())
  {
    m_backgroundCleanupProgressTimer.start();
  }
}

void AppController::flushBackgroundCleanupProgress(const quint64 generation)
{
  if (generation != m_backgroundCleanupGeneration)
  {
    return;
  }
  m_backgroundCleanupProgressUpdateQueued.store(false, std::memory_order_release);

  if (m_asyncCallbackGate->closed.load(std::memory_order_acquire))
  {
    return;
  }

  const int checkedPaths =
    m_backgroundCleanupLastCheckedPaths.exchange(0, std::memory_order_acq_rel);
  const int removedPaths =
    m_backgroundCleanupLastRemovedPaths.exchange(0, std::memory_order_acq_rel);

  if (!m_backgroundCleanupWatcher.isRunning() || m_scanning || m_trashOperationInProgress)
  {
    return;
  }

  if (checkedPaths == 0 && removedPaths == 0)
  {
    return;
  }

  if (m_cacheHealthVerificationInProgress)
  {
    // Worker callbacks are cumulative within the current maintenance slice.
    // Adding every callback would double-count 64/128/192... updates.
    const qint64 currentSliceChecked = qMax(0, checkedPaths);
    if (m_backgroundCleanupActiveManualSlice)
    {
      const qint64 available = m_cacheVerificationTotal >= 0
                                 ? qMax<qint64>(
                                     0, m_cacheVerificationTotal - m_cacheVerificationChecked)
                                 : std::numeric_limits<qint64>::max();
      const qint64 boundedSlice = qMin(currentSliceChecked, available);
      m_cacheHealthCheckedThisRun =
        m_cacheVerificationChecked > std::numeric_limits<qint64>::max() - boundedSlice
          ? std::numeric_limits<qint64>::max()
          : m_cacheVerificationChecked + boundedSlice;
    }
    else
    {
      m_cacheHealthCheckedThisRun =
        m_backgroundCleanupPassCheckedPaths + currentSliceChecked;
    }
    m_cacheHealthProgressClock.restart();
    updateCacheHealthPhase(CacheHealthPhase::CheckingFiles);
  }

  if (m_backgroundCleanupActiveManualSlice)
  {
    setBackgroundCleanupInfo(
      QStringLiteral("Full cache verification: checked %1 of %2 entries.")
        .arg(formatCountForUi(m_cacheHealthCheckedThisRun))
        .arg(m_cacheVerificationTotal >= 0
               ? formatCountForUi(m_cacheVerificationTotal)
               : QStringLiteral("an indeterminate target")));
  }
  else if (removedPaths > 0)
  {
    setBackgroundCleanupInfo(
      QStringLiteral(
        "Cache cleanup running: checked %1 entries in this pass, removed %2 stale entries.")
        .arg(m_backgroundCleanupPassCheckedPaths + checkedPaths)
        .arg(m_backgroundCleanupPassRemovedPaths + removedPaths));
  }
  else
  {
    setBackgroundCleanupInfo(
      QStringLiteral("Cache cleanup running: checked %1 entries in this pass.")
        .arg(m_backgroundCleanupPassCheckedPaths + checkedPaths));
  }

  const int queuedChecked = m_backgroundCleanupLastCheckedPaths.load(std::memory_order_acquire);
  const int queuedRemoved = m_backgroundCleanupLastRemovedPaths.load(std::memory_order_acquire);
  if (queuedChecked > 0 || queuedRemoved > 0)
  {
    m_backgroundCleanupProgressUpdateQueued.store(true, std::memory_order_release);
    if (!m_backgroundCleanupProgressTimer.isActive())
    {
      m_backgroundCleanupProgressTimer.start();
    }
  }
}

void AppController::onBackgroundStaleCleanupFinished()
{
  const GuiHandlerTimer guiHandlerTimer("onBackgroundStaleCleanupFinished");
  // A stale-state reconciliation may queue this callback after the future
  // has already become idle.  Consume the completion at most once; otherwise
  // the real QFutureWatcher::finished signal and the recovery callback could
  // both advance the manual cursor or schedule duplicate maintenance.
  if (!m_backgroundCleanupInProgress && m_backgroundCleanupCompletionHandled)
  {
    return;
  }
  if (m_backgroundCleanupInProgress)
  {
    if (m_backgroundCleanupCompletionHandled)
    {
      return;
    }
    m_backgroundCleanupCompletionHandled = true;
  }
  m_backgroundCleanupCompletionCallbackQueued = false;
  BackgroundCleanupResult cleanupResult = m_backgroundCleanupWatcher.result();
  setBackgroundCleanupInProgress(false);
  m_backgroundCleanupActiveStorageOnly = false;
  stopCacheHealthProgressWatchdog();
  m_backgroundCleanupProgressTimer.stop();
  m_backgroundCleanupProgressUpdateQueued.store(false, std::memory_order_release);
  // Classify the operation that actually completed, not the controller's
  // current desired state. A user may request ManualFull while an older
  // AutomaticSlice is still settling; treating that automatic result as a
  // manual slice would corrupt the new run lifecycle.
  const bool manualSlice =
    cleanupResult.verificationMode
    == dedup::MaintenanceService::CacheVerificationMode::ManualFull;
  m_backgroundCleanupActiveManualSlice = false;
  if (m_shuttingDown || m_controlledShutdownRequested)
  {
    m_backgroundCleanupCancelToken.reset();
    m_backgroundCleanupRequested = false;
    m_scanStartPendingAfterCleanup = false;
    if (manualSlice && m_manualCacheVerification)
    {
      completeManualCacheVerification(cleanupResult);
      return;
    }
    if (m_storageMaintenanceWaitingForAutomaticCleanup)
    {
      if (!m_shuttingDown)
      {
        const quint64 generation = m_storageMaintenanceGeneration;
        QTimer::singleShot(0, this, [this, generation]() {
          if (generation == m_storageMaintenanceGeneration)
            dispatchStorageOptimizationSlice();
        });
      }
      else
      {
        m_storageMaintenanceWaitingForAutomaticCleanup = false;
        m_storageMaintenanceInProgress = false;
        m_storageMaintenanceCancelToken.reset();
      }
    }
    if (m_controlledShutdownRequested && !m_shuttingDown)
    {
      advanceControlledShutdown();
    }
    return;
  }
  if (!cleanupResult.storageMaintenanceOnly)
  {
    // The cleanup reports the exact groups it changed; patch those. Malformed
    // rows are deleted without a group report, and without any report a real
    // change also needs a full rebuild.
    if (!cleanupResult.affectedDuplicateGroupKeys.isEmpty()
        && cleanupResult.malformedRowsRemoved == 0)
      invalidateGroupsSummaryForGroups(cleanupResult.affectedDuplicateGroupKeys);
    else if (cleanupResult.removedPaths > 0 || cleanupResult.changedPaths > 0
             || cleanupResult.malformedRowsRemoved > 0
             || !cleanupResult.affectedDuplicateGroupKeys.isEmpty())
      invalidateGroupsSummary();
  }
  if (manualSlice)
  {
    const bool resumePendingScan = m_scanStartPendingAfterCleanup;
    if (
      resumePendingScan && cleanupResult.moreRemaining && !cleanupResult.cancelled
      && cleanupResult.errorMessage.isEmpty() && !cleanupResult.error.has_value())
    {
      // The helper may finish its bounded page just before observing the scan
      // coordinator's cancellation token.  Treat that completed page as the
      // requested durable pause boundary instead of admitting another manual
      // slice ahead of the already accepted scan.
      cleanupResult.cancelled = true;
      cleanupResult.termination =
        dedup::MaintenanceService::CacheVerificationTermination::Cancelled;
    }
    completeManualCacheVerification(cleanupResult);
    if (resumePendingScan)
    {
      m_scanStartPendingAfterCleanup = false;
      setScanStartState(ScanStartPhase::Requested);
      QTimer::singleShot(0, this, &AppController::continuePendingScanStart);
    }
    return;
  }
  const bool storageHandoff = m_storageMaintenanceWaitingForAutomaticCleanup;
  if (storageHandoff)
  {
    // The completed automatic transaction is the accepted Optimize request's
    // safe handoff. Do not admit summary/results readers ahead of that request.
    cleanupResult.cancelled = true;
    const quint64 generation = m_storageMaintenanceGeneration;
    QTimer::singleShot(0, this, [this, generation]() {
      if (generation == m_storageMaintenanceGeneration)
        dispatchStorageOptimizationSlice();
    });
  }
  const bool hasUnauthorizedScope = std::any_of(
    cleanupResult.sweepSeeds.cbegin(),
    cleanupResult.sweepSeeds.cend(),
    [](const auto& seed) { return !seed.authorized; });
  const bool hasError =
    !cleanupResult.errorMessage.isEmpty()
    || (!cleanupResult.cancelled && cleanupResult.error.has_value());
  if (!cleanupResult.storageMaintenanceOnly)
  {
    if (cleanupResult.cancelled)
    {
      updateCacheHealthPhase(CacheHealthPhase::Interrupted);
    }
    else if (hasError)
    {
      updateCacheHealthPhase(
        CacheHealthPhase::Error,
        cleanupResult.errorMessage.isEmpty() ? QStringLiteral("Cache verification failed.")
                                             : cleanupResult.errorMessage);
    }
    else if (cleanupResult.moreRemaining)
    {
      updateCacheHealthPhase(CacheHealthPhase::SavingResults);
    }
    else
    {
      updateCacheHealthPhase(CacheHealthPhase::Complete);
      // Only a completed pass advances the displayed verification timestamp.
      m_cacheHealthLastRun = QDateTime::currentDateTime().toString(Qt::ISODateWithMs);
    }
    const bool needsSummaryRefresh =
      !m_cacheHealthSummaryLoaded || !cleanupResult.moreRemaining
      || cleanupResult.removedPaths > 0 || cleanupResult.changedPaths > 0
      || !cleanupResult.deferredPathKeys.isEmpty() || hasError
      || hasUnauthorizedScope;
    if (!storageHandoff && needsSummaryRefresh)
      requestCacheHealthSummary();
    refreshCacheHealthPresentation();
  }
  m_backgroundCleanupCancelToken.reset();
  m_backgroundCleanupRequested = false;
  // A user selection may have been queued while the low-priority verifier was
  // being cancelled.  Its durable writer boundary is complete at this point,
  // so let the latest selection proceed before another maintenance slice is
  // scheduled.
  if (!storageHandoff)
    dispatchPendingSelectedFilesAfterMaintenance();
  if (m_shuttingDown)
  {
    return;
  }

  if (m_manualCacheVerificationResumeAfterAutomaticCleanup && m_manualCacheVerification)
  {
    m_manualCacheVerificationResumeAfterAutomaticCleanup = false;

    if (m_manualCacheVerificationRestartPending)
    {
      // Restart owns this handoff.  Do not let the ordinary cancellation
      // branch below turn a fresh-start request into a permanently stopped
      // verification.  Finish the old durable run while its identity is
      // still attached, then reserve the replacement on the next event-loop
      // turn.
      m_manualCacheVerificationRestartPending = false;
      m_manualCacheVerificationCancelRequested = false;
      m_manualCacheVerificationPauseRequested = false;
      m_manualCacheVerificationYieldForForeground = false;
      m_manualCacheVerificationResumeAfterForeground = false;
      setCacheVerificationState(
        CacheVerificationState::Superseded,
        QStringLiteral("Superseded by a new full verification requested by the user."));
      m_cacheVerificationRunId.clear();
      m_cacheVerificationNumericRunId = 0;
      m_cacheVerificationTargetGeneration = 0;
      m_cacheVerificationSavedRunCompatible = false;
      m_backgroundCleanupResumeAfterPathKey.clear();
      m_cacheVerificationChecked = 0;
      m_cacheVerificationRemaining = -1;
      m_cacheVerificationRemoved = 0;
      m_cacheVerificationChanged = 0;
      m_cacheVerificationUnresolved = 0;
      m_cacheVerificationEncounteredIssues = false;
      m_cacheHealthVerificationInProgress = false;
      updateCacheHealthPhase(CacheHealthPhase::Queued);
      setBackgroundCleanupInfo(
        QStringLiteral("Preparing a fresh full cache verification run..."));
      emit cacheHealthChanged();
      QTimer::singleShot(0, this, &AppController::startFullCacheVerification);
      return;
    }

    if (
      m_manualCacheVerificationCancelRequested
      || m_cacheVerificationState == CacheVerificationState::Cancelling)
    {
      // The user cancelled while the old AutomaticSlice still owned the
      // maintenance watcher.  No ManualFull run has been admitted yet, so
      // settle the accepted request without turning the handoff into Failed.
      m_manualCacheVerificationCancelRequested = false;
      m_manualCacheVerificationPauseRequested = false;
      m_manualCacheVerificationYieldForForeground = false;
      m_manualCacheVerificationResumeAfterForeground = false;
      m_manualCacheVerification = false;
      m_cacheHealthVerificationInProgress = false;
      setCacheVerificationState(
        CacheVerificationState::Interrupted,
        QStringLiteral("Full cache verification was cancelled before its first slice."));
      updateCacheHealthPhase(CacheHealthPhase::Interrupted, m_cacheVerificationWaitReason);
      setBackgroundCleanupInfo(
        QStringLiteral("Full cache verification cancelled before it started."));
      emit cacheHealthChanged();
      scheduleBackgroundMaintenance();
      return;
    }

    if (
      m_manualCacheVerificationPauseRequested
      || (m_cacheVerificationState == CacheVerificationState::Pausing
          && !m_manualCacheVerificationYieldForForeground
          && !m_manualCacheVerificationResumeAfterForeground))
    {
      // Verify-all can be requested while an AutomaticSlice still owns the
      // maintenance watcher.  If Pause arrives before that slice settles,
      // the handoff itself is the safe boundary: do not clear the request and
      // fall through to reservation/dispatch, which used to report a false
      // state-change failure.  Keep the unreserved request attached to the
      // controller so Resume can start preparation exactly once.
      m_manualCacheVerificationPauseRequested = false;
      m_manualCacheVerificationCancelRequested = false;
      m_manualCacheVerificationYieldForForeground = false;
      m_manualCacheVerificationResumeAfterForeground = false;
      m_cacheHealthVerificationInProgress = false;
      setCacheVerificationState(
        CacheVerificationState::Paused,
        QStringLiteral("Full cache verification is paused before its first durable boundary."));
      updateCacheHealthPhase(CacheHealthPhase::Interrupted, m_cacheVerificationWaitReason);
      setBackgroundCleanupInfo(QStringLiteral(
        "Full cache verification paused before its first slice; Resume will continue preparation."));
      emit cacheHealthChanged();
      // A scan accepted while this slice was still settling parked itself
      // behind the pause; the automatic-slice handoff must resume it exactly
      // like the manual-slice path does, or the start stays wedged.
      if (m_scanStartPendingAfterCleanup)
      {
        m_scanStartPendingAfterCleanup = false;
        setScanStartState(ScanStartPhase::Requested);
        QTimer::singleShot(0, this, &AppController::continuePendingScanStart);
      }
      return;
    }

    if (
      m_manualCacheVerificationYieldForForeground
      || m_manualCacheVerificationResumeAfterForeground)
    {
      // Foreground browsing won the race while AutomaticSlice was draining.
      // Keep the manual request pending; its reservation/continuation is
      // resumed only after the foreground operation settles.
      m_manualCacheVerificationYieldForForeground = false;
      m_manualCacheVerificationPauseRequested = false;
      m_manualCacheVerificationCancelRequested = false;
      m_cacheHealthVerificationInProgress = false;
      setCacheVerificationState(
        m_cacheVerificationNumericRunId > 0 ? CacheVerificationState::Running
                                             : CacheVerificationState::Preparing,
        QStringLiteral("Waiting for foreground browsing to finish."));
      updateCacheHealthPhase(CacheHealthPhase::Queued, m_cacheVerificationWaitReason);
      setBackgroundCleanupInfo(
        QStringLiteral("Foreground browsing has priority; full verification will resume afterward."));
      emit cacheHealthChanged();
      return;
    }

    m_manualCacheVerificationPauseRequested = false;
    m_manualCacheVerificationCancelRequested = false;
    m_cacheHealthVerificationInProgress = true;

    if (m_cacheVerificationState == CacheVerificationState::Preparing
        && m_cacheVerificationNumericRunId <= 0)
    {
      updateCacheHealthPhase(CacheHealthPhase::Queued);
      setBackgroundCleanupInfo(QStringLiteral("Preparing full cache verification..."));
      emit cacheHealthChanged();
      QTimer::singleShot(0, this, &AppController::continueStartingFullCacheVerification);
      return;
    }

    if (m_cacheVerificationState != CacheVerificationState::Paused
        && m_cacheVerificationState != CacheVerificationState::Interrupted)
    {
      setCacheVerificationState(
        CacheVerificationState::Failed,
        QStringLiteral("Automatic cleanup stopped, but the saved verification state changed."));
      m_cacheHealthVerificationInProgress = false;
      emit cacheHealthChanged();
      return;
    }

    setCacheVerificationState(CacheVerificationState::Running);
    updateCacheHealthPhase(CacheHealthPhase::Queued);
    setBackgroundCleanupInfo(QStringLiteral("Resuming full cache verification..."));
    emit cacheHealthChanged();
    QTimer::singleShot(0, this, &AppController::dispatchNextManualCacheVerificationSlice);
    return;
  }

  auto launchPendingScan = [&]() -> bool {
    if (!m_scanStartPendingAfterCleanup || m_scanning || m_trashOperationInProgress)
    {
      return false;
    }

    m_scanStartPendingAfterCleanup = false;
    setScanStartState(ScanStartPhase::Requested);
    QPointer<AppController> controller(this);
    auto callbackGate = m_asyncCallbackGate;
    QMetaObject::invokeMethod(
      this,
      [controller, callbackGate]() {
        if (controller != nullptr && !callbackGate->closed.load(std::memory_order_acquire))
        {
          controller->continuePendingScanStart();
        }
      },
      Qt::QueuedConnection);
    return true;
  };

  if (cleanupResult.dataEpoch != m_dataEpoch)
  {
    clearRoutineBackgroundCleanupPresentation();
    const bool launchedScan = launchPendingScan();
    if (
      !launchedScan && !m_shuttingDown && !m_scanning
      && !m_scanStartPendingAfterCleanup && !m_trashOperationInProgress)
    {
      scheduleBackgroundMaintenance();
    }
    return;
  }

  const qint64 maintenanceNow = QDateTime::currentMSecsSinceEpoch();
  if (cleanupResult.storageMaintenanceAttempted || cleanupResult.sessionGc.attempted
      || cleanupResult.storageMaintenanceOnly)
  {
    recordStorageCleanupOutcome(cleanupResult.sessionGc, cleanupResult.storageContinuation.retainedBlocker);
    m_idleStorageContinuation = cleanupResult.storageContinuation;
    m_idleStoragePending = cleanupResult.storageMaintenancePending || cleanupResult.cancelled;
    m_idleStorageRetryAfterMs = cleanupResult.storageMaintenanceDeferred
      || !cleanupResult.storageMaintenanceError.isEmpty()
      ? maintenanceNow + kBackgroundMaintenanceCompletedPassDelayMs : 0;
  }
  const int storageContinuationDelayMs = static_cast<int>(qBound<qint64>(
    qint64{100}, cleanupResult.storageNextDelayMs,
    static_cast<qint64>(kBackgroundMaintenanceCompletedPassDelayMs)));
  if (cleanupResult.storageMaintenanceOnly)
  {
    launchPendingScan();
    if (!cleanupResult.cancelled && !m_shuttingDown)
    {
      const qint64 next = m_idleStoragePending && m_idleStorageRetryAfterMs <= maintenanceNow
        ? maintenanceNow + storageContinuationDelayMs
        : qMin(m_nextAutomaticVerificationMs,
               m_idleStoragePending ? m_idleStorageRetryAfterMs
                                    : maintenanceNow + kBackgroundMaintenanceCompletedPassDelayMs);
      scheduleBackgroundMaintenance(static_cast<int>(qBound<qint64>(qint64{100}, next - maintenanceNow,
        static_cast<qint64>(kBackgroundMaintenanceCompletedPassDelayMs))));
    }
    return;
  }
  if (!cleanupResult.cancelled)
  {
    m_nextAutomaticVerificationMs = maintenanceNow
      + (!hasError && cleanupResult.moreRemaining
           ? kBackgroundMaintenanceIdleDelayMs
           : kBackgroundMaintenanceCompletedPassDelayMs);
    // A cancelled or failed slice yielded or stopped; the next completed slice reloads instead.
    if (!hasError)
      reloadGroupsForPendingSummaryPatches();
  }

  if (cleanupResult.walCheckpoint.attempted)
  {
    if (!cleanupResult.walCheckpoint.errorMessage.isEmpty())
    {
      m_databaseWalCheckpointStatus =
        QStringLiteral("WAL checkpoint failed: %1")
          .arg(cleanupResult.walCheckpoint.errorMessage);
    }
    else if (!cleanupResult.walCheckpoint.blocker.isEmpty())
    {
      m_databaseWalCheckpointStatus =
        QStringLiteral("WAL checkpoint incomplete: %1")
          .arg(cleanupResult.walCheckpoint.blocker);
    }
    else if (cleanupResult.walCheckpoint.escalatedToTruncate)
    {
      m_databaseWalCheckpointStatus =
        QStringLiteral("WAL reduced from %1 to %2 at an idle database boundary.")
          .arg(formatBytesForUi(cleanupResult.walCheckpoint.walBytesBefore))
          .arg(formatBytesForUi(cleanupResult.walCheckpoint.walBytesAfter));
    }
    else
    {
      m_databaseWalCheckpointStatus =
        QStringLiteral("WAL checkpoint completed (%1 of %2 frames).")
          .arg(cleanupResult.walCheckpoint.checkpointedFrames)
          .arg(cleanupResult.walCheckpoint.logFrames);
    }
    emit databaseStorageChanged();
  }

  const auto formatStoppedStatus = [&](const QString& nonScanPrefix,
                                       const QString& reason) -> QString {
    if (m_scanning)
    {
      return cleanupResult.removedPaths > 0
               ? QStringLiteral(
                   "Cache cleanup paused during active scan (removed %1 stale entries).")
                   .arg(cleanupResult.removedPaths)
               : QStringLiteral("Cache cleanup paused during active scan.");
    }
    if (!reason.isEmpty())
    {
      return cleanupResult.removedPaths > 0
               ? QStringLiteral("%1 (%2, removed %3 stale entries).")
                   .arg(nonScanPrefix, reason)
                   .arg(cleanupResult.removedPaths)
               : QStringLiteral("%1 (%2).").arg(nonScanPrefix, reason);
    }
    return cleanupResult.removedPaths > 0
             ? QStringLiteral("%1 (removed %2 stale entries).")
                 .arg(nonScanPrefix)
                 .arg(cleanupResult.removedPaths)
             : QStringLiteral("%1.").arg(nonScanPrefix);
  };

  const auto applyCommittedGroupChangesIfNeeded = [&]() {
    if (m_scanning || m_trashOperationInProgress)
    {
      return;
    }
    if (
      cleanupResult.removedPaths > 0 || cleanupResult.changedPaths > 0
      || !cleanupResult.deferredPathKeys.isEmpty()
      || !cleanupResult.affectedDuplicateGroups.isEmpty()
      || !cleanupResult.affectedDuplicateGroupKeys.isEmpty()
      || (cleanupResult.preserveUncertainRows && hasUnauthorizedScope))
    {
      applyCacheValidationGroupChanges(cleanupResult, false);
    }
  };

  const bool hasCommittedPrefix =
    cleanupResult.removedPaths > 0 || cleanupResult.streamedRowsCommitted
    || !cleanupResult.affectedDuplicateGroups.isEmpty();

  const auto scheduleNextAutomaticSlice = [&](const int delayMs) {
    if (
      !m_shuttingDown && !m_scanning && !m_trashOperationInProgress
      && !m_scanStartPendingAfterCleanup)
    {
      scheduleBackgroundMaintenance(delayMs);
    }
  };

  if (hasError)
  {
    const QString errorDetail =
      !cleanupResult.errorMessage.isEmpty()
        ? cleanupResult.errorMessage
        : (cleanupResult.error.has_value() && !cleanupResult.error->message.isEmpty()
             ? cleanupResult.error->message
             : QStringLiteral("Cache verification failed."));
    setBackgroundCleanupInfo(
      formatStoppedStatus(QStringLiteral("Cache cleanup paused"), errorDetail));
    if (hasCommittedPrefix)
    {
      applyCommittedGroupChangesIfNeeded();
    }
    const bool launchedScan = launchPendingScan();
    if (!launchedScan)
    {
      scheduleNextAutomaticSlice(kBackgroundMaintenanceCompletedPassDelayMs);
    }
    return;
  }

  if (cleanupResult.moreRemaining)
  {
    m_backgroundCleanupResumeAfterPathKey = cleanupResult.resumeAfterPathKey;
  }
  else
  {
    m_backgroundCleanupResumeAfterPathKey.clear();
  }
  m_backgroundCleanupPassCheckedPaths += qMax(0, cleanupResult.checkedPaths);
  m_backgroundCleanupPassRemovedPaths += qMax(0, cleanupResult.removedPaths);

  if (cleanupResult.cancelled)
  {
    setBackgroundCleanupInfo(
      formatStoppedStatus(QStringLiteral("Cache cleanup stopped"), {}));
    if (hasCommittedPrefix)
    {
      applyCommittedGroupChangesIfNeeded();
    }
    launchPendingScan();
    return;
  }

  if (cleanupResult.removedPaths > 0)
  {
    setBackgroundCleanupInfo(
      cleanupResult.moreRemaining
        ? QStringLiteral(
            "Cache cleanup checked %1 entries in this pass and removed %2 stale entries; "
            "continuing after a bounded idle slice.")
            .arg(m_backgroundCleanupPassCheckedPaths)
            .arg(m_backgroundCleanupPassRemovedPaths)
        : QStringLiteral(
            "Cache cleanup complete after checking %1 entries in this pass; removed %2 stale "
            "entries.")
            .arg(m_backgroundCleanupPassCheckedPaths)
            .arg(m_backgroundCleanupPassRemovedPaths));
  }
  else
  {
    setBackgroundCleanupInfo(
      cleanupResult.moreRemaining
        ? QStringLiteral(
            "Cache cleanup checked %1 entries in this pass; continuing after a bounded idle "
            "slice.")
            .arg(m_backgroundCleanupPassCheckedPaths)
        : QStringLiteral("Cache cleanup complete after checking %1 entries in this pass.")
            .arg(m_backgroundCleanupPassCheckedPaths));
  }

  if (!cleanupResult.moreRemaining)
  {
    m_backgroundCleanupPassActive = false;
  }

  applyCommittedGroupChangesIfNeeded();

  const bool launchedScan = launchPendingScan();
  if (!launchedScan && (cleanupResult.moreRemaining || !m_scopes.isEmpty() || m_idleStoragePending))
  {
    // A completed sweep is one pass, not the end of verification.  Start a
    // fresh low-priority pass.  Continuations stay on the short cadence,
    // while an exhausted pass gets a longer cooldown so an empty cache does
    // not churn the UI every few seconds.
    const int nextDelayMs =
      m_idleStoragePending && m_idleStorageRetryAfterMs <= maintenanceNow
        ? storageContinuationDelayMs
        : (cleanupResult.moreRemaining ? kBackgroundMaintenanceIdleDelayMs
                                       : kBackgroundMaintenanceCompletedPassDelayMs);
    scheduleNextAutomaticSlice(nextDelayMs);
  }
}

void AppController::applyCacheValidationGroupChanges(
  const DatabaseManager::CacheCleanupResult& cleanupResult, bool silent)
{
  bool marksChanged = false;
  bool allMarksInvalidated = false;
  if (cleanupResult.preserveUncertainRows
      && std::any_of(cleanupResult.sweepSeeds.cbegin(), cleanupResult.sweepSeeds.cend(),
        [](const auto& seed) { return !seed.authorized; }))
  {
    // A keeper on an unavailable scope can make a mark on another drive unsafe.
    // Marks do not retain that relationship, so invalidate them conservatively.
    marksChanged = !m_markedForTrash.isEmpty();
    allMarksInvalidated = true;
    cancelReconciledMarks();
    clearAllMarkedForTrash();
    m_groupMarkStateByKey.clear();
    m_recommendedKeepPathByGroupKey.clear();
    for (auto& [key, bucket] : m_selectedLocationBuckets)
    {
      Q_UNUSED(key);
      bucket->summary.markedCount = 0;
    }
    rebuildSelectedLocationBucketRows();
    if (!m_selectedGroupKey.isEmpty())
      m_groupVerificationErrors.insert(m_selectedGroupKey,
        QStringLiteral("A source folder is unavailable. Retry Keep best when it is available."));
    setStatus(QStringLiteral("A folder couldn't be checked. Marks were cleared. Try Keep best again."));
  }
  const auto removeInvalidatedMarks = [this, &marksChanged](const QStringList& paths) {
    for (const QString& path : paths)
    {
      const QString markKey = markKeyForPath(path);
      if (markKey.isEmpty() || !m_markedForTrash.contains(markKey))
      {
        continue;
      }
      marksChanged = removeMarkedForTrashByKey(markKey) || marksChanged;
    }
  };
  // A changed row is no longer the verified occurrence the user marked.  Drop
  // that mark at the same maintenance boundary as the cache requeue so a
  // stale full-group path cache cannot keep an obsolete destructive action
  // enabled after the selected group is refreshed.
  removeInvalidatedMarks(cleanupResult.stalePathKeys);
  removeInvalidatedMarks(cleanupResult.excludedPathKeys);
  removeInvalidatedMarks(cleanupResult.changedPathKeys);
  removeInvalidatedMarks(cleanupResult.deferredPathKeys);
  for (const auto& impact : cleanupResult.affectedDuplicateGroups)
  {
    if (!cleanupResult.deferredPathKeys.isEmpty())
    {
      m_groupVerificationErrors.insert(impact.groupKey,
        cleanupResult.deferredReason.isEmpty()
          ? QStringLiteral("Files need content verification. Use Keep best to recheck the group.")
          : cleanupResult.deferredReason);
      removeInvalidatedMarks(loadGroupPathsByKey(impact.groupKey));
    }
    if (impact.occurrencesAfter < 2)
      removeInvalidatedMarks(loadGroupPathsByKey(impact.groupKey));
  }

  if (!silent && !m_markedForTrash.isEmpty() && !m_staleMarkProbeInFlight)
  {
    // UI mark hygiene only: stat the marks off the GUI thread (TrashService prunes missing files
    // itself and re-verifies every candidate), then drop them if nothing changed meanwhile.
    m_staleMarkProbeInFlight = true;
    QPointer<AppController> controller(this);
    auto callbackGate = m_asyncCallbackGate;
    static_cast<void>(QtConcurrent::run(
      [controller,
       callbackGate,
       marks = m_markedForTrash,
       resetGeneration = m_trashMarksResetGeneration,
       dataEpoch = m_dataEpoch]() {
        QStringList staleMarkKeys;
        for (auto it = marks.cbegin(); it != marks.cend(); ++it)
        {
          // Shutdown waits for this task; stop between stats on a slow or offline volume.
          if (callbackGate->closed.load(std::memory_order_acquire))
          {
            return;
          }
          const dedup::LocalFileState fileState = dedup::localFileStateForCacheProbe(it.value());
          if (fileState == dedup::LocalFileState::MissingOrNotRegularFile)
          {
            staleMarkKeys.push_back(it.key());
          }
        }
        QCoreApplication* app = QCoreApplication::instance();
        if (app == nullptr || callbackGate->closed.load(std::memory_order_acquire))
        {
          return;
        }
        QMetaObject::invokeMethod(
          app,
          [controller, callbackGate, staleMarkKeys, resetGeneration, dataEpoch]() {
            if (!controller || callbackGate->closed.load(std::memory_order_acquire))
            {
              return;
            }
            controller->m_staleMarkProbeInFlight = false;
            if (
              controller->m_shuttingDown || controller->m_scanning || controller->m_scanFinishing
              || controller->m_trashOperationInProgress || controller->m_trashRecoveryInProgress
              || !controller->m_trashRecoveryHealthy
              || resetGeneration != controller->m_trashMarksResetGeneration
              || dataEpoch != controller->m_dataEpoch)
            {
              return;
            }
            bool staleMarksRemoved = false;
            for (const QString& markKey : staleMarkKeys)
            {
              staleMarksRemoved =
                controller->removeMarkedForTrashByKey(markKey) || staleMarksRemoved;
            }
            if (staleMarksRemoved)
            {
              controller->notifyMarkedForTrashChanged();
              controller->refreshMarkedStateInSelectedVariants();
            }
          },
          Qt::QueuedConnection);
      }));
  }

  if (marksChanged)
  {
    notifyMarkedForTrashChanged();
    refreshMarkedStateInSelectedVariants();
  }

  // Cache verification publishes exact duplicate signatures inside the same
  // transaction that removes stale rows.  Counts alone are not evidence that
  // the selected group changed: malformed or unrelated rows must never cause
  // an 80 GiB index to restart its full group query.
  const bool selectedGroupAffected =
    !m_selectedGroupKey.isEmpty()
    && cleanupResult.affectedDuplicateGroupKeys.contains(m_selectedGroupKey);

  const auto invalidateAffectedGroupCaches = [this](const QString& groupKey) {
    if (groupKey.isEmpty())
    {
      return;
    }
    // The visible selected-file model is retained while its replacement query
    // runs, but every action cache for an affected group must be discarded.
    // Otherwise a later bulk action could reuse paths from before maintenance
    // changed or removed one of the group's verified rows.
    m_fullFilesByGroup.remove(groupKey);
    m_groupPathsByKey.remove(groupKey);
    m_groupMarkStateByKey.remove(groupKey);
    m_recommendedKeepPathByGroupKey.remove(groupKey);
    if (groupKey != m_selectedGroupKey)
    {
      m_finalFilesByGroup.remove(groupKey);
    }
  };
  for (const QString& groupKey : std::as_const(cleanupResult.affectedDuplicateGroupKeys))
  {
    invalidateAffectedGroupCaches(groupKey);
  }
  for (const auto& impact : std::as_const(cleanupResult.affectedDuplicateGroups))
  {
    invalidateAffectedGroupCaches(impact.groupKey);
  }

  bool visibleGroupsChanged = allMarksInvalidated;
  bool filteredMembershipChanged = m_minimumDuplicateCopies > 2
    && std::ranges::any_of(cleanupResult.affectedDuplicateGroupKeys, [&](const QString& key) {
      return std::ranges::none_of(cleanupResult.affectedDuplicateGroups, [&](const auto& impact) {
        return impact.groupKey == key;
      });
    });
  for (const auto& impact : cleanupResult.affectedDuplicateGroups)
  {
    if (m_minimumDuplicateCopies > 2
        && (impact.occurrencesBefore >= m_minimumDuplicateCopies)
             != (impact.occurrencesAfter >= m_minimumDuplicateCopies))
      filteredMembershipChanged = true;
    auto group = std::find_if(
      m_duplicateGroupData.begin(),
      m_duplicateGroupData.end(),
      [&impact](const dedup::DuplicateGroup& candidate) {
        return candidate.key == impact.groupKey;
      });
    if (group == m_duplicateGroupData.end())
    {
      continue;
    }
    if (impact.occurrencesAfter < 2)
    {
      // Keep an actively selected companion until the authorized selected-file
      // query confirms removal; all other affected rows can disappear now.
      if (impact.groupKey != m_selectedGroupKey)
      {
        m_duplicateGroupData.erase(group);
      }
      else
        group->occurrences = static_cast<int>(qMax<qint64>(0, impact.occurrencesAfter));
      visibleGroupsChanged = true;
      continue;
    }
    group->occurrences = static_cast<int>(qMin<qint64>(
      impact.occurrencesAfter, std::numeric_limits<int>::max()));
    group->totalBytes =
      impact.sizeBytes > 0
          ? (impact.occurrencesAfter
                 > std::numeric_limits<qint64>::max() / impact.sizeBytes
               ? std::numeric_limits<qint64>::max()
               : impact.sizeBytes * impact.occurrencesAfter)
          : 0;
    visibleGroupsChanged = true;
  }
  if (m_duplicateGroupTotalCountKnown && cleanupResult.duplicateGroupCountDelta != 0)
  {
    m_duplicateGroupTotalCount = qMax<qint64>(
      0, m_duplicateGroupTotalCount + cleanupResult.duplicateGroupCountDelta);
    visibleGroupsChanged = true;
  }
  if (m_minimumDuplicateCopies <= 2 && m_groupSearchQuery.isEmpty() && m_duplicateGroupTotalCountKnown)
  {
    const bool matchingCountChanged = !m_matchingDuplicateGroupTotalCountKnown
                                      || m_matchingDuplicateGroupTotalCount != m_duplicateGroupTotalCount;
    m_matchingDuplicateGroupTotalCount = m_duplicateGroupTotalCount;
    m_matchingDuplicateGroupTotalCountKnown = true;
    if (matchingCountChanged) emit duplicateGroupsChanged();
  }
  if (visibleGroupsChanged)
  {
    rebuildGroupVariantsFromData();
  }

  if (selectedGroupAffected)
  {
    const dedup::DuplicateGroup* selected = findGroupByKey(m_selectedGroupKey);
    if (selected != nullptr)
    {
      requestSelectedFilesLoadFromDatabase(*selected, true);
      if (!silent) setBackgroundCleanupInfo(
        QStringLiteral("Cache cleanup changed the selected group; refreshing verified files."));
    }
  }

  // Threshold crossings can remove a visible member or admit an off-page group.
  // Reload only the bounded query page, retaining the selected-file and mark caches.
  if (filteredMembershipChanged)
  {
    m_matchingDuplicateGroupTotalCountKnown = false;
    emit duplicateGroupsChanged();
    if (m_databaseReady && !m_scanCacheResetDrainActive && !m_shuttingDown)
      refreshGroupsFromDatabase(true);
  }
}

void AppController::dispatchNextManualCacheVerificationSlice()
{
  if (!m_manualCacheVerification || m_shuttingDown || m_scanning || m_trashOperationInProgress)
  {
    return;
  }
  if (m_cacheVerificationState != CacheVerificationState::Running
      && m_cacheVerificationState != CacheVerificationState::Pausing)
  {
    return;
  }
  if (m_manualCacheVerificationPauseRequested || m_controlledShutdownRequested
      || m_shutdownIrreversible)
  {
    m_manualCacheVerificationPauseRequested = false;
    m_manualCacheVerificationYieldForForeground = false;
    m_manualCacheVerificationResumeAfterForeground = false;
    m_manualCacheVerificationCancelRequested = false;
    setCacheVerificationState(
      CacheVerificationState::Paused,
      QStringLiteral("Paused at a durable verification boundary."));
    m_cacheHealthVerificationInProgress = false;
    updateCacheHealthPhase(CacheHealthPhase::Interrupted, m_cacheVerificationWaitReason);
    setBackgroundCleanupInfo(QStringLiteral("Full cache verification paused."));
    emit cacheHealthChanged();
    if (m_controlledShutdownRequested && !m_shuttingDown)
    {
      advanceControlledShutdown();
    }
    return;
  }
  if (m_cacheVerificationState != CacheVerificationState::Running)
  {
    return;
  }
  if (reconcileIdleBackgroundCleanup())
  {
    return;
  }
  if (m_backgroundCleanupWatcher.isRunning() || m_backgroundCleanupInProgress)
  {
    return;
  }
  m_backgroundCleanupRequested = false;
  const BackgroundMaintenanceDispatch dispatch = dispatchBackgroundMaintenance();
  if (dispatch == BackgroundMaintenanceDispatch::Rejected)
  {
    setCacheVerificationState(
      CacheVerificationState::Failed,
      QStringLiteral("The next verification slice could not be started."));
    m_cacheHealthVerificationInProgress = false;
    setBackgroundCleanupInfo(m_cacheVerificationWaitReason);
    scheduleBackgroundMaintenance();
    emit cacheHealthChanged();
  }
}

void AppController::resumeManualCacheVerificationAfterForeground()
{
  if (
    m_shuttingDown || !m_manualCacheVerificationResumeAfterForeground
    || !m_manualCacheVerification)
  {
    return;
  }
  if (
    m_selectedGroupDetailsLoading || m_selectedFilesLoadCompletionPending
    || m_selectedLocationIndexCompletionPending || m_selectedLocationPageCompletionPending
    || !m_pendingSelectedLocationPages.isEmpty() || m_bulkMarkWatcher.isRunning())
  {
    return;
  }

  if (
    m_manualCacheVerificationPauseRequested
    || (m_cacheVerificationState == CacheVerificationState::Pausing
        && !m_manualCacheVerificationYieldForForeground))
  {
    // Foreground work may settle the same AutomaticSlice handoff that a user
    // is pausing.  Preserve the pause at this boundary and leave the
    // unreserved ManualFull request resumable; do not force a reservation or
    // helper dispatch from a stale continuation.
    m_manualCacheVerificationResumeAfterForeground = false;
    m_manualCacheVerificationYieldForForeground = false;
    m_manualCacheVerificationPauseRequested = false;
    m_manualCacheVerificationCancelRequested = false;
    m_cacheHealthVerificationInProgress = false;
    setCacheVerificationState(
      CacheVerificationState::Paused,
      QStringLiteral("Full cache verification is paused before its first durable boundary."));
    updateCacheHealthPhase(CacheHealthPhase::Interrupted, m_cacheVerificationWaitReason);
    setBackgroundCleanupInfo(QStringLiteral(
      "Full cache verification paused before its first slice; Resume will continue preparation."));
    emit cacheHealthChanged();
    return;
  }

  m_manualCacheVerificationResumeAfterForeground = false;
  m_manualCacheVerificationYieldForForeground = false;
  m_cacheHealthVerificationInProgress = true;
  if (m_cacheVerificationNumericRunId <= 0)
  {
    // Foreground work can win while an AutomaticSlice is still draining and
    // before ManualFull has reserved its durable run.  Resume that original
    // preparation instead of dispatching a run-less verification slice.
    setCacheVerificationState(CacheVerificationState::Preparing);
    updateCacheHealthPhase(CacheHealthPhase::Queued);
    setBackgroundCleanupInfo(QStringLiteral("Preparing full cache verification..."));
    emit cacheHealthChanged();
    QTimer::singleShot(0, this, &AppController::continueStartingFullCacheVerification);
    return;
  }

  setCacheVerificationState(CacheVerificationState::Running);
  updateCacheHealthPhase(CacheHealthPhase::Queued);
  setBackgroundCleanupInfo(QStringLiteral("Resuming full cache verification..."));
  emit cacheHealthChanged();
  QTimer::singleShot(0, this, &AppController::dispatchNextManualCacheVerificationSlice);
}

void AppController::completeManualCacheVerification(const BackgroundCleanupResult& result)
{
  const bool sliceHasIssues = result.unresolvedPaths > 0
                              || std::any_of(
                                result.sweepSeeds.cbegin(), result.sweepSeeds.cend(),
                                [](const auto& seed) {
                                  return !seed.authorized;
                                })
                              || std::any_of(
                                result.sweepProgress.cbegin(), result.sweepProgress.cend(),
                                [](const auto& progress) {
                                  return progress.unresolvedPaths > 0;
                                });
  m_cacheVerificationEncounteredIssues =
    m_cacheVerificationEncounteredIssues || sliceHasIssues;
  if (!result.resumeAfterPathKey.isEmpty() || result.moreRemaining)
  {
    m_backgroundCleanupResumeAfterPathKey = result.resumeAfterPathKey;
  }
  const auto saturatingAdd = [](const qint64 current, const qint64 increment) {
    const qint64 base = qMax<qint64>(0, current);
    const qint64 delta = qMax<qint64>(0, increment);
    return base > std::numeric_limits<qint64>::max() - delta
             ? std::numeric_limits<qint64>::max()
             : base + delta;
  };
  const qint64 observedChecked =
    saturatingAdd(m_cacheVerificationChecked, result.checkedPaths);
  const bool targetInvariantViolated =
    m_cacheVerificationTotal >= 0 && observedChecked > m_cacheVerificationTotal;
  m_cacheVerificationChecked = targetInvariantViolated
                                 ? m_cacheVerificationTotal
                                 : observedChecked;
  m_cacheVerificationRemoved =
    saturatingAdd(m_cacheVerificationRemoved, result.removedPaths);
  m_cacheVerificationChanged =
    saturatingAdd(m_cacheVerificationChanged, result.changedPaths);
  m_cacheVerificationUnresolved =
    saturatingAdd(m_cacheVerificationUnresolved, result.unresolvedPaths);
  m_cacheHealthCheckedThisRun = m_cacheVerificationChecked;
  if (!result.sweepProgress.isEmpty())
  {
    // Manual slices are fair across scopes.  The first progress entry is not
    // necessarily the scope whose durable checkpoint was written last, so it
    // must not overwrite the operation-owned current-scope indicator after a
    // multi-scope slice.  Prefer the last entry that carries observable work
    // or a durable cursor, then fall back to the last named scope for an empty
    // but completed boundary.
    const auto hasDurableProgress = [](const auto& progress) {
      return progress.checkedPaths > 0 || progress.removedPaths > 0
             || progress.changedPaths > 0 || progress.unresolvedPaths > 0
             || !progress.cursorPathKey.isEmpty() || progress.cursorRowId > 0
             || progress.completed || progress.moreRemaining
             || !progress.lastError.isEmpty();
    };
    auto currentScopeIt = std::find_if(
      result.sweepProgress.crbegin(), result.sweepProgress.crend(),
      [&hasDurableProgress](const auto& progress) {
        return !progress.scopeLocator.isEmpty() && hasDurableProgress(progress);
      });
    if (currentScopeIt == result.sweepProgress.crend())
    {
      currentScopeIt = std::find_if(
        result.sweepProgress.crbegin(), result.sweepProgress.crend(),
        [](const auto& progress) { return !progress.scopeLocator.isEmpty(); });
    }
    if (currentScopeIt != result.sweepProgress.crend())
    {
      m_cacheHealthCurrentScope = currentScopeIt->scopeLocator;
      m_cacheVerificationCurrentScope = currentScopeIt->scopeLocator;
    }
  }
  else if (m_cacheVerificationCurrentScope.isEmpty() && !m_scopes.isEmpty())
  {
    m_cacheVerificationCurrentScope = m_scopes.constFirst();
    m_cacheHealthCurrentScope = m_cacheVerificationCurrentScope;
  }
  m_cacheVerificationRemaining = m_cacheVerificationTotal >= 0
                                   ? qMax<qint64>(
                                       0, m_cacheVerificationTotal - m_cacheVerificationChecked)
                                   : (result.moreRemaining ? -1 : 0);
  m_cacheVerificationElapsedMs = m_cacheVerificationClock.isValid()
                                    ? m_cacheVerificationClock.elapsed()
                                    : m_cacheVerificationElapsedMs;
  m_cacheVerificationWaitReason = result.errorMessage;
  // Counters and current scope are operation-owned Q_PROPERTY values.  They
  // change at every durable manual slice, including a slice that immediately
  // queues its successor, so notify them before any terminal/continuation
  // branch returns.
  const bool shutdownStopping = m_shuttingDown || m_controlledShutdownRequested;
  emit cacheVerificationChanged();
  if (!shutdownStopping && !m_manualCacheVerificationPauseRequested)
  {
    persistManualCacheVerificationRun(
      DatabaseManager::CacheValidationRunState::Running, m_cacheVerificationWaitReason);
  }
  persistCacheVerificationState();
  if (!shutdownStopping)
  {
    requestCacheHealthSummary();
  }
  refreshCacheHealthPresentation();
  m_backgroundCleanupCancelToken.reset();
  m_backgroundCleanupRequested = false;
  if (!shutdownStopping)
  {
    dispatchPendingSelectedFilesAfterMaintenance();
  }

  const auto advanceShutdownIfNeeded = [&]() {
    if (m_controlledShutdownRequested && !m_shuttingDown)
    {
      advanceControlledShutdown();
    }
  };
  const auto pauseAtDurableBoundary = [&]() {
    m_manualCacheVerificationPauseRequested = false;
    m_manualCacheVerificationYieldForForeground = false;
    m_manualCacheVerificationResumeAfterForeground = false;
    m_manualCacheVerificationCancelRequested = false;
    setCacheVerificationState(
      CacheVerificationState::Paused,
      QStringLiteral("Paused at a durable verification boundary."));
    m_cacheHealthVerificationInProgress = false;
    updateCacheHealthPhase(CacheHealthPhase::Interrupted, m_cacheVerificationWaitReason);
    setBackgroundCleanupInfo(QStringLiteral("Full cache verification paused."));
    // Pausing keeps the run resumable and suppresses automatic slices until
    // the user explicitly resumes it.
    emit cacheHealthChanged();
    advanceShutdownIfNeeded();
  };

  if (m_manualCacheVerificationRestartPending)
  {
    m_manualCacheVerificationRestartPending = false;
    if (!shutdownStopping)
    {
      m_manualCacheVerificationCancelRequested = false;
      m_manualCacheVerificationPauseRequested = false;
      // Persist the terminal state while the old durable run identity is still
      // attached to the controller. Clearing the identity first leaves the old
      // row Running and makes startup recovery resurrect a run the user already
      // superseded.
      setCacheVerificationState(
        CacheVerificationState::Superseded,
        QStringLiteral("Superseded by a new full verification requested by the user."));
      m_cacheVerificationRunId.clear();
      m_cacheVerificationNumericRunId = 0;
      m_cacheVerificationTargetGeneration = 0;
      m_backgroundCleanupResumeAfterPathKey.clear();
      m_cacheVerificationChecked = 0;
      m_cacheVerificationRemoved = 0;
      m_cacheVerificationChanged = 0;
      m_cacheVerificationUnresolved = 0;
      persistCacheVerificationState();
      QTimer::singleShot(0, this, &AppController::startFullCacheVerification);
      return;
    }
  }

  if (targetInvariantViolated)
  {
    // The target is an immutable snapshot.  Continuing after a helper reports
    // more completed rows would silently verify rows outside that snapshot or
    // revisit an exhausted lane.  Keep the display bounded, persist an
    // explicit failure, and require a fresh run rather than fabricating a
    // larger target.
    m_manualCacheVerificationPauseRequested = false;
    m_manualCacheVerificationCancelRequested = false;
    const QString invariantReason = QStringLiteral(
      "Full verification stopped because completed rows exceeded its saved target; "
      "restart from the beginning to create a fresh snapshot.");
    qCWarning(dedup::diagnostics::database)
      << "Manual cache verification target invariant violated"
      << m_cacheVerificationNumericRunId << observedChecked << m_cacheVerificationTotal;
    setCacheVerificationState(CacheVerificationState::Failed, invariantReason);
    m_cacheHealthVerificationInProgress = false;
    updateCacheHealthPhase(CacheHealthPhase::Error, invariantReason);
    setBackgroundCleanupInfo(invariantReason);
    scheduleBackgroundMaintenance();
    emit cacheHealthChanged();
    advanceShutdownIfNeeded();
    return;
  }

  const bool targetExhausted =
    m_cacheVerificationTotal >= 0 && m_cacheVerificationRemaining == 0;
  // A helper can report cancellation together with its final streamed
  // publication error after the last row has already been durably committed.
  // That is a successful terminal boundary, not a failed verification.  The
  // cancellation path below still handles every non-terminal prefix.
  const bool cancellationAtFinalBoundary = result.cancelled && targetExhausted;

  if (result.cancelled && !targetExhausted)
  {
    // An explicit Pause or shutdown wins over a foreground yield.  Both paths
    // cancel the current bounded helper, but only Pause/shutdown should leave
    // the durable ManualFull run in Paused; otherwise the next foreground
    // completion would silently resume it.
    if (m_manualCacheVerificationPauseRequested || shutdownStopping)
    {
      pauseAtDurableBoundary();
      return;
    }
    if (m_manualCacheVerificationYieldForForeground)
    {
      m_manualCacheVerificationYieldForForeground = false;
      m_manualCacheVerificationPauseRequested = false;
      m_manualCacheVerificationCancelRequested = false;
      m_cacheHealthVerificationInProgress = false;
      setCacheVerificationState(
        CacheVerificationState::Running,
        QStringLiteral("Verification paused for foreground browsing; it will resume afterward."));
      updateCacheHealthPhase(CacheHealthPhase::Queued, m_cacheVerificationWaitReason);
      setBackgroundCleanupInfo(QStringLiteral(
        "Foreground browsing has priority; full cache verification will resume at the next boundary."));
      emit cacheHealthChanged();
      dispatchPendingSelectedFilesAfterMaintenance();
      return;
    }
    else
    {
      m_manualCacheVerificationCancelRequested = false;
      setCacheVerificationState(
        CacheVerificationState::Interrupted,
        QStringLiteral("Full cache verification stopped at a durable boundary."));
      m_cacheHealthVerificationInProgress = false;
      updateCacheHealthPhase(CacheHealthPhase::Interrupted, m_cacheVerificationWaitReason);
      setBackgroundCleanupInfo(QStringLiteral("Full cache verification cancelled; progress was saved."));
      // Cancel releases the low-priority maintenance lane.  The durable run
      // remains Interrupted/resumable, while periodic cleanup may continue.
      scheduleBackgroundMaintenance();
    }
    emit cacheHealthChanged();
    advanceShutdownIfNeeded();
    return;
  }

  const bool blockedAtResourceBoundary =
    result.partialCoverageBlocked
    || result.termination
         == dedup::MaintenanceService::CacheVerificationTermination::PartialCoverageBlocked
    || result.resourceAdmissionDeferred
    || result.termination
         == dedup::MaintenanceService::CacheVerificationTermination::WaitingForResources;
  if ((!result.errorMessage.isEmpty() || result.error.has_value())
      && !blockedAtResourceBoundary && !cancellationAtFinalBoundary)
  {
    setCacheVerificationState(
      CacheVerificationState::Failed,
      result.errorMessage.isEmpty() ? QStringLiteral("The verification slice failed safely.")
                                    : result.errorMessage);
    m_cacheHealthVerificationInProgress = false;
    updateCacheHealthPhase(CacheHealthPhase::Error, m_cacheVerificationWaitReason);
    setBackgroundCleanupInfo(m_cacheVerificationWaitReason);
    // A failed manual slice has a durable run state and must not strand the
    // ordinary low-priority cleanup lane.  The saved manual run remains
    // resumable, while automatic cleanup can safely continue.
    scheduleBackgroundMaintenance();
    emit cacheHealthChanged();
    advanceShutdownIfNeeded();
    return;
  }

  if (blockedAtResourceBoundary)
  {
    // A safe publication can be refused after the streamed prefix has been
    // committed.  That is resumable partial coverage, not a successful full
    // pass.  Keep the durable ManualFull run attached and retain a positive
    // remainder even when the helper had no next page to report.
    if (m_cacheVerificationRemaining <= 0)
    {
      m_cacheVerificationRemaining = m_cacheVerificationTotal >= 0
                                       ? qMax<qint64>(
                                           1,
                                           m_cacheVerificationTotal
                                             - m_cacheVerificationChecked)
                                       : 1;
    }
    const QString waitReason =
      !result.resourceWaitReason.isEmpty()
        ? result.resourceWaitReason
        : (!result.errorMessage.isEmpty()
             ? result.errorMessage
             : QStringLiteral(
                 "Verification paused at a safe database boundary; resume when storage "
                 "admission is available."));
    m_cacheVerificationWaitReason = waitReason;
    setCacheVerificationState(
      CacheVerificationState::Interrupted,
      waitReason);
    m_cacheHealthVerificationInProgress = false;
    updateCacheHealthPhase(CacheHealthPhase::Interrupted, waitReason);
    setBackgroundCleanupInfo(
      QStringLiteral("Full cache verification paused: %1").arg(waitReason));
    // Interrupted runs are resumable and do not own the automatic maintenance
    // lane, so the normal scheduler may continue while the user can resume.
    scheduleBackgroundMaintenance();
    emit cacheHealthChanged();
    advanceShutdownIfNeeded();
    return;
  }

  if (result.moreRemaining && !targetExhausted)
  {
    // A bounded slice can finish cleanly just before observing a pause,
    // cancel, foreground-yield, or quit request.  Settle at this durable
    // boundary instead of dispatching another slice that would be rejected
    // and misclassified as Failed.
    if (m_manualCacheVerificationPauseRequested || shutdownStopping)
    {
      pauseAtDurableBoundary();
      return;
    }
    if (m_manualCacheVerificationYieldForForeground)
    {
      m_manualCacheVerificationYieldForForeground = false;
      m_manualCacheVerificationPauseRequested = false;
      m_manualCacheVerificationCancelRequested = false;
      m_cacheHealthVerificationInProgress = false;
      setCacheVerificationState(
        CacheVerificationState::Running,
        QStringLiteral("Verification paused for foreground browsing; it will resume afterward."));
      updateCacheHealthPhase(CacheHealthPhase::Queued, m_cacheVerificationWaitReason);
      setBackgroundCleanupInfo(QStringLiteral(
        "Foreground browsing has priority; full cache verification will resume at the next boundary."));
      emit cacheHealthChanged();
      dispatchPendingSelectedFilesAfterMaintenance();
      return;
    }
    if (m_manualCacheVerificationCancelRequested)
    {
      m_manualCacheVerificationCancelRequested = false;
      setCacheVerificationState(
        CacheVerificationState::Interrupted,
        QStringLiteral("Full cache verification stopped at a durable boundary."));
      m_cacheHealthVerificationInProgress = false;
      updateCacheHealthPhase(CacheHealthPhase::Interrupted, m_cacheVerificationWaitReason);
      setBackgroundCleanupInfo(QStringLiteral("Full cache verification cancelled; progress was saved."));
      scheduleBackgroundMaintenance();
      emit cacheHealthChanged();
      return;
    }
    const bool finishingFinalBoundary =
      m_cacheVerificationTotal >= 0
      && m_cacheVerificationChecked >= m_cacheVerificationTotal;
    m_cacheHealthVerificationInProgress = true;
    if (result.readerAdmissionDeferred)
    {
      const QString readerStatus =
        QStringLiteral("Waiting for the database reader barrier to reopen.");
      setCacheVerificationState(CacheVerificationState::Running, readerStatus);
      updateCacheHealthPhase(CacheHealthPhase::OpeningDatabase, readerStatus);
      setBackgroundCleanupInfo(readerStatus);
    }
    else if (finishingFinalBoundary)
    {
      const QString boundaryStatus =
        QStringLiteral("Finishing the final durable verification boundary...");
      setCacheVerificationState(CacheVerificationState::Running, boundaryStatus);
      updateCacheHealthPhase(CacheHealthPhase::SavingResults, boundaryStatus);
      setBackgroundCleanupInfo(boundaryStatus);
    }
    else
    {
      setCacheVerificationState(CacheVerificationState::Running);
      updateCacheHealthPhase(CacheHealthPhase::CheckingFiles);
      setBackgroundCleanupInfo(
        QStringLiteral("Full cache verification continuing: checked %1 entries.")
          .arg(formatCountForUi(m_cacheVerificationChecked)));
    }
    emit cacheHealthChanged();
    QTimer::singleShot(
      result.readerAdmissionDeferred ? kManualVerificationReaderRetryMs : 0,
      this,
      &AppController::dispatchNextManualCacheVerificationSlice);
    return;
  }

  const bool issues = m_cacheVerificationEncounteredIssues
                      || m_cacheVerificationUnresolved > 0;
  if (!issues)
  {
    m_cacheVerificationRemaining = 0;
  }
  else if (m_cacheVerificationTotal >= 0)
  {
    // An unavailable scope is completed for this pass but its unexamined rows
    // remain cached for the next full run.  Keep that remainder visible rather
    // than claiming that every target row was checked.
    m_cacheVerificationRemaining =
      qMax<qint64>(0, m_cacheVerificationTotal - m_cacheVerificationChecked);
  }
  setCacheVerificationState(
    issues ? CacheVerificationState::CompletedWithIssues : CacheVerificationState::Completed,
    issues ? QStringLiteral("Completed with unavailable or unresolved paths.") : QString());
  m_cacheHealthVerificationInProgress = false;
  m_cacheHealthLastRun = QDateTime::currentDateTime().toString(Qt::ISODateWithMs);
  updateCacheHealthPhase(issues ? CacheHealthPhase::Error : CacheHealthPhase::Complete,
                         m_cacheVerificationWaitReason);
  setBackgroundCleanupInfo(
    issues ? QStringLiteral("Full cache verification completed with issues.")
           : QStringLiteral("Full cache verification completed."));
  m_manualCacheVerification = false;
  m_manualCacheVerificationPauseRequested = false;
  m_manualCacheVerificationCancelRequested = false;
  m_manualCacheVerificationRecovering = false;
  m_manualCacheVerificationResumeAfterAutomaticCleanup = false;
  m_cacheVerificationSavedRunCompatible = false;
  m_backgroundCleanupResumeAfterPathKey.clear();
  persistCacheVerificationState();
  emit cacheHealthChanged();
  scheduleBackgroundMaintenance();
  advanceShutdownIfNeeded();
}

bool AppController::backgroundMaintenanceForegroundBusy() const
{
  return m_scanning || m_scanWatcher.isRunning() || m_scanFinishing
         || m_scanResultsReloadPending || m_partialPersistenceInProgress
         || m_duplicateGroupsLoadWatcher.isRunning() || m_pendingDuplicateGroupsLoad.valid
         || m_scanStartPendingAfterCleanup || m_trashOperationInProgress
         || m_selectedGroupDetailsLoading || m_selectedFilesLoadCompletionPending
         || m_selectedGroupLocationsLoading || m_selectedLocationIndexCompletionPending
         || m_selectedLocationPageCompletionPending || m_bulkMarkWatcher.isRunning()
         || m_duplicateReconciliationCompletionPending || groupVerificationInProgress()
         || bulkMarkInProgress() || m_excludedWorkRepairWatcher.isRunning()
         || m_excludedScopePruneWatcher.isRunning() || m_directoryIssueRetryInProgress;
}

AppController::BackgroundMaintenanceDispatch AppController::dispatchBackgroundMaintenance()
{
  if (
    m_shuttingDown || m_controlledShutdownRequested || m_shutdownIrreversible
    || m_scanIndexResetRequired || m_scanIndexResetInProgress
    || m_scanCacheResetRequested
    || storageMaintenanceInProgress())
  {
    return BackgroundMaintenanceDispatch::Rejected;
  }

  // A saved manual verification owns the cache-verifier cursor.  Automatic
  // idle cleanup must not steal it while the user has paused or cancelled the
  // run; the explicit Resume action is the only way to reopen admission.
  if (m_manualCacheVerification
      && (m_cacheVerificationState == CacheVerificationState::Paused
          || m_cacheVerificationState == CacheVerificationState::Cancelling))
  {
    return BackgroundMaintenanceDispatch::Queued;
  }
  if (m_manualCacheVerification && m_cacheVerificationNumericRunId <= 0)
  {
    // A manual helper must never run with a synthetic run id.  Keep the
    // request queued until the durable reservation callback supplies SQLite's
    // actual row id.
    return BackgroundMaintenanceDispatch::Queued;
  }

  if (m_backgroundMaintenanceIdleTimer.isActive())
  {
    m_backgroundMaintenanceIdleTimer.stop();
  }

  if (!m_databaseReady)
  {
    m_pendingBackgroundMaintenance = true;
    updateCacheHealthPhase(CacheHealthPhase::Queued);
    return BackgroundMaintenanceDispatch::Queued;
  }

  if (backgroundMaintenanceForegroundBusy())
  {
    m_pendingBackgroundMaintenance = true;
    setBackgroundCleanupInfo(
      QStringLiteral("Cache cleanup queued until foreground work finishes."));
    updateCacheHealthPhase(CacheHealthPhase::Queued);
    return BackgroundMaintenanceDispatch::Queued;
  }

  if (!m_manualCacheVerification && !m_backgroundCleanupWatcher.isRunning()
      && (databaseStorageOperationInProgress() || m_databaseCandidateWatcher.isRunning()
          || !m_candidateDatabasePath.isEmpty()
          || !databaseReadersIdle() || m_trashRecoveryInProgress))
  {
    m_pendingBackgroundMaintenance = true;
    m_backgroundMaintenanceIdleTimer.start(kBackgroundMaintenanceIdleDelayMs);
    return BackgroundMaintenanceDispatch::Queued;
  }

#ifdef Q_OS_WIN
  if (!m_manualCacheVerification && !QStandardPaths::isTestModeEnabled()
      && !m_backgroundCleanupWatcher.isRunning() && !m_backgroundCleanupInProgress)
  {
    LASTINPUTINFO inputInfo{};
    inputInfo.cbSize = sizeof(LASTINPUTINFO);
    if (GetLastInputInfo(&inputInfo) != 0)
    {
      const DWORD idleMs = static_cast<DWORD>(GetTickCount() - inputInfo.dwTime);
      if (idleMs < static_cast<DWORD>(kBackgroundMaintenanceIdleDelayMs))
      {
        const int remainingMs = qBound(
          100,
          kBackgroundMaintenanceIdleDelayMs - static_cast<int>(idleMs),
          kBackgroundMaintenanceIdleDelayMs);
        m_backgroundMaintenanceIdleTimer.start(remainingMs);
        return BackgroundMaintenanceDispatch::Queued;
      }
    }
  }
#endif

  if (m_backgroundCleanupRequested)
  {
    m_pendingBackgroundMaintenance = false;
    if (m_backgroundCleanupWatcher.isRunning() || m_backgroundCleanupInProgress)
    {
      return BackgroundMaintenanceDispatch::Started;
    }
    // A stale requested bit must not suppress a new worker forever.
    m_backgroundCleanupRequested = false;
  }
  m_pendingBackgroundMaintenance = false;
  m_backgroundCleanupRequested = true;

  const bool started = m_backgroundCleanupWatcher.isRunning()
                       || startBackgroundStaleCleanup();
  if (!started)
  {
    // A failed dispatch is not an active verification.  Retain a useful
    // retry status, but do not leave the Verify button stuck in Verifying….
    m_backgroundCleanupRequested = false;
    m_pendingBackgroundMaintenance = true;
    updateCacheHealthPhase(
      CacheHealthPhase::Error,
      QStringLiteral("The cache verifier was not started; retry when the database is ready."));
    setBackgroundCleanupInfo(
      QStringLiteral("Cache verification was not started; no database work was dispatched."));
  }
  return started ? BackgroundMaintenanceDispatch::Started
                 : BackgroundMaintenanceDispatch::Rejected;
}

void AppController::startBackgroundMaintenance()
{
  static_cast<void>(dispatchBackgroundMaintenance());
}

void AppController::scheduleBackgroundMaintenance()
{
  scheduleBackgroundMaintenance(kBackgroundMaintenanceIdleDelayMs);
}

void AppController::scheduleBackgroundMaintenance(const int delayMs)
{
  if (reconcileIdleBackgroundCleanup())
  {
    return;
  }
  const bool manualVerificationOwnsMaintenance =
    m_manualCacheVerification
    && (m_cacheVerificationState == CacheVerificationState::Preparing
        || m_cacheVerificationState == CacheVerificationState::Running
        || m_cacheVerificationState == CacheVerificationState::Pausing
        || m_cacheVerificationState == CacheVerificationState::Paused
        || m_cacheVerificationState == CacheVerificationState::Cancelling);
  if (
    !m_automaticBackgroundMaintenanceEnabledForTesting || m_shuttingDown
    || m_controlledShutdownRequested || m_shutdownIrreversible
    || manualVerificationOwnsMaintenance || m_manualCacheVerificationRunWatcher.isRunning()
    || m_scanIndexResetRequired || m_scanIndexResetInProgress || m_scanCacheResetRequested
    || m_scanCacheResetDrainActive
    || storageMaintenanceInProgress()
    || (m_scopes.isEmpty() && !m_idleStoragePending))
  {
    return;
  }

  if (!m_databaseReady)
  {
    m_pendingBackgroundMaintenance = true;
    return;
  }

  if (backgroundMaintenanceForegroundBusy())
  {
    m_pendingBackgroundMaintenance = true;
    return;
  }

  if (
    m_backgroundCleanupRequested || m_backgroundCleanupWatcher.isRunning()
    || m_backgroundMaintenanceIdleTimer.isActive())
  {
    return;
  }

  m_backgroundMaintenanceIdleTimer.start(qMax(0, delayMs));
}

void AppController::updateCacheHealthPhase(
  const CacheHealthPhase phase, const QString& waitReason)
{
  const bool changed = m_cacheHealthPhase != phase || m_cacheHealthWaitReason != waitReason;
  m_cacheHealthPhase = phase;
  m_cacheHealthWaitReason = waitReason;
  if (changed)
  {
    emit cacheHealthChanged();
  }
}

void AppController::startCacheHealthProgressWatchdog()
{
  m_cacheHealthProgressClock.restart();
  m_cacheHealthProgressWatchdog.start();
}

void AppController::stopCacheHealthProgressWatchdog()
{
  m_cacheHealthProgressWatchdog.stop();
  m_cacheHealthProgressClock.invalidate();
}

bool AppController::reconcileIdleBackgroundCleanup()
{
  if (!m_backgroundCleanupInProgress || m_backgroundCleanupWatcher.isRunning())
  {
    return false;
  }

  // A completed future can briefly be idle while QFutureWatcher's queued
  // finished signal is waiting in this thread's event queue.  Let the normal
  // completion handler consume that result instead of clearing the lane and
  // starting a second worker beside it.
  if (m_backgroundCleanupCompletionHandled)
  {
    setBackgroundCleanupInProgress(false);
    m_backgroundCleanupRequested = false;
    m_backgroundCleanupCancelToken.reset();
    return false;
  }

  const QFuture<BackgroundCleanupResult> future = m_backgroundCleanupWatcher.future();
  if (future.isValid() && m_backgroundCleanupWatcher.isFinished())
  {
    if (!m_backgroundCleanupCompletionCallbackQueued)
    {
      m_backgroundCleanupCompletionCallbackQueued = true;
      QPointer<AppController> controller(this);
      auto callbackGate = m_asyncCallbackGate;
      QMetaObject::invokeMethod(
        this,
        [controller, callbackGate]() {
          if (controller == nullptr || callbackGate->closed.load(std::memory_order_acquire))
          {
            return;
          }
          controller->m_backgroundCleanupCompletionCallbackQueued = false;
          if (controller->m_backgroundCleanupInProgress
              && !controller->m_backgroundCleanupWatcher.isRunning()
              && !controller->m_backgroundCleanupCompletionHandled)
          {
            controller->onBackgroundStaleCleanupFinished();
          }
        },
        Qt::QueuedConnection);
    }
    return true;
  }

  // No worker and no finished future owns this state.  This is the stale bit
  // left by a rejected/aborted dispatch; clear only the presentation and
  // admission flags, leaving the durable cursor untouched.
  setBackgroundCleanupInProgress(false);
  m_backgroundCleanupRequested = false;
  m_backgroundCleanupCancelToken.reset();
  m_backgroundCleanupCompletionCallbackQueued = false;
  return false;
}

void AppController::setBackgroundCleanupInfo(const QString& message)
{
  if (message == m_backgroundCleanupInfo)
  {
    return;
  }
  m_backgroundCleanupInfo = message;
  emit backgroundCleanupInfoChanged();
  refreshCacheHealthPresentation();
}

void AppController::clearRoutineBackgroundCleanupPresentation()
{
  const bool routineInfo = isRoutineBackgroundCleanupPresentation(m_backgroundCleanupInfo);
  const bool routineStatus = isRoutineBackgroundCleanupPresentation(m_cacheHealthStatus);
  if (!routineInfo && !routineStatus)
  {
    return;
  }

  if (routineInfo)
  {
    m_backgroundCleanupInfo.clear();
    emit backgroundCleanupInfoChanged();
  }
  if (routineStatus)
  {
    m_cacheHealthStatus.clear();
    // refreshCacheHealthPresentation() compares against the already-cleared
    // value.  Notify this edge explicitly so an uninitialized/compatibility
    // controller cannot leave QML displaying the old routine footer.
    emit cacheHealthChanged();
  }
  refreshCacheHealthPresentation();
}

void AppController::setBackgroundCleanupInProgress(const bool inProgress)
{
  if (m_backgroundCleanupInProgress == inProgress)
  {
    return;
  }
  m_backgroundCleanupInProgress = inProgress;
  if (inProgress)
  {
    m_backgroundCleanupCompletionHandled = false;
    m_backgroundCleanupCompletionCallbackQueued = false;
  }
  emit backgroundCleanupInProgressChanged();
  if (m_backgroundCleanupActiveStorageOnly)
    return;
  m_cacheHealthVerificationInProgress = inProgress;
  if (inProgress)
  {
    if (m_cacheHealthPhase == CacheHealthPhase::Idle
        || m_cacheHealthPhase == CacheHealthPhase::Complete
        || m_cacheHealthPhase == CacheHealthPhase::Error)
    {
      updateCacheHealthPhase(CacheHealthPhase::OpeningDatabase);
    }
  }
  emit cacheHealthChanged();
}
