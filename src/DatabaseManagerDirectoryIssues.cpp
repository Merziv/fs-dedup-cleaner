#include "DatabaseManager.h"

#include "DatabaseManagerInternal.h"
#include "DatabaseSchema.h"
#include "DurableScanState.h"
#include "IntrinsicPathPolicy.h"
#include "PathUtils.h"

#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QHash>
#include <QtCore/QMetaType>
#include <QtCore/QSet>
#include <QtCore/QUuid>
#include <QtCore/QtGlobal>
#include <QtCore/QVariant>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <QtSql/QSqlRecord>
#include <algorithm>
#include <limits>

using namespace dedup::db_internal;

namespace {

QString escapeSqlLikeWithBang(const QString& value)
{
  QString escaped = value;
  escaped.replace(QStringLiteral("!"), QStringLiteral("!!"));
  escaped.replace(QStringLiteral("%"), QStringLiteral("!%"));
  escaped.replace(QStringLiteral("_"), QStringLiteral("!_"));
  return escaped;
}

constexpr int kStorageDiagnosticsSampleRows = 128;
constexpr int kStorageDiagnosticsMaxSchemaObjects = 256;
constexpr qint64 kStorageDiagnosticsCellEstimateLimit = 1024 * 1024;
constexpr qint64 kStorageDiagnosticsTableRowOverhead = 16;
constexpr qint64 kStorageDiagnosticsIndexRowOverhead = 12;

QString quoteStorageDiagnosticsIdentifier(const QString& identifier)
{
  QString quoted = identifier;
  quoted.replace(QStringLiteral("\""), QStringLiteral("\"\""));
  return QStringLiteral("\"") + quoted + QStringLiteral("\"");
}

qint64 saturatingStorageDiagnosticsAdd(const qint64 left, const qint64 right)
{
  if (left < 0 || right < 0 || left > std::numeric_limits<qint64>::max() - right)
  {
    return std::numeric_limits<qint64>::max();
  }
  return left + right;
}

qint64 saturatingStorageDiagnosticsMultiply(const qint64 left, const qint64 right)
{
  if (left < 0 || right < 0 || left == 0 || right == 0)
  {
    return 0;
  }
  if (left > std::numeric_limits<qint64>::max() / right)
  {
    return std::numeric_limits<qint64>::max();
  }
  return left * right;
}

qint64 storageDiagnosticsVariantBytes(const QVariant& value)
{
  if (!value.isValid() || value.isNull())
  {
    return 0;
  }

  qint64 bytes = 0;
  if (value.metaType().id() == QMetaType::QByteArray)
  {
    bytes = value.toByteArray().size();
  }
  else
  {
    bytes = value.toString().toUtf8().size();
  }
  return qBound<qint64>(0, bytes, kStorageDiagnosticsCellEstimateLimit);
}

bool estimateStorageDiagnosticsRowCountWithoutScan(
  QSqlDatabase& database, const QString& table, qint64* rowCount)
{
  if (rowCount == nullptr)
  {
    return false;
  }

  // A rowid table's right-most row can be located through the table b-tree
  // without walking every row.  This is only an estimate (deletions can leave
  // gaps), but it keeps the fallback bounded for application tables whose
  // exact count is not already part of the diagnostics snapshot.  WITHOUT
  // ROWID and virtual tables fail closed and are omitted from the estimate.
  QSqlQuery lastRow(database);
  const QString sql = QStringLiteral("SELECT rowid FROM main.%1 ORDER BY rowid DESC LIMIT 1")
                        .arg(quoteStorageDiagnosticsIdentifier(table));
  if (!lastRow.exec(sql))
  {
    return false;
  }
  if (!lastRow.next())
  {
    *rowCount = 0;
    return true;
  }
  const QVariant value = lastRow.value(0);
  if (!value.isValid() || value.isNull())
  {
    return false;
  }
  const qint64 estimatedRows = value.toLongLong();
  if (estimatedRows < 0)
  {
    return false;
  }
  *rowCount = estimatedRows;
  return true;
}

bool sampleStorageDiagnosticsAverageRowBytes(
  QSqlDatabase& database, const QString& sql, const qint64 rowOverhead, qint64* averageBytes)
{
  if (averageBytes == nullptr)
  {
    return false;
  }

  QSqlQuery sample(database);
  if (!sample.exec(sql))
  {
    return false;
  }

  const QSqlRecord record = sample.record();
  qint64 totalBytes = 0;
  qint64 sampleRows = 0;
  while (sample.next() && sampleRows < kStorageDiagnosticsSampleRows)
  {
    qint64 rowBytes = qMax<qint64>(0, rowOverhead);
    for (int column = 0; column < record.count(); ++column)
    {
      rowBytes = saturatingStorageDiagnosticsAdd(
        rowBytes, storageDiagnosticsVariantBytes(sample.value(column)));
    }
    totalBytes = saturatingStorageDiagnosticsAdd(totalBytes, rowBytes);
    ++sampleRows;
  }

  *averageBytes = sampleRows > 0 ? totalBytes / sampleRows : qMax<qint64>(0, rowOverhead);
  return true;
}

struct StorageDiagnosticsSchemaObject final
{
  QString name;
  QString type;
  QString tableName;
};

bool listStorageDiagnosticsSchemaObjects(
  QSqlDatabase& database, QVector<StorageDiagnosticsSchemaObject>* objects)
{
  if (objects == nullptr)
  {
    return false;
  }

  QSqlQuery schema(database);
  if (!schema.exec(QStringLiteral(
        "SELECT name,type,tbl_name FROM main.sqlite_schema "
        "WHERE type IN ('table','index') AND substr(name,1,7) <> 'sqlite_' "
        "ORDER BY type,name LIMIT %1")
          .arg(kStorageDiagnosticsMaxSchemaObjects)))
  {
    return false;
  }
  while (schema.next())
  {
    StorageDiagnosticsSchemaObject object;
    object.name = schema.value(0).toString();
    object.type = schema.value(1).toString();
    object.tableName = schema.value(2).toString();
    if (!object.name.isEmpty() && !object.type.isEmpty())
    {
      objects->push_back(std::move(object));
    }
  }
  return true;
}

bool listStorageDiagnosticsIndexColumns(
  QSqlDatabase& database, const QString& indexName, QVector<QString>* columns)
{
  if (columns == nullptr)
  {
    return false;
  }

  QSqlQuery info(database);
  const QString sql = QStringLiteral("PRAGMA main.index_info(%1)")
                        .arg(quoteStorageDiagnosticsIdentifier(indexName));
  if (!info.exec(sql))
  {
    return false;
  }
  while (info.next())
  {
    const int columnId = info.value(1).toInt();
    const QString columnName = info.value(2).toString();
    if (columnId >= 0 && !columnName.isEmpty())
    {
      columns->push_back(columnName);
    }
  }
  return true;
}

qint64 boundStorageDiagnosticsEstimate(
  const qint64 rowCount,
  const qint64 averageRowBytes,
  const qint64 minimumBytes,
  const qint64 pageSize,
  const qint64 allocatedBytes)
{
  const qint64 rows = qMax<qint64>(0, rowCount);
  qint64 estimate = saturatingStorageDiagnosticsMultiply(rows, qMax<qint64>(0, averageRowBytes));
  estimate = qMax(estimate, qMax<qint64>(minimumBytes, pageSize));
  if (allocatedBytes > 0)
  {
    estimate = qMin(estimate, allocatedBytes);
  }
  return estimate;
}

bool collectStorageDiagnosticsFallback(
  QSqlDatabase& database,
  const qint64 pageSize,
  const qint64 allocatedBytes,
  const QHash<QString, qint64>& knownTableRows,
  const int largestObjectLimit,
  QVector<DatabaseManager::StorageObjectFootprint>* largestObjects)
{
  if (largestObjects == nullptr)
  {
    return false;
  }

  QVector<StorageDiagnosticsSchemaObject> schemaObjects;
  if (!listStorageDiagnosticsSchemaObjects(database, &schemaObjects))
  {
    return false;
  }

  QHash<QString, qint64> tableRows = knownTableRows;
  QSet<QString> exactTableRows;
  for (auto it = tableRows.cbegin(); it != tableRows.cend(); ++it)
  {
    if (it.value() >= 0)
    {
      exactTableRows.insert(it.key());
    }
  }
  const auto rowCountForTable = [&](const QString& table, bool* exact) {
    const auto knownRows = tableRows.constFind(table);
    if (knownRows != tableRows.cend() && knownRows.value() >= 0)
    {
      if (exact != nullptr)
      {
        *exact = exactTableRows.contains(table);
      }
      return knownRows.value();
    }
    qint64 estimatedRows = -1;
    if (estimateStorageDiagnosticsRowCountWithoutScan(database, table, &estimatedRows))
    {
      tableRows.insert(table, estimatedRows);
      if (exact != nullptr)
      {
        *exact = false;
      }
      return estimatedRows;
    }
    if (exact != nullptr)
    {
      *exact = false;
    }
    return qint64{-1};
  };

  QVector<DatabaseManager::StorageObjectFootprint> candidates;
  candidates.reserve(schemaObjects.size());
  for (const StorageDiagnosticsSchemaObject& schemaObject : schemaObjects)
  {
    qint64 rowCount = -1;
    if (schemaObject.type == QStringLiteral("table"))
    {
      // The six session/frontier/canonical counts above are already part of the
      // diagnostics snapshot.  Never add an unbounded COUNT(*) scan for an
      // unknown table merely to populate an optional object estimate: on a
      // multi-gigabyte cache that would make Copy diagnostics unexpectedly
      // compete with scanning.  For an ordinary rowid table, the fallback
      // uses only its right-most row as a bounded estimate instead.
      bool exactRowCount = false;
      rowCount = rowCountForTable(schemaObject.name, &exactRowCount);
      if (rowCount < 0)
      {
        continue;
      }

      qint64 averageBytes = kStorageDiagnosticsTableRowOverhead;
      const QString sampleSql = QStringLiteral("SELECT * FROM main.%1 LIMIT 128")
                                  .arg(quoteStorageDiagnosticsIdentifier(schemaObject.name));
      static_cast<void>(sampleStorageDiagnosticsAverageRowBytes(
        database, sampleSql, kStorageDiagnosticsTableRowOverhead, &averageBytes));

      DatabaseManager::StorageObjectFootprint object;
      object.name = schemaObject.name;
      object.type = QStringLiteral("table (estimated)");
      object.bytes = boundStorageDiagnosticsEstimate(
        rowCount,
        averageBytes,
        kStorageDiagnosticsTableRowOverhead,
        pageSize,
        allocatedBytes);
      object.rows = exactRowCount ? rowCount : -1;
      candidates.push_back(std::move(object));
      continue;
    }

    rowCount = rowCountForTable(schemaObject.tableName, nullptr);
    if (rowCount < 0)
    {
      continue;
    }

    QVector<QString> columns;
    static_cast<void>(listStorageDiagnosticsIndexColumns(database, schemaObject.name, &columns));
    qint64 averageBytes = kStorageDiagnosticsIndexRowOverhead
                          + qint64{8} * qMax(1, columns.size());
    if (!columns.isEmpty())
    {
      QStringList selectedColumns;
      selectedColumns.reserve(columns.size());
      for (const QString& column : columns)
      {
        selectedColumns.push_back(quoteStorageDiagnosticsIdentifier(column));
      }
      const QString sampleSql = QStringLiteral("SELECT %1 FROM main.%2 LIMIT 128")
                                  .arg(selectedColumns.join(QStringLiteral(",")))
                                  .arg(quoteStorageDiagnosticsIdentifier(schemaObject.tableName));
      static_cast<void>(sampleStorageDiagnosticsAverageRowBytes(
        database, sampleSql, kStorageDiagnosticsIndexRowOverhead, &averageBytes));
    }

    DatabaseManager::StorageObjectFootprint object;
    object.name = schemaObject.name;
    object.type = QStringLiteral("index (estimated)");
    object.bytes = boundStorageDiagnosticsEstimate(
      rowCount,
      averageBytes,
      kStorageDiagnosticsIndexRowOverhead,
      pageSize,
      allocatedBytes);
    object.rows = -1;
    candidates.push_back(std::move(object));
  }

  std::sort(
    candidates.begin(), candidates.end(), [](const auto& left, const auto& right) {
      if (left.bytes != right.bytes)
      {
        return left.bytes > right.bytes;
      }
      return left.name < right.name;
    });
  const int boundedLimit = std::clamp(largestObjectLimit, 1, 64);
  const qsizetype resultCount = qMin<qsizetype>(boundedLimit, candidates.size());
  *largestObjects = candidates.mid(0, resultCount);
  return !largestObjects->isEmpty();
}

bool directoryIssueTableExists(const QSqlDatabase& database, QString* errorMessage)
{
  QSqlQuery query(database);
  query.prepare(QStringLiteral(
    "SELECT 1 FROM sqlite_schema WHERE type = 'table' "
    "AND name = 'scan_directory_issues' LIMIT 1"));
  if (!query.exec())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = query.lastError().text();
    }
    return false;
  }
  if (query.next())
  {
    return true;
  }
  if (errorMessage != nullptr)
  {
    *errorMessage = QStringLiteral("The directory-issue archive is not initialized.");
  }
  return false;
}

qint64 resolveDirectoryIssueCurrentSession(
  const QSqlDatabase& database, const qint64 requestedSessionId, QString* errorMessage)
{
  if (requestedSessionId > 0)
  {
    return requestedSessionId;
  }
  QSqlQuery query(database);
  if (!query.exec(
        QStringLiteral(
          "SELECT id FROM scan_discovery_sessions WHERE state <> 6 "
          "ORDER BY generation DESC, id DESC LIMIT 1")))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = query.lastError().text();
    }
    return -1;
  }
  return query.next() ? query.value(0).toLongLong() : 0;
}

bool isDirectoryIssueExcluded(
  const QString& directoryLocator, const QStringList& enabledExcludedScopes)
{
  return std::any_of(
    enabledExcludedScopes.cbegin(), enabledExcludedScopes.cend(), [&](const QString& excluded) {
      return dedup::pathContains(excluded, directoryLocator);
    });
}

bool readDirectoryIssueRecord(const QSqlQuery& query, DatabaseManager::DirectoryIssueRecord* record)
{
  if (record == nullptr)
  {
    return false;
  }
  const int category = query.value(7).toInt();
  if (
    category < static_cast<int>(dedup::DirectoryIssueReasonCategory::SafeReopenFailure)
    || category > static_cast<int>(dedup::DirectoryIssueReasonCategory::Other))
  {
    return false;
  }
  record->id = query.value(0).toLongLong();
  record->sessionId = query.value(1).toLongLong();
  record->scopeOrdinal = query.value(2).toInt();
  record->scopePathKey = query.value(3).toByteArray();
  record->directoryPathKey = query.value(4).toByteArray();
  record->scopeLocator = query.value(5).toString();
  record->directoryLocator = query.value(6).toString();
  record->reasonCategory = static_cast<dedup::DirectoryIssueReasonCategory>(category);
  record->reason = query.value(8).toString();
  record->firstSeenMs = query.value(9).toLongLong();
  record->lastSeenMs = query.value(10).toLongLong();
  record->occurrenceCount = query.value(11).toLongLong();
  record->failureCode = query.value(12).toInt();
  record->failureOperation = query.value(13).toInt();
  record->nativeErrorDomain = query.value(14).toInt();
  record->nativeError = query.value(15).toUInt();
  record->retryCount = query.value(16).toLongLong();
  record->lastRetryMs = query.value(17).toLongLong();
  record->resolution = query.value(18).toInt();
  record->resolvedMs = query.value(19).toLongLong();
  record->failureDetail = query.value(20).toString();
  return record->id > 0 && record->sessionId > 0 && !record->scopePathKey.isEmpty()
         && !record->directoryPathKey.isEmpty() && !record->scopeLocator.isEmpty()
         && !record->directoryLocator.isEmpty() && !record->reason.isEmpty()
         && record->occurrenceCount > 0;
}

}  // namespace

DatabaseManager::StorageDiagnostics DatabaseManager::inspectStorageAtPath(
  const QString& databasePath, const int largestObjectLimit, const bool includeDetails,
  const qint64 retentionBeforeSessionId)
{
  StorageDiagnostics result;
  result.detailsRequested = includeDetails;
  result.retentionRequested = retentionBeforeSessionId >= 0;
  if (retentionBeforeSessionId < -1 || (result.retentionRequested && includeDetails))
  {
    result.errorMessage = QStringLiteral("The storage inspection mode is invalid.");
    return result;
  }
  const qint64 measuredAtMs = QDateTime::currentMSecsSinceEpoch();
  result.databasePath = QFileInfo(databasePath).absoluteFilePath();
  if (databasePath.isEmpty() || result.databasePath.isEmpty())
  {
    result.errorMessage = QStringLiteral("The scan-cache path is empty or invalid.");
    return result;
  }

  const QFileInfo mainInfo(result.databasePath);
  if (!mainInfo.isFile())
  {
    result.errorMessage = QStringLiteral("The scan-cache database does not exist.");
    return result;
  }
  if (mainInfo.size() < 0)
  {
    result.errorMessage = QStringLiteral("The scan-cache database size could not be read.");
    return result;
  }
  result.mainBytes = mainInfo.size();
  const dedup::WalFileSizeResult wal = dedup::DurableScanState::inspectWalFileSize(result.databasePath);
  if (!wal.known)
  {
    result.walBytes = -1;
    result.errorMessage = wal.errorMessage;
    return result;
  }
  result.walBytes = wal.bytes;
  const auto readOptionalSidecarSize = [&](const QString& suffix, qint64* bytes) {
    const QFileInfo info(result.databasePath + suffix);
    if (!info.exists())
    {
      *bytes = 0;
      return true;
    }
    if (!info.isFile() || info.size() < 0)
    {
      result.errorMessage = QStringLiteral(
        "The scan-cache %1 sidecar is not a readable regular file.").arg(suffix);
      *bytes = -1;
      return false;
    }
    *bytes = info.size();
    return true;
  };
  if (!readOptionalSidecarSize(QStringLiteral("-shm"), &result.shmBytes)
      || !readOptionalSidecarSize(QStringLiteral("-journal"), &result.journalBytes))
  {
    return result;
  }

  const QString connectionName =
    QStringLiteral("db_storage_diagnostics_%1")
      .arg(QUuid::createUuid().toString(QUuid::Id128));
  {
    QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
    database.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
    database.setDatabaseName(result.databasePath);
    if (!database.open())
    {
      result.errorMessage = database.lastError().isValid()
                              ? database.lastError().text()
                              : QStringLiteral("The scan cache could not be opened read-only.");
    }
    else if (!dedup::enableAndVerifyForeignKeys(database, &result.errorMessage))
    {
      database.close();
    }
    else
    {
      QSqlQuery setup(database);
      static_cast<void>(setup.exec(QStringLiteral("PRAGMA query_only = ON")));
      static_cast<void>(setup.exec(QStringLiteral("PRAGMA busy_timeout = 1000")));

      auto scalar = [&](const QString& sql, qint64* value) {
        QSqlQuery query(database);
        if (!query.exec(sql) || !query.next())
        {
          return false;
        }
        *value = query.value(0).toLongLong();
        return true;
      };
      // Read user_version separately: keeping the required metrics explicit
      // avoids treating an optional table/count query as a failed snapshot.
      qint64 schemaVersion = 0;
      const bool schemaVersionAvailable =
        scalar(QStringLiteral("PRAGMA user_version"), &schemaVersion);
      qint64 autoVacuumValue = 0;
      const bool autoVacuumAvailable =
        scalar(QStringLiteral("PRAGMA auto_vacuum"), &autoVacuumValue);
      if (
        !scalar(QStringLiteral("PRAGMA page_size"), &result.pageSize)
        || !scalar(QStringLiteral("PRAGMA page_count"), &result.pageCount)
        || !scalar(QStringLiteral("PRAGMA freelist_count"), &result.freelistPages)
        || !schemaVersionAvailable || !autoVacuumAvailable)
      {
        result.errorMessage = QStringLiteral("SQLite page metadata could not be read.");
      }
      else
      {
        result.schemaVersion = static_cast<int>(schemaVersion);
        result.autoVacuumMode = static_cast<int>(autoVacuumValue);
        if (
          result.pageSize > 0 && result.pageCount >= 0
          && result.pageCount <= std::numeric_limits<qint64>::max() / result.pageSize)
        {
          result.allocatedBytes = result.pageCount * result.pageSize;
        }
        if (
          result.pageSize > 0 && result.freelistPages >= 0
          && result.freelistPages <= std::numeric_limits<qint64>::max() / result.pageSize)
        {
          result.reclaimableBytes = result.freelistPages * result.pageSize;
        }
        result.available = true;

        result.summaryComplete = true;
        result.measuredAtMs = measuredAtMs;
      }

      if (result.summaryComplete && result.retentionRequested)
      {
        QString retentionError;
        const auto retention = dedup::DurableScanState::inspectStorageRetention(
          database, retentionBeforeSessionId, dedup::kMaximumStorageRetentionSessions,
          &retentionError);
        if (retention)
          result.retention = *retention;
        else
          result.retention.errorMessage = retentionError;
      }

      if (result.summaryComplete && includeDetails)
      {
        const auto countRows = [&](const QString& table, const QString& predicate = QString()) {
          QString ignoredTableError;
          if (!tableExists(database, QStringLiteral("main"), table, &ignoredTableError))
          {
            return qint64{-1};
          }
          QSqlQuery count(database);
          const QString sql = QStringLiteral("SELECT COUNT(*) FROM main.%1%2")
                                .arg(
                                  quoteStorageDiagnosticsIdentifier(table),
                                  predicate.isEmpty()
                                    ? QString()
                                    : QStringLiteral(" WHERE ") + predicate);
          if (!count.exec(sql) || !count.next())
          {
            return qint64{-1};
          }
          return count.value(0).toLongLong();
        };

        result.discoverySessions = countRows(QStringLiteral("scan_discovery_sessions"));
        result.resumableSessions = countRows(
          QStringLiteral("scan_discovery_sessions"), QStringLiteral("state BETWEEN 0 AND 4"));
        result.retiredSessions = countRows(
          QStringLiteral("scan_discovery_sessions"), QStringLiteral("state = 6"));
        result.discoverySpoolRows = countRows(QStringLiteral("scan_discovery_file_spool"));
        result.discoveryFileRows = countRows(QStringLiteral("scan_discovery_files"));
        result.discoveryDirectoryRows = countRows(QStringLiteral("scan_discovery_dirs"));
        result.canonicalFileRows = countRows(QStringLiteral("files"));
        result.validationStateRows = countRows(QStringLiteral("cache_validation_file_state"));
        const qint64 fileDirectoryRows = countRows(QStringLiteral("file_directories"));
        if (result.validationStateRows < 0 && result.canonicalFileRows >= 0)
        {
          // Schema v2 folds validation state columns directly onto `files`.
          result.validationStateRows = result.canonicalFileRows;
        }

        QHash<QString, qint64> tableRows{
          {QStringLiteral("scan_discovery_sessions"), result.discoverySessions},
          {QStringLiteral("scan_discovery_file_spool"), result.discoverySpoolRows},
          {QStringLiteral("scan_discovery_files"), result.discoveryFileRows},
          {QStringLiteral("scan_discovery_dirs"), result.discoveryDirectoryRows},
          {QStringLiteral("file_directories"), fileDirectoryRows},
          {QStringLiteral("cache_validation_file_state"), result.validationStateRows},
          {QStringLiteral("files"), result.canonicalFileRows},
        };
        const auto setObjectBreakdownUnavailable = [&result]() {
          result.objectBreakdownAvailable = false;
          result.largestObjects.clear();
          result.objectBreakdownError = QStringLiteral(
            "SQLite object page statistics are unavailable and bounded object estimates "
            "could not be collected.");
        };

        QSqlQuery objects(database);
        const int boundedLimit = std::clamp(largestObjectLimit, 1, 64);
        const QString objectSql = QStringLiteral(
          "SELECT d.name,COALESCE(s.type,'index'),SUM(d.pgsize) "
          "FROM dbstat AS d LEFT JOIN sqlite_schema AS s ON s.name=d.name "
          "GROUP BY d.name ORDER BY SUM(d.pgsize) DESC LIMIT %1")
                                    .arg(boundedLimit);
        if (objects.exec(objectSql))
        {
          while (objects.next())
          {
            StorageObjectFootprint object;
            object.name = objects.value(0).toString();
            object.type = objects.value(1).toString();
            object.bytes = objects.value(2).toLongLong();
            object.rows = object.type == QStringLiteral("table")
                            ? tableRows.value(object.name, -1)
                            : -1;
            result.largestObjects.push_back(std::move(object));
          }
          result.objectBreakdownAvailable = !result.largestObjects.isEmpty();
          if (!result.objectBreakdownAvailable)
          {
            result.largestObjects.clear();
          }
        }

        if (!result.objectBreakdownAvailable)
        {
          objects.finish();
          if (!collectStorageDiagnosticsFallback(
                database,
                result.pageSize,
                result.allocatedBytes,
                tableRows,
                boundedLimit,
                &result.largestObjects))
          {
            setObjectBreakdownUnavailable();
          }
          else
          {
            result.objectBreakdownAvailable = true;
            result.objectBreakdownError.clear();
          }
        }
        result.detailsComplete = result.discoverySessions >= 0 && result.resumableSessions >= 0
          && result.retiredSessions >= 0 && result.discoverySpoolRows >= 0
          && result.discoveryFileRows >= 0 && result.discoveryDirectoryRows >= 0
          && result.validationStateRows >= 0 && result.canonicalFileRows >= 0
          && result.objectBreakdownAvailable;
      }
      database.close();
    }
  }
  QSqlDatabase::removeDatabase(connectionName);
  return result;
}

bool DatabaseManager::rebindDatabasePath(const QString& databasePath, QString* errorMessage)
{
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  if (m_db.isOpen())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage =
        QStringLiteral("The database path can only be rebound after its connection is closed.");
    }
    return false;
  }
  if (!QDir::isAbsolutePath(databasePath))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("The database path must be absolute.");
    }
    return false;
  }
  const QString reboundPath = QDir::cleanPath(QFileInfo(databasePath).absoluteFilePath());
  if (reboundPath.isEmpty())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("The database path is invalid.");
    }
    return false;
  }

  const QString formerConnectionName = m_connectionName;
  m_db = QSqlDatabase();
  releaseDatabaseLeases();
  if (!formerConnectionName.isEmpty())
  {
    QSqlDatabase::removeDatabase(formerConnectionName);
  }
  m_databasePath = reboundPath;
  m_pathConfigurationError.clear();
  m_schemaMaintenanceStatus = {};
  initializeConnection();
  return true;
}

DatabaseManager::DirectoryIssuePage DatabaseManager::loadDirectoryIssuePageFromDatabase(
  const QSqlDatabase& db, const DirectoryIssuePageRequest& request)
{
  DirectoryIssuePage result;
  if (!db.isOpen())
  {
    result.errorMessage = QStringLiteral("The directory-issue database is not open.");
    return result;
  }
  if (!directoryIssueTableExists(db, &result.errorMessage))
  {
    return result;
  }

  const qint64 currentSessionId =
    resolveDirectoryIssueCurrentSession(db, request.currentSessionId, &result.errorMessage);
  if (currentSessionId < 0)
  {
    return result;
  }
  const QStringList& excludedScopes = request.enabledExcludedScopes;

  const int pageSize = std::clamp(request.pageSize, 1, 100);
  const QString normalizedScopeFilter = dedup::normalizePathForCompare(request.scopeLocator);
  const QString searchText = request.searchText.trimmed();
  const bool hasCursor = request.beforeLastSeenMs > 0 && request.beforeId > 0;

  // Keep the page query bounded at the SQL boundary.  The previous
  // implementation streamed the complete issue archive and applied every
  // filter in C++, which made a small page request scan an unbounded history
  // and could hold a WAL reader during shutdown.  Build the same predicates
  // for the count and page queries, then fetch only one page plus a sentinel.
  struct IssueQuerySpec final
  {
    QStringList predicates;
    QVector<QVariant> values;
  };
  const auto buildQuerySpec = [&](const bool includeCursor) {
    IssueQuerySpec spec;
    spec.predicates.push_back(
      intrinsicProtectedPathSqlClause(QStringLiteral("issue.directory_locator")));
    const auto addValue = [&spec](const QVariant& value) {
      spec.values.push_back(value);
      return QStringLiteral("?");
    };
    const auto normalizedLocatorExpression = [](const QString& expression) {
      return QStringLiteral("lower(replace(%1,char(92),'/'))").arg(expression);
    };
    const auto exclusionPredicate = [&]() {
      QStringList terms;
      terms.reserve(excludedScopes.size());
      for (const QString& excluded : excludedScopes)
      {
        terms.push_back(QStringLiteral(
          "(%1 = ? COLLATE NOCASE OR %1 LIKE ? ESCAPE '!' COLLATE NOCASE)")
          .arg(normalizedLocatorExpression(QStringLiteral("issue.directory_locator"))));
        const QString normalized = dedup::normalizePathForCompare(excluded);
        spec.values.push_back(normalized);
        spec.values.push_back(escapeSqlLikeWithBang(normalized) + QStringLiteral("/%"));
      }
      return terms;
    };

    if (request.sessionFilter == DirectoryIssueSessionFilter::Current)
    {
      spec.predicates.push_back(QStringLiteral("issue.session_id = %1").arg(addValue(currentSessionId)));
    }
    if (request.activityFilter == DirectoryIssueActivityFilter::Active)
    {
      spec.predicates.push_back(QStringLiteral("issue.session_id = %1").arg(addValue(currentSessionId)));
      spec.predicates.push_back(QStringLiteral("issue.resolution = 0"));
      const QStringList exclusions = exclusionPredicate();
      for (const QString& exclusion : exclusions)
      {
        spec.predicates.push_back(QStringLiteral("NOT %1").arg(exclusion));
      }
    }
    else if (request.activityFilter == DirectoryIssueActivityFilter::Excluded)
    {
      const QStringList exclusions = exclusionPredicate();
      if (exclusions.isEmpty())
      {
        // No configured exclusions can match an excluded-only request.
        spec.predicates.push_back(QStringLiteral("0"));
      }
      else
      {
        spec.predicates.push_back(QStringLiteral("(%1)").arg(exclusions.join(QStringLiteral(" OR "))));
      }
    }
    if (request.reasonCategory >= 0)
    {
      spec.predicates.push_back(
        QStringLiteral("issue.reason_category = %1").arg(addValue(request.reasonCategory)));
    }
    if (!normalizedScopeFilter.isEmpty())
    {
      spec.predicates.push_back(QStringLiteral("%1 = lower(replace(?,char(92),'/'))")
                                  .arg(normalizedLocatorExpression(QStringLiteral("issue.scope_locator"))));
      spec.values.push_back(normalizedScopeFilter);
    }
    if (!searchText.isEmpty())
    {
      const QString searchPattern = QStringLiteral("%") + escapeSqlLikeWithBang(searchText)
                                    + QStringLiteral("%");
      spec.predicates.push_back(QStringLiteral(
        "(issue.directory_locator LIKE ? ESCAPE '!' COLLATE NOCASE OR "
        "issue.scope_locator LIKE ? ESCAPE '!' COLLATE NOCASE OR "
        "issue.reason_text LIKE ? ESCAPE '!' COLLATE NOCASE)"));
      spec.values.push_back(searchPattern);
      spec.values.push_back(searchPattern);
      spec.values.push_back(searchPattern);
    }
    if (includeCursor && hasCursor)
    {
      spec.predicates.push_back(QStringLiteral(
        "(issue.last_seen_ms < ? OR "
        "(issue.last_seen_ms = ? AND issue.id < ?))"));
      spec.values.push_back(request.beforeLastSeenMs);
      spec.values.push_back(request.beforeLastSeenMs);
      spec.values.push_back(request.beforeId);
    }
    return spec;
  };

  const DatabaseManager::DirectoryIssueCounts counts =
    countDirectoryIssuesFromDatabase(db, currentSessionId, excludedScopes);
  if (!counts.errorMessage.isEmpty())
  {
    result.errorMessage = counts.errorMessage;
    return result;
  }
  result.totalHistoryCount = counts.totalHistoryCount;
  result.activeCount = counts.activeCount;

  const auto executeCount = [&](const IssueQuerySpec& spec, qint64* count) {
    QSqlQuery countQuery(db);
    if (!countQuery.prepare(
          QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues AS issue WHERE ")
          + spec.predicates.join(QStringLiteral(" AND "))))
    {
      result.errorMessage = countQuery.lastError().text();
      return false;
    }
    for (qsizetype index = 0; index < spec.values.size(); ++index)
    {
      countQuery.bindValue(index, spec.values.at(index));
    }
    if (!countQuery.exec() || !countQuery.next())
    {
      result.errorMessage = countQuery.lastError().text();
      if (result.errorMessage.isEmpty())
      {
        result.errorMessage = QStringLiteral("The directory-issue page count could not be loaded.");
      }
      return false;
    }
    *count = qMax<qint64>(0, countQuery.value(0).toLongLong());
    return true;
  };
  const IssueQuerySpec countSpec = buildQuerySpec(false);
  if (!executeCount(countSpec, &result.matchingCount))
  {
    return result;
  }

  const IssueQuerySpec pageSpec = buildQuerySpec(true);
  QSqlQuery query(db);
  query.setForwardOnly(true);
  if (!query.prepare(QStringLiteral(
                      "SELECT id, session_id, scope_ordinal, scope_path_key, directory_path_key, "
                      "scope_locator, directory_locator, reason_category, reason_text, "
                      "first_seen_ms, last_seen_ms, occurrence_count, failure_code, failure_operation, "
                      "native_error_domain, native_error, retry_count, last_retry_ms, resolution, resolved_ms, "
                      "failure_detail "
                      "FROM scan_directory_issues AS issue WHERE ")
                    + pageSpec.predicates.join(QStringLiteral(" AND "))
                    + QStringLiteral(" ORDER BY issue.last_seen_ms DESC, issue.id DESC LIMIT ?")))
  {
    result.errorMessage = query.lastError().text();
    return result;
  }
  int bindIndex = 0;
  for (const QVariant& value : pageSpec.values)
  {
    query.bindValue(bindIndex++, value);
  }
  query.bindValue(bindIndex, pageSize + 1);
  if (!query.exec())
  {
    result.errorMessage = query.lastError().text();
    return result;
  }

  while (query.next())
  {
    DirectoryIssueRecord record;
    if (!readDirectoryIssueRecord(query, &record))
    {
      result.errorMessage = QStringLiteral("The directory-issue archive contains an invalid row.");
      result.rows.clear();
      return result;
    }
    record.excluded = isDirectoryIssueExcluded(record.directoryLocator, excludedScopes);
    if (result.rows.size() < pageSize)
    {
      result.rows.push_back(std::move(record));
    }
    else
    {
      result.hasMore = true;
      break;
    }
  }
  if (!result.rows.isEmpty())
  {
    result.nextLastSeenMs = result.rows.constLast().lastSeenMs;
    result.nextId = result.rows.constLast().id;
  }
  return result;
}

DatabaseManager::DirectoryIssuePage DatabaseManager::loadDirectoryIssuePageFromPath(
  const QString& databasePath, const DirectoryIssuePageRequest& request)
{
  DirectoryIssuePage result;
  const QString absolutePath = QFileInfo(databasePath).absoluteFilePath();
  if (absolutePath.isEmpty() || !QFileInfo::exists(absolutePath))
  {
    result.errorMessage = QStringLiteral("The directory-issue database does not exist.");
    return result;
  }

  const QString connectionName =
    QStringLiteral("directory_issues_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  {
    QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
    database.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
    database.setDatabaseName(absolutePath);
    if (!database.open())
    {
      result.errorMessage = database.lastError().text();
    }
    else if (!dedup::enableAndVerifyForeignKeys(database, &result.errorMessage))
    {
      database.close();
    }
    else
    {
      QSqlQuery busyTimeout(database);
      static_cast<void>(busyTimeout.exec(QStringLiteral("PRAGMA busy_timeout = 250")));
      result = loadDirectoryIssuePageFromDatabase(database, request);
      database.close();
    }
  }
  QSqlDatabase::removeDatabase(connectionName);
  return result;
}

DatabaseManager::DirectoryIssueCounts DatabaseManager::countDirectoryIssuesFromDatabase(
  const QSqlDatabase& db,
  const qint64 requestedSessionId,
  const QStringList& enabledExcludedScopes,
  const bool includeHistory)
{
  DirectoryIssueCounts result;
  result.historyCountIncluded = includeHistory;
  if (!db.isOpen())
  {
    result.errorMessage = QStringLiteral("The directory-issue database is not open.");
    return result;
  }
  if (!directoryIssueTableExists(db, &result.errorMessage))
  {
    return result;
  }

  const qint64 currentSessionId =
    resolveDirectoryIssueCurrentSession(db, requestedSessionId, &result.errorMessage);
  if (currentSessionId < 0)
  {
    return result;
  }

  QStringList normalizedExclusions;
  normalizedExclusions.reserve(enabledExcludedScopes.size());
  for (const QString& exclusion : enabledExcludedScopes)
  {
    const QString normalized = dedup::normalizePathForCompare(exclusion);
    if (!normalized.isEmpty() && !normalizedExclusions.contains(normalized))
    {
      normalizedExclusions.push_back(normalized);
    }
  }

  QStringList exclusionClauses;
  exclusionClauses.reserve(normalizedExclusions.size());
  for ([[maybe_unused]] const QString& exclusion : std::as_const(normalizedExclusions))
  {
    exclusionClauses.push_back(QStringLiteral(
      "(replace(issue.directory_locator, '\\', '/') = ? COLLATE NOCASE OR "
      "replace(issue.directory_locator, '\\', '/') LIKE ? ESCAPE '!' COLLATE NOCASE)"));
  }

  QString activeSql = QStringLiteral(
    "SELECT COUNT(*) FROM scan_directory_issues AS issue "
    "WHERE issue.session_id = ? AND issue.resolution = 0 AND ")
                    + intrinsicProtectedPathSqlClause(QStringLiteral("issue.directory_locator"));
  if (!exclusionClauses.isEmpty())
  {
    activeSql += QStringLiteral(" AND NOT (%1)").arg(exclusionClauses.join(QStringLiteral(" OR ")));
  }
  QSqlQuery activeQuery(db);
  if (!activeQuery.prepare(activeSql))
  {
    result.errorMessage = activeQuery.lastError().text();
    return result;
  }
  int bindIndex = 0;
  activeQuery.bindValue(bindIndex++, currentSessionId);
  for (const QString& exclusion : std::as_const(normalizedExclusions))
  {
    activeQuery.bindValue(bindIndex++, exclusion);
    activeQuery.bindValue(
      bindIndex++, escapeSqlLikeWithBang(exclusion) + QStringLiteral("/%"));
  }
  if (!activeQuery.exec() || !activeQuery.next())
  {
    result.errorMessage = activeQuery.lastError().text();
    if (result.errorMessage.isEmpty())
    {
      result.errorMessage = QStringLiteral("The active directory-issue count could not be loaded.");
    }
    return result;
  }
  result.activeCount = qMax<qint64>(0, activeQuery.value(0).toLongLong());

  // The active badge is refreshed frequently, including during a scan.  Do
  // not make every such refresh walk the entire historical issue archive and
  // evaluate the intrinsic-root policy expression for every row.  The dialog
  // page path requests the exact history total when it is visible.
  if (!includeHistory)
  {
    return result;
  }

  QSqlQuery historyQuery(db);
  if (!historyQuery.exec(
        QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues AS issue WHERE ")
        + intrinsicProtectedPathSqlClause(QStringLiteral("issue.directory_locator")))
      || !historyQuery.next())
  {
    result.errorMessage = historyQuery.lastError().text();
    if (result.errorMessage.isEmpty())
    {
      result.errorMessage = QStringLiteral("The directory-issue history count could not be loaded.");
    }
    return result;
  }
  result.totalHistoryCount = qMax<qint64>(0, historyQuery.value(0).toLongLong());
  return result;
}

DatabaseManager::DirectoryIssueCounts DatabaseManager::countDirectoryIssuesFromPath(
  const QString& databasePath,
  const qint64 currentSessionId,
  const QStringList& enabledExcludedScopes,
  const bool includeHistory)
{
  DirectoryIssueCounts result;
  const QString absolutePath = QFileInfo(databasePath).absoluteFilePath();
  if (absolutePath.isEmpty() || !QFileInfo::exists(absolutePath))
  {
    result.errorMessage = QStringLiteral("The directory-issue database does not exist.");
    return result;
  }

  const QString connectionName =
    QStringLiteral("directory_issue_aggregate_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  {
    QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
    database.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
    database.setDatabaseName(absolutePath);
    if (!database.open())
    {
      result.errorMessage = database.lastError().text();
    }
    else if (!dedup::enableAndVerifyForeignKeys(database, &result.errorMessage))
    {
      database.close();
    }
    else
    {
      QSqlQuery busyTimeout(database);
      static_cast<void>(busyTimeout.exec(QStringLiteral("PRAGMA busy_timeout = 250")));
      result = countDirectoryIssuesFromDatabase(
        database, currentSessionId, enabledExcludedScopes, includeHistory);
      database.close();
    }
  }
  QSqlDatabase::removeDatabase(connectionName);
  return result;
}

std::optional<DatabaseManager::DirectoryIssueRecord>
  DatabaseManager::loadDirectoryIssueByIdFromDatabase(
    const QSqlDatabase& db,
    const qint64 issueId,
    QString* errorMessage,
    const QStringList& enabledExcludedScopes)
{
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  if (!db.isOpen() || issueId <= 0)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("The directory-issue identifier is invalid.");
    }
    return std::nullopt;
  }
  if (!directoryIssueTableExists(db, errorMessage))
  {
    return std::nullopt;
  }

  QSqlQuery query(db);
  query.prepare(QStringLiteral(
    "SELECT id, session_id, scope_ordinal, scope_path_key, directory_path_key, "
    "scope_locator, directory_locator, reason_category, reason_text, "
    "first_seen_ms, last_seen_ms, occurrence_count, failure_code, failure_operation, "
    "native_error_domain, native_error, retry_count, last_retry_ms, resolution, resolved_ms, "
    "failure_detail "
    "FROM scan_directory_issues AS issue WHERE issue.id = ? AND ")
                + intrinsicProtectedPathSqlClause(QStringLiteral("issue.directory_locator")));
  query.bindValue(0, issueId);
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

  DirectoryIssueRecord record;
  if (!readDirectoryIssueRecord(query, &record))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("The directory-issue archive contains an invalid row.");
    }
    return std::nullopt;
  }
  record.excluded = isDirectoryIssueExcluded(record.directoryLocator, enabledExcludedScopes);
  return record;
}

std::optional<DatabaseManager::DirectoryIssueRecord>
  DatabaseManager::loadDirectoryIssueByIdFromPath(
    const QString& databasePath,
    const qint64 issueId,
    QString* errorMessage,
    const QStringList& enabledExcludedScopes)
{
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  std::optional<DirectoryIssueRecord> result;
  const QString absolutePath = QFileInfo(databasePath).absoluteFilePath();
  if (absolutePath.isEmpty() || !QFileInfo::exists(absolutePath))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("The directory-issue database does not exist.");
    }
    return result;
  }

  const QString connectionName =
    QStringLiteral("directory_issue_lookup_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  {
    QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
    database.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
    database.setDatabaseName(absolutePath);
    if (!database.open())
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = database.lastError().text();
      }
    }
    else if (!dedup::enableAndVerifyForeignKeys(database, errorMessage))
    {
      database.close();
    }
    else
    {
      QSqlQuery busyTimeout(database);
      static_cast<void>(busyTimeout.exec(QStringLiteral("PRAGMA busy_timeout = 250")));
      result = loadDirectoryIssueByIdFromDatabase(
        database, issueId, errorMessage, enabledExcludedScopes);
      database.close();
    }
  }
  QSqlDatabase::removeDatabase(connectionName);
  return result;
}

qint64 DatabaseManager::countActiveDirectoryIssueDescendantsFromDatabase(
  const QSqlDatabase& db,
  const QString& parentLocator,
  const qint64 currentSessionId,
  QString* errorMessage,
  const QStringList& enabledExcludedScopes)
{
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  if (!db.isOpen() || dedup::normalizePathForCompare(parentLocator).isEmpty())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("The directory-issue scope is invalid.");
    }
    return -1;
  }
  if (!directoryIssueTableExists(db, errorMessage))
  {
    return -1;
  }
  const qint64 resolvedSessionId =
    resolveDirectoryIssueCurrentSession(db, currentSessionId, errorMessage);
  if (resolvedSessionId < 0)
  {
    return -1;
  }
  QSqlQuery query(db);
  query.setForwardOnly(true);
  query.prepare(
    QStringLiteral(
      "SELECT directory_locator FROM scan_directory_issues "
      "WHERE session_id = ? AND resolution = 0 AND ")
      + intrinsicProtectedPathSqlClause(QStringLiteral("scan_directory_issues.directory_locator")));
  query.bindValue(0, resolvedSessionId);
  if (!query.exec())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = query.lastError().text();
    }
    return -1;
  }
  qint64 count = 0;
  while (query.next())
  {
    const QString locator = query.value(0).toString();
    // Keep a policy check after the SQL filter as a defense-in-depth measure
    // for non-canonical spellings and future policy revisions.
    if (dedup::isIntrinsicProtectedRootPath(locator.toStdWString()))
    {
      continue;
    }
    if (
      dedup::pathContains(parentLocator, locator)
      && !isDirectoryIssueExcluded(locator, enabledExcludedScopes))
    {
      ++count;
    }
  }
  return count;
}

qint64 DatabaseManager::countActiveDirectoryIssueDescendantsFromPath(
  const QString& databasePath,
  const QString& parentLocator,
  const qint64 currentSessionId,
  QString* errorMessage,
  const QStringList& enabledExcludedScopes)
{
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  qint64 result = -1;
  const QString absolutePath = QFileInfo(databasePath).absoluteFilePath();
  const QString connectionName =
    QStringLiteral("directory_issue_count_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  {
    QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
    database.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
    database.setDatabaseName(absolutePath);
    if (!database.open())
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = database.lastError().text();
      }
    }
    else if (!dedup::enableAndVerifyForeignKeys(database, errorMessage))
    {
      database.close();
    }
    else
    {
      QSqlQuery busyTimeout(database);
      static_cast<void>(busyTimeout.exec(QStringLiteral("PRAGMA busy_timeout = 250")));
      result = countActiveDirectoryIssueDescendantsFromDatabase(
        database, parentLocator, currentSessionId, errorMessage, enabledExcludedScopes);
      database.close();
    }
  }
  QSqlDatabase::removeDatabase(connectionName);
  return result;
}

bool DatabaseManager::clearDirectoryIssueHistoryFromDatabase(
  QSqlDatabase& db,
  QString* errorMessage,
  const bool manageTransaction,
  const qint64 currentSessionId,
  const QStringList& enabledExcludedScopes,
  const std::atomic_bool* cancelToken)
{
  constexpr qsizetype kDeleteBatchSize = 500;
  const QString cancellationMessage =
    QStringLiteral("Directory-issue history clear was cancelled.");
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  if (!db.isOpen() || !directoryIssueTableExists(db, errorMessage))
  {
    return false;
  }

  const auto cancellationRequested = [&]() {
    return cancelToken != nullptr && cancelToken->load(std::memory_order_acquire);
  };
  if (manageTransaction && !db.transaction())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = db.lastError().text();
    }
    return false;
  }
  auto fail = [&](const QString& message) {
    if (manageTransaction)
    {
      db.rollback();
    }
    if (errorMessage != nullptr)
    {
      *errorMessage = message;
    }
    return false;
  };

  // Cancellation is checked before every bounded SQL unit.  When this
  // function owns the transaction, fail() rolls the complete clear back so a
  // user never observes a partially-cleared issue archive.  When a caller
  // owns the transaction, returning false leaves the caller's transaction in
  // charge of the rollback decision, as with other DatabaseManager helpers.
  if (cancellationRequested())
  {
    return fail(cancellationMessage);
  }

  const qint64 resolvedSessionId =
    resolveDirectoryIssueCurrentSession(db, currentSessionId, errorMessage);
  if (resolvedSessionId < 0)
  {
    if (manageTransaction)
    {
      db.rollback();
    }
    return false;
  }

  // Do not issue one unbounded DELETE over the archive.  Apart from making a
  // large history clear monopolize the writer, that would leave no safe point
  // at which a cancellation request could be honoured.  Select and delete a
  // bounded row-id prefix in the same transaction instead.
  const auto deleteRowsMatching = [&](const QString& predicate, const QVariantList& values) {
    while (true)
    {
      if (cancellationRequested())
      {
        return fail(cancellationMessage);
      }

      QSqlQuery ids(db);
      if (!ids.prepare(
            QStringLiteral("SELECT id FROM scan_directory_issues WHERE %1 "
                           "ORDER BY id LIMIT ?")
              .arg(predicate)))
      {
        return fail(ids.lastError().text());
      }
      int bindIndex = 0;
      for (const QVariant& value : values)
      {
        ids.bindValue(bindIndex++, value);
      }
      ids.bindValue(bindIndex, kDeleteBatchSize);
      if (!ids.exec())
      {
        return fail(ids.lastError().text());
      }

      QVector<qint64> rowIds;
      rowIds.reserve(kDeleteBatchSize);
      while (ids.next())
      {
        rowIds.push_back(ids.value(0).toLongLong());
      }
      if (ids.lastError().isValid())
      {
        return fail(ids.lastError().text());
      }
      ids.finish();
      if (rowIds.isEmpty())
      {
        if (cancellationRequested())
        {
          return fail(cancellationMessage);
        }
        return true;
      }

      QSqlQuery deleteRow(db);
      if (!deleteRow.prepare(QStringLiteral("DELETE FROM scan_directory_issues WHERE id = ?")))
      {
        return fail(deleteRow.lastError().text());
      }
      for (const qint64 rowId : rowIds)
      {
        if (cancellationRequested())
        {
          return fail(cancellationMessage);
        }
        deleteRow.bindValue(0, rowId);
        if (!deleteRow.exec())
        {
          return fail(deleteRow.lastError().text());
        }
        deleteRow.finish();
      }
    }
  };

  QString historyPredicate;
  QVariantList historyValues;
  if (resolvedSessionId > 0)
  {
    historyPredicate = QStringLiteral(
      "session_id <> ? OR (session_id = ? AND resolution <> 0)");
    historyValues.push_back(resolvedSessionId);
    historyValues.push_back(resolvedSessionId);
  }
  else
  {
    historyPredicate = QStringLiteral("1");
  }
  if (!deleteRowsMatching(historyPredicate, historyValues))
  {
    return false;
  }

  if (resolvedSessionId > 0)
  {
    if (!enabledExcludedScopes.isEmpty())
    {
      // Walk the surviving current-session rows by id.  Keyset pagination is
      // important here: deleting excluded rows must not cause OFFSET-based
      // pages to skip the next row, while non-excluded rows must not make the
      // first batch repeat forever.
      qint64 lastExaminedId = 0;
      while (true)
      {
        if (cancellationRequested())
        {
          return fail(cancellationMessage);
        }

        QSqlQuery currentIssues(db);
        if (!currentIssues.prepare(QStringLiteral(
              "SELECT id, directory_locator FROM scan_directory_issues "
              "WHERE session_id = ? AND id > ? ORDER BY id LIMIT ?")))
        {
          return fail(currentIssues.lastError().text());
        }
        currentIssues.bindValue(0, resolvedSessionId);
        currentIssues.bindValue(1, lastExaminedId);
        currentIssues.bindValue(2, kDeleteBatchSize);
        if (!currentIssues.exec())
        {
          return fail(currentIssues.lastError().text());
        }

        QVector<qint64> excludedIssueIds;
        qsizetype rowsExamined = 0;
        while (currentIssues.next())
        {
          ++rowsExamined;
          lastExaminedId = currentIssues.value(0).toLongLong();
          if (isDirectoryIssueExcluded(
                currentIssues.value(1).toString(), enabledExcludedScopes))
          {
            excludedIssueIds.push_back(lastExaminedId);
          }
        }
        if (currentIssues.lastError().isValid())
        {
          return fail(currentIssues.lastError().text());
        }
        currentIssues.finish();
        if (rowsExamined == 0)
        {
          if (cancellationRequested())
          {
            return fail(cancellationMessage);
          }
          break;
        }

        QSqlQuery deleteExcluded(db);
        if (!deleteExcluded.prepare(
              QStringLiteral("DELETE FROM scan_directory_issues WHERE id = ?")))
        {
          return fail(deleteExcluded.lastError().text());
        }
        for (const qint64 issueId : excludedIssueIds)
        {
          if (cancellationRequested())
          {
            return fail(cancellationMessage);
          }
          deleteExcluded.bindValue(0, issueId);
          if (!deleteExcluded.exec())
          {
            return fail(deleteExcluded.lastError().text());
          }
          deleteExcluded.finish();
        }

        // If all rows in the page were non-excluded, lastExaminedId still
        // advanced and the next iteration will terminate cleanly with an
        // empty page.  Do not use QSqlQuery::size() here: SQLite drivers are
        // allowed to report -1 for a forward-only result.
      }
    }
  }
  if (cancellationRequested())
  {
    return fail(cancellationMessage);
  }
  if (manageTransaction && !db.commit())
  {
    return fail(db.lastError().text());
  }
  return true;
}
