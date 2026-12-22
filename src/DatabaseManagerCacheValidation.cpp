#include "DatabaseManager.h"

#include "DatabaseManagerInternal.h"
#include "DatabaseSchema.h"
#include "FileIdentity.h"
#include "FileIdentityQt.h"
#include "IntrinsicPathPolicy.h"
#include "PathUtils.h"

#include <QtCore/QDateTime>
#include <QtCore/QElapsedTimer>
#include <QtCore/QHash>
#include <QtCore/QtEndian>
#include <QtCore/QtGlobal>
#include <QtCore/QVariant>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <algorithm>
#include <cstring>
#include <limits>

using namespace dedup::db_internal;

namespace {

// cache_validation_file_state deliberately has no declared foreign key.  The
// publisher swaps files and scan_publish_files atomically, and SQLite would
// retarget a declared FK while those tables are renamed.  Keep the same
// relational invariant at every state write instead: a state row is accepted
// only when its canonical file_id resolves to the current files table.  The
// schema triggers provide the complementary insert/delete lifecycle coverage.
std::optional<qint64> lookupCacheValidationFileId(
  const QSqlDatabase& database,
  const qint64 requestedFileId,
  const QByteArray& requestedPathKey,
  QString* errorMessage)
{
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  if (!database.isOpen())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("SQLite database is not open.");
    }
    return std::nullopt;
  }
  if (requestedFileId <= 0 && requestedPathKey.isEmpty())
  {
    return std::nullopt;
  }

  QSqlQuery query(database);
  if (requestedFileId > 0)
  {
    if (!query.prepare(QStringLiteral(
          "SELECT files.file_id, dir.dir_key, files.leaf_name "
          "FROM files JOIN file_directories AS dir ON dir.dir_id = files.dir_id "
          "WHERE files.file_id = ? LIMIT 1")))
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = query.lastError().text();
      }
      return std::nullopt;
    }
    query.bindValue(0, QVariant::fromValue<qlonglong>(static_cast<qlonglong>(requestedFileId)));
    if (!query.exec())
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = query.lastError().text();
      }
      return std::nullopt;
    }
    if (!query.next())
    {
      return std::nullopt;
    }
    const qint64 resolvedFileId = query.value(0).toLongLong();
    if (resolvedFileId <= 0)
    {
      return std::nullopt;
    }
    const QByteArray resolvedPathKey =
      dedup::composeBinaryPathKey(query.value(1).toByteArray(), query.value(2).toString());
    if (!requestedPathKey.isEmpty() && resolvedPathKey != requestedPathKey)
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = QStringLiteral("Cache validation state identity does not match files.");
      }
      return std::nullopt;
    }
    return resolvedFileId;
  }

  const auto splitKey = dedup::splitBinaryPathKey(requestedPathKey);
  if (!splitKey)
  {
    return std::nullopt;
  }
  if (!query.prepare(QStringLiteral(
        "SELECT files.file_id FROM file_directories AS dir "
        "JOIN files ON files.dir_id = dir.dir_id "
        "WHERE dir.dir_key = ? AND files.leaf_name = ? LIMIT 1")))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = query.lastError().text();
    }
    return std::nullopt;
  }
  query.bindValue(0, splitKey->dirKey);
  query.bindValue(1, splitKey->leafName);
  if (!query.exec())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = query.lastError().text();
    }
    return std::nullopt;
  }
  if (!query.next())
  {
    return std::nullopt;
  }
  const qint64 resolvedFileId = query.value(0).toLongLong();
  return resolvedFileId > 0 ? std::optional<qint64>(resolvedFileId) : std::nullopt;
}

QStringList invalidCacheRowPredicateTerms()
{
  return {
    QStringLiteral("dir_id <= 0"),
    QStringLiteral("leaf_name = ''"),
    QStringLiteral("size_bytes < 0"),
    QStringLiteral("media_type NOT IN (1, 2)"),
    QStringLiteral("length(hash) <> 32"),
  };
}

QString invalidCacheRowWhereClause()
{
  return invalidCacheRowPredicateTerms().join(QStringLiteral(" OR "));
}

QStringList invalidCacheRowIndexedProbeTerms()
{
  return invalidCacheRowPredicateTerms();
}

QString cleanupVisibleCacheRowWhereClause()
{
  return validPathIdentityWhereClause() + QStringLiteral(" AND ") + completedRunWhereClause()
         + QStringLiteral(" AND ") + intrinsicProtectedPathSqlClause(filePathSqlExpr());
}

QByteArray canonicalPrefixUpperBound(QByteArray prefix)
{
  bool advanced = false;
  for (qsizetype index = prefix.size() - 1; index >= 0; --index)
  {
    const unsigned char value = static_cast<unsigned char>(prefix.at(index));
    if (value != 0xffU)
    {
      prefix[index] = static_cast<char>(value + 1U);
      prefix.truncate(index + 1);
      advanced = true;
      break;
    }
    prefix[index] = '\0';
  }
  if (!advanced)
  {
    prefix.append('\0');
  }
  return prefix;
}

dedup::DirectoryPrefixRange resolveDirectoryPrefixRange(const QByteArray& prefix)
{
  if (const auto parsed = dedup::directoryKeyRangeForScopeKey(prefix))
  {
    return *parsed;
  }
  return dedup::DirectoryPrefixRange{prefix, canonicalPrefixUpperBound(prefix)};
}

}  // namespace

DatabaseManager::CacheCleanupResult DatabaseManager::verifyStaleCacheRowsFromDatabase(
  QSqlDatabase& db,
  const std::atomic_bool* cancelToken,
  const CacheValidationProbe& probe,
  const std::function<void(int, int)>& progressCallback,
  const DatabaseManager::CacheCleanupOptions& options)
{
  CacheCleanupResult result;
  result.sweepSeeds = options.sweepSeeds;
  result.validationRunId = options.validationRunId;
  result.targetGeneration = options.targetGeneration;
  const auto isCancelled = [&]() {
    return cancelToken != nullptr && cancelToken->load(std::memory_order_acquire);
  };
  const auto postProgress = [&]() {
    if (progressCallback)
    {
      progressCallback(result.checkedPaths, result.removedPaths + result.changedPaths);
    }
  };
  if (!db.isOpen())
  {
    result.errorMessage = QStringLiteral("SQLite database is not open.");
    return result;
  }
  if (isCancelled())
  {
    result.cancelled = true;
    return result;
  }

  const int maxCheckedPaths = options.maxCheckedPaths > 0 ? options.maxCheckedPaths : -1;
  QElapsedTimer elapsed;
  if (options.maxElapsedMs > 0)
  {
    elapsed.start();
  }
  const auto budgetExceeded = [&]() {
    return (maxCheckedPaths > 0 && result.checkedPaths >= maxCheckedPaths)
           || (options.maxElapsedMs > 0 && elapsed.isValid()
               && elapsed.elapsed() >= options.maxElapsedMs);
  };

  QByteArray cursorKey = options.resumeAfterPathKeyBlob;
  if (cursorKey.isEmpty() && !options.resumeAfterPathKey.isEmpty())
  {
    cursorKey = dedup::binaryPathKeyForDatabase(QStringView(options.resumeAfterPathKey))
                  .value_or(QByteArray{});
  }
  qint64 cursorRowId = qMax<qint64>(0, options.resumeAfterRowId);
  qint64 cursorLastAttemptMs = options.resumeAfterLastAttemptMs;
  qint64 cursorLastSuccessfulMs = options.resumeAfterLastSuccessfulMs;
  qint64 cursorFirstIndexedMs = options.resumeAfterFirstIndexedMs;
  const int pageSize = maxCheckedPaths > 0 ? qBound(1, maxCheckedPaths, 512) : 64;

  QHash<QByteArray, int> sweepProgressIndex;
  const auto progressFor = [&](const CacheValidationObservation& observation,
                               const CacheValidationRow& row) -> CacheCleanupResult::SweepProgress* {
    if (observation.scopePathKey.isEmpty() || observation.scopeLocator.isEmpty())
    {
      return nullptr;
    }
    int index = sweepProgressIndex.value(observation.scopePathKey, -1);
    if (index < 0)
    {
      CacheCleanupResult::SweepProgress progress;
      progress.scopePathKey = observation.scopePathKey;
      progress.scopeLocator = observation.scopeLocator;
      result.sweepProgress.push_back(std::move(progress));
      index = result.sweepProgress.size() - 1;
      sweepProgressIndex.insert(observation.scopePathKey, index);
    }
    CacheCleanupResult::SweepProgress& progress = result.sweepProgress[index];
    progress.cursorPathKey = row.pathKey;
    progress.cursorRowId = row.rowId;
    progress.checkedPaths += 1;
    return &progress;
  };

  const bool timestampedLane = options.prioritizeOldest
                               && options.orderingLane == CacheValidationOrderingLane::Timestamped;
  const bool untrackedLane =
    options.prioritizeOldest && options.orderingLane == CacheValidationOrderingLane::Untracked;
  const bool unverifiedTimestamped =
    options.timestampLane == CacheValidationTimestampLane::NeverSuccessfullyVerified;
  QString cleanupIndexName;
  if (!timestampedLane)
  {
    cleanupIndexName = dedup::activePublicationIndexName(
      db, options.duplicateGroup ? QStringLiteral("idx_files_group_active")
                                 : QStringLiteral("idx_files_dir_leaf_unique"),
      &result.errorMessage);
    if (cleanupIndexName.isEmpty())
    {
      return result;
    }
  }
  else
  {
    cleanupIndexName = dedup::activePublicationIndexName(
      db,
      unverifiedTimestamped ? QStringLiteral("idx_files_validation_unverified")
                            : QStringLiteral("idx_files_validation_verified"),
      &result.errorMessage);
    if (cleanupIndexName.isEmpty())
    {
      return result;
    }
  }

  std::optional<dedup::DirectoryPrefixRange> scopeRange;
  if (!options.scopePathKeyPrefix.isEmpty())
  {
    scopeRange = resolveDirectoryPrefixRange(options.scopePathKeyPrefix);
  }
  QVector<dedup::DirectoryPrefixRange> excludedScopeRanges;
  excludedScopeRanges.reserve(options.excludedScopePathKeyPrefixes.size());
  for (const QByteArray& excludedPrefix : options.excludedScopePathKeyPrefixes)
  {
    if (!excludedPrefix.isEmpty())
    {
      excludedScopeRanges.push_back(resolveDirectoryPrefixRange(excludedPrefix));
    }
  }

  const auto appendCommonFilters = [&](QString& sql, const bool bindVolumeAndRunInline) {
    Q_UNUSED(bindVolumeAndRunInline);
    if (timestampedLane)
    {
      if (options.volumeSerial != 0)
      {
        sql += QStringLiteral(" AND files.volume_serial <> 0 AND files.volume_serial = ?");
      }
      else
      {
        sql += QStringLiteral(" AND files.volume_serial <> 0");
      }
      if (result.targetGeneration > 0)
      {
        sql += QStringLiteral(" AND completed_run.id <= ?");
      }
      sql += QStringLiteral(
        " AND files.dir_id > 0 AND files.leaf_name IS NOT NULL AND files.leaf_name <> '' "
        "AND dir.dir_path IS NOT NULL AND dir.dir_path <> '' "
        "AND dir.dir_key IS NOT NULL AND length(dir.dir_key) > 0");
      sql += QStringLiteral(" AND ") + intrinsicProtectedPathSqlClause(filePathSqlExpr());
      if (options.validationRunId > 0)
      {
        sql += QStringLiteral(" AND files.last_manual_run_id <> ?");
      }
      return;
    }

    sql += QStringLiteral(
      "files.dir_id > 0 AND files.leaf_name IS NOT NULL AND files.leaf_name <> '' "
      "AND dir.dir_path IS NOT NULL AND dir.dir_path <> '' "
      "AND dir.dir_key IS NOT NULL AND length(dir.dir_key) > 0");
    sql += QStringLiteral(" AND ") + intrinsicProtectedPathSqlClause(filePathSqlExpr());
    if (untrackedLane)
    {
      if (options.volumeSerial != 0)
      {
        sql += options.validationRunId > 0
                 ? QStringLiteral(
                     " AND (files.volume_serial = 0 OR files.volume_serial <> ?) "
                     "AND files.last_manual_run_id <> ?")
                 : QStringLiteral(
                     " AND (files.volume_serial = 0 OR files.volume_serial <> ?)");
      }
      else
      {
        sql += options.validationRunId > 0
                 ? QStringLiteral(
                     " AND files.volume_serial = 0 AND files.last_manual_run_id <> ?")
                 : QStringLiteral(" AND files.volume_serial = 0");
      }
    }
    if (result.targetGeneration > 0)
    {
      sql += QStringLiteral(" AND completed_run.id <= ?");
    }
    if (!untrackedLane && options.validationRunId > 0)
    {
      sql += QStringLiteral(" AND files.last_manual_run_id <> ?");
    }
  };

  const auto bindCommonFilterValues = [&](QSqlQuery& query, int& bindIndex) {
    if (timestampedLane && options.volumeSerial != 0)
    {
      query.bindValue(bindIndex++, QVariant::fromValue<qlonglong>(
                                     static_cast<qlonglong>(options.volumeSerial)));
    }
    if (!timestampedLane && untrackedLane && options.volumeSerial != 0)
    {
      query.bindValue(bindIndex++, QVariant::fromValue<qlonglong>(
                                     static_cast<qlonglong>(options.volumeSerial)));
    }
    if (!timestampedLane && untrackedLane && options.validationRunId > 0)
    {
      query.bindValue(bindIndex++, options.validationRunId);
    }
    if (result.targetGeneration > 0)
    {
      query.bindValue(bindIndex++, result.targetGeneration);
    }
    if (timestampedLane && options.validationRunId > 0)
    {
      query.bindValue(bindIndex++, options.validationRunId);
    }
    if (!timestampedLane && !untrackedLane && options.validationRunId > 0)
    {
      query.bindValue(bindIndex++, options.validationRunId);
    }
  };

  const auto appendExcludedScopePredicates = [&](QString& sql) {
    for (qsizetype index = 0; index < excludedScopeRanges.size(); ++index)
    {
      sql += QStringLiteral(" AND NOT (dir.dir_key >= ? AND dir.dir_key < ?)");
    }
  };
  const auto bindExcludedScopeValues = [&](QSqlQuery& query, int& bindIndex) {
    for (const auto& range : std::as_const(excludedScopeRanges))
    {
      query.bindValue(bindIndex++, range.prefix);
      query.bindValue(bindIndex++, range.upper);
    }
  };

  const auto consumeValidationRows = [&](QSqlQuery& query, QVector<CacheValidationRow>& rows) {
    while (query.next())
    {
      CacheValidationRow row;
      row.rowId = query.value(0).toLongLong();
      row.fileId = row.rowId;
      row.path = query.value(1).toString();
      const QByteArray dirKey = query.value(2).toByteArray();
      const QString leafName = query.value(3).toString();
      row.pathKey = dedup::composeBinaryPathKey(dirKey, leafName);
      row.sizeBytes = query.value(4).toLongLong();
      row.volumeSerial = dedup::unsignedIdentityValueFromSqlInteger(query.value(5).toLongLong());
      row.physicalFileId = query.value(6).toByteArray();
      row.changeTime100ns = query.value(7).toLongLong();
      row.linkCount = query.value(8).toULongLong();
      row.reparseTag = query.value(9).toUInt();
      row.createdMs = query.value(10).toLongLong();
      row.modifiedMs = query.value(11).toLongLong();
      row.accessedMs = query.value(12).toLongLong();
      row.attributes = query.value(13).toUInt();
      row.mediaType = query.value(14).toInt();
      if (timestampedLane)
      {
        row.lastAttemptMs = query.value(15).toLongLong();
        row.lastSuccessfulMs = query.value(16).toLongLong();
        row.firstIndexedMs = query.value(17).toLongLong();
      }
      row.lastSeenRun = query.value(timestampedLane ? 18 : 15).toLongLong();
      if (!row.path.isEmpty() && !row.pathKey.isEmpty())
      {
        rows.push_back(std::move(row));
      }
    }
    query.finish();
  };

  while (!isCancelled())
  {
    const int remainingLimit =
      maxCheckedPaths > 0 ? (std::min)(pageSize, maxCheckedPaths - result.checkedPaths) : pageSize;
    if (remainingLimit <= 0)
    {
      result.moreRemaining = true;
      break;
    }
    QVector<CacheValidationRow> rows;
    rows.reserve(remainingLimit);

    if (timestampedLane || options.duplicateGroup)
    {
      QSqlQuery query(db);
      query.setForwardOnly(true);
      QString sql;
      if (timestampedLane)
      {
        sql = QStringLiteral(
          "SELECT files.file_id,dir.dir_path || files.leaf_name,dir.dir_key,files.leaf_name,"
          "files.size_bytes,files.volume_serial,files.physical_file_id,files.change_time_100ns,"
          "files.link_count,files.reparse_tag,files.created_ms,files.modified_ms,files.accessed_ms,"
          "files.attributes,files.media_type,files.last_attempt_ms,files.last_successful_ms,"
          "files.first_indexed_ms,files.last_seen_run "
          "FROM files AS files INDEXED BY %1 "
          "JOIN file_directories AS dir ON dir.dir_id=files.dir_id "
          "JOIN scan_runs AS completed_run "
          "ON completed_run.id=files.last_seen_run AND completed_run.finished_ms>0 "
          "WHERE files.last_successful_ms %2 0 ")
                .arg(cleanupIndexName,
                     unverifiedTimestamped ? QStringLiteral("=") : QStringLiteral(">"));
        appendCommonFilters(sql, true);
      }
      else
      {
        sql = QStringLiteral(
          "SELECT files.file_id,dir.dir_path || files.leaf_name,dir.dir_key,files.leaf_name,"
          "files.size_bytes,files.volume_serial,files.physical_file_id,files.change_time_100ns,"
          "files.link_count,files.reparse_tag,files.created_ms,files.modified_ms,files.accessed_ms,"
          "files.attributes,files.media_type,files.last_seen_run "
          "FROM files AS files INDEXED BY %1 "
          "JOIN file_directories AS dir ON dir.dir_id=files.dir_id "
          "JOIN scan_runs AS completed_run "
          "ON completed_run.id=files.last_seen_run AND completed_run.finished_ms>0 "
          "WHERE ")
                .arg(cleanupIndexName);
        appendCommonFilters(sql, false);
      }
      if (scopeRange.has_value())
      {
        sql += QStringLiteral(" AND dir.dir_key >= ? AND dir.dir_key < ?");
      }
      appendExcludedScopePredicates(sql);
      if (options.duplicateGroup)
      {
        sql += QStringLiteral(
          " AND typeof(files.hash)='blob' AND length(files.hash)=32"
          " AND files.hash=? AND files.size_bytes=? AND files.media_type=?"
          " AND files.width=? AND files.height=?");
      }
      const bool hasCursor = cursorRowId > 0;
      if (hasCursor)
      {
        if (options.duplicateGroup)
        {
          sql += QStringLiteral(" AND files.file_id > ?");
        }
        else if (unverifiedTimestamped)
        {
          sql += QStringLiteral(
            " AND (files.last_attempt_ms>? OR (files.last_attempt_ms=? AND "
            "(files.first_indexed_ms>? OR (files.first_indexed_ms=? AND files.file_id>?))))");
        }
        else
        {
          sql += QStringLiteral(
            " AND (files.last_successful_ms>? OR (files.last_successful_ms=? AND "
            "(files.first_indexed_ms>? OR (files.first_indexed_ms=? AND files.file_id>?))))");
        }
      }
      if (options.duplicateGroup)
      {
        sql += QStringLiteral(" ORDER BY files.file_id ASC LIMIT ?");
      }
      else
      {
        sql += unverifiedTimestamped
                 ? QStringLiteral(
                     " ORDER BY files.last_attempt_ms,files.first_indexed_ms,files.file_id LIMIT ?")
                 : QStringLiteral(
                     " ORDER BY files.last_successful_ms,files.first_indexed_ms,files.file_id LIMIT ?");
      }
      if (!query.prepare(sql))
      {
        result.errorMessage = query.lastError().text();
        break;
      }
      int bindIndex = 0;
      bindCommonFilterValues(query, bindIndex);
      if (scopeRange.has_value())
      {
        query.bindValue(bindIndex++, scopeRange->prefix);
        query.bindValue(bindIndex++, scopeRange->upper);
      }
      bindExcludedScopeValues(query, bindIndex);
      if (options.duplicateGroup)
      {
        const auto& group = *options.duplicateGroup;
        const auto hash = sha256DigestForDatabase(group.hashHex);
        if (!hash)
        {
          result.errorMessage = QStringLiteral("Invalid duplicate signature for reconciliation.");
          break;
        }
        query.bindValue(bindIndex++, *hash);
        query.bindValue(bindIndex++, group.sizeBytes);
        query.bindValue(bindIndex++, static_cast<int>(group.mediaType));
        query.bindValue(bindIndex++, group.width);
        query.bindValue(bindIndex++, group.height);
      }
      if (hasCursor)
      {
        if (options.duplicateGroup)
        {
          query.bindValue(bindIndex++, cursorRowId);
        }
        else
        {
          if (unverifiedTimestamped)
          {
            query.bindValue(bindIndex++, cursorLastAttemptMs);
            query.bindValue(bindIndex++, cursorLastAttemptMs);
          }
          else
          {
            query.bindValue(bindIndex++, cursorLastSuccessfulMs);
            query.bindValue(bindIndex++, cursorLastSuccessfulMs);
          }
          query.bindValue(bindIndex++, cursorFirstIndexedMs);
          query.bindValue(bindIndex++, cursorFirstIndexedMs);
          query.bindValue(bindIndex++, cursorRowId);
        }
      }
      query.bindValue(bindIndex, remainingLimit);
      if (!query.exec())
      {
        result.errorMessage = query.lastError().text();
        break;
      }
      consumeValidationRows(query, rows);
    }
    else
    {
      const std::optional<dedup::SplitBinaryPathKey> cursorSplit =
        cursorKey.isEmpty() ? std::nullopt : dedup::splitBinaryPathKey(cursorKey);
      const QString selectPrefix = QStringLiteral(
        "SELECT files.file_id,dir.dir_path || files.leaf_name,dir.dir_key,files.leaf_name,"
        "files.size_bytes,files.volume_serial,files.physical_file_id,files.change_time_100ns,"
        "files.link_count,files.reparse_tag,files.created_ms,files.modified_ms,files.accessed_ms,"
        "files.attributes,files.media_type,files.last_seen_run "
        "FROM file_directories AS dir INDEXED BY idx_file_directories_dir_key "
        "JOIN files AS files INDEXED BY %1 ON files.dir_id=dir.dir_id "
        "JOIN scan_runs AS completed_run "
        "ON completed_run.id=files.last_seen_run AND completed_run.finished_ms>0 "
        "WHERE ")
                                     .arg(cleanupIndexName);

      if (
        cursorSplit.has_value()
        && (!scopeRange.has_value()
            || (cursorSplit->dirKey >= scopeRange->prefix
                && cursorSplit->dirKey < scopeRange->upper)))
      {
        QSqlQuery sameDirQuery(db);
        sameDirQuery.setForwardOnly(true);
        QString sameDirSql = selectPrefix;
        appendCommonFilters(sameDirSql, false);
        sameDirSql += QStringLiteral(" AND dir.dir_key = ?");
        appendExcludedScopePredicates(sameDirSql);
        sameDirSql += QStringLiteral(" AND files.leaf_name > ? ORDER BY files.leaf_name ASC LIMIT ?");
        if (!sameDirQuery.prepare(sameDirSql))
        {
          result.errorMessage = sameDirQuery.lastError().text();
          break;
        }
        int bindIndex = 0;
        bindCommonFilterValues(sameDirQuery, bindIndex);
        sameDirQuery.bindValue(bindIndex++, cursorSplit->dirKey);
        bindExcludedScopeValues(sameDirQuery, bindIndex);
        sameDirQuery.bindValue(bindIndex++, cursorSplit->leafName);
        sameDirQuery.bindValue(bindIndex, remainingLimit);
        if (!sameDirQuery.exec())
        {
          result.errorMessage = sameDirQuery.lastError().text();
          break;
        }
        consumeValidationRows(sameDirQuery, rows);
      }

      if (rows.size() < remainingLimit)
      {
        const int remaining = remainingLimit - static_cast<int>(rows.size());
        const bool hasDirLower = cursorSplit.has_value() || !cursorKey.isEmpty();
        const QByteArray afterDirKey = cursorSplit.has_value() ? cursorSplit->dirKey : cursorKey;
        QSqlQuery nextDirQuery(db);
        nextDirQuery.setForwardOnly(true);
        QString nextDirSql = selectPrefix;
        appendCommonFilters(nextDirSql, false);
        if (scopeRange.has_value())
        {
          nextDirSql += hasDirLower ? QStringLiteral(" AND dir.dir_key > ? AND dir.dir_key < ?")
                                    : QStringLiteral(" AND dir.dir_key >= ? AND dir.dir_key < ?");
        }
        else if (hasDirLower)
        {
          nextDirSql += QStringLiteral(" AND dir.dir_key > ?");
        }
        appendExcludedScopePredicates(nextDirSql);
        nextDirSql += QStringLiteral(" ORDER BY dir.dir_key ASC,files.leaf_name ASC LIMIT ?");
        if (!nextDirQuery.prepare(nextDirSql))
        {
          result.errorMessage = nextDirQuery.lastError().text();
          break;
        }
        int bindIndex = 0;
        bindCommonFilterValues(nextDirQuery, bindIndex);
        if (scopeRange.has_value())
        {
          const QByteArray& lowerBound =
            hasDirLower && afterDirKey > scopeRange->prefix ? afterDirKey : scopeRange->prefix;
          if (!hasDirLower || lowerBound < scopeRange->upper)
          {
            nextDirQuery.bindValue(bindIndex++, lowerBound);
            nextDirQuery.bindValue(bindIndex++, scopeRange->upper);
          }
          else
          {
            nextDirQuery.bindValue(bindIndex++, scopeRange->upper);
            nextDirQuery.bindValue(bindIndex++, scopeRange->upper);
          }
        }
        else if (hasDirLower)
        {
          nextDirQuery.bindValue(bindIndex++, afterDirKey);
        }
        bindExcludedScopeValues(nextDirQuery, bindIndex);
        nextDirQuery.bindValue(bindIndex, remaining);
        if (!nextDirQuery.exec())
        {
          result.errorMessage = nextDirQuery.lastError().text();
          break;
        }
        consumeValidationRows(nextDirQuery, rows);
      }
    }
    if (rows.isEmpty())
    {
      break;
    }

    bool pageExhausted = true;
    bool processedPageRow = false;
    for (const CacheValidationRow& row : std::as_const(rows))
    {
      // A slow query or a slice whose budget expired while SQLite was
      // preparing the page must still make forward progress.  Allow the
      // first fetched row through before applying the elapsed/count budget;
      // otherwise the same cursor is returned with moreRemaining forever.
      if (processedPageRow && budgetExceeded())
      {
        pageExhausted = false;
        break;
      }
      if (isCancelled())
      {
        result.cancelled = true;
        break;
      }
      const CacheValidationObservation observation = probe ? probe(row) : CacheValidationObservation{};
      result.checkedPaths += 1;
      processedPageRow = true;
      cursorKey = row.pathKey;
      cursorRowId = row.rowId;
      result.resumeAfterPathKey = row.path;
      result.resumeAfterPathKeyBlob = cursorKey;
      result.resumeAfterRowId = cursorRowId;
      if (timestampedLane)
      {
        cursorLastAttemptMs = row.lastAttemptMs;
        cursorLastSuccessfulMs = row.lastSuccessfulMs;
        cursorFirstIndexedMs = row.firstIndexedMs;
        result.resumeAfterLastAttemptMs = cursorLastAttemptMs;
        result.resumeAfterLastSuccessfulMs = cursorLastSuccessfulMs;
        result.resumeAfterFirstIndexedMs = cursorFirstIndexedMs;
      }

      CacheCleanupResult::SweepProgress* sweepProgress = progressFor(observation, row);

      if (observation.state == dedup::LocalFileState::MissingOrNotRegularFile)
      {
        if (observation.reason == CacheCleanupResult::FindingReason::Excluded)
        {
          result.excludedPathKeys.push_back(row.path);
        }
        else
        {
          result.stalePathKeys.push_back(row.path);
        }
        if (!result.affectedPathKeys.contains(row.pathKey))
        {
          result.affectedPathKeys.push_back(row.pathKey);
        }
        if (sweepProgress != nullptr)
        {
          sweepProgress->removedPaths += 1;
        }
        continue;
      }
      if (observation.state == dedup::LocalFileState::RegularFile && observation.metadataMatches)
      {
        result.verifiedPathKeys.push_back(row.path);
        continue;
      }
      if (observation.state == dedup::LocalFileState::RegularFile)
      {
        result.changedPathKeys.push_back(row.path);
        if (!result.affectedPathKeys.contains(row.pathKey))
        {
          result.affectedPathKeys.push_back(row.pathKey);
        }
        result.changedPaths += 1;
        if (sweepProgress != nullptr)
        {
          sweepProgress->changedPaths += 1;
        }
        continue;
      }

      CacheCleanupResult::Finding finding;
      finding.pathKey = row.pathKey;
      finding.path = row.path;
      finding.scopePathKey = observation.scopePathKey;
      finding.scopeLocator = observation.scopeLocator;
      finding.reason = observation.reason;
      finding.detail = observation.detail;
      result.unresolvedFindings.push_back(std::move(finding));
      result.unresolvedPaths += 1;
      if (sweepProgress != nullptr)
      {
        sweepProgress->unresolvedPaths += 1;
      }

      if (result.checkedPaths >= maxCheckedPaths && maxCheckedPaths > 0)
      {
        pageExhausted = false;
        break;
      }
      if (options.maxElapsedMs > 0 && elapsed.elapsed() >= options.maxElapsedMs)
      {
        pageExhausted = false;
        break;
      }
    }
    if (isCancelled())
    {
      result.cancelled = true;
      break;
    }
    // A maintenance quantum is only 64 rows.  Report every completed page so
    // the controller can show cursor movement immediately instead of waiting
    // for the 256-row reporting interval (which a bounded slice may never reach).
    if (result.checkedPaths > 0)
    {
      postProgress();
    }
    if (!pageExhausted || budgetExceeded())
    {
      result.moreRemaining = true;
      break;
    }
    if (rows.size() < remainingLimit)
    {
      break;
    }
  }
  if (isCancelled())
  {
    result.cancelled = true;
  }
  for (CacheCleanupResult::SweepProgress& progress : result.sweepProgress)
  {
    progress.moreRemaining = result.moreRemaining;
    progress.completed = !result.moreRemaining && !result.cancelled && result.errorMessage.isEmpty();
    progress.lastError = result.errorMessage;
  }
  return result;
}

bool DatabaseManager::applyCacheValidationResultToDatabase(
  QSqlDatabase& db,
  const CacheCleanupResult& result,
  QString* errorMessage,
  const std::atomic_bool* cancelToken,
  CacheCleanupResult* publication,
  const bool manageTransaction)
{
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  if (publication != nullptr)
  {
    publication->affectedPathKeys.clear();
    publication->affectedDuplicateGroupKeys.clear();
    publication->affectedDuplicateGroups.clear();
    publication->malformedRowsRemoved = 0;
    publication->duplicateGroupCountDelta = 0;
  }
  if (!db.isOpen())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("SQLite database is not open.");
    }
    return false;
  }
  if (cancelToken != nullptr && cancelToken->load(std::memory_order_acquire))
  {
    return false;
  }
  if (manageTransaction && !db.transaction())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = db.lastError().text();
    }
    return false;
  }
  const auto rollback = [&](const QString& message) {
    db.rollback();
    if (errorMessage != nullptr)
    {
      *errorMessage = message;
    }
    return false;
  };
  std::optional<qint64> linkSeq;
  if (manageTransaction && publication != nullptr)
  {
    QString linkError;
    if (!beginResultsRevisionLink(db, &linkSeq, &linkError))
    {
      return rollback(linkError);
    }
  }
  auto keyForPath = [](const QString& path) {
    return dedup::binaryPathKeyForDatabase(QStringView(path)).value_or(QByteArray{});
  };
  for (const QString& path : result.deferredPathKeys)
  {
    if (result.verifiedPathKeys.contains(path) || result.changedPathKeys.contains(path)
        || result.stalePathKeys.contains(path) || result.excludedPathKeys.contains(path))
    {
      return rollback(QStringLiteral("A deferred cache row also has a completed verification outcome."));
    }
  }

  // Capture the exact signatures and pre-delete occurrence counts while the
  // publication transaction is open.  This makes the affected-group report
  // atomic with the row deletion and avoids trying to infer a group's identity
  // from a path after the row has gone away.
  struct GroupSignature
  {
    QByteArray hash;
    QString hashHex;
    qint64 sizeBytes = 0;
    int mediaType = 0;
    int width = -1;
    int height = -1;
    qint64 beforeCount = 0;
  };
  QHash<QString, GroupSignature> affectedSignatures;
  QSqlQuery groupOccurrenceCountQuery(db);
  bool groupOccurrenceCountPrepared = false;
  const auto countGroupOccurrences = [&](const QByteArray& hash,
                                         const qint64 sizeBytes,
                                         const int mediaType,
                                         const int width,
                                         const int height,
                                         qint64* outCount) -> bool {
    if (!groupOccurrenceCountPrepared)
    {
      QString countSql = QStringLiteral(
        "SELECT COUNT(*) FROM files AS files "
        "JOIN file_directories AS dir ON dir.dir_id=files.dir_id "
        "WHERE files.hash = ? AND ")
                         + validHashWhereClause() + QStringLiteral(
        " AND files.size_bytes = ? AND files.media_type = ? AND files.width = ? "
        "AND files.height = ? AND ")
                         + validPathIdentityWhereClause() + QStringLiteral(" AND ")
                         + completedRunWhereClause();
      const QString activeFilter = cacheValidationActiveWhereClause(db);
      if (!activeFilter.isEmpty())
      {
        countSql += QStringLiteral(" AND ") + activeFilter;
      }
      if (!groupOccurrenceCountQuery.prepare(countSql))
      {
        return false;
      }
      groupOccurrenceCountPrepared = true;
    }
    groupOccurrenceCountQuery.bindValue(0, hash);
    groupOccurrenceCountQuery.bindValue(1, sizeBytes);
    groupOccurrenceCountQuery.bindValue(2, mediaType);
    groupOccurrenceCountQuery.bindValue(3, width);
    groupOccurrenceCountQuery.bindValue(4, height);
    if (!groupOccurrenceCountQuery.exec() || !groupOccurrenceCountQuery.next())
    {
      groupOccurrenceCountQuery.finish();
      return false;
    }
    *outCount = groupOccurrenceCountQuery.value(0).toLongLong();
    groupOccurrenceCountQuery.finish();
    return true;
  };
  // Keyed form for callers that already carry the persisted path_key (e.g.
  // findings), so the captured group matches exactly the row they upsert.
  const auto collectAffectedKey = [&](const QByteArray& key) -> bool {
    if (key.isEmpty())
    {
      return true;
    }
    if (publication != nullptr && !publication->affectedPathKeys.contains(key))
    {
      publication->affectedPathKeys.push_back(key);
    }
    const auto splitKey = dedup::splitBinaryPathKey(key);
    if (!splitKey)
    {
      return true;
    }
    QSqlQuery signature(db);
    if (!signature.prepare(
          QStringLiteral(
            "SELECT files.hash,files.size_bytes,files.media_type,files.width,files.height "
            "FROM file_directories AS dir "
            "JOIN files ON files.dir_id=dir.dir_id "
            "WHERE dir.dir_key = ? AND files.leaf_name = ? LIMIT 1")))
    {
      return false;
    }
    signature.bindValue(0, splitKey->dirKey);
    signature.bindValue(1, splitKey->leafName);
    if (!signature.exec())
    {
      return false;
    }
    if (!signature.next())
    {
      return true;
    }
    const auto hashHexValue = sha256HexFromDatabaseValue(signature.value(0));
    const qint64 sizeBytes = signature.value(1).toLongLong();
    const int mediaType = signature.value(2).toInt();
    const int width = signature.value(3).toInt();
    const int height = signature.value(4).toInt();
    if (!hashHexValue || !isValidMediaTypeValue(mediaType))
    {
      return true;
    }
    const QString hashHex = *hashHexValue;
    const QByteArray hash = signature.value(0).toByteArray();
    const QString groupKey = dedup::buildGroupKey(
      hashHex, sizeBytes, static_cast<dedup::MediaType>(mediaType), width, height);
    if (affectedSignatures.contains(groupKey))
    {
      return true;
    }
    qint64 beforeCount = 0;
    if (!countGroupOccurrences(hash, sizeBytes, mediaType, width, height, &beforeCount))
    {
      return false;
    }
    affectedSignatures.insert(
      groupKey,
      GroupSignature{hash, hashHex, sizeBytes, mediaType, width, height, beforeCount});
    return true;
  };
  const auto collectAffectedPath = [&](const QString& path) -> bool {
    return collectAffectedKey(keyForPath(path));
  };
  if (publication != nullptr)
  {
    for (const QString& path : result.stalePathKeys)
    {
      if (!collectAffectedPath(path))
      {
        return rollback(QStringLiteral("Failed to capture affected duplicate-group identities."));
      }
    }
    for (const QString& path : result.excludedPathKeys)
    {
      if (!collectAffectedPath(path))
      {
        return rollback(QStringLiteral("Failed to capture excluded duplicate-group identities."));
      }
    }
    for (const QString& path : result.changedPathKeys)
    {
      if (!collectAffectedPath(path))
      {
        return rollback(QStringLiteral("Failed to capture affected duplicate-group identities."));
      }
    }
    for (const auto& proof : result.contentRechecks)
    {
      if (!collectAffectedPath(proof.expected.path))
      {
        return rollback(QStringLiteral("Failed to capture rechecked duplicate-group identities."));
      }
    }
    for (const QString& path : result.deferredPathKeys)
    {
      if (!collectAffectedPath(path))
      {
        return rollback(QStringLiteral("Failed to capture deferred duplicate-group identities."));
      }
    }
    // Findings are not part of the duplicate-group summary key, so every
    // finding this publication opens or resolves must report its group.  Use
    // the same key and skip rule as the findings upsert below, which records
    // only findings with a path key and a complete scope identity.
    for (const CacheCleanupResult::Finding& finding : result.unresolvedFindings)
    {
      if (finding.pathKey.isEmpty() || finding.scopePathKey.isEmpty()
          || finding.scopeLocator.isEmpty())
      {
        continue;
      }
      if (!collectAffectedKey(finding.pathKey))
      {
        return rollback(QStringLiteral("Failed to capture finding duplicate-group identities."));
      }
    }
    QSqlQuery openFinding(db);
    // Without the findings table no finding can be resolved here.
    if (openFinding.prepare(QStringLiteral(
          "SELECT 1 FROM cache_validation_findings WHERE path_key = ? AND resolved_ms IS NULL")))
    {
      for (const QString& path : result.verifiedPathKeys)
      {
        const QByteArray key = keyForPath(path);
        if (key.isEmpty())
        {
          continue;
        }
        openFinding.bindValue(0, key);
        if (!openFinding.exec())
        {
          return rollback(openFinding.lastError().text());
        }
        const bool hadOpenFinding = openFinding.next();
        openFinding.finish();
        if (hadOpenFinding && !collectAffectedPath(path))
        {
          return rollback(QStringLiteral("Failed to capture resolved duplicate-group identities."));
        }
      }
    }
  }

  const auto finishAffectedGroups = [&]() -> bool {
    for (auto it = affectedSignatures.cbegin(); it != affectedSignatures.cend(); ++it)
    {
      const QString& groupKey = it.key();
      const GroupSignature& signature = it.value();
      qint64 afterCount = 0;
      if (!countGroupOccurrences(
            signature.hash, signature.sizeBytes, signature.mediaType, signature.width,
            signature.height, &afterCount))
      {
        return false;
      }
      if (publication != nullptr)
      {
        publication->affectedDuplicateGroupKeys.push_back(groupKey);
        publication->affectedDuplicateGroups.push_back(
          CacheCleanupResult::DuplicateGroupImpact{
            groupKey,
            signature.hashHex,
            signature.sizeBytes,
            signature.mediaType,
            signature.width,
            signature.height,
            signature.beforeCount,
            afterCount});
        publication->duplicateGroupCountDelta += (afterCount > 1 ? 1 : 0)
                                                  - (signature.beforeCount > 1 ? 1 : 0);
      }
    }
    return true;
  };
  // Content proofs describe the exact cache snapshot that was read before
  // hashing. Never let their later publication overwrite a scan or a newer
  // reconciliation that committed while the helper was reading the file.
  const QString recheckGuard = QStringLiteral(
    "file_id=? AND dir_id=(SELECT dir_id FROM file_directories WHERE dir_key=?) AND leaf_name=? "
    "AND hash=? AND size_bytes=? "
    "AND media_type=? AND width=? AND height=? AND last_seen_run=? "
    "AND volume_serial=? AND physical_file_id=? AND change_time_100ns=? "
    "AND link_count=? AND reparse_tag=? AND attributes=? "
    "AND created_ms=? AND modified_ms=? AND accessed_ms=?");
  const auto bindRecheckGuard = [](QSqlQuery& query, int index,
                                   const CacheCleanupResult::ContentRecheckProof& proof,
                                   const dedup::SplitCanonicalFilePath& splitPath) {
    const auto& expected = proof.expected;
    query.bindValue(index++, expected.fileId);
    query.bindValue(index++, splitPath.dirKey);
    query.bindValue(index++, splitPath.leafName);
    query.bindValue(index++, QByteArray::fromHex(proof.group.hashHex.toLatin1()));
    query.bindValue(index++, proof.group.sizeBytes);
    query.bindValue(index++, static_cast<int>(proof.group.mediaType));
    query.bindValue(index++, proof.group.width);
    query.bindValue(index++, proof.group.height);
    query.bindValue(index++, expected.lastSeenRun);
    query.bindValue(index++, dedup::unsignedIdentityValueToSqlInteger(expected.volumeSerial));
    query.bindValue(index++, expected.physicalFileId);
    query.bindValue(index++, expected.changeTime100ns);
    query.bindValue(index++, static_cast<qulonglong>(expected.linkCount));
    query.bindValue(index++, expected.reparseTag);
    query.bindValue(index++, expected.attributes);
    query.bindValue(index++, expected.createdMs);
    query.bindValue(index++, expected.modifiedMs);
    query.bindValue(index, expected.accessedMs);
  };
  QHash<QByteArray, const CacheCleanupResult::ContentRecheckProof*> rechecksByPath;
  for (const auto& proof : result.contentRechecks)
  {
    if (cancelToken != nullptr && cancelToken->load(std::memory_order_acquire))
    {
      return rollback(QStringLiteral("Content recheck publication was cancelled."));
    }
    const auto expectedHash = sha256DigestForDatabase(proof.group.hashHex);
    const auto& expected = proof.expected;
    const auto& observed = proof.observed;
    const auto splitExpected = dedup::splitCanonicalFilePath(QStringView(expected.path));
    const bool sameContent = expectedHash && proof.digest == *expectedHash
                             && observed.sizeBytes
                                  == static_cast<dedup::FileSize>(proof.group.sizeBytes);
    if (!expectedHash || proof.digest.size() != 32 || expected.fileId <= 0
        || !splitExpected.has_value()
        || expected.lastSeenRun <= 0 || expected.path.isEmpty() || expected.pathKey.isEmpty()
        || keyForPath(expected.path) != expected.pathKey
        || expected.sizeBytes != proof.group.sizeBytes || proof.group.sizeBytes < 0
        || expected.mediaType != static_cast<int>(proof.group.mediaType)
        || !isValidMediaTypeValue(expected.mediaType)
        || observed.deletePending || (observed.attributes & 0x10U) != 0U
        || dedup::isReparsePoint(observed.attributes) || observed.reparseTag != dedup::kNoReparseTag
        || observed.sizeBytes > static_cast<dedup::FileSize>(std::numeric_limits<qint64>::max())
        || rechecksByPath.contains(expected.pathKey)
        || result.stalePathKeys.contains(expected.path)
        || result.excludedPathKeys.contains(expected.path)
        || (sameContent ? !result.verifiedPathKeys.contains(expected.path)
                          || result.changedPathKeys.contains(expected.path)
                        : !result.changedPathKeys.contains(expected.path)
                          || result.verifiedPathKeys.contains(expected.path)))
    {
      return rollback(QStringLiteral("The content recheck proof does not match its publication."));
    }
    QSqlQuery guard(db);
    if (!guard.prepare(QStringLiteral("SELECT 1 FROM files WHERE ") + recheckGuard))
    {
      return rollback(guard.lastError().text());
    }
    bindRecheckGuard(guard, 0, proof, *splitExpected);
    if (!guard.exec())
    {
      return rollback(guard.lastError().text());
    }
    if (!guard.next())
    {
      return rollback(guard.lastError().isValid() ? guard.lastError().text()
        : QStringLiteral("The cached file changed during content recheck; retry Keep best."));
    }
    guard.finish();
    rechecksByPath.insert(expected.pathKey, &proof);
    if (sameContent)
    {
      QSqlQuery refresh(db);
      if (!refresh.prepare(QStringLiteral(
            "UPDATE files SET volume_serial=?,physical_file_id=?,change_time_100ns=?,"
            "link_count=?,reparse_tag=?,attributes=? WHERE ") + recheckGuard))
      {
        return rollback(refresh.lastError().text());
      }
      refresh.bindValue(0, dedup::unsignedIdentityValueToSqlInteger(observed.volumeSerial));
      refresh.bindValue(1, dedup::fileIdBytes(observed.fileId));
      refresh.bindValue(2, static_cast<qint64>(observed.changeTime));
      refresh.bindValue(3, static_cast<qulonglong>(observed.linkCount));
      refresh.bindValue(4, static_cast<quint32>(observed.reparseTag));
      refresh.bindValue(5, static_cast<quint32>(observed.attributes));
      bindRecheckGuard(refresh, 6, proof, *splitExpected);
      if (!refresh.exec())
      {
        return rollback(refresh.lastError().text());
      }
      if (refresh.numRowsAffected() != 1)
      {
        return rollback(QStringLiteral("The cached file changed during content recheck; retry Keep best."));
      }
    }
  }
  if (result.groupVerification)
  {
    for (const QString& path : result.changedPathKeys)
    {
      if (!rechecksByPath.contains(keyForPath(path)))
      {
        return rollback(QStringLiteral("A changed group member has no completed content recheck."));
      }
    }
  }
  auto deleteRows = [&](const QStringList& paths) -> bool {
    for (const QString& path : paths)
    {
      if (cancelToken != nullptr && cancelToken->load(std::memory_order_acquire))
      {
        return false;
      }
      const QByteArray key = keyForPath(path);
      if (key.isEmpty())
      {
        continue;
      }
      const auto splitKey = dedup::splitBinaryPathKey(key);
      if (!splitKey)
      {
        continue;
      }
      QSqlQuery deleteQuery(db);
      const auto* proof = rechecksByPath.value(key, nullptr);
      if (!deleteQuery.prepare(
            proof != nullptr
              ? QStringLiteral("DELETE FROM files WHERE ") + recheckGuard
              : QStringLiteral(
                  "DELETE FROM files "
                  "WHERE dir_id=(SELECT dir_id FROM file_directories WHERE dir_key=?) "
                  "AND leaf_name=?")))
      {
        return false;
      }
      if (proof != nullptr)
      {
        const auto splitExpected = dedup::splitCanonicalFilePath(QStringView(proof->expected.path));
        if (!splitExpected)
        {
          return false;
        }
        bindRecheckGuard(deleteQuery, 0, *proof, *splitExpected);
      }
      else
      {
        deleteQuery.bindValue(0, splitKey->dirKey);
        deleteQuery.bindValue(1, splitKey->leafName);
      }
      if (!deleteQuery.exec() || (proof != nullptr && deleteQuery.numRowsAffected() != 1))
      {
        return false;
      }
      QSqlQuery findingDelete(db);
      if (!findingDelete.prepare(QStringLiteral("DELETE FROM cache_validation_findings WHERE path_key = ?")))
      {
        return false;
      }
      findingDelete.bindValue(0, key);
      if (!findingDelete.exec())
      {
        return false;
      }
    }
    return true;
  };
  if (!deleteRows(result.stalePathKeys) || !deleteRows(result.excludedPathKeys)
      || !deleteRows(result.changedPathKeys))
  {
    return rollback(QStringLiteral("Failed to remove stale cache rows."));
  }
  const qint64 now = QDateTime::currentDateTimeUtc().toMSecsSinceEpoch();
  for (const QString& path : result.changedPathKeys)
  {
    const QByteArray key = keyForPath(path);
    if (key.isEmpty())
    {
      continue;
    }
    QSqlQuery requeue(db);
    if (!requeue.prepare(
          QStringLiteral(
            "INSERT INTO cache_validation_requeue(path_key,path,reason,queued_ms,state) "
            "VALUES(?,?,?, ?,0) ON CONFLICT(path_key) DO UPDATE SET path=excluded.path,"
            "reason=excluded.reason,queued_ms=excluded.queued_ms,state=0,last_error=''")))
    {
      return rollback(requeue.lastError().text());
    }
    requeue.bindValue(0, key);
    requeue.bindValue(1, path);
    requeue.bindValue(2, static_cast<int>(CacheCleanupResult::FindingReason::Changed));
    requeue.bindValue(3, now);
    if (!requeue.exec())
    {
      return rollback(requeue.lastError().text());
    }
  }
  for (const CacheCleanupResult::Finding& finding : result.unresolvedFindings)
  {
    if (finding.pathKey.isEmpty() || finding.scopePathKey.isEmpty() || finding.scopeLocator.isEmpty())
    {
      continue;
    }
    QSqlQuery upsert(db);
    if (!upsert.prepare(
          QStringLiteral(
            "INSERT INTO cache_validation_findings(path_key,path,scope_path_key,scope_locator,"
            "reason,detail,first_seen_ms,last_seen_ms,occurrence_count,resolved_ms) "
            "VALUES(?,?,?,?,?,?,?, ?,1,NULL) ON CONFLICT(path_key) DO UPDATE SET "
            "path=excluded.path,scope_path_key=excluded.scope_path_key,"
            "scope_locator=excluded.scope_locator,reason=excluded.reason,detail=excluded.detail,"
            "last_seen_ms=excluded.last_seen_ms,occurrence_count=cache_validation_findings.occurrence_count+1,"
            "resolved_ms=NULL")))
    {
      return rollback(upsert.lastError().text());
    }
    upsert.bindValue(0, finding.pathKey);
    upsert.bindValue(1, finding.path);
    upsert.bindValue(2, finding.scopePathKey);
    upsert.bindValue(3, finding.scopeLocator);
    upsert.bindValue(4, static_cast<int>(finding.reason));
    upsert.bindValue(5, finding.detail);
    upsert.bindValue(6, now);
    upsert.bindValue(7, now);
    if (!upsert.exec())
    {
      return rollback(upsert.lastError().text());
    }
  }
  for (const QString& path : result.verifiedPathKeys)
  {
    const QByteArray key = keyForPath(path);
    if (key.isEmpty())
    {
      continue;
    }
    QSqlQuery clear(db);
    if (!clear.prepare(QStringLiteral(
          "DELETE FROM cache_validation_findings WHERE path_key = ?")))
    {
      return rollback(clear.lastError().text());
    }
    clear.bindValue(0, key);
    if (!clear.exec())
    {
      return rollback(clear.lastError().text());
    }
  }

  // Every completed probe records an attempt on the canonical file row. A
  // verified row advances both timestamps; an unresolved or deferred row
  // retains its previous successful timestamp and only advances last_attempt_ms.
  {
    const qint64 validationNow = QDateTime::currentDateTimeUtc().toMSecsSinceEpoch();
    if (!markCacheValidationPathsVerifiedToDatabase(
          db,
          [&]() {
            QVector<QByteArray> keys;
            keys.reserve(result.verifiedPathKeys.size());
            for (const QString& path : result.verifiedPathKeys)
            {
              const QByteArray key = keyForPath(path);
              if (!key.isEmpty())
              {
                keys.push_back(key);
              }
            }
            return keys;
          }(),
          validationNow,
          result.validationRunId,
          errorMessage,
          cancelToken,
          false))
    {
      return rollback(errorMessage != nullptr ? *errorMessage
                                              : QStringLiteral("Failed to record validation state."));
    }
    for (const CacheCleanupResult::Finding& finding : result.unresolvedFindings)
    {
      if (finding.pathKey.isEmpty())
      {
        continue;
      }
      QString lookupError;
      const auto fileId = lookupCacheValidationFileId(db, 0, finding.pathKey, &lookupError);
      if (!lookupError.isEmpty())
      {
        return rollback(lookupError);
      }
      if (!fileId)
      {
        continue;  // A concurrent publication already removed this cached row.
      }
      CacheValidationFileState state;
      state.fileId = *fileId;
      state.pathKey = finding.pathKey;
      state.lastAttemptMs = validationNow;
      state.lastManualRunId = result.validationRunId;
      if (!upsertCacheValidationFileStateToDatabase(db, state, errorMessage, false))
      {
        return rollback(errorMessage != nullptr ? *errorMessage
                                                : QStringLiteral("Failed to record validation attempt."));
      }
    }
    for (const QString& path : result.deferredPathKeys)
    {
      CacheValidationFileState state;
      state.pathKey = keyForPath(path);
      if (state.pathKey.isEmpty())
      {
        continue;
      }
      QString lookupError;
      const auto fileId = lookupCacheValidationFileId(db, 0, state.pathKey, &lookupError);
      if (!lookupError.isEmpty())
      {
        return rollback(lookupError);
      }
      if (!fileId)
      {
        continue;  // A concurrent publication already removed this cached row.
      }
      state.fileId = *fileId;
      state.lastAttemptMs = validationNow;
      state.lastManualRunId = result.validationRunId;
      if (!upsertCacheValidationFileStateToDatabase(db, state, errorMessage, false))
      {
        return rollback(errorMessage != nullptr ? *errorMessage
          : QStringLiteral("Failed to record deferred validation attempt."));
      }
    }
  }

  if (publication != nullptr && !finishAffectedGroups())
  {
    return rollback(QStringLiteral("Failed to calculate affected duplicate-group counts."));
  }

  // Keep one durable keyset cursor and aggregate counters per configured
  // scope.  The baseline schema always creates cache_validation_sweeps.
  if (!result.sweepSeeds.isEmpty())
  {
    QHash<QByteArray, const CacheCleanupResult::SweepProgress*> progressByScope;
    for (const CacheCleanupResult::SweepProgress& progress : result.sweepProgress)
    {
      progressByScope.insert(progress.scopePathKey, &progress);
    }
    const qint64 sweepNow = QDateTime::currentDateTimeUtc().toMSecsSinceEpoch();
    const bool complete = !result.moreRemaining && !result.cancelled
                          && result.errorMessage.isEmpty();
    for (const CacheCleanupResult::SweepSeed& seed : result.sweepSeeds)
    {
      if (seed.scopePathKey.isEmpty() || seed.scopeLocator.isEmpty())
      {
        continue;
      }
      const CacheCleanupResult::SweepProgress* progress =
        progressByScope.value(seed.scopePathKey, nullptr);
      const qint64 checked = progress != nullptr ? progress->checkedPaths : 0;
      const qint64 removed = progress != nullptr ? progress->removedPaths : 0;
      const qint64 changed = progress != nullptr ? progress->changedPaths : 0;
      const qint64 unresolved = progress != nullptr ? progress->unresolvedPaths : 0;
      const bool scopeComplete = seed.authorized
                                  && (progress != nullptr ? progress->completed : complete);
      // A completed pass must release its durable keyset cursor.  Retaining
      // the last key causes every later idle pass to start beyond the end of
      // the scope and report zero checked rows forever, so deletes or
      // replacements made after the first pass are never observed.
      const QByteArray cursorKey = !scopeComplete && progress != nullptr
                                      && !progress->cursorPathKey.isEmpty()
                                    ? progress->cursorPathKey
                                    : QByteArrayLiteral("");
      const qint64 cursorRowId = !scopeComplete && progress != nullptr
                                     && progress->cursorRowId > 0
                                   ? progress->cursorRowId
                                   : 0;
      const int state = !seed.authorized ? static_cast<int>(CacheValidationSweepState::Idle)
                        : scopeComplete ? static_cast<int>(CacheValidationSweepState::Complete)
                                         : static_cast<int>(CacheValidationSweepState::Running);
      // A transient automatic probe must not hide every cached member of its
      // scope. Zero preserves the prior availability without claiming online.
      const int availability = seed.authorized ? 1 : result.preserveUncertainRows ? 0 : 2;
      const QString lastError = progress != nullptr && !progress->lastError.isEmpty()
                                  ? progress->lastError
                                  : (seed.lastError.isNull() ? QStringLiteral("") : seed.lastError);

      QSqlQuery sweep(db);
      if (!sweep.prepare(QStringLiteral(
            "INSERT INTO cache_validation_sweeps("
            "scope_path_key,scope_locator,root_volume_serial,root_file_id,cursor_path_key,"
            "cursor_rowid,state,last_started_ms,last_completed_ms,checked_count,removed_count,"
            "changed_count,unresolved_count,availability,last_error,next_due_ms) "
            "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?) "
            "ON CONFLICT(scope_path_key) DO UPDATE SET scope_locator=excluded.scope_locator,"
            "root_volume_serial=CASE WHEN excluded.availability=0 "
            "THEN cache_validation_sweeps.root_volume_serial WHEN excluded.root_volume_serial<>0 "
            "THEN excluded.root_volume_serial ELSE cache_validation_sweeps.root_volume_serial END,"
            "root_file_id=CASE WHEN excluded.availability=0 "
            "THEN cache_validation_sweeps.root_file_id WHEN length(excluded.root_file_id)>0 "
            "THEN excluded.root_file_id ELSE cache_validation_sweeps.root_file_id END,"
            "cursor_path_key=CASE WHEN excluded.state=2 THEN X'' "
            "WHEN length(excluded.cursor_path_key)>0 "
            "THEN excluded.cursor_path_key ELSE cache_validation_sweeps.cursor_path_key END,"
            "cursor_rowid=CASE WHEN excluded.state=2 THEN 0 "
            "WHEN length(excluded.cursor_path_key)>0 "
            "THEN excluded.cursor_rowid ELSE cache_validation_sweeps.cursor_rowid END,"
            "state=CASE WHEN excluded.availability=0 "
            "THEN cache_validation_sweeps.state ELSE excluded.state END,"
            "last_started_ms=CASE WHEN excluded.state<>0 "
            "AND (cache_validation_sweeps.last_started_ms=0 OR cache_validation_sweeps.state=2) "
            "THEN excluded.last_started_ms "
            "ELSE cache_validation_sweeps.last_started_ms END,"
            "last_completed_ms=CASE WHEN excluded.state=2 THEN excluded.last_completed_ms "
            "ELSE cache_validation_sweeps.last_completed_ms END,"
            "checked_count=cache_validation_sweeps.checked_count+excluded.checked_count,"
            "removed_count=cache_validation_sweeps.removed_count+excluded.removed_count,"
            "changed_count=cache_validation_sweeps.changed_count+excluded.changed_count,"
            "unresolved_count=cache_validation_sweeps.unresolved_count+excluded.unresolved_count,"
            "availability=CASE WHEN excluded.availability=0 THEN cache_validation_sweeps.availability "
            "ELSE excluded.availability END,last_error=excluded.last_error,"
            "next_due_ms=CASE WHEN excluded.availability=0 THEN cache_validation_sweeps.next_due_ms "
            "ELSE excluded.next_due_ms END")))
      {
        return rollback(sweep.lastError().text());
      }
      sweep.bindValue(0, seed.scopePathKey);
      sweep.bindValue(1, seed.scopeLocator);
      sweep.bindValue(2, dedup::unsignedIdentityValueToSqlInteger(seed.rootVolumeSerial));
      sweep.bindValue(3, seed.rootFileId.isEmpty() ? QByteArray(16, '\0') : seed.rootFileId);
      sweep.bindValue(4, cursorKey);
      sweep.bindValue(5, cursorRowId);
      sweep.bindValue(6, state);
      sweep.bindValue(7, seed.authorized ? sweepNow : 0);
      sweep.bindValue(8, scopeComplete ? sweepNow : 0);
      sweep.bindValue(9, checked);
      sweep.bindValue(10, removed);
      sweep.bindValue(11, changed);
      sweep.bindValue(12, unresolved);
      sweep.bindValue(13, availability);
      sweep.bindValue(14, lastError);
      sweep.bindValue(15, scopeComplete ? sweepNow : 0);
      if (!sweep.exec())
      {
        return rollback(sweep.lastError().text());
      }
    }
  }
  if (linkSeq)
  {
    QStringList linkedGroupKeys = affectedSignatures.keys();
    linkedGroupKeys.sort();
    QString linkError;
    if (!finishResultsRevisionLink(db, *linkSeq, linkedGroupKeys, true, &linkError))
    {
      return rollback(linkError);
    }
  }
  if (manageTransaction && !db.commit())
  {
    return rollback(db.lastError().text());
  }
  return true;
}

DatabaseManager::CacheValidationSummaryResult
  DatabaseManager::loadCacheValidationScopeSummariesFromDatabase(
    const QSqlDatabase& db, const std::atomic_bool* cancelToken)
{
  CacheValidationSummaryResult result;
  if (!db.isOpen())
  {
    result.errorMessage = QStringLiteral("SQLite database is not open.");
    return result;
  }
  QSqlDatabase queryDatabase = db;
  QString tableError;
  if (!tableExists(
        queryDatabase, QStringLiteral("main"), QStringLiteral("cache_validation_sweeps"),
        &tableError))
  {
    if (!tableError.isEmpty())
    {
      result.errorMessage = tableError;
    }
    return result;
  }
  result.schemaAvailable = true;
  QSqlQuery query(queryDatabase);
  query.setForwardOnly(true);
  if (!query.exec(QStringLiteral(
        "SELECT sweep.scope_path_key,sweep.scope_locator,sweep.state,sweep.cursor_path_key,"
        "sweep.cursor_rowid,sweep.last_started_ms,sweep.last_completed_ms,sweep.checked_count,"
        "sweep.removed_count,sweep.changed_count,sweep.unresolved_count,"
        "sweep.availability,"
        "COALESCE(NULLIF(sweep.last_error,''),(SELECT finding.detail FROM cache_validation_findings AS finding WHERE "
        "finding.scope_path_key=sweep.scope_path_key AND finding.resolved_ms IS NULL "
        "ORDER BY finding.last_seen_ms DESC LIMIT 1),''),"
        "(SELECT COUNT(*) FROM cache_validation_findings AS finding WHERE "
        "finding.scope_path_key=sweep.scope_path_key AND finding.resolved_ms IS NULL) "
        "FROM cache_validation_sweeps AS sweep ORDER BY sweep.scope_locator COLLATE NOCASE,"
        "sweep.scope_path_key")))
  {
    result.errorMessage = query.lastError().text();
    return result;
  }
  while (query.next())
  {
    if (cancelToken != nullptr && cancelToken->load(std::memory_order_acquire))
    {
      break;
    }
    CacheValidationScopeSummary summary;
    summary.scopePathKey = query.value(0).toByteArray();
    summary.scopeLocator = query.value(1).toString();
    const int state = query.value(2).toInt();
    summary.state = state == static_cast<int>(CacheValidationSweepState::Complete)
                      ? CacheValidationSweepState::Complete
                    : state == static_cast<int>(CacheValidationSweepState::Running)
                      ? CacheValidationSweepState::Running
                      : CacheValidationSweepState::Idle;
    summary.cursorPathKey = query.value(3).toByteArray();
    summary.cursorRowId = query.value(4).toLongLong();
    summary.lastStartedMs = query.value(5).toLongLong();
    summary.lastCompletedMs = query.value(6).toLongLong();
    summary.checkedCount = query.value(7).toLongLong();
    summary.removedCount = query.value(8).toLongLong();
    summary.changedCount = query.value(9).toLongLong();
    summary.unresolvedCount = query.value(10).toLongLong();
    summary.available = query.value(11).toInt() == 1;
    summary.lastError = query.value(12).toString();
    summary.activeFindingCount = query.value(13).toLongLong();
    result.scopes.push_back(std::move(summary));
  }
  if (query.lastError().isValid())
  {
    result.errorMessage = query.lastError().text();
  }
  return result;
}

bool DatabaseManager::upsertCacheValidationFileStateToDatabase(
  QSqlDatabase& db,
  const CacheValidationFileState& state,
  QString* errorMessage,
  const bool manageTransaction)
{
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  if (!db.isOpen() || (state.fileId <= 0 && state.pathKey.isEmpty()))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = !db.isOpen() ? QStringLiteral("SQLite database is not open.")
                                   : QStringLiteral("Cache validation file id is empty.");
    }
    return false;
  }
  const bool ownsTransaction = manageTransaction;
  if (ownsTransaction && !db.transaction())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = db.lastError().text();
    }
    return false;
  }
  const auto fail = [&](const QString& message) {
    if (ownsTransaction)
    {
      db.rollback();
    }
    if (errorMessage != nullptr)
    {
      *errorMessage = message;
    }
    return false;
  };

  QString lookupError;
  const std::optional<qint64> fileId = lookupCacheValidationFileId(
    db, state.fileId, state.pathKey, &lookupError);
  if (!lookupError.isEmpty())
  {
    return fail(lookupError);
  }
  if (!fileId.has_value())
  {
    return fail(QStringLiteral("Cache validation file id is not present in files."));
  }

  QSqlQuery query(db);
  if (!query.prepare(QStringLiteral(
        "UPDATE files SET "
        "volume_serial=CASE WHEN ?<>0 THEN ? ELSE volume_serial END,"
        "first_indexed_ms=CASE WHEN first_indexed_ms=0 THEN ? ELSE first_indexed_ms END,"
        "last_attempt_ms=MAX(last_attempt_ms,?),"
        "last_successful_ms=MAX(last_successful_ms,?),"
        "last_manual_run_id=CASE WHEN ?<>0 THEN ? ELSE last_manual_run_id END "
        "WHERE file_id=?")))
  {
    return fail(query.lastError().text());
  }
  const qlonglong sqlVolumeSerial = static_cast<qlonglong>(state.volumeSerial);
  query.bindValue(0, QVariant::fromValue<qlonglong>(sqlVolumeSerial));
  query.bindValue(1, QVariant::fromValue<qlonglong>(sqlVolumeSerial));
  query.bindValue(2, state.firstIndexedMs);
  query.bindValue(3, state.lastAttemptMs);
  query.bindValue(4, state.lastSuccessfulMs);
  query.bindValue(5, state.lastManualRunId);
  query.bindValue(6, state.lastManualRunId);
  query.bindValue(7, *fileId);
  if (!query.exec())
  {
    return fail(query.lastError().text());
  }
  if (ownsTransaction && !db.commit())
  {
    const QString commitError = db.lastError().text();
    return fail(commitError);
  }
  return true;
}

bool DatabaseManager::markCacheValidationPathsVerifiedToDatabase(
  QSqlDatabase& db,
  const QVector<QByteArray>& pathKeys,
  const qint64 validationMs,
  const qint64 manualRunId,
  QString* errorMessage,
  const std::atomic_bool* cancelToken,
  const bool manageTransaction)
{
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  if (!db.isOpen())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("SQLite database is not open.");
    }
    return false;
  }
  const bool ownsTransaction = manageTransaction;
  if (ownsTransaction && !db.transaction())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = db.lastError().text();
    }
    return false;
  }
  const auto fail = [&](const QString& message) {
    if (ownsTransaction)
    {
      db.rollback();
    }
    if (errorMessage != nullptr)
    {
      *errorMessage = message;
    }
    return false;
  };
  QSqlQuery query(db);
  if (!query.prepare(QStringLiteral(
        // Verification does not establish historical insertion time; keep
        // first_indexed_ms untouched so only scan publication sets it.
        "UPDATE files SET "
        "last_attempt_ms=MAX(last_attempt_ms,?),"
        "last_successful_ms=MAX(last_successful_ms,?),"
        "last_manual_run_id=CASE WHEN ?<>0 THEN ? ELSE last_manual_run_id END "
        "WHERE dir_id=(SELECT dir_id FROM file_directories WHERE dir_key=?) "
        "AND leaf_name=?")))
  {
    return fail(query.lastError().text());
  }
  for (const QByteArray& key : pathKeys)
  {
    if (cancelToken != nullptr && cancelToken->load(std::memory_order_acquire))
    {
      return fail(QStringLiteral("Cache validation publication was cancelled."));
    }
    if (key.isEmpty())
    {
      continue;
    }
    const auto splitKey = dedup::splitBinaryPathKey(key);
    if (!splitKey)
    {
      continue;
    }
    query.bindValue(0, validationMs);
    query.bindValue(1, validationMs);
    query.bindValue(2, manualRunId);
    query.bindValue(3, manualRunId);
    query.bindValue(4, splitKey->dirKey);
    query.bindValue(5, splitKey->leafName);
    if (!query.exec())
    {
      return fail(query.lastError().text());
    }
    query.finish();
  }
  if (ownsTransaction && !db.commit())
  {
    const QString commitError = db.lastError().text();
    return fail(commitError);
  }
  return true;
}

bool DatabaseManager::markCacheValidationScanRunVerifiedToDatabase(
  QSqlDatabase& db,
  const qint64 scanRunId,
  const qint64 validationMs,
  const qint64 manualRunId,
  QString* errorMessage,
  const std::atomic_bool* cancelToken,
  const bool manageTransaction)
{
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  if (!db.isOpen() || scanRunId <= 0)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = !db.isOpen() ? QStringLiteral("SQLite database is not open.")
                                   : QStringLiteral("Invalid scan run id for validation state.");
    }
    return false;
  }
  if (cancelToken != nullptr && cancelToken->load(std::memory_order_acquire))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("Cache validation publication was cancelled.");
    }
    return false;
  }
  const bool ownsTransaction = manageTransaction;
  if (ownsTransaction && !db.transaction())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = db.lastError().text();
    }
    return false;
  }
  const auto fail = [&](const QString& message) {
    if (ownsTransaction)
    {
      db.rollback();
    }
    if (errorMessage != nullptr)
    {
      *errorMessage = message;
    }
    return false;
  };
  QSqlQuery query(db);
  if (!query.prepare(QStringLiteral(
        // Use the retired pre-publication table to distinguish a genuinely
        // new/replaced identity from a republished row, so the latter keeps
        // first_indexed_ms unknown instead of fabricating a historical
        // timestamp.
        "UPDATE files SET "
        "first_indexed_ms=CASE WHEN files.first_indexed_ms=0 "
        "AND NOT EXISTS (SELECT 1 FROM scan_publish_files AS previous "
        "WHERE previous.dir_id=files.dir_id "
        "AND previous.leaf_name=files.leaf_name "
        "AND previous.last_seen_run<>files.last_seen_run "
        "AND previous.volume_serial=files.volume_serial "
        "AND previous.physical_file_id=files.physical_file_id) "
        "THEN ? ELSE files.first_indexed_ms END,"
        "last_attempt_ms=MAX(files.last_attempt_ms,?),"
        "last_successful_ms=MAX(files.last_successful_ms,?),"
        "last_manual_run_id=CASE WHEN ?<>0 THEN ? ELSE files.last_manual_run_id END "
        // Drive from the bounded stage run rather than scanning all files.
        "WHERE files.file_id IN ("
        "SELECT matched.file_id FROM scan_stage_files AS staged CROSS JOIN files AS matched "
        "ON matched.dir_id=staged.dir_id AND matched.leaf_name=staged.leaf_name "
        "WHERE staged.last_seen_run=? AND staged.skip_reason=0 "
        "AND matched.last_seen_run=? AND matched.dir_id>0 "
        "AND matched.leaf_name IS NOT NULL AND matched.leaf_name<>'')")))
  {
    return fail(query.lastError().text());
  }
  query.bindValue(0, validationMs);
  query.bindValue(1, validationMs);
  query.bindValue(2, validationMs);
  query.bindValue(3, manualRunId);
  query.bindValue(4, manualRunId);
  query.bindValue(5, scanRunId);
  query.bindValue(6, scanRunId);
  if (!query.exec())
  {
    return fail(query.lastError().text());
  }
  if (ownsTransaction && !db.commit())
  {
    const QString commitError = db.lastError().text();
    return fail(commitError);
  }
  return true;
}

std::optional<DatabaseManager::CacheValidationFileState>
DatabaseManager::loadCacheValidationFileStateFromDatabase(
    const QSqlDatabase& db, const QByteArray& pathKey, QString* errorMessage)
{
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  if (!db.isOpen() || pathKey.isEmpty())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = !db.isOpen() ? QStringLiteral("SQLite database is not open.")
                                   : QStringLiteral("Cache validation path key is empty.");
    }
    return std::nullopt;
  }
  const auto splitKey = dedup::splitBinaryPathKey(pathKey);
  if (!splitKey)
  {
    return std::nullopt;
  }
  QSqlQuery query(db);
  if (!query.prepare(QStringLiteral(
        "SELECT files.file_id,files.volume_serial,files.first_indexed_ms,"
        "files.last_attempt_ms,files.last_successful_ms,files.last_manual_run_id "
        "FROM file_directories AS dir "
        "JOIN files AS files ON files.dir_id=dir.dir_id "
        "WHERE dir.dir_key=? AND files.leaf_name=? LIMIT 1")))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = query.lastError().text();
    }
    return std::nullopt;
  }
  query.bindValue(0, splitKey->dirKey);
  query.bindValue(1, splitKey->leafName);
  if (!query.exec())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = query.lastError().text();
    }
    return std::nullopt;
  }
  if (!query.next())
  {
    return std::nullopt;
  }
  CacheValidationFileState state;
  state.fileId = query.value(0).toLongLong();
  state.pathKey = pathKey;
  state.volumeSerial = dedup::unsignedIdentityValueFromSqlInteger(query.value(1).toLongLong());
  state.firstIndexedMs = query.value(2).toLongLong();
  state.lastAttemptMs = query.value(3).toLongLong();
  state.lastSuccessfulMs = query.value(4).toLongLong();
  state.lastManualRunId = query.value(5).toLongLong();
  return state;
}

bool DatabaseManager::createCacheValidationRunToDatabase(
  QSqlDatabase& db,
  const CacheValidationRunRecord& run,
  qint64* runId,
  QString* errorMessage)
{
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  if (runId != nullptr)
  {
    *runId = 0;
  }
  if (!db.isOpen())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("SQLite database is not open.");
    }
    return false;
  }
  QSqlQuery query(db);
  if (!query.prepare(QStringLiteral(
        "INSERT INTO cache_validation_runs(configuration_digest,target_generation,mode,ordering,"
        "state,created_ms,started_ms,updated_ms,finished_ms,checked_count,remaining_count,"
        "removed_count,changed_count,unresolved_count,current_scope_path_key,last_error) "
        "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)")))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = query.lastError().text();
    }
    return false;
  }
  query.bindValue(0, run.configurationDigest);
  query.bindValue(1, run.targetGeneration);
  query.bindValue(2, static_cast<int>(run.mode));
  query.bindValue(3, static_cast<int>(run.ordering));
  query.bindValue(4, static_cast<int>(run.state));
  query.bindValue(5, run.createdMs);
  query.bindValue(6, run.startedMs);
  query.bindValue(7, run.updatedMs);
  query.bindValue(8, run.finishedMs);
  query.bindValue(9, run.checkedCount);
  query.bindValue(10, run.remainingCount);
  query.bindValue(11, run.removedCount);
  query.bindValue(12, run.changedCount);
  query.bindValue(13, run.unresolvedCount);
  query.bindValue(14, run.currentScopePathKey);
  query.bindValue(15, run.lastError.isNull() ? QStringLiteral("") : run.lastError);
  if (!query.exec())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = query.lastError().text();
    }
    return false;
  }
  if (runId != nullptr)
  {
    *runId = query.lastInsertId().toLongLong();
  }
  return true;
}

bool DatabaseManager::upsertCacheValidationRunScopeToDatabase(
  QSqlDatabase& db,
  const CacheValidationRunScopeRecord& scope,
  QString* errorMessage,
  const bool manageTransaction)
{
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  if (!db.isOpen() || scope.runId <= 0 || scope.scopePathKey.isEmpty()
      || scope.scopeLocator.isEmpty())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = !db.isOpen() ? QStringLiteral("SQLite database is not open.")
                                   : QStringLiteral("Invalid cache validation scope record.");
    }
    return false;
  }
  // A newly reserved manual run records scope identity after authorization.
  // Keep the schema's fixed-width zero identity until that proof is available;
  // binding an explicit empty BLOB would violate the NOT NULL/16-byte check
  // and make every initial run reservation fail before its first slice.
  QByteArray rootFileId = scope.rootFileId;
  if (rootFileId.isEmpty())
  {
    rootFileId = QByteArray(16, '\0');
  }
  else if (rootFileId.size() != 16)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("Invalid cache validation scope root file identity.");
    }
    return false;
  }
  const bool ownsTransaction = manageTransaction;
  if (ownsTransaction && !db.transaction())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = db.lastError().text();
    }
    return false;
  }
  const auto fail = [&](const QString& message) {
    if (ownsTransaction)
    {
      db.rollback();
    }
    if (errorMessage != nullptr)
    {
      *errorMessage = message;
    }
    return false;
  };
  QSqlQuery query(db);
  if (!query.prepare(QStringLiteral(
        "INSERT INTO cache_validation_run_scopes(run_id,scope_path_key,scope_locator,"
        "root_volume_serial,root_file_id,ordering_lane,timestamp_lane,cursor_path_key,cursor_rowid,"
        "cursor_last_attempt_ms,cursor_last_successful_ms,cursor_first_indexed_ms,state,checked_count,"
        "remaining_count,removed_count,changed_count,unresolved_count,last_attempt_ms,"
        "completed_ms,last_error) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?) "
        "ON CONFLICT(run_id,scope_path_key) DO UPDATE SET scope_locator=excluded.scope_locator,"
        "root_volume_serial=excluded.root_volume_serial,root_file_id=excluded.root_file_id,"
        "ordering_lane=excluded.ordering_lane,timestamp_lane=excluded.timestamp_lane,"
        "cursor_path_key=excluded.cursor_path_key,cursor_rowid=excluded.cursor_rowid,"
        "cursor_last_attempt_ms=excluded.cursor_last_attempt_ms,"
        "cursor_last_successful_ms=excluded.cursor_last_successful_ms,"
        "cursor_first_indexed_ms=excluded.cursor_first_indexed_ms,"
        "state=excluded.state,checked_count=excluded.checked_count,"
        "remaining_count=excluded.remaining_count,removed_count=excluded.removed_count,"
        "changed_count=excluded.changed_count,unresolved_count=excluded.unresolved_count,"
        "last_attempt_ms=excluded.last_attempt_ms,completed_ms=excluded.completed_ms,"
        "last_error=excluded.last_error")))
  {
    return fail(query.lastError().text());
  }
  query.bindValue(0, scope.runId);
  query.bindValue(1, scope.scopePathKey);
  query.bindValue(2, scope.scopeLocator);
  query.bindValue(3, QVariant::fromValue<qlonglong>(static_cast<qlonglong>(scope.rootVolumeSerial)));
  query.bindValue(4, rootFileId);
  query.bindValue(5, static_cast<int>(scope.orderingLane));
  query.bindValue(6, static_cast<int>(scope.timestampLane));
  query.bindValue(7, scope.cursorPathKey.isNull() ? QByteArrayLiteral("") : scope.cursorPathKey);
  query.bindValue(8, scope.cursorRowId);
  query.bindValue(9, scope.cursorLastAttemptMs);
  query.bindValue(10, scope.cursorLastSuccessfulMs);
  query.bindValue(11, scope.cursorFirstIndexedMs);
  query.bindValue(12, static_cast<int>(scope.state));
  query.bindValue(13, scope.checkedCount);
  query.bindValue(14, scope.remainingCount);
  query.bindValue(15, scope.removedCount);
  query.bindValue(16, scope.changedCount);
  query.bindValue(17, scope.unresolvedCount);
  query.bindValue(18, scope.lastAttemptMs);
  query.bindValue(19, scope.completedMs);
  query.bindValue(20, scope.lastError.isNull() ? QStringLiteral("") : scope.lastError);
  if (!query.exec())
  {
    return fail(query.lastError().text());
  }
  if (ownsTransaction && !db.commit())
  {
    const QString commitError = db.lastError().text();
    return fail(commitError);
  }
  return true;
}

bool DatabaseManager::updateCacheValidationRunToDatabase(
  QSqlDatabase& db,
  const CacheValidationRunRecord& run,
  QString* errorMessage,
  const bool manageTransaction)
{
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  if (!db.isOpen() || run.id <= 0)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = !db.isOpen() ? QStringLiteral("SQLite database is not open.")
                                   : QStringLiteral("Invalid cache validation run id.");
    }
    return false;
  }
  const bool ownsTransaction = manageTransaction;
  if (ownsTransaction && !db.transaction())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = db.lastError().text();
    }
    return false;
  }
  const auto fail = [&](const QString& message) {
    if (ownsTransaction)
    {
      db.rollback();
    }
    if (errorMessage != nullptr)
    {
      *errorMessage = message;
    }
    return false;
  };
  QSqlQuery query(db);
  if (!query.prepare(QStringLiteral(
        "UPDATE cache_validation_runs SET configuration_digest=?,target_generation=?,mode=?,"
        "ordering=?,state=?,created_ms=?,started_ms=?,updated_ms=?,finished_ms=?,checked_count=?,"
        "remaining_count=?,removed_count=?,changed_count=?,unresolved_count=?,"
        "current_scope_path_key=?,last_error=? WHERE id=? AND updated_ms<=?")))
  {
    return fail(query.lastError().text());
  }
  query.bindValue(0, run.configurationDigest);
  query.bindValue(1, run.targetGeneration);
  query.bindValue(2, static_cast<int>(run.mode));
  query.bindValue(3, static_cast<int>(run.ordering));
  query.bindValue(4, static_cast<int>(run.state));
  query.bindValue(5, run.createdMs);
  query.bindValue(6, run.startedMs);
  query.bindValue(7, run.updatedMs);
  query.bindValue(8, run.finishedMs);
  query.bindValue(9, run.checkedCount);
  query.bindValue(10, run.remainingCount);
  query.bindValue(11, run.removedCount);
  query.bindValue(12, run.changedCount);
  query.bindValue(13, run.unresolvedCount);
  query.bindValue(14, run.currentScopePathKey);
  query.bindValue(15, run.lastError.isNull() ? QStringLiteral("") : run.lastError);
  query.bindValue(16, run.id);
  // Controller/helper callbacks can arrive out of order.  Treat an older
  // snapshot as a benign no-op rather than allowing it to roll a completed
  // or paused run back to an earlier state.
  query.bindValue(17, run.updatedMs);
  if (!query.exec())
  {
    return fail(query.lastError().text());
  }
  if (ownsTransaction && !db.commit())
  {
    const QString commitError = db.lastError().text();
    return fail(commitError);
  }
  return true;
}

bool DatabaseManager::updateCacheValidationRunScopeToDatabase(
  QSqlDatabase& db,
  const CacheValidationRunScopeRecord& scope,
  QString* errorMessage,
  const bool manageTransaction)
{
  // Upsert is safe for a newly-created scope and avoids a race between a
  // helper's first cursor checkpoint and the controller's durable reservation.
  return upsertCacheValidationRunScopeToDatabase(db, scope, errorMessage, manageTransaction);
}

std::optional<DatabaseManager::CacheValidationRunRecord>
  DatabaseManager::loadCacheValidationRunFromDatabase(
    const QSqlDatabase& db, const qint64 runId, QString* errorMessage)
{
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  if (!db.isOpen() || runId <= 0)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = !db.isOpen() ? QStringLiteral("SQLite database is not open.")
                                   : QStringLiteral("Invalid cache validation run id.");
    }
    return std::nullopt;
  }
  QSqlQuery query(db);
  if (!query.prepare(QStringLiteral(
        "SELECT id,configuration_digest,target_generation,mode,ordering,state,created_ms,"
        "started_ms,updated_ms,finished_ms,checked_count,remaining_count,removed_count,"
        "changed_count,unresolved_count,current_scope_path_key,last_error "
        "FROM cache_validation_runs WHERE id=?")))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = query.lastError().text();
    }
    return std::nullopt;
  }
  query.bindValue(0, runId);
  if (!query.exec())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = query.lastError().text();
    }
    return std::nullopt;
  }
  if (!query.next())
  {
    return std::nullopt;
  }
  CacheValidationRunRecord run;
  run.id = query.value(0).toLongLong();
  run.configurationDigest = query.value(1).toByteArray();
  run.targetGeneration = query.value(2).toLongLong();
  run.mode = static_cast<CacheValidationRunMode>(query.value(3).toInt());
  run.ordering = static_cast<CacheValidationRunOrdering>(query.value(4).toInt());
  run.state = static_cast<CacheValidationRunState>(query.value(5).toInt());
  run.createdMs = query.value(6).toLongLong();
  run.startedMs = query.value(7).toLongLong();
  run.updatedMs = query.value(8).toLongLong();
  run.finishedMs = query.value(9).toLongLong();
  run.checkedCount = query.value(10).toLongLong();
  run.remainingCount = query.value(11).toLongLong();
  run.removedCount = query.value(12).toLongLong();
  run.changedCount = query.value(13).toLongLong();
  run.unresolvedCount = query.value(14).toLongLong();
  run.currentScopePathKey = query.value(15).toByteArray();
  run.lastError = query.value(16).toString();
  return run;
}

QVector<DatabaseManager::CacheValidationRunScopeRecord>
  DatabaseManager::loadCacheValidationRunScopesFromDatabase(
    const QSqlDatabase& db, const qint64 runId, QString* errorMessage)
{
  QVector<CacheValidationRunScopeRecord> scopes;
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  if (!db.isOpen() || runId <= 0)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = !db.isOpen() ? QStringLiteral("SQLite database is not open.")
                                   : QStringLiteral("Invalid cache validation run id.");
    }
    return scopes;
  }
  QSqlQuery query(db);
  if (!query.prepare(QStringLiteral(
        "SELECT run_id,scope_path_key,scope_locator,root_volume_serial,root_file_id,"
        "ordering_lane,timestamp_lane,cursor_path_key,cursor_rowid,"
        "cursor_last_attempt_ms,cursor_last_successful_ms,cursor_first_indexed_ms,state,"
        "checked_count,remaining_count,removed_count,changed_count,unresolved_count,"
        "last_attempt_ms,completed_ms,last_error "
        "FROM cache_validation_run_scopes WHERE run_id=? ORDER BY scope_path_key")))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = query.lastError().text();
    }
    return scopes;
  }
  query.bindValue(0, runId);
  if (!query.exec())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = query.lastError().text();
    }
    return scopes;
  }
  while (query.next())
  {
    CacheValidationRunScopeRecord scope;
    scope.runId = query.value(0).toLongLong();
    scope.scopePathKey = query.value(1).toByteArray();
    scope.scopeLocator = query.value(2).toString();
    scope.rootVolumeSerial = dedup::unsignedIdentityValueFromSqlInteger(query.value(3).toLongLong());
    scope.rootFileId = query.value(4).toByteArray();
    scope.orderingLane = static_cast<CacheValidationOrderingLane>(query.value(5).toInt());
    scope.timestampLane = static_cast<CacheValidationTimestampLane>(query.value(6).toInt());
    scope.cursorPathKey = query.value(7).toByteArray();
    scope.cursorRowId = query.value(8).toLongLong();
    scope.cursorLastAttemptMs = query.value(9).toLongLong();
    scope.cursorLastSuccessfulMs = query.value(10).toLongLong();
    scope.cursorFirstIndexedMs = query.value(11).toLongLong();
    scope.state = static_cast<CacheValidationRunState>(query.value(12).toInt());
    scope.checkedCount = query.value(13).toLongLong();
    scope.remainingCount = query.value(14).toLongLong();
    scope.removedCount = query.value(15).toLongLong();
    scope.changedCount = query.value(16).toLongLong();
    scope.unresolvedCount = query.value(17).toLongLong();
    scope.lastAttemptMs = query.value(18).toLongLong();
    scope.completedMs = query.value(19).toLongLong();
    scope.lastError = query.value(20).toString();
    scopes.push_back(std::move(scope));
  }
  if (query.lastError().isValid() && errorMessage != nullptr)
  {
    *errorMessage = query.lastError().text();
  }
  return scopes;
}

bool DatabaseManager::markAbandonedCacheValidationRunsInterrupted(
  QSqlDatabase& db, QString* errorMessage)
{
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  if (!db.isOpen())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("SQLite database is not open.");
    }
    return false;
  }
  QSqlQuery query(db);
  if (!query.exec(QStringLiteral(
        "UPDATE cache_validation_runs SET state=6,updated_ms=CAST(strftime('%s','now') AS INTEGER)"
        "*1000,last_error=CASE WHEN last_error='' THEN "
        "'The previous manual cache verification ended before its next safe boundary.' "
        "ELSE last_error END WHERE state IN (1,2,3,5)")))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = query.lastError().text();
    }
    return false;
  }
  return true;
}

DatabaseManager::CacheValidationPageResult DatabaseManager::loadCacheValidationPageFromDatabase(
  const QSqlDatabase& db,
  const CacheValidationPageRequest& request,
  const std::atomic_bool* cancelToken)
{
  CacheValidationPageResult result;
  if (!db.isOpen())
  {
    result.errorMessage = QStringLiteral("SQLite database is not open.");
    return result;
  }
  if (cancelToken != nullptr && cancelToken->load(std::memory_order_acquire))
  {
    result.cancelled = true;
    return result;
  }
  const int limit = qBound(1, request.maxRows, 4096);
  std::optional<dedup::DirectoryPrefixRange> scopeRange;
  if (!request.scopePathKeyPrefix.isEmpty())
  {
    scopeRange = resolveDirectoryPrefixRange(request.scopePathKeyPrefix);
  }
  const bool unverifiedLane = request.timestampLane
                              == CacheValidationTimestampLane::NeverSuccessfullyVerified;
  QString cleanupIndexName;
  if (request.lane == CacheValidationOrderingLane::Untracked)
  {
    cleanupIndexName = dedup::activePublicationIndexName(
      db, QStringLiteral("idx_files_dir_leaf_unique"), &result.errorMessage);
  }
  else
  {
    cleanupIndexName = dedup::activePublicationIndexName(
      db,
      unverifiedLane ? QStringLiteral("idx_files_validation_unverified")
                     : QStringLiteral("idx_files_validation_verified"),
      &result.errorMessage);
  }
  if (cleanupIndexName.isEmpty())
  {
    return result;
  }

  const auto appendUntrackedCommonWhere = [&](QString& sql) {
    sql += QStringLiteral(
      "files.dir_id>0 AND files.leaf_name IS NOT NULL AND files.leaf_name<>'' "
      "AND dir.dir_path IS NOT NULL AND dir.dir_path<>'' "
      "AND dir.dir_key IS NOT NULL AND length(dir.dir_key)>0");
    sql += QStringLiteral(" AND ") + intrinsicProtectedPathSqlClause(filePathSqlExpr());
    if (request.untrackedOnly)
    {
      if (request.volumeSerial != 0)
      {
        sql += request.runId > 0
                 ? QStringLiteral(
                     " AND (files.volume_serial=0 OR files.volume_serial<>?) "
                     "AND files.last_manual_run_id<>?")
                 : QStringLiteral(" AND (files.volume_serial=0 OR files.volume_serial<>?)");
      }
      else
      {
        sql += request.runId > 0
                 ? QStringLiteral(" AND files.volume_serial=0 AND files.last_manual_run_id<>?")
                 : QStringLiteral(" AND files.volume_serial=0");
      }
    }
    else if (request.runId > 0)
    {
      sql += QStringLiteral(" AND files.last_manual_run_id <> ?");
    }
    if (request.targetGeneration > 0)
    {
      sql += QStringLiteral(" AND run.id<=?");
    }
  };
  const auto appendSpecificScopeExclusion = [&](QString& sql) {
    if (!request.scopePathKeyPrefix.isEmpty() && request.runId > 0)
    {
      sql += QStringLiteral(
        " AND NOT EXISTS (SELECT 1 FROM cache_validation_run_scopes AS specific "
        "WHERE specific.run_id=? AND length(specific.scope_path_key)>length(?) "
        "AND substr(dir.dir_key,1,length(specific.scope_path_key))="
        "specific.scope_path_key AND (substr(specific.scope_path_key,-2,2)=X'2F00' "
        "OR substr(dir.dir_key,length(specific.scope_path_key)+1,2)=X'2F00'))");
    }
  };
  const auto bindUntrackedCommonValues = [&](QSqlQuery& query, int& bind) {
    if (request.untrackedOnly && request.volumeSerial != 0)
    {
      query.bindValue(bind++, QVariant::fromValue<qlonglong>(
                                static_cast<qlonglong>(request.volumeSerial)));
    }
    if (request.runId > 0)
    {
      query.bindValue(bind++, request.runId);
    }
    if (request.targetGeneration > 0)
    {
      query.bindValue(bind++, request.targetGeneration);
    }
  };
  const auto consumePageQuery = [&](QSqlQuery& query, const bool includeValidationTimestamps) -> bool {
    while (query.next())
    {
      if (cancelToken != nullptr && cancelToken->load(std::memory_order_acquire))
      {
        result.cancelled = true;
        break;
      }
      if (result.rows.size() >= limit)
      {
        result.moreRemaining = true;
        break;
      }
      CacheValidationRow row;
      row.rowId = query.value(0).toLongLong();
      row.fileId = row.rowId;
      row.path = query.value(1).toString();
      row.pathKey = dedup::composeBinaryPathKey(query.value(2).toByteArray(), query.value(3).toString());
      row.sizeBytes = query.value(4).toLongLong();
      row.volumeSerial = dedup::unsignedIdentityValueFromSqlInteger(query.value(5).toLongLong());
      row.physicalFileId = query.value(6).toByteArray();
      row.changeTime100ns = query.value(7).toLongLong();
      row.linkCount = query.value(8).toULongLong();
      row.reparseTag = query.value(9).toUInt();
      row.createdMs = query.value(10).toLongLong();
      row.modifiedMs = query.value(11).toLongLong();
      row.accessedMs = query.value(12).toLongLong();
      row.attributes = query.value(13).toUInt();
      row.mediaType = query.value(14).toInt();
      if (includeValidationTimestamps)
      {
        row.lastAttemptMs = query.value(15).toLongLong();
        row.lastSuccessfulMs = query.value(16).toLongLong();
        row.firstIndexedMs = query.value(17).toLongLong();
      }
      row.lastSeenRun = query.value(includeValidationTimestamps ? 18 : 15).toLongLong();
      result.lastPathKey = row.pathKey;
      result.lastRowId = row.rowId;
      result.lastAttemptMs = row.lastAttemptMs;
      result.lastSuccessfulMs = row.lastSuccessfulMs;
      result.lastFirstIndexedMs = row.firstIndexedMs;
      result.rows.push_back(std::move(row));
    }
    if (query.lastError().isValid())
    {
      result.errorMessage = query.lastError().text();
      return false;
    }
    query.finish();
    return true;
  };

  if (request.lane == CacheValidationOrderingLane::Timestamped)
  {
    QString sql = QStringLiteral(
      "SELECT files.file_id,dir.dir_path || files.leaf_name,dir.dir_key,files.leaf_name,"
      "files.size_bytes,files.volume_serial,files.physical_file_id,files.change_time_100ns,"
      "files.link_count,files.reparse_tag,files.created_ms,files.modified_ms,files.accessed_ms,"
      "files.attributes,files.media_type,files.last_attempt_ms,files.last_successful_ms,"
      "files.first_indexed_ms,files.last_seen_run "
      "FROM files AS files INDEXED BY %1 "
      "JOIN file_directories AS dir ON dir.dir_id=files.dir_id "
      "JOIN scan_runs AS run ON run.id=files.last_seen_run AND run.finished_ms>0 "
      "WHERE files.dir_id>0 AND files.leaf_name IS NOT NULL AND files.leaf_name<>'' "
      "AND dir.dir_path IS NOT NULL AND dir.dir_path<>'' "
      "AND dir.dir_key IS NOT NULL AND length(dir.dir_key)>0 "
      "AND files.last_successful_ms %2 0")
                    .arg(cleanupIndexName,
                         unverifiedLane ? QStringLiteral("=") : QStringLiteral(">"));
    sql += QStringLiteral(" AND ") + intrinsicProtectedPathSqlClause(filePathSqlExpr());
    if (request.volumeSerial != 0)
    {
      sql += QStringLiteral(" AND files.volume_serial<>0 AND files.volume_serial=?");
    }
    else
    {
      sql += QStringLiteral(" AND files.volume_serial<>0");
    }
    if (request.runId > 0)
    {
      sql += QStringLiteral(" AND files.last_manual_run_id <> ?");
    }
    if (request.targetGeneration > 0)
    {
      sql += QStringLiteral(" AND run.id<=?");
    }
    if (scopeRange.has_value())
    {
      sql += QStringLiteral(" AND dir.dir_key>=? AND dir.dir_key<?");
      appendSpecificScopeExclusion(sql);
    }
    if (request.cursorRowId > 0)
    {
      if (unverifiedLane)
      {
        sql += QStringLiteral(
          " AND (files.last_attempt_ms>? OR (files.last_attempt_ms=? AND "
          "(files.first_indexed_ms>? OR (files.first_indexed_ms=? AND files.file_id>?))))");
      }
      else
      {
        sql += QStringLiteral(
          " AND (files.last_successful_ms>? OR (files.last_successful_ms=? AND "
          "(files.first_indexed_ms>? OR (files.first_indexed_ms=? AND files.file_id>?))))");
      }
    }
    sql += unverifiedLane
             ? QStringLiteral(
                 " ORDER BY files.last_attempt_ms,files.first_indexed_ms,files.file_id LIMIT ?")
             : QStringLiteral(
                 " ORDER BY files.last_successful_ms,files.first_indexed_ms,files.file_id LIMIT ?");
    QSqlQuery query(db);
    query.setForwardOnly(true);
    if (!query.prepare(sql))
    {
      result.errorMessage = query.lastError().text();
      return result;
    }
    int bind = 0;
    if (request.volumeSerial != 0)
    {
      query.bindValue(bind++, QVariant::fromValue<qlonglong>(static_cast<qlonglong>(request.volumeSerial)));
    }
    if (request.runId > 0)
    {
      query.bindValue(bind++, request.runId);
    }
    if (request.targetGeneration > 0)
    {
      query.bindValue(bind++, request.targetGeneration);
    }
    if (scopeRange.has_value())
    {
      query.bindValue(bind++, scopeRange->prefix);
      query.bindValue(bind++, scopeRange->upper);
      if (request.runId > 0)
      {
        query.bindValue(bind++, request.runId);
        query.bindValue(bind++, request.scopePathKeyPrefix);
      }
    }
    if (request.cursorRowId > 0)
    {
      if (unverifiedLane)
      {
        query.bindValue(bind++, request.cursorLastAttemptMs);
        query.bindValue(bind++, request.cursorLastAttemptMs);
      }
      else
      {
        query.bindValue(bind++, request.cursorLastSuccessfulMs);
        query.bindValue(bind++, request.cursorLastSuccessfulMs);
      }
      query.bindValue(bind++, request.cursorFirstIndexedMs);
      query.bindValue(bind++, request.cursorFirstIndexedMs);
      query.bindValue(bind++, request.cursorRowId);
    }
    query.bindValue(bind, limit + 1);
    if (!query.exec())
    {
      result.errorMessage = query.lastError().text();
      return result;
    }
    static_cast<void>(consumePageQuery(query, true));
    return result;
  }

  const QString untrackedSelectPrefix = QStringLiteral(
    "SELECT files.file_id,dir.dir_path || files.leaf_name,dir.dir_key,files.leaf_name,"
    "files.size_bytes,files.volume_serial,files.physical_file_id,files.change_time_100ns,"
    "files.link_count,files.reparse_tag,files.created_ms,files.modified_ms,files.accessed_ms,"
    "files.attributes,files.media_type,files.last_seen_run "
    "FROM file_directories AS dir INDEXED BY idx_file_directories_dir_key "
    "JOIN files AS files INDEXED BY %1 ON files.dir_id=dir.dir_id "
    "JOIN scan_runs AS run ON run.id=files.last_seen_run AND run.finished_ms>0 "
    "WHERE ")
                                          .arg(cleanupIndexName);
  const std::optional<dedup::SplitBinaryPathKey> cursorSplit =
    request.cursorPathKey.isEmpty() ? std::nullopt : dedup::splitBinaryPathKey(request.cursorPathKey);
  if (
    cursorSplit.has_value()
    && (!scopeRange.has_value()
        || (cursorSplit->dirKey >= scopeRange->prefix && cursorSplit->dirKey < scopeRange->upper)))
  {
    QString sameDirSql = untrackedSelectPrefix;
    appendUntrackedCommonWhere(sameDirSql);
    sameDirSql += QStringLiteral(" AND dir.dir_key=?");
    appendSpecificScopeExclusion(sameDirSql);
    sameDirSql += QStringLiteral(" AND files.leaf_name>? ORDER BY files.leaf_name ASC LIMIT ?");
    QSqlQuery sameDirQuery(db);
    sameDirQuery.setForwardOnly(true);
    if (!sameDirQuery.prepare(sameDirSql))
    {
      result.errorMessage = sameDirQuery.lastError().text();
      return result;
    }
    int bind = 0;
    bindUntrackedCommonValues(sameDirQuery, bind);
    sameDirQuery.bindValue(bind++, cursorSplit->dirKey);
    if (!request.scopePathKeyPrefix.isEmpty() && request.runId > 0)
    {
      sameDirQuery.bindValue(bind++, request.runId);
      sameDirQuery.bindValue(bind++, request.scopePathKeyPrefix);
    }
    sameDirQuery.bindValue(bind++, cursorSplit->leafName);
    sameDirQuery.bindValue(bind, (limit + 1) - static_cast<int>(result.rows.size()));
    if (!sameDirQuery.exec())
    {
      result.errorMessage = sameDirQuery.lastError().text();
      return result;
    }
    if (!consumePageQuery(sameDirQuery, false) || result.cancelled || result.moreRemaining)
    {
      return result;
    }
  }

  const bool hasDirLower = cursorSplit.has_value() || !request.cursorPathKey.isEmpty();
  const QByteArray afterDirKey = cursorSplit.has_value() ? cursorSplit->dirKey : request.cursorPathKey;
  QString nextDirSql = untrackedSelectPrefix;
  appendUntrackedCommonWhere(nextDirSql);
  if (scopeRange.has_value())
  {
    nextDirSql += hasDirLower ? QStringLiteral(" AND dir.dir_key>? AND dir.dir_key<?")
                              : QStringLiteral(" AND dir.dir_key>=? AND dir.dir_key<?");
  }
  else if (hasDirLower)
  {
    nextDirSql += QStringLiteral(" AND dir.dir_key>?");
  }
  appendSpecificScopeExclusion(nextDirSql);
  nextDirSql += QStringLiteral(" ORDER BY dir.dir_key ASC,files.leaf_name ASC LIMIT ?");
  QSqlQuery nextDirQuery(db);
  nextDirQuery.setForwardOnly(true);
  if (!nextDirQuery.prepare(nextDirSql))
  {
    result.errorMessage = nextDirQuery.lastError().text();
    return result;
  }
  int bind = 0;
  bindUntrackedCommonValues(nextDirQuery, bind);
  if (scopeRange.has_value())
  {
    const QByteArray& lowerBound =
      hasDirLower && afterDirKey > scopeRange->prefix ? afterDirKey : scopeRange->prefix;
    if (!hasDirLower || lowerBound < scopeRange->upper)
    {
      nextDirQuery.bindValue(bind++, lowerBound);
      nextDirQuery.bindValue(bind++, scopeRange->upper);
    }
    else
    {
      nextDirQuery.bindValue(bind++, scopeRange->upper);
      nextDirQuery.bindValue(bind++, scopeRange->upper);
    }
  }
  else if (hasDirLower)
  {
    nextDirQuery.bindValue(bind++, afterDirKey);
  }
  if (!request.scopePathKeyPrefix.isEmpty() && request.runId > 0)
  {
    nextDirQuery.bindValue(bind++, request.runId);
    nextDirQuery.bindValue(bind++, request.scopePathKeyPrefix);
  }
  nextDirQuery.bindValue(bind, (limit + 1) - static_cast<int>(result.rows.size()));
  if (!nextDirQuery.exec())
  {
    result.errorMessage = nextDirQuery.lastError().text();
    return result;
  }
  static_cast<void>(consumePageQuery(nextDirQuery, false));
  return result;
}

DatabaseManager::CacheValidationCountResult
  DatabaseManager::countCacheValidationEligibleRowsFromDatabase(
    const QSqlDatabase& db,
    const CacheValidationCountRequest& request,
    const std::atomic_bool* cancelToken)
{
  CacheValidationCountResult result;
  if (!db.isOpen())
  {
    result.errorMessage = QStringLiteral("SQLite database is not open.");
    return result;
  }
  if (cancelToken != nullptr && cancelToken->load(std::memory_order_acquire))
  {
    result.cancelled = true;
    return result;
  }
  std::optional<dedup::DirectoryPrefixRange> scopeRange;
  if (!request.scopePathKeyPrefix.isEmpty())
  {
    scopeRange = resolveDirectoryPrefixRange(request.scopePathKeyPrefix);
  }
  QVector<dedup::DirectoryPrefixRange> excludedScopeRanges;
  excludedScopeRanges.reserve(request.excludedScopePathKeyPrefixes.size());
  for (const QByteArray& excludedPrefix : request.excludedScopePathKeyPrefixes)
  {
    if (!excludedPrefix.isEmpty())
    {
      excludedScopeRanges.push_back(resolveDirectoryPrefixRange(excludedPrefix));
    }
  }
  const bool unverifiedLane =
    request.timestampLane == CacheValidationTimestampLane::NeverSuccessfullyVerified;
  const QString countIndexName = dedup::activePublicationIndexName(
    db,
    request.lane == CacheValidationOrderingLane::Untracked
      ? QStringLiteral("idx_files_dir_leaf_unique")
      : (unverifiedLane ? QStringLiteral("idx_files_validation_unverified")
                        : QStringLiteral("idx_files_validation_verified")),
    &result.errorMessage);
  if (countIndexName.isEmpty())
  {
    return result;
  }

  QString sql;
  if (request.lane == CacheValidationOrderingLane::Untracked)
  {
    sql = QStringLiteral(
      "SELECT COUNT(*) FROM file_directories AS dir INDEXED BY idx_file_directories_dir_key "
      "JOIN files INDEXED BY %1 ON files.dir_id=dir.dir_id "
      "JOIN scan_runs AS run ON run.id=files.last_seen_run AND run.finished_ms>0 "
      "WHERE files.dir_id>0 AND files.leaf_name IS NOT NULL AND files.leaf_name<>'' "
      "AND dir.dir_path IS NOT NULL AND dir.dir_path<>'' "
      "AND dir.dir_key IS NOT NULL AND length(dir.dir_key)>0")
            .arg(countIndexName);
    sql += QStringLiteral(" AND ") + intrinsicProtectedPathSqlClause(filePathSqlExpr());
    if (request.untrackedOnly)
    {
      if (request.volumeSerial != 0)
      {
        sql += request.runId > 0
                 ? QStringLiteral(
                     " AND (files.volume_serial=0 OR files.volume_serial<>?) "
                     "AND files.last_manual_run_id<>?")
                 : QStringLiteral(" AND (files.volume_serial=0 OR files.volume_serial<>?)");
      }
      else
      {
        sql += request.runId > 0
                 ? QStringLiteral(" AND files.volume_serial=0 AND files.last_manual_run_id<>?")
                 : QStringLiteral(" AND files.volume_serial=0");
      }
    }
    else if (request.runId > 0)
    {
      // A resumed canonical run may revisit the same path-key range.  Rows
      // already stamped by this run must not be counted a second time.
      sql += QStringLiteral(" AND files.last_manual_run_id <> ?");
    }
  }
  else
  {
    sql = QStringLiteral(
      "SELECT COUNT(*) FROM files INDEXED BY %1 "
      "JOIN file_directories AS dir ON dir.dir_id=files.dir_id "
      "JOIN scan_runs AS run ON run.id=files.last_seen_run AND run.finished_ms>0 "
      "WHERE files.dir_id>0 AND files.leaf_name IS NOT NULL AND files.leaf_name<>'' "
      "AND dir.dir_path IS NOT NULL AND dir.dir_path<>'' "
      "AND dir.dir_key IS NOT NULL AND length(dir.dir_key)>0 "
      "AND files.last_successful_ms %2 0")
            .arg(countIndexName, unverifiedLane ? QStringLiteral("=") : QStringLiteral(">"));
    sql += QStringLiteral(" AND ") + intrinsicProtectedPathSqlClause(filePathSqlExpr());
    if (request.volumeSerial != 0)
    {
      sql += QStringLiteral(" AND files.volume_serial<>0 AND files.volume_serial=?");
    }
    else
    {
      sql += QStringLiteral(" AND files.volume_serial<>0");
    }
    if (request.runId > 0)
    {
      sql += QStringLiteral(" AND files.last_manual_run_id <> ?");
    }
  }
  if (request.targetGeneration > 0)
  {
    sql += QStringLiteral(" AND run.id<=?");
  }
  if (scopeRange.has_value())
  {
    sql += QStringLiteral(" AND dir.dir_key>=? AND dir.dir_key<?");
    if (request.runId > 0)
    {
      sql += QStringLiteral(
        " AND NOT EXISTS (SELECT 1 FROM cache_validation_run_scopes AS specific "
        "WHERE specific.run_id=? AND length(specific.scope_path_key)>length(?) "
        "AND substr(dir.dir_key,1,length(specific.scope_path_key))="
        "specific.scope_path_key AND (substr(specific.scope_path_key,-2,2)=X'2F00' "
        "OR substr(dir.dir_key,length(specific.scope_path_key)+1,2)=X'2F00'))");
    }
  }
  for (qsizetype index = 0; index < excludedScopeRanges.size(); ++index)
  {
    sql += QStringLiteral(" AND NOT (dir.dir_key>=? AND dir.dir_key<?)");
  }
  QSqlQuery query(db);
  if (!query.prepare(sql))
  {
    result.errorMessage = query.lastError().text();
    return result;
  }
  int bind = 0;
  if (request.lane == CacheValidationOrderingLane::Timestamped && request.volumeSerial != 0)
  {
    query.bindValue(bind++, QVariant::fromValue<qlonglong>(static_cast<qlonglong>(request.volumeSerial)));
  }
  if (request.lane == CacheValidationOrderingLane::Untracked
      && request.untrackedOnly && request.volumeSerial != 0)
  {
    query.bindValue(bind++, QVariant::fromValue<qlonglong>(
                              static_cast<qlonglong>(request.volumeSerial)));
  }
  if (request.runId > 0)
  {
    query.bindValue(bind++, request.runId);
  }
  if (request.targetGeneration > 0)
  {
    query.bindValue(bind++, request.targetGeneration);
  }
  if (scopeRange.has_value())
  {
    query.bindValue(bind++, scopeRange->prefix);
    query.bindValue(bind++, scopeRange->upper);
    if (request.runId > 0)
    {
      query.bindValue(bind++, request.runId);
      query.bindValue(bind++, request.scopePathKeyPrefix);
    }
  }
  for (const auto& range : std::as_const(excludedScopeRanges))
  {
    query.bindValue(bind++, range.prefix);
    query.bindValue(bind++, range.upper);
  }
  if (!query.exec() || !query.next())
  {
    result.errorMessage = query.lastError().isValid() ? query.lastError().text()
                                                       : QStringLiteral("Failed to count cache rows.");
    return result;
  }
  result.count = query.value(0).toLongLong();
  result.complete = true;
  return result;
}

DatabaseManager::CacheCleanupResult DatabaseManager::cleanupStaleCacheRowsFromDatabase(
  QSqlDatabase& db,
  const std::atomic_bool* cancelToken,
  const std::function<dedup::LocalFileState(const QString&)>& pathStateForPath,
  const std::function<void(int, int)>& progressCallback)
{
  return cleanupStaleCacheRowsFromDatabase(
    db, cancelToken, pathStateForPath, progressCallback, CacheCleanupOptions{});
}

DatabaseManager::CacheCleanupResult DatabaseManager::cleanupStaleCacheRowsFromDatabase(
  QSqlDatabase& db,
  const std::atomic_bool* cancelToken,
  const std::function<dedup::LocalFileState(const QString&)>& pathStateForPath,
  const std::function<void(int, int)>& progressCallback,
  const DatabaseManager::CacheCleanupOptions& options)
{
  DatabaseManager::CacheCleanupResult result;
  auto isCancelled = [&]() -> bool { return cancelToken != nullptr && cancelToken->load(); };
  auto postProgressUpdate = [&]() {
    if (progressCallback)
    {
      progressCallback(result.checkedPaths, result.removedPaths);
    }
  };

  auto resolvePathState = [&](const QString& path) -> dedup::LocalFileState {
    if (pathStateForPath)
    {
      return pathStateForPath(path);
    }
    return dedup::localFileStateForCacheProbe(path);
  };

  constexpr int kBatchSize = 64;
  constexpr int kInvalidDeleteChunkSize = 32;
  constexpr qsizetype kDeleteChunkSize = 64;
  constexpr int kProgressReportIntervalPaths = 256;
  const int maxCheckedPaths = options.maxCheckedPaths > 0 ? options.maxCheckedPaths : -1;
  QElapsedTimer elapsedTimer;
  if (options.maxElapsedMs > 0)
  {
    elapsedTimer.start();
  }
  auto budgetExceeded = [&]() {
    if (maxCheckedPaths > 0 && result.checkedPaths >= maxCheckedPaths)
    {
      return true;
    }
    return options.maxElapsedMs > 0 && elapsedTimer.isValid()
           && elapsedTimer.elapsed() >= options.maxElapsedMs;
  };

  if (!db.isOpen())
  {
    result.errorMessage = QStringLiteral("SQLite database is not open.");
    return result;
  }

  if (isCancelled())
  {
    result.cancelled = true;
    return result;
  }

  if (options.deleteInvalidRows)
  {
    QSqlQuery invalidRowsDeleteQuery(db);
    if (!invalidRowsDeleteQuery.prepare(
          QStringLiteral("DELETE FROM files WHERE rowid IN (SELECT rowid FROM files WHERE ")
          + invalidCacheRowWhereClause() + QStringLiteral(" LIMIT ?)")))
    {
      result.errorMessage = invalidRowsDeleteQuery.lastError().text();
      return result;
    }
    while (!isCancelled())
    {
      invalidRowsDeleteQuery.bindValue(0, kInvalidDeleteChunkSize);
      if (!invalidRowsDeleteQuery.exec())
      {
        result.errorMessage = invalidRowsDeleteQuery.lastError().text();
        return result;
      }
      const int removedRows = qMax(0, invalidRowsDeleteQuery.numRowsAffected());
      invalidRowsDeleteQuery.finish();
      if (removedRows <= 0)
      {
        break;
      }
      result.removedPaths += removedRows;
      postProgressUpdate();
      if (removedRows < kInvalidDeleteChunkSize)
      {
        break;
      }
    }
  }
  if (isCancelled())
  {
    result.cancelled = true;
    return result;
  }

  // Use the persisted locator string as the cleanup cursor and walk
  // file_directories + files via their canonical composite index order so
  // bounded maintenance slices never sort the entire table.
  const QString activeDirLeafIndex = dedup::activePublicationIndexName(
    db, QStringLiteral("idx_files_dir_leaf_unique"), &result.errorMessage);
  if (activeDirLeafIndex.isEmpty())
  {
    return result;
  }
  QString lastPathKey = options.resumeAfterPathKey;
  int nextProgressReportAt = kProgressReportIntervalPaths;
  int lastReportedRemovedPaths = result.removedPaths;
  while (!isCancelled())
  {
    struct BatchEntry final
    {
      QString path;
      qint64 dirId = 0;
      QString leafName;
    };
    QVector<BatchEntry> batchEntries;
    batchEntries.reserve(kBatchSize);
    const std::optional<dedup::SplitCanonicalFilePath> cursorSplit =
      lastPathKey.isEmpty() ? std::nullopt : dedup::splitCanonicalFilePath(QStringView(lastPathKey));
    const QString selectPrefix = QStringLiteral(
      "SELECT dir.dir_path || files.leaf_name, files.dir_id, files.leaf_name "
      "FROM file_directories AS dir INDEXED BY idx_file_directories_dir_key "
      "JOIN files INDEXED BY %1 ON files.dir_id = dir.dir_id "
      "WHERE %2")
                                   .arg(activeDirLeafIndex, cleanupVisibleCacheRowWhereClause());
    const auto consumeEntries = [&](QSqlQuery& query) {
      while (query.next())
      {
        const QString path = query.value(0).toString();
        const qint64 dirId = query.value(1).toLongLong();
        const QString leafName = query.value(2).toString();
        if (!path.isEmpty() && dirId > 0 && !leafName.isEmpty())
        {
          batchEntries.push_back(BatchEntry{path, dirId, leafName});
        }
      }
      query.finish();
    };

    if (cursorSplit.has_value())
    {
      QSqlQuery sameDirQuery(db);
      if (!sameDirQuery.prepare(
            selectPrefix
            + QStringLiteral(" AND dir.dir_key = ? AND files.leaf_name > ? "
                             "ORDER BY files.leaf_name ASC LIMIT ?")))
      {
        result.errorMessage = sameDirQuery.lastError().text();
        break;
      }
      sameDirQuery.bindValue(0, cursorSplit->dirKey);
      sameDirQuery.bindValue(1, cursorSplit->leafName);
      sameDirQuery.bindValue(2, kBatchSize);
      if (!sameDirQuery.exec())
      {
        result.errorMessage = sameDirQuery.lastError().text();
        break;
      }
      consumeEntries(sameDirQuery);
    }

    if (batchEntries.size() < kBatchSize)
    {
      const int remaining = kBatchSize - static_cast<int>(batchEntries.size());
      QSqlQuery nextDirQuery(db);
      QString sql = selectPrefix;
      if (cursorSplit.has_value())
      {
        sql += QStringLiteral(" AND dir.dir_key > ?");
      }
      else if (!lastPathKey.isEmpty())
      {
        sql += QStringLiteral(" AND (dir.dir_path || files.leaf_name) > ?");
      }
      sql += QStringLiteral(" ORDER BY dir.dir_key ASC, files.leaf_name ASC LIMIT ?");
      if (!nextDirQuery.prepare(sql))
      {
        result.errorMessage = nextDirQuery.lastError().text();
        break;
      }
      int bind = 0;
      if (cursorSplit.has_value())
      {
        nextDirQuery.bindValue(bind++, cursorSplit->dirKey);
      }
      else if (!lastPathKey.isEmpty())
      {
        nextDirQuery.bindValue(bind++, lastPathKey);
      }
      nextDirQuery.bindValue(bind, remaining);
      if (!nextDirQuery.exec())
      {
        result.errorMessage = nextDirQuery.lastError().text();
        break;
      }
      consumeEntries(nextDirQuery);
    }

    if (isCancelled())
    {
      result.cancelled = true;
      break;
    }

    if (batchEntries.isEmpty())
    {
      break;
    }

    QStringList missingLocators;
    QVector<BatchEntry> missingEntries;
    missingLocators.reserve(batchEntries.size());
    missingEntries.reserve(batchEntries.size());
    bool sliceBudgetExceeded = false;
    qsizetype checkedInBatch = 0;
    for (qsizetype index = 0; index < batchEntries.size(); ++index)
    {
      if (isCancelled())
      {
        result.cancelled = true;
        break;
      }

      result.checkedPaths += 1;
      checkedInBatch += 1;
      lastPathKey = batchEntries.at(index).path;
      if (resolvePathState(batchEntries.at(index).path) == dedup::LocalFileState::MissingOrNotRegularFile)
      {
        missingLocators.push_back(batchEntries.at(index).path);
        missingEntries.push_back(batchEntries.at(index));
      }
      if (budgetExceeded())
      {
        sliceBudgetExceeded = true;
        break;
      }
    }

    if (isCancelled())
    {
      result.cancelled = true;
      break;
    }

    if (!missingLocators.isEmpty())
    {
      result.stalePathKeys.append(missingLocators);
    }

    if (!missingEntries.isEmpty() && options.deleteMissingRows)
    {
      for (qsizetype offset = 0; offset < missingEntries.size(); offset += kDeleteChunkSize)
      {
        if (isCancelled())
        {
          result.cancelled = true;
          break;
        }

        const qsizetype chunkEnd = qMin(offset + kDeleteChunkSize, missingEntries.size());
        if (!db.transaction())
        {
          result.errorMessage = db.lastError().text();
          break;
        }

        QSqlQuery deleteQuery(db);
        if (!deleteQuery.prepare(
              QStringLiteral("DELETE FROM files WHERE dir_id = ? AND leaf_name = ?")))
        {
          result.errorMessage = deleteQuery.lastError().text();
          db.rollback();
          break;
        }

        bool execFailed = false;
        int chunkRemoved = 0;
        for (qsizetype index = offset; index < chunkEnd; ++index)
        {
          if (isCancelled())
          {
            result.cancelled = true;
            break;
          }
          deleteQuery.bindValue(0, missingEntries.at(index).dirId);
          deleteQuery.bindValue(1, missingEntries.at(index).leafName);
          if (!deleteQuery.exec())
          {
            execFailed = true;
            result.errorMessage = deleteQuery.lastError().text();
            break;
          }
          chunkRemoved += qMax(0, deleteQuery.numRowsAffected());
          deleteQuery.finish();
        }

        if (isCancelled() || execFailed)
        {
          db.rollback();
          break;
        }
        result.removedPaths += chunkRemoved;
        if (!db.commit())
        {
          result.errorMessage = db.lastError().text();
          db.rollback();
          break;
        }
      }

      if (result.cancelled || !result.errorMessage.isEmpty())
      {
        break;
      }
    }

    if (
      result.checkedPaths >= nextProgressReportAt
      || result.removedPaths != lastReportedRemovedPaths)
    {
      postProgressUpdate();
      while (result.checkedPaths >= nextProgressReportAt)
      {
        nextProgressReportAt += kProgressReportIntervalPaths;
      }
      lastReportedRemovedPaths = result.removedPaths;
    }

    if (sliceBudgetExceeded)
    {
      result.moreRemaining =
        !lastPathKey.isEmpty()
        && (checkedInBatch < batchEntries.size() || batchEntries.size() == kBatchSize);
      result.resumeAfterPathKey = result.moreRemaining ? lastPathKey : QString();
      break;
    }
  }

  if (isCancelled())
  {
    result.cancelled = true;
  }

  return result;
}

int DatabaseManager::deleteInvalidCacheRowsFromDatabase(
  QSqlDatabase& db, const int maxRows, QString* errorMessage, const std::atomic_bool* cancelToken)
{
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  if (maxRows <= 0 || (cancelToken != nullptr && cancelToken->load(std::memory_order_acquire)))
  {
    return 0;
  }

  // SQLite cannot prove that an OR-connected query predicate implies the
  // identical OR-connected predicate of a partial index.  Forcing the index
  // for the combined predicate consequently fails at prepare time with
  // "no query solution".  Probe each partial-index term independently: every
  // statement is provably eligible for idx_files_invalid_cache_rows, rows
  // deleted by an earlier term cannot be counted again, and the total mutation
  // remains bounded by maxRows without falling back to a full files scan.
  QString invalidRowsIndexName = dedup::activePublicationIndexName(
    db, QStringLiteral("idx_files_invalid_cache_rows"), errorMessage);
  if (invalidRowsIndexName.isEmpty())
  {
    return 0;
  }
  int deletedRows = 0;
  for (const QString& predicate : invalidCacheRowIndexedProbeTerms())
  {
    if (deletedRows >= maxRows
        || (cancelToken != nullptr && cancelToken->load(std::memory_order_acquire)))
    {
      break;
    }

    QSqlQuery query(db);
    if (!query.prepare(
          QStringLiteral(
            "DELETE FROM files WHERE file_id IN (SELECT file_id FROM files "
            "INDEXED BY %1 WHERE ")
          .arg(invalidRowsIndexName)
          + predicate + QStringLiteral(" LIMIT ?)")))
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = query.lastError().text();
      }
      return deletedRows;
    }
    query.bindValue(0, maxRows - deletedRows);
    if (!query.exec())
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = query.lastError().text();
      }
      return deletedRows;
    }
    deletedRows += qMax(0, query.numRowsAffected());
  }
  return deletedRows;
}

DatabaseManager::IntrinsicProtectedPruneResult
  DatabaseManager::pruneIntrinsicProtectedRowsFromDatabase(
    QSqlDatabase& db, const int maxRows, QString* errorMessage,
    const std::atomic_bool* cancelToken)
{
  IntrinsicProtectedPruneResult result;
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  if (!db.isOpen())
  {
    result.errorMessage = QStringLiteral("SQLite database is not open.");
    if (errorMessage != nullptr)
    {
      *errorMessage = result.errorMessage;
    }
    return result;
  }
  if (maxRows <= 0)
  {
    return result;
  }
  const auto cancelled = [&]() {
    return cancelToken != nullptr && cancelToken->load(std::memory_order_acquire);
  };
  if (cancelled())
  {
    return result;
  }
  // The old implementation searched for protected rows with a path
  // expression in every table.  On a multi-million-row cache a single call
  // could therefore walk the entire table while holding the writer.  Keep a
  // tiny durable cursor instead: every invocation examines at most
  // `maxRows` ordinary rows in rowid/key order, deletes only protected rows
  // from that page, and advances the cursor in the same transaction.  This
  // is deliberately independent of display-path ordering and remains safe
  // when ordinary rows greatly outnumber protected rows.
  struct PruneTable final
  {
    QString name;
    QString idColumn;
    QString pathColumn;
    QString keyColumn;
    bool keyCursor = false;
    bool frontier = false;
    bool directory = false;
    bool spoolCompositeKey = false;
    bool normalizedFileTable = false;
  };
  const QVector<PruneTable> tables{
    {QStringLiteral("files"), QStringLiteral("rowid"), {}, {}, false, false, false, false, true},
    {QStringLiteral("scan_publish_files"), QStringLiteral("rowid"), {}, {}, false, false, false,
     false, true},
    {QStringLiteral("scan_stage_files"), QStringLiteral("rowid"), {}, {}, false, false, false,
     false, true},
    {QStringLiteral("cache_validation_findings"), {}, QStringLiteral("path"),
     QStringLiteral("path_key"), true, false, false, false, false},
    {QStringLiteral("cache_validation_requeue"), {}, QStringLiteral("path"),
     QStringLiteral("path_key"), true, false, false, false, false},
    {QStringLiteral("cache_validation_sweeps"), {}, QStringLiteral("scope_locator"),
     QStringLiteral("scope_path_key"), true, false, false, false, false},
    {QStringLiteral("scan_directory_issues"), QStringLiteral("id"),
     QStringLiteral("directory_locator"), {}, false, false, false, false, false},
    {QStringLiteral("scan_discovery_files"), QStringLiteral("id"), {}, {}, false, true, false,
     false, false},
    {QStringLiteral("scan_discovery_file_spool"), {}, {}, {}, false, false, false, true, false},
    {QStringLiteral("scan_discovery_dirs"), QStringLiteral("id"), {}, {}, false, false, true,
     false, false}};

  const auto encodeSpoolCursor =
    [](const qint64 sessionId, const qint64 directoryId, const int entryKind,
       const QByteArray& entryKey) {
      QByteArray encoded(17 + entryKey.size(), '\0');
      qToBigEndian(sessionId, encoded.data());
      qToBigEndian(directoryId, encoded.data() + 8);
      encoded[16] = static_cast<char>(entryKind & 0xff);
      if (!entryKey.isEmpty())
      {
        std::memcpy(
          encoded.data() + 17, entryKey.constData(), static_cast<size_t>(entryKey.size()));
      }
      return encoded;
    };
  const auto decodeSpoolCursor =
    [](const QByteArray& encoded, qint64* sessionId, qint64* directoryId, int* entryKind,
       QByteArray* entryKey) {
      if (encoded.size() < 18)
      {
        return false;
      }
      const qint64 decodedSessionId = qFromBigEndian<qint64>(encoded.constData());
      const qint64 decodedDirectoryId = qFromBigEndian<qint64>(encoded.constData() + 8);
      const int decodedKind = static_cast<unsigned char>(encoded.at(16));
      if (decodedSessionId < 0 || decodedDirectoryId < 0 || (decodedKind != 0 && decodedKind != 1))
      {
        return false;
      }
      *sessionId = decodedSessionId;
      *directoryId = decodedDirectoryId;
      *entryKind = decodedKind;
      *entryKey = encoded.mid(17);
      return !entryKey->isEmpty();
    };

  QString tableCheckError;
  if (!tableExists(
        db, QStringLiteral("main"), QStringLiteral("intrinsic_protected_prune_state"),
        &tableCheckError))
  {
    if (!tableCheckError.isEmpty())
    {
      result.errorMessage = tableCheckError;
      if (errorMessage != nullptr)
        *errorMessage = result.errorMessage;
      return result;
    }
    QSqlQuery ensureState(db);
    if (!ensureState.exec(QStringLiteral(
          "CREATE TABLE IF NOT EXISTS intrinsic_protected_prune_state ("
          "id INTEGER PRIMARY KEY CHECK(id=1),"
          "table_index INTEGER NOT NULL DEFAULT 0 CHECK(table_index>=0),"
          "cursor_rowid INTEGER NOT NULL DEFAULT 0 CHECK(cursor_rowid>=0),"
          "cursor_key BLOB NOT NULL DEFAULT X''"
          ")")))
    {
      result.errorMessage = ensureState.lastError().text();
      if (errorMessage != nullptr)
        *errorMessage = result.errorMessage;
      return result;
    }
  }

  if (!db.transaction())
  {
    result.errorMessage = db.lastError().text();
    if (errorMessage != nullptr)
      *errorMessage = result.errorMessage;
    return result;
  }
  const auto fail = [&](const QString& message) {
    db.rollback();
    result.errorMessage = message;
    if (errorMessage != nullptr)
      *errorMessage = message;
    return result;
  };

  QSqlQuery ensureCursor(db);
  if (!ensureCursor.exec(QStringLiteral(
        "INSERT OR IGNORE INTO intrinsic_protected_prune_state(id) VALUES(1)")))
  {
    return fail(ensureCursor.lastError().text());
  }
  int tableIndex = 0;
  qint64 cursorRowId = 0;
  QByteArray cursorKey;
  QString saveCursorError;
  QSqlQuery loadCursor(db);
  if (!loadCursor.exec(QStringLiteral(
        "SELECT table_index,cursor_rowid,cursor_key "
        "FROM intrinsic_protected_prune_state WHERE id=1"))
      || !loadCursor.next())
  {
    return fail(loadCursor.lastError().isValid()
                  ? loadCursor.lastError().text()
                  : QStringLiteral("Intrinsic protected-row cursor is missing."));
  }
  tableIndex = qBound(0, loadCursor.value(0).toInt(), static_cast<int>(tables.size()));
  cursorRowId = qMax<qint64>(0, loadCursor.value(1).toLongLong());
  cursorKey = loadCursor.value(2).toByteArray();

  const auto cancelledNow = [&]() {
    return cancelToken != nullptr && cancelToken->load(std::memory_order_acquire);
  };
  const auto tableAvailable = [&](const QString& table) {
    QString tableError;
    return tableExists(db, QStringLiteral("main"), table, &tableError);
  };
  const auto saveCursor = [&]() -> bool {
    QSqlQuery save(db);
    if (!save.prepare(QStringLiteral(
          "UPDATE intrinsic_protected_prune_state SET table_index=?,cursor_rowid=?,cursor_key=? "
          "WHERE id=1")))
    {
      saveCursorError = save.lastError().text();
      return false;
    }
    save.bindValue(0, tableIndex);
    save.bindValue(1, cursorRowId);
    // Qt's null QByteArray is bound as SQL NULL, while the cursor column is
    // intentionally NOT NULL.  Preserve an explicit empty BLOB when a
    // rowid-backed table has no key cursor.
    save.bindValue(2, cursorKey.isNull() ? QByteArray(0, '\0') : cursorKey);
    if (!save.exec())
    {
      saveCursorError = save.lastError().text();
      return false;
    }
    return true;
  };

  int budget = maxRows;
  while (budget > 0 && tableIndex < tables.size())
  {
    if (cancelledNow())
    {
      return fail(QStringLiteral("Intrinsic protected-row cleanup was cancelled."));
    }
    const PruneTable& table = tables.at(tableIndex);
    if (!tableAvailable(table.name))
    {
      ++tableIndex;
      cursorRowId = 0;
      cursorKey.clear();
      continue;
    }

    struct Candidate final
    {
      qint64 rowId = 0;
      qint64 sessionId = 0;
      qint64 directoryId = 0;
      int entryKind = 0;
      QByteArray key;
      QString path;
      bool remove = false;
    };
    QVector<Candidate> candidates;
    QSqlQuery select(db);
    if (table.spoolCompositeKey)
    {
      qint64 cursorSessionId = 0;
      qint64 cursorDirectoryId = 0;
      int cursorEntryKind = 0;
      QByteArray cursorEntryKey;
      const bool hasCursor = !cursorKey.isEmpty();
      if (
        hasCursor
        && !decodeSpoolCursor(
          cursorKey, &cursorSessionId, &cursorDirectoryId, &cursorEntryKind, &cursorEntryKey))
      {
        return fail(QStringLiteral("The intrinsic protected-row spool cursor is invalid."));
      }
      const QString spoolRelativeExpr = QStringLiteral(
        "COALESCE(NULLIF(work.relative_path,''),"
        "CASE WHEN directory.relative_path='' THEN work.leaf_name "
        "ELSE directory.relative_path || '/' || work.leaf_name END)");
      const QString pathExpression = QStringLiteral(
        "rtrim(replace(scope.locator,char(92),'/'),'/') || '/' || "
        "ltrim(replace(%1,char(92),'/'),'/')")
                                       .arg(spoolRelativeExpr);
      const QString cursorClause = hasCursor
                                     ? QStringLiteral(
                                         "WHERE (work.session_id,work.directory_id,"
                                         "work.entry_kind,work.entry_key)>(?,?,?,?) ")
                                     : QString{};
      const QString sql = QStringLiteral(
        "SELECT work.session_id,work.directory_id,work.entry_kind,work.entry_key,%1 "
        "FROM scan_discovery_file_spool AS work "
        "CROSS JOIN scan_discovery_dirs AS directory "
        "ON directory.id=work.directory_id AND directory.session_id=work.session_id "
        "JOIN scan_discovery_scopes AS scope "
        "ON scope.session_id=directory.session_id AND scope.scope_kind=0 "
        "AND scope.ordinal=directory.scope_ordinal %2"
        "ORDER BY work.session_id,work.directory_id,work.entry_kind,work.entry_key LIMIT ?")
                            .arg(pathExpression, cursorClause);
      if (!select.prepare(sql))
      {
        return fail(select.lastError().text());
      }
      int bindIndex = 0;
      if (hasCursor)
      {
        select.bindValue(bindIndex++, cursorSessionId);
        select.bindValue(bindIndex++, cursorDirectoryId);
        select.bindValue(bindIndex++, cursorEntryKind);
        select.bindValue(bindIndex++, cursorEntryKey);
      }
      select.bindValue(bindIndex, budget);
    }
    else
    {
      QString sql;
      if (table.frontier || table.directory)
      {
        const QString pathExpression = QStringLiteral(
          "rtrim(replace(scope.locator,char(92),'/'),'/') || '/' || "
          "ltrim(replace(%1.relative_path,char(92),'/'),'/')")
                                         .arg(table.directory ? QStringLiteral("directory")
                                                              : QStringLiteral("work"));
        sql = table.directory
                ? QStringLiteral(
                    "SELECT directory.id,%1,directory.session_id FROM scan_discovery_dirs AS directory "
                    "JOIN scan_discovery_scopes AS scope "
                    "ON scope.session_id=directory.session_id AND scope.scope_kind=0 "
                    "AND scope.ordinal=directory.scope_ordinal WHERE directory.id>? "
                    "ORDER BY directory.id LIMIT ?")
                    .arg(pathExpression)
                : QStringLiteral(
                    "SELECT work.id,%1 FROM %2 AS work "
                    "JOIN scan_discovery_dirs AS directory "
                    "ON directory.id=work.directory_id AND directory.session_id=work.session_id "
                    "JOIN scan_discovery_scopes AS scope "
                    "ON scope.session_id=directory.session_id AND scope.scope_kind=0 "
                    "AND scope.ordinal=directory.scope_ordinal WHERE work.id>? "
                    "ORDER BY work.id LIMIT ?")
                    .arg(pathExpression, table.name);
      }
      else if (table.normalizedFileTable)
      {
        sql = QStringLiteral(
                "SELECT t.%1, COALESCE(d.dir_path || t.leaf_name, t.leaf_name) "
                "FROM %2 AS t LEFT JOIN file_directories AS d ON d.dir_id = t.dir_id "
                "WHERE t.%1 > ? ORDER BY t.%1 LIMIT ?")
                .arg(table.idColumn, table.name);
      }
      else if (table.keyCursor)
      {
        sql = QStringLiteral(
                "SELECT %1,%2 FROM %3 WHERE %1>? ORDER BY %1 LIMIT ?")
                .arg(table.keyColumn, table.pathColumn, table.name);
      }
      else
      {
        sql = QStringLiteral(
                "SELECT %1,%2 FROM %3 WHERE %1>? ORDER BY %1 LIMIT ?")
                .arg(table.idColumn, table.pathColumn, table.name);
      }
      if (!select.prepare(sql))
      {
        return fail(select.lastError().text());
      }
      if (table.keyCursor)
        select.bindValue(0, cursorKey);
      else
        select.bindValue(0, cursorRowId);
      select.bindValue(1, budget);
    }
    if (!select.exec())
    {
      return fail(select.lastError().text());
    }

    while (select.next())
    {
      if (cancelledNow())
      {
        select.finish();
        return fail(QStringLiteral("Intrinsic protected-row cleanup was cancelled."));
      }
      Candidate candidate;
      if (table.spoolCompositeKey)
      {
        candidate.sessionId = select.value(0).toLongLong();
        candidate.directoryId = select.value(1).toLongLong();
        candidate.entryKind = select.value(2).toInt();
        candidate.key = select.value(3).toByteArray();
        candidate.path = select.value(4).toString();
      }
      else
      {
        if (table.keyCursor)
        {
          candidate.key = select.value(0).toByteArray();
        }
        else
        {
          candidate.rowId = select.value(0).toLongLong();
          if (table.directory)
          {
            candidate.sessionId = select.value(2).toLongLong();
          }
        }
        candidate.path = select.value(1).toString();
      }
      candidate.remove = dedup::isIntrinsicProtectedRootPath(candidate.path.toStdWString());

      // Frontier rows are only safe to remove once their directory has no
      // remaining child work.  These are indexed existence probes, one per
      // row in the bounded page, rather than an unbounded SQL subquery.
      if (candidate.remove && table.directory)
      {
        const qint64 directoryId = candidate.rowId;
        const auto hasChild = [&](const QString& queryText, const bool withSession) -> std::optional<bool> {
          QSqlQuery child(db);
          if (!child.prepare(queryText))
            return std::nullopt;
          int bindIndex = 0;
          if (withSession)
            child.bindValue(bindIndex++, candidate.sessionId);
          child.bindValue(bindIndex, directoryId);
          if (!child.exec())
            return std::nullopt;
          return child.next();
        };
        const auto child = hasChild(
          QStringLiteral("SELECT 1 FROM scan_discovery_dirs WHERE parent_directory_id=? LIMIT 1"),
          false);
        const auto file = hasChild(
          QStringLiteral("SELECT 1 FROM scan_discovery_files WHERE directory_id=? LIMIT 1"),
          false);
        const auto spool = hasChild(
          QStringLiteral(
            "SELECT 1 FROM scan_discovery_file_spool WHERE session_id=? AND directory_id=? LIMIT 1"),
          true);
        if (!child.has_value() || !file.has_value() || !spool.has_value())
        {
          select.finish();
          return fail(QStringLiteral("Could not inspect intrinsic frontier children."));
        }
        candidate.remove = !*child && !*file && !*spool;
      }
      candidates.push_back(std::move(candidate));
    }
    select.finish();
    const int fetched = candidates.size();
    if (fetched == 0)
    {
      ++tableIndex;
      cursorRowId = 0;
      cursorKey.clear();
      continue;
    }
    budget -= fetched;
    if (table.spoolCompositeKey)
    {
      const Candidate& last = candidates.constLast();
      cursorRowId = 0;
      cursorKey = encodeSpoolCursor(last.sessionId, last.directoryId, last.entryKind, last.key);
    }
    else if (table.keyCursor)
    {
      cursorKey = candidates.constLast().key;
    }
    else
    {
      cursorRowId = candidates.constLast().rowId;
    }

    for (const Candidate& candidate : std::as_const(candidates))
    {
      if (!candidate.remove)
        continue;
      if (cancelledNow())
      {
        return fail(QStringLiteral("Intrinsic protected-row cleanup was cancelled."));
      }
      QSqlQuery remove(db);
      if (table.spoolCompositeKey)
      {
        if (!remove.prepare(QStringLiteral(
              "DELETE FROM scan_discovery_file_spool "
              "WHERE session_id=? AND directory_id=? AND entry_kind=? AND entry_key=?")))
        {
          return fail(remove.lastError().text());
        }
        remove.bindValue(0, candidate.sessionId);
        remove.bindValue(1, candidate.directoryId);
        remove.bindValue(2, candidate.entryKind);
        remove.bindValue(3, candidate.key);
      }
      else
      {
        const QString deleteSql = table.keyCursor
                                    ? QStringLiteral("DELETE FROM %1 WHERE %2=?")
                                        .arg(table.name, table.keyColumn)
                                    : QStringLiteral("DELETE FROM %1 WHERE %2=?")
                                        .arg(table.name, table.idColumn);
        if (!remove.prepare(deleteSql))
        {
          return fail(remove.lastError().text());
        }
        remove.bindValue(0, table.keyCursor ? QVariant(candidate.key) : QVariant(candidate.rowId));
      }
      if (!remove.exec())
      {
        return fail(remove.lastError().text());
      }
      const int affected = qMax(0, remove.numRowsAffected());
      if (table.name == QStringLiteral("scan_directory_issues"))
        result.issueRowsRemoved += affected;
      else if (table.frontier || table.directory || table.spoolCompositeKey)
        result.frontierRowsRemoved += affected;
      else
        result.cacheRowsRemoved += affected;
    }

    // A full page is conservatively reported as remaining.  The next call
    // can prove exhaustion without scanning beyond its own page budget.
    if (fetched < budget + fetched)
    {
      ++tableIndex;
      cursorRowId = 0;
      cursorKey.clear();
    }
    else
    {
      result.moreRemaining = true;
      break;
    }
  }

  if (tableIndex >= tables.size())
  {
    tableIndex = 0;
    cursorRowId = 0;
    cursorKey.clear();
    result.moreRemaining = false;
  }
  if (!saveCursor())
  {
    return fail(saveCursorError.isEmpty() ? QStringLiteral(
                                              "Could not persist intrinsic protected-row cursor.")
                                          : saveCursorError);
  }
  if (cancelled())
  {
    return fail(QStringLiteral("Intrinsic protected-row cleanup was cancelled."));
  }
  if (!db.commit())
  {
    const QString message = db.lastError().text();
    db.rollback();
    result.errorMessage = message;
    if (errorMessage != nullptr)
    {
      *errorMessage = message;
    }
  }
  return result;
}
