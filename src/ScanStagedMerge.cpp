#include "ScanStagedMerge.h"

#include "DatabaseManager.h"
#include "Diagnostics.h"
#include "DurableScanState.h"
#include "FileIdentity.h"
#include "FileIdentityQt.h"
#include "JournalCursorPolicy.h"
#include "ScanCandidate.h"

#include <QtCore/QDateTime>
#include <QtCore/QElapsedTimer>
#include <QtCore/QHash>
#include <QtCore/QSet>
#include <QtCore/QStringList>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <algorithm>
#include <limits>
#include <utility>

namespace scan_internal {

namespace {

struct PartialStageRow final
{
  qint64 rowId = 0;
  qint64 dirId = 0;
  QString leafName;
  QString path;
  QByteArray pathKey;
  QByteArray hash;
  qint64 sizeBytes = 0;
  int mediaType = 0;
  int width = -1;
  int height = -1;
  qint64 createdMs = 0;
  qint64 modifiedMs = 0;
  qint64 accessedMs = 0;
  qint64 volumeSerial = 0;
  QByteArray physicalFileId;
  qint64 changeTime = 0;
  qint64 linkCount = 0;
  qint64 reparseTag = 0;
  qint64 attributes = 0;
  int skipReason = 0;
  qint64 discoverySessionId = 0;
};

[[nodiscard]] bool validPartialStageRow(const PartialStageRow& row)
{
  if (
    row.skipReason != 0 || row.dirId <= 0 || row.leafName.isEmpty()
    || row.path.isEmpty() || row.pathKey.isEmpty() || row.sizeBytes < 0
    || (row.mediaType != static_cast<int>(dedup::MediaType::Photo)
        && row.mediaType != static_cast<int>(dedup::MediaType::Video))
    || !dedup::isSha256Digest(QByteArrayView(row.hash)) || row.volumeSerial == 0
    || row.physicalFileId.size() != 16)
  {
    return false;
  }
  const auto splitPath = dedup::splitCanonicalFilePath(QStringView(row.path));
  return splitPath.has_value() && splitPath->leafName == row.leafName
         && dedup::composeBinaryPathKey(splitPath->dirKey, splitPath->leafName) == row.pathKey;
}

struct StagedRunLookup final
{
  qint64 runId = 0;
  bool persistPartial = false;
  bool error = false;
};

[[nodiscard]] StagedRunLookup
  oldestRunWithStagedRows(QSqlDatabase& database, const qint64 maximumRunId)
{
  StagedRunLookup lookup;
  QSqlQuery query(database);
  if (!query.prepare(QStringLiteral(
        "SELECT scan_runs.id, scan_runs.is_partial, scan_runs.finished_ms FROM scan_runs "
        "WHERE scan_runs.id <= ? AND NOT EXISTS("
        "SELECT 1 FROM scan_prepared_stage_run_markers AS prepared "
        "WHERE prepared.scan_run_id = scan_runs.id) AND (EXISTS ("
        "SELECT 1 FROM scan_stage_files "
        "WHERE scan_stage_files.last_seen_run = scan_runs.id) "
        "OR (scan_runs.is_partial = 1 AND scan_runs.finished_ms = 0)) "
        "ORDER BY scan_runs.id LIMIT 1")))
  {
    lookup.error = true;
    return lookup;
  }
  query.bindValue(0, maximumRunId);
  if (!query.exec())
  {
    lookup.error = true;
    return lookup;
  }
  if (query.next())
  {
    lookup.runId = query.value(0).toLongLong();
    lookup.persistPartial = query.value(1).toInt() == 1 && query.value(2).toLongLong() == 0;
  }
  if (query.lastError().isValid())
  {
    lookup.error = true;
    lookup.runId = 0;
  }
  return lookup;
}

}  // namespace

void logDatabaseWarningNoexcept(const char* const message) noexcept
{
  try
  {
    qCWarning(dedup::diagnostics::database, "%s", message);
  }
  catch (...)
  {
    // Diagnostics must never turn a completed database operation into
    // std::terminate. Retain a bounded, path-free accounting signal even when
    // the configured Qt message sink itself fails.
    static std::atomic_uint64_t suppressedDiagnosticCount{0};
    static_cast<void>(suppressedDiagnosticCount.fetch_add(1, std::memory_order_relaxed));
  }
}

void logDatabaseWarningNoexcept(const QString& message) noexcept
{
  const QByteArray utf8 = message.toUtf8();
  logDatabaseWarningNoexcept(utf8.constData());
}

[[nodiscard]] dedup::RollingSlotState rollingSlotStateCode(QStringView state) noexcept
{
  if (state.compare(QStringLiteral("reserving"), Qt::CaseInsensitive) == 0
      || state.compare(QStringLiteral("reserved"), Qt::CaseInsensitive) == 0)
  {
    return dedup::RollingSlotState::Reserving;
  }
  if (state.compare(QStringLiteral("preparing"), Qt::CaseInsensitive) == 0)
  {
    return dedup::RollingSlotState::Preparing;
  }
  if (state.compare(QStringLiteral("validating"), Qt::CaseInsensitive) == 0)
  {
    return dedup::RollingSlotState::Validating;
  }
  if (state.compare(QStringLiteral("sealed"), Qt::CaseInsensitive) == 0)
  {
    return dedup::RollingSlotState::Sealed;
  }
  if (state.compare(QStringLiteral("commit-queued"), Qt::CaseInsensitive) == 0)
  {
    return dedup::RollingSlotState::CommitQueued;
  }
  if (state.compare(QStringLiteral("committing"), Qt::CaseInsensitive) == 0)
  {
    return dedup::RollingSlotState::Committing;
  }
  if (state.compare(QStringLiteral("committed"), Qt::CaseInsensitive) == 0)
  {
    return dedup::RollingSlotState::Committed;
  }
  if (state.compare(QStringLiteral("returning"), Qt::CaseInsensitive) == 0
      || state.compare(QStringLiteral("returned"), Qt::CaseInsensitive) == 0)
  {
    return dedup::RollingSlotState::Returning;
  }
  if (state.compare(QStringLiteral("aborted"), Qt::CaseInsensitive) == 0)
  {
    return dedup::RollingSlotState::Aborted;
  }
  return dedup::RollingSlotState::Empty;
}

[[nodiscard]] QString writeStagedFileRecords(
  QSqlDatabase& database,
  const QVector<StagedFileRecord>& records,
  const qint64 runId,
  const bool manageTransaction)
{
  if (runId <= 0)
  {
    return QStringLiteral("Cannot write staged rows without a valid scan run.");
  }
  if (manageTransaction && !database.transaction())
  {
    return database.lastError().text();
  }
  const auto rollback = [&](const QString& error) {
    if (manageTransaction)
    {
      database.rollback();
    }
    return error;
  };

  if (!records.isEmpty())
  {
    struct ResolvedStagedRecord final
    {
      const StagedFileRecord* record = nullptr;
      qint64 dirId = 0;
      QString leafName;
    };
    QVector<ResolvedStagedRecord> resolved;
    resolved.reserve(records.size());
    QHash<QByteArray, qint64> dirIdCache;
    for (const StagedFileRecord& record : records)
    {
      const auto split = dedup::splitCanonicalFilePath(QStringView(record.path));
      if (!split)
      {
        return rollback(QStringLiteral("Cannot stage a file without a valid directory and leaf."));
      }
      qint64 dirId = dirIdCache.value(split->dirKey, 0);
      if (dirId <= 0)
      {
        QString dirError;
        if (!dedup::ensureFileDirectoryId(database, split->dirPath, split->dirKey, &dirId, &dirError))
        {
          return rollback(dirError.isEmpty() ? QStringLiteral("Failed to resolve file directory.") : dirError);
        }
        dirIdCache.insert(split->dirKey, dirId);
      }
      resolved.push_back(ResolvedStagedRecord{&record, dirId, split->leafName});
    }

    QStringList rowPlaceholders;
    rowPlaceholders.reserve(resolved.size());
    for (int index = 0; index < resolved.size(); ++index)
    {
      rowPlaceholders.push_back(
        QStringLiteral("(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)"));
    }
    QSqlQuery stageBatchQuery(database);
    const QString sql =
      QStringLiteral(
        "INSERT INTO scan_stage_files(dir_id, leaf_name, hash, size_bytes, media_type, "
        "width, height, created_ms, modified_ms, accessed_ms, "
        "last_seen_run, skip_reason, volume_serial, physical_file_id, "
        "change_time_100ns, link_count, reparse_tag, attributes, discovery_session_id, "
        "cloud_verified) VALUES ")
      + rowPlaceholders.join(QStringLiteral(", "))
      + QStringLiteral(
        " ON CONFLICT(last_seen_run, dir_id, leaf_name) DO UPDATE SET "
        "hash = excluded.hash, "
        "size_bytes = excluded.size_bytes, media_type = excluded.media_type, "
        "width = excluded.width, height = excluded.height, "
        "created_ms = excluded.created_ms, modified_ms = excluded.modified_ms, "
        "accessed_ms = excluded.accessed_ms, skip_reason = excluded.skip_reason, "
        "volume_serial = excluded.volume_serial, physical_file_id = excluded.physical_file_id, "
        "change_time_100ns = excluded.change_time_100ns, "
        "link_count = excluded.link_count, reparse_tag = excluded.reparse_tag, "
        "attributes = excluded.attributes, "
        "discovery_session_id = excluded.discovery_session_id, "
        "cloud_verified = excluded.cloud_verified");
    if (!stageBatchQuery.prepare(sql))
    {
      return rollback(stageBatchQuery.lastError().text());
    }
    int bindIndex = 0;
    for (const ResolvedStagedRecord& item : resolved)
    {
      const StagedFileRecord& record = *item.record;
      // Qt distinguishes a null QByteArray from an allocated empty byte
      // array when binding SQLite values.  Skipped/mutated candidates use an
      // empty digest and may not have a physical identity, but the schema
      // requires those sentinels to remain BLOBs rather than SQL NULL.
      const QByteArray hashBlob =
        record.hash.isEmpty() ? QByteArrayLiteral("") : record.hash;
      const QByteArray physicalFileIdBlob =
        record.identityValid ? dedup::fileIdBytes(record.identity.fileId)
                             : QByteArrayLiteral("");
      stageBatchQuery.bindValue(bindIndex++, item.dirId);
      stageBatchQuery.bindValue(bindIndex++, item.leafName);
      stageBatchQuery.bindValue(bindIndex++, hashBlob);
      stageBatchQuery.bindValue(bindIndex++, record.sizeBytes);
      stageBatchQuery.bindValue(bindIndex++, record.mediaType);
      stageBatchQuery.bindValue(bindIndex++, record.width);
      stageBatchQuery.bindValue(bindIndex++, record.height);
      stageBatchQuery.bindValue(bindIndex++, record.createdMs);
      stageBatchQuery.bindValue(bindIndex++, record.modifiedMs);
      stageBatchQuery.bindValue(bindIndex++, record.accessedMs);
      stageBatchQuery.bindValue(bindIndex++, runId);
      stageBatchQuery.bindValue(bindIndex++, record.skipReason);
      stageBatchQuery.bindValue(
        bindIndex++,
        record.identityValid
          ? dedup::unsignedIdentityValueToSqlInteger(record.identity.volumeSerial)
          : qint64{0});
      stageBatchQuery.bindValue(
        bindIndex++, physicalFileIdBlob);
      stageBatchQuery.bindValue(
        bindIndex++, record.identityValid ? record.identity.changeTime : qint64{0});
      stageBatchQuery.bindValue(
        bindIndex++,
        record.identityValid ? static_cast<qint64>(record.identity.linkCount) : qint64{0});
      stageBatchQuery.bindValue(
        bindIndex++,
        record.identityValid ? static_cast<qint64>(record.identity.reparseTag) : qint64{0});
      stageBatchQuery.bindValue(
        bindIndex++,
        record.identityValid ? static_cast<qint64>(record.identity.attributes) : qint64{0});
      stageBatchQuery.bindValue(bindIndex++, record.discoverySessionId);
      stageBatchQuery.bindValue(bindIndex++, record.cloudVerified ? 1 : 0);
    }
    if (!stageBatchQuery.exec())
    {
      return rollback(stageBatchQuery.lastError().text());
    }
  }

  if (manageTransaction && !database.commit())
  {
    const QString error = database.lastError().text();
    database.rollback();
    return error;
  }
  return {};
}

[[nodiscard]] QString markStagedRunPartial(
  QSqlDatabase& database, const qint64 runId, const bool manageTransaction)
{
  if (runId <= 0)
  {
    return QStringLiteral("Cannot mark a partial scan without a valid run.");
  }
  if (manageTransaction && !database.transaction())
  {
    return database.lastError().text();
  }
  const auto rollback = [&](const QString& error) {
    if (manageTransaction)
    {
      database.rollback();
    }
    return error;
  };

  QSqlQuery markRun(database);
  if (!markRun.prepare(
        QStringLiteral("UPDATE scan_runs SET is_partial = 1 WHERE id = ? AND finished_ms = 0")))
  {
    return rollback(markRun.lastError().text());
  }
  markRun.bindValue(0, runId);
  if (!markRun.exec() || markRun.numRowsAffected() != 1)
  {
    const QString error = markRun.lastError().isValid()
                            ? markRun.lastError().text()
                            : QStringLiteral("The cancelled scan run is no longer unfinished.");
    return rollback(error);
  }
  if (manageTransaction && !database.commit())
  {
    const QString error = database.lastError().text();
    database.rollback();
    return error;
  }
  return {};
}

[[nodiscard]] StagedRunCleanupBatchState
  deleteStagedRunBatch(
    QSqlDatabase& database,
    const qint64 runId,
    const int batchSize,
    const bool deleteEmptyRun)
{
  if (!database.transaction())
  {
    return StagedRunCleanupBatchState::Error;
  }

  QSqlQuery deleteStage(database);
  if (!deleteStage.prepare(QStringLiteral(
        "DELETE FROM scan_stage_files WHERE rowid IN ("
        "SELECT rowid FROM scan_stage_files WHERE last_seen_run = ? "
        "ORDER BY rowid LIMIT ?)")))
  {
    database.rollback();
    return StagedRunCleanupBatchState::Error;
  }
  deleteStage.bindValue(0, runId);
  deleteStage.bindValue(1, qMax(1, batchSize));
  if (!deleteStage.exec())
  {
    database.rollback();
    return StagedRunCleanupBatchState::Error;
  }

  QSqlQuery remaining(database);
  if (!remaining.prepare(
        QStringLiteral("SELECT 1 FROM scan_stage_files WHERE last_seen_run = ? LIMIT 1")))
  {
    database.rollback();
    return StagedRunCleanupBatchState::Error;
  }
  remaining.bindValue(0, runId);
  if (!remaining.exec())
  {
    database.rollback();
    return StagedRunCleanupBatchState::Error;
  }
  const bool hasRemainingRows = remaining.next();
  if (remaining.lastError().isValid())
  {
    database.rollback();
    return StagedRunCleanupBatchState::Error;
  }
  remaining.finish();

  if (!hasRemainingRows && deleteEmptyRun)
  {
    QSqlQuery deleteRun(database);
    if (!deleteRun.prepare(
          QStringLiteral("DELETE FROM scan_runs WHERE id = ? AND finished_ms = 0")))
    {
      database.rollback();
      return StagedRunCleanupBatchState::Error;
    }
    deleteRun.bindValue(0, runId);
    if (!deleteRun.exec())
    {
      database.rollback();
      return StagedRunCleanupBatchState::Error;
    }
  }

  if (!database.commit())
  {
    database.rollback();
    return StagedRunCleanupBatchState::Error;
  }
  return hasRemainingRows ? StagedRunCleanupBatchState::More : StagedRunCleanupBatchState::Done;
}

[[nodiscard]] QString partialSqlPlaceholders(const qsizetype count)
{
  QStringList placeholders;
  placeholders.reserve(qMax<qsizetype>(0, count));
  for (qsizetype index = 0; index < count; ++index)
  {
    placeholders.push_back(QStringLiteral("?"));
  }
  return placeholders.join(QStringLiteral(", "));
}

[[nodiscard]] PartialMergeBatchResult mergePartialStagedRunAtomically(
  QSqlDatabase& database,
  const qint64 runId,
  const int batchSize,
  const std::stop_token& stopToken,
  const bool manageTransaction,
  const bool journalPageTransaction)
{
  PartialMergeBatchResult result;
  QElapsedTimer totalTimer;
  totalTimer.start();
  QElapsedTimer phaseTimer;
  phaseTimer.start();
  qint64 verifyRunNs = 0;
  qint64 stageCandidatesNs = 0;
  qint64 resolveConflictsNs = 0;
  qint64 discardNewerPathConflictsNs = 0;
  qint64 discardNewerPhysicalConflictsNs = 0;
  qint64 discardSameSessionPhysicalAliasesNs = 0;
  qint64 preserveCanonicalIdsNs = 0;
  qint64 preserveValidationStateNs = 0;
  qint64 allocateCanonicalIdsNs = 0;
  qint64 publishFilesNs = 0;
  qint64 deleteAliasesNs = 0;
  qint64 insertFilesNs = 0;
  qint64 deletedAliasRows = 0;
  qint64 insertedFileRows = 0;
  qint64 refreshedFileRows = 0;
  qint64 classifyRefreshOnlyNs = 0;
  qint64 materializeRefreshNs = 0;
  qint64 refreshFilesNs = 0;
  qint64 validationStateNs = 0;
  qint64 cleanupNs = 0;
  qint64 commitNs = 0;
  if (runId <= 0 || (manageTransaction && !database.transaction()))
  {
    result.errorMessage = runId <= 0
                            ? QStringLiteral("Cannot persist an invalid cancelled scan run.")
                            : database.lastError().text();
    return result;
  }
  const auto rollback = [&](const QString& error) {
    if (manageTransaction)
    {
      database.rollback();
    }
    result.errorMessage = error;
    result.state = StagedRunCleanupBatchState::Error;
    return result;
  };

  QSqlQuery verifyRun(database);
  if (!verifyRun.prepare(
        QStringLiteral(
          "SELECT finished_ms, is_partial, EXISTS("
          "SELECT 1 FROM scan_journal_stage_run_markers WHERE scan_run_id=scan_runs.id) "
          "FROM scan_runs WHERE id = ?")))
  {
    return rollback(verifyRun.lastError().text());
  }
  verifyRun.bindValue(0, runId);
  if (!verifyRun.exec() || !verifyRun.next())
  {
    const QString error = verifyRun.lastError().isValid()
                            ? verifyRun.lastError().text()
                            : QStringLiteral("The cancelled scan run no longer exists.");
    return rollback(error);
  }
  if (verifyRun.value(0).toLongLong() != 0 || verifyRun.value(1).toInt() != 1)
  {
    return rollback(QStringLiteral("The cancelled scan run is not eligible for partial recovery."));
  }
  if (verifyRun.value(2).toBool() && !journalPageTransaction)
  {
    return rollback(QStringLiteral(
      "Journal stage rows require their atomic page transaction; partial publication is not allowed."));
  }
  verifyRun.finish();
  verifyRunNs = phaseTimer.nsecsElapsed();
  phaseTimer.restart();

  // Final publication temporarily removes expensive secondary indexes.  A
  // cancelled run can therefore be recovered while the physical-identity
  // index is absent.  Keep recovery correct in that state, but force the
  // bounded lookup plan whenever the normal schema index is available.
  QSqlQuery filesIndexQuery(database);
  if (!filesIndexQuery.exec(QStringLiteral(
        "SELECT name FROM sqlite_master WHERE type='index' AND tbl_name='files' "
        "AND name IN ('idx_files_physical_identity', 'idx_files_dir_leaf_unique')")))
  {
    return rollback(filesIndexQuery.lastError().text());
  }
  bool hasPhysicalIdentityIndex = false;
  bool hasDirLeafUniqueIndex = false;
  while (filesIndexQuery.next())
  {
    const QString indexName = filesIndexQuery.value(0).toString();
    if (indexName == QStringLiteral("idx_files_physical_identity"))
    {
      hasPhysicalIdentityIndex = true;
    }
    else if (indexName == QStringLiteral("idx_files_dir_leaf_unique"))
    {
      hasDirLeafUniqueIndex = true;
    }
  }
  if (filesIndexQuery.lastError().isValid())
  {
    return rollback(filesIndexQuery.lastError().text());
  }
  filesIndexQuery.finish();
  const QString physicalIdentityIndexHint =
    !manageTransaction && hasPhysicalIdentityIndex
      ? QStringLiteral(" INDEXED BY idx_files_physical_identity")
      : QString();

  // Validate every staged locator in C++, but publish the validated row ids with
  // set-based SQL. The previous row-at-a-time merge issued several indexed
  // statements per file and could keep startup on "Initializing database" for
  // hours after a large cancellation.
  QSqlQuery createCandidates(database);
  if (
    !createCandidates.exec(
      QStringLiteral("DROP TABLE IF EXISTS temp.partial_merge_candidates"))
    || !createCandidates.exec(
      QStringLiteral("DROP TABLE IF EXISTS temp.partial_merge_refresh_files"))
    || !createCandidates.exec(
      QStringLiteral("DROP TABLE IF EXISTS temp.partial_merge_validation_state"))
    || !createCandidates.exec(QStringLiteral(
      "CREATE TEMP TABLE partial_merge_candidates("
      "rowid INTEGER PRIMARY KEY, volume_serial INTEGER NOT NULL, physical_file_id BLOB NOT NULL, "
      "canonical_file_id INTEGER, refresh_only INTEGER NOT NULL DEFAULT 0 "
      "CHECK(refresh_only IN(0,1)), UNIQUE(volume_serial, physical_file_id))"))
    || !createCandidates.exec(QStringLiteral(
      "CREATE TEMP TABLE partial_merge_refresh_files("
      "file_id INTEGER PRIMARY KEY, discovery_session_id INTEGER NOT NULL) WITHOUT ROWID"))
    || !createCandidates.exec(QStringLiteral(
      "CREATE TEMP TABLE partial_merge_validation_state("
      "file_id INTEGER PRIMARY KEY, volume_serial INTEGER NOT NULL, "
      "first_indexed_ms INTEGER NOT NULL, last_attempt_ms INTEGER NOT NULL, "
      "last_successful_ms INTEGER NOT NULL, last_manual_run_id INTEGER NOT NULL) WITHOUT ROWID")))
  {
    return rollback(createCandidates.lastError().text());
  }

  qint64 processedStageRows = 0;
  qint64 skippedStageRows = 0;
  qint64 invalidStageRows = 0;
  qint64 lastDirId = -1;
  QString lastLeafName;
  while (true)
  {
    if (stopToken.stop_requested())
    {
      return rollback(QStringLiteral("Partial scan recovery was interrupted before publication."));
    }

    QVector<PartialStageRow> rows;
    rows.reserve(qMax(1, batchSize));
    QSqlQuery selectRows(database);
    const bool hasCursor = lastDirId >= 0;
    if (!selectRows.prepare(QStringLiteral(
          "SELECT staged.rowid, staged.dir_id, staged.leaf_name, dir.dir_path, dir.dir_key, "
          "staged.hash, staged.size_bytes, staged.media_type, staged.width, staged.height, "
          "staged.created_ms, staged.modified_ms, staged.accessed_ms, "
          "staged.volume_serial, staged.physical_file_id, staged.change_time_100ns, "
          "staged.link_count, staged.reparse_tag, staged.attributes, "
          "staged.skip_reason, staged.discovery_session_id "
          "FROM scan_stage_files AS staged "
          "LEFT JOIN file_directories AS dir ON dir.dir_id = staged.dir_id "
          "WHERE staged.last_seen_run = ? ")
          + (hasCursor
               ? QStringLiteral("AND (staged.dir_id > ? OR (staged.dir_id = ? AND staged.leaf_name > ?)) ")
               : QString())
          + QStringLiteral("ORDER BY staged.dir_id, staged.leaf_name LIMIT ?")))
    {
      return rollback(selectRows.lastError().text());
    }
    selectRows.addBindValue(runId);
    if (hasCursor)
    {
      selectRows.addBindValue(lastDirId);
      selectRows.addBindValue(lastDirId);
      selectRows.addBindValue(lastLeafName);
    }
    selectRows.addBindValue(qMax(1, batchSize));
    if (!selectRows.exec())
    {
      return rollback(selectRows.lastError().text());
    }
    while (selectRows.next())
    {
      PartialStageRow row;
      row.rowId = selectRows.value(0).toLongLong();
      row.dirId = selectRows.value(1).toLongLong();
      row.leafName = selectRows.value(2).toString();
      const QString dirPath = selectRows.value(3).toString();
      const QByteArray dirKey = selectRows.value(4).toByteArray();
      if (!dirPath.isEmpty() && !dirKey.isEmpty() && !row.leafName.isEmpty())
      {
        row.path = dirPath + row.leafName;
        row.pathKey = dedup::composeBinaryPathKey(dirKey, row.leafName);
      }
      row.hash = selectRows.value(5).toByteArray();
      row.sizeBytes = selectRows.value(6).toLongLong();
      row.mediaType = selectRows.value(7).toInt();
      row.width = selectRows.value(8).toInt();
      row.height = selectRows.value(9).toInt();
      row.createdMs = selectRows.value(10).toLongLong();
      row.modifiedMs = selectRows.value(11).toLongLong();
      row.accessedMs = selectRows.value(12).toLongLong();
      row.volumeSerial = selectRows.value(13).toLongLong();
      row.physicalFileId = selectRows.value(14).toByteArray();
      row.changeTime = selectRows.value(15).toLongLong();
      row.linkCount = selectRows.value(16).toLongLong();
      row.reparseTag = selectRows.value(17).toLongLong();
      row.attributes = selectRows.value(18).toLongLong();
      row.skipReason = selectRows.value(19).toInt();
      row.discoverySessionId = selectRows.value(20).toLongLong();
      rows.push_back(std::move(row));
    }
    if (selectRows.lastError().isValid())
    {
      return rollback(selectRows.lastError().text());
    }
    selectRows.finish();

    if (rows.isEmpty())
    {
      break;
    }

    QVector<const PartialStageRow*> validRows;
    validRows.reserve(rows.size());
    for (const PartialStageRow& row : rows)
    {
      ++processedStageRows;
      if (stopToken.stop_requested())
      {
        return rollback(
          QStringLiteral("Partial scan recovery was interrupted before publication."));
      }
      if (row.skipReason >= static_cast<int>(CandidateSkipReason::CloudPlaceholder)
          && row.skipReason <= static_cast<int>(CandidateSkipReason::ProbeFailed))
      {
        ++skippedStageRows;
        continue;
      }
      if (!validPartialStageRow(row))
      {
        ++invalidStageRows;
        continue;
      }
      validRows.push_back(&row);
    }

    QVector<const PartialStageRow*> preservedRows;
    preservedRows.reserve(rows.size());
    for (const PartialStageRow& row : rows)
    {
      if (row.skipReason == 1 || row.skipReason == 4)
      {
        preservedRows.push_back(&row);
      }
    }
    if (!preservedRows.isEmpty())
    {
      QSqlQuery preserveExisting(database);
      if (!preserveExisting.prepare(
            QStringLiteral(
              "UPDATE files SET discovery_session_id = ?, last_seen_run = ? "
              "WHERE dir_id = ? AND leaf_name = ? AND last_seen_run <= ?")))
      {
        return rollback(preserveExisting.lastError().text());
      }
      for (const PartialStageRow* row : preservedRows)
      {
        preserveExisting.bindValue(0, row->discoverySessionId);
        preserveExisting.bindValue(1, runId);
        preserveExisting.bindValue(2, row->dirId);
        preserveExisting.bindValue(3, row->leafName);
        preserveExisting.bindValue(4, runId);
        if (!preserveExisting.exec())
        {
          return rollback(preserveExisting.lastError().text());
        }
        preserveExisting.finish();
      }
    }

    if (!validRows.isEmpty())
    {
      QStringList candidateValues;
      candidateValues.reserve(validRows.size());
      for (qsizetype index = 0; index < validRows.size(); ++index)
      {
        candidateValues.push_back(QStringLiteral("(?, ?, ?)"));
      }
      QSqlQuery addCandidates(database);
      if (!addCandidates.prepare(
            QStringLiteral(
              "INSERT OR IGNORE INTO temp.partial_merge_candidates"
              "(rowid, volume_serial, physical_file_id) VALUES ")
            + candidateValues.join(QStringLiteral(", "))))
      {
        return rollback(addCandidates.lastError().text());
      }
      int bindIndex = 0;
      for (const PartialStageRow* row : validRows)
      {
        addCandidates.bindValue(bindIndex++, row->rowId);
        addCandidates.bindValue(bindIndex++, row->volumeSerial);
        addCandidates.bindValue(bindIndex++, row->physicalFileId);
      }
      if (!addCandidates.exec())
      {
        return rollback(addCandidates.lastError().text());
      }
    }
    lastDirId = rows.constLast().dirId;
    lastLeafName = rows.constLast().leafName;
    if (manageTransaction)
    {
      break;
    }
  }
  stageCandidatesNs = phaseTimer.nsecsElapsed();
  phaseTimer.restart();

  // A row from a newer run always wins. Remove those candidates before
  // replacing any older path, path-key, or physical-identity aliases.
  // Skip both 4096-row probes when files contains no run newer than runId.
  QElapsedTimer conflictStatementTimer;
  conflictStatementTimer.start();
  QSqlQuery newerRunExistsQuery(database);
  if (!newerRunExistsQuery.prepare(
        QStringLiteral("SELECT EXISTS(SELECT 1 FROM files WHERE last_seen_run > ?)")))
  {
    return rollback(newerRunExistsQuery.lastError().text());
  }
  newerRunExistsQuery.bindValue(0, runId);
  if (!newerRunExistsQuery.exec() || !newerRunExistsQuery.next())
  {
    return rollback(newerRunExistsQuery.lastError().text());
  }
  const bool hasNewerRuns = newerRunExistsQuery.value(0).toInt() != 0;
  newerRunExistsQuery.finish();
  if (hasNewerRuns)
  {
    QSqlQuery discardNewerPathConflicts(database);
    if (!discardNewerPathConflicts.prepare(QStringLiteral(
          "DELETE FROM temp.partial_merge_candidates "
          "WHERE EXISTS ("
          "SELECT 1 FROM scan_stage_files AS staged "
          "JOIN files AS existing "
          "ON existing.dir_id = staged.dir_id AND existing.leaf_name = staged.leaf_name "
          "WHERE staged.rowid = temp.partial_merge_candidates.rowid "
          "AND staged.last_seen_run = ? AND existing.last_seen_run > ?)")))
    {
      return rollback(discardNewerPathConflicts.lastError().text());
    }
    discardNewerPathConflicts.bindValue(0, runId);
    discardNewerPathConflicts.bindValue(1, runId);
    if (!discardNewerPathConflicts.exec())
    {
      return rollback(discardNewerPathConflicts.lastError().text());
    }
    discardNewerPathConflictsNs = conflictStatementTimer.nsecsElapsed();
    conflictStatementTimer.restart();

    QSqlQuery discardNewerPhysicalConflicts(database);
    const QString discardNewerPhysicalConflictsSql =
      QStringLiteral(
        "DELETE FROM temp.partial_merge_candidates "
        "WHERE EXISTS ("
        "SELECT 1 FROM scan_stage_files AS staged "
        "JOIN files AS existing%1 "
        "ON existing.volume_serial = staged.volume_serial "
        "AND existing.physical_file_id = staged.physical_file_id "
        // Match the partial-index predicate exactly. `IS NOT NULL` alone did
        // not let SQLite select idx_files_physical_identity and turned this
        // bounded candidate pass into a files-table scan per staged row.
        "AND existing.volume_serial <> 0 AND length(existing.physical_file_id) = 16 "
        "WHERE staged.rowid = temp.partial_merge_candidates.rowid "
        "AND staged.last_seen_run = ? AND existing.last_seen_run > ?)")
        .arg(physicalIdentityIndexHint);
    if (!discardNewerPhysicalConflicts.prepare(discardNewerPhysicalConflictsSql))
    {
      return rollback(discardNewerPhysicalConflicts.lastError().text());
    }
    discardNewerPhysicalConflicts.bindValue(0, runId);
    discardNewerPhysicalConflicts.bindValue(1, runId);
    if (!discardNewerPhysicalConflicts.exec())
    {
      return rollback(discardNewerPhysicalConflicts.lastError().text());
    }
    discardNewerPhysicalConflictsNs = conflictStatementTimer.nsecsElapsed();
  }
  conflictStatementTimer.restart();

  QSqlQuery discardSameSessionPhysicalAliases(database);
  const QString discardSameSessionPhysicalAliasesSql =
    QStringLiteral(
      "DELETE FROM temp.partial_merge_candidates "
      "WHERE EXISTS ("
      "SELECT 1 FROM scan_stage_files AS staged "
      "JOIN files AS existing%1 "
      "ON existing.volume_serial = staged.volume_serial "
      "AND existing.physical_file_id = staged.physical_file_id "
      "AND existing.volume_serial <> 0 AND length(existing.physical_file_id) = 16 "
      "WHERE staged.rowid = temp.partial_merge_candidates.rowid "
      "AND staged.discovery_session_id <> 0 "
      "AND existing.discovery_session_id = staged.discovery_session_id "
      "AND (existing.dir_id <> staged.dir_id OR existing.leaf_name <> staged.leaf_name))")
      .arg(physicalIdentityIndexHint);
  if (!discardSameSessionPhysicalAliases.prepare(discardSameSessionPhysicalAliasesSql))
  {
    return rollback(discardSameSessionPhysicalAliases.lastError().text());
  }
  if (!discardSameSessionPhysicalAliases.exec())
  {
    return rollback(discardSameSessionPhysicalAliases.lastError().text());
  }
  discardSameSessionPhysicalAliasesNs = conflictStatementTimer.nsecsElapsed();
  conflictStatementTimer.restart();

  QSqlQuery preserveCanonicalIds(database);
  if (!preserveCanonicalIds.prepare(QStringLiteral(
        "UPDATE temp.partial_merge_candidates AS candidate SET canonical_file_id = ("
        "SELECT existing.file_id FROM scan_stage_files AS staged "
        "JOIN files AS existing "
        "ON existing.dir_id = staged.dir_id AND existing.leaf_name = staged.leaf_name "
        "WHERE staged.rowid = candidate.rowid AND existing.last_seen_run <= ? "
        "ORDER BY existing.file_id LIMIT 1)")))
  {
    return rollback(preserveCanonicalIds.lastError().text());
  }
  preserveCanonicalIds.bindValue(0, runId);
  if (!preserveCanonicalIds.exec())
  {
    return rollback(preserveCanonicalIds.lastError().text());
  }
  preserveCanonicalIdsNs = conflictStatementTimer.nsecsElapsed();
  conflictStatementTimer.restart();

  QSqlQuery classifyRefreshOnly(database);
  if (!classifyRefreshOnly.prepare(QStringLiteral(
        "UPDATE temp.partial_merge_candidates AS candidate SET refresh_only=1 "
        "WHERE candidate.canonical_file_id IS NOT NULL AND EXISTS ("
        "SELECT 1 FROM scan_stage_files AS staged "
        "CROSS JOIN files AS existing "
        "WHERE staged.rowid=candidate.rowid AND staged.last_seen_run=? "
        "AND existing.file_id=candidate.canonical_file_id "
        "AND existing.last_seen_run<=? "
        "AND existing.dir_id=staged.dir_id AND existing.leaf_name=staged.leaf_name "
        "AND existing.hash=staged.hash AND existing.size_bytes=staged.size_bytes "
        "AND existing.media_type=staged.media_type "
        "AND existing.width=staged.width AND existing.height=staged.height "
        "AND existing.created_ms=staged.created_ms "
        "AND existing.modified_ms=staged.modified_ms "
        "AND existing.accessed_ms=staged.accessed_ms "
        "AND existing.volume_serial=staged.volume_serial "
        "AND existing.physical_file_id=staged.physical_file_id "
        "AND existing.change_time_100ns=staged.change_time_100ns "
        "AND existing.link_count=staged.link_count "
        "AND existing.reparse_tag=staged.reparse_tag "
        "AND existing.attributes=staged.attributes)")))
  {
    return rollback(classifyRefreshOnly.lastError().text());
  }
  classifyRefreshOnly.bindValue(0, runId);
  classifyRefreshOnly.bindValue(1, runId);
  if (!classifyRefreshOnly.exec())
  {
    return rollback(classifyRefreshOnly.lastError().text());
  }
  const qint64 refreshCandidateRows =
    qMax<qint64>(0, classifyRefreshOnly.numRowsAffected());
  classifyRefreshOnlyNs = conflictStatementTimer.nsecsElapsed();
  conflictStatementTimer.restart();

  QSqlQuery materializeRefresh(database);
  if (!materializeRefresh.prepare(QStringLiteral(
        "INSERT INTO temp.partial_merge_refresh_files(file_id,discovery_session_id) "
        "SELECT candidate.canonical_file_id,staged.discovery_session_id "
        "FROM temp.partial_merge_candidates AS candidate "
        "CROSS JOIN scan_stage_files AS staged "
        "WHERE candidate.refresh_only=1 AND staged.rowid=candidate.rowid "
        "AND staged.last_seen_run=?")))
  {
    return rollback(materializeRefresh.lastError().text());
  }
  materializeRefresh.bindValue(0, runId);
  if (!materializeRefresh.exec()
      || materializeRefresh.numRowsAffected() != refreshCandidateRows)
  {
    return rollback(
      materializeRefresh.lastError().text().isEmpty()
        ? QStringLiteral("The refresh-only partial merge set changed unexpectedly.")
        : materializeRefresh.lastError().text());
  }
  materializeRefreshNs = conflictStatementTimer.nsecsElapsed();
  conflictStatementTimer.restart();

  // Snapshot existing validation state when both path and physical identity are
  // unchanged so deleting/reinserting non-refresh rows preserves history.
  QSqlQuery preserveValidationState(database);
  if (!preserveValidationState.prepare(QStringLiteral(
        "INSERT INTO temp.partial_merge_validation_state("
        "file_id,volume_serial,first_indexed_ms,last_attempt_ms,last_successful_ms,"
        "last_manual_run_id) "
        "SELECT existing.file_id,existing.volume_serial,existing.first_indexed_ms,"
        "existing.last_attempt_ms,existing.last_successful_ms,existing.last_manual_run_id "
        "FROM temp.partial_merge_candidates AS candidate "
        "JOIN scan_stage_files AS staged ON staged.rowid=candidate.rowid "
        "JOIN files AS existing ON existing.file_id=candidate.canonical_file_id "
        "AND existing.dir_id=staged.dir_id "
        "AND existing.leaf_name=staged.leaf_name "
        "AND existing.volume_serial=staged.volume_serial "
        "AND existing.physical_file_id=staged.physical_file_id "
        "WHERE candidate.refresh_only=0 AND existing.last_seen_run<=?")))
  {
    return rollback(preserveValidationState.lastError().text());
  }
  preserveValidationState.bindValue(0, runId);
  if (!preserveValidationState.exec())
  {
    return rollback(preserveValidationState.lastError().text());
  }
  preserveValidationStateNs = conflictStatementTimer.nsecsElapsed();
  conflictStatementTimer.restart();

  QSqlQuery maxFileId(database);
  if (!maxFileId.exec(QStringLiteral("SELECT COALESCE(MAX(file_id), 0) FROM files"))
      || !maxFileId.next())
  {
    return rollback(maxFileId.lastError().text());
  }
  const qint64 baseFileId = maxFileId.value(0).toLongLong();

  QSqlQuery candidateCountQuery(database);
  if (!candidateCountQuery.exec(
        QStringLiteral(
          "SELECT COUNT(*) FROM temp.partial_merge_candidates "
          "WHERE canonical_file_id IS NULL"))
      || !candidateCountQuery.next())
  {
    return rollback(candidateCountQuery.lastError().text());
  }
  const qint64 candidateCount = candidateCountQuery.value(0).toLongLong();
  const qint64 maximumFileId = std::numeric_limits<qint64>::max();
  if (
    baseFileId < 0 || candidateCount < 0
    || baseFileId > maximumFileId - candidateCount)
  {
    return rollback(
      QStringLiteral("The canonical file ID allocation exceeded its safe range."));
  }
  allocateCanonicalIdsNs = conflictStatementTimer.nsecsElapsed();
  resolveConflictsNs = phaseTimer.nsecsElapsed();
  phaseTimer.restart();

  QElapsedTimer publicationStatementTimer;
  publicationStatementTimer.start();
  QSqlQuery deleteAliases(database);
  const QString deleteAliasesPathArm =
    hasDirLeafUniqueIndex
      ? QStringLiteral(
          "SELECT candidate.canonical_file_id FROM temp.partial_merge_candidates AS candidate "
          "WHERE candidate.refresh_only = 0 AND candidate.canonical_file_id IS NOT NULL ")
      : QStringLiteral(
          "SELECT existing.file_id FROM temp.partial_merge_candidates AS candidate "
          "CROSS JOIN scan_stage_files AS staged ON staged.rowid = candidate.rowid "
          "CROSS JOIN files AS existing "
          "ON existing.dir_id = staged.dir_id AND existing.leaf_name = staged.leaf_name "
          "WHERE candidate.refresh_only = 0 ");
  const QString deleteAliasesSql =
    QStringLiteral("DELETE FROM files WHERE last_seen_run <= ? AND file_id IN (")
    + deleteAliasesPathArm
    + QStringLiteral(
        "UNION SELECT existing.file_id FROM temp.partial_merge_candidates AS candidate "
        "CROSS JOIN files AS existing%1 "
        "ON existing.volume_serial = candidate.volume_serial "
        "AND existing.physical_file_id = candidate.physical_file_id "
        "AND existing.volume_serial <> 0 AND length(existing.physical_file_id) = 16 "
        "WHERE candidate.refresh_only = 0 OR existing.file_id <> candidate.canonical_file_id)")
        .arg(physicalIdentityIndexHint);
  if (!deleteAliases.prepare(deleteAliasesSql))
  {
    return rollback(deleteAliases.lastError().text());
  }
  deleteAliases.bindValue(0, runId);
  if (!deleteAliases.exec())
  {
    return rollback(deleteAliases.lastError().text());
  }
  deleteAliasesNs = publicationStatementTimer.nsecsElapsed();
  deletedAliasRows = deleteAliases.numRowsAffected();
  publicationStatementTimer.restart();

  QElapsedTimer validationProbeTimer;
  validationProbeTimer.start();
  QSqlQuery scanPublishExistsQuery(database);
  if (!scanPublishExistsQuery.exec(
        QStringLiteral("SELECT EXISTS(SELECT 1 FROM scan_publish_files)"))
      || !scanPublishExistsQuery.next())
  {
    return rollback(scanPublishExistsQuery.lastError().text());
  }
  const bool hasScanPublishRows = scanPublishExistsQuery.value(0).toInt() != 0;
  scanPublishExistsQuery.finish();
  validationStateNs = validationProbeTimer.nsecsElapsed();
  const qint64 validationMs = QDateTime::currentMSecsSinceEpoch();
  publicationStatementTimer.restart();

  QSqlQuery insertFiles(database);
  const QString firstIndexedExpr =
    hasScanPublishRows
      ? QStringLiteral(
          "CASE WHEN saved.file_id IS NOT NULL THEN saved.first_indexed_ms "
          "WHEN NOT EXISTS (SELECT 1 FROM scan_publish_files AS previous "
          "WHERE previous.dir_id = staged.dir_id AND previous.leaf_name = staged.leaf_name "
          "AND previous.last_seen_run <> ? AND previous.volume_serial = staged.volume_serial "
          "AND previous.physical_file_id = staged.physical_file_id) "
          "THEN ? ELSE 0 END")
      : QStringLiteral(
          "CASE WHEN saved.file_id IS NOT NULL THEN saved.first_indexed_ms ELSE ? END");
  if (!insertFiles.prepare(
        QStringLiteral(
          "INSERT INTO files(file_id, dir_id, leaf_name, hash, size_bytes, media_type, "
          "width, height, created_ms, modified_ms, accessed_ms, "
          "volume_serial, physical_file_id, change_time_100ns, link_count, reparse_tag, attributes, "
          "last_seen_run, discovery_session_id, first_indexed_ms, last_attempt_ms, "
          "last_successful_ms, last_manual_run_id) "
          "SELECT COALESCE(candidate.canonical_file_id, ? + "
          "SUM(CASE WHEN candidate.canonical_file_id IS NULL THEN 1 ELSE 0 END) "
          "OVER (ORDER BY staged.rowid)), "
          "staged.dir_id, staged.leaf_name, staged.hash, staged.size_bytes, "
          "staged.media_type, staged.width, staged.height, staged.created_ms, "
          "staged.modified_ms, staged.accessed_ms, "
          "staged.volume_serial, staged.physical_file_id, "
          "staged.change_time_100ns, staged.link_count, staged.reparse_tag, staged.attributes, ?, "
          "staged.discovery_session_id, ")
        + firstIndexedExpr
        + QStringLiteral(
          ", MAX(COALESCE(saved.last_attempt_ms, 0), ?), "
          "MAX(COALESCE(saved.last_successful_ms, 0), ?), "
          "COALESCE(saved.last_manual_run_id, 0) "
          "FROM temp.partial_merge_candidates AS candidate "
          "JOIN scan_stage_files AS staged ON staged.rowid = candidate.rowid "
          "LEFT JOIN temp.partial_merge_validation_state AS saved "
          "ON saved.file_id = candidate.canonical_file_id "
          "WHERE staged.last_seen_run = ? AND candidate.refresh_only = 0 ORDER BY staged.rowid")))
  {
    return rollback(insertFiles.lastError().text());
  }
  int insertBindIndex = 0;
  insertFiles.bindValue(insertBindIndex++, baseFileId);
  insertFiles.bindValue(insertBindIndex++, runId);
  if (hasScanPublishRows)
  {
    insertFiles.bindValue(insertBindIndex++, runId);
  }
  insertFiles.bindValue(insertBindIndex++, validationMs);
  insertFiles.bindValue(insertBindIndex++, validationMs);
  insertFiles.bindValue(insertBindIndex++, validationMs);
  insertFiles.bindValue(insertBindIndex++, runId);
  if (!insertFiles.exec())
  {
    return rollback(insertFiles.lastError().text());
  }
  insertFilesNs = publicationStatementTimer.nsecsElapsed();
  insertedFileRows = insertFiles.numRowsAffected();
  publicationStatementTimer.restart();

  if (refreshCandidateRows > 0)
  {
    QSqlQuery refreshFilesQuery(database);
    if (!refreshFilesQuery.prepare(QStringLiteral(
          "UPDATE files SET last_seen_run=?, discovery_session_id=("
          "SELECT refresh.discovery_session_id FROM temp.partial_merge_refresh_files AS refresh "
          "WHERE refresh.file_id=files.file_id),"
          "last_attempt_ms=MAX(last_attempt_ms,?),"
          "last_successful_ms=MAX(last_successful_ms,?) "
          "WHERE file_id IN (SELECT file_id FROM temp.partial_merge_refresh_files)")))
    {
      return rollback(refreshFilesQuery.lastError().text());
    }
    refreshFilesQuery.bindValue(0, runId);
    refreshFilesQuery.bindValue(1, validationMs);
    refreshFilesQuery.bindValue(2, validationMs);
    if (!refreshFilesQuery.exec()
        || refreshFilesQuery.numRowsAffected() != refreshCandidateRows)
    {
      return rollback(
        refreshFilesQuery.lastError().text().isEmpty()
          ? QStringLiteral("The refresh-only partial merge set changed unexpectedly.")
          : refreshFilesQuery.lastError().text());
    }
    refreshedFileRows = refreshFilesQuery.numRowsAffected();
  }
  refreshFilesNs = publicationStatementTimer.nsecsElapsed();
  publishFilesNs = phaseTimer.nsecsElapsed();
  phaseTimer.restart();

  QSqlQuery cleanupPresenceQuery(database);
  if (!cleanupPresenceQuery.exec(QStringLiteral(
        "SELECT EXISTS(SELECT 1 FROM cache_validation_findings), "
        "EXISTS(SELECT 1 FROM cache_validation_requeue WHERE state<>1)"))
      || !cleanupPresenceQuery.next())
  {
    return rollback(cleanupPresenceQuery.lastError().text());
  }
  const bool hasFindingsToClear = cleanupPresenceQuery.value(0).toInt() != 0;
  const bool hasRequeueToClear = cleanupPresenceQuery.value(1).toInt() != 0;
  cleanupPresenceQuery.finish();

  if (hasFindingsToClear || hasRequeueToClear)
  {
    QVector<QByteArray> publishedCandidatePathKeys;
    {
      QSqlQuery selectCandidateKeys(database);
      if (!selectCandidateKeys.exec(QStringLiteral(
            "SELECT dir.dir_key, staged.leaf_name "
            "FROM temp.partial_merge_candidates AS candidate "
            "JOIN scan_stage_files AS staged ON staged.rowid = candidate.rowid "
            "JOIN file_directories AS dir ON dir.dir_id = staged.dir_id")))
      {
        return rollback(selectCandidateKeys.lastError().text());
      }
      while (selectCandidateKeys.next())
      {
        const QByteArray key = dedup::composeBinaryPathKey(
          selectCandidateKeys.value(0).toByteArray(), selectCandidateKeys.value(1).toString());
        if (!key.isEmpty())
        {
          publishedCandidatePathKeys.push_back(key);
        }
      }
      if (selectCandidateKeys.lastError().isValid())
      {
        return rollback(selectCandidateKeys.lastError().text());
      }
    }
    constexpr qsizetype kClearKeyChunkSize = 256;
    for (qsizetype offset = 0; offset < publishedCandidatePathKeys.size();
         offset += kClearKeyChunkSize)
    {
      const qsizetype count =
        qMin<qsizetype>(kClearKeyChunkSize, publishedCandidatePathKeys.size() - offset);
      const QString placeholders = partialSqlPlaceholders(count);
      if (hasFindingsToClear)
      {
        QSqlQuery clearPublishedFindings(database);
        if (!clearPublishedFindings.prepare(
              QStringLiteral("DELETE FROM cache_validation_findings WHERE path_key IN (")
              + placeholders + QLatin1Char(')')))
        {
          return rollback(clearPublishedFindings.lastError().text());
        }
        for (qsizetype index = 0; index < count; ++index)
        {
          clearPublishedFindings.bindValue(
            static_cast<int>(index), publishedCandidatePathKeys.at(offset + index));
        }
        if (!clearPublishedFindings.exec())
        {
          return rollback(clearPublishedFindings.lastError().text());
        }
      }
      if (hasRequeueToClear)
      {
        QSqlQuery clearPublishedRequeue(database);
        if (!clearPublishedRequeue.prepare(
              QStringLiteral(
                "DELETE FROM cache_validation_requeue WHERE state<>1 AND path_key IN (")
              + placeholders + QLatin1Char(')')))
        {
          return rollback(clearPublishedRequeue.lastError().text());
        }
        for (qsizetype index = 0; index < count; ++index)
        {
          clearPublishedRequeue.bindValue(
            static_cast<int>(index), publishedCandidatePathKeys.at(offset + index));
        }
        if (!clearPublishedRequeue.exec())
        {
          return rollback(clearPublishedRequeue.lastError().text());
        }
      }
    }
  }

  QSqlQuery persistedCount(database);
  if (!persistedCount.exec(
        QStringLiteral("SELECT COUNT(*) FROM temp.partial_merge_candidates")))
  {
    return rollback(persistedCount.lastError().text());
  }
  if (!persistedCount.next())
  {
    return rollback(persistedCount.lastError().text());
  }
  result.persistedRows = persistedCount.value(0).toLongLong();
  persistedCount.finish();

  QSqlQuery clearStage(database);
  if (processedStageRows > 0)
  {
    // Only the merged (dir_id, leaf_name) prefix leaves the stage: a crash
    // between pages keeps committed files rows and never finalizes with rows staged.
    clearStage.prepare(QStringLiteral(
      "DELETE FROM scan_stage_files WHERE last_seen_run = ? "
      "AND (dir_id < ? OR (dir_id = ? AND leaf_name <= ?))"));
    clearStage.bindValue(0, runId);
    clearStage.bindValue(1, lastDirId);
    clearStage.bindValue(2, lastDirId);
    clearStage.bindValue(3, lastLeafName);
    if (!clearStage.exec() || clearStage.numRowsAffected() != processedStageRows)
    {
      return rollback(
        clearStage.lastError().text().isEmpty()
          ? QStringLiteral("A staged partial batch changed during publication.")
          : clearStage.lastError().text());
    }
  }

  QSqlQuery remainingStage(database);
  remainingStage.prepare(
    QStringLiteral("SELECT 1 FROM scan_stage_files WHERE last_seen_run = ? LIMIT 1"));
  remainingStage.bindValue(0, runId);
  if (!remainingStage.exec())
  {
    return rollback(remainingStage.lastError().text());
  }
  const bool hasRemainingStage = remainingStage.next();
  remainingStage.finish();

  if (!hasRemainingStage)
  {
    QSqlQuery totalPersisted(database);
    totalPersisted.prepare(QStringLiteral("SELECT COUNT(*) FROM files WHERE last_seen_run = ?"));
    totalPersisted.bindValue(0, runId);
    if (!totalPersisted.exec() || !totalPersisted.next())
    {
      return rollback(totalPersisted.lastError().text());
    }
    const qint64 totalPersistedRows = totalPersisted.value(0).toLongLong();
    totalPersisted.finish();

    QSqlQuery finalizeRun(database);
    const QString finalSql =
      totalPersistedRows > 0
        ? QStringLiteral(
            "UPDATE scan_runs SET finished_ms = ?, is_partial = 1 "
            "WHERE id = ? AND finished_ms = 0 AND is_partial = 1")
        : QStringLiteral(
            "DELETE FROM scan_runs WHERE id = ? AND finished_ms = 0 AND is_partial = 1");
    if (!finalizeRun.prepare(finalSql))
    {
      return rollback(finalizeRun.lastError().text());
    }
    int finalizeBindIndex = 0;
    if (totalPersistedRows > 0)
    {
      finalizeRun.bindValue(finalizeBindIndex++, QDateTime::currentMSecsSinceEpoch());
    }
    finalizeRun.bindValue(finalizeBindIndex, runId);
    if (!finalizeRun.exec() || finalizeRun.numRowsAffected() != 1)
    {
      const QString error = finalizeRun.lastError().isValid()
                              ? finalizeRun.lastError().text()
                              : QStringLiteral("The partial scan run could not be finalized.");
      return rollback(error);
    }
  }
  cleanupNs = phaseTimer.nsecsElapsed();
  phaseTimer.restart();

  if (manageTransaction && !database.commit())
  {
    const QString error = database.lastError().text();
    database.rollback();
    result.errorMessage = error;
    return result;
  }
  commitNs = manageTransaction ? phaseTimer.nsecsElapsed() : qint64{0};
  result.state =
    hasRemainingStage ? StagedRunCleanupBatchState::More : StagedRunCleanupBatchState::Done;
  if (invalidStageRows > 0)
  {
    // Logging performs serialized I/O. Emit one bounded warning for the
    // publication payload, never one warning per rejected staged row.
    qCWarning(dedup::diagnostics::scan).noquote()
      << QStringLiteral("{\"event\":\"partial_stage_invalid_rows\",\"run_id\":%1,"
                        "\"invalid_rows\":%2}")
           .arg(runId).arg(invalidStageRows);
  }
  qCInfo(dedup::diagnostics::scan).noquote()
    << QStringLiteral(
         "{\"event\":\"partial_stage_publication_sql\",\"run_id\":%1,"
         "\"processed_stage_rows\":%2,\"persisted_rows\":%3,"
         "\"verify_run_ns\":%4,\"stage_candidates_ns\":%5,"
         "\"resolve_conflicts_ns\":%6,\"publish_files_ns\":%7,"
         "\"validation_state_ns\":%8,\"cleanup_ns\":%9,"
         "\"commit_ns\":%10,\"total_ns\":%11,"
         "\"discard_newer_path_ns\":%12,\"discard_newer_physical_ns\":%13,"
         "\"discard_same_session_physical_ns\":%14,\"preserve_canonical_ids_ns\":%15,"
         "\"preserve_validation_state_ns\":%16,\"allocate_canonical_ids_ns\":%17,"
         "\"skipped_stage_rows\":%18,\"invalid_stage_rows\":%19,"
         "\"delete_aliases_ns\":%20,\"insert_files_ns\":%21,"
         "\"deleted_alias_rows\":%22,\"inserted_file_rows\":%23,"
         "\"refreshed_file_rows\":%24,\"classify_refresh_only_ns\":%25,"
         "\"materialize_refresh_ns\":%26,\"refresh_files_ns\":%27}")
         .arg(runId)
         .arg(processedStageRows)
         .arg(result.persistedRows)
         .arg(verifyRunNs)
         .arg(stageCandidatesNs)
         .arg(resolveConflictsNs)
         .arg(publishFilesNs)
         .arg(validationStateNs)
         .arg(cleanupNs)
         .arg(commitNs)
         .arg(totalTimer.nsecsElapsed())
         .arg(discardNewerPathConflictsNs)
         .arg(discardNewerPhysicalConflictsNs)
         .arg(discardSameSessionPhysicalAliasesNs)
         .arg(preserveCanonicalIdsNs)
         .arg(preserveValidationStateNs)
         .arg(allocateCanonicalIdsNs)
         .arg(skippedStageRows)
         .arg(invalidStageRows)
         .arg(deleteAliasesNs)
         .arg(insertFilesNs)
         .arg(deletedAliasRows)
         .arg(insertedFileRows)
         .arg(refreshedFileRows)
         .arg(classifyRefreshOnlyNs)
         .arg(materializeRefreshNs)
         .arg(refreshFilesNs);
  return result;
}

[[nodiscard]] JournalPageCommitResult applyJournalPageCommit(
  QSqlDatabase& writeDatabase, const JournalPageCommitEnvelope& envelope)
{
  JournalPageCommitResult deltaResult;
  if (envelope.beforeCommit)
  {
    envelope.beforeCommit();
  }
  if (envelope.stopToken.stop_requested())
  {
    throw DbWriteCoordinator::Cancelled();
  }

  qint64 queueRows = 0;
  for (auto cursor = envelope.queueIdsByVolume.cbegin();
       cursor != envelope.queueIdsByVolume.cend(); ++cursor)
  {
    const qint64 additionalRows = static_cast<qint64>(cursor.value().size());
    queueRows =
      additionalRows > std::numeric_limits<qint64>::max() - queueRows
        ? std::numeric_limits<qint64>::max()
        : queueRows + additionalRows;
  }
  const qint64 changedFrontierRows =
    static_cast<qint64>(envelope.validation.acceptedIds.size())
    + static_cast<qint64>(envelope.validation.rejectedIds.size())
    + static_cast<qint64>(envelope.validation.acceptedJournalIds.size())
    + static_cast<qint64>(envelope.validation.rejectedJournalIds.size());
  const qint64 journalPageTarget = qBound<qint64>(
    qint64{1},
    qMax<qint64>(qint64{1}, qMax(queueRows, changedFrontierRows)),
    static_cast<qint64>(dedup::kMaximumJournalPageRecords));
  const dedup::RollingWalPreparationResult walPreparation =
    dedup::DurableScanState::prepareWalForRollingCommitDetailed(
      writeDatabase, envelope.databasePath, journalPageTarget, 0);
  if (!walPreparation.ready())
  {
    deltaResult.pinnedReader =
      walPreparation.status == dedup::RollingWalPreparationStatus::PinnedReader;
    if (!deltaResult.pinnedReader)
    {
      deltaResult.errorMessage = walPreparation.errorMessage;
    }
    return deltaResult;
  }
  deltaResult.walBytesBefore = walPreparation.admission.currentWalBytes;
  if (envelope.observeWalBoundary)
  {
    envelope.observeWalBoundary(true, deltaResult.walBytesBefore);
  }
  if (!dedup::DurableScanState::maintainRollingSlotStorageReserve(
        envelope.databasePath,
        journalPageTarget,
        0,
        0,
        walPreparation.admission.currentWalBytes,
        nullptr,
        &deltaResult.errorMessage))
  {
    return deltaResult;
  }
  if (!writeDatabase.transaction())
  {
    deltaResult.errorMessage = writeDatabase.lastError().text();
    return deltaResult;
  }
  const auto rollbackDelta = [&](const QString& error) {
    writeDatabase.rollback();
    deltaResult.membershipCheck = {};
    deltaResult.membershipCheckAvailable = false;
    deltaResult.errorMessage = error;
    return deltaResult;
  };
  const QString marked = markStagedRunPartial(writeDatabase, envelope.validation.runId, false);
  if (!marked.isEmpty())
  {
    return rollbackDelta(marked);
  }
  if (!envelope.validation.deletePaths.isEmpty())
  {
    QString deleteError;
    if (!DatabaseManager::deleteFilesByPathFromDatabase(
          writeDatabase, envelope.validation.deletePaths, &deleteError, nullptr, false))
    {
      return rollbackDelta(deleteError);
    }
    QVector<QByteArray> deletedPathKeys;
    deletedPathKeys.reserve(envelope.validation.deletePaths.size());
    for (const QString& path : envelope.validation.deletePaths)
    {
      const auto key = dedup::binaryPathKeyForDatabase(QStringView(path));
      if (key && !key->isEmpty())
      {
        deletedPathKeys.push_back(*key);
      }
    }
    if (!dedup::DurableScanState::clearCacheValidationArtifacts(
          writeDatabase, deletedPathKeys, &deleteError, false))
    {
      return rollbackDelta(deleteError);
    }
  }
  QString ledgerError;
  if (!envelope.ledgerIdentityComplete)
  {
    if (!dedup::DurableScanState::invalidateDiscoveryCandidatePlan(
          writeDatabase, envelope.sessionId, &ledgerError))
    {
      return rollbackDelta(ledgerError);
    }
    deltaResult.candidatePlanInvalidated = true;
  }
  else
  {
    // A journal delete/rename is a cache tombstone, not a same-generation
    // discovery-membership removal.  The membership is the append-only
    // target for this fenced plan; dropping it here would lower the exact
    // discovered total and make a later bounded page able to validate the
    // same plan against a different denominator.  Cache deletion and its
    // validation-artifact cleanup were already performed above.  Register
    // only genuinely published locators (including rename destinations),
    // leaving delete-only and rename-source membership rows intact.
    if (!dedup::DurableScanState::registerDiscoveryCandidatePathKeys(
          writeDatabase, envelope.sessionId, envelope.upsertPathKeys, nullptr, &ledgerError))
    {
      return rollbackDelta(ledgerError);
    }
  }
  while (true)
  {
    const PartialMergeBatchResult merged =
      mergePartialStagedRunAtomically(
        writeDatabase, envelope.validation.runId, 512, {}, false, true);
    if (!merged.errorMessage.isEmpty())
    {
      return rollbackDelta(merged.errorMessage);
    }
    deltaResult.mergedRows =
      merged.persistedRows > std::numeric_limits<qint64>::max() - deltaResult.mergedRows
        ? std::numeric_limits<qint64>::max()
        : deltaResult.mergedRows + merged.persistedRows;
    if (merged.state == StagedRunCleanupBatchState::Done)
    {
      break;
    }
  }
  QString frontierError;
  bool membershipCheckAttempted = false;
  const auto readMembershipReceipt = [&]() {
    QSqlQuery receipt(writeDatabase);
    if (!receipt.prepare(QStringLiteral(
          "SELECT unique_checked_count,unique_checked_count_valid "
          "FROM scan_discovery_sessions WHERE id=? AND generation=?")))
    {
      frontierError = receipt.lastError().text();
      return false;
    }
    receipt.bindValue(0, envelope.sessionId);
    receipt.bindValue(1, envelope.candidatePlanIdentity.generation);
    if (!receipt.exec() || !receipt.next())
    {
      frontierError = receipt.lastError().text().isEmpty()
        ? QStringLiteral("The unique checked receipt session was not found.")
        : receipt.lastError().text();
      return false;
    }
    deltaResult.membershipCheck.uniqueCheckedCount =
      qMax<qint64>(0, receipt.value(0).toLongLong());
    deltaResult.membershipCheck.uniqueCheckedCountValid = receipt.value(1).toBool();
    deltaResult.membershipCheckAvailable = true;
    return true;
  };
  if (!dedup::DurableScanState::finishFileCandidates(
        writeDatabase,
        envelope.sessionId,
        envelope.validation.acceptedIds,
        envelope.validation.rejectedIds,
        QStringLiteral("Candidate could not be validated."),
        &frontierError,
        false,
        &deltaResult.directoryCompletions,
        &deltaResult.membershipCheck))
  {
    return rollbackDelta(frontierError);
  }
  membershipCheckAttempted = !envelope.validation.acceptedIds.isEmpty()
    || !envelope.validation.rejectedIds.isEmpty();
  if (!dedup::DurableScanState::finishCacheValidationRequeue(
        writeDatabase,
        envelope.validation.acceptedCacheRequeueKeys,
        envelope.validation.rejectedCacheRequeueKeys,
        QStringLiteral("The changed path could not be validated safely."),
        &frontierError,
        false))
  {
    return rollbackDelta(frontierError);
  }
  if ((!envelope.validation.acceptedJournalIds.isEmpty()
       || !envelope.validation.rejectedJournalIds.isEmpty())
      && !dedup::DurableScanState::finishJournalCandidates(
        writeDatabase, envelope.sessionId, envelope.validation.journalIdentity,
        envelope.validation.runId, envelope.validation.journalLeaseToken,
        envelope.validation.acceptedJournalIds, envelope.validation.rejectedJournalIds,
        QStringLiteral("The journal candidate could not be validated safely."),
        nullptr, &frontierError, false,
        &deltaResult.membershipCheck))
  {
    return rollbackDelta(frontierError);
  }
  membershipCheckAttempted = membershipCheckAttempted
    || !envelope.validation.acceptedJournalIds.isEmpty()
    || !envelope.validation.rejectedJournalIds.isEmpty();
  if (!deltaResult.candidatePlanInvalidated)
  {
    // A native journal page can validate locators without a normal frontier
    // row or a materialized journal-candidate lease. Count only that page's
    // proven membership, in this same publication transaction. Queue rows
    // alone are not evidence of a checked file (many are ignored metadata).
    QSet<QByteArray> checkedKeys(
      envelope.upsertPathKeys.cbegin(), envelope.upsertPathKeys.cend());
    for (const QByteArray& pathKey : envelope.deletePathKeys)
    {
      // A safely applied tombstone checks an existing plan member once.
      // Historical cache rows outside this plan must not create membership
      // merely because their locators were removed by the journal page.
      QString lookupError;
      const std::optional<int> memberGeneration =
        dedup::DurableScanState::lookupCandidateMembershipPlanGeneration(
          writeDatabase, envelope.sessionId, pathKey, &lookupError);
      if (!memberGeneration.has_value())
      {
        return rollbackDelta(
          lookupError.isEmpty() ? QStringLiteral("Membership verification failed.") : lookupError);
      }
      if (*memberGeneration == envelope.candidatePlanIdentity.generation)
      {
        checkedKeys.insert(pathKey);
      }
    }
    if (!dedup::DurableScanState::markCandidateMembershipsCheckedInTransaction(
          writeDatabase, envelope.sessionId, envelope.candidatePlanIdentity,
          QVector<QByteArray>(checkedKeys.cbegin(), checkedKeys.cend()),
          nullptr, &frontierError, false))
    {
      return rollbackDelta(frontierError);
    }
    membershipCheckAttempted = membershipCheckAttempted || !checkedKeys.isEmpty();
  }
  if (membershipCheckAttempted && !deltaResult.candidatePlanInvalidated
      && !readMembershipReceipt())
  {
    return rollbackDelta(frontierError);
  }
  for (auto cursor = envelope.cursorByVolume.cbegin();
       cursor != envelope.cursorByVolume.cend(); ++cursor)
  {
    QSqlQuery fence(writeDatabase);
    fence.prepare(QStringLiteral(
      "UPDATE scan_discovery_volumes SET fence_usn = MAX(fence_usn, ?), state = 2 "
      "WHERE session_id = ? AND volume_key = ? AND cursor_usn <= ?"));
    fence.bindValue(0, envelope.fenceByVolume.value(cursor.key(), cursor.value()));
    fence.bindValue(1, envelope.sessionId);
    fence.bindValue(2, cursor.key());
    fence.bindValue(3, cursor.value());
    if (!fence.exec() || fence.numRowsAffected() != 1)
    {
      return rollbackDelta(
        fence.lastError().text().isEmpty()
          ? QStringLiteral("Delta journal fence could not be installed.")
          : fence.lastError().text());
    }
    QString checkpointError;
    if (!dedup::DurableScanState::commitJournalPage(
          writeDatabase,
          envelope.sessionId,
          cursor.key(),
          envelope.queueIdsByVolume.value(cursor.key()),
          {},
          cursor.value(),
          &checkpointError,
          false))
    {
      return rollbackDelta(checkpointError);
    }
    QSqlQuery volumeJournalCheckpoint(writeDatabase);
    volumeJournalCheckpoint.prepare(QStringLiteral(
      "UPDATE scan_volume_journals SET next_usn = ?, "
      "completed_run = CASE WHEN ? > 0 THEN ? ELSE completed_run END, updated_ms = ? "
      "WHERE scope_set_key = ? AND volume_serial = ?"));
    volumeJournalCheckpoint.bindValue(0, cursor.value());
    volumeJournalCheckpoint.bindValue(1, deltaResult.mergedRows);
    volumeJournalCheckpoint.bindValue(2, envelope.validation.runId);
    volumeJournalCheckpoint.bindValue(3, QDateTime::currentMSecsSinceEpoch());
    volumeJournalCheckpoint.bindValue(4, envelope.checkpointScopeSetKey);
    std::uint64_t serial = 0;
    if (!dedup::volumeSerialFromBytes(cursor.key(), &serial))
    {
      return rollbackDelta(QStringLiteral("Delta volume identity is invalid."));
    }
    volumeJournalCheckpoint.bindValue(5, dedup::unsignedIdentityValueToSqlInteger(serial));
    if (!volumeJournalCheckpoint.exec())
    {
      return rollbackDelta(volumeJournalCheckpoint.lastError().text());
    }
  }
  try
  {
    if (envelope.afterAppliedBeforeCommit)
    {
      envelope.afterAppliedBeforeCommit();
    }
  }
  catch (...)
  {
    writeDatabase.rollback();
    throw;
  }
  if (envelope.stopToken.stop_requested())
  {
    writeDatabase.rollback();
    throw DbWriteCoordinator::Cancelled();
  }
  if (!envelope.reconciliationMorePending)
  {
    QSqlQuery finishVolume(writeDatabase);
    finishVolume.prepare(QStringLiteral(
      "UPDATE scan_discovery_volumes SET state = 3 "
      "WHERE session_id = ? AND volume_key = ? AND cursor_usn = fence_usn"));
    for (auto cursor = envelope.cursorByVolume.cbegin();
         cursor != envelope.cursorByVolume.cend(); ++cursor)
    {
      finishVolume.bindValue(0, envelope.sessionId);
      finishVolume.bindValue(1, cursor.key());
      if (!finishVolume.exec() || finishVolume.numRowsAffected() != 1)
      {
        return rollbackDelta(
          finishVolume.lastError().text().isEmpty()
            ? QStringLiteral("The applied journal volume could not be finalized.")
            : finishVolume.lastError().text());
      }
      finishVolume.finish();
    }
  }
  if (dedup::journalReconciliationCanComplete(
        envelope.reconciliationMorePending, envelope.fallbackVolumeKeys))
  {
    QString completionError;
    if (!dedup::DurableScanState::completeSession(
          writeDatabase, envelope.sessionId, &completionError, false))
    {
      return rollbackDelta(completionError);
    }
  }
  if (!writeDatabase.commit())
  {
    return rollbackDelta(writeDatabase.lastError().text());
  }
  if (envelope.afterCommitted)
  {
    envelope.afterCommitted(deltaResult.directoryCompletions,
      deltaResult.membershipCheckAvailable && !deltaResult.candidatePlanInvalidated
        ? &deltaResult.membershipCheck : nullptr);
  }
  const dedup::WalFileSizeResult wal =
    dedup::DurableScanState::inspectWalFileSize(envelope.databasePath);
  if (!wal.known)
  {
    // The page is already durable; a failed post-commit size probe is only
    // diagnostic and must not be reported as a failed commit.
    qCWarning(dedup::diagnostics::scan).noquote()
      << QStringLiteral("Journal page WAL size probe failed after commit: %1")
           .arg(wal.errorMessage);
    return deltaResult;
  }
  deltaResult.walBytesAfter = wal.bytes;
  if (envelope.observeWalBoundary)
  {
    envelope.observeWalBoundary(false, deltaResult.walBytesAfter);
  }
  return deltaResult;
}

void StagedRunCleanupPump::start(
  const std::shared_ptr<DbWriteCoordinator>& coordinator,
  const qint64 runId,
  const int batchSize,
  std::function<void()> beforeBatchForTesting){
  if (!coordinator || runId <= 0)
  {
    return;
  }
  auto pump = std::shared_ptr<StagedRunCleanupPump>(new StagedRunCleanupPump(
    coordinator->continuationPort(),
    runId,
    0,
    batchSize,
    coordinator->stopToken(),
    Mode::Cleanup,
    {},
    {},
    0,
    {},
    {},
    std::move(beforeBatchForTesting)));
  static_cast<void>(pump->schedule());
}

bool StagedRunCleanupPump::startPartial(
  const std::shared_ptr<DbWriteCoordinator>& coordinator,
  const qint64 runId,
  const qint64 discoverySessionId,
  const int batchSize,
  QVector<StagedFileRecord> pendingRecords,
  QVector<qint64> acceptedIds,
  QVector<qint64> rejectedIds,
  std::function<void(const PartialScanPersistenceResult&)> completion,
  std::function<void()> beforeBatchForTesting,
  std::function<ScanUniqueCheckedSnapshot(
    const dedup::CandidateMembershipCheckDelta&)> afterMembershipCommitted,
  const bool deferSessionLeaseReturn){
  if (!coordinator || runId <= 0)
  {
    return false;
  }
  // Persist recovery provenance before handing the cancellation result back
  // to the scan thread.  The preceding staged-write callable can still own
  // the writer when orderly shutdown begins.  This tiny idempotent marker
  // guarantees that an interrupted terminal merge is recovered as partial
  // progress on restart rather than stranded as an unfinished full run.
  try
  {
    const QString markerError = coordinator
                                  ->submitCancellable(
                                    [runId](QSqlDatabase& database) {
                                      return markStagedRunPartial(database, runId);
                                    },
                                    std::stop_token{},
                                    DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
                                  .get();
    if (!markerError.isEmpty())
    {
      qCWarning(dedup::diagnostics::scan).noquote()
        << QStringLiteral("Partial cancellation recovery marker failed for run %1: %2")
             .arg(runId)
             .arg(markerError);
      if (completion)
      {
        completion(PartialScanPersistenceResult{0, markerError});
      }
      return false;
    }
  }
  catch (const std::exception& error)
  {
    qCWarning(dedup::diagnostics::scan).noquote()
      << QStringLiteral("Partial cancellation recovery marker threw for run %1: %2")
           .arg(runId)
           .arg(QString::fromUtf8(error.what()));
    if (completion)
    {
      completion(PartialScanPersistenceResult{0, QString::fromUtf8(error.what())});
    }
    return false;
  }
  auto pump = std::shared_ptr<StagedRunCleanupPump>(new StagedRunCleanupPump(
    coordinator->continuationPort(),
    runId,
    0,
    batchSize,
    coordinator->stopToken(),
    Mode::PersistPartial,
    std::move(pendingRecords),
    std::move(completion),
    discoverySessionId,
    std::move(acceptedIds),
    std::move(rejectedIds),
    std::move(beforeBatchForTesting),
    std::move(afterMembershipCommitted),
    deferSessionLeaseReturn));
  return pump->scheduleBootstrap();
}

void StagedRunCleanupPump::resumeExistingStagedRuns(
  const std::shared_ptr<DbWriteCoordinator>& coordinator,
  const qint64 maximumRunId,
  const int batchSize,
  std::function<void()> beforeBatchForTesting,
  std::function<void(std::function<void()>)> scheduleGateForTesting){
  if (!coordinator || maximumRunId <= 0)
  {
    return;
  }
  auto pump = std::shared_ptr<StagedRunCleanupPump>(new StagedRunCleanupPump(
    coordinator->continuationPort(),
    0,
    maximumRunId,
    batchSize,
    coordinator->stopToken(),
    Mode::Discover,
    {},
    {},
    0,
    {},
    {},
    std::move(beforeBatchForTesting),
    {},
    false,
    std::move(scheduleGateForTesting)));
  static_cast<void>(pump->schedule());
}

StagedRunCleanupPump::StagedRunCleanupPump(
  DbWriteCoordinator::ContinuationPort continuationPort,
  const qint64 runId,
  const qint64 maximumRunId,
  const int batchSize,
  std::stop_token stopToken,
  const Mode mode,
  QVector<StagedFileRecord> bootstrapRecords,
  std::function<void(const PartialScanPersistenceResult&)> completion,
  const qint64 discoverySessionId,
  QVector<qint64> acceptedIds,
  QVector<qint64> rejectedIds,
  std::function<void()> beforeBatchForTesting,
  std::function<ScanUniqueCheckedSnapshot(
    const dedup::CandidateMembershipCheckDelta&)> afterMembershipCommitted,
  const bool deferSessionLeaseReturn,
  std::function<void(std::function<void()>)> scheduleGateForTesting): m_continuationPort(std::move(continuationPort))
  , m_runId(runId)
  , m_maximumRunId(maximumRunId)
  , m_batchSize(qMax(1, batchSize))
  , m_stopToken(std::move(stopToken))
  , m_mode(mode)
  , m_bootstrapRecords(std::move(bootstrapRecords))
  , m_completion(std::move(completion))
  , m_discoverySessionId(discoverySessionId)
  , m_acceptedIds(std::move(acceptedIds))
  , m_rejectedIds(std::move(rejectedIds))
  , m_beforeBatchForTesting(std::move(beforeBatchForTesting))
  , m_scheduleGateForTesting(std::move(scheduleGateForTesting))
  , m_afterMembershipCommitted(std::move(afterMembershipCommitted))
  , m_deferSessionLeaseReturn(deferSessionLeaseReturn)
{}

bool StagedRunCleanupPump::scheduleBootstrap(){
  if (m_stopToken.stop_requested())
  {
    completePartial(
      PartialScanPersistenceResult{
        0, QStringLiteral("Database shutdown interrupted partial scan persistence.")});
    return false;
  }
  const std::shared_ptr<StagedRunCleanupPump> self = shared_from_this();
  if (!m_continuationPort.submitTerminal(
        [self](QSqlDatabase& database) { self->runBootstrap(database); }))
  {
    completePartial(
      PartialScanPersistenceResult{
        0, QStringLiteral("Database writer could not queue partial scan persistence.")});
    return false;
  }
  return true;
}

bool StagedRunCleanupPump::schedule(){
  if (m_stopToken.stop_requested())
  {
    if (m_mode == Mode::PersistPartial)
    {
      completePartial(
        PartialScanPersistenceResult{
          m_persistedRows,
          QStringLiteral("Database shutdown interrupted partial scan persistence.")});
    }
    return false;
  }
  const std::shared_ptr<StagedRunCleanupPump> self = shared_from_this();
  auto submitBatch = [self]() {
    if (self->m_stopToken.stop_requested())
    {
      if (self->m_mode == Mode::PersistPartial)
      {
        self->completePartial(
          PartialScanPersistenceResult{
            self->m_persistedRows,
            QStringLiteral("Database shutdown interrupted partial scan persistence.")});
      }
      return false;
    }
    if (!self->m_continuationPort.submit([self](QSqlDatabase& database) { self->runBatch(database); }))
    {
      if (self->m_mode == Mode::PersistPartial)
      {
        self->completePartial(
          PartialScanPersistenceResult{
            self->m_persistedRows,
            QStringLiteral("Database writer could not continue partial scan persistence.")});
      }
      else
      {
        qCWarning(dedup::diagnostics::scan).noquote()
          << QStringLiteral(
               "Database writer refused a staged-run cleanup batch (run %1); the remaining "
               "staged rows are handled at the next scan start.")
               .arg(self->m_runId);
      }
      return false;
    }
    return true;
  };
  if (m_scheduleGateForTesting)
  {
    m_scheduleGateForTesting([submitBatch = std::move(submitBatch)]() mutable {
      static_cast<void>(submitBatch());
    });
    return true;
  }
  return submitBatch();
}

void StagedRunCleanupPump::runBootstrap(QSqlDatabase& database){
  if (m_discoverySessionId > 0)
  {
    if (!database.transaction())
    {
      completePartial(PartialScanPersistenceResult{0, database.lastError().text()});
      return;
    }
    const auto rollbackAtomic = [&](const QString& error) {
      database.rollback();
      m_bootstrapRecords.clear();
      m_bootstrapRecords.squeeze();
      m_acceptedIds.clear();
      m_rejectedIds.clear();
      QString completionError = error;
      QString leaseError;
      if (!m_deferSessionLeaseReturn
          && !dedup::DurableScanState::returnOutstandingLeases(
            database, m_discoverySessionId, &leaseError))
      {
        completionError += QStringLiteral(" Durable leases could not be returned: ")
                           + leaseError;
      }
      completePartial(PartialScanPersistenceResult{0, completionError});
    };
    const QString writeError =
      writeStagedFileRecords(database, m_bootstrapRecords, m_runId, false);
    if (!writeError.isEmpty())
    {
      rollbackAtomic(writeError);
      return;
    }
    const QString markerError = markStagedRunPartial(database, m_runId, false);
    if (!markerError.isEmpty())
    {
      rollbackAtomic(markerError);
      return;
    }
    while (true)
    {
      const PartialMergeBatchResult merged =
        // This terminal continuation owns the cancellation boundary.  Once
        // accepted, orderly writer shutdown must not turn a valid partial
        // prefix back into an unfinished run; crash recovery remains the
        // fallback only for an actual process interruption.
        mergePartialStagedRunAtomically(database, m_runId, m_batchSize, {}, false);
      if (!merged.errorMessage.isEmpty())
      {
        rollbackAtomic(merged.errorMessage);
        return;
      }
      m_persistedRows =
        merged.persistedRows > std::numeric_limits<qint64>::max() - m_persistedRows
          ? std::numeric_limits<qint64>::max()
          : m_persistedRows + merged.persistedRows;
      if (merged.state == StagedRunCleanupBatchState::Done)
      {
        break;
      }
    }
    QString frontierError;
    dedup::CandidateMembershipCheckDelta membershipDelta;
    if (!dedup::DurableScanState::finishFileCandidates(
          database,
          m_discoverySessionId,
          m_acceptedIds,
          m_rejectedIds,
          QStringLiteral("Candidate could not be validated."),
          &frontierError,
          false,
          nullptr,
          &membershipDelta))
    {
      rollbackAtomic(frontierError);
      return;
    }
    if (m_beforeBatchForTesting)
    {
      try
      {
        m_beforeBatchForTesting();
      }
      catch (const std::exception& error)
      {
        rollbackAtomic(QString::fromUtf8(error.what()));
        return;
      }
      catch (...)
      {
        rollbackAtomic(QStringLiteral("Partial scan persistence failpoint interrupted commit."));
        return;
      }
    }
    if (!database.commit())
    {
      const QString error = database.lastError().text();
      database.rollback();
      rollbackAtomic(error);
      return;
    }
    if (m_afterMembershipCommitted)
    {
      try
      {
        m_uniqueChecked = m_afterMembershipCommitted(membershipDelta);
      }
      catch (const std::exception& error)
      {
        m_uniqueChecked = {};
        logDatabaseWarningNoexcept(
          QStringLiteral("Partial scan unique-membership receipt callback threw: ")
            + QString::fromUtf8(error.what()));
      }
      catch (...)
      {
        m_uniqueChecked = {};
        logDatabaseWarningNoexcept(
          "Partial scan unique-membership receipt callback threw.");
      }
    }
    m_bootstrapRecords.clear();
    m_bootstrapRecords.squeeze();
    m_acceptedIds.clear();
    m_rejectedIds.clear();
    QString leaseError;
    if (!m_deferSessionLeaseReturn
        && !dedup::DurableScanState::returnOutstandingLeases(
          database, m_discoverySessionId, &leaseError))
    {
      // The partial rows are already committed; startup recovery returns
      // any lease this follow-up could not.
      logDatabaseWarningNoexcept(
        QStringLiteral("Partial scan lease return failed after commit: ")
          + (leaseError.isEmpty() ? QStringLiteral("unknown error") : leaseError));
    }
    PartialScanPersistenceResult completed{m_persistedRows, {}};
    completed.uniqueChecked = m_uniqueChecked;
    completePartial(completed);
    return;
  }

  // Commit the recovery marker independently. If the final in-memory batch
  // then fails, startup recovery can still merge every prefix that was
  // staged before cancellation.
  const QString markerError = markStagedRunPartial(database, m_runId);
  if (!markerError.isEmpty())
  {
    m_bootstrapRecords.clear();
    m_bootstrapRecords.squeeze();
    completePartial(PartialScanPersistenceResult{0, markerError});
    return;
  }

  const QString writeError = writeStagedFileRecords(database, m_bootstrapRecords, m_runId);
  m_bootstrapRecords.clear();
  m_bootstrapRecords.squeeze();
  if (!writeError.isEmpty())
  {
    completePartial(PartialScanPersistenceResult{0, writeError});
    return;
  }
  // Continue inside the accepted writer task. This closes the bootstrap /
  // finalization queue gap, including the zero-stage case, and keeps the
  // partial marker plus visible merge under one writer lifetime.
  runBatch(database);
}

void StagedRunCleanupPump::runBatch(QSqlDatabase& database){
  if (m_beforeBatchForTesting)
  {
    m_beforeBatchForTesting();
  }
  if (m_stopToken.stop_requested())
  {
    if (m_mode == Mode::PersistPartial)
    {
      completePartial(
        PartialScanPersistenceResult{
          m_persistedRows,
          QStringLiteral("Database shutdown interrupted partial scan persistence.")});
    }
    return;
  }

  qint64 targetRunId = m_runId;
  Mode targetMode = m_mode;
  if (targetRunId <= 0)
  {
    const StagedRunLookup lookup = oldestRunWithStagedRows(database, m_maximumRunId);
    if (lookup.error || lookup.runId <= 0)
    {
      return;
    }
    targetRunId = lookup.runId;
    targetMode = lookup.persistPartial ? Mode::PersistPartial : Mode::Cleanup;
  }

  PartialMergeBatchResult partialResult;
  const StagedRunCleanupBatchState state =
    targetMode == Mode::PersistPartial
      ? (partialResult =
           mergePartialStagedRunAtomically(database, targetRunId, m_batchSize, m_stopToken))
          .state
      : deleteStagedRunBatch(database, targetRunId, m_batchSize);
  if (targetMode == Mode::PersistPartial && partialResult.persistedRows > 0)
  {
    m_persistedRows =
      partialResult.persistedRows > std::numeric_limits<qint64>::max() - m_persistedRows
        ? std::numeric_limits<qint64>::max()
        : m_persistedRows + partialResult.persistedRows;
  }
  if (
    state == StagedRunCleanupBatchState::Error
    || (m_runId > 0 && state == StagedRunCleanupBatchState::Done))
  {
    if (m_mode == Mode::PersistPartial)
    {
      completePartial(
        PartialScanPersistenceResult{m_persistedRows, partialResult.errorMessage});
    }
    return;
  }
  if (!m_stopToken.stop_requested())
  {
    // Requeue at the tail so scans, scope saves, and maintenance writes can
    // run between bounded cleanup transactions.
    static_cast<void>(schedule());
  }
}

void StagedRunCleanupPump::completePartial(const PartialScanPersistenceResult& result) noexcept{
  if (m_completionPublished)
  {
    return;
  }
  m_completionPublished = true;
  if (!m_completion)
  {
    return;
  }
  PartialScanPersistenceResult published = result;
  published.uniqueChecked = m_uniqueChecked;
  try
  {
    m_completion(published);
  }
  catch (...)
  {
    // Completion is an observation boundary. Persistence has already
    // committed (or failed) and must not be unwound by UI callback code.
    logDatabaseWarningNoexcept(
      "Partial scan persistence completion callback threw; the committed result remains "
      "unchanged.");
  }
  m_completion = {};
}

SuccessfulFilePrunePump::SuccessfulFilePrunePump(
  const std::shared_ptr<DbWriteCoordinator>& writer, const std::stop_token scanStop,
  const ScanRequest& request): m_port(writer->continuationPort()), m_writerStop(writer->stopToken()),
    m_scanStop(scanStop), m_cancellation(request.context.cancellationToken),
    m_queueLimit(request.successfulFilePruneQueueLimitOverrideForTesting > 0
      ? std::min(4096, request.successfulFilePruneQueueLimitOverrideForTesting) : 4096),
    m_beforePage(request.beforeFrontierPruneForTesting),
    m_observer(request.observeSuccessfulFilePrunePageForTesting)
{}

void SuccessfulFilePrunePump::bind(const qint64 sessionId, const int generation) noexcept{
  try
  {
    std::lock_guard lock(m_mutex);
    if (sessionId <= 0 || generation <= 0 || sessionId < m_sessionId
        || (sessionId == m_sessionId && generation <= m_generation))
      return;
    m_sessionId = sessionId;
    m_generation = generation;
    ++m_revision;
    m_pending.clear();
    m_pendingSet.clear();
    m_target = 0;
    m_targetCursor = {};
    m_sweepCursor = {};
    m_sweepPending = true;
    m_resweepNeeded = false;
    m_sawOverflow = false;
    scheduleLocked();
  }
  catch (...)
  {
    // Optional maintenance must never invalidate an already committed scan.
  }
}

void SuccessfulFilePrunePump::completed(const qint64 sessionId, const QVector<qint64>& directoryIds) noexcept{
  try
  {
    if (directoryIds.isEmpty())
      return;
    std::lock_guard lock(m_mutex);
    if (sessionId != m_sessionId)
      return;
    for (const qint64 id : directoryIds)
    {
      if (id <= 0 || m_pendingSet.contains(id))
        continue;
      if (m_pendingSet.size() >= m_queueLimit)
      {
        // One overflow flag coalesces any number of dropped notifications.
        // No completed directory is permanently lost if the queue fills.
        m_resweepNeeded = true;
        m_sawOverflow = true;
        continue;
      }
      m_pending.push_back(id);
      m_pendingSet.insert(id);
    }
    scheduleLocked();
  }
  catch (...)
  {
    // A future scan's startup sweep also finds notifications lost to OOM.
  }
}

void SuccessfulFilePrunePump::nudge() noexcept{
  try
  {
    std::lock_guard lock(m_mutex);
    if (m_sessionId <= 0 || m_generation <= 0)
      return;
    if (m_resweepNeeded && m_target == 0 && m_pending.empty())
    {
      m_sweepCursor = {};
      m_sweepPending = true;
      m_resweepNeeded = false;
    }
    scheduleLocked();
  }
  catch (...)
  {
  }
}

bool SuccessfulFilePrunePump::stopped() const noexcept{
  return m_writerStop.stop_requested() || m_scanStop.stop_requested()
    || (m_cancellation && m_cancellation->load(std::memory_order_acquire));
}

void SuccessfulFilePrunePump::scheduleLocked(){
  if (m_scheduled || stopped())
    return;
  if (!m_sweepPending && m_resweepNeeded && m_target == 0 && m_pending.empty())
  {
    m_sweepCursor = {};
    m_sweepPending = true;
    m_resweepNeeded = false;
  }
  if (!m_sweepPending && m_target == 0 && m_pending.empty())
    return;
  m_scheduled = true;
  const auto self = shared_from_this();
  try
  {
    if (!m_port.submit([self](QSqlDatabase& database) { self->runPage(database); }))
      m_scheduled = false;
  }
  catch (...)
  {
    m_scheduled = false;
  }
}

void SuccessfulFilePrunePump::runPage(QSqlDatabase& database){
  qint64 sessionId = 0;
  int generation = 0;
  quint64 revision = 0;
  qint64 target = 0;
  qsizetype pendingCount = 0;
  bool sawOverflow = false;
  dedup::SuccessfulFilePruneCursor cursor;
  {
    std::lock_guard lock(m_mutex);
    if (stopped())
    {
      m_scheduled = false;
      return;
    }
    if (m_target == 0 && !m_pending.empty())
    {
      m_target = m_pending.front();
      m_pending.pop_front();
      m_targetCursor = {};
    }
    // Alternate startup/backlog sweeps with notifications so neither old
    // work nor a continuous stream of newly completed folders can starve.
    const bool useSweep = m_sweepPending && (m_target == 0 || m_preferSweep);
    m_preferSweep = !useSweep;
    target = useSweep ? 0 : m_target;
    cursor = useSweep ? m_sweepCursor : m_targetCursor;
    sessionId = m_sessionId;
    generation = m_generation;
    revision = m_revision;
    pendingCount = m_pendingSet.size();
    sawOverflow = m_sawOverflow;
  }
  QString error;
  std::optional<dedup::SuccessfulFilePrunePageResult> result;
  try
  {
    if (m_beforePage)
      m_beforePage();
    if (!stopped())
      result = dedup::DurableScanState::pruneSuccessfulFileWorkPage(
        database, sessionId, generation, target, cursor, &error, 256, 2048);
  }
  catch (const std::exception& exception)
  {
    database.rollback();
    error = QString::fromUtf8(exception.what());
  }
  catch (...)
  {
    database.rollback();
    error = QStringLiteral("Successful-file maintenance could not finish its page.");
  }
  if (!error.isEmpty())
  {
    qCWarning(dedup::diagnostics::scan).noquote()
      << QStringLiteral("successful_file_prune_deferred session=%1 generation=%2 detail=%3")
           .arg(sessionId).arg(generation).arg(error);
  }
  if (result && m_observer)
  {
    try { m_observer(result->rowsRemoved, result->filesExamined, pendingCount, sawOverflow); }
    catch (...) { /* A test observer cannot change the committed scan outcome. */ }
  }
  std::lock_guard lock(m_mutex);
  m_scheduled = false;
  if (revision != m_revision)
  {
    scheduleLocked();
    return;
  }
  if (result)
  {
    if (target == 0)
    {
      m_sweepCursor = cursor;
      m_sweepPending = !cursor.complete;
    }
    else
    {
      m_targetCursor = cursor;
      if (cursor.complete)
      {
        m_pendingSet.remove(target);
        m_target = 0;
        m_targetCursor = {};
      }
    }
  }
  // A blocked or failed page waits for a fresh committed completion signal.
  // In particular, never spin on a pinned WAL or an invalid plan.
  if (result && result->eligible && !result->blockedByWal)
    scheduleLocked();
}

void invokeBeforePreparedLeaseCleanupForTesting(
  const ScanRequest& request,
  const qint64 runId)
{
  if (!request.beforePreparedLeaseCleanupForTesting || runId <= 0)
  {
    return;
  }
  try
  {
    // This callback is deliberately outside the serialized writer task. A
    // test may use an independent connection, but a faulty test hook must
    // never escape operation retirement or skip the real cleanup attempt.
    request.beforePreparedLeaseCleanupForTesting(runId);
  }
  catch (const std::exception& error)
  {
    qCWarning(dedup::diagnostics::scan).noquote()
      << QStringLiteral("Prepared cleanup test hook failed: %1")
           .arg(QString::fromUtf8(error.what()));
  }
  catch (...)
  {
    qCWarning(dedup::diagnostics::scan)
      << QStringLiteral("Prepared cleanup test hook failed with an unknown exception.");
  }
}

// A Prepared slot that deferred a slow volume has already made the deferral,
// its healthy prefix and its exact lease return durable. End the operation as
// a Head deferral does: the deferred volume's pending jobs can only be resumed
// by the explicit Retry slow scope action, so another foreground slot would
// find nothing to lease and trip the no-progress guard. Returns true when the
// completed result was converted into that terminal outcome.
[[nodiscard]] bool endOperationForPreparedSlowVolumeDeferral(ScanResult& prepared)
{
  if (prepared.waitReason != dedup::ScanWaitReason::SlowVolumeDeferred)
  {
    return false;
  }
  prepared.durableFrontierMorePending = false;
  prepared.durableFrontierContinuationToken.clear();
  prepared.baselineCoverageComplete = false;
  return true;
}

[[nodiscard]] QString cleanupPreparedLeaseAndRun(
  QSqlDatabase& writeDatabase,
  const qint64 abandonedRunId,
  const std::optional<PreparedLeaseRecoverySnapshot>& pendingLeaseReturn,
  const bool manageTransaction)
{
  if (pendingLeaseReturn.has_value())
  {
    if (abandonedRunId <= 0 || pendingLeaseReturn->sessionId <= 0
        || pendingLeaseReturn->runId <= 0
        || pendingLeaseReturn->runId != abandonedRunId)
    {
      return QStringLiteral(
        "Prepared exact lease recovery has an invalid or mismatched reserved-run proof.");
    }
    if (!manageTransaction)
    {
      return QStringLiteral(
        "Prepared exact lease recovery requires an owned transaction for its exact prefix.");
    }
  }

  const auto clearPersistedPreparedRole = [&](const qint64 runId) -> QString {
    QString error;
    const auto marker = dedup::DurableScanState::loadPreparedStageRunMarker(
      writeDatabase, runId, &error);
    if (!error.isEmpty() || !marker)
    {
      return error;
    }
    if (!dedup::DurableScanState::clearPreparedStageRunMarker(
          writeDatabase, marker->scanRunId, marker->sessionId, marker->generation,
          marker->leaseRunId, marker->leaseToken, &error, false))
    {
      return error.isEmpty()
        ? QStringLiteral("Prepared stage ownership could not be retired safely.") : error;
    }
    return QString{};
  };

  // A DELETE that matches no rows is not, by itself, proof that recovery is
  // already complete: the run may still be an unfinished reservation which
  // is protected by stage rows, or may have changed to a non-partial run.
  // Treat only an absent or already-finished run as an idempotent success.
  const auto explainNoopRunDelete = [&](const qint64 runId) -> QString {
    QSqlQuery runState(writeDatabase);
    if (!runState.prepare(QStringLiteral(
          "SELECT finished_ms,is_partial FROM scan_runs WHERE id = ?")))
    {
      return runState.lastError().text();
    }
    runState.bindValue(0, runId);
    if (!runState.exec())
    {
      return runState.lastError().text();
    }
    const bool hasRun = runState.next();
    if (!hasRun && runState.lastError().isValid())
    {
      return runState.lastError().text();
    }
    QSqlQuery stageRows(writeDatabase);
    if (!stageRows.prepare(QStringLiteral(
          "SELECT 1 FROM scan_stage_files WHERE last_seen_run = ? LIMIT 1")))
    {
      return stageRows.lastError().text();
    }
    stageRows.bindValue(0, runId);
    if (!stageRows.exec())
    {
      return stageRows.lastError().text();
    }
    if (stageRows.next())
    {
      return QStringLiteral(
        "Prepared reserved run still has stage rows; exact lease recovery remains pending.");
    }
    if (stageRows.lastError().isValid())
    {
      return stageRows.lastError().text();
    }
    if (!hasRun)
    {
      qCDebug(dedup::diagnostics::scan).noquote()
        << QStringLiteral(
             "Prepared exact lease return was already settled; reserved run %1 "
             "was already absent.")
             .arg(runId);
      return QString{};
    }
    if (runState.value(0).toLongLong() != 0)
    {
      qCDebug(dedup::diagnostics::scan).noquote()
        << QStringLiteral(
             "Prepared exact lease return was already settled; reserved run %1 "
             "was already finished.")
             .arg(runId);
      return QString{};
    }
    if (runState.value(1).toInt() != 1)
    {
      return QStringLiteral(
        "Prepared reserved run is unfinished but is not marked partial; exact recovery remains pending.");
    }
    return QStringLiteral(
      "Prepared reserved run could not be deleted after the exact empty-stage proof.");
  };

  const auto deleteEmptyReservedRun = [&](const qint64 runId) -> QString {
    QSqlQuery removeRun(writeDatabase);
    if (!removeRun.prepare(QStringLiteral(
          "DELETE FROM scan_runs WHERE id = ? AND finished_ms = 0 "
          "AND (is_partial = 1 OR EXISTS("
          "SELECT 1 FROM scan_prepared_stage_run_markers AS prepared "
          "WHERE prepared.scan_run_id = scan_runs.id)) AND NOT EXISTS("
          "SELECT 1 FROM scan_stage_files WHERE last_seen_run = ?)")))
    {
      return removeRun.lastError().text();
    }
    removeRun.bindValue(0, runId);
    removeRun.bindValue(1, runId);
    if (!removeRun.exec())
    {
      return removeRun.lastError().text();
    }
    if (removeRun.numRowsAffected() == 1)
    {
      return clearPersistedPreparedRole(runId);
    }
    const QString explanation = explainNoopRunDelete(runId);
    return explanation.isEmpty() ? clearPersistedPreparedRole(runId) : explanation;
  };

  if (!pendingLeaseReturn.has_value())
  {
    if (abandonedRunId <= 0)
    {
      return QString{};
    }
    if (manageTransaction && !writeDatabase.transaction())
    {
      return writeDatabase.lastError().text();
    }
    const QString cleanupError = deleteEmptyReservedRun(abandonedRunId);
    if (!cleanupError.isEmpty())
    {
      if (manageTransaction)
      {
        writeDatabase.rollback();
      }
      return cleanupError;
    }
    if (manageTransaction && !writeDatabase.commit())
    {
      const QString commitError = writeDatabase.lastError().text();
      writeDatabase.rollback();
      return commitError;
    }
    return QString{};
  }

  const QVector<qint64>& fileIds = pendingLeaseReturn->fileIds;
  if (pendingLeaseReturn->sessionId <= 0 || fileIds.isEmpty()
      || fileIds.size() > dedup::kMaximumPendingDiscoveryFiles
      || std::any_of(fileIds.cbegin(), fileIds.cend(), [](const qint64 id) {
           return id <= 0;
         })
      || QSet<qint64>(fileIds.cbegin(), fileIds.cend()).size() != fileIds.size())
  {
    return QStringLiteral(
      "Prepared exact lease recovery contains duplicate or invalid file identifiers.");
  }

  // A live Prepared recovery snapshot normally contains the still-leased
  // subset of the marker's bounded exact prefix: earlier pages may already
  // have been returned while the marker remains until staged-run cleanup
  // completes.  Never allow a snapshot ID outside that marker subset to reset
  // a Head/foreign lease.  Without a marker, rows are still constrained by
  // the session/run proof and the exact-ID fallback probes below.
  const auto validatePendingLeaseAgainstMarker = [&]() -> QString {
    QString markerError;
    const auto marker = dedup::DurableScanState::loadPreparedStageRunMarker(
      writeDatabase, abandonedRunId, &markerError);
    if (!markerError.isEmpty())
    {
      return markerError;
    }
    if (!marker.has_value())
    {
      return QString{};
    }
    if (marker->scanRunId != pendingLeaseReturn->runId
        || marker->sessionId != pendingLeaseReturn->sessionId)
    {
      return QStringLiteral(
        "Prepared exact lease recovery disagrees with the persisted stage-run owner.");
    }
    const QSet<qint64> markerIds(
      marker->leasedFileIds.cbegin(), marker->leasedFileIds.cend());
    for (const qint64 id : fileIds)
    {
      if (!markerIds.contains(id))
      {
        return QStringLiteral(
          "Prepared exact lease recovery contains an identifier outside its persisted stage-run marker.");
      }
    }
    return QString{};
  };

  QString returnError;
  if (manageTransaction && !writeDatabase.transaction())
  {
    return writeDatabase.lastError().text();
  }
  const QString markerProofError = validatePendingLeaseAgainstMarker();
  if (!markerProofError.isEmpty())
  {
    if (manageTransaction)
    {
      writeDatabase.rollback();
    }
    return markerProofError;
  }
  if (dedup::DurableScanState::returnLeasedFileJobs(
        writeDatabase,
        pendingLeaseReturn->sessionId,
        pendingLeaseReturn->fileIds,
        &returnError,
        false))
  {
    if (abandonedRunId <= 0)
    {
      if (!writeDatabase.commit())
      {
        const QString commitError = writeDatabase.lastError().text();
        writeDatabase.rollback();
        return commitError;
      }
      return QString{};
    }
    const QString cleanupError = deleteEmptyReservedRun(abandonedRunId);
    if (!cleanupError.isEmpty())
    {
      if (manageTransaction)
      {
        writeDatabase.rollback();
      }
      return cleanupError;
    }
    if (manageTransaction && !writeDatabase.commit())
    {
      const QString commitError = writeDatabase.lastError().text();
      writeDatabase.rollback();
      return commitError;
    }
    return QString{};
  }

  // The strict return was attempted in the caller-owned transaction.  Roll it
  // back before the idempotent already-settled probe so an SQL failure cannot
  // leak a half-applied lease update into the fallback transaction.
  writeDatabase.rollback();
  if (!writeDatabase.transaction())
  {
    return returnError + QStringLiteral(" ") + writeDatabase.lastError().text();
  }
  const auto rollbackWith = [&](const QString& detail) {
    writeDatabase.rollback();
    return returnError + (detail.isEmpty() ? QString{} : QStringLiteral(" ") + detail);
  };
  const QString fallbackMarkerProofError = validatePendingLeaseAgainstMarker();
  if (!fallbackMarkerProofError.isEmpty())
  {
    return rollbackWith(fallbackMarkerProofError);
  }

  // The recovery vector is bounded, while each statement stays at the same
  // 256-ID parameter bound used by DurableScanState's file writer.
  for (qsizetype offset = 0; offset < fileIds.size();
       offset += dedup::kDiscoveryFileCommitBatchSize)
  {
    const QVector<qint64> page = fileIds.mid(
      offset,
      qMin<qsizetype>(
        dedup::kDiscoveryFileCommitBatchSize, fileIds.size() - offset));
    QStringList placeholders;
    placeholders.reserve(page.size());
    for (qsizetype index = 0; index < page.size(); ++index)
    {
      placeholders.push_back(QStringLiteral("?"));
    }
    QSqlQuery probe(writeDatabase);
    if (!probe.prepare(
          QStringLiteral(
            "SELECT session_id,state FROM scan_discovery_files WHERE id IN (%1)")
            .arg(placeholders.join(QLatin1Char(',')))))
    {
      return rollbackWith(probe.lastError().text());
    }
    for (qsizetype index = 0; index < page.size(); ++index)
    {
      probe.bindValue(index, page.at(index));
    }
    if (!probe.exec())
    {
      return rollbackWith(probe.lastError().text());
    }
    while (probe.next())
    {
      const qint64 rowSessionId = probe.value(0).toLongLong();
      const int state = probe.value(1).toInt();
      if (rowSessionId != pendingLeaseReturn->sessionId)
      {
        return rollbackWith(QStringLiteral(
          "Prepared lease recovery found an identifier outside its recorded session."));
      }
      if (state == 1)
      {
        // The exact prefix is still leased. Keep both the recovery proof and
        // its reserved run for a later serialized retry.
        return rollbackWith(QString{});
      }
    }
    if (probe.lastError().isValid())
    {
      return rollbackWith(probe.lastError().text());
    }
  }

  if (abandonedRunId <= 0)
  {
    return rollbackWith(QStringLiteral(
      "Prepared lease return failed without an exact reserved run to clean."));
  }

  QSqlQuery stageRows(writeDatabase);
  if (!stageRows.prepare(QStringLiteral(
        "SELECT 1 FROM scan_stage_files WHERE last_seen_run = ? LIMIT 1")))
  {
    return rollbackWith(stageRows.lastError().text());
  }
  stageRows.bindValue(0, abandonedRunId);
  if (!stageRows.exec())
  {
    return rollbackWith(stageRows.lastError().text());
  }
  if (stageRows.next())
  {
    return rollbackWith(QStringLiteral(
      "Prepared reserved run still has stage rows; exact lease recovery remains pending."));
  }
  if (stageRows.lastError().isValid())
  {
    return rollbackWith(stageRows.lastError().text());
  }

  QSqlQuery runState(writeDatabase);
  if (!runState.prepare(QStringLiteral(
        "SELECT finished_ms,is_partial FROM scan_runs WHERE id = ?")))
  {
    return rollbackWith(runState.lastError().text());
  }
  runState.bindValue(0, abandonedRunId);
  if (!runState.exec())
  {
    return rollbackWith(runState.lastError().text());
  }
  if (!runState.next())
  {
    if (runState.lastError().isValid())
    {
      return rollbackWith(runState.lastError().text());
    }
    const QString roleError = clearPersistedPreparedRole(abandonedRunId);
    if (!roleError.isEmpty())
    {
      return rollbackWith(roleError);
    }
    if (!writeDatabase.commit())
    {
      const QString commitError = writeDatabase.lastError().text();
      writeDatabase.rollback();
      return returnError + QStringLiteral(" ") + commitError;
    }
    qCDebug(dedup::diagnostics::scan).noquote()
      << QStringLiteral(
           "Prepared exact lease return was already settled; reserved run %1 was already absent.")
           .arg(abandonedRunId);
    return QString{};
  }
  const qint64 finishedMs = runState.value(0).toLongLong();
  const bool partial = runState.value(1).toInt() == 1;
  if (finishedMs != 0)
  {
    const QString roleError = clearPersistedPreparedRole(abandonedRunId);
    if (!roleError.isEmpty())
    {
      return rollbackWith(roleError);
    }
    if (!writeDatabase.commit())
    {
      const QString commitError = writeDatabase.lastError().text();
      writeDatabase.rollback();
      return returnError + QStringLiteral(" ") + commitError;
    }
    qCDebug(dedup::diagnostics::scan).noquote()
      << QStringLiteral(
           "Prepared exact lease return was already settled; reserved run %1 was already finished.")
           .arg(abandonedRunId);
    return QString{};
  }
  if (!partial)
  {
    QSqlQuery marker(writeDatabase);
    if (!marker.prepare(QStringLiteral(
          "SELECT 1 FROM scan_prepared_stage_run_markers WHERE scan_run_id=? LIMIT 1")))
    {
      return rollbackWith(marker.lastError().text());
    }
    marker.bindValue(0, abandonedRunId);
    if (!marker.exec())
    {
      return rollbackWith(marker.lastError().text());
    }
    if (!marker.next())
    {
      return rollbackWith(QStringLiteral(
        "Prepared reserved run is unfinished but is not marked partial; exact recovery remains pending."));
    }
  }

  QSqlQuery removeRun(writeDatabase);
  if (!removeRun.prepare(QStringLiteral(
        "DELETE FROM scan_runs WHERE id = ? AND finished_ms = 0 "
        "AND (is_partial = 1 OR EXISTS("
        "SELECT 1 FROM scan_prepared_stage_run_markers AS prepared "
        "WHERE prepared.scan_run_id = scan_runs.id)) AND NOT EXISTS("
        "SELECT 1 FROM scan_stage_files WHERE last_seen_run = ?)")))
  {
    return rollbackWith(removeRun.lastError().text());
  }
  removeRun.bindValue(0, abandonedRunId);
  removeRun.bindValue(1, abandonedRunId);
  if (!removeRun.exec())
  {
    return rollbackWith(removeRun.lastError().text());
  }
  if (removeRun.numRowsAffected() != 1)
  {
    return rollbackWith(QStringLiteral(
      "Prepared reserved run could not be deleted after the exact empty-stage proof."));
  }
  const QString roleError = clearPersistedPreparedRole(abandonedRunId);
  if (!roleError.isEmpty())
  {
    return rollbackWith(roleError);
  }
  if (!writeDatabase.commit())
  {
    const QString commitError = writeDatabase.lastError().text();
    writeDatabase.rollback();
    return returnError + QStringLiteral(" ") + commitError;
  }
  qCWarning(dedup::diagnostics::scan).noquote()
    << QStringLiteral(
         "Prepared exact lease return was already settled; cleaned empty reserved run %1 "
         "after probing only its exact IDs.")
         .arg(abandonedRunId);
  return QString{};
}

}  // namespace scan_internal
