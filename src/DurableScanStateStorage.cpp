#include "DurableScanState.h"
#include "DurableScanStateInternal.h"
#include "PathUtils.h"

#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QHash>
#include <QtCore/QMutex>
#include <QtCore/QMutexLocker>
#include <QtCore/QScopeGuard>
#include <QtCore/QSet>
#include <QtCore/QStorageInfo>
#include <QtCore/QVariant>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <utility>

namespace dedup {
using namespace durable_scan_internal;

namespace {

std::atomic<qint64> configuredDatabaseFreeSpaceReserveBytes{kDatabaseFreeSpaceReserveBytes};

#ifdef FS_DEDUP_TESTING_STORAGE_RESERVE
thread_local std::optional<qint64> storageAvailableBytesForTesting;
#else
// A QStorageInfo probe costs several volume-management syscalls, and the
// discovery writer reserves space before every committed chunk.  A recent
// probe is reused only while its free space, debited by every growth estimate
// admitted since, still clears the requirement by a wide margin; near the
// threshold (or once the probe ages out) every call probes the volume again.
struct StorageProbeCache final
{
  QMutex mutex;
  QString directory;
  qint64 bytesAvailable = 0;
  qint64 debitedBytes = 0;
  qint64 probedAtMs = 0;
  bool valid = false;
};

constexpr qint64 kStorageProbeReuseWindowMs = 500;

constexpr qint64 kStorageProbeReuseMarginBytes = 1024LL * 1024LL * 1024LL;

StorageProbeCache& storageProbeCache()
{
  static StorageProbeCache cache;
  return cache;
}

qint64 storageProbeClockMs()
{
  static const QElapsedTimer clock = [] {
    QElapsedTimer started;
    started.start();
    return started;
  }();
  return clock.elapsed();
}
#endif

QString humanReadableStorageBytes(const qint64 bytes)
{
  constexpr qint64 kGiB = 1024LL * 1024LL * 1024LL;
  constexpr qint64 kMiB = 1024LL * 1024LL;
  const qint64 nonNegativeBytes = std::max<qint64>(0, bytes);
  if (nonNegativeBytes >= kGiB)
  {
    return QStringLiteral("%1 GiB")
      .arg(static_cast<double>(nonNegativeBytes) / static_cast<double>(kGiB), 0, 'f', 2);
  }
  return QStringLiteral("%1 MiB")
    .arg(static_cast<double>(nonNegativeBytes) / static_cast<double>(kMiB), 0, 'f', 0);
}

// Shortfalls round up so a deficit just under one unit never reads as
// "Free at least 0 MiB".
QString humanReadableStorageShortfall(const qint64 bytes)
{
  constexpr qint64 kGiB = 1024LL * 1024LL * 1024LL;
  constexpr qint64 kMiB = 1024LL * 1024LL;
  const qint64 nonNegativeBytes = std::max<qint64>(1, bytes);
  if (nonNegativeBytes >= kGiB)
  {
    const double hundredths = std::ceil(
      static_cast<double>(nonNegativeBytes) * 100.0 / static_cast<double>(kGiB));
    return QStringLiteral("%1 GiB").arg(hundredths / 100.0, 0, 'f', 2);
  }
  const qint64 mebibytes = nonNegativeBytes / kMiB + (nonNegativeBytes % kMiB != 0 ? 1 : 0);
  return QStringLiteral("%1 MiB").arg(mebibytes);
}

qint64 saturatingAddNonNegative(const qint64 left, const qint64 right)
{
  const qint64 boundedLeft = std::max<qint64>(0, left);
  const qint64 boundedRight = std::max<qint64>(0, right);
  return boundedRight > std::numeric_limits<qint64>::max() - boundedLeft
           ? std::numeric_limits<qint64>::max()
           : boundedLeft + boundedRight;
}

qint64 rollingWalGrowthBytes(const qint64 candidates, const qint64 p95BytesPerRow)
{
  const qint64 rowBytes = saturatingMultiplyNonNegative(candidates, p95BytesPerRow);
  const qint64 tripled = saturatingMultiplyNonNegative(rowBytes, 3);
  const qint64 safetyScaled = tripled == std::numeric_limits<qint64>::max()
                                 ? tripled
                                 : tripled / 2 + tripled % 2;
  return std::max(kRollingWalMinimumGrowthBytes, safetyScaled);
}

bool checkpointWalFully(
  QSqlDatabase& database, const bool identifyPinnedReader, QString* errorMessage)
{
  QSqlQuery checkpoint(database);
  if (!checkpoint.exec(QStringLiteral("PRAGMA wal_checkpoint(PASSIVE)")) || !checkpoint.next())
  {
    return fail(
      checkpoint.lastError().text().isEmpty()
        ? QStringLiteral("The passive WAL checkpoint returned no status.")
        : checkpoint.lastError().text(),
      errorMessage);
  }
  const int busy = checkpoint.value(0).toInt();
  const qint64 logFrames = checkpoint.value(1).toLongLong();
  const qint64 checkpointedFrames = checkpoint.value(2).toLongLong();
  if (busy != 0 || checkpointedFrames < logFrames)
  {
    return fail(
      (identifyPinnedReader
         ? QStringLiteral(
             "The database WAL checkpoint is pinned by an active reader "
             "(busy=%1, log_frames=%2, checkpointed_frames=%3).")
         : QStringLiteral(
             "The database WAL checkpoint is blocked "
             "(busy=%1, log_frames=%2, checkpointed_frames=%3)."))
        .arg(busy)
        .arg(logFrames)
        .arg(checkpointedFrames),
      errorMessage);
  }
  checkpoint.finish();

  QSqlQuery truncate(database);
  if (!truncate.exec(QStringLiteral("PRAGMA wal_checkpoint(TRUNCATE)")) || !truncate.next())
  {
    return fail(
      truncate.lastError().text().isEmpty()
        ? QStringLiteral("The WAL truncate checkpoint returned no status.")
        : truncate.lastError().text(),
      errorMessage);
  }
  const int truncateBusy = truncate.value(0).toInt();
  const qint64 remainingFrames = truncate.value(1).toLongLong();
  const qint64 checkpointedByTruncate = truncate.value(2).toLongLong();
  if (truncateBusy != 0 || remainingFrames != 0)
  {
    return fail(
      QStringLiteral(
        "The database WAL could not be truncated "
        "(busy=%1, remaining_frames=%2, checkpointed_frames=%3).")
        .arg(truncateBusy)
        .arg(remainingFrames)
        .arg(checkpointedByTruncate),
      errorMessage);
  }
  return true;
}

[[nodiscard]] bool walCheckpointIndicatesReaderContention(const QString& errorMessage)
{
  // SQLite reports the same reader-boundary condition in two ways.  An
  // ordinary WAL reader returns the checkpoint busy tuple, while a shared-
  // cache cursor on the writer connection can surface SQLITE_LOCKED/BUSY as
  // text before that tuple is available.  Both are safe, bounded retry cases.
  return errorMessage.contains(QStringLiteral("pinned"), Qt::CaseInsensitive)
         || errorMessage.contains(QStringLiteral("locked"), Qt::CaseInsensitive)
         || errorMessage.contains(QStringLiteral("busy"), Qt::CaseInsensitive);
}

struct StorageAdmission final
{
  bool volumeReady = true;
  qint64 required = 0;
  qint64 available = std::numeric_limits<qint64>::max();

  [[nodiscard]] bool admitted() const noexcept { return volumeReady && available >= required; }
};

// Probes free space on the database volume and checks that `growthBytes`
// can be written while keeping `floorBytes` free. The probe cache is shared
// by every caller, so a scan and an idle cleanup debit the same estimate.
StorageAdmission admitStorageGrowth(
  [[maybe_unused]] const QString& databasePath, const qint64 growthBytes, const qint64 floorBytes)
{
  StorageAdmission admission;
#ifdef FS_DEDUP_TESTING_STORAGE_RESERVE
  if (!storageAvailableBytesForTesting)
    return admission;
  if (*storageAvailableBytesForTesting < 0)
  {
    admission.volumeReady = false;
    return admission;
  }
#endif
  const qint64 nonNegativeGrowth = std::max<qint64>(0, growthBytes);
  admission.required = saturatingAdd(floorBytes, nonNegativeGrowth);
#ifdef FS_DEDUP_TESTING_STORAGE_RESERVE
  admission.available = *storageAvailableBytesForTesting;
#else
  const QString databaseDirectory = QFileInfo(databasePath).absolutePath();
  StorageProbeCache& probeCache = storageProbeCache();
  {
    QMutexLocker locker(&probeCache.mutex);
    const qint64 cachedAvailable = probeCache.bytesAvailable - probeCache.debitedBytes;
    if (
      probeCache.valid && probeCache.directory == databaseDirectory
      && storageProbeClockMs() - probeCache.probedAtMs < kStorageProbeReuseWindowMs
      && admission.required <= std::numeric_limits<qint64>::max() - kStorageProbeReuseMarginBytes
      && cachedAvailable >= admission.required + kStorageProbeReuseMarginBytes)
    {
      probeCache.debitedBytes += nonNegativeGrowth;
      admission.available = cachedAvailable;
      return admission;
    }
  }
  QStorageInfo storage(databaseDirectory);
  storage.refresh();
  if (!storage.isValid() || !storage.isReady())
  {
    QMutexLocker locker(&probeCache.mutex);
    probeCache.valid = false;
    admission.volumeReady = false;
    return admission;
  }
  admission.available = storage.bytesAvailable();
  {
    QMutexLocker locker(&probeCache.mutex);
    probeCache.directory = databaseDirectory;
    probeCache.bytesAvailable = admission.available;
    probeCache.debitedBytes = nonNegativeGrowth;
    probeCache.probedAtMs = storageProbeClockMs();
    probeCache.valid = true;
  }
#endif
  return admission;
}

}  // namespace

QVector<CacheValidationRequeueItem> DurableScanState::leaseCacheValidationRequeue(
  QSqlDatabase& database, const int maximumCount, QString* errorMessage)
{
  QVector<CacheValidationRequeueItem> result;
  if (maximumCount <= 0)
  {
    fail(QStringLiteral("The cache-validation requeue lease limit is invalid."), errorMessage);
    return result;
  }
  const int boundedMaximum = qMin(maximumCount, kDiscoveryFileCommitBatchSize);
  if (!database.transaction())
  {
    fail(database.lastError().text(), errorMessage);
    return result;
  }
  const auto rollbackLease = [&](const QString& message) {
    database.rollback();
    result.clear();
    fail(message, errorMessage);
    return result;
  };

  QSqlQuery select(database);
  if (!select.prepare(QStringLiteral(
        "SELECT path_key,path,reason,attempt_count FROM cache_validation_requeue "
        "WHERE state=0 ORDER BY queued_ms,path_key LIMIT ?")))
  {
    return rollbackLease(select.lastError().text());
  }
  select.bindValue(0, boundedMaximum);
  if (!select.exec())
  {
    return rollbackLease(select.lastError().text());
  }
  while (select.next())
  {
    CacheValidationRequeueItem item{
      .pathKey = select.value(0).toByteArray(),
      .path = select.value(1).toString(),
      .reason = select.value(2).toInt(),
      .attemptCount = select.value(3).toInt(),
    };
    if (item.pathKey.isEmpty() || item.path.isEmpty())
    {
      return rollbackLease(QStringLiteral(
        "The cache-validation requeue contains an invalid locator."));
    }
    result.push_back(std::move(item));
  }
  select.finish();

  QSqlQuery lease(database);
  if (!lease.prepare(QStringLiteral(
        "UPDATE cache_validation_requeue SET state=1,attempt_count=attempt_count+1,"
        "last_error='' WHERE path_key=? AND state=0")))
  {
    return rollbackLease(lease.lastError().text());
  }
  for (const CacheValidationRequeueItem& item : std::as_const(result))
  {
    lease.bindValue(0, item.pathKey);
    if (!lease.exec() || lease.numRowsAffected() != 1)
    {
      return rollbackLease(
        lease.lastError().text().isEmpty()
          ? QStringLiteral("A cache-validation requeue lease changed concurrently.")
          : lease.lastError().text());
    }
    lease.finish();
  }
  if (!database.commit())
  {
    return rollbackLease(database.lastError().text());
  }
  return result;
}

bool DurableScanState::beginCacheValidationRequeueOperation(
  QSqlDatabase& database, QString* errorMessage)
{
  QSqlQuery retry(database);
  if (!retry.exec(QStringLiteral(
        "UPDATE cache_validation_requeue SET state=0 WHERE state=2")))
  {
    return fail(retry, errorMessage);
  }
  return true;
}

bool DurableScanState::finishCacheValidationRequeue(
  QSqlDatabase& database,
  const QVector<QByteArray>& acceptedPathKeys,
  const QVector<QByteArray>& rejectedPathKeys,
  const QString& rejectionReason,
  QString* errorMessage,
  const bool manageTransaction)
{
  QSet<QByteArray> allKeys;
  allKeys.reserve(acceptedPathKeys.size() + rejectedPathKeys.size());
  const auto collect = [&](const QVector<QByteArray>& keys) {
    for (const QByteArray& key : keys)
    {
      if (key.isEmpty() || allKeys.contains(key))
      {
        return false;
      }
      allKeys.insert(key);
    }
    return true;
  };
  if (!collect(acceptedPathKeys) || !collect(rejectedPathKeys))
  {
    return fail(
      QStringLiteral("Cache-validation completion keys must be non-empty and distinct."),
      errorMessage);
  }
  if (allKeys.isEmpty())
  {
    return true;
  }
  if (manageTransaction && !database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }
  const auto failCompletion = [&](const QString& message) {
    if (manageTransaction)
    {
      database.rollback();
    }
    return fail(message, errorMessage);
  };

  QSqlQuery remove(database);
  if (!remove.prepare(QStringLiteral(
        "DELETE FROM cache_validation_requeue WHERE path_key=? AND state=1")))
  {
    return failCompletion(remove.lastError().text());
  }
  QSqlQuery clearFinding(database);
  if (!clearFinding.prepare(QStringLiteral(
        "DELETE FROM cache_validation_findings WHERE path_key=?")))
  {
    return failCompletion(clearFinding.lastError().text());
  }
  for (const QByteArray& key : acceptedPathKeys)
  {
    remove.bindValue(0, key);
    if (!remove.exec() || remove.numRowsAffected() != 1)
    {
      return failCompletion(
        remove.lastError().text().isEmpty()
          ? QStringLiteral("An accepted cache-validation lease is no longer current.")
          : remove.lastError().text());
    }
    remove.finish();
    clearFinding.bindValue(0, key);
    if (!clearFinding.exec())
    {
      return failCompletion(clearFinding.lastError().text());
    }
    clearFinding.finish();
  }

  QSqlQuery reject(database);
  if (!reject.prepare(QStringLiteral(
        "UPDATE cache_validation_requeue SET state=2,last_error=? "
        "WHERE path_key=? AND state=1")))
  {
    return failCompletion(reject.lastError().text());
  }
  const QString exactRejection = rejectionReason.isEmpty()
                                   ? QStringLiteral("Fresh validation rejected the changed path.")
                                   : rejectionReason;
  for (const QByteArray& key : rejectedPathKeys)
  {
    reject.bindValue(0, exactRejection);
    reject.bindValue(1, key);
    if (!reject.exec() || reject.numRowsAffected() != 1)
    {
      return failCompletion(
        reject.lastError().text().isEmpty()
          ? QStringLiteral("A rejected cache-validation lease is no longer current.")
          : reject.lastError().text());
    }
    reject.finish();
  }
  if (manageTransaction && !database.commit())
  {
    return rollback(database, database.lastError().text(), errorMessage);
  }
  return true;
}

bool DurableScanState::returnCacheValidationRequeue(
  QSqlDatabase& database,
  const QVector<QByteArray>& leasedPathKeys,
  QString* errorMessage)
{
  QSet<QByteArray> uniqueKeys;
  uniqueKeys.reserve(leasedPathKeys.size());
  for (const QByteArray& key : leasedPathKeys)
  {
    if (key.isEmpty())
    {
      return fail(QStringLiteral("A cache-validation return key is empty."), errorMessage);
    }
    uniqueKeys.insert(key);
  }
  if (uniqueKeys.isEmpty())
  {
    return true;
  }
  if (!database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }
  QSqlQuery release(database);
  if (!release.prepare(QStringLiteral(
        "UPDATE cache_validation_requeue SET state=0,last_error='' "
        "WHERE path_key=? AND state=1")))
  {
    return rollback(database, release, errorMessage);
  }
  for (const QByteArray& key : std::as_const(uniqueKeys))
  {
    release.bindValue(0, key);
    if (!release.exec())
    {
      return rollback(database, release, errorMessage);
    }
    release.finish();
  }
  if (!database.commit())
  {
    return rollback(database, database.lastError().text(), errorMessage);
  }
  return true;
}

bool DurableScanState::clearCacheValidationArtifacts(
  QSqlDatabase& database,
  const QVector<QByteArray>& exactPathKeys,
  QString* errorMessage,
  const bool manageTransaction)
{
  QSet<QByteArray> uniqueKeys;
  uniqueKeys.reserve(exactPathKeys.size());
  for (const QByteArray& key : exactPathKeys)
  {
    if (key.isEmpty())
    {
      return fail(QStringLiteral("A cache-validation cleanup key is empty."), errorMessage);
    }
    uniqueKeys.insert(key);
  }
  if (uniqueKeys.isEmpty())
  {
    return true;
  }
  if (manageTransaction && !database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }
  const auto failCleanup = [&](const QSqlQuery& query) {
    if (manageTransaction)
    {
      database.rollback();
    }
    return fail(query, errorMessage);
  };
  QSqlQuery finding(database);
  QSqlQuery requeue(database);
  if (!finding.prepare(QStringLiteral(
        "DELETE FROM cache_validation_findings WHERE path_key=?")))
  {
    return failCleanup(finding);
  }
  if (!requeue.prepare(QStringLiteral(
        "DELETE FROM cache_validation_requeue WHERE path_key=?")))
  {
    return failCleanup(requeue);
  }
  for (const QByteArray& key : std::as_const(uniqueKeys))
  {
    finding.bindValue(0, key);
    if (!finding.exec())
    {
      return failCleanup(finding);
    }
    finding.finish();
    requeue.bindValue(0, key);
    if (!requeue.exec())
    {
      return failCleanup(requeue);
    }
    requeue.finish();
  }
  if (manageTransaction && !database.commit())
  {
    return rollback(database, database.lastError().text(), errorMessage);
  }
  return true;
}

bool DurableScanState::completeSession(
  QSqlDatabase& database,
  const qint64 sessionId,
  QString* errorMessage,
  const bool manageTransaction)
{
  if (manageTransaction && !database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }
  const auto failCompletion = [&](const QString& message) {
    if (manageTransaction)
    {
      database.rollback();
    }
    return fail(message, errorMessage);
  };
  const auto cloud = cloudPendingSummary(database, sessionId, errorMessage);
  if (!cloud.has_value())
    return failCompletion(QStringLiteral("Cloud discovery state could not be read."));
  if (cloud->files > 0 || cloud->directories > 0)
    return failCompletion(QStringLiteral("Cloud work remains pending (files=%1, directories=%2).")
      .arg(cloud->files).arg(cloud->directories));
  QSqlQuery pending(database);
  pending.prepare(QStringLiteral(
    "SELECT "
    "(SELECT COUNT(*) FROM scan_discovery_dirs "
    "WHERE session_id = ? AND (state <> 3 OR error <> '')), "
    "(SELECT COUNT(*) FROM scan_directory_completion_queue WHERE session_id = ?), "
    "(SELECT COUNT(*) FROM scan_discovery_files WHERE session_id = ? AND state IN (0, 1)) + "
    "(SELECT COUNT(*) FROM scan_discovery_file_spool WHERE session_id = ?), "
    "(SELECT COUNT(*) FROM scan_change_queue WHERE session_id = ? AND state = 0), "
    "(SELECT COUNT(*) FROM scan_discovery_journal_candidates "
    "WHERE session_id = ? AND state IN (0, 1)), "
    "(SELECT COUNT(*) FROM scan_discovery_volumes WHERE session_id = ? AND ("
    "(journal_supported = 1 AND (fence_usn = 0 OR cursor_usn <> fence_usn)) "
    "OR (journal_supported = 0 AND state <> 3))) + "
    "(SELECT COUNT(*) FROM scan_discovery_volume_deferrals "
    "WHERE session_id = ? AND is_deferred = 1), "
    "(SELECT COUNT(*) FROM scan_directory_issues "
    "WHERE session_id = ? AND resolution = 0), "
    "(SELECT COUNT(*) FROM scan_discovery_files "
    "WHERE session_id = ? AND state IN (2, 3))"));
  pending.bindValue(0, sessionId);
  pending.bindValue(1, sessionId);
  pending.bindValue(2, sessionId);
  pending.bindValue(3, sessionId);
  pending.bindValue(4, sessionId);
  pending.bindValue(5, sessionId);
  pending.bindValue(6, sessionId);
  pending.bindValue(7, sessionId);
  pending.bindValue(8, sessionId);
  pending.bindValue(9, sessionId);
  if (!pending.exec() || !pending.next())
  {
    return failCompletion(pending.lastError().text());
  }
  const qint64 pendingDirectories = pending.value(0).toLongLong();
  const qint64 pendingCompletions = pending.value(1).toLongLong();
  const qint64 pendingFiles = pending.value(2).toLongLong();
  const qint64 pendingChanges = pending.value(3).toLongLong();
  const qint64 pendingJournalCandidates = pending.value(4).toLongLong();
  const qint64 pendingVolumes = pending.value(5).toLongLong();
  const qint64 unresolvedDirectoryIssues = pending.value(6).toLongLong();
  const qint64 completedCandidateLowerBound =
    qMax<qint64>(0, pending.value(7).toLongLong());
  if (
    pendingDirectories != 0 || pendingCompletions != 0 || pendingFiles != 0
    || pendingChanges != 0 || pendingJournalCandidates != 0 || pendingVolumes != 0
    || unresolvedDirectoryIssues != 0)
  {
    return failCompletion(
      QStringLiteral(
        "Discovery work remains pending (directories=%1, completion_queue=%2, files=%3, "
        "changes=%4, journal_candidates=%5, volumes=%6, "
        "unresolved_directory_issues=%7).")
        .arg(pendingDirectories)
        .arg(pendingCompletions)
        .arg(pendingFiles)
        .arg(pendingChanges)
        .arg(pendingJournalCandidates)
        .arg(pendingVolumes)
        .arg(unresolvedDirectoryIssues));
  }
  const qint64 timestamp = nowMs();
  QSqlQuery retainCompletedLowerBound(database);
  if (!retainCompletedLowerBound.prepare(QStringLiteral(
        "UPDATE scan_discovery_sessions SET discovered_candidates=MAX("
        "discovered_candidates,?),updated_ms=? WHERE id=? AND state<>6")))
  {
    return failCompletion(retainCompletedLowerBound.lastError().text());
  }
  retainCompletedLowerBound.bindValue(0, completedCandidateLowerBound);
  retainCompletedLowerBound.bindValue(1, timestamp);
  retainCompletedLowerBound.bindValue(2, sessionId);
  if (!retainCompletedLowerBound.exec() || retainCompletedLowerBound.numRowsAffected() != 1)
  {
    return failCompletion(
      retainCompletedLowerBound.lastError().text().isEmpty()
        ? QStringLiteral("The candidate-plan completed lower bound could not be retained.")
        : retainCompletedLowerBound.lastError().text());
  }
  QSqlQuery complete(database);
  complete.prepare(QStringLiteral(
    "UPDATE scan_discovery_sessions SET state = 5, coverage_state = 1, completed_ms = ?, "
    "updated_ms = ?, error = '' WHERE id = ? AND state <> 6"));
  complete.bindValue(0, timestamp);
  complete.bindValue(1, timestamp);
  complete.bindValue(2, sessionId);
  if (!complete.exec() || complete.numRowsAffected() != 1)
  {
    return failCompletion(complete.lastError().text());
  }
  if (manageTransaction && !database.commit())
  {
    return rollback(database, database.lastError().text(), errorMessage);
  }
  return true;
}

std::optional<SuccessfulFilePrunePageResult> DurableScanState::pruneSuccessfulFileWorkPage(
  QSqlDatabase& database, const qint64 sessionId, const int expectedGeneration,
  const qint64 targetDirectoryId, SuccessfulFilePruneCursor& cursor, QString* errorMessage,
  const int maxDirectories, const int maxFiles)
{
  if (sessionId <= 0 || expectedGeneration <= 0 || targetDirectoryId < 0)
  {
    fail(QStringLiteral("The successful-file cleanup identity is invalid."), errorMessage);
    return std::nullopt;
  }
  const int effectiveMaxDirectories = std::clamp(maxDirectories, 1, 1024);
  const int effectiveMaxFiles = std::clamp(maxFiles, 1, 8192);
  if (!database.transaction())
  {
    fail(database.lastError().text(), errorMessage);
    return std::nullopt;
  }
  SuccessfulFilePruneCursor next = cursor;
  SuccessfulFilePrunePageResult result;
  const auto abort = [&]() -> std::optional<SuccessfulFilePrunePageResult> {
    database.rollback();
    return std::nullopt;
  };
  const auto commit = [&]() -> std::optional<SuccessfulFilePrunePageResult> {
    result.moreRemaining = !next.complete;
    if (!database.commit())
    {
      fail(database.lastError().text(), errorMessage);
      return abort();
    }
    cursor = next;
    return result;
  };
  QSqlQuery session(database);
  session.prepare(QStringLiteral(
    "SELECT state,generation,candidate_count_valid,unique_checked_count_valid "
    "FROM scan_discovery_sessions WHERE id=?"));
  session.bindValue(0, sessionId);
  if (!session.exec())
  {
    fail(session, errorMessage);
    return abort();
  }
  if (!session.next())
  {
    if (session.lastError().isValid())
    {
      fail(session, errorMessage);
      return abort();
    }
    result.eligible = false;
    return commit();
  }
  result.eligible = session.value(0).toInt() < 5
    && session.value(1).toInt() == expectedGeneration
    && session.value(2).toBool() && session.value(3).toBool();
  session.finish();
  // Invalidated sessions still use terminal frontier rows for their
  // lower bound. Never reconstruct or silently weaken that proof here.
  if (!result.eligible || next.complete)
    return commit();

  const auto wal = databaseWalBytes(database, errorMessage);
  const auto compactCharge = compactGcWalBytesPerRow(database, errorMessage);
  if (!wal || !compactCharge)
    return abort();
  const qint64 walCap = std::min(saturatingAdd(*wal, kSupersededSessionGcWalBudgetBytes),
                               kMaximumWalBytesBeforePassiveCheckpoint);
  qint64 projectedWal = *wal;
  QElapsedTimer quantum;
  quantum.start();
  QSqlQuery nextDirectory(database);
  nextDirectory.prepare(QStringLiteral(
    "SELECT id FROM scan_discovery_dirs INDEXED BY idx_scan_discovery_dirs_frontier "
    "WHERE session_id=? AND state=3 AND id>? ORDER BY id LIMIT 1"));
  QSqlQuery directory(database);
  directory.prepare(QStringLiteral(
    "SELECT directory.relative_path,scope.locator FROM scan_discovery_dirs AS directory "
    "JOIN scan_discovery_scopes AS scope ON scope.session_id=directory.session_id "
    "AND scope.ordinal=directory.scope_ordinal AND scope.scope_kind=0 AND scope.enabled=1 "
    "AND scope.volume_key=directory.volume_key "
    "WHERE directory.id=? AND directory.session_id=? AND directory.state=3 "
    "AND directory.error='' AND directory.pending_file_jobs=0 "
    "AND NOT EXISTS(SELECT 1 FROM scan_discovery_files AS pending "
    "WHERE pending.directory_id=directory.id AND pending.state IN(0,1)) "
    "AND NOT EXISTS(SELECT 1 FROM scan_discovery_file_spool AS spool "
    "WHERE spool.session_id=directory.session_id AND spool.directory_id=directory.id) "
    "AND NOT EXISTS(SELECT 1 FROM scan_directory_completion_queue AS queue "
    "WHERE queue.directory_id=directory.id) "
    "AND NOT EXISTS(SELECT 1 FROM scan_discovery_cloud_work AS cloud "
    "WHERE cloud.directory_id=directory.id)"));
  QSqlQuery files(database);
  files.prepare(QStringLiteral(
    "SELECT file.id,file.path_key,file.leaf_name,file.leaf_key,(%1) "
    "FROM scan_discovery_files AS file INDEXED BY idx_scan_discovery_files_directory "
    "WHERE file.directory_id=? AND file.state=2 AND file.id>? "
    "AND file.session_id=? ORDER BY file.id LIMIT ?")
      .arg(compactGcFileRowPredicate(QStringLiteral("file"), true)));
  QSqlQuery scratch(database);
  if (!scratch.exec(QStringLiteral(
        "CREATE TEMP TABLE IF NOT EXISTS dedup_successful_file_prune_page("
        "id INTEGER PRIMARY KEY,prefix_id INTEGER NOT NULL,"
        "leaf_hash BLOB NOT NULL CHECK(length(leaf_hash)=16))")))
  {
    fail(scratch, errorMessage);
    return abort();
  }
  QSqlQuery proof(database);
  proof.prepare(QStringLiteral(
    "SELECT page.id FROM temp.dedup_successful_file_prune_page AS page "
    "CROSS JOIN scan_discovery_candidate_membership AS membership "
    "WHERE membership.session_id=? AND membership.prefix_id=page.prefix_id "
    "AND membership.leaf_hash=page.leaf_hash "
    "AND membership.plan_generation=? AND membership.checked_generation=? "
    "AND NOT EXISTS(SELECT 1 FROM scan_discovery_journal_materialization_dispositions "
    "WHERE session_id=? AND candidate_kind=0 AND candidate_id>0 AND candidate_id=page.id) "
    "AND NOT EXISTS(SELECT 1 FROM scan_discovery_cloud_work WHERE file_id=page.id)"));
  MembershipPrefixCache prefixCache;
  const auto finishDirectory = [&]() {
    next.afterDirectoryId = next.directoryId;
    next.directoryId = 0;
    next.afterFileId = 0;
    if (targetDirectoryId > 0)
      next.complete = true;
  };
  while (!next.complete && result.directoriesExamined < effectiveMaxDirectories
         && result.filesExamined < effectiveMaxFiles)
  {
    if (result.directoriesExamined > 0 && quantum.elapsed() >= kGcWriterQuantumMs)
      break;
    if (next.directoryId == 0)
    {
      if (targetDirectoryId > 0)
        next.directoryId = targetDirectoryId;
      else
      {
        nextDirectory.bindValue(0, sessionId);
        nextDirectory.bindValue(1, next.afterDirectoryId);
        if (!nextDirectory.exec())
        {
          fail(nextDirectory, errorMessage);
          return abort();
        }
        if (!nextDirectory.next())
        {
          if (nextDirectory.lastError().isValid())
          {
            fail(nextDirectory, errorMessage);
            return abort();
          }
          next.complete = true;
          break;
        }
        next.directoryId = nextDirectory.value(0).toLongLong();
        nextDirectory.finish();
      }
    }
    // The raw state-3 seek is bounded before any eligibility predicate. A
    // long run of rejected directories therefore cannot hide an unbounded scan.
    ++result.directoriesExamined;
    directory.bindValue(0, next.directoryId);
    directory.bindValue(1, sessionId);
    if (!directory.exec())
    {
      fail(directory, errorMessage);
      return abort();
    }
    if (!directory.next())
    {
      if (directory.lastError().isValid())
      {
        fail(directory, errorMessage);
        return abort();
      }
      directory.finish();
      finishDirectory();
      continue;
    }
    const QString directoryPath = directory.value(0).toString();
    const QString scopeLocator = directory.value(1).toString();
    directory.finish();
    const int limit = static_cast<int>(
      std::min<qint64>(256, effectiveMaxFiles - result.filesExamined));
    files.bindValue(0, next.directoryId);
    files.bindValue(1, next.afterFileId);
    files.bindValue(2, sessionId);
    files.bindValue(3, limit);
    if (!files.exec())
    {
      fail(files, errorMessage);
      return abort();
    }
    struct Candidate { qint64 id; QByteArray pathKey; QString leaf; QByteArray leafKey; bool compact; };
    QVector<Candidate> page;
    while (files.next())
      page.push_back({files.value(0).toLongLong(), files.value(1).toByteArray(),
                     files.value(2).toString(), files.value(3).toByteArray(), files.value(4).toBool()});
    if (files.lastError().isValid())
    {
      fail(files, errorMessage);
      return abort();
    }
    files.finish();
    result.filesExamined += page.size();
    if (!scratch.exec(QStringLiteral("DELETE FROM temp.dedup_successful_file_prune_page")))
    {
      fail(scratch, errorMessage);
      return abort();
    }
    struct ResolvedPruneKey final
    {
      qint64 id = 0;
      qint64 prefixId = 0;
      QByteArray leafHash;
    };
    QStringList values;
    QVector<ResolvedPruneKey> keys;
    keys.reserve(page.size());
    for (const Candidate& candidate : std::as_const(page))
    {
      QByteArray pathKey = candidate.pathKey;
      if ((!pathKey.isEmpty()
           || materializeCompactDiscoveryPath(directoryPath, scopeLocator, candidate.leaf,
                                               candidate.leafKey, nullptr, &pathKey))
          && !pathKey.isEmpty())
      {
        const CompactMembershipKeyParts parts =
          DurableScanState::compactMembershipKeyParts(pathKey);
        const std::optional<qint64> prefixId =
          lookupMembershipPrefixId(database, sessionId, parts.dirKey, prefixCache, errorMessage);
        if (!prefixId.has_value())
        {
          return abort();
        }
        if (*prefixId > 0)
        {
          values.push_back(QStringLiteral("(?,?,?)"));
          keys.push_back(ResolvedPruneKey{candidate.id, *prefixId, parts.leafHash});
        }
      }
    }
    QSet<qint64> proven;
    if (!keys.isEmpty())
    {
      QSqlQuery stage(database);
      stage.prepare(QStringLiteral(
                      "INSERT INTO temp.dedup_successful_file_prune_page("
                      "id,prefix_id,leaf_hash) VALUES")
                    + values.join(QLatin1Char(',')));
      int parameter = 0;
      for (const ResolvedPruneKey& key : std::as_const(keys))
      {
        stage.bindValue(parameter++, key.id);
        stage.bindValue(parameter++, key.prefixId);
        stage.bindValue(parameter++, key.leafHash);
      }
      if (!stage.exec())
      {
        fail(stage, errorMessage);
        return abort();
      }
      proof.bindValue(0, sessionId);
      proof.bindValue(1, expectedGeneration);
      proof.bindValue(2, expectedGeneration);
      proof.bindValue(3, sessionId);
      if (!proof.exec())
      {
        fail(proof, errorMessage);
        return abort();
      }
      while (proof.next())
        proven.insert(proof.value(0).toLongLong());
      if (proof.lastError().isValid())
      {
        fail(proof, errorMessage);
        return abort();
      }
      proof.finish();
    }
    QVector<qint64> deletable;
    bool budgetExhausted = false;
    for (const Candidate& candidate : std::as_const(page))
    {
      if (proven.contains(candidate.id))
      {
        const qint64 charge = candidate.compact ? *compactCharge : 1024LL * 1024LL;
        if (charge > walCap - projectedWal)
        {
          budgetExhausted = true;
          result.blockedByWal = result.rowsRemoved == 0 && deletable.isEmpty();
          break; // Do not advance past the first row that was not admitted.
        }
        projectedWal = saturatingAdd(projectedWal, charge);
        deletable.push_back(candidate.id);
      }
      // Protected candidates advance too; they must not pin this sweep in
      // front of unrelated successful work further along the directory.
      next.afterFileId = candidate.id;
    }
    qint64 removed = 0;
    if (!deletable.isEmpty() && !deleteSupersededSessionNumericPage(
          database, QStringLiteral("scan_discovery_files"), QStringLiteral("id"),
          sessionId, deletable, &removed, errorMessage))
      return abort();
    result.rowsRemoved += removed;
    if (budgetExhausted)
      break;
    if (page.size() < limit)
      finishDirectory();
  }
  return commit();
}

bool DurableScanState::pruneCompletedFrontier(
  QSqlDatabase& database,
  const qint64 sessionId,
  const int maximumRows,
  bool* moreRemaining,
  QString* errorMessage)
{
  if (moreRemaining != nullptr)
  {
    *moreRemaining = false;
  }
  if (maximumRows <= 0 || !database.transaction())
  {
    return maximumRows > 0
             ? fail(database.lastError().text(), errorMessage)
             : fail(QStringLiteral("The prune batch size must be positive."), errorMessage);
  }
  QSqlQuery completionQueue(database);
  completionQueue.prepare(QStringLiteral(
    "SELECT 1 FROM scan_directory_completion_queue WHERE session_id=? LIMIT 1"));
  completionQueue.bindValue(0, sessionId);
  if (!completionQueue.exec())
  {
    return rollback(database, completionQueue, errorMessage);
  }
  if (completionQueue.next())
  {
    if (moreRemaining != nullptr)
    {
      *moreRemaining = true;
    }
    if (!database.commit())
    {
      return rollback(database, database.lastError().text(), errorMessage);
    }
    return true;
  }
  // Membership is a plan proof while a session is active.  Once the durable
  // session is complete and its plan was closed successfully, it becomes
  // disposable state; retire it in the same bounded maintenance transaction
  // as the completed frontier instead of issuing an unbounded DELETE during a
  // scope/media/exclusion mutation.
  bool candidatePlanCleanupEligible = false;
  QSqlQuery planState(database);
  if (!planState.prepare(QStringLiteral(
        "SELECT state=5 AND candidate_plan_state=1 AND candidate_count_valid=1 "
        "FROM scan_discovery_sessions WHERE id=?")))
  {
    return rollback(database, planState, errorMessage);
  }
  planState.bindValue(0, sessionId);
  if (!planState.exec() || !planState.next())
  {
    return rollback(database, planState, errorMessage);
  }
  candidatePlanCleanupEligible = planState.value(0).toBool();
  QSqlQuery query(database);
  query.prepare(QStringLiteral(
    "DELETE FROM scan_discovery_files WHERE id IN ("
    "SELECT id FROM scan_discovery_files WHERE session_id = ? AND state IN (2, 3) "
    "ORDER BY id LIMIT ?)"));
  query.bindValue(0, sessionId);
  query.bindValue(1, maximumRows);
  if (!query.exec())
  {
    return rollback(database, query, errorMessage);
  }
  QSqlQuery directories(database);
  directories.prepare(QStringLiteral(
    "DELETE FROM scan_discovery_dirs WHERE id IN ("
    "SELECT d.id FROM scan_discovery_dirs AS d WHERE d.session_id = ? AND d.state = 3 "
    "AND NOT EXISTS(SELECT 1 FROM scan_discovery_files AS f WHERE f.directory_id = d.id) "
    "AND NOT EXISTS(SELECT 1 FROM scan_discovery_file_spool AS spool "
    "WHERE spool.session_id = d.session_id AND spool.directory_id = d.id) "
    "ORDER BY d.id LIMIT ?)"));
  directories.bindValue(0, sessionId);
  directories.bindValue(1, maximumRows);
  if (!directories.exec())
  {
    return rollback(database, directories, errorMessage);
  }
  QSqlQuery journalCandidates(database);
  if (!journalCandidates.prepare(QStringLiteral(
        "DELETE FROM scan_discovery_journal_candidates WHERE id IN ("
        "SELECT candidate.id FROM scan_discovery_journal_candidates AS candidate "
        "JOIN scan_discovery_sessions AS session ON session.id=candidate.session_id "
        "WHERE candidate.session_id=? AND candidate.state IN (2,3) "
        "AND session.state=5 AND session.candidate_plan_state=1 "
        "AND session.candidate_count_valid=1 ORDER BY candidate.id LIMIT ?)")))
  {
    return rollback(database, journalCandidates, errorMessage);
  }
  journalCandidates.bindValue(0, sessionId);
  journalCandidates.bindValue(1, maximumRows);
  if (!journalCandidates.exec())
  {
    return rollback(database, journalCandidates, errorMessage);
  }
  if (candidatePlanCleanupEligible)
  {
    const auto membershipPage = selectSupersededSessionMembershipPage(
      database, sessionId, 0, QByteArray{}, maximumRows, errorMessage);
    if (!membershipPage.has_value())
    {
      database.rollback();
      return false;
    }
    if (!membershipPage->isEmpty())
    {
      if (!deleteSupersededSessionMembershipPage(
            database, sessionId, *membershipPage, nullptr, errorMessage))
      {
        database.rollback();
        return false;
      }
    }
    else
    {
      const auto prefixPage = selectSupersededSessionMembershipPrefixPage(
        database, sessionId, 0, maximumRows, errorMessage);
      if (!prefixPage.has_value())
      {
        database.rollback();
        return false;
      }
      if (!prefixPage->isEmpty()
          && !deleteSupersededSessionMembershipPrefixPage(
            database, sessionId, *prefixPage, nullptr, errorMessage))
      {
        database.rollback();
        return false;
      }
    }
  }
  QSqlQuery remaining(database);
  remaining.prepare(QStringLiteral(
    "SELECT EXISTS(SELECT 1 FROM scan_discovery_files WHERE session_id = ? AND state IN (2, 3)) "
    "OR EXISTS(SELECT 1 FROM scan_discovery_file_spool WHERE session_id = ?) "
    "OR EXISTS(SELECT 1 FROM scan_discovery_dirs WHERE session_id = ? AND state = 3) "
    "OR EXISTS(SELECT 1 FROM scan_directory_completion_queue WHERE session_id = ?) "
    "OR (? AND EXISTS(SELECT 1 FROM scan_discovery_journal_candidates "
    "WHERE session_id = ? AND state IN (2, 3))) "
    "OR (? AND EXISTS(SELECT 1 FROM scan_discovery_candidate_membership "
    "WHERE session_id = ?)) "
    "OR (? AND EXISTS(SELECT 1 FROM scan_discovery_membership_prefixes "
    "WHERE session_id = ?))"));
  remaining.bindValue(0, sessionId);
  remaining.bindValue(1, sessionId);
  remaining.bindValue(2, sessionId);
  remaining.bindValue(3, sessionId);
  remaining.bindValue(4, candidatePlanCleanupEligible ? 1 : 0);
  remaining.bindValue(5, sessionId);
  remaining.bindValue(6, candidatePlanCleanupEligible ? 1 : 0);
  remaining.bindValue(7, sessionId);
  remaining.bindValue(8, candidatePlanCleanupEligible ? 1 : 0);
  remaining.bindValue(9, sessionId);
  if (!remaining.exec() || !remaining.next())
  {
    return rollback(database, remaining, errorMessage);
  }
  if (moreRemaining != nullptr)
  {
    *moreRemaining = remaining.value(0).toBool();
  }
  if (!database.commit())
  {
    return rollback(database, database.lastError().text(), errorMessage);
  }
  return true;
}

std::optional<SupersededSessionGcResult> DurableScanState::pruneCompletedSessionPage(
  QSqlDatabase& database, const qint64 sessionId, const int maximumRows,
  QString* errorMessage, const qint64 maximumWalBytes,
  SupersededSessionGcContinuation* continuation, const qint64 walGrowthBudgetBytes)
{
  if (sessionId <= 0 || maximumRows <= 0)
  {
    fail(QStringLiteral("The completed-frontier cleanup page is invalid."), errorMessage);
    return std::nullopt;
  }
  QElapsedTimer writerQuantum;
  writerQuantum.start();
  if (!database.transaction())
  {
    fail(database.lastError().text(), errorMessage);
    return std::nullopt;
  }
  const auto abort = [&]() -> std::optional<SupersededSessionGcResult> {
    database.rollback();
    return std::nullopt;
  };
  SupersededSessionGcContinuation sweep = continuation != nullptr
    ? *continuation : SupersededSessionGcContinuation{};
  if (sweep.completedSessionId != sessionId)
  {
    sweep.completedSessionId = sessionId;
    sweep.completedPhase = 0;
    sweep.completedDirectoryCursor = 0;
    sweep.completedDirectorySweepProgress = false;
    sweep.completedChangeVolumeCursor.clear();
    sweep.completedChangeAuditComplete = false;
  }
  qint64 initialWalBytes = 0;
  qint64 projectedWal = 0;
  SupersededSessionGcResult result;
  result.currentSessionId = sessionId;
  result.sessionId = sessionId;
  const auto commit = [&]() -> std::optional<SupersededSessionGcResult> {
    result.projectedWalGrowthBytes = std::max<qint64>(0, projectedWal - initialWalBytes);
    result.phase = sweep.completedPhase;
    result.cursor = sweep.completedDirectoryCursor;
    if (!database.commit())
    {
      fail(database.lastError().text(), errorMessage);
      return abort();
    }
    if (continuation != nullptr)
      *continuation = sweep;
    result.elapsedMs = writerQuantum.elapsed();
    return result;
  };
  QSqlQuery session(database);
  if (!session.prepare(QStringLiteral(
        "SELECT state,candidate_plan_state,candidate_count_valid "
        "FROM scan_discovery_sessions WHERE id=?")))
  {
    fail(session, errorMessage);
    return abort();
  }
  session.bindValue(0, sessionId);
  if (!session.exec() || !session.next())
  {
    fail(session, errorMessage);
    return abort();
  }
  const int state = session.value(0).toInt();
  const bool closedPlan = session.value(1).toInt() == 1 && session.value(2).toInt() == 1;
  session.finish();
  if (state != 5)
    return commit();
  if (!closedPlan)
  {
    result.moreRemaining = true;
    result.blockedByDependencies = true;
    return commit();
  }
  // A state-5 marker is not sufficient to justify destroying live ownership.
  // These are indexed existence probes, including the journal active-path
  // partial index; they do not scan/sort terminal frontier rows.
  QSqlQuery active(database);
  if (!active.prepare(completedSessionActiveWorkSql()))
  {
    fail(active, errorMessage);
    return abort();
  }
  for (int index = 0; index < 8; ++index)
    active.bindValue(index, sessionId);
  if (!active.exec() || !active.next())
  {
    fail(active, errorMessage);
    return abort();
  }
  const bool hasActiveRows = active.value(0).toBool();
  active.finish();
  if (hasActiveRows)
  {
    result.moreRemaining = true;
    result.blockedByDependencies = true;
    return commit();
  }
  // Change rows have no volume foreign key. Audit their distinct volume keys
  // with range seeks too, so an orphan pending queue cannot be mistaken for a
  // completed plan. Bound metadata work before starting any deletion.
  if (!sweep.completedChangeAuditComplete)
  {
    QSqlQuery nextVolume(database);
    QSqlQuery pendingChange(database);
    if (!nextVolume.prepare(QStringLiteral(
          "SELECT volume_key FROM scan_change_queue WHERE session_id=? AND volume_key>? "
          "ORDER BY volume_key LIMIT 1"))
        || !pendingChange.prepare(QStringLiteral(
          "SELECT 1 FROM scan_change_queue INDEXED BY idx_scan_change_queue_pending "
          "WHERE session_id=? AND volume_key=? AND state=0 LIMIT 1")))
    {
      fail(QStringLiteral("The completed journal queue audit could not be prepared."), errorMessage);
      return abort();
    }
    for (int index = 0; index < 64; ++index)
    {
      nextVolume.bindValue(0, sessionId);
      nextVolume.bindValue(1, sweep.completedChangeVolumeCursor.isEmpty()
                              ? QByteArray("", 0) : sweep.completedChangeVolumeCursor);
      if (!nextVolume.exec())
      {
        fail(nextVolume, errorMessage);
        return abort();
      }
      if (!nextVolume.next())
      {
        if (nextVolume.lastError().isValid())
        {
          fail(nextVolume, errorMessage);
          return abort();
        }
        sweep.completedChangeAuditComplete = true;
        break;
      }
      const QByteArray volume = nextVolume.value(0).toByteArray();
      nextVolume.finish();
      pendingChange.bindValue(0, sessionId);
      pendingChange.bindValue(1, volume);
      if (!pendingChange.exec())
      {
        fail(pendingChange, errorMessage);
        return abort();
      }
      const bool pending = pendingChange.next();
      if (pendingChange.lastError().isValid())
      {
        fail(pendingChange, errorMessage);
        return abort();
      }
      pendingChange.finish();
      if (pending)
      {
        result.moreRemaining = true;
        result.blockedByDependencies = true;
        return commit();
      }
      sweep.completedChangeVolumeCursor = volume;
    }
    if (!sweep.completedChangeAuditComplete)
    {
      result.moreRemaining = true;
      result.auditMoreRemaining = true;
      return commit();
    }
  }
  const auto wal = databaseWalBytes(database, errorMessage);
  if (!wal.has_value())
    return abort();
  const qint64 walCap = maximumWalBytes > 0 ? maximumWalBytes
    : std::min(saturatingAdd(*wal, gcWalGrowthBudget(walGrowthBudgetBytes)),
               kMaximumWalBytesBeforePassiveCheckpoint);
  initialWalBytes = *wal;
  projectedWal = initialWalBytes;
  const auto compactRowCharge = compactGcWalBytesPerRow(database, errorMessage);
  if (!compactRowCharge.has_value())
    return abort();
  const qint64 writerQuantumMs =
    walGrowthBudgetBytes > kSupersededSessionGcWalBudgetBytes ? kGcIdleWriterQuantumMs
                                                             : kGcWriterQuantumMs;
  int remaining = std::clamp(maximumRows, 1, kMaximumSupersededSessionGcRows);
  std::optional<bool> sessionHasCloudWork;
  std::optional<bool> sessionHasFiles;
  std::optional<bool> sessionHasSpool;
  std::optional<bool> sessionHasCompletionQueue;
  while (sweep.completedPhase < 4 && remaining > 0)
  {
    if (result.rowsRemoved > 0 && writerQuantum.elapsed() >= writerQuantumMs)
    {
      result.yieldedByTime = true;
      break;
    }
    const qint64 charge = sweep.completedPhase == 0 ? std::min(*compactRowCharge, 1024LL * 1024LL)
                         : sweep.completedPhase == 1 ? 32 * 1024
                         : sweep.completedPhase == 3 ? 16 * 1024 : 1024 * 1024;
    const int limit = static_cast<int>(std::clamp<qint64>(
      (walCap - projectedWal) / charge, 0, remaining));
    if (limit == 0)
    {
      result.blockedByWal = true;
      break;
    }
    qint64 removed = 0;
    int examined = 0;
    if (sweep.completedPhase == 0)
    {
      if (!sessionHasCloudWork.has_value())
      {
        sessionHasCloudWork = sessionTableHasRows(
          database, QStringLiteral("scan_discovery_cloud_work"), sessionId, errorMessage);
        if (!sessionHasCloudWork.has_value())
          return abort();
      }
      const auto page = selectBudgetedGcFilePage(
        database, QStringLiteral("scan_discovery_files"), sessionId, 0, remaining,
        std::max<qint64>(0, walCap - projectedWal), *compactRowCharge, errorMessage,
        *sessionHasCloudWork, false);
      if (!page.has_value())
        return abort();
      result.rowsExamined += page->rowsExamined;
      remaining -= static_cast<int>(page->rowsExamined);
      if (page->ids.isEmpty())
      {
        if (page->budgetExhausted)
        {
          result.blockedByWal = true;
          break;
        }
        sessionHasFiles = false;
        ++sweep.completedPhase;
        continue;
      }
      if (!deleteBudgetedGcFilePage(
            database, QStringLiteral("scan_discovery_files"), sessionId, *page, &removed,
            errorMessage))
        return abort();
      result.rowsRemoved += removed;
      result.compactRowsRemoved += page->compactRows;
      result.conservativeRowsRemoved += removed - page->compactRows;
      projectedWal = saturatingAdd(projectedWal, page->projectedWalBytes);
      if (page->budgetExhausted)
      {
        result.blockedByWal = true;
        break;
      }
      continue;
    }
    if (sweep.completedPhase == 1)
    {
      const auto page = selectGcDirectoryCandidates(
        database, sessionId, sweep.completedDirectoryCursor,
        std::min(limit, kGcDirectorySubpageRows), errorMessage, true);
      if (!page.has_value())
        return abort();
      if (page->isEmpty())
      {
        const auto first = selectGcDirectoryCandidates(database, sessionId, 0, 1, errorMessage, true);
        if (!first.has_value())
          return abort();
        if (first->isEmpty())
        {
          ++sweep.completedPhase;
          continue;
        }
        result.blockedByDependencies = !sweep.completedDirectorySweepProgress;
        sweep.completedDirectoryCursor = 0;
        sweep.completedDirectorySweepProgress = false;
        break; // Yield between full sweeps, including a no-progress blocker.
      }
      if (!sessionHasFiles.has_value())
      {
        sessionHasFiles = sessionTableHasRows(
          database, QStringLiteral("scan_discovery_files"), sessionId, errorMessage);
        if (!sessionHasFiles.has_value())
          return abort();
      }
      if (!sessionHasSpool.has_value())
      {
        sessionHasSpool = sessionTableHasRows(
          database, QStringLiteral("scan_discovery_file_spool"), sessionId, errorMessage);
        if (!sessionHasSpool.has_value())
          return abort();
      }
      if (!sessionHasCompletionQueue.has_value())
      {
        sessionHasCompletionQueue = sessionTableHasRows(
          database, QStringLiteral("scan_directory_completion_queue"), sessionId, errorMessage);
        if (!sessionHasCompletionQueue.has_value())
          return abort();
      }
      const auto deleted = deleteGcDeletableDirectories(
        database, sessionId, *page, errorMessage, true, *sessionHasFiles, *sessionHasSpool,
        *sessionHasCompletionQueue);
      if (!deleted.has_value())
        return abort();
      removed = *deleted;
      sweep.completedDirectoryCursor = page->constLast();
      sweep.completedDirectorySweepProgress = sweep.completedDirectorySweepProgress || removed > 0;
      examined = static_cast<int>(page->size());
    }
    else if (sweep.completedPhase == 3)
    {
      const auto page = selectSupersededSessionMembershipPage(
        database, sessionId, 0, QByteArray{}, limit, errorMessage);
      if (!page.has_value())
        return abort();
      if (!page->isEmpty())
      {
        if (!deleteSupersededSessionMembershipPage(
              database, sessionId, *page, &removed, errorMessage))
          return abort();
        examined = static_cast<int>(page->size());
      }
      else
      {
        const auto prefixPage = selectSupersededSessionMembershipPrefixPage(
          database, sessionId, 0, limit, errorMessage);
        if (!prefixPage.has_value())
          return abort();
        if (prefixPage->isEmpty())
        {
          ++sweep.completedPhase;
          continue;
        }
        if (!deleteSupersededSessionMembershipPrefixPage(
              database, sessionId, *prefixPage, &removed, errorMessage))
          return abort();
        examined = static_cast<int>(prefixPage->size());
      }
    }
    else
    {
      const QString table = sweep.completedPhase == 0 ? QStringLiteral("scan_discovery_files")
        : QStringLiteral("scan_discovery_journal_candidates");
      // Every candidate was proven terminal above. Starting at the first
      // remaining index entry keeps this bounded and restart-idempotent.
      const auto page = selectSupersededSessionNumericPage(
        database, table, QStringLiteral("id"), sessionId, 0, limit, {}, false, errorMessage);
      if (!page.has_value())
        return abort();
      if (page->isEmpty())
      {
        ++sweep.completedPhase;
        continue;
      }
      if (!deleteSupersededSessionNumericPage(
            database, table, QStringLiteral("id"), sessionId, *page, &removed, errorMessage))
        return abort();
      examined = static_cast<int>(page->size());
    }
    result.rowsRemoved += removed;
    result.rowsExamined += examined;
    remaining -= std::min(remaining, examined);
    projectedWal = saturatingAdd(projectedWal, saturatingMultiplyNonNegative(removed, charge));
  }
  result.reachedRowLimit = remaining <= 0 && sweep.completedPhase < 4;
  result.moreRemaining = sweep.completedPhase < 4;
  return commit();
}

bool DurableScanState::maintainStorageBounds(
  QSqlDatabase& database,
  const QString& databasePath,
  const qint64 estimatedGrowthBytes,
  qint64* requiredFreeBytes,
  QString* errorMessage)
{
  return maintainStorageReserve(
           databasePath, estimatedGrowthBytes, requiredFreeBytes, errorMessage)
          && maintainWalAtHeadBoundary(database, databasePath, errorMessage);
}

WalFileSizeResult DurableScanState::inspectWalFileSize(const QString& databasePath)
{
  WalFileSizeResult result;
  if (databasePath.isEmpty())
  {
    result.errorMessage = QStringLiteral("The database path is empty during WAL admission.");
    return result;
  }
  if (databasePath == QStringLiteral(":memory:")
      || databasePath.startsWith(QStringLiteral("file::memory:"), Qt::CaseInsensitive))
  {
    result.known = true;
    return result;
  }

  const QFileInfo databaseInfo(databasePath);
  if (!databaseInfo.exists() || !databaseInfo.isFile())
  {
    result.errorMessage = QStringLiteral(
      "The database file is unavailable while measuring its WAL.");
    return result;
  }

  const QString walPath = databasePath + QStringLiteral("-wal");
  QFileInfo walInfo(walPath);
  walInfo.refresh();
  if (!walInfo.exists())
  {
    result.known = true;
    return result;
  }
  if (!walInfo.isFile() || walInfo.isSymLink())
  {
    result.errorMessage = QStringLiteral(
      "The database WAL is not a regular sidecar file; storage admission stopped safely.");
    return result;
  }

  QFile wal(walPath);
  if (!wal.open(QIODevice::ReadOnly))
  {
    result.errorMessage = QStringLiteral(
                            "The database WAL size could not be verified: %1")
                            .arg(wal.errorString());
    return result;
  }
  const qint64 size = wal.size();
  wal.close();
  if (size < 0)
  {
    result.errorMessage = QStringLiteral(
      "The database WAL reported an invalid size; storage admission stopped safely.");
    return result;
  }
  result.known = true;
  result.bytes = size;
  return result;
}

RollingSlotResourceAdmission DurableScanState::evaluateRollingSlotAdmission(
  const qint64 currentWalBytes,
  const qint64 targetCandidatesPerSlot,
  const qint64 observedP95WalBytesPerRow,
  const qint64 observedP95CandidateBytes)
{
  RollingSlotResourceAdmission admission;
  admission.targetCandidatesPerSlot = std::max<qint64>(0, targetCandidatesPerSlot);
  admission.currentWalBytes = std::max<qint64>(0, currentWalBytes);
  admission.usedFallbackWalEstimate =
    observedP95WalBytesPerRow < kRollingWalFallbackBytesPerRow;
  admission.effectiveP95WalBytesPerRow = admission.usedFallbackWalEstimate
                                               ? kRollingWalFallbackBytesPerRow
                                               : observedP95WalBytesPerRow;
  admission.usedFallbackCandidateEstimate =
    observedP95CandidateBytes < kRollingCandidateFallbackBytes;
  admission.effectiveP95CandidateBytes = admission.usedFallbackCandidateEstimate
                                               ? kRollingCandidateFallbackBytes
                                               : observedP95CandidateBytes;
  admission.effectiveP95PersistedCandidateBytes = saturatingMultiplyNonNegative(
    admission.effectiveP95CandidateBytes, kRollingPersistedCandidateSafetyMultiplier);
  if (admission.targetCandidatesPerSlot <= 0)
  {
    return admission;
  }

  admission.predictedWalGrowthBytes = rollingWalGrowthBytes(
    admission.targetCandidatesPerSlot, admission.effectiveP95WalBytesPerRow);
  admission.predictedWalBytes = saturatingAddNonNegative(
    admission.currentWalBytes, admission.predictedWalGrowthBytes);
  const qint64 candidateBytesPerSlot = saturatingMultiplyNonNegative(
    admission.targetCandidatesPerSlot, admission.effectiveP95PersistedCandidateBytes);
  admission.predictedStagingGrowthBytes =
    saturatingMultiplyNonNegative(candidateBytesPerSlot, 2);
  admission.predictedPublicationGrowthBytes = candidateBytesPerSlot;
  admission.predictedMainDatabaseGrowthBytes = saturatingAddNonNegative(
    admission.predictedStagingGrowthBytes, admission.predictedPublicationGrowthBytes);
  admission.twoSlotStorageGrowthBytes =
    saturatingMultiplyNonNegative(admission.predictedWalGrowthBytes, 2);
  admission.projectedStorageGrowthBytes = saturatingAddNonNegative(
    admission.predictedMainDatabaseGrowthBytes, admission.twoSlotStorageGrowthBytes);
  admission.twoSlotMemoryBytes = saturatingMultiplyNonNegative(
    saturatingMultiplyNonNegative(
      admission.targetCandidatesPerSlot, admission.effectiveP95CandidateBytes),
    2);
  admission.fitsWalWithoutCheckpoint = admission.predictedWalBytes < kWalCheckpointWarningBytes;
  admission.fitsWalAfterCheckpoint =
    admission.predictedWalGrowthBytes < kWalCheckpointWarningBytes;
  admission.fitsMemoryBudget =
    admission.twoSlotMemoryBytes <= kRollingTwoSlotMemoryBudgetBytes;
  return admission;
}

bool DurableScanState::maintainRollingSlotStorageReserve(
  const QString& databasePath,
  const qint64 targetCandidatesPerSlot,
  const qint64 observedP95WalBytesPerRow,
  const qint64 observedP95CandidateBytes,
  const qint64 currentWalBytes,
  qint64* requiredFreeBytes,
  QString* errorMessage)
{
  const RollingSlotResourceAdmission admission = evaluateRollingSlotAdmission(
    currentWalBytes,
    targetCandidatesPerSlot,
    observedP95WalBytesPerRow,
    observedP95CandidateBytes);
  if (targetCandidatesPerSlot <= 0)
  {
    return fail(QStringLiteral("The rolling slot target must be positive."), errorMessage);
  }
  // A checkpoint can copy the uncheckpointed WAL into the main database while
  // the WAL file is still allocated. Reserve that temporary high-water in
  // addition to the main database, staging, publication, and both-slot WAL
  // projections before admitting more work.
  const qint64 checkpointAllowance = qMax<qint64>(0, currentWalBytes);
  const qint64 requiredGrowth = saturatingAddNonNegative(
    admission.projectedStorageGrowthBytes, checkpointAllowance);
  return maintainStorageReserve(
    databasePath, requiredGrowth, requiredFreeBytes, errorMessage);
}

RollingWalPreparationResult DurableScanState::prepareWalForRollingCommitDetailed(
  QSqlDatabase& database,
  const QString& databasePath,
  const qint64 targetCandidates,
  const qint64 observedP95WalBytesPerRow)
{
  RollingWalPreparationResult result;
  if (targetCandidates <= 0)
  {
    result.errorMessage = QStringLiteral("The rolling commit target must be positive.");
    return result;
  }

  WalFileSizeResult wal = inspectWalFileSize(databasePath);
  if (!wal.known)
  {
    result.errorMessage = wal.errorMessage;
    return result;
  }
  RollingSlotResourceAdmission evaluated = evaluateRollingSlotAdmission(
    wal.bytes,
    targetCandidates,
    observedP95WalBytesPerRow);
  result.admission = evaluated;
  if (!evaluated.fitsWalAfterCheckpoint)
  {
    result.errorMessage = QStringLiteral(
                           "Rolling slot target %1 predicts %2 of WAL growth, which cannot "
                           "remain below the %3 warning threshold even after a checkpoint.")
                           .arg(targetCandidates)
                           .arg(humanReadableStorageBytes(evaluated.predictedWalGrowthBytes))
                           .arg(humanReadableStorageBytes(kWalCheckpointWarningBytes));
    return result;
  }
  if (evaluated.fitsWalWithoutCheckpoint)
  {
    result.status = RollingWalPreparationStatus::Ready;
    return result;
  }
  QString checkpointError;
  if (!checkpointWalFully(database, true, &checkpointError))
  {
    result.errorMessage = checkpointError;
    // SQLite shared-cache readers can report SQLITE_LOCKED as
    // "database table is locked" instead of returning the normal nonzero
    // wal_checkpoint busy tuple.  It is the same retryable reader-boundary
    // condition: let the controller drain app readers and retry for the
    // bounded ten-second window rather than terminating a scan as generic
    // partial coverage on its first slot.
    const bool readerContention = walCheckpointIndicatesReaderContention(checkpointError);
    result.status = readerContention ? RollingWalPreparationStatus::PinnedReader
                                     : RollingWalPreparationStatus::Failed;
    return result;
  }

  wal = inspectWalFileSize(databasePath);
  if (!wal.known)
  {
    result.errorMessage = wal.errorMessage;
    return result;
  }
  const qint64 remainingWalBytes = wal.bytes;
  if (remainingWalBytes > kMaximumWalBytesBeforePassiveCheckpoint)
  {
    result.errorMessage = QStringLiteral(
                            "The database WAL remains %1 after a successful truncate checkpoint.")
                            .arg(humanReadableStorageBytes(remainingWalBytes));
    return result;
  }
  evaluated = evaluateRollingSlotAdmission(
    remainingWalBytes, targetCandidates, observedP95WalBytesPerRow);
  result.admission = evaluated;
  if (!evaluated.fitsWalWithoutCheckpoint)
  {
    result.errorMessage = QStringLiteral(
                           "The next rolling commit would reach %1 of WAL, above the %2 "
                           "admission threshold.")
                           .arg(humanReadableStorageBytes(evaluated.predictedWalBytes))
                           .arg(humanReadableStorageBytes(kWalCheckpointWarningBytes));
    return result;
  }
  result.status = RollingWalPreparationStatus::Ready;
  return result;
}

bool DurableScanState::prepareWalForRollingCommit(
  QSqlDatabase& database,
  const QString& databasePath,
  const qint64 targetCandidates,
  const qint64 observedP95WalBytesPerRow,
  RollingSlotResourceAdmission* admission,
  QString* errorMessage)
{
  const RollingWalPreparationResult result = prepareWalForRollingCommitDetailed(
    database, databasePath, targetCandidates, observedP95WalBytesPerRow);
  if (admission != nullptr)
  {
    *admission = result.admission;
  }
  if (errorMessage != nullptr)
  {
    *errorMessage = result.errorMessage;
  }
  return result.ready();
}

RollingStoragePressureReliefResult DurableScanState::relieveRollingSlotStoragePressure(
  QSqlDatabase& database,
  const QString& databasePath,
  const qint64 currentSessionId,
  const int maximumGcRows)
{
  RollingStoragePressureReliefResult result;
  if (currentSessionId <= 0)
  {
    result.errorMessage = QStringLiteral(
      "The current discovery session is required for bounded storage-pressure cleanup.");
    return result;
  }
  if (maximumGcRows <= 0)
  {
    result.errorMessage = QStringLiteral(
      "The storage-pressure garbage-collection batch must be positive.");
    return result;
  }

  QString checkpointError;
  if (!checkpointWalFully(database, true, &checkpointError))
  {
    result.errorMessage = checkpointError;
    result.status = walCheckpointIndicatesReaderContention(checkpointError)
                      ? RollingWalPreparationStatus::PinnedReader
                      : RollingWalPreparationStatus::Failed;
    return result;
  }
  result.checkpointCompleted = true;
  const WalFileSizeResult wal = inspectWalFileSize(databasePath);
  if (!wal.known)
  {
    result.errorMessage = wal.errorMessage;
    return result;
  }
  if (wal.bytes > kMaximumWalBytesBeforePassiveCheckpoint)
  {
    result.errorMessage = QStringLiteral(
                            "The database WAL remains %1 after the storage-pressure checkpoint.")
                            .arg(humanReadableStorageBytes(wal.bytes));
    return result;
  }

  QString gcError;
  const std::optional<SupersededSessionGcResult> gc = retireSupersededSessions(
    database,
    currentSessionId,
    std::clamp(maximumGcRows, 1, kMaximumSupersededSessionGcRows),
    &gcError);
  if (!gc.has_value())
  {
    result.errorMessage = gcError.isEmpty()
                            ? QStringLiteral(
                                "The bounded superseded-session cleanup failed.")
                            : gcError;
    return result;
  }
  result.sessionGc = *gc;

  const auto pragmaValue = [&](const QString& statement, qint64* value) {
    QSqlQuery query(database);
    if (!query.exec(statement) || !query.next())
    {
      result.errorMessage = query.lastError().text().isEmpty()
                              ? QStringLiteral("Storage-pressure vacuum metadata is unavailable.")
                              : query.lastError().text();
      return false;
    }
    *value = query.value(0).toLongLong();
    return true;
  };
  qint64 autoVacuumMode = 0;
  qint64 pageSize = 0;
  qint64 pageCountBefore = 0;
  qint64 freelistBefore = 0;
  if (!pragmaValue(QStringLiteral("PRAGMA auto_vacuum"), &autoVacuumMode)
      || !pragmaValue(QStringLiteral("PRAGMA page_size"), &pageSize)
      || !pragmaValue(QStringLiteral("PRAGMA page_count"), &pageCountBefore)
      || !pragmaValue(QStringLiteral("PRAGMA freelist_count"), &freelistBefore))
  {
    return result;
  }
  if (autoVacuumMode != 2)
  {
    result.errorMessage = QStringLiteral(
      "Bounded storage-pressure reclaim requires incremental auto-vacuum mode.");
    return result;
  }
  result.incrementalVacuumAttempted = true;
  const qint64 maximumPagesByBytes =
    pageSize > 0 ? kSupersededSessionGcWalBudgetBytes / pageSize : 0;
  const qint64 maximumVacuumPages = std::clamp<qint64>(maximumPagesByBytes, 0, 4'096);
  result.incrementalVacuumPagesRequested =
    std::clamp<qint64>(freelistBefore, 0, maximumVacuumPages);
  if (result.incrementalVacuumPagesRequested > 0)
  {
    // Deletions are first copied from WAL into the main database.  The
    // bounded vacuum can then move/truncate at most 4,096 pages (16 MiB for
    // the production 4 KiB page size); the final checkpoint publishes that
    // truncation before the filesystem reserve is re-evaluated.
    checkpointError.clear();
    if (!checkpointWalFully(database, true, &checkpointError))
    {
      result.errorMessage = checkpointError;
      result.status = walCheckpointIndicatesReaderContention(checkpointError)
                        ? RollingWalPreparationStatus::PinnedReader
                        : RollingWalPreparationStatus::Failed;
      return result;
    }
    // QSQLITE steps only 1 page per PRAGMA incremental_vacuum(N). Run prepared
    // single-page statements inside one transaction (sampling freelist_count
    // every 64 pages) so a bounded pressure slice actually reclaims up to
    // 4,096 pages (16 MiB for 4 KiB pages) without N fsyncs.
    QSqlQuery beginTx(database);
    if (!beginTx.exec(QStringLiteral("BEGIN IMMEDIATE")))
    {
      result.errorMessage = beginTx.lastError().text().isEmpty()
                              ? QStringLiteral("The bounded incremental vacuum transaction failed.")
                              : beginTx.lastError().text();
      return result;
    }
    auto vacuumRollback = qScopeGuard([&]() { static_cast<void>(database.rollback()); });
    QSqlQuery vacuum(database);
    if (!vacuum.prepare(QStringLiteral("PRAGMA incremental_vacuum(1)")))
    {
      result.errorMessage = vacuum.lastError().text().isEmpty()
                              ? QStringLiteral("The bounded incremental vacuum could not prepare.")
                              : vacuum.lastError().text();
      return result;
    }
    QSqlQuery freelist(database);
    if (!freelist.prepare(QStringLiteral("PRAGMA freelist_count")))
    {
      result.errorMessage = freelist.lastError().text().isEmpty()
                              ? QStringLiteral("The freelist probe could not prepare.")
                              : freelist.lastError().text();
      return result;
    }
    constexpr int kVacuumFreelistProbeInterval = 64;
    qint64 lastFreelist = freelistBefore;
    int stepsSinceProbe = 0;
    for (qint64 step = 0; step < result.incrementalVacuumPagesRequested && step < freelistBefore;
         ++step)
    {
      if (!vacuum.exec())
      {
        result.errorMessage = vacuum.lastError().text().isEmpty()
                                ? QStringLiteral("The bounded incremental vacuum failed.")
                                : vacuum.lastError().text();
        return result;
      }
      // Drain any rows returned by the PRAGMA before finishing the statement.
      while (vacuum.next())
      {
      }
      if (vacuum.lastError().isValid())
      {
        result.errorMessage = vacuum.lastError().text().isEmpty()
                                ? QStringLiteral("The bounded incremental vacuum could not be read.")
                                : vacuum.lastError().text();
        vacuum.finish();
        return result;
      }
      // QSQLITE keeps the PRAGMA statement active until its result cursor is
      // explicitly finished.  Do that before committing/checkpointing so the
      // writer never mistakes its own vacuum statement for a reader pin.
      vacuum.finish();
      ++stepsSinceProbe;
      if (stepsSinceProbe >= kVacuumFreelistProbeInterval)
      {
        if (!freelist.exec() || !freelist.next())
        {
          result.errorMessage = freelist.lastError().text().isEmpty()
                                  ? QStringLiteral("The freelist probe failed.")
                                  : freelist.lastError().text();
          return result;
        }
        const qint64 remainingFreelist = freelist.value(0).toLongLong();
        freelist.finish();
        stepsSinceProbe = 0;
        if (remainingFreelist <= 0 || remainingFreelist >= lastFreelist)
          break;
        lastFreelist = remainingFreelist;
      }
    }
    if (!database.commit())
    {
      result.errorMessage = database.lastError().text().isEmpty()
                              ? QStringLiteral("The bounded incremental vacuum commit failed.")
                              : database.lastError().text();
      return result;
    }
    vacuumRollback.dismiss();
    checkpointError.clear();
    if (!checkpointWalFully(database, true, &checkpointError))
    {
      result.errorMessage = checkpointError;
      result.status = walCheckpointIndicatesReaderContention(checkpointError)
                        ? RollingWalPreparationStatus::PinnedReader
                        : RollingWalPreparationStatus::Failed;
      return result;
    }
    qint64 pageCountAfter = pageCountBefore;
    if (!pragmaValue(QStringLiteral("PRAGMA page_count"), &pageCountAfter))
    {
      return result;
    }
    result.incrementalVacuumPagesReclaimed =
      std::clamp<qint64>(pageCountBefore - pageCountAfter, 0, maximumVacuumPages);
    result.incrementalVacuumBytesReclaimed = saturatingMultiplyNonNegative(
      result.incrementalVacuumPagesReclaimed, pageSize);
  }
  result.status = RollingWalPreparationStatus::Ready;
  return result;
}

#ifdef FS_DEDUP_TESTING_STORAGE_RESERVE
void DurableScanState::setStorageAvailableBytesForTesting(std::optional<qint64> bytes)
{
  storageAvailableBytesForTesting = bytes;
}
#endif

qint64 DurableScanState::clampDatabaseFreeSpaceReserveBytes(const qint64 bytes) noexcept
{
  return std::clamp(
    bytes, kMinDatabaseFreeSpaceReserveBytes, kMaxDatabaseFreeSpaceReserveBytes);
}

qint64 DurableScanState::databaseFreeSpaceReserveBytes() noexcept
{
  return configuredDatabaseFreeSpaceReserveBytes.load(std::memory_order_acquire);
}

void DurableScanState::setDatabaseFreeSpaceReserveBytes(const qint64 bytes) noexcept
{
  configuredDatabaseFreeSpaceReserveBytes.store(
    clampDatabaseFreeSpaceReserveBytes(bytes), std::memory_order_release);
#ifndef FS_DEDUP_TESTING_STORAGE_RESERVE
  StorageProbeCache& probeCache = storageProbeCache();
  QMutexLocker locker(&probeCache.mutex);
  probeCache.valid = false;
#endif
}

bool DurableScanState::maintainStorageReserve(
  const QString& databasePath,
  const qint64 estimatedGrowthBytes,
  qint64* requiredFreeBytes,
  QString* errorMessage)
{
  const StorageAdmission admission =
    admitStorageGrowth(databasePath, estimatedGrowthBytes, databaseFreeSpaceReserveBytes());
  if (!admission.volumeReady)
    return fail(QStringLiteral("The database volume is unavailable."), errorMessage);
  if (requiredFreeBytes != nullptr)
    *requiredFreeBytes = admission.required;
  if (!admission.admitted())
  {
    return fail(
      QStringLiteral(
        "Scanning stopped before the database reserve was crossed. "
        "Free at least %1 on the database volume, then resume.")
        .arg(humanReadableStorageShortfall(admission.required - admission.available)),
      errorMessage);
  }
  return true;
}

bool DurableScanState::maintainCleanupStorageReserve(
  const QString& databasePath,
  const qint64 estimatedGrowthBytes,
  qint64* bytesAvailable,
  QString* errorMessage)
{
  const StorageAdmission admission =
    admitStorageGrowth(databasePath, estimatedGrowthBytes, kCleanupFreeSpaceFloorBytes);
  if (!admission.volumeReady)
    return fail(QStringLiteral("The database volume is unavailable."), errorMessage);
  if (bytesAvailable != nullptr)
    *bytesAvailable = admission.available;
  if (!admission.admitted())
  {
    return fail(
      QStringLiteral(
        "Old scan data cleanup paused because the database drive is almost full. "
        "Free at least %1 on the database drive; cleanup resumes automatically.")
        .arg(humanReadableStorageShortfall(admission.required - admission.available)),
      errorMessage);
  }
  return true;
}

bool DurableScanState::maintainWalAtHeadBoundary(
  QSqlDatabase& database, const QString& databasePath, QString* errorMessage)
{
  WalFileSizeResult wal = inspectWalFileSize(databasePath);
  if (!wal.known)
  {
    return fail(wal.errorMessage, errorMessage);
  }
  if (wal.bytes < kWalCheckpointWarningBytes)
  {
    return true;
  }

  // PASSIVE checkpoints copy frames but deliberately retain the file's
  // allocation. At this safe slot boundary TRUNCATE releases it before the
  // hard ceiling can be crossed by the next commit.
  if (!checkpointWalFully(database, false, errorMessage))
  {
    return false;
  }
  wal = inspectWalFileSize(databasePath);
  if (!wal.known)
  {
    return fail(wal.errorMessage, errorMessage);
  }
  if (wal.bytes > kMaximumWalBytesBeforePassiveCheckpoint)
  {
    return fail(
      QStringLiteral("The database WAL remains %1 after a successful truncate checkpoint.")
        .arg(humanReadableStorageBytes(wal.bytes)),
      errorMessage);
  }
  return true;
}

}  // namespace dedup
