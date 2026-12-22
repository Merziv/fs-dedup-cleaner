#include "DuplicateQueryService.h"

#include "DatabaseManager.h"
#include "DatabaseStorageLocation.h"
#include "IntrinsicPathPolicy.h"
#include "Diagnostics.h"
#include "PathUtils.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDateTime>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDataStream>
#include <QtCore/QScopeGuard>
#include <QtCore/QDebug>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QSet>
#include <QtCore/QStandardPaths>
#include <QtCore/QUuid>
#include <QtCore/QUrl>
#include <QtSql/QSqlDatabase>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <limits>
#include <utility>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace {

constexpr auto kGroupsManifestPrefix = "fs-dedup-groups-manifest-";
constexpr auto kLocationManifestPrefix = "fs-dedup-location-manifest-";
constexpr auto kLocationManifestSuffix = ".sqlite";
constexpr qint64 kMissingTimestampSortValue = std::numeric_limits<qint64>::max();

QString parentPathFromFilePath(const QString& path)
{
  const qsizetype separator = qMax(path.lastIndexOf(QLatin1Char('/')), path.lastIndexOf(QLatin1Char('\\')));
  if (separator < 0)
  {
    return {};
  }
  if (separator == 0)
  {
    return path.left(1);
  }
  if (separator == 2 && path.size() > 2 && path.at(1) == QLatin1Char(':'))
  {
    return path.left(3);
  }
  return QDir::cleanPath(path.left(separator));
}

QString fileNameFromFilePath(const QString& path)
{
  const qsizetype separator = qMax(path.lastIndexOf(QLatin1Char('/')), path.lastIndexOf(QLatin1Char('\\')));
  return separator < 0 ? path : path.mid(separator + 1);
}

qint64 sortableTimestamp(const qint64 value)
{
  return value > 0 ? value : kMissingTimestampSortValue;
}

// What the unified Both summary filters on; every summary key and file name
// hashes scopes and exclusions (ignoring MediaMode, which filters at query time).
QByteArray summaryViewBytes(
  const QStringList& scopes, const QStringList& excludedScopes)
{
  QByteArray bytes;
  QDataStream stream(&bytes, QIODevice::WriteOnly);
  const std::string_view policyVersion = dedup::intrinsicPathPolicyVersionTag();
  stream << static_cast<int>(dedup::MediaMode::Both) << scopes << excludedScopes
         << dedup::intrinsicPathPolicyCompatibilityIdentity()
         << QByteArray(policyVersion.data(), static_cast<qsizetype>(policyVersion.size()));
  return bytes;
}

// snapshotState caches the source identity and availability rows read in the
// current snapshot, so keys derived inside one transaction read them once.
QString groupsSummaryKey(
  const DuplicateQueryService::GroupsRequest& request, const QSqlDatabase& database,
  const bool ownSnapshot = true, QByteArray* snapshotState = nullptr)
{
  QByteArray state = snapshotState != nullptr ? *snapshotState : QByteArray();
  if (state.isEmpty())
  {
    QSqlQuery snapshot(database);
    if (ownSnapshot && !snapshot.exec(QStringLiteral("BEGIN")))
      return {};
    const auto releaseSnapshot = qScopeGuard([&]() {
      if (ownSnapshot)
        snapshot.exec(QStringLiteral("ROLLBACK"));
    });
    const auto identity = dedup::DatabaseStorageManifest::capturePhysicalIdentity(request.databasePath, false);
    if (!identity)
      return {};
    QDataStream stream(&state, QIODevice::WriteOnly);
    stream << QDir::cleanPath(request.databasePath) << identity->volumeSerial << identity->fileId;
    // Availability can hide whole scopes without a file publication, so it stays
    // in the key. Findings are per-file and their writers report the affected
    // groups, which are patched instead of rebuilt.
    bool sweepsPresent = false;
    {
      QSqlQuery query(database);
      if (!query.exec(QStringLiteral(
            "SELECT 1 FROM sqlite_schema WHERE type='table' AND name='cache_validation_sweeps'")))
        return {};
      sweepsPresent = query.next();
    }
    if (sweepsPresent)
    {
      stream << QStringLiteral("cache_validation_sweeps");
      QSqlQuery unavailableCheck(database);
      if (!unavailableCheck.exec(QStringLiteral(
            "SELECT EXISTS(SELECT 1 FROM cache_validation_sweeps WHERE availability = 2)"))
          || !unavailableCheck.next())
        return {};
      if (unavailableCheck.value(0).toInt() != 0)
      {
        QSqlQuery query(database);
        query.setForwardOnly(true);
        if (!query.exec(QStringLiteral(
              "SELECT scope_path_key,availability FROM cache_validation_sweeps "
              "WHERE availability IN (1,2) ORDER BY scope_path_key")))
          return {};
        while (query.next())
          stream << query.value(0).toByteArray() << query.value(1).toInt();
        if (query.lastError().isValid())
          return {};
      }
    }
    if (snapshotState != nullptr)
      *snapshotState = state;
  }
  // Data epoch and result generation bumps are always followed by a summary
  // revision bump, so the revision alone versions the source data.
  QByteArray bytes;
  QDataStream stream(&bytes, QIODevice::WriteOnly);
  stream << QStringLiteral("duplicate-groups-summary-v3") << request.groupsSummaryRevision
         << summaryViewBytes(request.scopes, request.excludedScopes);
  const QByteArray viewIdentity = QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex();
  const QString key = QString::fromLatin1(
    QCryptographicHash::hash(bytes + state, QCryptographicHash::Sha256).toHex());
  qCInfo(dedup::diagnostics::database) << "Duplicate group summary identity"
    << viewIdentity << key << "own_snapshot=" << ownSnapshot;
  return key;
}

// Another session may adopt a file only when the view key matches exactly (the
// unified Both scope view, not its media filter or sort; the source identity
// and sweeps read in snapshotState; the results lineage; the summary SQL with
// its bound patterns) and its stored revision is this one or chains to it
// through the logged Recycle Bin prunes; every other covered write is unlogged,
// breaks the chain and forces a rebuild.
DatabaseManager::GroupsSummaryStamp groupsSummaryStamp(
  const DuplicateQueryService::GroupsRequest& request, const QSqlDatabase& database,
  const QByteArray& snapshotState)
{
  const auto revision = dedup::readResultsRevisionState(database);
  if (!revision || snapshotState.isEmpty())
    return {};
  QByteArray bytes;
  QDataStream stream(&bytes, QIODevice::WriteOnly);
  stream << QStringLiteral("duplicate-groups-durable-v2")
         << summaryViewBytes(request.scopes, request.excludedScopes) << snapshotState
         << revision->lineage
         << DatabaseManager::duplicateGroupsSummaryFingerprint(
              database, dedup::MediaMode::Both, request.scopes, request.excludedScopes);
  DatabaseManager::GroupsSummaryStamp stamp;
  stamp.viewKey = QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
  stamp.revision = revision->revision;
  // Same snapshot as the token: a link committed after it can never be read here.
  stamp.links = DatabaseManager::readResultsRevisionLinks(database);
  return stamp;
}

QString locationManifestPath()
{
  QString directory = QStandardPaths::writableLocation(QStandardPaths::TempLocation);
  if (directory.isEmpty())
  {
    directory = QDir::tempPath();
  }
  return QDir(directory).filePath(
    QString::fromLatin1(kLocationManifestPrefix)
    + QString::number(QCoreApplication::applicationPid()) + QLatin1Char('-')
    + QUuid::createUuid().toString(QUuid::Id128) + QString::fromLatin1(kLocationManifestSuffix));
}

bool execManifestSql(QSqlDatabase& database, const QString& sql, QString* errorMessage)
{
  QSqlQuery query(database);
  if (query.exec(sql))
  {
    return true;
  }
  if (errorMessage != nullptr)
  {
    *errorMessage = query.lastError().text();
  }
  return false;
}

bool processIsStillRunning(const qint64 processId)
{
  if (processId <= 0)
  {
    return false;
  }
#ifdef Q_OS_WIN
  const HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(processId));
  if (process == nullptr)
  {
    return GetLastError() == ERROR_ACCESS_DENIED;
  }
  const DWORD waitResult = WaitForSingleObject(process, 0);
  CloseHandle(process);
  return waitResult == WAIT_TIMEOUT;
#else
  return processId == QCoreApplication::applicationPid();
#endif
}

dedup::OperationError queryError(
  const dedup::OperationContext& context,
  const dedup::OperationErrorCode code,
  QString message,
  const bool retryable)
{
  return dedup::OperationError{
    dedup::OperationErrorDomain::Database,
    code,
    context.operationId,
    std::move(message),
    retryable};
}

void closeConnection(QSqlDatabase* database, const QString& connectionName)
{
  if (database == nullptr)
  {
    return;
  }
  if (database->isOpen())
  {
    database->close();
  }
  *database = QSqlDatabase();
  QSqlDatabase::removeDatabase(connectionName);
}

bool configureConnection(
  QSqlDatabase* database,
  const QString& databasePath,
  const QString& connectionPrefix,
  const dedup::OperationContext& context,
  QString* connectionName,
  dedup::OperationError* error,
  const bool enforceForeignKeys,
  const bool allowSummaryAttachment = false)
{
  if (database == nullptr || connectionName == nullptr || error == nullptr)
  {
    return false;
  }
  if (databasePath.isEmpty())
  {
    *error = queryError(
      context,
      dedup::OperationErrorCode::InvalidInput,
      QStringLiteral("Database path is empty."),
      false);
    return false;
  }
  *connectionName = connectionPrefix + QUuid::createUuid().toString(QUuid::Id128);
  *database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), *connectionName);
  // URI mode=ro protects the source while allowing a writable disposable
  // attachment. SQLITE_OPEN_READONLY would also make that attachment read-only.
  database->setDatabaseName(allowSummaryAttachment
    ? QString::fromUtf8(QUrl::fromLocalFile(databasePath).toEncoded()) + QStringLiteral("?mode=ro")
    : databasePath);
  database->setConnectOptions(allowSummaryAttachment
    ? QStringLiteral("QSQLITE_OPEN_URI")
    : QStringLiteral("QSQLITE_OPEN_READONLY"));
  if (!database->open())
  {
    *error = queryError(
      context, dedup::OperationErrorCode::OpenFailed, database->lastError().text(), true);
    closeConnection(database, *connectionName);
    return false;
  }
  if (enforceForeignKeys)
  {
    QString foreignKeyError;
    if (!dedup::enableAndVerifyForeignKeys(*database, &foreignKeyError))
    {
      *error = queryError(
        context,
        dedup::OperationErrorCode::OpenFailed,
        foreignKeyError.isEmpty()
          ? QStringLiteral("SQLite foreign-key enforcement could not be enabled.")
          : std::move(foreignKeyError),
        true);
      closeConnection(database, *connectionName);
      return false;
    }
  }
  QSqlQuery pragma(*database);
  static_cast<void>(pragma.exec(QStringLiteral("PRAGMA busy_timeout = 100")));
  static_cast<void>(pragma.exec(QStringLiteral("PRAGMA query_only = ON")));
  return true;
}

// One loadGroups call; a step returning true has finished the result and closed the connection.
struct GroupsLoad final
{
  using GroupsRequest = DuplicateQueryService::GroupsRequest;

  const GroupsRequest& request;
  DuplicateQueryService::GroupsResult& result;
  QString connectionName;
  QSqlDatabase database;
  QElapsedTimer elapsed;
  qint64 keyMs = 0;
  qint64 readMs = 0;
  qint64 directMs = -1;
  QStringList phases;
  QString cacheKey;

  QString phaseTimings() const
  {
    QStringList all{QStringLiteral("key=%1").arg(keyMs)};
    all += phases;
    all << QStringLiteral("read=%1").arg(readMs);
    if (directMs >= 0)
      all << QStringLiteral("direct=%1").arg(directMs);
    // The helper protocol caps this diagnostic at 512 characters.
    return all.join(QLatin1Char(' ')).left(512);
  }

  QString summaryKey(const GroupsRequest& keyRequest, const bool ownSnapshot, QByteArray* snapshotState)
  {
    QElapsedTimer timer;
    timer.start();
    const QString key = groupsSummaryKey(keyRequest, database, ownSnapshot, snapshotState);
    keyMs += timer.elapsed();
    return key;
  }

  bool readSummary()
  {
    // A journal may still roll the file back, which only a read-write attach can do.
    if (cacheKey.isEmpty() || !QFileInfo(request.groupsSummaryPath).isFile()
        || QFileInfo::exists(request.groupsSummaryPath + QStringLiteral("-journal")))
      return false;
    QElapsedTimer readTimer;
    readTimer.start();
    const auto addReadTime = qScopeGuard([&]() { readMs += readTimer.elapsed(); });
    QString name;
    QSqlDatabase summary;
    dedup::OperationError summaryError;
    if (!configureConnection(&summary, request.groupsSummaryPath, QStringLiteral("db_groups_summary_"),
                             request.context, &name, &summaryError, false))
      return false;
    bool valid = false;
    {
      QSqlQuery meta(summary);
      if (meta.exec(QStringLiteral(
            "SELECT schema_version,cache_key,total_count,"
            "total_group_count,total_reclaimable_bytes,"
            "photo_group_count,photo_reclaimable_bytes,"
            "video_group_count,video_reclaimable_bytes,"
            "high_copy_group_count,high_copy_reclaimable_bytes "
            "FROM summary_meta"))
          && meta.next()
          && meta.value(0).toInt() == DatabaseManager::kGroupsSummaryMetaSchemaVersion
          && meta.value(1).toString() == cacheKey && meta.value(2).toLongLong() >= 0)
      {
        DuplicateQueryService::OverviewMetrics metrics;
        const qint64 legacyTotal = meta.value(2).toLongLong();
        metrics.totalGroupCount = meta.value(3).toLongLong();
        metrics.totalReclaimableBytes = meta.value(4).toLongLong();
        metrics.photoGroupCount = meta.value(5).toLongLong();
        metrics.photoReclaimableBytes = meta.value(6).toLongLong();
        metrics.videoGroupCount = meta.value(7).toLongLong();
        metrics.videoReclaimableBytes = meta.value(8).toLongLong();
        metrics.highCopyGroupCount = meta.value(9).toLongLong();
        metrics.highCopyReclaimableBytes = meta.value(10).toLongLong();
        const bool countsValid =
          metrics.totalGroupCount == legacyTotal && metrics.totalReclaimableBytes >= 0
          && metrics.photoGroupCount >= 0 && metrics.photoGroupCount <= metrics.totalGroupCount
          && metrics.photoReclaimableBytes >= 0
          && metrics.videoGroupCount >= 0 && metrics.videoGroupCount <= metrics.totalGroupCount
          && metrics.videoReclaimableBytes >= 0
          && metrics.highCopyGroupCount >= 0
          && metrics.highCopyGroupCount <= metrics.totalGroupCount
          && metrics.highCopyReclaimableBytes >= 0
          && !meta.next();
        if (countsValid)
        {
          metrics.valid = true;
          result.overviewMetrics = metrics;
          result.totalGroupCount =
            request.mediaMode == dedup::MediaMode::Photos
              ? metrics.photoGroupCount
              : request.mediaMode == dedup::MediaMode::Videos
                  ? metrics.videoGroupCount
                  : metrics.totalGroupCount;
          valid = true;
        }
      }
      if (valid)
      {
        if (request.beforeSummaryReadForTesting)
          request.beforeSummaryReadForTesting();
        QString failure;
        result.groups = DatabaseManager::loadDuplicateGroupsSummaryFromDatabase(
          summary, request.maxGroups, request.offsetGroups, request.groupSort,
          &failure, request.context.cancellationToken.get(), request.minimumCopies,
          &result.matchingGroupCount, request.mediaMode, request.searchQuery);
        result.cancelled = request.context.cancellationRequested();
        valid = failure.isEmpty() && !result.cancelled;
      }
      else if (request.context.cancellationRequested())
      {
        result.cancelled = true;
      }
    }
    closeConnection(&summary, name);
    if (valid)
    {
      result.groupsSummaryPath = request.groupsSummaryPath;
      result.totalGroupCountKnown = true;
    }
    else
    {
      result.groups.clear();
      result.totalGroupCount = 0;
      result.matchingGroupCount = 0;
      result.totalGroupCountKnown = false;
      result.overviewMetrics = {};
    }
    return valid;
  }

  // The file already carries the current key.
  bool serveSummary()
  {
    if (!readSummary())
      return false;
    closeConnection(&database, connectionName);
    result.groupsSummaryCacheHit = true;
    result.groupsLoadPhaseTimings = phaseTimings();
    // The completed summary is immutable. Cancelling a page read must not
    // discard it when the next request only changes the minimum copy count.
    qCInfo(dedup::diagnostics::database) << "Duplicate group summary cache hit" << result.groups.size()
                                         << "in" << elapsed.elapsed() << "ms";
    return true;
  }

  bool reuseSummary()
  {
    if (cacheKey.isEmpty() || !QFileInfo(request.groupsSummaryPath).isFile()
        || request.context.cancellationRequested())
      return false;
    // Adopt a file whose durable stamp matches or chains to the current token
    // (recomputing the logged groups), or recompute only a small, known change
    // set. Any mismatch leaves the summary unchanged and the build below replaces it.
    const bool patchRequested = request.groupsSummaryPatchBaseRevision != 0
                                && request.groupsSummaryPatchBaseRevision < request.groupsSummaryRevision
                                && !request.groupsSummaryPatchGroupKeys.isEmpty();
    GroupsRequest baseRequest = request;
    baseRequest.groupsSummaryRevision = request.groupsSummaryPatchBaseRevision;
    QElapsedTimer reuseTimer;
    reuseTimer.start();
    QString reuseMessage;
    // The keys and the stamp describe the reuse transaction's snapshot and share its reads.
    QByteArray reuseSnapshot;
    const bool reused = DatabaseManager::patchDuplicateGroupsSummaryInDatabase(
      database, request.groupsSummaryPath,
      [&]() { return summaryKey(baseRequest, false, &reuseSnapshot); },
      [&]() {
        const QString key = summaryKey(request, false, &reuseSnapshot);
        if (!key.isEmpty())
          cacheKey = key;
        return key;
      },
      patchRequested ? request.groupsSummaryPatchGroupKeys : QStringList(), dedup::MediaMode::Both,
      request.scopes, request.excludedScopes, &reuseMessage, request.context.cancellationToken.get(),
      &phases, [&]() { return groupsSummaryStamp(request, database, reuseSnapshot); });
    if (reused && readSummary())
    {
      closeConnection(&database, connectionName);
      result.groupsSummaryCacheHit = true;
      result.groupsLoadPhaseTimings = phaseTimings();
      qCInfo(dedup::diagnostics::database)
        << (phases.constLast().startsWith(QLatin1String("adopt=")) ? "Duplicate group summary adopted in"
                                                                    : "Duplicate group summary patched in")
        << reuseTimer.elapsed() << "ms";
      return true;
    }
    if (!reused)
      qCInfo(dedup::diagnostics::database) << "Duplicate group summary reuse skipped" << reuseMessage;
    return false;
  }

  // Also finishes the result when the load was cancelled during the build.
  bool buildSummary()
  {
    if (cacheKey.isEmpty() || request.context.cancellationRequested())
      return false;
    QString queryMessage;
    QFile reservation(request.groupsSummaryPath);
    bool built = false;
    QByteArray buildSnapshot;
    // A surviving sidecar must never meet a new database file at this path.
    if (!DuplicateQueryService::removeGroupsSummary(request.groupsSummaryPath))
      queryMessage = QStringLiteral("The previous duplicate-group summary could not be removed.");
    else if (reservation.open(QIODevice::WriteOnly | QIODevice::NewOnly))
    {
      reservation.close();
      built = DatabaseManager::buildDuplicateGroupsSummaryFromDatabase(
        database, request.groupsSummaryPath,
        [&]() {
          cacheKey = summaryKey(request, false, &buildSnapshot);
          return cacheKey;
        },
        dedup::MediaMode::Both,
        request.scopes, request.excludedScopes, &queryMessage,
        request.context.cancellationToken.get(), &phases, request.groupSort,
        [&]() { return groupsSummaryStamp(request, database, buildSnapshot); });
    }
    else
      queryMessage = reservation.errorString();
    if (built && readSummary())
    {
      closeConnection(&database, connectionName);
      result.groupsLoadPhaseTimings = phaseTimings();
      qCInfo(dedup::diagnostics::database) << "Duplicate group summary cache built"
                                         << result.totalGroupCount << "in" << elapsed.elapsed() << "ms";
      return true;
    }
    if (!built)
      DuplicateQueryService::removeGroupsSummary(request.groupsSummaryPath);
    if (request.context.cancellationRequested())
    {
      closeConnection(&database, connectionName);
      result.cancelled = true;
      result.groups.clear();
      result.groupsLoadPhaseTimings = phaseTimings();
      return true;
    }
    qCWarning(dedup::diagnostics::database) << "Duplicate group summary cache failed; using direct query"
                                          << queryMessage;
    return false;
  }

  void directQuery()
  {
    QString queryMessage;
    QElapsedTimer directTimer;
    directTimer.start();
    result.groups = DatabaseManager::loadDuplicateGroupsFromDatabase(
      database,
      request.mediaMode,
      request.scopes,
      request.excludedScopes,
      request.maxGroups,
      &queryMessage,
      request.context.cancellationToken.get(),
      request.groupSort,
      request.offsetGroups,
      &result.totalGroupCount,
      request.includeTotalGroupCount,
      request.minimumCopies,
      &result.matchingGroupCount,
      request.searchQuery);
    directMs = directTimer.elapsed();
    result.groupsLoadPhaseTimings = phaseTimings();
    result.totalGroupCountKnown = request.includeTotalGroupCount;
    if (request.context.cancellationRequested())
    {
      result.cancelled = true;
      result.groups.clear();
      result.totalGroupCount = 0;
      result.matchingGroupCount = 0;
    }
    else if (!queryMessage.isEmpty())
    {
      result.error =
        queryError(request.context, dedup::OperationErrorCode::QueryFailed, queryMessage, true);
    }
    closeConnection(&database, connectionName);
    qCInfo(dedup::diagnostics::database) << "Duplicate group query completed" << result.groups.size();
  }
};

}  // namespace

DuplicateQueryService::FilesResult DuplicateQueryService::loadFiles(const FilesRequest& request)
{
  dedup::diagnostics::OperationScope operation(request.context.operationId);
  FilesResult result;
  if (request.context.cancellationRequested())
  {
    result.cancelled = true;
    return result;
  }
  QString connectionName;
  QSqlDatabase database;
  dedup::OperationError error;
  if (!configureConnection(
        &database,
        request.databasePath,
        QStringLiteral("db_duplicate_files_"),
        request.context,
        &connectionName,
        &error,
        true))
  {
    result.error = std::move(error);
    return result;
  }
  QString queryMessage;
  result.files = DatabaseManager::loadFilesForGroupFromDatabase(
    database,
    request.group,
    request.scopes,
    request.excludedScopes,
    request.maxFiles,
    &queryMessage,
    request.context.cancellationToken.get());
  if (request.context.cancellationRequested())
  {
    result.cancelled = true;
    result.files.clear();
  }
  else if (!queryMessage.isEmpty())
  {
    result.error =
      queryError(request.context, dedup::OperationErrorCode::QueryFailed, queryMessage, true);
  }
  closeConnection(&database, connectionName);
  qCInfo(dedup::diagnostics::database) << "Duplicate file query completed" << result.files.size();
  return result;
}

DuplicateQueryService::GroupsResult DuplicateQueryService::loadGroups(const GroupsRequest& request)
{
  dedup::diagnostics::OperationScope operation(request.context.operationId);
  GroupsResult result;
  if (request.context.cancellationRequested())
  {
    result.cancelled = true;
    return result;
  }
  const bool useSummary = request.includeTotalGroupCount && request.maxGroups > 0
                          && validGroupsSummaryPath(request.groupsSummaryPath);
  GroupsLoad load{request, result};
  dedup::OperationError error;
  if (!configureConnection(
        &load.database,
        request.databasePath,
        QStringLiteral("db_duplicate_groups_"),
        request.context,
        &load.connectionName,
        &error,
        true, useSummary))
  {
    result.error = std::move(error);
    return result;
  }
  load.elapsed.start();
  load.cacheKey = useSummary ? load.summaryKey(request, true, nullptr) : QString();
  if (useSummary && load.cacheKey.isEmpty())
  {
    qCWarning(dedup::diagnostics::database) << "Duplicate group summary key unavailable; using direct query";
    // The direct query below does not use the summary. Removing the file tells
    // the controller that this load is no longer worth waiting for.
    removeGroupsSummary(request.groupsSummaryPath);
  }
  if (!load.serveSummary() && !load.reuseSummary() && !load.buildSummary())
    load.directQuery();
  return result;
}

DuplicateQueryService::LocationIndexResult DuplicateQueryService::buildLocationIndex(
  const LocationIndexRequest& request)
{
  dedup::diagnostics::OperationScope operation(request.context.operationId);
  LocationIndexResult result;
  result.groupKey = request.group.key;
  if (request.context.cancellationRequested())
  {
    result.cancelled = true;
    return result;
  }

  QString sourceConnectionName;
  QSqlDatabase sourceDatabase;
  dedup::OperationError sourceError;
  if (!configureConnection(
        &sourceDatabase,
        request.databasePath,
        QStringLiteral("db_duplicate_location_source_"),
        request.context,
        &sourceConnectionName,
        &sourceError,
        true))
  {
    result.error = std::move(sourceError);
    return result;
  }

  result.manifestPath = locationManifestPath();
  const QString manifestConnectionName =
    QStringLiteral("db_duplicate_location_manifest_") + QUuid::createUuid().toString(QUuid::Id128);
  QSqlDatabase manifest = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), manifestConnectionName);
  manifest.setDatabaseName(result.manifestPath);
  QString failure;
  if (!manifest.open())
  {
    failure = manifest.lastError().text();
  }
  if (failure.isEmpty())
  {
    static_cast<void>(execManifestSql(manifest, QStringLiteral("PRAGMA journal_mode = MEMORY"), nullptr));
    static_cast<void>(execManifestSql(manifest, QStringLiteral("PRAGMA synchronous = OFF"), nullptr));
    static_cast<void>(execManifestSql(manifest, QStringLiteral("PRAGMA temp_store = MEMORY"), nullptr));
    const QString schema = QStringLiteral(
      "CREATE TABLE location_files("
      "location_key BLOB NOT NULL, display_path TEXT NOT NULL, path_key BLOB NOT NULL PRIMARY KEY, "
      "path TEXT NOT NULL, name_folded TEXT NOT NULL, size_bytes INTEGER NOT NULL, width INTEGER, "
      "height INTEGER, created_ms INTEGER, modified_ms INTEGER, accessed_ms INTEGER, "
      "oldest_ms INTEGER, newest_ms INTEGER, media_type INTEGER NOT NULL, belongs_partial INTEGER NOT NULL, "
      "marked INTEGER NOT NULL, oldest_rank INTEGER NOT NULL DEFAULT 0);"
      "CREATE TABLE location_summaries("
      "location_key BLOB NOT NULL PRIMARY KEY, display_path TEXT NOT NULL, total_count INTEGER NOT NULL, "
      "marked_count INTEGER NOT NULL);"
      "CREATE TABLE manifest_meta("
      "total_count INTEGER NOT NULL, best_oldest INTEGER NOT NULL, best_oldest_count INTEGER NOT NULL, "
      "best_created INTEGER NOT NULL, best_created_count INTEGER NOT NULL, newest INTEGER NOT NULL);"
      "CREATE INDEX location_files_location_path ON location_files(location_key, path_key);"
      "CREATE INDEX location_files_rank ON location_files(oldest_rank);");
    const QStringList statements = schema.split(QLatin1Char(';'), Qt::SkipEmptyParts);
    for (const QString& statement : statements)
    {
      if (!execManifestSql(manifest, statement, &failure))
      {
        break;
      }
    }
  }

  QSet<QByteArray> markedPathKeys;
  for (const QString& path : request.markedPaths)
  {
    const auto key = dedup::binaryPathKeyForDatabase(QStringView(path));
    if (key && !key->isEmpty())
    {
      markedPathKeys.insert(*key);
    }
  }

  QSqlQuery insert(manifest);
  if (
    failure.isEmpty()
    && !insert.prepare(QStringLiteral(
      "INSERT INTO location_files("
      "location_key,display_path,path_key,path,name_folded,size_bytes,width,height,created_ms,"
      "modified_ms,accessed_ms,oldest_ms,newest_ms,media_type,belongs_partial,marked,oldest_rank) "
      "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)")))
  {
    failure = insert.lastError().text();
  }

  QString streamError;
  bool streamCompleted = false;
  if (failure.isEmpty())
  {
    streamCompleted = DatabaseManager::streamFilesForGroupFromDatabase(
      sourceDatabase,
      request.group,
      request.scopes,
      request.excludedScopes,
      256,
      [&](QVector<dedup::DuplicateFile>&& files) {
        if (request.context.cancellationRequested())
        {
          return false;
        }
        if (!manifest.transaction())
        {
          failure = manifest.lastError().text();
          return false;
        }
        for (const dedup::DuplicateFile& file : std::as_const(files))
        {
          const QString parentPath = parentPathFromFilePath(file.path);
          const auto locationKey = dedup::binaryPathKeyForDatabase(QStringView(parentPath));
          const auto pathKey = dedup::binaryPathKeyForDatabase(QStringView(file.path));
          if (!locationKey || locationKey->isEmpty() || !pathKey || pathKey->isEmpty())
          {
            failure = QStringLiteral("A duplicate path could not be converted to a canonical location key: %1")
                        .arg(file.path);
            break;
          }
          insert.bindValue(0, *locationKey);
          insert.bindValue(1, parentPath);
          insert.bindValue(2, *pathKey);
          insert.bindValue(3, file.path);
          insert.bindValue(4, fileNameFromFilePath(file.path).toCaseFolded());
          insert.bindValue(5, file.sizeBytes);
          insert.bindValue(6, file.width);
          insert.bindValue(7, file.height);
          insert.bindValue(8, file.createdMs);
          insert.bindValue(9, file.modifiedMs);
          insert.bindValue(10, file.accessedMs);
          insert.bindValue(11, file.oldestMs);
          insert.bindValue(12, file.newestMs);
          insert.bindValue(13, static_cast<int>(file.mediaType));
          insert.bindValue(14, file.belongsToPartialResult ? 1 : 0);
          insert.bindValue(15, markedPathKeys.contains(*pathKey) ? 1 : 0);
          // Keep the placeholder in the prepared statement explicit; ranking
          // is filled set-wise after streaming completes.
          insert.bindValue(16, 0);
          if (!insert.exec())
          {
            failure = insert.lastError().text();
            break;
          }
        }
        if (!failure.isEmpty())
        {
          manifest.rollback();
          return false;
        }
        if (!manifest.commit())
        {
          failure = manifest.lastError().text();
          return false;
        }
        return true;
      },
      &streamError,
      request.context.cancellationToken.get());
  }
  if (failure.isEmpty() && !streamError.isEmpty())
  {
    failure = streamError;
  }

  if (failure.isEmpty() && streamCompleted && !request.context.cancellationRequested())
  {
    const QStringList finalizeStatements{
      QStringLiteral(
        "INSERT INTO location_summaries(location_key,display_path,total_count,marked_count) "
        "SELECT location_key, MIN(display_path), COUNT(*), SUM(marked) FROM location_files "
        "GROUP BY location_key"),
      QStringLiteral(
        "INSERT INTO manifest_meta(total_count,best_oldest,best_oldest_count,best_created,"
        "best_created_count,newest) SELECT COUNT(*), "
        "COALESCE(MIN(CASE WHEN oldest_ms>0 THEN oldest_ms END),0), "
        "COALESCE(SUM(CASE WHEN oldest_ms=(SELECT MIN(oldest_ms) FROM location_files WHERE oldest_ms>0) "
        "THEN 1 ELSE 0 END),0), "
        "COALESCE(MIN(CASE WHEN created_ms>0 THEN created_ms END),0), "
        "COALESCE(SUM(CASE WHEN created_ms=(SELECT MIN(created_ms) FROM location_files WHERE created_ms>0) "
        "THEN 1 ELSE 0 END),0), COALESCE(MAX(newest_ms),0) FROM location_files"),
      QStringLiteral(
        "WITH ranked AS (SELECT path_key, ROW_NUMBER() OVER (ORDER BY "
        "CASE WHEN oldest_ms>0 THEN oldest_ms ELSE 9223372036854775807 END, "
        "CASE WHEN created_ms>0 THEN created_ms ELSE 9223372036854775807 END, "
        "CASE WHEN modified_ms>0 THEN modified_ms ELSE 9223372036854775807 END, "
        "CASE WHEN accessed_ms>0 THEN accessed_ms ELSE 9223372036854775807 END, "
        "name_folded, path_key) AS rank_value FROM location_files) "
        "UPDATE location_files SET oldest_rank=(SELECT rank_value FROM ranked "
        "WHERE ranked.path_key=location_files.path_key)"),
      QStringLiteral("CREATE INDEX location_files_loc_newest ON location_files(location_key,newest_ms DESC,name_folded,path_key)"),
      QStringLiteral(
        "CREATE INDEX location_files_loc_oldest ON location_files("
        "location_key,CASE WHEN oldest_ms>0 THEN oldest_ms ELSE 9223372036854775807 END,"
        "name_folded,path_key)"),
      QStringLiteral("CREATE INDEX location_files_loc_name ON location_files(location_key,name_folded,path_key)"),
      QStringLiteral("CREATE INDEX location_files_loc_size ON location_files(location_key,size_bytes DESC,name_folded,path_key)"),
    };
    if (!manifest.transaction())
    {
      failure = manifest.lastError().text();
    }
    for (const QString& sql : finalizeStatements)
    {
      if (failure.isEmpty() && !execManifestSql(manifest, sql, &failure))
      {
        break;
      }
    }
    if (failure.isEmpty() && !manifest.commit())
    {
      failure = manifest.lastError().text();
    }
    if (!failure.isEmpty())
    {
      manifest.rollback();
    }
  }

  if (failure.isEmpty() && streamCompleted && !request.context.cancellationRequested())
  {
    QSqlQuery summary(manifest);
    if (!summary.exec(QStringLiteral(
          "SELECT location_key,display_path,total_count,marked_count FROM location_summaries "
          "ORDER BY total_count DESC, display_path COLLATE NOCASE ASC, location_key ASC")))
    {
      failure = summary.lastError().text();
    }
    while (failure.isEmpty() && summary.next())
    {
      result.locations.push_back(LocationSummary{
        summary.value(0).toByteArray(),
        summary.value(1).toString(),
        summary.value(2).toLongLong(),
        summary.value(3).toLongLong()});
    }
    if (failure.isEmpty() && summary.lastError().isValid())
    {
      failure = summary.lastError().text();
    }
    QSqlQuery meta(manifest);
    if (failure.isEmpty())
    {
      if (!meta.exec(QStringLiteral("SELECT total_count FROM manifest_meta")))
      {
        failure = meta.lastError().text();
      }
      else if (meta.next())
      {
        result.totalFileCount = meta.value(0).toLongLong();
      }
      else if (meta.lastError().isValid())
      {
        failure = meta.lastError().text();
      }
    }
    QSqlQuery keep(manifest);
    if (failure.isEmpty())
    {
      if (!keep.exec(QStringLiteral("SELECT path FROM location_files WHERE oldest_rank=1 LIMIT 1")))
      {
        failure = keep.lastError().text();
      }
      else if (keep.next())
      {
        result.recommendedKeepPath = keep.value(0).toString();
      }
      else if (keep.lastError().isValid())
      {
        failure = keep.lastError().text();
      }
    }
  }

  const bool cancelled = request.context.cancellationRequested();
  if (!cancelled && !streamCompleted && failure.isEmpty())
  {
    failure = QStringLiteral("The duplicate location index did not complete.");
  }
  closeConnection(&sourceDatabase, sourceConnectionName);
  if (manifest.isOpen())
  {
    manifest.close();
  }
  manifest = QSqlDatabase();
  QSqlDatabase::removeDatabase(manifestConnectionName);
  if (cancelled)
  {
    result.cancelled = true;
    removeLocationManifest(result.manifestPath);
    result.manifestPath.clear();
    result.locations.clear();
    return result;
  }
  if (!failure.isEmpty())
  {
    result.error = queryError(
      request.context, dedup::OperationErrorCode::QueryFailed, std::move(failure), true);
    removeLocationManifest(result.manifestPath);
    result.manifestPath.clear();
    result.locations.clear();
  }
  return result;
}

DuplicateQueryService::LocationPageResult DuplicateQueryService::loadLocationPage(
  const LocationPageRequest& request)
{
  dedup::diagnostics::OperationScope operation(request.context.operationId);
  LocationPageResult result;
  if (request.context.cancellationRequested())
  {
    result.cancelled = true;
    return result;
  }
  if (request.locationKey.isEmpty() || request.fileSort < 0 || request.fileSort > 4)
  {
    result.error = queryError(
      request.context,
      dedup::OperationErrorCode::InvalidInput,
      QStringLiteral("The location page request is invalid."),
      false);
    return result;
  }

  QString connectionName;
  QSqlDatabase database;
  dedup::OperationError openError;
  if (!configureConnection(
        &database,
        request.manifestPath,
        QStringLiteral("db_duplicate_location_page_"),
        request.context,
        &connectionName,
        &openError,
        false))
  {
    result.error = std::move(openError);
    return result;
  }

  QString orderClause;
  QString cursorClause;
  switch (request.fileSort)
  {
    case 0:
      orderClause = QStringLiteral("newest_ms DESC,name_folded ASC,path_key ASC");
      cursorClause = QStringLiteral(
        " AND (newest_ms < ? OR (newest_ms = ? AND (name_folded > ? OR "
        "(name_folded = ? AND path_key > ?))))");
      break;
    case 1:
      orderClause = QStringLiteral(
        "CASE WHEN oldest_ms>0 THEN oldest_ms ELSE 9223372036854775807 END ASC,"
        "name_folded ASC,path_key ASC");
      cursorClause = QStringLiteral(
        " AND ((CASE WHEN oldest_ms>0 THEN oldest_ms ELSE 9223372036854775807 END) > ? OR "
        "((CASE WHEN oldest_ms>0 THEN oldest_ms ELSE 9223372036854775807 END) = ? AND "
        "(name_folded > ? OR (name_folded = ? AND path_key > ?))))");
      break;
    case 2:
      orderClause = QStringLiteral("name_folded ASC,path_key ASC");
      cursorClause = QStringLiteral(
        " AND (name_folded > ? OR (name_folded = ? AND path_key > ?))");
      break;
    case 3:
      orderClause = QStringLiteral("name_folded DESC,path_key ASC");
      cursorClause = QStringLiteral(
        " AND (name_folded < ? OR (name_folded = ? AND path_key > ?))");
      break;
    case 4:
      orderClause = QStringLiteral("size_bytes DESC,name_folded ASC,path_key ASC");
      cursorClause = QStringLiteral(
        " AND (size_bytes < ? OR (size_bytes = ? AND (name_folded > ? OR "
        "(name_folded = ? AND path_key > ?))))");
      break;
  }

  QString sql = QStringLiteral(
    "SELECT path_key,path,name_folded,size_bytes,width,height,created_ms,modified_ms,accessed_ms,"
    "oldest_ms,newest_ms,media_type,belongs_partial,oldest_rank FROM location_files "
    "WHERE location_key=?");
  if (request.after.valid)
  {
    sql += cursorClause;
  }
  sql += QStringLiteral(" ORDER BY ") + orderClause + QStringLiteral(" LIMIT ?");
  QSqlQuery query(database);
  if (!query.prepare(sql))
  {
    result.error = queryError(
      request.context, dedup::OperationErrorCode::QueryFailed, query.lastError().text(), true);
    closeConnection(&database, connectionName);
    return result;
  }
  int bind = 0;
  query.bindValue(bind++, request.locationKey);
  if (request.after.valid)
  {
    if (request.fileSort == 0 || request.fileSort == 1 || request.fileSort == 4)
    {
      query.bindValue(bind++, request.after.primaryNumber);
      query.bindValue(bind++, request.after.primaryNumber);
      query.bindValue(bind++, request.after.foldedName);
      query.bindValue(bind++, request.after.foldedName);
      query.bindValue(bind++, request.after.pathKey);
    }
    else
    {
      query.bindValue(bind++, request.after.foldedName);
      query.bindValue(bind++, request.after.foldedName);
      query.bindValue(bind++, request.after.pathKey);
    }
  }
  const int pageSize = qBound(1, request.pageSize, 256);
  query.bindValue(bind, pageSize + 1);
  if (!query.exec())
  {
    result.error = queryError(
      request.context, dedup::OperationErrorCode::QueryFailed, query.lastError().text(), true);
    closeConnection(&database, connectionName);
    return result;
  }

  qint64 bestOldest = 0;
  qint64 bestOldestCount = 0;
  qint64 bestCreated = 0;
  qint64 bestCreatedCount = 0;
  qint64 newest = 0;
  QSqlQuery meta(database);
  if (!meta.exec(QStringLiteral(
        "SELECT best_oldest,best_oldest_count,best_created,best_created_count,newest "
        "FROM manifest_meta")))
  {
    result.error = queryError(
      request.context, dedup::OperationErrorCode::QueryFailed, meta.lastError().text(), true);
    meta.finish();
    query.finish();
    closeConnection(&database, connectionName);
    return result;
  }
  if (meta.next())
  {
    bestOldest = meta.value(0).toLongLong();
    bestOldestCount = meta.value(1).toLongLong();
    bestCreated = meta.value(2).toLongLong();
    bestCreatedCount = meta.value(3).toLongLong();
    newest = meta.value(4).toLongLong();
  }
  else if (meta.lastError().isValid())
  {
    result.error = queryError(
      request.context, dedup::OperationErrorCode::QueryFailed, meta.lastError().text(), true);
    meta.finish();
    query.finish();
    closeConnection(&database, connectionName);
    return result;
  }
  meta.finish();

  while (query.next())
  {
    if (request.context.cancellationRequested())
    {
      result.cancelled = true;
      result.files.clear();
      break;
    }
    if (result.files.size() >= pageSize)
    {
      result.hasMore = true;
      break;
    }
    LocationPageFile entry;
    const QByteArray pathKey = query.value(0).toByteArray();
    entry.file.path = query.value(1).toString();
    const QString foldedName = query.value(2).toString();
    entry.file.sizeBytes = query.value(3).toLongLong();
    entry.file.width = query.value(4).toInt();
    entry.file.height = query.value(5).toInt();
    entry.file.createdMs = query.value(6).toLongLong();
    entry.file.modifiedMs = query.value(7).toLongLong();
    entry.file.accessedMs = query.value(8).toLongLong();
    entry.file.oldestMs = query.value(9).toLongLong();
    entry.file.newestMs = query.value(10).toLongLong();
    entry.file.mediaType = static_cast<dedup::MediaType>(query.value(11).toInt());
    entry.file.belongsToPartialResult = query.value(12).toInt() != 0;
    entry.oldestRank = query.value(13).toInt();
    entry.recommendedKeep = entry.oldestRank == 1;
    entry.isOldestOccurrence = bestOldest > 0 && entry.file.oldestMs == bestOldest;
    entry.isNewestOccurrence = newest > 0 && entry.file.newestMs == newest;
    const int timestampCoverage = (entry.file.createdMs > 0 ? 1 : 0)
                                  + (entry.file.modifiedMs > 0 ? 1 : 0)
                                  + (entry.file.accessedMs > 0 ? 1 : 0);
    if (entry.file.oldestMs <= 0)
    {
      entry.oldestConfidence = QStringLiteral("Low");
      entry.oldestReasons.push_back(QStringLiteral(
        "No valid oldest-touch timestamp found (created/modified/accessed are missing)."));
    }
    else if (entry.file.oldestMs == bestOldest && bestOldestCount == 1 && entry.file.createdMs > 0)
    {
      entry.oldestConfidence = QStringLiteral("High");
      entry.oldestReasons.push_back(
        QStringLiteral("Unique earliest oldest-touch timestamp in this duplicate group."));
    }
    else if (entry.file.oldestMs == bestOldest)
    {
      entry.oldestConfidence = QStringLiteral("Medium");
      entry.oldestReasons.push_back(
        QStringLiteral("Shares earliest oldest-touch timestamp with %1 file(s).").arg(bestOldestCount));
    }
    else
    {
      entry.oldestConfidence = timestampCoverage >= 2 ? QStringLiteral("Medium") : QStringLiteral("Low");
      entry.oldestReasons.push_back(
        QStringLiteral("Oldest-touch timestamp is newer than the best-ranked candidate."));
    }
    if (entry.file.createdMs > 0 && bestCreated > 0)
    {
      if (entry.file.createdMs == bestCreated && bestCreatedCount == 1)
      {
        entry.oldestReasons.push_back(QStringLiteral("Unique earliest created timestamp."));
      }
      else if (entry.file.createdMs == bestCreated)
      {
        entry.oldestReasons.push_back(
          QStringLiteral("Shares earliest created timestamp with %1 file(s).").arg(bestCreatedCount));
      }
      else
      {
        entry.oldestReasons.push_back(QStringLiteral(
          "Created timestamp exists but is newer than the earliest created evidence."));
      }
    }
    else
    {
      entry.oldestReasons.push_back(QStringLiteral(
        "Created timestamp unavailable; relying on modified/accessed timestamps."));
    }
    entry.oldestReasons.push_back(
      QStringLiteral("Timestamp coverage: %1/3 fields available.").arg(timestampCoverage));
    result.next.primaryNumber = request.fileSort == 0 ? entry.file.newestMs
                                : request.fileSort == 1 ? sortableTimestamp(entry.file.oldestMs)
                                : request.fileSort == 4 ? entry.file.sizeBytes
                                                        : 0;
    result.next.foldedName = foldedName;
    result.next.pathKey = pathKey;
    result.next.valid = true;
    result.files.push_back(std::move(entry));
  }
  if (request.context.cancellationRequested() || result.cancelled)
  {
    result.cancelled = true;
    result.files.clear();
    result.next = {};
    result.hasMore = false;
  }
  else if (query.lastError().isValid())
  {
    result.files.clear();
    result.next = {};
    result.hasMore = false;
    result.error = queryError(
      request.context, dedup::OperationErrorCode::QueryFailed, query.lastError().text(), true);
  }
  query.finish();
  closeConnection(&database, connectionName);
  return result;
}

void DuplicateQueryService::cleanupStaleGroupsSummaries()
{
  QString directory = QStandardPaths::writableLocation(QStandardPaths::TempLocation);
  if (directory.isEmpty())
    directory = QDir::tempPath();
  const QString prefix = QString::fromLatin1(kGroupsManifestPrefix);
  for (const QFileInfo& info : QDir(directory).entryInfoList(
         {prefix + QStringLiteral("*.sqlite")}, QDir::Files | QDir::NoSymLinks))
  {
    const QString name = info.fileName();
    const qsizetype end = name.indexOf(QLatin1Char('-'), prefix.size());
    bool valid = false;
    const qint64 owner = name.mid(prefix.size(), end - prefix.size()).toLongLong(&valid);
    if (valid && processIsStillRunning(owner))
      continue;
    // validGroupsSummaryPath rejects these legacy names. The database goes
    // first: its journal may still be needed to restore it.
    const QString path = info.absoluteFilePath();
    if (QFile::remove(path))
    {
      for (const QString& suffix : {QStringLiteral("-journal"), QStringLiteral("-wal"), QStringLiteral("-shm")})
        static_cast<void>(QFile::remove(path + suffix));
    }
  }
}

QString DuplicateQueryService::groupsSummaryCacheTag(const QString& databasePath, const QByteArray& lineage)
{
  const auto identity = dedup::DatabaseStorageManifest::capturePhysicalIdentity(databasePath, false);
  if (lineage.isEmpty() || !identity)
    return QStringLiteral("%1").arg(QRandomGenerator::system()->generate64(), 16, 16, QLatin1Char('0'));
  QByteArray bytes;
  QDataStream stream(&bytes, QIODevice::WriteOnly);
  stream << QStringLiteral("group-summaries-cache-v1") << QDir::cleanPath(databasePath)
         << identity->volumeSerial << identity->fileId << lineage;
  return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).left(8).toHex());
}

QString DuplicateQueryService::groupsSummaryViewTag(
  const dedup::MediaMode /*mode*/, const QStringList& scopes, const QStringList& excludedScopes)
{
  QByteArray bytes;
  QDataStream stream(&bytes, QIODevice::WriteOnly);
  stream << QStringLiteral("group-summaries-view-v2") << summaryViewBytes(scopes, excludedScopes);
  return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).left(8).toHex());
}

void DuplicateQueryService::removeLocationManifest(const QString& manifestPath)
{
  if (manifestPath.isEmpty())
  {
    return;
  }
  const QFileInfo info(manifestPath);
  if (
    !info.fileName().startsWith(QString::fromLatin1(kLocationManifestPrefix))
    || !info.fileName().endsWith(QString::fromLatin1(kLocationManifestSuffix)))
  {
    return;
  }
  static_cast<void>(QFile::remove(manifestPath));
  static_cast<void>(QFile::remove(manifestPath + QStringLiteral("-wal")));
  static_cast<void>(QFile::remove(manifestPath + QStringLiteral("-shm")));
}

void DuplicateQueryService::cleanupStaleLocationManifests()
{
  QString directory = QStandardPaths::writableLocation(QStandardPaths::TempLocation);
  if (directory.isEmpty())
  {
    directory = QDir::tempPath();
  }
  const QString pattern = QString::fromLatin1(kLocationManifestPrefix) + QLatin1Char('*')
                          + QString::fromLatin1(kLocationManifestSuffix);
  const QFileInfoList leftovers =
    QDir(directory).entryInfoList({pattern}, QDir::Files | QDir::NoSymLinks);
  for (const QFileInfo& leftover : leftovers)
  {
    const QString fileName = leftover.fileName();
    const qsizetype pidStart = QString::fromLatin1(kLocationManifestPrefix).size();
    const qsizetype pidEnd = fileName.indexOf(QLatin1Char('-'), pidStart);
    bool pidValid = false;
    const qint64 ownerPid =
      pidEnd > pidStart ? fileName.mid(pidStart, pidEnd - pidStart).toLongLong(&pidValid) : 0;
    if (pidValid && processIsStillRunning(ownerPid))
    {
      continue;
    }
    removeLocationManifest(leftover.absoluteFilePath());
  }
}
