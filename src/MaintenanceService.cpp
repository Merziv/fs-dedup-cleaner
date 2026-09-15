#include "MaintenanceService.h"

#include "DatabaseQueryHelperClient.h"
#include "DatabaseQueryHelperProtocol.h"
#include "DatabaseSchema.h"
#include "DbWriteCoordinator.h"
#include "Diagnostics.h"
#include "DurableScanState.h"
#include "FileIdentityQt.h"
#include "PathUtils.h"
#include "ScopeAuthorization.h"

#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QDebug>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFileInfo>
#include <QtCore/QHash>
#include <QtCore/QSet>
#include <QtCore/QUuid>
#include <QtSql/QSqlDatabase>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <algorithm>
#include <exception>
#include <limits>
#include <tuple>
#include <utility>

namespace {

// Transaction detail remains explicitly opt-in in Release and Debug builds.
// QT_LOGGING_RULES=fsdedup.database.cleanup.debug=true enables diagnosis.
Q_LOGGING_CATEGORY(storageCleanupDetails, "fsdedup.database.cleanup", QtInfoMsg)

// A small freelist is cheaper to drain incrementally.  Once the database has
// at least this much reclaimable space, VACUUM INTO is worth the exclusive
// boundary and gives the user a useful, measurable optimization outcome.
constexpr qint64 kStorageMaterialReclaimBytes = 256LL * 1024LL * 1024LL;

// Idle cleanup runs between scans in slices this long. Every GC transaction
// is still a separate writer quantum with its own cancellation check, so a
// longer slice only removes per-slice setup and scheduling gaps; it never
// holds the writer longer or delays a new scan.
constexpr int kIdleStorageSliceMs = 400;
constexpr qint64 kIdleCleanupGrowthBytes = 16LL * 1024LL * 1024LL;

// Below the scan reserve every freed page matters, so reclamation runs much
// more often instead of waiting for the normal 30 s cadence.
constexpr qint64 kSpacePressureVacuumIntervalMs = 1'000;
constexpr qint64 kNormalVacuumIntervalMs = 30'000;

QString effectiveOperationId(const dedup::OperationContext& context, const QStringView prefix)
{
  return context.operationId.isEmpty() ? dedup::diagnostics::createOperationId(prefix)
                                       : context.operationId;
}

dedup::OperationError makeError(
  const dedup::OperationErrorCode code,
  const QString& operationId,
  const QString& message,
  const bool retryable)
{
  return dedup::OperationError{
    dedup::OperationErrorDomain::Maintenance, code, operationId, message, retryable};
}

void failCleanup(
  dedup::MaintenanceService::CleanupResult& result,
  const dedup::OperationErrorCode code,
  const QString& message,
  const bool retryable)
{
  result.error = makeError(code, result.operationId, message, retryable);
  if (code == dedup::OperationErrorCode::Cancelled)
  {
    result.cancelled = true;
  }
  else
  {
    result.errorMessage = message;
  }
}

void failPrune(
  dedup::MaintenanceService::ScopePruneResult& result,
  const dedup::OperationErrorCode code,
  const QString& message,
  const bool retryable)
{
  result.error = makeError(code, result.operationId, message, retryable);
  if (code == dedup::OperationErrorCode::Cancelled)
  {
    result.cancelled = true;
  }
  else
  {
    result.errorMessage = message;
  }
}

DatabaseManager::StorageDiagnostics storagePageMetrics(
  QSqlDatabase& database, const QString& expectedPath)
{
  DatabaseManager::StorageDiagnostics result;
  const qint64 measuredAtMs = QDateTime::currentMSecsSinceEpoch();
  result.databasePath = expectedPath;
  if (dedup::normalizePathForCompare(database.databaseName())
      != dedup::normalizePathForCompare(expectedPath))
  {
    result.errorMessage = QStringLiteral("The storage-maintenance database changed.");
    return result;
  }
  const auto scalar = [&](const QString& sql, qint64& value) {
    QSqlQuery query(database);
    if (!query.exec(sql) || !query.next())
    {
      result.errorMessage = query.lastError().text();
      if (result.errorMessage.isEmpty())
        result.errorMessage = QStringLiteral("Storage metadata is unavailable.");
      return false;
    }
    value = query.value(0).toLongLong();
    return true;
  };
  qint64 autoVacuum = 0;
  if (!scalar(QStringLiteral("PRAGMA page_size"), result.pageSize)
      || !scalar(QStringLiteral("PRAGMA page_count"), result.pageCount)
      || !scalar(QStringLiteral("PRAGMA freelist_count"), result.freelistPages)
      || !scalar(QStringLiteral("PRAGMA auto_vacuum"), autoVacuum))
  {
    return result;
  }
  result.autoVacuumMode = static_cast<int>(autoVacuum);
  const auto bytes = [&](const qint64 pages) {
    return result.pageSize > 0 && pages >= 0
                   && pages <= std::numeric_limits<qint64>::max() / result.pageSize
             ? pages * result.pageSize : std::numeric_limits<qint64>::max();
  };
  result.allocatedBytes = bytes(result.pageCount);
  result.reclaimableBytes = bytes(result.freelistPages);
  result.mainBytes = qMax<qint64>(0, QFileInfo(expectedPath).size());
  result.walBytes = qMax<qint64>(0, QFileInfo(expectedPath + QStringLiteral("-wal")).size());
  result.shmBytes = qMax<qint64>(0, QFileInfo(expectedPath + QStringLiteral("-shm")).size());
  result.journalBytes = qMax<qint64>(0, QFileInfo(expectedPath + QStringLiteral("-journal")).size());
  result.summaryComplete = QFileInfo(expectedPath).isFile();
  result.measuredAtMs = measuredAtMs;
  result.available = true;
  return result;
}

void runAutomaticStorageMaintenance(
  const dedup::MaintenanceService::CleanupRequest& request,
  dedup::MaintenanceService::CleanupResult& result)
{
  using Service = dedup::MaintenanceService;
  result.storageMaintenanceAttempted = true;
  Service::StorageOptimizationRequest storage;
  storage.databasePath = request.databasePath;
  storage.writeCoordinator = request.writeCoordinator;
  storage.maximumElapsedMs = kIdleStorageSliceMs;
  storage.dedicated = false;
  storage.allowCompaction = false;
  storage.continuation = request.storageContinuation;
  storage.context = request.context;
  const auto page = Service::optimizeStorage(std::move(storage));
  result.sessionGc = page.sessionGc;
  result.incrementalVacuum = page.vacuum;
  result.storageContinuation = page.continuation;
  result.storageMaintenancePending = page.moreRemaining;
  result.storageMaintenanceDeferred = page.deferred;
  result.storageNextDelayMs = page.nextDelayMs;
  result.storageMaintenanceError = page.errorMessage;
  if (request.storageMaintenanceOnly)
    result.cancelled = page.cancelled;
}

// Combine streamed verification frames without ever making one publication
// transaction larger than the caller's frame budget.  The normal helper emits
// one row per frame, but this also accepts a small seed/summary frame.
void appendPublicationChunk(
  DatabaseManager::CacheCleanupResult& destination,
  const DatabaseManager::CacheCleanupResult& source)
{
  destination.checkedPaths += source.checkedPaths;
  destination.removedPaths += source.removedPaths;
  destination.changedPaths += source.changedPaths;
  destination.unresolvedPaths += source.unresolvedPaths;
  destination.stalePathKeys += source.stalePathKeys;
  destination.changedPathKeys += source.changedPathKeys;
  destination.verifiedPathKeys += source.verifiedPathKeys;
  destination.deferredPathKeys += source.deferredPathKeys;
  if (!source.deferredReason.isEmpty())
    destination.deferredReason = source.deferredReason;
  destination.preserveUncertainRows = destination.preserveUncertainRows || source.preserveUncertainRows;
  destination.affectedPathKeys += source.affectedPathKeys;
  destination.affectedDuplicateGroupKeys += source.affectedDuplicateGroupKeys;
  destination.affectedDuplicateGroups += source.affectedDuplicateGroups;
  destination.malformedRowsRemoved += source.malformedRowsRemoved;
  destination.duplicateGroupCountDelta += source.duplicateGroupCountDelta;
  destination.unresolvedFindings += source.unresolvedFindings;
  if (source.validationRunId > 0)
    destination.validationRunId = source.validationRunId;
  if (source.targetGeneration > 0)
    destination.targetGeneration = source.targetGeneration;
  // A streamed manual-verification row carries the complete keyset tuple in
  // its top-level result as well as in sweepProgress.  Keep that tuple on a
  // bounded publication batch so the run-scope checkpoint committed with the
  // batch resumes after the exact row, including timestamped oldest-first
  // lanes.
  if (!source.resumeAfterPathKey.isEmpty())
    destination.resumeAfterPathKey = source.resumeAfterPathKey;
  if (!source.resumeAfterPathKeyBlob.isEmpty())
  {
    destination.resumeAfterPathKeyBlob = source.resumeAfterPathKeyBlob;
    destination.resumeAfterLastAttemptMs = source.resumeAfterLastAttemptMs;
    destination.resumeAfterLastSuccessfulMs = source.resumeAfterLastSuccessfulMs;
    destination.resumeAfterFirstIndexedMs = source.resumeAfterFirstIndexedMs;
  }
  if (source.resumeAfterRowId > 0)
    destination.resumeAfterRowId = source.resumeAfterRowId;
  destination.sweepSeeds += source.sweepSeeds;
  for (const auto& incoming : source.sweepProgress)
  {
    auto existing = std::find_if(
      destination.sweepProgress.begin(), destination.sweepProgress.end(),
      [&incoming](const auto& candidate) {
        return candidate.scopePathKey == incoming.scopePathKey;
      });
    if (existing == destination.sweepProgress.end())
    {
      destination.sweepProgress.push_back(incoming);
    }
    else
    {
      existing->cursorPathKey = incoming.cursorPathKey;
      existing->cursorRowId = incoming.cursorRowId;
      existing->checkedPaths += incoming.checkedPaths;
      existing->removedPaths += incoming.removedPaths;
      existing->changedPaths += incoming.changedPaths;
      existing->unresolvedPaths += incoming.unresolvedPaths;
      existing->completed = incoming.completed;
      existing->moreRemaining = incoming.moreRemaining;
      if (!incoming.lastError.isEmpty())
        existing->lastError = incoming.lastError;
    }
  }
}

// The helper's final result carries the cursor/seed/termination metadata that
// is not part of a row Data frame.  Subtract the streamed row prefix from that
// aggregate so a final summary transaction cannot double-count it.  This also
// preserves the one timed-out row synthesized by the client after a helper
// process is terminated during a native open.
DatabaseManager::CacheCleanupResult makePublicationTail(
  const DatabaseManager::CacheCleanupResult& aggregate,
  const QVector<DatabaseManager::CacheCleanupResult>& streamed,
  const int publishedRows)
{
  using Cleanup = DatabaseManager::CacheCleanupResult;
  Cleanup tail;
  tail.validationRunId = aggregate.validationRunId;
  tail.targetGeneration = aggregate.targetGeneration;
  tail.preserveUncertainRows = aggregate.preserveUncertainRows;
  tail.deferredReason = aggregate.deferredReason;
  tail.checkedPaths = qMax(0, aggregate.checkedPaths - publishedRows);
  tail.changedPaths = aggregate.changedPaths;
  tail.unresolvedPaths = aggregate.unresolvedPaths;
  tail.removedPaths = aggregate.removedPaths;
  tail.moreRemaining = aggregate.moreRemaining;
  tail.cancelled = aggregate.cancelled;
  tail.resumeAfterPathKey = aggregate.resumeAfterPathKey;
  tail.resumeAfterPathKeyBlob = aggregate.resumeAfterPathKeyBlob;
  tail.resumeAfterRowId = aggregate.resumeAfterRowId;
  tail.resumeAfterLastAttemptMs = aggregate.resumeAfterLastAttemptMs;
  tail.resumeAfterLastSuccessfulMs = aggregate.resumeAfterLastSuccessfulMs;
  tail.resumeAfterFirstIndexedMs = aggregate.resumeAfterFirstIndexedMs;
  tail.errorMessage = aggregate.errorMessage;
  tail.sweepSeeds = aggregate.sweepSeeds;

  QSet<QString> streamedStale;
  QSet<QString> streamedChanged;
  QSet<QString> streamedVerified;
  QSet<QString> streamedDeferred;
  QSet<QByteArray> streamedFindings;
  int streamedChangedCount = 0;
  int streamedUnresolvedCount = 0;
  int streamedRemovedCount = 0;
  for (const Cleanup& frame : streamed)
  {
    for (const QString& path : frame.stalePathKeys)
      streamedStale.insert(path);
    for (const QString& path : frame.changedPathKeys)
    {
      streamedChanged.insert(path);
      ++streamedChangedCount;
    }
    for (const QString& path : frame.verifiedPathKeys)
      streamedVerified.insert(path);
    for (const QString& path : frame.deferredPathKeys)
      streamedDeferred.insert(path);
    for (const auto& finding : frame.unresolvedFindings)
    {
      if (!finding.pathKey.isEmpty())
        streamedFindings.insert(finding.pathKey);
    }
    streamedUnresolvedCount += frame.unresolvedPaths;
    streamedRemovedCount += frame.stalePathKeys.size();
  }
  for (const QString& path : aggregate.stalePathKeys)
  {
    if (!streamedStale.contains(path))
      tail.stalePathKeys.push_back(path);
  }
  for (const QString& path : aggregate.changedPathKeys)
  {
    if (!streamedChanged.contains(path))
      tail.changedPathKeys.push_back(path);
  }
  for (const QString& path : aggregate.verifiedPathKeys)
  {
    if (!streamedVerified.contains(path))
      tail.verifiedPathKeys.push_back(path);
  }
  for (const auto& finding : aggregate.unresolvedFindings)
  {
    if (finding.pathKey.isEmpty() || !streamedFindings.contains(finding.pathKey))
      tail.unresolvedFindings.push_back(finding);
  }
  for (const QString& path : aggregate.deferredPathKeys)
  {
    if (!streamedDeferred.contains(path))
      tail.deferredPathKeys.push_back(path);
  }
  tail.changedPaths = qMax(0, aggregate.changedPaths - streamedChangedCount);
  tail.unresolvedPaths = qMax(0, aggregate.unresolvedPaths - streamedUnresolvedCount);
  tail.removedPaths = qMax(0, aggregate.removedPaths - streamedRemovedCount);

  // Streamed row frames deliberately carry no sweep seed, so their per-scope
  // progress is not persisted by applyCacheValidationResultToDatabase().  The
  // metadata tail owns every seed and must therefore publish the aggregate
  // cursor/counters exactly once.  Subtracting streamed progress here removed
  // the durable checked/removed counts even though the file deletion itself
  // committed successfully.
  tail.sweepProgress = aggregate.sweepProgress;
  return tail;
}

dedup::MaintenanceService::CleanupResult cleanupStaleCacheWithHelper(
  dedup::MaintenanceService::CleanupRequest request,
  dedup::MaintenanceService::CleanupResult result)
{
  using Service = dedup::MaintenanceService;
  using Cleanup = DatabaseManager::CacheCleanupResult;
  QStringList scopes = !request.configuredScopes.isEmpty() ? request.configuredScopes
                                                            : request.protectedScopes;
  scopes.erase(std::remove_if(scopes.begin(), scopes.end(), [](const QString& scope) {
                 return scope.trimmed().isEmpty();
               }), scopes.end());
  scopes.removeDuplicates();
  const auto cancellation = request.context.cancellationToken;
  const bool manualFull = request.verificationMode == Service::CacheVerificationMode::ManualFull;
  result.preserveUncertainRows = !manualFull;

  // Manual runs own their lane and tuple cursor durably.  Load that small
  // scope table once before helper admission so a continuation never falls
  // back to the canonical sweep cursor or restarts the untracked lane.
  QHash<QByteArray, DatabaseManager::CacheValidationRunScopeRecord> manualScopeState;
  QByteArray durableRoundRobinCursor;
  if (manualFull && request.verificationRunId > 0)
  {
    try
    {
      const auto persisted = request.writeCoordinator->execute(
        [runId = request.verificationRunId](QSqlDatabase& database) {
          QString error;
          const auto scopes = DatabaseManager::loadCacheValidationRunScopesFromDatabase(
            database, runId, &error);
          if (!error.isEmpty())
            throw std::runtime_error(error.toStdString());
          QByteArray currentScope;
          QSqlQuery cursor(database);
          if (!cursor.prepare(QStringLiteral(
                "SELECT current_scope_path_key FROM cache_validation_runs WHERE id=?")))
            throw std::runtime_error(cursor.lastError().text().toStdString());
          cursor.bindValue(0, runId);
          if (!cursor.exec())
            throw std::runtime_error(cursor.lastError().text().toStdString());
          if (cursor.next())
            currentScope = cursor.value(0).toByteArray();
          return std::make_pair(scopes, currentScope);
        });
      durableRoundRobinCursor = persisted.second;
      for (const auto& scope : persisted.first)
        manualScopeState.insert(scope.scopePathKey, scope);
      if (!manualScopeState.isEmpty())
      {
        scopes.clear();
        for (const auto& scope : persisted.first)
          scopes.push_back(scope.scopeLocator);
      }
    }
    catch (const std::exception& error)
    {
      result.error = makeError(
        dedup::OperationErrorCode::QueryFailed,
        result.operationId,
        QString::fromUtf8(error.what()),
        true);
      result.errorMessage = result.error->message;
      result.termination = Service::CacheVerificationTermination::Failed;
      return result;
    }
  }
  // Stable volume-lane ordering gives each physical volume an opportunity in
  // every manual slice, even when the durable run was created in scope order.
  if (manualFull && !manualScopeState.isEmpty())
  {
    // Interleave scopes from distinct physical volumes instead of grouping
    // all paths from one volume together.  Each scope still receives one
    // bounded quantum per round, but a volume with many configured children
    // cannot delay the first quantum from another volume.
    struct VolumeLane final
    {
      quint64 serial = 0;
      QStringList scopes;
    };
    QVector<VolumeLane> lanes;
    for (const QString& scope : std::as_const(scopes))
    {
      const auto key = dedup::binaryPathKeyForDatabase(QStringView(scope)).value_or(QByteArray{});
      const auto state = manualScopeState.constFind(key);
      const quint64 serial = state == manualScopeState.cend() ? 0 : state->rootVolumeSerial;
      auto lane = std::find_if(lanes.begin(), lanes.end(), [serial](const VolumeLane& candidate) {
        return candidate.serial == serial;
      });
      if (lane == lanes.end())
      {
        lanes.push_back(VolumeLane{serial, {scope}});
      }
      else
      {
        lane->scopes.push_back(scope);
      }
    }
    std::sort(lanes.begin(), lanes.end(), [](const VolumeLane& left, const VolumeLane& right) {
      return left.serial < right.serial;
    });
    for (auto& lane : lanes)
      std::sort(lane.scopes.begin(), lane.scopes.end(), [](const QString& left, const QString& right) {
        return left.compare(right, Qt::CaseInsensitive) < 0;
      });
    scopes.clear();
    qsizetype laneOffset = 0;
    while (true)
    {
      bool appended = false;
      for (const auto& lane : std::as_const(lanes))
      {
        if (laneOffset < lane.scopes.size())
        {
          scopes.push_back(lane.scopes.at(laneOffset));
          appended = true;
        }
      }
      if (!appended)
        break;
      ++laneOffset;
    }

    // The run record is the durable scheduler cursor.  Rotate the already
    // volume-interleaved order after the last scope that actually reached a
    // helper boundary.  Without this rotation every 2-second continuation
    // starts at the first volume/scope again; a large first lane can therefore
    // starve later volumes even though their own cursors are durable.
    if (!scopes.isEmpty())
    {
      auto cursorIt = scopes.cend();
      if (!durableRoundRobinCursor.isEmpty())
      {
        cursorIt = std::find_if(
          scopes.cbegin(), scopes.cend(), [&](const QString& candidate) {
            return dedup::binaryPathKeyForDatabase(QStringView(candidate)).value_or(QByteArray{})
                   == durableRoundRobinCursor;
          });
      }
      // Older controller callbacks may not carry the scheduler cursor yet.
      // Fall back to the durable per-scope last-attempt clock in that case;
      // choosing the least-recently attempted lane is still stable across
      // process restarts and prevents the first configured scope from being
      // selected on every continuation.
      if (cursorIt == scopes.cend())
      {
        qint64 oldestAttempt = std::numeric_limits<qint64>::max();
        cursorIt = scopes.cbegin();
        for (auto candidate = scopes.cbegin(); candidate != scopes.cend(); ++candidate)
        {
          const auto key = dedup::binaryPathKeyForDatabase(QStringView(*candidate))
                             .value_or(QByteArray{});
          const auto state = manualScopeState.constFind(key);
          const qint64 attempt = state == manualScopeState.cend() ? 0 : state->lastAttemptMs;
          if (attempt < oldestAttempt)
          {
            oldestAttempt = attempt;
            cursorIt = candidate;
          }
        }
        // The selected scope itself is the next admission point.  The normal
        // rotation below advances past the durable cursor, so move one step
        // back for this least-recently-attempted fallback.
        if (cursorIt != scopes.cbegin())
          --cursorIt;
        else
          cursorIt = scopes.end() - 1;
      }
      if (cursorIt != scopes.cend())
      {
        const qsizetype offset = std::distance(scopes.cbegin(), cursorIt) + 1;
        std::rotate(scopes.begin(), scopes.begin() + offset, scopes.end());
      }
    }
  }
  const int maximumRows = manualFull ? dedup::kDatabaseQueryHelperMaxCacheRows : 64;
  const qint64 maximumElapsed = manualFull ? qint64{2'000} : qint64{1'500};
  const int quantum = qBound(1, request.maxCheckedPaths > 0 ? request.maxCheckedPaths : 64,
                             maximumRows);
  const qint64 elapsedQuantum = qMax<qint64>(1, request.maxElapsedMs > 0
                                                  ? request.maxElapsedMs
                                                  : maximumElapsed);
  int remainingRows = quantum;
  QElapsedTimer sliceClock;
  sliceClock.start();
  QVector<Cleanup> streamedFrames;
  QVector<DatabaseManager::CacheValidationRunScopeRecord> scopeUpdates;
  struct ScopeCheckpointBoundary final
  {
    int frameStart = 0;
    int frameEnd = 0;
    DatabaseManager::CacheValidationRunScopeRecord before;
    DatabaseManager::CacheValidationRunScopeRecord after;
  };
  // Each helper invocation owns one scope quantum.  Retain the durable scope
  // snapshot produced at that boundary so a streamed row payload can commit
  // its exact cursor/counters atomically with the rows it represents.  The
  // final scopeUpdates vector is intentionally kept separately: it may contain
  // a lane transition (untracked -> timestamped) that must not be published when
  // an earlier payload is stopped by WAL/admission pressure.
  QVector<ScopeCheckpointBoundary> scopeCheckpointBoundaries;
  bool completedVerifierPage = false;

  // Manual verification is foreground work, but its writer still has to
  // preserve the same database-volume reserve as a scan.  Use a conservative
  // bounded estimate for the next publication so a successful helper page
  // can never strand the database below the 5 GiB recovery margin.  The
  // estimate is intentionally independent of filesystem file sizes: these
  // operations only update indexed metadata and validation state.
  const auto estimatedPublicationGrowth = [](const qint64 rows) {
    constexpr qint64 kBytesPerRow = 16LL * 1024LL;
    constexpr qint64 kMinimumGrowth = 32LL * 1024LL * 1024LL;
    const qint64 nonNegativeRows = qMax<qint64>(0, rows);
    const qint64 rowGrowth = nonNegativeRows > std::numeric_limits<qint64>::max() / kBytesPerRow
                               ? std::numeric_limits<qint64>::max()
                               : nonNegativeRows * kBytesPerRow;
    return qMax(kMinimumGrowth, rowGrowth);
  };
  if (manualFull)
  {
    QString reserveError;
    qint64 requiredFree = 0;
    if (!dedup::DurableScanState::maintainStorageReserve(
          request.databasePath,
          estimatedPublicationGrowth(qMax(256, quantum)),
          &requiredFree,
          &reserveError))
    {
      result.partialCoverageBlocked = true;
      result.resourceWaitReason = reserveError.isEmpty()
                                    ? QStringLiteral(
                                        "The database volume cannot retain the required 5 GiB reserve.")
                                    : reserveError;
      result.errorMessage = result.resourceWaitReason;
      result.moreRemaining = false;
      result.termination = Service::CacheVerificationTermination::PartialCoverageBlocked;
      return result;
    }
  }

  QHash<QByteArray, int> progressByScope;
  auto merge = [&result, &progressByScope](Cleanup partial) {
    result.checkedPaths += partial.checkedPaths;
    result.removedPaths += partial.removedPaths;
    result.changedPaths += partial.changedPaths;
    result.unresolvedPaths += partial.unresolvedPaths;
    result.moreRemaining = result.moreRemaining || partial.moreRemaining;
    result.cancelled = result.cancelled || partial.cancelled;
    result.stalePathKeys += partial.stalePathKeys;
    result.changedPathKeys += partial.changedPathKeys;
    result.verifiedPathKeys += partial.verifiedPathKeys;
    result.deferredPathKeys += partial.deferredPathKeys;
    if (!partial.deferredReason.isEmpty())
      result.deferredReason = partial.deferredReason;
    result.preserveUncertainRows = result.preserveUncertainRows || partial.preserveUncertainRows;
    result.affectedPathKeys += partial.affectedPathKeys;
    result.affectedDuplicateGroupKeys += partial.affectedDuplicateGroupKeys;
    result.malformedRowsRemoved += partial.malformedRowsRemoved;
    result.duplicateGroupCountDelta += partial.duplicateGroupCountDelta;
    result.affectedDuplicateGroups += partial.affectedDuplicateGroups;
    result.unresolvedFindings += partial.unresolvedFindings;
    result.sweepSeeds += partial.sweepSeeds;
    if (!partial.resumeAfterPathKeyBlob.isEmpty() || partial.resumeAfterRowId > 0)
    {
      // The durable per-scope cursors in sweepProgress remain authoritative.
      // Keep the aggregate cursor moving as well so live status and
      // aggregate-only callers never report an empty cursor after real work.
      result.resumeAfterPathKey = partial.resumeAfterPathKey;
      result.resumeAfterPathKeyBlob = partial.resumeAfterPathKeyBlob;
      result.resumeAfterRowId = partial.resumeAfterRowId;
      result.resumeAfterLastAttemptMs = partial.resumeAfterLastAttemptMs;
      result.resumeAfterLastSuccessfulMs = partial.resumeAfterLastSuccessfulMs;
      result.resumeAfterFirstIndexedMs = partial.resumeAfterFirstIndexedMs;
    }
    for (const auto& item : partial.sweepProgress)
    {
      const int existing = progressByScope.value(item.scopePathKey, -1);
      if (existing < 0)
      {
        progressByScope.insert(item.scopePathKey, result.sweepProgress.size());
        result.sweepProgress.push_back(item);
      }
      else
      {
        result.sweepProgress[existing] = item;
      }
    }
  };

  int scopeIndex = 0;
  while (scopeIndex < scopes.size())
  {
    const QString scope = scopes.at(scopeIndex++);
    if (request.context.cancellationRequested())
    {
      result.cancelled = true;
      break;
    }
    if (manualFull && result.checkedPaths > 0 && request.maxElapsedMs > 0
        && sliceClock.elapsed() >= request.maxElapsedMs)
    {
      result.moreRemaining = true;
      break;
    }
    const QByteArray scopeKey =
      dedup::binaryPathKeyForDatabase(QStringView(scope)).value_or(QByteArray{});
    if (scopeKey.isEmpty())
      continue;
    // Manual run scopes are durable work items.  Once a scope has completed
    // (with or without issues), do not reopen it on every continuation slice.
    // Repeating a completed scope was both wasteful and, for an unavailable
    // root, an immediate retry loop that prevented healthy lanes from making
    // forward progress.  A new full run gets a new run id and therefore
    // starts those scopes afresh.
    if (manualFull)
    {
      auto durableIt = manualScopeState.find(scopeKey);
      if (durableIt != manualScopeState.end() && durableIt->remainingCount == 0
          && durableIt->state != DatabaseManager::CacheValidationRunState::Completed
          && durableIt->state
               != DatabaseManager::CacheValidationRunState::CompletedWithIssues
          && durableIt->state != DatabaseManager::CacheValidationRunState::Superseded)
      {
        // The reservation target is the immutable work envelope for this
        // ManualFull run.  A paused or interrupted scope can be left with a
        // zero remainder and a non-terminal state.  Reopening
        // that scope admits rows outside the saved target (or another
        // ordering lane) and makes checked_count exceed the run total.
        // Normalize the durable boundary without invoking the helper; a new
        // full pass gets a new run id and a fresh target snapshot.
        durableIt->state = durableIt->unresolvedCount > 0
                             ? DatabaseManager::CacheValidationRunState::CompletedWithIssues
                             : DatabaseManager::CacheValidationRunState::Completed;
        durableIt->completedMs = QDateTime::currentDateTimeUtc().toMSecsSinceEpoch();
        durableIt->cursorPathKey.clear();
        durableIt->cursorRowId = 0;
        durableIt->cursorLastAttemptMs = 0;
        durableIt->cursorLastSuccessfulMs = 0;
        durableIt->cursorFirstIndexedMs = 0;
        if (durableIt->unresolvedCount == 0)
          durableIt->lastError.clear();
        scopeUpdates.push_back(*durableIt);
        continue;
      }
      if (durableIt != manualScopeState.end()
          && (durableIt->state == DatabaseManager::CacheValidationRunState::Completed
              || durableIt->state
                   == DatabaseManager::CacheValidationRunState::CompletedWithIssues
              || durableIt->state == DatabaseManager::CacheValidationRunState::Superseded))
      {
        continue;
      }
    }
    if (request.progressCallback)
    {
      request.progressCallback(Service::ProgressUpdate{
        Service::ProgressPhase::AuthorizingScope,
        scope,
        scope,
        QStringLiteral("Authorizing the scope in the disposable verifier helper."),
        result.checkedPaths,
        result.removedPaths});
    }

    dedup::DatabaseQueryHelperRequest helperRequest;
    helperRequest.operation = dedup::DatabaseQueryHelperOperation::VerifyCachePage;
    helperRequest.preserveUncertainRows = !manualFull;
    helperRequest.databasePath = request.databasePath;
    helperRequest.operationId = QStringLiteral("%1-%2")
                                  .arg(result.operationId,
                                       QUuid::createUuid().toString(QUuid::Id128));
    helperRequest.dataEpoch = request.context.dataEpoch;
    helperRequest.cacheScope = scope;
    helperRequest.cacheScopePathKey = scopeKey;
    // Skipped folders go here, not into helperRequest.excludedScopes: a key
    // range is exact-case, would leave the cached row in place, and would hide
    // the row from a manual run whose target count still includes it.
    // shortcut: more than 512 skipped folders make the request fail to encode and the location is reported unavailable, split the list when profiles get that large.
    helperRequest.lexicalExcludedScopes = request.lexicalExcludedScopes;
    const auto scopeStateIt = manualScopeState.constFind(scopeKey);
    const bool hasDurableScopeState = scopeStateIt != manualScopeState.cend();
    const std::optional<DatabaseManager::CacheValidationRunScopeRecord> scopeBefore =
      hasDurableScopeState
        ? std::optional<DatabaseManager::CacheValidationRunScopeRecord>(*scopeStateIt)
        : std::nullopt;
    helperRequest.cacheCursorPathKey = hasDurableScopeState
      ? scopeStateIt->cursorPathKey
      : dedup::binaryPathKeyForDatabase(QStringView(request.resumeAfterPathKey))
          .value_or(QByteArray{});
    helperRequest.cacheCursorRowId = hasDurableScopeState
      ? scopeStateIt->cursorRowId
      : 0;
    helperRequest.cacheCursorLastAttemptMs = hasDurableScopeState
      ? scopeStateIt->cursorLastAttemptMs
      : request.resumeAfterLastAttemptMs;
    helperRequest.cacheCursorLastSuccessfulMs = hasDurableScopeState
      ? scopeStateIt->cursorLastSuccessfulMs
      : request.resumeAfterLastSuccessfulMs;
    helperRequest.cacheCursorFirstIndexedMs = hasDurableScopeState
      ? scopeStateIt->cursorFirstIndexedMs
      : request.resumeAfterFirstIndexedMs;
    helperRequest.cacheOrderingLane = (hasDurableScopeState
      ? scopeStateIt->orderingLane : request.orderingLane)
      == DatabaseManager::CacheValidationOrderingLane::Timestamped
        ? dedup::DatabaseQueryHelperCacheOrderingLane::Timestamped
        : dedup::DatabaseQueryHelperCacheOrderingLane::Untracked;
    helperRequest.cacheTimestampLane = (hasDurableScopeState
      ? scopeStateIt->timestampLane : request.timestampLane)
      == DatabaseManager::CacheValidationTimestampLane::SuccessfullyVerified
        ? dedup::DatabaseQueryHelperCacheTimestampLane::SuccessfullyVerified
        : dedup::DatabaseQueryHelperCacheTimestampLane::NeverSuccessfullyVerified;
    // A broad configured root may contain another configured root. Let the
    // most-specific lane own those rows so a cache entry is never probed
    // twice in one pass.
    for (const QString& candidate : std::as_const(scopes))
    {
      if (candidate.compare(scope, Qt::CaseInsensitive) != 0
          && dedup::pathContains(scope, candidate))
      {
        helperRequest.excludedScopes.push_back(candidate);
      }
    }
    // A manual slice is deliberately fair: one 64-row quantum per scope
    // before the next coordinator continuation.  The larger 4,096 budget is
    // the operation envelope, not a license for the first volume to drain it.
    const int scopeRows = manualFull
      ? qMax(1, qMin(64, remainingRows))
      : qMin(quantum, remainingRows);
    helperRequest.cacheMaxRows = scopeRows;
    const qint64 remainingElapsed = manualFull && request.maxElapsedMs > 0
      ? qMax<qint64>(1, request.maxElapsedMs - sliceClock.elapsed())
      : elapsedQuantum;
    helperRequest.cacheMaxElapsedMs = remainingElapsed;
    helperRequest.cacheVerificationMode = manualFull
      ? dedup::DatabaseQueryHelperCacheVerificationMode::ManualFull
      : dedup::DatabaseQueryHelperCacheVerificationMode::AutomaticSlice;
    helperRequest.cacheVerificationOrder = request.verificationOrder
      == Service::CacheVerificationOrder::OldestFirst
        ? dedup::DatabaseQueryHelperCacheVerificationOrder::OldestFirst
        : dedup::DatabaseQueryHelperCacheVerificationOrder::Canonical;
    helperRequest.cacheRunId = request.verificationRunId;
    helperRequest.cacheTargetGeneration = request.targetScanGeneration;
    helperRequest.cachePreferOldest = request.prioritizeOldest;

    QString currentPath;
    QByteArray currentPathKey;
    qint64 currentRowId = 0;
    qint64 currentLastAttemptMs = 0;
    qint64 currentLastSuccessfulMs = 0;
    qint64 currentFirstIndexedMs = 0;
    std::optional<DatabaseReadLease> readLease;
    if (request.readCoordinator)
    {
      const std::weak_ptr<std::atomic_bool> weakCancellation = cancellation;
      readLease = request.readCoordinator->tryAcquire(
        DatabaseReadKind::Other,
        helperRequest.operationId,
        static_cast<qint64>(request.context.dataEpoch),
        [weakCancellation]() {
          if (const auto token = weakCancellation.lock())
            token->store(true, std::memory_order_release);
        });
      if (!readLease)
      {
        result.readerAdmissionDeferred = true;
        result.moreRemaining = true;
        if (request.progressCallback)
        {
          request.progressCallback(Service::ProgressUpdate{
            Service::ProgressPhase::OpeningDatabase,
            scope,
            {},
            QStringLiteral("Waiting for the database reader barrier to reopen."),
            result.checkedPaths,
            result.removedPaths});
        }
        break;
      }
    }

    dedup::DatabaseQueryHelperClient::Options helperOptions;
    helperOptions.wallTimeoutMs = qBound<qint64>(
      1000, request.queryHelperWallTimeoutMs, dedup::kDatabaseQueryHelperWallTimeoutMs);
    dedup::DatabaseQueryHelperClient client(helperOptions);
    const auto helper = client.run(
      helperRequest,
      cancellation.get(),
      [&](const dedup::DatabaseQueryHelperEvent& event) {
        if (!event.cachePath.isEmpty())
        {
          currentPath = event.cachePath;
          currentPathKey = event.cachePathKey;
          currentRowId = event.cacheRowId;
          currentLastAttemptMs = event.cacheLastAttemptMs;
          currentLastSuccessfulMs = event.cacheLastSuccessfulMs;
          currentFirstIndexedMs = event.cacheFirstIndexedMs;
        }
        if (request.progressCallback)
        {
          request.progressCallback(Service::ProgressUpdate{
            event.cachePath.isEmpty() ? Service::ProgressPhase::OpeningDatabase
                                      : Service::ProgressPhase::WaitingForFilesystem,
            scope,
            event.cachePath,
            event.stage,
            result.checkedPaths,
            result.removedPaths,
            currentPathKey,
            currentRowId});
        }
      },
      [&readLease](const qint64 processId) {
        if (readLease)
          static_cast<void>(readLease->updateProcessIdentity(processId));
      });
    readLease.reset();
    // Keep the immutable Data-frame boundaries until the bounded writer
    // publication below.  This is intentionally done for both successful and
    // cancelled helpers so a cooperative timeout cannot discard completed
    // proofs.
    const int frameStart = streamedFrames.size();
    streamedFrames += helper.cacheCleanupChunks;
    Cleanup scopeOutcome = helper.cacheCleanup;
    bool stopAfterScope = false;

    if (helper.success)
    {
      // A cancellation can arrive after the helper has emitted its terminal
      // result but before the coordinator reaches the durable scope
      // checkpoint.  Never let that terminal `moreRemaining=false` transition
      // a partially published lane to Completed: the next slice must resume
      // from the streamed cursor and finish the lane explicitly.
      if (request.context.cancellationRequested())
      {
        scopeOutcome.moreRemaining = true;
        for (auto& progress : scopeOutcome.sweepProgress)
        {
          progress.moreRemaining = true;
          progress.completed = false;
        }
      }
      const bool unavailableRoot = std::any_of(
        scopeOutcome.sweepSeeds.cbegin(), scopeOutcome.sweepSeeds.cend(),
        [](const auto& seed) { return !seed.authorized; });
      if (!manualFull && unavailableRoot && scopeOutcome.checkedPaths == 0)
      {
        // The helper completed its protocol successfully, but the scope itself
        // was unavailable.  Persist that fact without immediately reopening
        // the same offline root in an endless automatic-slice loop.
        scopeOutcome.moreRemaining = false;
        for (auto& progress : scopeOutcome.sweepProgress)
        {
          progress.moreRemaining = false;
        }
      }
      // A successful empty page is still forward progress: the verifier
      // reached the indexed cache query and proved that this scope has no
      // eligible well-formed rows at its current cursor.  Allow the separate
      // bounded malformed-row maintenance quantum to run after that proof.
      completedVerifierPage = completedVerifierPage || !unavailableRoot;
      merge(scopeOutcome);
      if (manualFull)
      {
        remainingRows -= scopeOutcome.checkedPaths;
        if (remainingRows <= 0)
          result.moreRemaining = true;
      }
    }
    else if (helper.cancelled || request.context.cancellationRequested())
    {
      // Data frames are streamed as each row completes. Preserve them even
      // when cancellation kills the helper while the next native open is in
      // progress; the caller will atomically publish this bounded prefix and
      // resume from its durable cursor later.
      scopeOutcome.moreRemaining = true;
      for (auto& progress : scopeOutcome.sweepProgress)
      {
        progress.moreRemaining = true;
        progress.completed = false;
      }
      merge(scopeOutcome);
      result.cancelled = true;
      // Finish the durable per-scope checkpoint below before leaving.  The
      // writer commits the streamed prefix and this cursor/state together.
      stopAfterScope = true;
    }
    else if (!currentPath.isEmpty() && !currentPathKey.isEmpty() && currentRowId > 0)
    {
      // The helper stopped while the current native open was outstanding.
      // Earlier Data frames remain publishable; this one path becomes a
      // durable unresolved outcome so the next quantum advances past it.
      Cleanup unavailable;
      unavailable.preserveUncertainRows = !manualFull;
      unavailable.moreRemaining = true;
      unavailable.errorMessage = helper.errorMessage;
      unavailable.checkedPaths = 1;
      unavailable.unresolvedPaths = manualFull ? 1 : 0;
      unavailable.resumeAfterPathKey = currentPath;
      unavailable.resumeAfterPathKeyBlob = currentPathKey;
      unavailable.resumeAfterRowId = currentRowId;
      unavailable.resumeAfterLastAttemptMs = currentLastAttemptMs;
      unavailable.resumeAfterLastSuccessfulMs = currentLastSuccessfulMs;
      unavailable.resumeAfterFirstIndexedMs = currentFirstIndexedMs;
      if (manualFull)
      {
        unavailable.unresolvedFindings.push_back({
          currentPathKey,
          currentPath,
          scopeKey,
          scope,
          Cleanup::FindingReason::Unavailable,
          QStringLiteral("The verifier helper stopped while opening this path; the row was retained as unresolved and the cursor advanced.")});
      }
      else
      {
        unavailable.deferredPathKeys.push_back(currentPath);
        unavailable.deferredReason = QStringLiteral(
          "The verifier helper stopped while opening this path; the cached row was retained for recheck.");
      }
      unavailable.sweepProgress.push_back({
        scopeKey,
        scope,
        currentPathKey,
        currentRowId,
        1,
        0,
        0,
        manualFull ? 1 : 0,
        false,
        true,
        unavailable.errorMessage});
      // The timed-out native open is a completed, cursor-advancing outcome in
      // its own right.  Treat it as a streamed row so its run-scope checkpoint
      // is committed in the same bounded transaction as the retained finding
      // instead of leaving the row payload ahead of the durable cursor.
      unavailable.validationRunId = scopeOutcome.validationRunId > 0
                                     ? scopeOutcome.validationRunId
                                     : request.verificationRunId;
      unavailable.targetGeneration = scopeOutcome.targetGeneration > 0
                                      ? scopeOutcome.targetGeneration
                                      : request.targetScanGeneration;
      streamedFrames.push_back(unavailable);
      appendPublicationChunk(scopeOutcome, unavailable);
      scopeOutcome.moreRemaining = true;
      merge(std::move(unavailable));
    }
    else
    {
      Cleanup unavailable;
      unavailable.preserveUncertainRows = !manualFull;
      // A helper crash, protocol failure, or pre-path timeout did not prove
      // any cache row stale. Retain every row and record the scope as
      // unavailable, but do not turn an automatic idle slice into an
      // immediate retry loop. Manual runs settle this scope as
      // CompletedWithIssues below and a later full run can retry it.
      unavailable.moreRemaining = false;
      unavailable.sweepSeeds.push_back({
        scopeKey,
        scope,
        0,
        {},
        false,
        helper.errorMessage.isEmpty()
          ? QStringLiteral("The disposable verifier helper could not authorize this scope.")
          : helper.errorMessage});
      if (!manualFull)
        unavailable.deferredReason = unavailable.sweepSeeds.constFirst().lastError;
      appendPublicationChunk(scopeOutcome, unavailable);
      merge(std::move(unavailable));
    }

    bool scopeUnavailable = false;
    if (!helper.success && !helper.cancelled && !request.context.cancellationRequested()
        && currentPath.isEmpty())
      scopeUnavailable = true;
    if (manualFull && hasDurableScopeState)
    {
      auto& durable = manualScopeState[scopeKey];
      const Cleanup& observed = scopeOutcome;
      durable.checkedCount += observed.checkedPaths;
      durable.removedCount += observed.removedPaths;
      durable.changedCount += observed.changedPaths;
      durable.unresolvedCount += observed.unresolvedPaths;
      if (durable.remainingCount >= 0)
      {
        durable.remainingCount = qMax<qint64>(
          0, durable.remainingCount - qMax<qint64>(0, observed.checkedPaths));
      }
      durable.lastAttemptMs = QDateTime::currentDateTimeUtc().toMSecsSinceEpoch();
      if (!observed.resumeAfterPathKeyBlob.isEmpty() || observed.resumeAfterRowId > 0)
      {
        durable.cursorPathKey = observed.resumeAfterPathKeyBlob;
        durable.cursorRowId = observed.resumeAfterRowId;
        durable.cursorLastAttemptMs = observed.resumeAfterLastAttemptMs;
        durable.cursorLastSuccessfulMs = observed.resumeAfterLastSuccessfulMs;
        durable.cursorFirstIndexedMs = observed.resumeAfterFirstIndexedMs;
      }
      const bool unavailableScope = std::any_of(
        observed.sweepSeeds.cbegin(), observed.sweepSeeds.cend(),
        [](const auto& seed) { return !seed.authorized; });
      const auto authorizedSeed = std::find_if(
        observed.sweepSeeds.cbegin(), observed.sweepSeeds.cend(), [](const auto& seed) {
          return seed.authorized && seed.rootVolumeSerial != 0;
        });
      if (authorizedSeed != observed.sweepSeeds.cend())
      {
        durable.rootVolumeSerial = authorizedSeed->rootVolumeSerial;
        durable.rootFileId = authorizedSeed->rootFileId;
      }
      if (unavailableScope || scopeUnavailable)
      {
        // An unavailable root is attempted once in this full run.  It is
        // retained as a run issue and retried by the next explicit full run,
        // rather than causing an immediate endless continuation loop.
        durable.state = DatabaseManager::CacheValidationRunState::CompletedWithIssues;
        durable.lastError = unavailableScope && !observed.sweepSeeds.isEmpty()
                              ? observed.sweepSeeds.first().lastError
                              : helper.errorMessage;
        if (durable.lastError.isEmpty())
          durable.lastError = QStringLiteral(
            "The verifier helper could not complete this scope; it will be retried by the next full run.");
        durable.completedMs = durable.lastAttemptMs;
        // The unavailable rows remain cached and non-actionable.  Preserve
        // their positive remainder for the run-local UI and the next full
        // run; they were not verified successfully.
      }
      else if (durable.remainingCount == 0)
      {
        // Remaining work, rather than a cancellation/continuation hint, is
        // authoritative.  A cancelled helper deliberately reports
        // moreRemaining=true so its committed prefix can resume, but once
        // that prefix exhausts the immutable target there is no successor
        // lane to admit.
        durable.state = durable.unresolvedCount > 0
                          ? DatabaseManager::CacheValidationRunState::CompletedWithIssues
                          : DatabaseManager::CacheValidationRunState::Completed;
        durable.completedMs = durable.lastAttemptMs;
        durable.cursorPathKey.clear();
        durable.cursorRowId = 0;
        durable.cursorLastAttemptMs = 0;
        durable.cursorLastSuccessfulMs = 0;
        durable.cursorFirstIndexedMs = 0;
        if (durable.unresolvedCount == 0)
          durable.lastError.clear();
      }
      else if (observed.moreRemaining)
      {
        durable.state = DatabaseManager::CacheValidationRunState::Running;
        if (helper.success && observed.unresolvedPaths == 0)
          durable.lastError.clear();
      }
      else if (request.verificationOrder == Service::CacheVerificationOrder::OldestFirst
               && durable.orderingLane
                    == DatabaseManager::CacheValidationOrderingLane::Untracked)
      {
        durable.orderingLane = DatabaseManager::CacheValidationOrderingLane::Timestamped;
        durable.timestampLane = DatabaseManager::CacheValidationTimestampLane::NeverSuccessfullyVerified;
        durable.cursorPathKey.clear();
        durable.cursorRowId = 0;
        durable.cursorLastAttemptMs = 0;
        durable.cursorLastSuccessfulMs = 0;
        durable.cursorFirstIndexedMs = 0;
        durable.state = DatabaseManager::CacheValidationRunState::Running;
        durable.lastError.clear();
        result.moreRemaining = true;
      }
      else if (request.verificationOrder == Service::CacheVerificationOrder::OldestFirst
               && durable.orderingLane
                    == DatabaseManager::CacheValidationOrderingLane::Timestamped
               && durable.timestampLane
                    == DatabaseManager::CacheValidationTimestampLane::NeverSuccessfullyVerified)
      {
        durable.timestampLane = DatabaseManager::CacheValidationTimestampLane::SuccessfullyVerified;
        durable.cursorPathKey.clear();
        durable.cursorRowId = 0;
        durable.cursorLastAttemptMs = 0;
        durable.cursorLastSuccessfulMs = 0;
        durable.cursorFirstIndexedMs = 0;
        durable.state = DatabaseManager::CacheValidationRunState::Running;
        durable.lastError.clear();
        result.moreRemaining = true;
      }
      else
      {
        durable.state = DatabaseManager::CacheValidationRunState::Completed;
        durable.completedMs = durable.lastAttemptMs;
        durable.remainingCount = 0;
        durable.cursorPathKey.clear();
        durable.cursorRowId = 0;
        durable.cursorLastAttemptMs = 0;
        durable.cursorLastSuccessfulMs = 0;
        durable.cursorFirstIndexedMs = 0;
        if (durable.unresolvedCount == 0)
          durable.lastError.clear();
      }
      scopeUpdates.push_back(durable);
      if (streamedFrames.size() > frameStart)
      {
        scopeCheckpointBoundaries.push_back(
          ScopeCheckpointBoundary{frameStart,
                                  static_cast<int>(streamedFrames.size()),
                                  scopeBefore.value_or(durable),
                                  durable});
      }
    }

    if (stopAfterScope)
      break;

    if (manualFull && remainingRows <= 0)
    {
      result.moreRemaining = true;
      break;
    }

    if (request.progressCallback)
    {
      request.progressCallback(Service::ProgressUpdate{
        Service::ProgressPhase::CheckingFiles,
        scope,
        {},
        {},
        result.checkedPaths,
        result.removedPaths,
        result.resumeAfterPathKeyBlob,
        result.resumeAfterRowId});
    }

    // A ManualFull invocation is a foreground slice, not merely one page
    // from each scope.  Continue with another fair round while the bounded
    // row/time envelope permits it.  Durable scope state is the authority for
    // deciding whether another round exists; completed and unavailable lanes
    // are skipped at the top of the loop and cannot starve healthy volumes.
    if (manualFull && scopeIndex >= scopes.size() && remainingRows > 0
        && !request.context.cancellationRequested()
        && (request.maxElapsedMs <= 0 || sliceClock.elapsed() < request.maxElapsedMs))
    {
      const bool pendingScope = std::any_of(
        manualScopeState.cbegin(), manualScopeState.cend(), [](const auto& state) {
          return state.remainingCount != 0
                 && state.state != DatabaseManager::CacheValidationRunState::Completed
                 && state.state != DatabaseManager::CacheValidationRunState::CompletedWithIssues
                 && state.state != DatabaseManager::CacheValidationRunState::Superseded;
        });
      if (pendingScope)
      {
        result.moreRemaining = true;
        scopeIndex = 0;
      }
      else
      {
        result.moreRemaining = false;
      }
    }
  }

  // A helper may have already streamed a bounded prefix when cancellation was
  // requested. Publish that prefix with a non-cancellable writer token; the
  // cancellation applies to admission of the next slice, not to an already
  // complete atomic database batch. With no streamed rows we can return
  // immediately as before.
  // Cancellation can arrive in the small gap between the last helper frame
  // and writer admission. Treat that boundary like an acknowledged cancel so
  // streamed proofs are still committed instead of being discarded by the
  // writer token before the caller resumes the run.
  if (request.context.cancellationRequested())
    result.cancelled = true;
  const bool publishAfterCancellation =
    result.cancelled && (result.checkedPaths > 0 || !scopeUpdates.isEmpty());
  if (result.cancelled && !publishAfterCancellation)
  {
    failCleanup(result, dedup::OperationErrorCode::Cancelled,
                QStringLiteral("Cache cleanup was cancelled."), true);
    return result;
  }
  if (request.progressCallback)
  {
    request.progressCallback(Service::ProgressUpdate{
      Service::ProgressPhase::SavingResults,
      {},
      {},
      QStringLiteral("Saving completed cache-verification quanta."),
      result.checkedPaths,
      result.removedPaths});
  }

  // Data frames are immutable row proofs.  Publish at most 256 checked rows
  // per SQLite transaction, then apply a small metadata tail for cursors,
  // seeds, and a possible timed-out row.  This keeps WAL growth and rollback
  // work bounded even when ManualFull returns a 4,096-row helper slice.
  struct PublicationPayload final
  {
    Cleanup cleanup;
    std::optional<DatabaseManager::CacheValidationRunScopeRecord> scopeCheckpoint;
  };
  QVector<PublicationPayload> publicationPayloads;
  Cleanup publicationBatch;
  int publicationBatchRows = 0;
  QByteArray publicationBatchScopeKey;
  int publicationBatchLastFrame = -1;
  int publishedRows = 0;
  const auto checkpointForFrame = [&](const int frameIndex)
    -> std::optional<DatabaseManager::CacheValidationRunScopeRecord> {
    for (const auto& boundary : std::as_const(scopeCheckpointBoundaries))
    {
      if (frameIndex >= boundary.frameStart && frameIndex < boundary.frameEnd)
      {
        // A helper normally emits one row per frame, but keep the checkpoint
        // exact even if a future helper page emits more than one 256-row
        // publication batch.  Only the final frame of a helper quantum may
        // carry a lane transition/completed state; earlier frames advance a
        // copy of the pre-quantum record by their own progress and cursor.
        if (frameIndex == boundary.frameEnd - 1)
          return boundary.after;
        auto checkpoint = boundary.before;
        for (int index = boundary.frameStart; index <= frameIndex; ++index)
        {
          if (index < 0 || index >= streamedFrames.size())
            continue;
          const Cleanup& frame = streamedFrames.at(index);
          if (!frame.sweepProgress.isEmpty())
          {
            const auto& progress = frame.sweepProgress.constFirst();
            checkpoint.checkedCount += progress.checkedPaths;
            checkpoint.removedCount += progress.removedPaths;
            checkpoint.changedCount += progress.changedPaths;
            checkpoint.unresolvedCount += progress.unresolvedPaths;
            if (checkpoint.remainingCount >= 0)
            {
              checkpoint.remainingCount = qMax<qint64>(
                0, checkpoint.remainingCount - qMax<qint64>(0, progress.checkedPaths));
            }
            if (!progress.cursorPathKey.isEmpty() || progress.cursorRowId > 0)
            {
              checkpoint.cursorPathKey = progress.cursorPathKey;
              checkpoint.cursorRowId = progress.cursorRowId;
              checkpoint.lastAttemptMs = QDateTime::currentDateTimeUtc().toMSecsSinceEpoch();
              checkpoint.cursorLastAttemptMs = frame.resumeAfterLastAttemptMs;
              checkpoint.cursorLastSuccessfulMs = frame.resumeAfterLastSuccessfulMs;
              checkpoint.cursorFirstIndexedMs = frame.resumeAfterFirstIndexedMs;
            }
          }
        }
        checkpoint.state = DatabaseManager::CacheValidationRunState::Running;
        checkpoint.completedMs = 0;
        return checkpoint;
      }
    }
    return std::nullopt;
  };
  const auto scopeKeyForFrame = [&](const Cleanup& frame, const int frameIndex) {
    if (!frame.sweepProgress.isEmpty())
      return frame.sweepProgress.constFirst().scopePathKey;
    if (!frame.sweepSeeds.isEmpty())
      return frame.sweepSeeds.constFirst().scopePathKey;
    if (!frame.unresolvedFindings.isEmpty())
      return frame.unresolvedFindings.constFirst().scopePathKey;
    if (const auto checkpoint = checkpointForFrame(frameIndex))
      return checkpoint->scopePathKey;
    return QByteArray{};
  };
  const auto checkpointForAggregate = [&](const Cleanup& aggregate)
    -> std::optional<DatabaseManager::CacheValidationRunScopeRecord> {
    if (!manualFull || scopeUpdates.isEmpty())
      return std::nullopt;
    QSet<QByteArray> scopeKeys;
    for (const auto& progress : aggregate.sweepProgress)
    {
      if (!progress.scopePathKey.isEmpty())
        scopeKeys.insert(progress.scopePathKey);
    }
    for (const auto& seed : aggregate.sweepSeeds)
    {
      if (!seed.scopePathKey.isEmpty())
        scopeKeys.insert(seed.scopePathKey);
    }
    if (scopeKeys.isEmpty() && scopeUpdates.size() == 1)
      scopeKeys.insert(scopeUpdates.constFirst().scopePathKey);
    if (scopeKeys.size() != 1)
      return std::nullopt;
    for (auto it = scopeUpdates.crbegin(); it != scopeUpdates.crend(); ++it)
    {
      if (it->scopePathKey == *scopeKeys.cbegin())
        return *it;
    }
    return std::nullopt;
  };
  const auto flushPublicationBatch = [&]() {
    if (publicationBatchRows <= 0)
      return;
    PublicationPayload payload;
    payload.cleanup = std::move(publicationBatch);
    if (publicationBatchLastFrame >= 0)
      payload.scopeCheckpoint = checkpointForFrame(publicationBatchLastFrame);
    publicationPayloads.push_back(std::move(payload));
    publicationBatch = Cleanup{};
    publicationBatchRows = 0;
    publicationBatchScopeKey.clear();
    publicationBatchLastFrame = -1;
  };
  for (int frameIndex = 0; frameIndex < streamedFrames.size(); ++frameIndex)
  {
    const Cleanup& frame = streamedFrames.at(frameIndex);
    if (frame.checkedPaths <= 0)
      continue;  // authorization seed frames are carried by the tail
    Cleanup rowFrame = frame;
    rowFrame.sweepSeeds.clear();
    rowFrame.moreRemaining = false;
    rowFrame.cancelled = false;
    rowFrame.errorMessage.clear();
    const QByteArray frameScopeKey = scopeKeyForFrame(rowFrame, frameIndex);
    // Manual helper quanta are currently <=64 rows, but retaining the
    // one-scope boundary here also protects the invariant if the helper page
    // size grows later.  A run-scope cursor must never be paired with rows
    // from another scope in one atomic checkpoint.
    if (publicationBatchRows > 0
        && (publicationBatchScopeKey != frameScopeKey
            || publicationBatchRows + frame.checkedPaths > 256))
    {
      flushPublicationBatch();
    }
    if (publicationBatchRows == 0)
      publicationBatchScopeKey = frameScopeKey;
    appendPublicationChunk(publicationBatch, rowFrame);
    publicationBatchRows += frame.checkedPaths;
    publicationBatchLastFrame = frameIndex;
    publishedRows += frame.checkedPaths;
  }
  flushPublicationBatch();
  if (streamedFrames.isEmpty() && result.checkedPaths > 0)
  {
    // A helper result without streamed chunks is published as one payload;
    // it is still bounded by the request's manual slice limit.
    publicationPayloads.push_back(
      PublicationPayload{static_cast<const Cleanup&>(result), checkpointForAggregate(result)});
    publishedRows = result.checkedPaths;
  }
  Cleanup publicationTail = makePublicationTail(
    static_cast<const Cleanup&>(result), streamedFrames, publishedRows);
  if (publicationTail.checkedPaths > 0 || !publicationTail.stalePathKeys.isEmpty()
      || !publicationTail.changedPathKeys.isEmpty()
      || !publicationTail.verifiedPathKeys.isEmpty()
      || !publicationTail.deferredPathKeys.isEmpty()
      || !publicationTail.unresolvedFindings.isEmpty()
      || !publicationTail.sweepSeeds.isEmpty() || !publicationTail.sweepProgress.isEmpty()
      || publicationTail.cancelled || publicationTail.moreRemaining)
  {
    const auto tailCheckpoint = checkpointForAggregate(publicationTail);
    publicationPayloads.push_back(
      PublicationPayload{std::move(publicationTail), tailCheckpoint});
  }
  try
  {
    const std::shared_ptr<std::atomic_bool> writerCancellation =
      publishAfterCancellation ? std::shared_ptr<std::atomic_bool>{} : cancellation;
    const auto apply = request.writeCoordinator->execute(
      [payloads = std::move(publicationPayloads), cancellation, publishAfterCancellation,
       scopeUpdates = std::move(scopeUpdates), invalidBatch = qMax(0, request.invalidRowBatchSize),
       completedVerifierPage, manualFull, databasePath = request.databasePath,
       verificationRunId = request.verificationRunId, estimatedPublicationGrowth](
         QSqlDatabase& database) {
         QString error;
         Cleanup publication;
         bool success = true;
         bool resourceAdmissionDeferred = false;
         bool partialCoverageBlocked = false;
         QString resourceWaitReason;
         int intrinsicProtectedRowsRemoved = 0;
         bool intrinsicProtectedRowsMoreRemaining = false;
          const auto updateRunAggregate = [&](const QByteArray& currentScopeKey) -> bool {
            if (verificationRunId <= 0)
              return true;
            QSqlQuery aggregate(database);
            if (!aggregate.prepare(QStringLiteral(
                  "SELECT COALESCE(SUM(checked_count),0),"
                  "CASE WHEN SUM(CASE WHEN remaining_count<0 THEN 1 ELSE 0 END)>0 "
                  "THEN -1 ELSE COALESCE(SUM(remaining_count),0) END,"
                  "COALESCE(SUM(removed_count),0),COALESCE(SUM(changed_count),0),"
                  "COALESCE(SUM(unresolved_count),0) "
                  "FROM cache_validation_run_scopes WHERE run_id=?")))
            {
              error = aggregate.lastError().text();
              return false;
            }
            aggregate.bindValue(0, verificationRunId);
            if (!aggregate.exec() || !aggregate.next())
            {
              error = aggregate.lastError().isValid()
                        ? aggregate.lastError().text()
                        : QStringLiteral("Could not aggregate manual verification progress.");
              return false;
            }
            QSqlQuery runUpdate(database);
            if (!runUpdate.prepare(QStringLiteral(
                  "UPDATE cache_validation_runs SET checked_count=?,remaining_count=?,"
                  "removed_count=?,changed_count=?,unresolved_count=?,"
                  "current_scope_path_key=?,updated_ms=? WHERE id=?")))
            {
              error = runUpdate.lastError().text();
              return false;
            }
            runUpdate.bindValue(0, aggregate.value(0));
            runUpdate.bindValue(1, aggregate.value(1));
            runUpdate.bindValue(2, aggregate.value(2));
            runUpdate.bindValue(3, aggregate.value(3));
            runUpdate.bindValue(4, aggregate.value(4));
            runUpdate.bindValue(5, currentScopeKey);
            runUpdate.bindValue(6, QDateTime::currentDateTimeUtc().toMSecsSinceEpoch());
            runUpdate.bindValue(7, verificationRunId);
            if (!runUpdate.exec())
            {
              error = runUpdate.lastError().text();
              return false;
            }
            return true;
          };
          for (const PublicationPayload& publicationPayload : payloads)
          {
            const Cleanup& payload = publicationPayload.cleanup;
            if (manualFull && payload.checkedPaths > 0)
            {
             qint64 requiredFree = 0;
             QString reserveError;
             if (!dedup::DurableScanState::maintainStorageReserve(
                   databasePath,
                   estimatedPublicationGrowth(payload.checkedPaths),
                   &requiredFree,
                   &reserveError))
             {
               success = false;
               partialCoverageBlocked = true;
               resourceWaitReason = reserveError.isEmpty()
                                      ? QStringLiteral(
                                          "The database volume cannot retain the required 5 GiB reserve.")
                                      : reserveError;
               break;
             }
             QString walError;
             if (!dedup::DurableScanState::maintainWalAtHeadBoundary(
                   database, databasePath, &walError))
             {
               success = false;
               const QString normalized = walError.toLower();
               resourceAdmissionDeferred = normalized.contains(QStringLiteral("reader"))
                                           || normalized.contains(QStringLiteral("pinned"))
                                           || normalized.contains(QStringLiteral("busy"));
               partialCoverageBlocked = !resourceAdmissionDeferred;
               resourceWaitReason = walError.isEmpty()
                                      ? QStringLiteral(
                                          "The database WAL could not be checkpointed at a safe boundary.")
                                      : walError;
               break;
             }
           }
            // A streamed prefix is intentionally durable even when the owning
            // operation has just been cancelled. The caller will not submit a
            // successor until its persisted cursor is reloaded.  For ManualFull
            // payloads, the run-scope cursor/counters are committed in this
            // same transaction; a later payload can therefore never leave
            // durable rows ahead of the resumable checkpoint.
            Cleanup currentPublication;
            const bool checkpointPayload =
              manualFull && verificationRunId > 0 && publicationPayload.scopeCheckpoint.has_value();
            if (checkpointPayload && !database.transaction())
            {
              success = false;
              error = database.lastError().text();
              break;
            }
            const bool payloadSuccess = DatabaseManager::applyCacheValidationResultToDatabase(
              database, payload, &error,
              (publishAfterCancellation ? nullptr : cancellation.get()), &currentPublication,
              !checkpointPayload);
            if (!payloadSuccess)
            {
              if (checkpointPayload)
                database.rollback();
              success = false;
              break;
            }
            if (checkpointPayload)
            {
              const auto& checkpoint = *publicationPayload.scopeCheckpoint;
              QString scopeError;
              if (!DatabaseManager::updateCacheValidationRunScopeToDatabase(
                    database, checkpoint, &scopeError, false))
              {
                database.rollback();
                success = false;
                error = scopeError;
                break;
              }
              if (!updateRunAggregate(checkpoint.scopePathKey))
              {
                database.rollback();
                success = false;
                break;
              }
              if (!database.commit())
              {
                success = false;
                error = database.lastError().text();
                database.rollback();
                break;
              }
            }
            // `currentPublication` intentionally contains only metadata that
            // must be calculated inside the writer transaction (affected
            // group identities/counts). The verified, missing, changed, and
            // unresolved row prefix lives in the immutable input payload.
            // Retain both after a successful commit so a later payload's
            // resource/write failure reports the exact durable prefix rather
            // than zero rows (or the helper's uncommitted full page).
            Cleanup committedPayload = payload;
            committedPayload.affectedPathKeys = currentPublication.affectedPathKeys;
            committedPayload.affectedDuplicateGroupKeys =
              currentPublication.affectedDuplicateGroupKeys;
            committedPayload.affectedDuplicateGroups =
              currentPublication.affectedDuplicateGroups;
            committedPayload.duplicateGroupCountDelta =
              currentPublication.duplicateGroupCountDelta;
            committedPayload.malformedRowsRemoved = currentPublication.malformedRowsRemoved;
            appendPublicationChunk(publication, committedPayload);
          }
         int invalidRemoved = 0;
         QString invalidError;
          if (success && completedVerifierPage && invalidBatch > 0)
            invalidRemoved = DatabaseManager::deleteInvalidCacheRowsFromDatabase(
             database, invalidBatch, &invalidError,
             publishAfterCancellation ? nullptr : cancellation.get());
         // Scope cursors and run-level counters are committed together.  The
         // row publications above remain individually bounded transactions;
         // this short metadata transaction closes the old crash window where
         // a cursor could advance without the run summary (or vice versa).
         if (success && !scopeUpdates.isEmpty() && verificationRunId > 0)
         {
           if (!database.transaction())
           {
             success = false;
             error = database.lastError().text();
           }
         }
         if (success && !scopeUpdates.isEmpty())
         {
           for (const auto& scope : scopeUpdates)
           {
             QString scopeError;
             if (!DatabaseManager::updateCacheValidationRunScopeToDatabase(
                   database, scope, &scopeError, false))
             {
               success = false;
               error = scopeError;
               break;
             }
           }
           if (success && verificationRunId > 0)
           {
             QSqlQuery aggregate(database);
             if (!aggregate.prepare(QStringLiteral(
                   "SELECT COALESCE(SUM(checked_count),0),"
                   "CASE WHEN SUM(CASE WHEN remaining_count<0 THEN 1 ELSE 0 END)>0 "
                   "THEN -1 ELSE COALESCE(SUM(remaining_count),0) END,"
                   "COALESCE(SUM(removed_count),0),COALESCE(SUM(changed_count),0),"
                   "COALESCE(SUM(unresolved_count),0) "
                   "FROM cache_validation_run_scopes WHERE run_id=?")))
             {
               success = false;
               error = aggregate.lastError().text();
             }
             else
             {
               aggregate.bindValue(0, verificationRunId);
               if (!aggregate.exec() || !aggregate.next())
               {
                 success = false;
                 error = aggregate.lastError().isValid()
                           ? aggregate.lastError().text()
                           : QStringLiteral("Could not aggregate manual verification progress.");
               }
               else
               {
                 QSqlQuery runUpdate(database);
                 if (!runUpdate.prepare(QStringLiteral(
                       "UPDATE cache_validation_runs SET checked_count=?,remaining_count=?,"
                       "removed_count=?,changed_count=?,unresolved_count=?,"
                       "current_scope_path_key=?,updated_ms=? WHERE id=?")))
                 {
                   success = false;
                   error = runUpdate.lastError().text();
                 }
                 else
                 {
                   runUpdate.bindValue(0, aggregate.value(0));
                   runUpdate.bindValue(1, aggregate.value(1));
                   runUpdate.bindValue(2, aggregate.value(2));
                   runUpdate.bindValue(3, aggregate.value(3));
                   runUpdate.bindValue(4, aggregate.value(4));
                   runUpdate.bindValue(5, scopeUpdates.constLast().scopePathKey);
                   runUpdate.bindValue(6, QDateTime::currentDateTimeUtc().toMSecsSinceEpoch());
                   runUpdate.bindValue(7, verificationRunId);
                   if (!runUpdate.exec())
                   {
                     success = false;
                     error = runUpdate.lastError().text();
                   }
                 }
               }
             }
           }
           if (success && verificationRunId > 0 && !database.commit())
           {
             success = false;
             error = database.lastError().text();
           }
           if (!success && verificationRunId > 0)
             database.rollback();
         }
         // Retire cached rows under intrinsically protected Windows roots as
         // a separate, low-priority maintenance quantum.  It runs only for
         // automatic idle cleanup: a manual run or a cancellation boundary
         // must never acquire extra writer work behind the user's operation.
         // The database helper keeps this transaction bounded and reports
         // whether a later yielded pass is still needed.
         if (success && !manualFull && !publishAfterCancellation)
         {
           QString intrinsicError;
           const auto intrinsic = DatabaseManager::pruneIntrinsicProtectedRowsFromDatabase(
             database, qMax(64, invalidBatch), &intrinsicError,
             cancellation == nullptr ? nullptr : cancellation.get());
           if (!intrinsic.errorMessage.isEmpty() || !intrinsicError.isEmpty())
           {
             // Policy cleanup is best effort.  A transient writer/cancel
             // failure must not turn an otherwise successful verifier slice
             // into a scan or maintenance failure.
             qCWarning(dedup::diagnostics::database)
               << "Deferred intrinsic protected-row cleanup did not complete"
               << (intrinsicError.isEmpty() ? intrinsic.errorMessage : intrinsicError);
           }
           else
           {
             intrinsicProtectedRowsRemoved = intrinsic.cacheRowsRemoved
                                             + intrinsic.frontierRowsRemoved
                                             + intrinsic.issueRowsRemoved;
             intrinsicProtectedRowsMoreRemaining = intrinsic.moreRemaining;
           }
         }
         publication.malformedRowsRemoved = invalidRemoved;
         return std::tuple{
           success,
           error,
           invalidRemoved,
           invalidError,
           publication,
           resourceAdmissionDeferred,
           partialCoverageBlocked,
           resourceWaitReason,
           intrinsicProtectedRowsRemoved,
           intrinsicProtectedRowsMoreRemaining};
       },
      writerCancellation);
    if (!std::get<0>(apply))
    {
      if (std::get<5>(apply) || std::get<6>(apply))
      {
        // A resource guard can stop between two 256-row publications.  The
        // helper aggregate includes the whole streamed page, so expose only
        // the prefix that actually committed; otherwise the controller would
        // advance its counters while the durable scope cursor quite correctly
        // remains at the previous boundary.
        const Cleanup& committed = std::get<4>(apply);
        result.checkedPaths = committed.checkedPaths;
        result.removedPaths = committed.removedPaths;
        result.changedPaths = committed.changedPaths;
        result.unresolvedPaths = committed.unresolvedPaths;
        result.stalePathKeys = committed.stalePathKeys;
        result.changedPathKeys = committed.changedPathKeys;
        result.verifiedPathKeys = committed.verifiedPathKeys;
        result.deferredPathKeys = committed.deferredPathKeys;
        result.deferredReason = committed.deferredReason;
        result.preserveUncertainRows = committed.preserveUncertainRows;
        result.unresolvedFindings = committed.unresolvedFindings;
        result.sweepSeeds = committed.sweepSeeds;
        result.sweepProgress = committed.sweepProgress;
        result.resumeAfterPathKey = committed.resumeAfterPathKey;
        result.resumeAfterPathKeyBlob = committed.resumeAfterPathKeyBlob;
        result.resumeAfterRowId = committed.resumeAfterRowId;
        result.resumeAfterLastAttemptMs = committed.resumeAfterLastAttemptMs;
        result.resumeAfterLastSuccessfulMs = committed.resumeAfterLastSuccessfulMs;
        result.resumeAfterFirstIndexedMs = committed.resumeAfterFirstIndexedMs;
        result.resourceAdmissionDeferred = std::get<5>(apply);
        result.partialCoverageBlocked = std::get<6>(apply);
        result.resourceWaitReason = std::get<7>(apply);
        result.readerAdmissionDeferred = result.readerAdmissionDeferred
                                         || result.resourceAdmissionDeferred;
        result.moreRemaining = result.resourceAdmissionDeferred;
        result.errorMessage.clear();
        result.error.reset();
        result.termination = result.partialCoverageBlocked
                               ? Service::CacheVerificationTermination::PartialCoverageBlocked
                               : Service::CacheVerificationTermination::WaitingForResources;
      }
      else
      {
        // Earlier bounded payloads may already have committed together with
        // their run-scope checkpoints before a later writer/admission error.
        // Preserve that durable prefix in the returned telemetry instead of
        // reporting the helper's full in-memory page (or zero rows) and making
        // the controller believe the checkpoint was lost.
        const Cleanup& committed = std::get<4>(apply);
        // Apply this unconditionally. A failure before the first payload has
        // an empty committed prefix; retaining the helper aggregate in that
        // case would report rows/cursors that never reached SQLite.
        result.checkedPaths = committed.checkedPaths;
        result.removedPaths = committed.removedPaths + committed.stalePathKeys.size()
                              + committed.changedPathKeys.size();
        result.changedPaths = committed.changedPaths;
        result.unresolvedPaths = committed.unresolvedPaths;
        result.stalePathKeys = committed.stalePathKeys;
        result.changedPathKeys = committed.changedPathKeys;
        result.verifiedPathKeys = committed.verifiedPathKeys;
        result.deferredPathKeys = committed.deferredPathKeys;
        result.deferredReason = committed.deferredReason;
        result.preserveUncertainRows = committed.preserveUncertainRows;
        result.unresolvedFindings = committed.unresolvedFindings;
        result.sweepSeeds = committed.sweepSeeds;
        result.sweepProgress = committed.sweepProgress;
        result.resumeAfterPathKey = committed.resumeAfterPathKey;
        result.resumeAfterPathKeyBlob = committed.resumeAfterPathKeyBlob;
        result.resumeAfterRowId = committed.resumeAfterRowId;
        result.resumeAfterLastAttemptMs = committed.resumeAfterLastAttemptMs;
        result.resumeAfterLastSuccessfulMs = committed.resumeAfterLastSuccessfulMs;
        result.resumeAfterFirstIndexedMs = committed.resumeAfterFirstIndexedMs;
        result.streamedRowsCommitted = committed.checkedPaths > 0;
        result.affectedPathKeys = committed.affectedPathKeys;
        result.affectedDuplicateGroupKeys = committed.affectedDuplicateGroupKeys;
        result.affectedDuplicateGroups = committed.affectedDuplicateGroups;
        result.duplicateGroupCountDelta = committed.duplicateGroupCountDelta;
        result.malformedRowsRemoved = committed.malformedRowsRemoved;
        if (request.context.cancellationRequested())
        {
          result.moreRemaining = true;
          result.termination = Service::CacheVerificationTermination::Cancelled;
          failCleanup(
            result,
            dedup::OperationErrorCode::Cancelled,
            QStringLiteral("Cache verification was cancelled after saving completed rows."),
            true);
        }
        else
        {
          result.termination = Service::CacheVerificationTermination::Failed;
          failCleanup(result, dedup::OperationErrorCode::WriteFailed, std::get<1>(apply), true);
        }
        return result;
      }
    }
    result.streamedRowsCommitted = std::get<0>(apply)
                                     ? publishedRows > 0
                                     : std::get<4>(apply).checkedPaths > 0;
    result.removedPaths += result.stalePathKeys.size() + result.changedPathKeys.size()
                           + std::get<2>(apply);
    result.intrinsicProtectedRowsRemoved += std::get<8>(apply);
    result.intrinsicProtectedRowsMoreRemaining = std::get<9>(apply);
    result.removedPaths += std::get<8>(apply);
    result.moreRemaining = result.moreRemaining || std::get<9>(apply);
    result.affectedPathKeys.clear();
    result.affectedDuplicateGroupKeys.clear();
    result.affectedDuplicateGroups.clear();
    result.duplicateGroupCountDelta = 0;
    result.malformedRowsRemoved = 0;
    result.affectedPathKeys += std::get<4>(apply).affectedPathKeys;
    result.affectedDuplicateGroupKeys += std::get<4>(apply).affectedDuplicateGroupKeys;
    result.affectedDuplicateGroups += std::get<4>(apply).affectedDuplicateGroups;
    result.duplicateGroupCountDelta += std::get<4>(apply).duplicateGroupCountDelta;
    result.malformedRowsRemoved += std::get<4>(apply).malformedRowsRemoved;
    if (!std::get<3>(apply).isEmpty())
    {
      // Malformed-row cleanup is independent best-effort maintenance.  Its
      // index/query failure must not make a completed verifier page repeat
      // forever with an unchanged cursor.
      qWarning() << "Deferred malformed-cache cleanup did not complete"
                 << std::get<3>(apply);
    }
    result.stalePathKeys.clear();
    result.walCheckpoint = request.writeCoordinator->execute([](QSqlDatabase& database) {
      return DatabaseManager::checkpointWalAtSafeBoundary(database);
    });
    if (manualFull && (!result.walCheckpoint.errorMessage.isEmpty()
                       || result.walCheckpoint.busy
                       || result.walCheckpoint.walBytesAfter
                             > dedup::kMaximumWalBytesBeforePassiveCheckpoint))
    {
      result.resourceAdmissionDeferred = true;
      result.readerAdmissionDeferred = true;
      result.moreRemaining = true;
      result.resourceWaitReason = !result.walCheckpoint.errorMessage.isEmpty()
                                    ? result.walCheckpoint.errorMessage
                                  : result.walCheckpoint.blocker.isEmpty()
                                    ? QStringLiteral(
                                        "Waiting for the database WAL to return below its safe ceiling.")
                                    : result.walCheckpoint.blocker;
      result.termination = Service::CacheVerificationTermination::WaitingForResources;
    }

    // Production helper-backed automatic cleanup follows the same bounded
    // idle storage lane as the in-process verifier.  Keep it after the
    // helper's publication and WAL checkpoint so no writer is reclaimed while
    // a verification page is still in flight.  Manual verification owns its
    // foreground cadence and must not unexpectedly run storage maintenance.
    if (request.verificationMode == Service::CacheVerificationMode::AutomaticSlice
        && request.attachedStorageMaintenanceAllowed
        && !result.error.has_value() && !result.cancelled
        && result.walCheckpoint.errorMessage.isEmpty() && !result.walCheckpoint.busy
        && result.walCheckpoint.blocker.isEmpty()
        && (cancellation == nullptr
            || !cancellation->load(std::memory_order_acquire)))
    {
      try
      {
        runAutomaticStorageMaintenance(request, result);
      }
      catch (const DbWriteCoordinator::Cancelled&)
      {
        // Optional idle storage work must not turn a successfully committed
        // verification page into a failed result when cancellation wins its
        // race at the second writer boundary.
        result.storageMaintenanceError = QStringLiteral(
          "Incremental storage maintenance was cancelled.");
      }
      catch (const std::exception& error)
      {
        result.storageMaintenanceError = QString::fromUtf8(error.what());
        qCWarning(dedup::diagnostics::database)
          << "Idle storage maintenance failed" << result.storageMaintenanceError;
      }
    }
  }
  catch (const DbWriteCoordinator::Cancelled&)
  {
    failCleanup(result, dedup::OperationErrorCode::Cancelled,
                QStringLiteral("Cache cleanup was cancelled."), true);
  }
  catch (const std::exception& error)
  {
    failCleanup(result, dedup::OperationErrorCode::InternalFailure,
                QString::fromUtf8(error.what()), true);
  }
  if (publishAfterCancellation && !result.error.has_value())
  {
    result.termination = Service::CacheVerificationTermination::Cancelled;
    result.error = makeError(
      dedup::OperationErrorCode::Cancelled,
      result.operationId,
      QStringLiteral("Cache verification was cancelled after saving completed rows."),
      true);
  }
  if (result.partialCoverageBlocked)
    result.termination = Service::CacheVerificationTermination::PartialCoverageBlocked;
  else if (result.resourceAdmissionDeferred)
    result.termination = Service::CacheVerificationTermination::WaitingForResources;
  else if (result.cancelled)
    result.termination = Service::CacheVerificationTermination::Cancelled;
  else if (result.error.has_value() || !result.errorMessage.isEmpty())
    result.termination = Service::CacheVerificationTermination::Failed;
  else if (result.moreRemaining)
    result.termination = Service::CacheVerificationTermination::Paused;
  else
    result.termination = Service::CacheVerificationTermination::Completed;
  return result;
}

}  // namespace

dedup::MaintenanceService::CleanupResult
  dedup::MaintenanceService::cleanupStaleCache(CleanupRequest request)
{
  CleanupResult result;
  result.operationId = effectiveOperationId(request.context, QStringLiteral("maintenance-cleanup"));
  result.dataEpoch = request.context.dataEpoch;
  result.verificationMode = request.verificationMode;
  result.verificationOrder = request.verificationOrder;
  result.verificationRunId = request.verificationRunId;
  result.targetScanGeneration = request.targetScanGeneration;
  result.validationRunId = request.verificationRunId;
  result.targetGeneration = static_cast<qint64>(request.targetScanGeneration);
  result.storageMaintenanceOnly = request.storageMaintenanceOnly;
  result.storageContinuation = request.storageContinuation;
  diagnostics::OperationScope operation(result.operationId);

  if (request.context.cancellationRequested())
  {
    failCleanup(
      result, OperationErrorCode::Cancelled, QStringLiteral("Cache cleanup was cancelled."), true);
    return result;
  }
  if (
    request.databasePath.isEmpty() || request.writeCoordinator == nullptr
    || !request.writeCoordinator->ready())
  {
    failCleanup(
      result,
      OperationErrorCode::Unavailable,
      QStringLiteral("Cache cleanup database services are unavailable."),
      true);
    return result;
  }

  if (request.storageMaintenanceOnly
      && request.verificationMode == CacheVerificationMode::AutomaticSlice)
  {
    runAutomaticStorageMaintenance(request, result);
    return result;
  }
  if (request.useQueryHelper)
  {
    return cleanupStaleCacheWithHelper(std::move(request), std::move(result));
  }

  const auto cancellationToken = request.context.cancellationToken;
  const ProgressCallback progressCallback = std::move(request.progressCallback);
  const auto reportProgress = [&progressCallback](ProgressUpdate update) {
    if (progressCallback)
    {
      progressCallback(update);
    }
  };
  // Do not run malformed-row cleanup before the verifier has produced
  // observable cursor progress.  On very large databases even a bounded
  // DELETE can spend time selecting its first row; verification is the
  // user-requested foreground evidence and must get the first database slice.
  int invalidRowsRemoved = 0;
  const QString connectionName =
    QStringLiteral("maintenance_read_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  std::optional<DatabaseReadLease> readLease;
  if (request.readCoordinator)
  {
    readLease = request.readCoordinator->tryAcquire(
      DatabaseReadKind::Other,
      result.operationId,
      static_cast<qint64>(request.context.dataEpoch),
      [cancellationToken]() {
        if (cancellationToken)
        {
          cancellationToken->store(true, std::memory_order_release);
        }
      });
    if (!readLease.has_value())
    {
      failCleanup(
        result,
        OperationErrorCode::Unavailable,
        QStringLiteral("Cache verification was deferred while the database reader barrier was closed."),
        true);
      return result;
    }
  }
  QSqlDatabase cleanupDatabase =
    QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
  cleanupDatabase.setDatabaseName(request.databasePath);
  cleanupDatabase.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));

  reportProgress(ProgressUpdate{
    ProgressPhase::OpeningDatabase,
    {},
    request.databasePath,
    QStringLiteral("Opening the cache database read-only.")});

  auto closeConnection = [&]() {
    if (cleanupDatabase.isOpen())
    {
      cleanupDatabase.close();
    }
    cleanupDatabase = QSqlDatabase();
    QSqlDatabase::removeDatabase(connectionName);
  };

  if (request.context.cancellationRequested())
  {
    failCleanup(
      result, OperationErrorCode::Cancelled, QStringLiteral("Cache cleanup was cancelled."), true);
    closeConnection();
    return result;
  }
  if (!cleanupDatabase.open())
  {
    const QString openError = cleanupDatabase.lastError().text();
    closeConnection();
    failCleanup(result, OperationErrorCode::OpenFailed, openError, true);
    return result;
  }
  QString foreignKeyError;
  if (!dedup::enableAndVerifyForeignKeys(cleanupDatabase, &foreignKeyError))
  {
    closeConnection();
    failCleanup(result, OperationErrorCode::OpenFailed, foreignKeyError, true);
    return result;
  }

  {
    QSqlQuery pragmaQuery(cleanupDatabase);
    static_cast<void>(pragmaQuery.exec(QStringLiteral("PRAGMA busy_timeout = 100")));
    static_cast<void>(pragmaQuery.exec(QStringLiteral("PRAGMA query_only = ON")));
  }

  DatabaseManager::CacheCleanupOptions options;
  options.maxCheckedPaths = qMax(1, request.maxCheckedPaths);
  options.maxElapsedMs = qMax<qint64>(1, request.maxElapsedMs);
  options.resumeAfterPathKey = request.resumeAfterPathKey;
  options.resumeAfterLastAttemptMs = request.resumeAfterLastAttemptMs;
  options.resumeAfterLastSuccessfulMs = request.resumeAfterLastSuccessfulMs;
  options.resumeAfterFirstIndexedMs = request.resumeAfterFirstIndexedMs;
  options.orderingLane = request.orderingLane;
  options.timestampLane = request.timestampLane;
  options.prioritizeOldest = request.prioritizeOldest
    || request.verificationOrder == CacheVerificationOrder::OldestFirst;
  options.validationRunId = request.verificationRunId;
  options.targetGeneration = static_cast<qint64>(request.targetScanGeneration);
  options.deleteInvalidRows = false;
  options.deleteMissingRows = false;
  options.deleteChangedRows = false;

  QStringList protectedScopes = !request.configuredScopes.isEmpty()
                                  ? std::move(request.configuredScopes)
                                  : std::move(request.protectedScopes);
  protectedScopes.erase(
    std::remove_if(
      protectedScopes.begin(),
      protectedScopes.end(),
      [](const QString& scope) { return scope.trimmed().isEmpty(); }),
    protectedScopes.end());
  protectedScopes.removeDuplicates();
  struct ScopeBinding
  {
    QString locator;
    QString normalizedLocator;
    QByteArray pathKey;
    qsizetype authorizedIndex = -1;
    QString quarantineDetail;
    dedup::PhysicalFileIdentity rootIdentity;
    bool authorized = false;
  };

  QVector<ScopeBinding> scopeBindings;
  for (const QString& scope : protectedScopes)
  {
    const QString normalizedScope = dedup::normalizePathForCompare(scope);
    const QByteArray pathKey =
      dedup::binaryPathKeyForDatabase(QStringView(scope)).value_or(QByteArray{});
    if (normalizedScope.isEmpty() || pathKey.isEmpty())
    {
      continue;
    }
    scopeBindings.push_back(
      ScopeBinding{scope, normalizedScope, pathKey, -1, {}, {}, false});
  }

  // Scope roots are authorized independently immediately before their small
  // verification quantum below.  The previous implementation authorized all
  // roots here, synchronously, before opening the database; one offline or
  // cloud-backed root could therefore hide all progress for the slice.  Keep
  // one shared budget so each bounded snapshot accounts for its retained root
  // handles without allowing a later scope to wait on an earlier scope.
  const auto sharedHandleBudget = std::make_shared<dedup::OperationHandleBudget>();
  QVector<std::shared_ptr<const dedup::ScopeAuthorizationSnapshot>> scopeSnapshots;
  scopeSnapshots.resize(scopeBindings.size());
  for (qsizetype bindingIndex = 0;
       bindingIndex < static_cast<qsizetype>(scopeBindings.size());
       ++bindingIndex)
  {
    if (cancellationToken && cancellationToken->load(std::memory_order_acquire))
    {
      break;
    }
    ScopeBinding& binding = scopeBindings[bindingIndex];
    reportProgress(ProgressUpdate{
      ProgressPhase::AuthorizingScope,
      binding.locator,
      binding.locator,
      QStringLiteral("Proving the configured scope identity within the bounded authorization window.")});
    dedup::ScopeAuthorizationOptions authorizationOptions;
    authorizationOptions.cancellationToken = cancellationToken;
    authorizationOptions.planTimeout =
      dedup::ScopeAuthorizationOptions::MaximumBackgroundPlanTimeout;
    const dedup::ScopeAuthorizationResult authorization =
      dedup::authorizePersistedScopes(
        std::move(authorizationOptions),
        QVector<dedup::PersistedScope>{
          dedup::PersistedScope{dedup::PersistedScopeKind::Included, binding.locator}},
        request.context.dataEpoch,
        sharedHandleBudget);
    scopeSnapshots[bindingIndex] = authorization.snapshot;
    const QString normalized = dedup::normalizePathForCompare(binding.locator);
    for (qsizetype index = 0;
         authorization.snapshot
         && index < static_cast<qsizetype>(authorization.snapshot->authorizedScopes().size());
         ++index)
    {
      const dedup::AuthorizedScope& authorizedScope =
        authorization.snapshot->authorizedScopes().at(index);
      if (dedup::normalizePathForCompare(authorizedScope.locator()) == normalized)
      {
        // Each scope is authorized in an independent one-element snapshot.
        binding.authorizedIndex = 0;
        binding.rootIdentity = authorizedScope.identity();
        binding.authorized = true;
        break;
      }
    }
    if (!binding.authorized)
    {
      for (const dedup::QuarantinedScope& quarantined : authorization.quarantinedScopes)
      {
        if (dedup::normalizePathForCompare(quarantined.locator) == normalized)
        {
          binding.quarantineDetail = quarantined.detail;
          break;
        }
      }
      if (binding.quarantineDetail.isEmpty())
      {
        binding.quarantineDetail =
          QStringLiteral("The configured scope could not be proven online within the bounded authorization window.");
      }
    }
  }

  const auto scopeIndexForPath = [&scopeBindings](const QString& path) {
    const QString normalizedPath = dedup::normalizePathForCompare(path);
    qsizetype bestIndex = -1;
    qsizetype bestLength = -1;
    for (qsizetype index = 0; index < static_cast<qsizetype>(scopeBindings.size()); ++index)
    {
      const ScopeBinding& binding = scopeBindings.at(index);
      if (dedup::pathContains(binding.normalizedLocator, normalizedPath)
          && binding.normalizedLocator.size() > bestLength)
      {
        bestIndex = index;
        bestLength = binding.normalizedLocator.size();
      }
    }
    return bestIndex;
  };

  const auto filesystemProgressClock = std::make_shared<QElapsedTimer>();
  const DatabaseManager::CacheValidationProbe validationProbe =
    [scopeBindings, scopeIndexForPath, scopeSnapshots, progressCallback,
     filesystemProgressClock](
      const DatabaseManager::CacheValidationRow& row) {
      DatabaseManager::CacheValidationObservation observation;
      const qsizetype bindingIndex = scopeIndexForPath(row.path);
      if (bindingIndex < 0)
      {
        observation.scopeLocator = QStringLiteral("Unscoped cached path");
        observation.scopePathKey =
          dedup::binaryPathKeyForDatabase(QStringView(row.path)).value_or(QByteArray{});
        observation.detail = QStringLiteral("The cached path is outside the configured scopes.");
        return observation;
      }
      const ScopeBinding& binding = scopeBindings.at(bindingIndex);
      const auto snapshot =
        bindingIndex >= 0 && bindingIndex < static_cast<qsizetype>(scopeSnapshots.size())
          ? scopeSnapshots.at(bindingIndex)
          : std::shared_ptr<const dedup::ScopeAuthorizationSnapshot>{};
      observation.scopeLocator = binding.locator;
      observation.scopePathKey = binding.pathKey;
      if (!binding.authorized || !snapshot)
      {
        observation.state = dedup::LocalFileState::Unknown;
        observation.reason = DatabaseManager::CacheCleanupResult::FindingReason::Unavailable;
        observation.detail = binding.quarantineDetail.isEmpty()
                               ? QStringLiteral("The configured scope is offline or unavailable.")
                               : binding.quarantineDetail;
        return observation;
      }

      const QString relativeText = QDir(binding.locator).relativeFilePath(row.path);
      const std::filesystem::path relativePath = dedup::nativePath(relativeText);
      if (relativeText.isEmpty() || relativeText == QStringLiteral(".")
          || relativeText.startsWith(QStringLiteral(".."))
          || relativePath.has_root_name() || relativePath.has_root_directory()
          || relativePath.is_absolute())
      {
        observation.state = dedup::LocalFileState::Unknown;
        observation.reason = DatabaseManager::CacheCleanupResult::FindingReason::Ambiguous;
        observation.detail = QStringLiteral("The cached locator could not be safely bounded by its authorized root.");
        return observation;
      }
      const qsizetype requiredHandles = dedup::authorizedPathHandleReservation(relativePath);
      if (requiredHandles <= 0 || !snapshot->handleBudget())
      {
        observation.state = dedup::LocalFileState::Unknown;
        observation.reason = DatabaseManager::CacheCleanupResult::FindingReason::Unavailable;
        observation.detail = QStringLiteral("No safe handle reservation was available for the cached path.");
        return observation;
      }
      auto reservation = snapshot->handleBudget()->tryAcquire(requiredHandles);
      if (!reservation.acquired())
      {
        observation.state = dedup::LocalFileState::Unknown;
        observation.reason = DatabaseManager::CacheCleanupResult::FindingReason::Unavailable;
        observation.detail = QStringLiteral("The cached path could not be opened within the handle budget.");
        return observation;
      }
      if (progressCallback
          && (!filesystemProgressClock->isValid()
              || filesystemProgressClock->elapsed() >= 250))
      {
        filesystemProgressClock->restart();
        progressCallback(ProgressUpdate{
          ProgressPhase::WaitingForFilesystem,
          binding.locator,
          row.path,
          QStringLiteral("Waiting for the filesystem to open the cached path safely.")});
      }
      auto opened = dedup::openAuthorizedPathForRead(
        *snapshot,
        scopeBindings.at(bindingIndex).authorizedIndex,
        relativePath,
        std::move(reservation.lease),
        dedup::FileContentLeaseMode::SharedRead);
      if (!opened)
      {
        const dedup::FileIdentityError& error = opened.error();
        observation.detail = dedup::fileIdentityErrorDescription(error);
        if (error.code == dedup::FileIdentityErrorCode::PathNotFound)
        {
          observation.state = dedup::LocalFileState::MissingOrNotRegularFile;
          observation.reason = DatabaseManager::CacheCleanupResult::FindingReason::Missing;
        }
        else
        {
          observation.state = dedup::LocalFileState::Unknown;
          observation.reason = error.code == dedup::FileIdentityErrorCode::UnauthorizedReparsePoint
                                 ? DatabaseManager::CacheCleanupResult::FindingReason::Ambiguous
                                 : DatabaseManager::CacheCleanupResult::FindingReason::Unavailable;
        }
        return observation;
      }

      const dedup::PhysicalFileIdentity& identity = opened->openedIdentity();
      if ((identity.attributes & 0x00000010U) != 0U || dedup::isReparsePoint(identity.attributes)
          || identity.reparseTag != dedup::kNoReparseTag || identity.deletePending)
      {
        observation.state = dedup::LocalFileState::Unknown;
        observation.reason = DatabaseManager::CacheCleanupResult::FindingReason::Ambiguous;
        observation.detail = QStringLiteral("The cached path is not a regular non-reparse file.");
        return observation;
      }
      dedup::FileId128 expectedFileId{};
      const bool validExpectedFileId =
        dedup::fileIdFromBytes(row.physicalFileId, &expectedFileId);
      const bool physicalMatches = validExpectedFileId && identity.volumeSerial == row.volumeSerial
                                   && identity.fileId == expectedFileId;
      const bool storedAttributesMatch = row.attributes == 0 || row.attributes == identity.attributes;
      observation.state = dedup::LocalFileState::RegularFile;
      observation.metadataMatches =
        physicalMatches && identity.sizeBytes == static_cast<dedup::FileSize>(qMax<qint64>(0, row.sizeBytes))
        && identity.changeTime == row.changeTime100ns && identity.linkCount == row.linkCount
        && identity.reparseTag == row.reparseTag && storedAttributesMatch;
      if (!observation.metadataMatches)
      {
        observation.reason = DatabaseManager::CacheCleanupResult::FindingReason::Changed;
        observation.detail = QStringLiteral("The cached physical identity or metadata changed.");
      }
      return observation;
    };

  for (qsizetype bindingIndex = 0; bindingIndex < static_cast<qsizetype>(scopeBindings.size());
       ++bindingIndex)
  {
    const ScopeBinding& binding = scopeBindings.at(bindingIndex);
    DatabaseManager::CacheCleanupResult::SweepSeed seed;
    seed.scopePathKey = binding.pathKey;
    seed.scopeLocator = binding.locator;
    seed.authorized = binding.authorized;
    if (binding.authorized)
    {
      seed.rootVolumeSerial = binding.rootIdentity.volumeSerial;
      seed.rootFileId = dedup::fileIdBytes(binding.rootIdentity.fileId);
    }
    seed.lastError = binding.authorized ? QString{} : binding.quarantineDetail;
    options.sweepSeeds.push_back(std::move(seed));
  }

  DatabaseManager::CacheCleanupResult probeResult;
  probeResult.sweepSeeds = options.sweepSeeds;
  const auto summaries = DatabaseManager::loadCacheValidationScopeSummariesFromDatabase(
    cleanupDatabase, cancellationToken.get());
  QHash<QByteArray, DatabaseManager::CacheValidationScopeSummary> summaryByScope;
  for (const DatabaseManager::CacheValidationScopeSummary& summary : summaries.scopes)
  {
    summaryByScope.insert(summary.scopePathKey, summary);
  }
  QHash<QByteArray, int> aggregateProgressIndex;
  QSet<QByteArray> touchedScopeKeys;
  bool completedInProcessVerifierPage = false;
  QElapsedTimer sliceElapsed;
  if (options.maxElapsedMs > 0)
  {
    sliceElapsed.start();
  }
  int remainingPaths = options.maxCheckedPaths > 0 ? options.maxCheckedPaths : -1;
  const qsizetype scopeCount = static_cast<qsizetype>(scopeBindings.size());
  const int scopeQuantumPaths = qMax(1, qMin(64, options.maxCheckedPaths > 0
                                                   ? options.maxCheckedPaths
                                                   : 64));
  const qint64 scopeQuantumMs = options.maxElapsedMs > 0 && scopeCount > 0
                                  ? qMax<qint64>(1, options.maxElapsedMs / scopeCount)
                                  : options.maxElapsedMs;
  for (qsizetype bindingIndex = 0; bindingIndex < static_cast<qsizetype>(scopeBindings.size());
       ++bindingIndex)
  {
    const ScopeBinding& binding = scopeBindings.at(bindingIndex);
    if (!binding.authorized)
    {
      // Never turn an unavailable root into millions of per-file "missing"
      // findings.  The durable sweep row marks the whole scope unavailable;
      // rows remain cached and are non-actionable until the root is proven
      // online again.
      continue;
    }
    if (cancellationToken && cancellationToken->load(std::memory_order_acquire))
    {
      probeResult.cancelled = true;
      break;
    }
    if (remainingPaths == 0)
    {
      probeResult.moreRemaining = true;
      break;
    }
    touchedScopeKeys.insert(binding.pathKey);
    DatabaseManager::CacheCleanupOptions scopeOptions = options;
    scopeOptions.sweepSeeds.clear();
    scopeOptions.sweepSeeds.push_back(
      DatabaseManager::CacheCleanupResult::SweepSeed{
        binding.pathKey,
        binding.locator,
        binding.authorized ? binding.rootIdentity.volumeSerial : 0,
        binding.authorized ? dedup::fileIdBytes(binding.rootIdentity.fileId) : QByteArray{},
        binding.authorized,
        binding.authorized ? QString{} : binding.quarantineDetail});
    scopeOptions.scopePathKeyPrefix = binding.pathKey;
    if (scopeOptions.scopePathKeyPrefix.size() < 2
        || scopeOptions.scopePathKeyPrefix.at(scopeOptions.scopePathKeyPrefix.size() - 2) != '/'
        || scopeOptions.scopePathKeyPrefix.at(scopeOptions.scopePathKeyPrefix.size() - 1) != '\0')
    {
      scopeOptions.scopePathKeyPrefix.append('/');
      scopeOptions.scopePathKeyPrefix.append('\0');
    }
    const auto summaryIt = summaryByScope.constFind(binding.pathKey);
    if (summaryIt != summaryByScope.cend())
    {
      scopeOptions.resumeAfterPathKeyBlob = summaryIt->cursorPathKey;
      scopeOptions.resumeAfterRowId = summaryIt->cursorRowId;
    }
    else
    {
      scopeOptions.resumeAfterPathKeyBlob.clear();
      scopeOptions.resumeAfterRowId = 0;
    }
    // Fairness is deliberate: every configured scope receives one bounded
    // page before another page is considered on a later maintenance slice.
    // This prevents a large first scope from starving later small scopes.
    scopeOptions.maxCheckedPaths = qMin(scopeQuantumPaths, remainingPaths);
    if (scopeOptions.maxElapsedMs > 0 && sliceElapsed.isValid())
    {
      scopeOptions.maxElapsedMs = qMin<qint64>(
        scopeQuantumMs, qMax<qint64>(1, options.maxElapsedMs - sliceElapsed.elapsed()));
    }
    if (scopeOptions.maxElapsedMs <= 0 && options.maxElapsedMs > 0)
    {
      probeResult.moreRemaining = true;
      break;
    }
    const DatabaseManager::CacheValidationProbe scopedProbe =
      [validationProbe, scopeIndexForPath, bindingIndex](
        const DatabaseManager::CacheValidationRow& row) {
        if (scopeIndexForPath(row.path) != bindingIndex)
        {
          // The enclosing scope query can contain a more-specific configured
          // scope.  Advance the outer cursor but do not probe or archive that
          // row; the more-specific pass owns it.
          return DatabaseManager::CacheValidationObservation{};
        }
        return validationProbe(row);
      };
    reportProgress(ProgressUpdate{
      ProgressPhase::CheckingFiles,
      binding.locator,
      {},
      {},
      probeResult.checkedPaths,
      probeResult.removedPaths + invalidRowsRemoved,
      scopeOptions.resumeAfterPathKeyBlob,
      scopeOptions.resumeAfterRowId});
    const auto partial = DatabaseManager::verifyStaleCacheRowsFromDatabase(
      cleanupDatabase,
      cancellationToken.get(),
      scopedProbe,
      [progressCallback, invalidRowsRemoved, &probeResult, &binding](
        const int checkedPaths, const int removedPaths) {
        if (progressCallback)
        {
          progressCallback(ProgressUpdate{
            ProgressPhase::CheckingFiles,
            binding.locator,
            {},
            {},
            probeResult.checkedPaths + checkedPaths,
            probeResult.removedPaths + removedPaths + invalidRowsRemoved});
        }
      },
      scopeOptions);
    probeResult.checkedPaths += partial.checkedPaths;
    probeResult.removedPaths += partial.removedPaths;
    probeResult.changedPaths += partial.changedPaths;
    probeResult.unresolvedPaths += partial.unresolvedPaths;
    probeResult.moreRemaining = probeResult.moreRemaining || partial.moreRemaining;
    probeResult.cancelled = probeResult.cancelled || partial.cancelled;
    probeResult.resumeAfterPathKey = partial.resumeAfterPathKey;
    probeResult.resumeAfterPathKeyBlob = partial.resumeAfterPathKeyBlob;
    probeResult.resumeAfterRowId = partial.resumeAfterRowId;
    probeResult.stalePathKeys.append(partial.stalePathKeys);
    probeResult.changedPathKeys.append(partial.changedPathKeys);
    probeResult.verifiedPathKeys.append(partial.verifiedPathKeys);
    probeResult.deferredPathKeys.append(partial.deferredPathKeys);
    if (!partial.deferredReason.isEmpty())
      probeResult.deferredReason = partial.deferredReason;
    probeResult.preserveUncertainRows = probeResult.preserveUncertainRows || partial.preserveUncertainRows;
    probeResult.affectedPathKeys.append(partial.affectedPathKeys);
    probeResult.affectedDuplicateGroupKeys.append(partial.affectedDuplicateGroupKeys);
    probeResult.affectedDuplicateGroups.append(partial.affectedDuplicateGroups);
    probeResult.malformedRowsRemoved += partial.malformedRowsRemoved;
    probeResult.duplicateGroupCountDelta += partial.duplicateGroupCountDelta;
    probeResult.unresolvedFindings.append(partial.unresolvedFindings);
    if (!partial.errorMessage.isEmpty())
    {
      probeResult.errorMessage = partial.errorMessage;
      probeResult.moreRemaining = true;
      break;
    }
    completedInProcessVerifierPage = true;
    if (remainingPaths > 0)
    {
      remainingPaths -= partial.checkedPaths;
    }
    for (const DatabaseManager::CacheCleanupResult::SweepProgress& progress : partial.sweepProgress)
    {
      int index = aggregateProgressIndex.value(progress.scopePathKey, -1);
      if (index < 0)
      {
        probeResult.sweepProgress.push_back(progress);
        index = probeResult.sweepProgress.size() - 1;
        aggregateProgressIndex.insert(progress.scopePathKey, index);
      }
      else
      {
        auto& aggregate = probeResult.sweepProgress[index];
        aggregate.cursorPathKey = progress.cursorPathKey;
        aggregate.cursorRowId = progress.cursorRowId;
        aggregate.checkedPaths += progress.checkedPaths;
        aggregate.removedPaths += progress.removedPaths;
        aggregate.changedPaths += progress.changedPaths;
        aggregate.unresolvedPaths += progress.unresolvedPaths;
        aggregate.completed = progress.completed;
        aggregate.moreRemaining = progress.moreRemaining;
        aggregate.lastError = progress.lastError;
      }
    }
    if (partial.cancelled)
    {
      break;
    }
    if (progressCallback && partial.checkedPaths > 0)
    {
      progressCallback(ProgressUpdate{
        ProgressPhase::CheckingFiles,
        binding.locator,
        {},
        {},
        probeResult.checkedPaths,
        probeResult.removedPaths + invalidRowsRemoved,
        partial.resumeAfterPathKeyBlob,
        partial.resumeAfterRowId});
    }
  }
  // Do not manufacture Running rows for scopes which did not receive a
  // verification quantum in this slice.  In particular, a short elapsed
  // budget must preserve their previous durable state rather than making the
  // UI claim that they are all actively verifying zero files.
  probeResult.sweepSeeds.erase(
    std::remove_if(
      probeResult.sweepSeeds.begin(),
      probeResult.sweepSeeds.end(),
      [&touchedScopeKeys](const DatabaseManager::CacheCleanupResult::SweepSeed& seed) {
        return seed.authorized && !touchedScopeKeys.contains(seed.scopePathKey);
      }),
    probeResult.sweepSeeds.end());
  closeConnection();
  // Release the coordinator lease before root revalidation and before the
  // writer/checkpoint path.  The QSqlDatabase connection is already closed.
  readLease.reset();

  // Revalidate every retained root locator before allowing the writer to
  // apply deletes.  A retained root handle alone is not enough: the path may
  // have been replaced while the read slice was running.
  for (const auto& snapshot : std::as_const(scopeSnapshots))
  {
    if (!snapshot || !snapshot->handleBudget() || snapshot->authorizedScopes().empty())
    {
      continue;
    }
    const qsizetype headroom = dedup::maximumScopeRevalidationHandleReservation(*snapshot);
    auto reservation = snapshot->handleBudget()->tryAcquire(headroom);
    if (!reservation.acquired())
    {
      probeResult.errorMessage = QStringLiteral(
        "The configured scope roots could not be revalidated within the handle budget; no rows were removed.");
      probeResult.stalePathKeys.clear();
      probeResult.changedPathKeys.clear();
      probeResult.verifiedPathKeys.clear();
      probeResult.deferredPathKeys.clear();
      probeResult.deferredReason.clear();
      probeResult.unresolvedFindings.clear();
      probeResult.moreRemaining = true;
      break;
    }
    for (qsizetype index = 0;
         index < static_cast<qsizetype>(snapshot->authorizedScopes().size());
         ++index)
    {
      const auto revalidated = dedup::revalidateAuthorizedScopeLocator(
        *snapshot, index, reservation.lease);
      if (!revalidated)
      {
        probeResult.errorMessage = QStringLiteral(
          "A configured scope changed while cache verification was running; no rows were removed.");
        probeResult.stalePathKeys.clear();
        probeResult.changedPathKeys.clear();
        probeResult.verifiedPathKeys.clear();
        probeResult.deferredPathKeys.clear();
        probeResult.deferredReason.clear();
        probeResult.unresolvedFindings.clear();
        probeResult.moreRemaining = true;
        break;
      }
    }
    if (!probeResult.errorMessage.isEmpty())
    {
      break;
    }
  }

  // Keep the verified paths available for the writer transaction below.
  // Moving here would leave the captured apply payload empty and report
  // removals without deleting their database rows.
  static_cast<DatabaseManager::CacheCleanupResult&>(result) = probeResult;
  result.removedPaths += invalidRowsRemoved;
  if (result.cancelled)
  {
    failCleanup(
      result, OperationErrorCode::Cancelled, QStringLiteral("Cache cleanup was cancelled."), true);
    return result;
  }
  if (!result.errorMessage.isEmpty())
  {
    result.error =
      makeError(OperationErrorCode::QueryFailed, result.operationId, result.errorMessage, true);
    return result;
  }

  try
  {
    reportProgress(ProgressUpdate{
      ProgressPhase::SavingResults,
      {},
      {},
      QStringLiteral("Saving the completed cache-verification quanta."),
      probeResult.checkedPaths,
      probeResult.removedPaths});
    const auto applyResult = request.writeCoordinator->execute(
      [probeResult,
       cancellationToken,
       invalidBatchSize = qMax(0, request.invalidRowBatchSize),
       completedInProcessVerifierPage](QSqlDatabase& database) {
        QString errorMessage;
        DatabaseManager::CacheCleanupResult publication;
        const bool success = DatabaseManager::applyCacheValidationResultToDatabase(
          database, probeResult, &errorMessage, cancellationToken.get(), &publication);
        int invalidRemoved = 0;
        QString invalidDeleteError;
        // An empty, successfully completed verifier page is enough to admit
        // this independent bounded cleanup.  Requiring a valid checked row
        // made databases containing only malformed rows stall forever.
        if (success && completedInProcessVerifierPage && invalidBatchSize > 0)
        {
          invalidRemoved = DatabaseManager::deleteInvalidCacheRowsFromDatabase(
            database,
            invalidBatchSize,
            &invalidDeleteError,
            cancellationToken.get());
        }
        int intrinsicProtectedRowsRemoved = 0;
        bool intrinsicProtectedRowsMoreRemaining = false;
        if (success
            && (cancellationToken == nullptr
                || !cancellationToken->load(std::memory_order_acquire)))
        {
          QString intrinsicError;
          const auto intrinsic = DatabaseManager::pruneIntrinsicProtectedRowsFromDatabase(
            database, qMax(64, invalidBatchSize), &intrinsicError, cancellationToken.get());
          if (!intrinsic.errorMessage.isEmpty() || !intrinsicError.isEmpty())
          {
            qCWarning(diagnostics::database)
              << "Deferred intrinsic protected-row cleanup did not complete"
              << (intrinsicError.isEmpty() ? intrinsic.errorMessage : intrinsicError);
          }
          else
          {
            intrinsicProtectedRowsRemoved = intrinsic.cacheRowsRemoved
                                            + intrinsic.frontierRowsRemoved
                                            + intrinsic.issueRowsRemoved;
            intrinsicProtectedRowsMoreRemaining = intrinsic.moreRemaining;
          }
        }
        publication.malformedRowsRemoved = invalidRemoved;
        return std::tuple{
          success,
          errorMessage,
          invalidRemoved,
          invalidDeleteError,
          publication,
          intrinsicProtectedRowsRemoved,
          intrinsicProtectedRowsMoreRemaining};
      },
      cancellationToken);
    if (!std::get<0>(applyResult))
    {
      failCleanup(result, OperationErrorCode::WriteFailed, std::get<1>(applyResult), true);
    }
    else
    {
      result.removedPaths += probeResult.stalePathKeys.size() + probeResult.changedPathKeys.size();
      invalidRowsRemoved = std::get<2>(applyResult);
      result.intrinsicProtectedRowsRemoved += std::get<5>(applyResult);
      result.intrinsicProtectedRowsMoreRemaining = std::get<6>(applyResult);
      result.removedPaths += std::get<5>(applyResult);
      result.moreRemaining = result.moreRemaining || std::get<6>(applyResult);
      result.affectedPathKeys.clear();
      result.affectedDuplicateGroupKeys.clear();
      result.affectedDuplicateGroups.clear();
      result.duplicateGroupCountDelta = 0;
      result.malformedRowsRemoved = 0;
      result.affectedPathKeys += std::get<4>(applyResult).affectedPathKeys;
      result.affectedDuplicateGroupKeys += std::get<4>(applyResult).affectedDuplicateGroupKeys;
      result.affectedDuplicateGroups += std::get<4>(applyResult).affectedDuplicateGroups;
      result.duplicateGroupCountDelta += std::get<4>(applyResult).duplicateGroupCountDelta;
      result.malformedRowsRemoved += std::get<4>(applyResult).malformedRowsRemoved;
      if (!std::get<3>(applyResult).isEmpty())
      {
        qCWarning(diagnostics::database)
          << "Deferred malformed-cache cleanup did not complete" << std::get<3>(applyResult);
      }
      result.removedPaths += invalidRowsRemoved;
    }
  }
  catch (const DbWriteCoordinator::Cancelled&)
  {
    failCleanup(
      result, OperationErrorCode::Cancelled, QStringLiteral("Cache cleanup was cancelled."), true);
  }
  catch (const std::exception& error)
  {
    failCleanup(result, OperationErrorCode::InternalFailure, QString::fromUtf8(error.what()), true);
  }

  result.stalePathKeys.clear();
  if (!result.error.has_value() && !result.cancelled)
  {
    try
    {
      result.walCheckpoint = request.writeCoordinator->execute([](QSqlDatabase& database) {
        return DatabaseManager::checkpointWalAtSafeBoundary(database);
      });
      if (result.walCheckpoint.attempted)
      {
        qCInfo(diagnostics::database)
          << "WAL checkpoint at maintenance boundary"
          << result.walCheckpoint.walBytesBefore << result.walCheckpoint.walBytesAfter
          << result.walCheckpoint.logFrames << result.walCheckpoint.checkpointedFrames
          << result.walCheckpoint.escalatedToTruncate << result.walCheckpoint.busy
          << result.walCheckpoint.blocker << result.walCheckpoint.errorMessage;
      }
    }
    catch (const std::exception& error)
    {
      result.walCheckpoint.errorMessage = QString::fromUtf8(error.what());
    }
  }

  // Once the verifier's own publication and WAL checkpoint have reached a
  // safe boundary, give ordinary idle maintenance a bounded GC or reclamation
  // slice. Reclamation has its own cadence and never extends a GC slice.
  // This lane never performs VACUUM INTO; a foreground Optimize request owns
  // that exclusive, explicitly confirmed fallback.  A storage-admission
  // failure is retained as telemetry and keeps the normal cleanup result
  // successful, while `moreRemaining` asks the scheduler for another slice.
  if (
    !result.error.has_value() && !result.cancelled
    && request.verificationMode == CacheVerificationMode::AutomaticSlice
    && request.attachedStorageMaintenanceAllowed
    && result.walCheckpoint.errorMessage.isEmpty() && !result.walCheckpoint.busy
    && result.walCheckpoint.blocker.isEmpty()
    && (cancellationToken == nullptr
        || !cancellationToken->load(std::memory_order_acquire)))
  {
    try
    {
      runAutomaticStorageMaintenance(request, result);
      if (!result.storageMaintenanceError.isEmpty())
      {
        qCWarning(diagnostics::database)
          << "Idle storage maintenance was deferred" << result.storageMaintenanceError;
      }
    }
    catch (const DbWriteCoordinator::Cancelled&)
    {
      // The caller's cancellation boundary owns the terminal result.  Do not
      // convert an otherwise committed idle verification page into a write
      // failure just because the optional maintenance lane was pre-empted.
      result.storageMaintenanceError = QStringLiteral(
        "Incremental storage maintenance was cancelled.");
      result.moreRemaining = true;
    }
    catch (const std::exception& error)
    {
      result.storageMaintenanceError = QString::fromUtf8(error.what());
      result.moreRemaining = true;
      qCWarning(diagnostics::database)
        << "Idle storage maintenance failed" << result.storageMaintenanceError;
    }
  }
  if (!result.error.has_value())
  {
    qCInfo(diagnostics::database) << "Maintenance cleanup slice completed" << result.checkedPaths
                                  << result.removedPaths << result.moreRemaining;
  }
  return result;
}

dedup::MaintenanceService::ManualVerificationResult
  dedup::MaintenanceService::runManualVerificationSlice(ManualVerificationRequest request)
{
  ManualVerificationResult result;
  request.cleanup.verificationMode = CacheVerificationMode::ManualFull;
  request.cleanup.verificationOrder = request.order;
  request.cleanup.verificationRunId = request.runId;
  request.cleanup.targetScanGeneration = request.targetScanGeneration;
  request.cleanup.prioritizeOldest = request.prioritizeOldest;
  request.cleanup.useQueryHelper = true;
  request.cleanup.maxCheckedPaths = qBound(
    1, request.sliceRows, static_cast<int>(dedup::kDatabaseQueryHelperMaxCacheRows));
  request.cleanup.maxElapsedMs = qBound<qint64>(qint64{1}, request.sliceElapsedMs, qint64{2'000});
  request.cleanup.queryHelperWallTimeoutMs = qMax<qint64>(
    request.cleanup.queryHelperWallTimeoutMs, request.cleanup.maxElapsedMs + 1'000);

  result.slice = cleanupStaleCache(std::move(request.cleanup));
  result.moreRemaining = result.slice.moreRemaining;
  if (result.slice.partialCoverageBlocked)
  {
    result.termination = CacheVerificationTermination::PartialCoverageBlocked;
    result.resumable = true;
  }
  else if (result.slice.resourceAdmissionDeferred)
  {
    result.termination = CacheVerificationTermination::WaitingForResources;
    result.resumable = true;
  }
  else if (result.slice.cancelled)
  {
    result.termination = CacheVerificationTermination::Cancelled;
    result.resumable = true;
  }
  else if (result.slice.error.has_value() || !result.slice.errorMessage.isEmpty())
  {
    result.termination = CacheVerificationTermination::Failed;
    result.resumable = result.slice.error.has_value() && result.slice.error->retryable;
  }
  else if (result.slice.moreRemaining)
  {
    result.termination = CacheVerificationTermination::Completed;
    result.resumable = true;
  }
  else
  {
    result.termination = CacheVerificationTermination::Completed;
    result.resumable = false;
  }
  return result;
}

dedup::MaintenanceService::ScopePruneResult
  dedup::MaintenanceService::pruneScopes(ScopePruneRequest request)
{
  ScopePruneResult result;
  result.operationId = effectiveOperationId(request.context, QStringLiteral("maintenance-prune"));
  result.dataEpoch = request.context.dataEpoch;
  result.scopes = std::move(request.scopes);
  diagnostics::OperationScope operation(result.operationId);

  result.scopes.erase(
    std::remove_if(
      result.scopes.begin(),
      result.scopes.end(),
      [](const QString& scope) { return scope.trimmed().isEmpty(); }),
    result.scopes.end());
  result.scopes.removeDuplicates();

  if (request.context.cancellationRequested())
  {
    failPrune(
      result,
      OperationErrorCode::Cancelled,
      QStringLiteral("Scope cache pruning was cancelled."),
      true);
    return result;
  }
  if (result.scopes.isEmpty())
  {
    failPrune(
      result,
      OperationErrorCode::InvalidInput,
      QStringLiteral("No scopes were provided for cache pruning."),
      false);
    return result;
  }
  if (request.writeCoordinator == nullptr || !request.writeCoordinator->ready())
  {
    failPrune(
      result,
      OperationErrorCode::Unavailable,
      QStringLiteral("Database writer is unavailable."),
      true);
    return result;
  }

  const auto cancellationToken = request.context.cancellationToken;
  try
  {
    result = request.writeCoordinator->execute(
      [result, cancellationToken, maxRows = qMax(1, request.maxRows)](
        QSqlDatabase& database) mutable {
        QString deleteError;
        if (!DatabaseManager::deleteFilesUnderScopesChunkFromDatabase(
              database,
              result.scopes,
              maxRows,
              &result.deletedRows,
              &result.moreRemaining,
              &deleteError,
              cancellationToken.get()))
        {
          if (cancellationToken && cancellationToken->load(std::memory_order_acquire))
          {
            failPrune(
              result,
              OperationErrorCode::Cancelled,
              QStringLiteral("Scope cache pruning was cancelled."),
              true);
          }
          else
          {
            failPrune(result, OperationErrorCode::WriteFailed, deleteError, true);
          }
        }
        return result;
      },
      cancellationToken);
  }
  catch (const DbWriteCoordinator::Cancelled&)
  {
    failPrune(
      result,
      OperationErrorCode::Cancelled,
      QStringLiteral("Scope cache pruning was cancelled."),
      true);
  }
  catch (const std::exception& error)
  {
    failPrune(result, OperationErrorCode::InternalFailure, QString::fromUtf8(error.what()), true);
  }

  if (!result.error.has_value())
  {
    qCInfo(diagnostics::database) << "Excluded-scope cache prune completed" << result.deletedRows
                                  << result.moreRemaining;
  }
  return result;
}

dedup::MaintenanceService::StorageDiagnostics
  dedup::MaintenanceService::inspectStorage(StorageDiagnosticsRequest request)
{
  const QString operationId =
    effectiveOperationId(request.context, QStringLiteral("storage-diagnostics"));
  diagnostics::OperationScope operation(operationId);

  StorageDiagnostics result;
  result.detailsRequested = request.includeDetails;
  result.retentionRequested = request.retentionBeforeSessionId >= 0;
  if (request.context.cancellationRequested())
  {
    result.databasePath = std::move(request.databasePath);
    result.errorMessage = QStringLiteral("Storage diagnostics were cancelled.");
    return result;
  }
  if (request.databasePath.trimmed().isEmpty())
  {
    result.errorMessage = QStringLiteral("The database path is unavailable.");
    return result;
  }

  const QString databasePath = QDir::cleanPath(
    QFileInfo(request.databasePath).absoluteFilePath());
  dedup::DatabaseQueryHelperRequest helperRequest;
  helperRequest.operation = dedup::DatabaseQueryHelperOperation::InspectStorage;
  helperRequest.databasePath = databasePath;
  helperRequest.operationId = operationId;
  helperRequest.dataEpoch = request.context.dataEpoch;
  helperRequest.storageLargestObjectLimit = qBound(
    1, request.largestObjectLimit, dedup::kDatabaseQueryHelperMaxStorageObjectLimit);
  helperRequest.storageIncludeDetails = request.includeDetails;
  helperRequest.storageRetentionBeforeSessionId = request.retentionBeforeSessionId;

  dedup::DatabaseQueryHelperClient::Options helperOptions;
  helperOptions.wallTimeoutMs = dedup::kDatabaseQueryHelperStorageDiagnosticsTimeoutMs;
  dedup::DatabaseQueryHelperClient client(helperOptions);
  const auto helper = client.run(
    helperRequest, request.context.cancellationToken.get());
  if (helper.success && !request.context.cancellationRequested())
  {
    result = helper.storageDiagnostics;
    if (result.databasePath.isEmpty())
      result.databasePath = databasePath;
    return result;
  }

  result.databasePath = databasePath;
  if (request.context.cancellationRequested() || helper.cancelled)
  {
    result.available = false;
    result.errorMessage = QStringLiteral("Storage diagnostics were cancelled.");
    return result;
  }
  result.errorMessage = helper.errorMessage.isEmpty()
                          ? QStringLiteral("The storage diagnostics helper failed.")
                          : helper.errorMessage;
  return result;
}

dedup::MaintenanceService::StorageOptimizationResult
  dedup::MaintenanceService::optimizeStorage(StorageOptimizationRequest request)
{
  StorageOptimizationResult result;
  result.operationId =
    effectiveOperationId(request.context, QStringLiteral("storage-optimize"));
  result.databasePath = QDir::cleanPath(QFileInfo(request.databasePath).absoluteFilePath());
  result.dataEpoch = request.context.dataEpoch;
  result.continuation = request.continuation;
  diagnostics::OperationScope operation(result.operationId);
  QElapsedTimer quantum;
  quantum.start();
  qint64 rowsExamined = 0;
  qint64 transactions = 0;
  qint64 lastSessionId = 0;
  int lastPhase = 0;
  const auto finishSlice = [&]() {
    if (!result.errorMessage.isEmpty() && !result.cancelled)
      qCWarning(diagnostics::database).noquote()
        << "storage_cleanup_error operation=" << result.operationId
        << "error=" << result.errorMessage;
    qCInfo(diagnostics::database).noquote()
      << "storage_cleanup_slice mode=" << (request.dedicated ? "dedicated" : "idle")
      << "operation=" << result.operationId << "epoch=" << result.dataEpoch
      << "duration_ms=" << quantum.elapsed() << "transactions=" << transactions
      << "current_session=" << result.continuation.gc.currentSessionId
      << "session=" << lastSessionId << "phase=" << lastPhase
      << "rows_removed=" << result.sessionGc.rowsRemoved << "rows_examined=" << rowsExamined
      << "sessions_retired=" << result.sessionGc.sessionsRetired
      << "sessions_cleared=" << result.sessionGc.sessionsCleared
      << "gc_complete=" << result.continuation.gcComplete << "more=" << result.moreRemaining
      << "reclaimed_bytes=" << result.vacuum.reclaimedBytes
      << "vacuum_yielded=" << result.vacuum.yielded
      << "checkpoint_pending=" << result.continuation.vacuumCheckpointPending
      << "deferred=" << result.deferred << "cancelled=" << result.cancelled;
    return std::move(result);
  };

  if (request.context.cancellationRequested())
  {
    result.cancelled = true;
    result.errorMessage = QStringLiteral("Storage optimization was cancelled.");
    result.moreRemaining = true;
    return finishSlice();
  }
  if (request.databasePath.trimmed().isEmpty())
  {
    result.errorMessage = QStringLiteral("The database path is unavailable.");
    return finishSlice();
  }
  if (request.writeCoordinator == nullptr || !request.writeCoordinator->ready())
  {
    result.errorMessage = QStringLiteral("The database writer is unavailable.");
    return finishSlice();
  }

  const QString databasePath = result.databasePath;
  const int maximumPages = qBound(1, request.incrementalVacuumPages, 16'384);
  const int maximumSessionGcRows = qBound(
    1, request.sessionGcRows, kMaximumSupersededSessionGcRows);
  try
  {
    const auto metrics = [&]() {
      return request.writeCoordinator->execute(
        [databasePath](QSqlDatabase& database) {
          return storagePageMetrics(database, databasePath);
        }, request.context.cancellationToken);
    };
    result.before = metrics();
    if (!result.before.available)
    {
      result.errorMessage = result.before.errorMessage;
      return finishSlice();
    }
    result.after = result.before;
    const int quantumMs = qBound(1, request.maximumElapsedMs, request.dedicated ? 500 : kIdleStorageSliceMs);
    // Cleanup frees space, so it is admitted down to the small cleanup floor
    // rather than the scan reserve; otherwise a nearly full drive could never
    // be relieved by the work that relieves it.
    qint64 freeBytes = std::numeric_limits<qint64>::max();
    std::ignore =
      DurableScanState::maintainCleanupStorageReserve(databasePath, 0, &freeBytes, nullptr);
    const bool spacePressure =
      freeBytes < kDatabaseFreeSpaceReserveBytes + kIdleCleanupGrowthBytes;
    const qint64 vacuumIntervalMs = result.continuation.gcComplete || spacePressure
      ? kSpacePressureVacuumIntervalMs : kNormalVacuumIntervalMs;
    const qint64 sinceVacuumMs = QDateTime::currentMSecsSinceEpoch()
                                - result.continuation.lastVacuumMs;
    const bool automaticVacuumSlice = !request.dedicated
      && result.before.autoVacuumMode == 2
      && (result.continuation.vacuumCheckpointPending
          || ((result.continuation.lastVacuumMs == 0 || sinceVacuumMs >= vacuumIntervalMs)
              && result.before.freelistPages > 0
              && (result.continuation.gcComplete
                  || result.before.reclaimableBytes >= 16LL * 1024LL * 1024LL)));
    while (!automaticVacuumSlice && !result.continuation.gcComplete
           && !(request.dedicated && result.continuation.eligibleSweepExhausted))
    {
      if (request.context.cancellationRequested())
      {
        result.cancelled = true;
        break;
      }
      auto cursor = result.continuation.gc;
      const bool completedPage = result.continuation.retiredComplete;
      const auto page = request.writeCoordinator->execute(
        [databasePath, maximumSessionGcRows, cursor, completedPage](QSqlDatabase& database) mutable {
          if (normalizePathForCompare(database.databaseName())
              != normalizePathForCompare(databasePath))
            throw std::runtime_error("The storage-maintenance database changed.");
          QString error;
          // Prefer the larger WAL allowance (fewer, fuller transactions) and
          // fall back to the standard one when the drive is close to the floor.
          qint64 walBudget = kIdleCleanupWalBudgetBytes;
          if (!DurableScanState::maintainCleanupStorageReserve(databasePath, walBudget))
          {
            walBudget = kSupersededSessionGcWalBudgetBytes;
            if (!DurableScanState::maintainCleanupStorageReserve(
                  databasePath, walBudget, nullptr, &error))
              throw std::runtime_error(error.toStdString());
          }
          const auto gc = completedPage
            ? DurableScanState::pruneCompletedSessionPage(
                database, cursor.currentSessionId, maximumSessionGcRows, &error, 0, &cursor,
                walBudget)
            : DurableScanState::retireSupersededSessions(
                database, 0, maximumSessionGcRows, &error, 0, &cursor, walBudget);
          if (!gc)
            throw std::runtime_error(error.toStdString());
          return std::make_pair(*gc, cursor);
        }, request.context.cancellationToken);
      const auto& gc = page.first;
      qCDebug(storageCleanupDetails).noquote()
        << "storage_cleanup_boundary mode=" << (request.dedicated ? "dedicated" : "idle")
        << "operation=" << request.context.operationId << "epoch=" << request.context.dataEpoch
        << "current_session=" << gc.currentSessionId << "session=" << gc.sessionId
        << "phase=" << gc.phase << "rows_removed=" << gc.rowsRemoved
        << "rows_examined=" << gc.rowsExamined
        << "projected_wal_growth=" << gc.projectedWalGrowthBytes
        << "compact_rows=" << gc.compactRowsRemoved
        << "conservative_rows=" << gc.conservativeRowsRemoved
        << "transaction_elapsed_ms=" << gc.elapsedMs
        << "yielded_by_time=" << gc.yieldedByTime
        << "reached_row_limit=" << gc.reachedRowLimit
        << "sessions_retired=" << gc.sessionsRetired
        << "sessions_cleared=" << gc.sessionsCleared << "more=" << gc.moreRemaining
        << "audit_pending=" << gc.auditMoreRemaining << "lease=" << gc.blockedByLease
        << "issues=" << gc.blockedByUnresolvedIssues << "dependencies=" << gc.blockedByDependencies
        << "wal=" << gc.blockedByWal;
      ++transactions;
      rowsExamined += gc.rowsExamined;
      lastSessionId = gc.sessionId;
      lastPhase = gc.phase;
      const int blockerFlags = (gc.blockedByLease ? 1 : 0)
                               | (gc.blockedByUnresolvedIssues ? 2 : 0)
                               | (gc.blockedByDependencies ? 4 : 0)
                               | (gc.blockedByWal ? 8 : 0);
      if (blockerFlags != result.continuation.lastGcBlockerFlags)
      {
        qCInfo(diagnostics::database).noquote()
          << "storage_cleanup_blocker_changed operation=" << result.operationId
          << "session=" << gc.sessionId << "phase=" << gc.phase
          << "lease=" << gc.blockedByLease << "issues=" << gc.blockedByUnresolvedIssues
          << "dependencies=" << gc.blockedByDependencies << "wal=" << gc.blockedByWal;
        result.continuation.lastGcBlockerFlags = blockerFlags;
      }
      result.continuation.gc = page.second;
      result.sessionGc.attempted = true;
      result.sessionGc.rowsRemoved += gc.rowsRemoved;
      result.sessionGc.sessionsRetired += gc.sessionsRetired;
      result.sessionGc.sessionsCleared += gc.sessionsCleared;
      result.sessionGc.moreRemaining = gc.moreRemaining || gc.auditMoreRemaining;
      result.sessionGc.blockedByLease = gc.blockedByLease;
      result.sessionGc.blockedByUnresolvedIssues = gc.blockedByUnresolvedIssues;
      result.sessionGc.blockedByDependencies = gc.blockedByDependencies;
      result.sessionGc.blockedByWal = gc.blockedByWal;
      const bool walHeld = gc.blockedByWal && gc.rowsRemoved == 0;
      const bool held = gc.blockedByLease || gc.blockedByUnresolvedIssues
                        || gc.blockedByDependencies || walHeld;
      const bool pageComplete = !result.sessionGc.moreRemaining && !held;
      if (!completedPage && pageComplete)
        result.continuation.retiredComplete = true;
      result.continuation.gcComplete = pageComplete
        && (completedPage || result.continuation.gc.currentSessionId <= 0)
        && result.continuation.retainedBlocker.isEmpty();
      result.sessionGc.completed = result.continuation.gcComplete;
      if (completedPage && pageComplete && !result.continuation.retainedBlocker.isEmpty())
      {
        if (request.dedicated)
          result.continuation.eligibleSweepExhausted = true;
        else
        {
          result.deferred = true;
          result.errorMessage = result.continuation.retainedBlocker;
          result.sessionGc.errorMessage = result.continuation.retainedBlocker;
          result.continuation.retainedBlocker.clear();
          result.continuation.retiredComplete = false;
        }
        break;
      }
      if (walHeld)
      {
        const auto checkpoint = request.writeCoordinator->execute(
          [](QSqlDatabase& database) {
            return DatabaseManager::checkpointWalAtSafeBoundary(database, 0);
          }, request.context.cancellationToken);
        result.errorMessage = checkpoint.errorMessage.isEmpty()
                                ? checkpoint.blocker : checkpoint.errorMessage;
        if (result.errorMessage.isEmpty() && checkpoint.busy)
          result.errorMessage = QStringLiteral("Waiting for database readers to release the WAL.");
        result.deferred = !result.errorMessage.isEmpty();
        if (result.deferred || quantum.elapsed() >= quantumMs)
          break;
        continue;
      }
      if (held && !gc.auditMoreRemaining && gc.rowsRemoved == 0 && gc.sessionsCleared == 0)
      {
        const QString blocker = gc.blockedByDependencies
          ? QStringLiteral("Old scan data has unresolved directory dependencies.")
          : gc.blockedByUnresolvedIssues
            ? QStringLiteral("Old scan data is retained for unresolved scan issues.")
            : QStringLiteral("Old scan data is still owned by a recovery operation.");
        if (!completedPage && result.continuation.gc.currentSessionId > 0)
        {
          result.continuation.retiredComplete = true;
          result.continuation.retainedBlocker = blocker;
          if (quantum.elapsed() >= quantumMs)
            break;
          continue;
        }
        if (request.dedicated)
        {
          result.continuation.eligibleSweepExhausted = true;
          if (result.continuation.retainedBlocker.isEmpty())
            result.continuation.retainedBlocker = blocker;
          else if (result.continuation.retainedBlocker != blocker)
            result.continuation.retainedBlocker += QLatin1Char(' ') + blocker;
        }
        else
        {
          result.deferred = true;
          result.errorMessage = blocker;
          result.sessionGc.errorMessage = blocker;
          result.continuation.retiredComplete = false;
          result.continuation.retainedBlocker.clear();
        }
        break;
      }
      if (quantum.elapsed() >= quantumMs)
        break;
    }
    if (!request.context.cancellationRequested())
    {
      if (result.sessionGc.attempted)
        result.after = metrics();
      if (!result.after.available)
        throw std::runtime_error(result.after.errorMessage.toStdString());
      result.reclamationPending = result.after.freelistPages > 0
                                  || result.continuation.vacuumCheckpointPending;
      result.compactionRecommended = request.dedicated && request.allowCompaction
        && result.continuation.gcComplete
        && (result.after.autoVacuumMode != 2
            || result.after.reclaimableBytes >= kStorageMaterialReclaimBytes);
      const bool reclamationDue = result.continuation.gcComplete
        || (request.dedicated && result.continuation.eligibleSweepExhausted);
      if (!result.compactionRecommended && result.after.autoVacuumMode == 2
          && result.reclamationPending
          && ((request.dedicated && reclamationDue) || automaticVacuumSlice))
      {
        DatabaseManager::IncrementalVacuumOptions vacuumOptions;
        // The whole vacuum step is one writer hold, so it stays short.
        vacuumOptions.maximumElapsedMs = request.dedicated ? 0 : 100;
        vacuumOptions.cancellationToken = request.context.cancellationToken.get();
        vacuumOptions.checkpointOnly = result.continuation.vacuumCheckpointPending;
        vacuumOptions.maximumPagesCap = request.dedicated ? 16'384 : 4'096;
        vacuumOptions.maximumBytes = request.dedicated
                                       ? (64LL * 1024LL * 1024LL)
                                       : (16LL * 1024LL * 1024LL);
        result.vacuum = request.writeCoordinator->execute(
          [databasePath, maximumPages, vacuumOptions](QSqlDatabase& database) {
            if (normalizePathForCompare(database.databaseName())
                != normalizePathForCompare(databasePath))
              throw std::runtime_error("The storage-maintenance database changed.");
            QString error;
            if (!DurableScanState::maintainCleanupStorageReserve(
                  databasePath, kIdleCleanupGrowthBytes, nullptr, &error))
              throw std::runtime_error(error.toStdString());
            return DatabaseManager::incrementalVacuumAtSafeBoundary(
              database, maximumPages, vacuumOptions);
          }, request.context.cancellationToken);
        if (result.vacuum.attempted && result.vacuum.startedAtMs > 0
            && !vacuumOptions.checkpointOnly)
          result.continuation.lastVacuumMs = result.vacuum.startedAtMs;
        result.continuation.vacuumCheckpointPending = result.vacuum.checkpointPending;
        result.cancelled = result.vacuum.cancelled;
        if (result.cancelled || request.context.cancellationRequested())
        {
          result.cancelled = true;
          result.moreRemaining = true;
          result.errorMessage = QStringLiteral("Storage optimization was cancelled.");
          return finishSlice();
        }
        result.after = metrics();
        if (!result.after.available)
          throw std::runtime_error(result.after.errorMessage.toStdString());
        result.reclamationPending = result.after.freelistPages > 0
                                    || result.continuation.vacuumCheckpointPending;
        if (!result.vacuum.errorMessage.isEmpty())
        {
          result.deferred = true;
          result.errorMessage = result.vacuum.errorMessage;
        }
        else if (result.reclamationPending && !result.vacuum.yielded
                 && !vacuumOptions.checkpointOnly
                 && (!result.vacuum.completed
                     || result.vacuum.freelistPagesAfter >= result.vacuum.freelistPagesBefore))
        {
          result.deferred = true;
          result.errorMessage = QStringLiteral("Space reclamation made no progress; retained pages will be retried later.");
        }
      }
      // A cache without incremental auto-vacuum cannot shrink in place; only
      // explicit Optimize may request its validated replacement.
      if (!request.dedicated && result.after.autoVacuumMode != 2)
        result.reclamationPending = false;
      if (request.dedicated && result.continuation.eligibleSweepExhausted)
      {
        result.sessionGc.moreRemaining = true;
        result.sessionGc.errorMessage = result.continuation.retainedBlocker;
        // Reusable pages do not belong to the held frontier. Return them in
        // bounded steps before reporting the partial/held outcome. Do not
        // repeat the eligibility sweep on every reclamation-only slice.
        if (!result.reclamationPending || result.after.autoVacuumMode != 2 || result.deferred)
        {
          result.deferred = true;
          if (result.reclamationPending && result.after.autoVacuumMode != 2)
            result.errorMessage = QStringLiteral("Incremental space reclamation is unavailable for this cache.");
          if (result.errorMessage.isEmpty())
            result.errorMessage = result.continuation.retainedBlocker;
          else if (!result.continuation.retainedBlocker.isEmpty())
            result.errorMessage = result.continuation.retainedBlocker + QLatin1Char(' ')
                                  + result.errorMessage;
        }
      }
    }
  }
  catch (const DbWriteCoordinator::Cancelled&)
  {
    result.cancelled = true;
    result.errorMessage = QStringLiteral("Storage optimization was cancelled.");
    result.moreRemaining = true;
    return finishSlice();
  }
  catch (const std::exception& error)
  {
    result.errorMessage = QString::fromUtf8(error.what());
    if (request.dedicated && result.continuation.eligibleSweepExhausted
        && !result.continuation.retainedBlocker.isEmpty())
      result.errorMessage = result.continuation.retainedBlocker + QLatin1Char(' ')
                            + result.errorMessage;
    result.deferred = true;
    result.moreRemaining = !result.continuation.gcComplete || result.reclamationPending;
    return finishSlice();
  }

  if (request.context.cancellationRequested() || result.cancelled)
  {
    result.cancelled = true;
    result.errorMessage = QStringLiteral("Storage optimization was cancelled.");
    result.moreRemaining = true;
    return finishSlice();
  }
  result.moreRemaining = !result.continuation.gcComplete || result.reclamationPending;
  if (!request.dedicated && result.continuation.gcComplete && result.reclamationPending
      && !result.continuation.vacuumCheckpointPending
      && result.continuation.lastVacuumMs > 0)
    result.nextDelayMs = qMax<qint64>(
      0, 1'000 - (QDateTime::currentMSecsSinceEpoch() - result.continuation.lastVacuumMs));
  result.success = result.errorMessage.isEmpty();
  if (result.compactionRecommended)
    result.compactionRecommendation = QStringLiteral("Compacting");
  return finishSlice();
}
