#include "DatabaseQueryHelperClient.h"
#include "DatabaseQueryHelperProtocol.h"
#include "DatabaseSchema.h"
#include "FileIdentityQt.h"
#include "PathUtils.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QHash>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QTemporaryDir>
#include <QtCore/QUuid>
#include <QtCore/QScopeGuard>
#include <QtCore/QSet>
#include <QtCore/QStandardPaths>
#include <QtSql/QSqlDatabase>
#include <QtSql/QSqlQuery>
#include <QtSql/QSqlError>
#include <QtTest/QTest>
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#ifdef Q_OS_WIN
#include <QtCore/qt_windows.h>
#include <fcntl.h>
#include <io.h>
#include <winioctl.h>
#endif

namespace {

dedup::DatabaseQueryHelperRequest makeRequest(const QString& databasePath)
{
  dedup::DatabaseQueryHelperRequest request;
    request.operation = dedup::DatabaseQueryHelperOperation::LoadFiles;
  request.databasePath = databasePath;
  request.operationId = QUuid::createUuid().toString(QUuid::WithoutBraces);
  request.scopes = {QStringLiteral("C:/fixture")};
  request.excludedScopes = {QStringLiteral("C:/fixture/System Volume Information")};
  request.group.key = QStringLiteral("group-key");
  request.group.hashHex = QString(64, QLatin1Char('a'));
  request.group.occurrences = 3;
  request.group.mediaType = dedup::MediaType::Photo;
  auto source = dedup::DatabaseStorageManifest::capturePhysicalIdentity(databasePath, false);
  auto parent = dedup::DatabaseStorageManifest::capturePhysicalIdentity(
    QFileInfo(databasePath).absolutePath(), true);
  if (source)
    request.sourceDatabaseIdentity = *source;
  if (parent)
    request.sourceParentIdentity = *parent;
  return request;
}

QStringList* capturedMessages = nullptr;

bool enableForeignKeys(QSqlDatabase& database, QString* errorMessage = nullptr)
{
  QSqlQuery pragma(database);
  if (!pragma.exec(QStringLiteral("PRAGMA foreign_keys = ON")))
  {
    if (errorMessage != nullptr)
      *errorMessage = pragma.lastError().text();
    return false;
  }
  if (!pragma.exec(QStringLiteral("PRAGMA foreign_keys")) || !pragma.next()
      || pragma.value(0).toInt() != 1)
  {
    if (errorMessage != nullptr)
      *errorMessage = QStringLiteral("SQLite foreign-key enforcement is not enabled.");
    return false;
  }
  return true;
}

void captureMessages(
  QtMsgType,
  const QMessageLogContext&,
  const QString& message)
{
  if (capturedMessages != nullptr)
    capturedMessages->push_back(message);
}

bool createBulkFilesFixture(
  const QString& path, const int rowCount, QString* errorMessage = nullptr)
{
  const QString connectionName =
    QStringLiteral("bulk_files_fixture_%1")
      .arg(QUuid::createUuid().toString(QUuid::Id128));
  QSqlDatabase database =
    QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
  const auto closeDatabase = qScopeGuard([&]() {
    if (database.isOpen())
      database.close();
    database = QSqlDatabase();
    QSqlDatabase::removeDatabase(connectionName);
  });
  database.setDatabaseName(path);
  if (!database.open())
  {
    if (errorMessage != nullptr)
      *errorMessage = database.lastError().text();
    return false;
  }
  if (!enableForeignKeys(database, errorMessage))
    return false;

  const QStringList schema{
    QStringLiteral(
      "CREATE TABLE scan_runs(id INTEGER PRIMARY KEY, finished_ms INTEGER NOT NULL, "
      "is_partial INTEGER NOT NULL DEFAULT 0)"),
    QStringLiteral(
      "CREATE TABLE scan_discovery_sessions(id INTEGER PRIMARY KEY, "
      "coverage_state INTEGER NOT NULL)"),
    QStringLiteral(
      "CREATE TABLE file_directories("
      "dir_id INTEGER PRIMARY KEY AUTOINCREMENT, dir_path TEXT NOT NULL, dir_key BLOB NOT NULL)"),
    QStringLiteral(
      "CREATE UNIQUE INDEX idx_file_directories_dir_key ON file_directories(dir_key)"),
    QStringLiteral(
      "CREATE TABLE files("
      "file_id INTEGER PRIMARY KEY, dir_id INTEGER NOT NULL, leaf_name TEXT NOT NULL, "
      "hash BLOB NOT NULL CHECK(typeof(hash) = 'blob' AND length(hash) = 32), "
      "size_bytes INTEGER NOT NULL, media_type INTEGER NOT NULL, width INTEGER NOT NULL, "
      "height INTEGER NOT NULL, created_ms INTEGER NOT NULL, modified_ms INTEGER NOT NULL, "
      "accessed_ms INTEGER NOT NULL, discovery_session_id INTEGER NOT NULL, "
      "last_seen_run INTEGER NOT NULL, volume_serial INTEGER NOT NULL DEFAULT 0, "
      "physical_file_id BLOB NOT NULL DEFAULT X'' CHECK(length(physical_file_id) IN (0,16)), "
      "first_indexed_ms INTEGER NOT NULL DEFAULT 0, last_attempt_ms INTEGER NOT NULL DEFAULT 0, "
      "last_successful_ms INTEGER NOT NULL DEFAULT 0, last_manual_run_id INTEGER NOT NULL DEFAULT 0)"),
    // The publication-index resolver needs the empty shadow table to have the counterpart of each
    // index this fixture uses.
    QStringLiteral(
      "CREATE TABLE scan_publish_files("
      "file_id INTEGER PRIMARY KEY, dir_id INTEGER NOT NULL, leaf_name TEXT NOT NULL, "
      "hash BLOB NOT NULL, size_bytes INTEGER NOT NULL, media_type INTEGER NOT NULL, "
      "width INTEGER NOT NULL, height INTEGER NOT NULL)"),
    QStringLiteral(
      "CREATE UNIQUE INDEX idx_files_dir_leaf_unique ON files(dir_id, leaf_name)"),
    QStringLiteral(
      "CREATE UNIQUE INDEX idx_scan_publish_dir_leaf_unique ON scan_publish_files(dir_id, leaf_name)"),
    QStringLiteral(
      "CREATE INDEX idx_files_group_active ON files("
      "media_type,hash,size_bytes,width,height) "
      "WHERE typeof(hash) = 'blob' AND length(hash) = 32"),
    QStringLiteral(
      "CREATE INDEX idx_scan_publish_group_active ON scan_publish_files("
      "media_type,hash,size_bytes,width,height) "
      "WHERE typeof(hash) = 'blob' AND length(hash) = 32"),
  };
  for (const QString& statement : schema)
  {
    QSqlQuery query(database);
    if (!query.exec(statement))
    {
      if (errorMessage != nullptr)
        *errorMessage = query.lastError().text();
      return false;
    }
  }

  qint64 dirId = 0;
  QString ignoredLeaf;
  if (!dedup::ensureFileDirectoryForPath(
        database, u"C:/fixture/bulk-00000.jpg", &dirId, &ignoredLeaf, errorMessage))
  {
    return false;
  }

  QSqlQuery insert(database);
  if (!insert.exec(QStringLiteral(
        "INSERT INTO scan_runs(id,finished_ms,is_partial) VALUES(1,1,0)")))
  {
    if (errorMessage != nullptr)
      *errorMessage = insert.lastError().text();
    return false;
  }
  if (!insert.prepare(QStringLiteral(
        "INSERT INTO files("
        "file_id,dir_id,leaf_name,hash,size_bytes,media_type,width,height,created_ms,modified_ms,"
        "accessed_ms,discovery_session_id,last_seen_run) "
        "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)")))
  {
    if (errorMessage != nullptr)
      *errorMessage = insert.lastError().text();
    return false;
  }

  const QByteArray hash = QByteArray::fromHex(QByteArray(64, 'c'));
  for (int index = 0; index < rowCount; ++index)
  {
    const QString leafName =
      QStringLiteral("bulk-%1.jpg").arg(index, 5, 10, QLatin1Char('0'));
    insert.bindValue(0, index + 1);
    insert.bindValue(1, dirId);
    insert.bindValue(2, leafName);
    insert.bindValue(3, hash);
    insert.bindValue(4, 42);
    insert.bindValue(5, static_cast<int>(dedup::MediaType::Photo));
    insert.bindValue(6, 640);
    insert.bindValue(7, 480);
    insert.bindValue(8, 1);
    insert.bindValue(9, 2);
    insert.bindValue(10, 0);
    insert.bindValue(11, 0);
    insert.bindValue(12, 1);
    if (!insert.exec())
    {
      if (errorMessage != nullptr)
        *errorMessage = insert.lastError().text();
      return false;
    }
  }
  return true;
}

// Keeps the database small while the production LoadGroups statement spends measurable time inside
// SQLite. The view expands one duplicate row across a limited Cartesian product, and the grouped
// query has to visit every expanded row before it returns. That way the test cancels the real query
// helper and needs no fake hanging executable.
bool createSlowGroupsViewFixture(
  const QString& path, const int crossJoinCount, QString* errorMessage = nullptr)
{
  const QString connectionName =
    QStringLiteral("slow_groups_view_fixture_%1")
      .arg(QUuid::createUuid().toString(QUuid::Id128));
  QSqlDatabase database =
    QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
  const auto closeDatabase = qScopeGuard([&]() {
    if (database.isOpen())
      database.close();
    database = QSqlDatabase();
    QSqlDatabase::removeDatabase(connectionName);
  });
  database.setDatabaseName(path);
  if (!database.open())
  {
    if (errorMessage != nullptr)
      *errorMessage = database.lastError().text();
    return false;
  }
  if (!enableForeignKeys(database, errorMessage))
    return false;

  const QStringList schema{
    QStringLiteral(
      "CREATE TABLE scan_runs(id INTEGER PRIMARY KEY, finished_ms INTEGER NOT NULL, "
      "is_partial INTEGER NOT NULL DEFAULT 0)"),
    QStringLiteral(
      "CREATE TABLE scan_discovery_sessions(id INTEGER PRIMARY KEY, "
      "coverage_state INTEGER NOT NULL)"),
    QStringLiteral(
      "CREATE TABLE file_directories("
      "dir_id INTEGER PRIMARY KEY AUTOINCREMENT, dir_path TEXT NOT NULL, dir_key BLOB NOT NULL)"),
  };
  for (const QString& statement : schema)
  {
    QSqlQuery query(database);
    if (!query.exec(statement))
    {
      if (errorMessage != nullptr)
        *errorMessage = query.lastError().text();
      return false;
    }
  }

  qint64 viewDirId = 0;
  QString ignoredLeaf;
  if (!dedup::ensureFileDirectoryForPath(
        database, u"C:/fixture/generated.jpg", &viewDirId, &ignoredLeaf, errorMessage))
  {
    return false;
  }

  QSqlQuery seedRun(database);
  if (!seedRun.exec(QStringLiteral(
        "INSERT INTO scan_runs(id,finished_ms,is_partial) VALUES(1,1,0)")))
  {
    if (errorMessage != nullptr)
      *errorMessage = seedRun.lastError().text();
    return false;
  }

  if (crossJoinCount <= 0 || crossJoinCount > 30)
  {
    if (errorMessage != nullptr)
      *errorMessage = QStringLiteral("The slow groups fixture has an invalid join bound.");
    return false;
  }
  QStringList ctes;
  QStringList sources;
  ctes.reserve(crossJoinCount);
  sources.reserve(crossJoinCount);
  for (int index = 0; index < crossJoinCount; ++index)
  {
    ctes.push_back(QStringLiteral("b%1(b) AS (VALUES(0),(1))").arg(index));
    sources.push_back(QStringLiteral("b%1").arg(index));
  }
  const QString viewSql =
    QStringLiteral(
      "CREATE VIEW files AS WITH ")
    + ctes.join(QStringLiteral(","))
    + QStringLiteral(
      " SELECT "
      "%1 AS dir_id, "
      "'generated.jpg' AS leaf_name, "
      "zeroblob(32) AS hash, 42 AS size_bytes, 1 AS media_type, "
      "640 AS width, 480 AS height, 1 AS created_ms, 2 AS modified_ms, 0 AS accessed_ms, "
      "0 AS discovery_session_id, 1 AS last_seen_run "
      "FROM ").arg(viewDirId)
    + sources.join(QStringLiteral(" CROSS JOIN "));
  QSqlQuery createView(database);
  if (!createView.exec(viewSql))
  {
    if (errorMessage != nullptr)
      *errorMessage = createView.lastError().text();
    return false;
  }
  return true;
}

dedup::DuplicateGroup bulkFixtureGroup()
{
  dedup::DuplicateGroup group;
  group.hashHex = QString(64, QLatin1Char('c'));
  group.sizeBytes = 42;
  group.mediaType = dedup::MediaType::Photo;
  group.width = 640;
  group.height = 480;
  group.key = dedup::buildGroupKey(
    group.hashHex, group.sizeBytes, group.mediaType, group.width, group.height);
  return group;
}

// Runs statements through a short-lived connection; returns the first error.
QString execFixtureSql(const QString& path, const QStringList& statements)
{
  const QString name = QStringLiteral("fixture_sql_") + QUuid::createUuid().toString(QUuid::Id128);
  QString error;
  {
    QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
    database.setDatabaseName(path);
    if (!database.open())
      error = database.lastError().text();
    for (const QString& statement : statements)
    {
      QSqlQuery query(database);
      if (error.isEmpty() && !query.exec(statement))
        error = query.lastError().text() + QStringLiteral(": ") + statement;
    }
    database.close();
  }
  QSqlDatabase::removeDatabase(name);
  return error;
}

QVariant fixtureValue(const QString& path, const QString& sql)
{
  const QString name = QStringLiteral("fixture_value_") + QUuid::createUuid().toString(QUuid::Id128);
  QVariant value;
  {
    QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
    database.setDatabaseName(path);
    database.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
    if (database.open())
    {
      QSqlQuery query(database);
      if (query.exec(sql) && query.next())
        value = query.value(0);
    }
    database.close();
  }
  QSqlDatabase::removeDatabase(name);
  return value;
}

// The production results-revision objects for a bulk fixture, plus the findings table they watch
// and the change log. Copied from resultsRevisionTableSql() and resultsRevisionTriggers() in
// DatabaseSchema.cpp. If the copies differ, readResultsRevisionState() fails and nothing is
// stamped.
bool addResultsRevisionObjects(const QString& path, QString* errorMessage = nullptr)
{
  const QString publicationUpdate = QStringLiteral(
    "UPDATE OF file_id,dir_id,leaf_name,hash,size_bytes,media_type,width,height,"
    "created_ms,modified_ms,accessed_ms,last_seen_run,discovery_session_id ON %1");
  const QList<std::pair<QString, QString>> triggers{
    {QStringLiteral("live_insert"), QStringLiteral("INSERT ON files")},
    {QStringLiteral("live_delete"), QStringLiteral("DELETE ON files")},
    {QStringLiteral("live_update"), publicationUpdate.arg(QStringLiteral("files"))},
    {QStringLiteral("publish_insert"), QStringLiteral("INSERT ON scan_publish_files")},
    {QStringLiteral("publish_delete"), QStringLiteral("DELETE ON scan_publish_files")},
    {QStringLiteral("publish_update"), publicationUpdate.arg(QStringLiteral("scan_publish_files"))},
    {QStringLiteral("run_insert"), QStringLiteral("INSERT ON scan_runs")},
    {QStringLiteral("run_delete"), QStringLiteral("DELETE ON scan_runs WHEN OLD.finished_ms>0")},
    {QStringLiteral("run_update"),
     QStringLiteral("UPDATE OF id,finished_ms,is_partial ON scan_runs "
                    "WHEN OLD.id IS NOT NEW.id OR OLD.finished_ms IS NOT NEW.finished_ms "
                    "OR OLD.is_partial IS NOT NEW.is_partial")},
    {QStringLiteral("session_insert"), QStringLiteral("INSERT ON scan_discovery_sessions")},
    {QStringLiteral("session_delete"),
     QStringLiteral("DELETE ON scan_discovery_sessions WHEN OLD.coverage_state=0")},
    {QStringLiteral("session_update"),
     QStringLiteral("UPDATE OF id,coverage_state ON scan_discovery_sessions "
                    "WHEN OLD.id IS NOT NEW.id OR OLD.coverage_state IS NOT NEW.coverage_state")},
    {QStringLiteral("finding_insert"), QStringLiteral("INSERT ON cache_validation_findings")},
    {QStringLiteral("finding_delete"),
     QStringLiteral("DELETE ON cache_validation_findings WHEN OLD.resolved_ms IS NULL")},
    {QStringLiteral("finding_update"),
     QStringLiteral("UPDATE OF path_key,path,resolved_ms ON cache_validation_findings "
                    "WHEN OLD.path_key IS NOT NEW.path_key "
                    "OR OLD.path IS NOT NEW.path "
                    "OR (OLD.resolved_ms IS NULL) IS NOT (NEW.resolved_ms IS NULL)")}};
  QStringList statements;
  // The update trigger names these columns; the shadow table has them in production.
  for (const QString& column : {QStringLiteral("created_ms"), QStringLiteral("modified_ms"),
                                QStringLiteral("accessed_ms"), QStringLiteral("last_seen_run"),
                                QStringLiteral("discovery_session_id")})
    statements << QStringLiteral("ALTER TABLE scan_publish_files ADD COLUMN %1 INTEGER").arg(column);
  statements << QStringList{
    QStringLiteral(
      "CREATE TABLE cache_validation_findings("
      "path_key BLOB PRIMARY KEY,path TEXT NOT NULL DEFAULT '',resolved_ms INTEGER)"),
    QStringLiteral("CREATE TABLE results_revision("
                   "id INTEGER PRIMARY KEY CHECK(id=1),"
                   "lineage BLOB NOT NULL CHECK(typeof(lineage)='blob' AND length(lineage)=16),"
                   "revision INTEGER NOT NULL)"),
    QStringLiteral("INSERT INTO results_revision(id,lineage,revision) VALUES(1,randomblob(16),random())"),
    QStringLiteral("CREATE TABLE results_revision_log(seq INTEGER PRIMARY KEY,base_revision INTEGER NOT NULL,"
                   "end_revision INTEGER,group_keys TEXT)")};
  for (const auto& [name, event] : triggers)
    statements << QStringLiteral("CREATE TRIGGER trg_results_revision_%1 AFTER %2 "
                                 "BEGIN UPDATE results_revision SET revision=random() WHERE id=1; END")
                    .arg(name, event);
  const QString error = execFixtureSql(path, statements);
  if (errorMessage != nullptr)
    *errorMessage = error;
  return error.isEmpty();
}

// DatabaseManager::deleteFilesByPathFromDatabase's Recycle Bin prune as one transaction: the
// link opens as its first write and records the pruned groups right before COMMIT.
QStringList loggedPruneSql(const QString& deleteSql, const QStringList& groupKeys)
{
  const QString seq = QStringLiteral("(SELECT max(seq) FROM results_revision_log)");
  return {QStringLiteral("BEGIN IMMEDIATE"),
          QStringLiteral("INSERT INTO results_revision_log(base_revision) "
                         "SELECT revision FROM results_revision WHERE id=1 RETURNING seq"),
          deleteSql,
          QStringLiteral("UPDATE results_revision_log SET end_revision="
                         "(SELECT revision FROM results_revision WHERE id=1),group_keys='%1' WHERE seq=%2")
            .arg(groupKeys.join(QLatin1Char(' ')), seq),
          QStringLiteral("DELETE FROM results_revision_log WHERE seq=%1 AND end_revision=base_revision")
            .arg(seq),
          QStringLiteral("DELETE FROM results_revision_log WHERE seq<=%1-256").arg(seq),
          QStringLiteral("COMMIT")};
}

dedup::DatabaseQueryHelperRequest makeSummaryRequest(const QString& databasePath)
{
  auto request = makeRequest(databasePath);
  request.operation = dedup::DatabaseQueryHelperOperation::LoadGroups;
  request.group = {};
  request.groupsSummaryPath = DuplicateQueryService::newGroupsSummaryPath();
  request.groupsSummaryRevision = 1;
  return request;
}

// Empty when both loads succeeded with the same totals and page.
QString pageMismatch(const dedup::DatabaseQueryHelperClient::Result& actual,
                     const dedup::DatabaseQueryHelperClient::Result& expected)
{
  if (!actual.success || !expected.success)
    return QStringLiteral("load failed: ") + actual.errorMessage + QLatin1Char(' ') + expected.errorMessage;
  if (actual.totalGroupCount != expected.totalGroupCount
      || actual.matchingGroupCount != expected.matchingGroupCount
      || actual.groups.size() != expected.groups.size())
    return QStringLiteral("totals %1/%2 with %3 groups, expected %4/%5 with %6")
      .arg(actual.totalGroupCount).arg(actual.matchingGroupCount).arg(actual.groups.size())
      .arg(expected.totalGroupCount).arg(expected.matchingGroupCount).arg(expected.groups.size());
  for (qsizetype row = 0; row < actual.groups.size(); ++row)
  {
    const auto& a = actual.groups.at(row);
    const auto& e = expected.groups.at(row);
    if (a.key != e.key || a.occurrences != e.occurrences || a.totalBytes != e.totalBytes
        || a.oldestMs != e.oldestMs || a.newestMs != e.newestMs || a.samplePath != e.samplePath
        || a.containsPartialResult != e.containsPartialResult)
      return QStringLiteral("group %1 differs").arg(row);
  }
  return {};
}

#ifdef Q_OS_WIN
// A directory junction needs no privilege, unlike a symbolic link.
bool createJunction(const QString& junction, const QString& target)
{
  if (!QDir().mkpath(junction) || !QDir().mkpath(target))
    return false;
  const HANDLE handle = CreateFileW(
    reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(junction).utf16()), GENERIC_WRITE,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (handle == INVALID_HANDLE_VALUE)
    return false;
  const std::wstring print = QDir::toNativeSeparators(target).toStdWString();
  const std::wstring substitute = L"\\??\\" + print;
  const auto substituteBytes = static_cast<WORD>(substitute.size() * sizeof(wchar_t));
  const auto printBytes = static_cast<WORD>(print.size() * sizeof(wchar_t));
  // Mount-point REPARSE_DATA_BUFFER: tag, six WORD fields, then both names NUL-terminated.
  std::vector<std::byte> data(16 + substituteBytes + printBytes + 2 * sizeof(wchar_t));
  const DWORD tag = IO_REPARSE_TAG_MOUNT_POINT;
  const WORD fields[6] = {static_cast<WORD>(data.size() - 8), 0, 0, substituteBytes,
                          static_cast<WORD>(substituteBytes + sizeof(wchar_t)), printBytes};
  std::memcpy(data.data(), &tag, sizeof(tag));
  std::memcpy(data.data() + 4, fields, sizeof(fields));
  std::memcpy(data.data() + 16, substitute.data(), substituteBytes);
  std::memcpy(data.data() + 16 + substituteBytes + sizeof(wchar_t), print.data(), printBytes);
  DWORD returned = 0;
  const bool created = DeviceIoControl(handle, FSCTL_SET_REPARSE_POINT, data.data(),
                                       static_cast<DWORD>(data.size()), nullptr, 0, &returned, nullptr)
                       != FALSE;
  static_cast<void>(CloseHandle(handle));
  return created;
}

bool processIsAlive(const qint64 processId)
{
  if (processId <= 0)
    return false;
  HANDLE process = OpenProcess(
    SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
    FALSE,
    static_cast<DWORD>(processId));
  if (process == nullptr)
    return false;
  const DWORD waitResult = WaitForSingleObject(process, 0);
  CloseHandle(process);
  return waitResult == WAIT_TIMEOUT;
}

bool processCpuMilliseconds(const qint64 processId, qint64* milliseconds)
{
  if (milliseconds == nullptr || processId <= 0)
    return false;
  HANDLE process = OpenProcess(
    PROCESS_QUERY_LIMITED_INFORMATION,
    FALSE,
    static_cast<DWORD>(processId));
  if (process == nullptr)
    return false;
  FILETIME creation{};
  FILETIME exit{};
  FILETIME kernel{};
  FILETIME user{};
  const bool read = GetProcessTimes(process, &creation, &exit, &kernel, &user) != FALSE;
  CloseHandle(process);
  if (!read)
    return false;
  ULARGE_INTEGER kernelTicks{};
  kernelTicks.LowPart = kernel.dwLowDateTime;
  kernelTicks.HighPart = kernel.dwHighDateTime;
  ULARGE_INTEGER userTicks{};
  userTicks.LowPart = user.dwLowDateTime;
  userTicks.HighPart = user.dwHighDateTime;
  *milliseconds = static_cast<qint64>((kernelTicks.QuadPart + userTicks.QuadPart) / 10000ULL);
  return true;
}
#endif

int runHangOnCueHelperFixture(int argc, char* argv[])
{
  QCoreApplication application(argc, argv);
#ifdef Q_OS_WIN
  if (_setmode(_fileno(stdin), _O_BINARY) == -1 || _setmode(_fileno(stdout), _O_BINARY) == -1)
    return 6;
#endif
  QByteArray requestBytes;
  int ch = 0;
  while ((ch = std::fgetc(stdin)) != EOF)
  {
    if (ch == '\n')
      break;
    if (requestBytes.size() >= dedup::kDatabaseQueryHelperMaxRequestBytes)
      return 2;
    requestBytes.append(static_cast<char>(ch));
  }
  const auto request = dedup::decodeDatabaseQueryHelperRequest(requestBytes.trimmed());
  if (!request || request->operation != dedup::DatabaseQueryHelperOperation::VerifyCachePage)
    return 2;

  const auto emitEvent = [](const dedup::DatabaseQueryHelperEvent& event) {
    auto encoded = dedup::encodeDatabaseQueryHelperEvent(event);
    if (!encoded)
      return false;
    encoded->append('\n');
    return std::fwrite(encoded->constData(), 1, static_cast<std::size_t>(encoded->size()), stdout)
             == static_cast<std::size_t>(encoded->size())
           && std::fflush(stdout) == 0;
  };

  int sequence = 0;
  {
    dedup::DatabaseQueryHelperEvent opening;
    opening.type = dedup::DatabaseQueryHelperEventType::Progress;
    opening.operation = request->operation;
    opening.sequence = sequence++;
    opening.stage = QStringLiteral("Opening read-only database");
    if (!emitEvent(opening))
      return 5;
  }
  {
    dedup::DatabaseQueryHelperEvent seedEvent;
    seedEvent.type = dedup::DatabaseQueryHelperEventType::Data;
    seedEvent.operation = request->operation;
    seedEvent.sequence = sequence++;
    seedEvent.cacheCleanup.preserveUncertainRows = request->preserveUncertainRows;
    seedEvent.cacheCleanup.moreRemaining = true;
    seedEvent.cacheCleanup.sweepSeeds.push_back({
      request->cacheScopePathKey, request->cacheScope, 1, QByteArray(16, '\x01'), true, {}});
    if (!emitEvent(seedEvent))
      return 5;
  }

  const QString row1Path = QDir(request->cacheScope).filePath(QStringLiteral("a-announced.jpg"));
  const QByteArray row1Key =
    dedup::binaryPathKeyForDatabase(QStringView(row1Path)).value_or(QByteArray{});
  const QString row2Path =
    QDir(request->cacheScope).filePath(QStringLiteral("b-skipped/hidden.jpg"));
  const QByteArray row2Key =
    dedup::binaryPathKeyForDatabase(QStringView(row2Path)).value_or(QByteArray{});
  if (row1Key.isEmpty() || row2Key.isEmpty())
    return 3;

  {
    dedup::DatabaseQueryHelperEvent announceRow1;
    announceRow1.type = dedup::DatabaseQueryHelperEventType::Progress;
    announceRow1.operation = request->operation;
    announceRow1.sequence = sequence++;
    announceRow1.stage = QStringLiteral("Checking cached file");
    announceRow1.cacheScope = request->cacheScope;
    announceRow1.cachePath = row1Path;
    announceRow1.cachePathKey = row1Key;
    announceRow1.cacheRowId = 1;
    announceRow1.cacheLastAttemptMs = 10;
    announceRow1.cacheLastSuccessfulMs = 20;
    announceRow1.cacheFirstIndexedMs = 30;
    if (!emitEvent(announceRow1))
      return 5;
  }

  const QString cue = qEnvironmentVariable("FSDC_TEST_HELPER_HANG_CUE");
  if (cue == QStringLiteral("during-announced-row"))
  {
    std::this_thread::sleep_for(std::chrono::hours(1));
    return 0;
  }

  {
    dedup::DatabaseQueryHelperEvent row1Data;
    row1Data.type = dedup::DatabaseQueryHelperEventType::Data;
    row1Data.operation = request->operation;
    row1Data.sequence = sequence++;
    auto& cleanup = row1Data.cacheCleanup;
    cleanup.checkedPaths = 1;
    cleanup.preserveUncertainRows = request->preserveUncertainRows;
    cleanup.validationRunId = request->cacheRunId;
    cleanup.targetGeneration = static_cast<qint64>(request->cacheTargetGeneration);
    cleanup.moreRemaining = true;
    cleanup.resumeAfterPathKey = row1Path;
    cleanup.resumeAfterPathKeyBlob = row1Key;
    cleanup.resumeAfterRowId = 1;
    cleanup.resumeAfterLastAttemptMs = 10;
    cleanup.resumeAfterLastSuccessfulMs = 20;
    cleanup.resumeAfterFirstIndexedMs = 30;
    cleanup.verifiedPathKeys = {row1Path};
    cleanup.sweepProgress.push_back({
      request->cacheScopePathKey, request->cacheScope, row1Key, 1, 1, 0, 0, 0, false, true, {}});
    if (!emitEvent(row1Data))
      return 5;
  }

  // Row 2 acts like a row in a skipped folder: it comes as a Data frame with no Progress announce
  // before it and moves the cursor past Row 1.
  {
    dedup::DatabaseQueryHelperEvent row2Data;
    row2Data.type = dedup::DatabaseQueryHelperEventType::Data;
    row2Data.operation = request->operation;
    row2Data.sequence = sequence++;
    auto& cleanup = row2Data.cacheCleanup;
    cleanup.checkedPaths = 1;
    cleanup.preserveUncertainRows = request->preserveUncertainRows;
    cleanup.validationRunId = request->cacheRunId;
    cleanup.targetGeneration = static_cast<qint64>(request->cacheTargetGeneration);
    cleanup.moreRemaining = true;
    cleanup.resumeAfterPathKey = row2Path;
    cleanup.resumeAfterPathKeyBlob = row2Key;
    cleanup.resumeAfterRowId = 2;
    cleanup.resumeAfterLastAttemptMs = 11;
    cleanup.resumeAfterLastSuccessfulMs = 21;
    cleanup.resumeAfterFirstIndexedMs = 31;
    cleanup.excludedPathKeys = {row2Path};
    cleanup.affectedPathKeys = {row2Key};
    cleanup.sweepProgress.push_back({
      request->cacheScopePathKey, request->cacheScope, row2Key, 2, 1, 1, 0, 0, false, true, {}});
    if (!emitEvent(row2Data))
      return 5;
  }

  if (cue == QStringLiteral("after-unannounced-row"))
  {
    std::this_thread::sleep_for(std::chrono::hours(1));
    return 0;
  }
  return 3;
}

}  // namespace

class DatabaseQueryHelperTests final : public QObject
{
  Q_OBJECT

  QTemporaryDir m_appDataRoot;

private slots:
  void initTestCase()
  {
    // Persisted summaries live under LocalAppData; keep the tests' files out of the real one.
    QVERIFY(m_appDataRoot.isValid());
    QStandardPaths::setTestModeEnabled(true);
    qputenv("FSDC_TEST_APPDATA_ROOT", m_appDataRoot.path().toLocal8Bit());
  }

  void requestRoundTripPreservesAuthorizationAndGroup()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("cache.sqlite"));
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QVERIFY(file.write("fixture") > 0);
    file.close();
    auto request = makeRequest(path);
    QVERIFY(request.sourceDatabaseIdentity.has_value());
    QVERIFY(request.sourceParentIdentity.has_value());
    const auto encoded = dedup::encodeDatabaseQueryHelperRequest(request);
    QVERIFY2(encoded.has_value(), encoded ? "" : encoded.error().toUtf8().constData());
    const auto decoded = dedup::decodeDatabaseQueryHelperRequest(*encoded);
    QVERIFY2(decoded.has_value(), decoded ? "" : decoded.error().toUtf8().constData());
    QCOMPARE(decoded->operation, request.operation);
    QCOMPARE(decoded->databasePath, QDir::cleanPath(path));
    QCOMPARE(decoded->group.key, request.group.key);
    QCOMPARE(decoded->group.hashHex, request.group.hashHex);
    QCOMPARE(decoded->scopes, request.scopes);
    QCOMPARE(decoded->minimumCopies, 2);
    QVERIFY(decoded->sourceDatabaseIdentity->sameObject(*request.sourceDatabaseIdentity));
    QVERIFY(decoded->sourceParentIdentity->sameObject(*request.sourceParentIdentity));

    for (const int sort : {6, 7})
    {
      auto sortedRequest = request;
      sortedRequest.groupSort = sort;
      const auto sortedEncoded = dedup::encodeDatabaseQueryHelperRequest(sortedRequest);
      QVERIFY(sortedEncoded.has_value());
      const auto sortedDecoded = dedup::decodeDatabaseQueryHelperRequest(*sortedEncoded);
      QVERIFY(sortedDecoded.has_value());
      QCOMPARE(sortedDecoded->groupSort, sort);
    }
    for (const int sort : {-1, 8})
    {
      auto invalidRequest = request;
      invalidRequest.groupSort = sort;
      QVERIFY(!dedup::encodeDatabaseQueryHelperRequest(invalidRequest));
      auto invalidObject = QJsonDocument::fromJson(*encoded).object();
      invalidObject.insert(QStringLiteral("groupSort"), QString::number(sort));
      QVERIFY(!dedup::decodeDatabaseQueryHelperRequest(QJsonDocument(invalidObject).toJson()));
    }

    request.minimumCopies = std::numeric_limits<int>::max();
    const auto maximumEncoded = dedup::encodeDatabaseQueryHelperRequest(request);
    QVERIFY(maximumEncoded.has_value());
    const auto maximumDecoded = dedup::decodeDatabaseQueryHelperRequest(*maximumEncoded);
    QVERIFY(maximumDecoded.has_value());
    QCOMPARE(maximumDecoded->minimumCopies, std::numeric_limits<int>::max());
    request.minimumCopies = 1;
    QVERIFY(!dedup::encodeDatabaseQueryHelperRequest(request));
    const auto object = QJsonDocument::fromJson(*encoded).object();
    for (const QString& invalid : {QStringLiteral("1"), QStringLiteral("2147483648"),
                                  QStringLiteral("2.5")})
    {
      auto malformed = object;
      malformed.insert(QStringLiteral("minimumCopies"), invalid);
      QVERIFY(!dedup::decodeDatabaseQueryHelperRequest(QJsonDocument(malformed).toJson()));
    }
    auto malformed = object;
    malformed.remove(QStringLiteral("minimumCopies"));
    QVERIFY(!dedup::decodeDatabaseQueryHelperRequest(QJsonDocument(malformed).toJson()));
    malformed = object;
    malformed.insert(QStringLiteral("minimumCopy"), QStringLiteral("3"));
    QVERIFY(!dedup::decodeDatabaseQueryHelperRequest(QJsonDocument(malformed).toJson()));
    malformed = object;
    malformed.insert(QStringLiteral("version"), 4);
    QVERIFY(!dedup::decodeDatabaseQueryHelperRequest(QJsonDocument(malformed).toJson()));
  }

  void bulkMarkProbeLimitIsOperationScopedAndResponseBounded()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("bulk-limit.sqlite"));
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QVERIFY(file.write("fixture") > 0);
    file.close();

    auto request = makeRequest(path);
    request.operation = dedup::DatabaseQueryHelperOperation::LoadBulkFiles;
    request.maxFiles = dedup::kDatabaseQueryHelperMaxBulkProbeFiles;
    const auto probeRequest = dedup::encodeDatabaseQueryHelperRequest(request);
    QVERIFY2(probeRequest.has_value(), probeRequest ? "" : qPrintable(probeRequest.error()));
    const auto decodedProbeRequest =
      dedup::decodeDatabaseQueryHelperRequest(*probeRequest);
    QVERIFY2(
      decodedProbeRequest.has_value(),
      decodedProbeRequest ? "" : qPrintable(decodedProbeRequest.error()));
    QCOMPARE(
      decodedProbeRequest->maxFiles,
      dedup::kDatabaseQueryHelperMaxBulkProbeFiles);

    request.maxFiles = dedup::kDatabaseQueryHelperMaxBulkProbeFiles + 1;
    QVERIFY(!dedup::encodeDatabaseQueryHelperRequest(request).has_value());

    request.maxFiles = dedup::kDatabaseQueryHelperMaxFiles;
    QVERIFY(dedup::encodeDatabaseQueryHelperRequest(request).has_value());

    request.operation = dedup::DatabaseQueryHelperOperation::LoadFiles;
    request.maxFiles = dedup::kDatabaseQueryHelperMaxBulkProbeFiles;
    QVERIFY(!dedup::encodeDatabaseQueryHelperRequest(request).has_value());

    dedup::DatabaseQueryHelperEvent bulkEvent;
    bulkEvent.type = dedup::DatabaseQueryHelperEventType::Data;
    bulkEvent.operation = dedup::DatabaseQueryHelperOperation::LoadBulkFiles;
    bulkEvent.sequence = 0;
    bulkEvent.files.resize(dedup::kDatabaseQueryHelperMaxBulkProbeFiles);
    for (int index = 0; index < bulkEvent.files.size(); ++index)
    {
      bulkEvent.files[index].path =
        QStringLiteral("C:/fixture/bulk-%1.jpg").arg(index);
      bulkEvent.files[index].mediaType = dedup::MediaType::Photo;
    }
    const auto encodedBulkEvent = dedup::encodeDatabaseQueryHelperEvent(bulkEvent);
    QVERIFY2(
      encodedBulkEvent.has_value(),
      encodedBulkEvent ? "" : qPrintable(encodedBulkEvent.error()));
    const auto decodedBulkEvent =
      dedup::decodeDatabaseQueryHelperEvent(*encodedBulkEvent);
    QVERIFY2(
      decodedBulkEvent.has_value(),
      decodedBulkEvent ? "" : qPrintable(decodedBulkEvent.error()));
    QCOMPARE(
      decodedBulkEvent->files.size(),
      dedup::kDatabaseQueryHelperMaxBulkProbeFiles);

    bulkEvent.operation = dedup::DatabaseQueryHelperOperation::LoadFiles;
    const auto encodedOrdinaryEvent = dedup::encodeDatabaseQueryHelperEvent(bulkEvent);
    QVERIFY(!encodedOrdinaryEvent.has_value());
  }

  void eventRoundTripPreservesChunkPayload()
  {
    dedup::DatabaseQueryHelperEvent event;
    event.type = dedup::DatabaseQueryHelperEventType::Data;
    event.operation = dedup::DatabaseQueryHelperOperation::LoadFiles;
    event.sequence = 4;
    event.totalGroupCount = 9'007'199'254'740'994LL;
    event.matchingGroupCount = 9'007'199'254'740'993LL;
    dedup::DuplicateFile file;
    file.path = QStringLiteral("C:/fixture/photo.png");
    file.sizeBytes = 9'007'199'254'740'993LL;
    file.width = 1920;
    file.height = 1080;
    file.mediaType = dedup::MediaType::Photo;
    event.files.push_back(file);
    event.groupsSummaryCacheHit = true;
    event.groupsLoadPhaseTimings = QStringLiteral("key=3 step1=41000 index=9000 meta=12 read=40");
    const auto encoded = dedup::encodeDatabaseQueryHelperEvent(event);
    QVERIFY(encoded.has_value());
    const auto decoded = dedup::decodeDatabaseQueryHelperEvent(*encoded);
    QVERIFY(decoded.has_value());
    QCOMPARE(decoded->sequence, 4);
    QCOMPARE(decoded->totalGroupCount, event.totalGroupCount);
    QCOMPARE(decoded->matchingGroupCount, event.matchingGroupCount);
    QCOMPARE(decoded->files.size(), 1);
    QCOMPARE(decoded->files.first().sizeBytes, file.sizeBytes);
    QCOMPARE(decoded->files.first().path, file.path);
    QVERIFY(decoded->groupsSummaryCacheHit);
    QCOMPARE(decoded->groupsLoadPhaseTimings, event.groupsLoadPhaseTimings);
    auto timings = QJsonDocument::fromJson(*encoded).object();
    timings.insert(QStringLiteral("groupsLoadPhaseTimings"), 40);
    QVERIFY(!dedup::decodeDatabaseQueryHelperEvent(QJsonDocument(timings).toJson()));
    timings.insert(QStringLiteral("groupsLoadPhaseTimings"), QString(600, QLatin1Char('k')));
    const auto capped = dedup::decodeDatabaseQueryHelperEvent(QJsonDocument(timings).toJson());
    QVERIFY(capped.has_value());
    QCOMPARE(capped->groupsLoadPhaseTimings, QString(512, QLatin1Char('k')));
    auto malformed = QJsonDocument::fromJson(*encoded).object();
    malformed.insert(QStringLiteral("matchingGroupCount"), QStringLiteral("-1"));
    QVERIFY(!dedup::decodeDatabaseQueryHelperEvent(QJsonDocument(malformed).toJson()));
    malformed.insert(QStringLiteral("matchingGroupCount"), QString::number(event.totalGroupCount + 1));
    QVERIFY(!dedup::decodeDatabaseQueryHelperEvent(QJsonDocument(malformed).toJson()));
    malformed.remove(QStringLiteral("matchingGroupCount"));
    QVERIFY(!dedup::decodeDatabaseQueryHelperEvent(QJsonDocument(malformed).toJson()));
    event.matchingGroupCount = -1;
    QVERIFY(!dedup::encodeDatabaseQueryHelperEvent(event));
  }

  void storageDiagnosticsRequestAndResultRoundTripPreservesBoundedPayload()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("storage.sqlite"));
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QVERIFY(file.write("fixture") > 0);
    file.close();

    auto request = makeRequest(path);
    request.operation = dedup::DatabaseQueryHelperOperation::InspectStorage;
    request.storageLargestObjectLimit = 12;
    request.storageIncludeDetails = false;
    request.storageRetentionBeforeSessionId = 23;
    const auto encodedRequest = dedup::encodeDatabaseQueryHelperRequest(request);
    QVERIFY2(
      encodedRequest.has_value(),
      encodedRequest ? "" : qPrintable(encodedRequest.error()));
    const auto decodedRequest = dedup::decodeDatabaseQueryHelperRequest(*encodedRequest);
    QVERIFY2(
      decodedRequest.has_value(),
      decodedRequest ? "" : qPrintable(decodedRequest.error()));
    QCOMPARE(decodedRequest->operation, request.operation);
    QCOMPARE(decodedRequest->storageLargestObjectLimit, 12);
    QVERIFY(!decodedRequest->storageIncludeDetails);
    QCOMPARE(decodedRequest->storageRetentionBeforeSessionId, qint64{23});
    request.storageIncludeDetails = true;
    QVERIFY(!dedup::encodeDatabaseQueryHelperRequest(request).has_value());
    request.storageIncludeDetails = false;

    dedup::DatabaseQueryHelperEvent event;
    event.type = dedup::DatabaseQueryHelperEventType::Result;
    event.operation = dedup::DatabaseQueryHelperOperation::InspectStorage;
    event.success = true;
    event.finalChunk = true;
    event.sequence = 1;
    event.storageDiagnostics.available = true;
    event.storageDiagnostics.summaryComplete = true;
    event.storageDiagnostics.detailsRequested = true;
    event.storageDiagnostics.detailsComplete = true;
    event.storageDiagnostics.measuredAtMs = 123456789;
    event.storageDiagnostics.retentionRequested = true;
    event.storageDiagnostics.retention.available = true;
    event.storageDiagnostics.retention.moreAvailable = true;
    event.storageDiagnostics.retention.beforeSessionId = 23;
    event.storageDiagnostics.retention.nextBeforeSessionId = 7;
    event.storageDiagnostics.retention.measuredAtMs = 123456789;
    event.storageDiagnostics.retention.sessions.push_back(
      {7, 123456700, {QStringLiteral("I:/fixture")}, false, dedup::StorageRetentionReason::ScanIssues});
    event.storageDiagnostics.databasePath = path;
    event.storageDiagnostics.mainBytes = 4096;
    event.storageDiagnostics.walBytes = 0;
    event.storageDiagnostics.pageSize = 4096;
    event.storageDiagnostics.pageCount = 1;
    event.storageDiagnostics.allocatedBytes = 4096;
    event.storageDiagnostics.objectBreakdownAvailable = true;
    event.storageDiagnostics.largestObjects.push_back(
      {QStringLiteral("files"), QStringLiteral("table"), 2048, 7});
    const auto encodedEvent = dedup::encodeDatabaseQueryHelperEvent(event);
    QVERIFY2(
      encodedEvent.has_value(),
      encodedEvent ? "" : qPrintable(encodedEvent.error()));
    const auto decodedEvent = dedup::decodeDatabaseQueryHelperEvent(*encodedEvent);
    QVERIFY2(
      decodedEvent.has_value(),
      decodedEvent ? "" : qPrintable(decodedEvent.error()));
    QCOMPARE(decodedEvent->operation, event.operation);
    QVERIFY(decodedEvent->storageDiagnostics.available);
    QVERIFY(decodedEvent->storageDiagnostics.summaryComplete);
    QVERIFY(decodedEvent->storageDiagnostics.detailsRequested);
    QVERIFY(decodedEvent->storageDiagnostics.detailsComplete);
    QCOMPARE(decodedEvent->storageDiagnostics.measuredAtMs, qint64{123456789});
    QVERIFY(decodedEvent->storageDiagnostics.retentionRequested);
    QCOMPARE(decodedEvent->storageDiagnostics.retention.sessions.size(), 1);
    QCOMPARE(decodedEvent->storageDiagnostics.retention.sessions.first().reason,
             dedup::StorageRetentionReason::ScanIssues);
    QCOMPARE(decodedEvent->storageDiagnostics.retention.nextBeforeSessionId, qint64{7});
    event.storageDiagnostics.retention.sessions.fill(
      event.storageDiagnostics.retention.sessions.first(), dedup::kMaximumStorageRetentionSessions + 1);
    const auto oversized = dedup::encodeDatabaseQueryHelperEvent(event);
    QVERIFY(!oversized || !dedup::decodeDatabaseQueryHelperEvent(*oversized));
    QCOMPARE(decodedEvent->storageDiagnostics.databasePath, path);
    QCOMPARE(decodedEvent->storageDiagnostics.mainBytes, qint64{4096});
    QCOMPARE(decodedEvent->storageDiagnostics.largestObjects.size(), 1);
    QCOMPARE(decodedEvent->storageDiagnostics.largestObjects.first().name,
             QStringLiteral("files"));
    QCOMPARE(decodedEvent->storageDiagnostics.largestObjects.first().rows, qint64{7});

    request.storageLargestObjectLimit =
      dedup::kDatabaseQueryHelperMaxStorageObjectLimit + 1;
    QVERIFY(!dedup::encodeDatabaseQueryHelperRequest(request).has_value());
  }

  void directoryIssueRequestAndEventRoundTripPreservesBoundedPayload()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("issues.sqlite"));
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QVERIFY(file.write("fixture") > 0);
    file.close();

    auto request = makeRequest(path);
    request.operation = dedup::DatabaseQueryHelperOperation::LoadDirectoryIssuePage;
    request.directoryIssuePage.currentSessionId = 17;
    request.directoryIssuePage.sessionFilter =
      DatabaseManager::DirectoryIssueSessionFilter::Current;
    request.directoryIssuePage.activityFilter =
      DatabaseManager::DirectoryIssueActivityFilter::Active;
    request.directoryIssuePage.searchText = QStringLiteral("Metadata");
    request.directoryIssuePage.scopeLocator = QStringLiteral("I:/");
    request.directoryIssuePage.reasonCategory =
      static_cast<int>(dedup::DirectoryIssueReasonCategory::SafeReopenFailure);
    request.directoryIssuePage.beforeLastSeenMs = 123456;
    request.directoryIssuePage.beforeId = 88;
    request.directoryIssuePage.pageSize = 64;
    request.directoryIssuePage.enabledExcludedScopes =
      {QStringLiteral("I:/System Volume Information")};

    const auto encodedRequest = dedup::encodeDatabaseQueryHelperRequest(request);
    QVERIFY2(
      encodedRequest.has_value(),
      encodedRequest ? "" : qPrintable(encodedRequest.error()));
    const auto decodedRequest = dedup::decodeDatabaseQueryHelperRequest(*encodedRequest);
    QVERIFY2(
      decodedRequest.has_value(),
      decodedRequest ? "" : qPrintable(decodedRequest.error()));
    QCOMPARE(decodedRequest->operation, request.operation);
    QCOMPARE(decodedRequest->directoryIssuePage.currentSessionId, qint64{17});
    QCOMPARE(decodedRequest->directoryIssuePage.searchText, QStringLiteral("Metadata"));
    QCOMPARE(decodedRequest->directoryIssuePage.scopeLocator, QStringLiteral("I:/"));
    QCOMPARE(decodedRequest->directoryIssuePage.beforeLastSeenMs, qint64{123456});
    QCOMPARE(decodedRequest->directoryIssuePage.beforeId, qint64{88});
    QCOMPARE(decodedRequest->directoryIssuePage.pageSize, 64);
    QCOMPARE(
      decodedRequest->directoryIssuePage.enabledExcludedScopes,
      QStringList{QStringLiteral("I:/System Volume Information")});

    request.operation = dedup::DatabaseQueryHelperOperation::CountDirectoryIssues;
    request.directoryIssueSessionId = 17;
    request.directoryIssueExcludedScopes =
      {QStringLiteral("I:/System Volume Information")};
    request.directoryIssueIncludeHistory = false;
    const auto activeOnlyRequest = dedup::encodeDatabaseQueryHelperRequest(request);
    QVERIFY2(
      activeOnlyRequest.has_value(),
      activeOnlyRequest ? "" : qPrintable(activeOnlyRequest.error()));
    const auto decodedActiveOnlyRequest =
      dedup::decodeDatabaseQueryHelperRequest(*activeOnlyRequest);
    QVERIFY2(
      decodedActiveOnlyRequest.has_value(),
      decodedActiveOnlyRequest ? "" : qPrintable(decodedActiveOnlyRequest.error()));
    QCOMPARE(
      decodedActiveOnlyRequest->directoryIssueIncludeHistory,
      false);

    DatabaseManager::DirectoryIssueRecord record;
    record.id = 88;
    record.sessionId = 17;
    record.scopeOrdinal = 3;
    record.scopePathKey = QByteArrayLiteral("scope-key");
    record.directoryPathKey = QByteArrayLiteral("directory-key");
    record.scopeLocator = QStringLiteral("I:/");
    record.directoryLocator = QStringLiteral("I:/Metadata");
    record.reasonCategory = dedup::DirectoryIssueReasonCategory::SafeReopenFailure;
    record.reason = QStringLiteral("Directory reopen failed");
    record.firstSeenMs = 1000;
    record.lastSeenMs = 2000;
    record.occurrenceCount = 4;
    record.failureCode = 6;
    record.failureOperation = 2;
    record.nativeErrorDomain = 5;
    record.nativeError = 123;
    record.retryCount = 2;
    record.lastRetryMs = 3000;
    record.resolution = static_cast<int>(dedup::DirectoryIssueResolution::Active);
    record.resolvedMs = 0;
    record.failureDetail = QStringLiteral("sharing violation");
    record.excluded = false;

    dedup::DatabaseQueryHelperEvent event;
    event.type = dedup::DatabaseQueryHelperEventType::Result;
    event.operation = dedup::DatabaseQueryHelperOperation::LoadDirectoryIssuePage;
    event.success = true;
    event.finalChunk = true;
    event.sequence = 1;
    event.directoryIssuePage.rows.push_back(record);
    event.directoryIssuePage.hasMore = true;
    event.directoryIssuePage.nextLastSeenMs = 2000;
    event.directoryIssuePage.nextId = 88;
    event.directoryIssuePage.matchingCount = 1;
    event.directoryIssuePage.activeCount = 1;
    event.directoryIssuePage.totalHistoryCount = 7;

    const auto encodedEvent = dedup::encodeDatabaseQueryHelperEvent(event);
    QVERIFY2(encodedEvent.has_value(), encodedEvent ? "" : qPrintable(encodedEvent.error()));
    const auto decodedEvent = dedup::decodeDatabaseQueryHelperEvent(*encodedEvent);
    QVERIFY2(decodedEvent.has_value(), decodedEvent ? "" : qPrintable(decodedEvent.error()));
    QCOMPARE(decodedEvent->operation, event.operation);
    QCOMPARE(decodedEvent->directoryIssuePage.rows.size(), 1);
    const auto& decodedRecord = decodedEvent->directoryIssuePage.rows.first();
    QCOMPARE(decodedRecord.id, qint64{88});
    QCOMPARE(decodedRecord.sessionId, qint64{17});
    QCOMPARE(decodedRecord.directoryLocator, QStringLiteral("I:/Metadata"));
    QCOMPARE(decodedRecord.reasonCategory, dedup::DirectoryIssueReasonCategory::SafeReopenFailure);
    QCOMPARE(decodedRecord.nativeError, quint32{123});
    QCOMPARE(decodedRecord.retryCount, qint64{2});
    QCOMPARE(decodedEvent->directoryIssuePage.activeCount, qint64{1});
    QCOMPARE(decodedEvent->directoryIssuePage.totalHistoryCount, qint64{7});

    dedup::DatabaseQueryHelperEvent countEvent;
    countEvent.type = dedup::DatabaseQueryHelperEventType::Result;
    countEvent.operation = dedup::DatabaseQueryHelperOperation::CountDirectoryIssues;
    countEvent.success = true;
    countEvent.finalChunk = true;
    countEvent.directoryIssueCounts.activeCount = 2;
    countEvent.directoryIssueCounts.totalHistoryCount = 0;
    countEvent.directoryIssueCounts.historyCountIncluded = false;
    const auto encodedCountEvent = dedup::encodeDatabaseQueryHelperEvent(countEvent);
    QVERIFY2(
      encodedCountEvent.has_value(),
      encodedCountEvent ? "" : qPrintable(encodedCountEvent.error()));
    const auto decodedCountEvent =
      dedup::decodeDatabaseQueryHelperEvent(*encodedCountEvent);
    QVERIFY2(
      decodedCountEvent.has_value(),
      decodedCountEvent ? "" : qPrintable(decodedCountEvent.error()));
    QCOMPARE(decodedCountEvent->directoryIssueCounts.activeCount, qint64{2});
    QVERIFY(!decodedCountEvent->directoryIssueCounts.historyCountIncluded);
  }

  void cacheCleanupRoundTripPreservesTargetedInvalidation()
  {
    dedup::DatabaseQueryHelperEvent event;
    event.type = dedup::DatabaseQueryHelperEventType::Data;
    event.operation = dedup::DatabaseQueryHelperOperation::VerifyCachePage;
    event.sequence = 0;
    event.cacheCleanup.checkedPaths = 1;
    event.cacheCleanup.removedPaths = 1;
    event.cacheCleanup.validationRunId = 42;
    event.cacheCleanup.targetGeneration = 99;
    event.cacheCleanup.excludedPathKeys = {QStringLiteral("C:/fixture/skipped/photo.jpg")};
    event.cacheCleanup.unresolvedFindings.push_back({
      QByteArrayLiteral("excluded-key"),
      QStringLiteral("C:/fixture/skipped/photo.jpg"),
      QByteArrayLiteral("scope-key"),
      QStringLiteral("C:/fixture"),
      DatabaseManager::CacheCleanupResult::FindingReason::Excluded,
      QStringLiteral("The cached path is under a skipped folder.")});
    event.cacheCleanup.affectedPathKeys = {QByteArrayLiteral("canonical-key")};
    event.cacheCleanup.affectedDuplicateGroupKeys = {QStringLiteral("group")};
    event.cacheCleanup.malformedRowsRemoved = 2;
    event.cacheCleanup.duplicateGroupCountDelta = -1;
    event.cacheCleanup.affectedDuplicateGroups.push_back({
      QStringLiteral("group"), QString(64, QLatin1Char('a')), 42, 1, 640, 480, 2, 1});

    const auto encoded = dedup::encodeDatabaseQueryHelperEvent(event);
    QVERIFY2(encoded.has_value(), encoded ? "" : qPrintable(encoded.error()));
    const auto decoded = dedup::decodeDatabaseQueryHelperEvent(*encoded);
    QVERIFY2(decoded.has_value(), decoded ? "" : qPrintable(decoded.error()));
    QCOMPARE(decoded->cacheCleanup.excludedPathKeys, event.cacheCleanup.excludedPathKeys);
    QCOMPARE(decoded->cacheCleanup.unresolvedFindings.size(), 1);
    QCOMPARE(decoded->cacheCleanup.unresolvedFindings.first().reason,
             DatabaseManager::CacheCleanupResult::FindingReason::Excluded);
    QCOMPARE(decoded->cacheCleanup.affectedPathKeys,
             event.cacheCleanup.affectedPathKeys);
    QCOMPARE(decoded->cacheCleanup.affectedDuplicateGroupKeys,
             event.cacheCleanup.affectedDuplicateGroupKeys);
    QCOMPARE(decoded->cacheCleanup.malformedRowsRemoved, 2);
    QCOMPARE(decoded->cacheCleanup.duplicateGroupCountDelta, -1);
    QCOMPARE(decoded->cacheCleanup.affectedDuplicateGroups.size(), 1);
    QCOMPARE(decoded->cacheCleanup.affectedDuplicateGroups.first().occurrencesAfter, 1);
    QCOMPARE(decoded->cacheCleanup.validationRunId, qint64{42});
    QCOMPARE(decoded->cacheCleanup.targetGeneration, qint64{99});
  }

  void manualCacheVerificationRequestAllowsBoundedForegroundSlice()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("manual.sqlite"));
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QVERIFY(file.write("fixture") > 0);
    file.close();

    auto request = makeRequest(path);
    request.operation = dedup::DatabaseQueryHelperOperation::VerifyCachePage;
    request.cacheScope = QDir(directory.path()).absolutePath();
    request.cacheScopePathKey = dedup::binaryPathKeyForDatabase(
      QStringView(request.cacheScope)).value_or(QByteArray{});
    request.cacheMaxRows = 4096;
    request.cacheMaxElapsedMs = 2000;
    request.cacheVerificationMode =
      dedup::DatabaseQueryHelperCacheVerificationMode::ManualFull;
    request.cacheVerificationOrder =
      dedup::DatabaseQueryHelperCacheVerificationOrder::OldestFirst;
    request.cacheRunId = 42;
    request.cacheTargetGeneration = 99;
    request.cachePreferOldest = true;
    request.cacheOrderingLane = dedup::DatabaseQueryHelperCacheOrderingLane::Timestamped;
    request.cacheTimestampLane =
      dedup::DatabaseQueryHelperCacheTimestampLane::SuccessfullyVerified;
    request.cacheCursorLastAttemptMs = 11;
    request.cacheCursorLastSuccessfulMs = 22;
    request.cacheCursorFirstIndexedMs = 33;

    const auto encoded = dedup::encodeDatabaseQueryHelperRequest(request);
    QVERIFY2(encoded.has_value(), encoded ? "" : qPrintable(encoded.error()));
    const auto decoded = dedup::decodeDatabaseQueryHelperRequest(*encoded);
    QVERIFY2(decoded.has_value(), decoded ? "" : qPrintable(decoded.error()));
    QCOMPARE(decoded->cacheMaxRows, 4096);
    QCOMPARE(decoded->cacheMaxElapsedMs, qint64{2000});
    QCOMPARE(decoded->cacheVerificationMode,
             dedup::DatabaseQueryHelperCacheVerificationMode::ManualFull);
    QCOMPARE(decoded->cacheVerificationOrder,
             dedup::DatabaseQueryHelperCacheVerificationOrder::OldestFirst);
    QCOMPARE(decoded->cacheRunId, qint64{42});
    QCOMPARE(decoded->cacheTargetGeneration, quint64{99});
    QVERIFY(decoded->cachePreferOldest);
    QCOMPARE(decoded->cacheOrderingLane,
             dedup::DatabaseQueryHelperCacheOrderingLane::Timestamped);
    QCOMPARE(decoded->cacheTimestampLane,
             dedup::DatabaseQueryHelperCacheTimestampLane::SuccessfullyVerified);
    QCOMPARE(decoded->cacheCursorLastAttemptMs, qint64{11});
    QCOMPARE(decoded->cacheCursorLastSuccessfulMs, qint64{22});
    QCOMPARE(decoded->cacheCursorFirstIndexedMs, qint64{33});
  }

  void protocolRejectsUnknownAndOversizedFrames()
  {
    const QByteArray unknown =
      QByteArrayLiteral("{\"version\":1,\"type\":\"result\",\"operation\":\"load-groups\","
                        "\"success\":true,\"cancelled\":false,\"finalChunk\":true,"
                        "\"sequence\":\"0\",\"totalGroupCount\":\"0\","
                        "\"totalGroupCountKnown\":true,\"stage\":\"\",\"errorMessage\":\"\","
                        "\"unexpected\":true}");
    QVERIFY(!dedup::decodeDatabaseQueryHelperEvent(unknown).has_value());
    const QByteArray oversized(
      dedup::kDatabaseQueryHelperMaxRequestBytes + 1, 'x');
    QVERIFY(!dedup::decodeDatabaseQueryHelperRequest(oversized).has_value());
  }

  void locationIndexRequestFitsTheFullMarkLimit()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("query.sqlite"));
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QVERIFY(file.write("fixture") > 0);
    file.close();
    auto request = makeRequest(path);
    request.operation = dedup::DatabaseQueryHelperOperation::BuildLocationIndex;
    for (int index = 0; index < dedup::kDatabaseQueryHelperMaxMarkedPaths; ++index)
      request.markedPaths.push_back(QStringLiteral("C:/fixture/%1/photo-%2.jpg")
                                      .arg(QString(140, QLatin1Char('d'))).arg(index));
    const auto encoded = dedup::encodeDatabaseQueryHelperRequest(request);
    QVERIFY2(encoded.has_value(), encoded ? "" : qPrintable(encoded.error()));
    QVERIFY(dedup::decodeDatabaseQueryHelperRequest(*encoded).has_value());
  }

  void groupScopeDiscoveryProtocolIsBoundedAndFailsClosed()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("query.sqlite"));
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QVERIFY(file.write("fixture") > 0);
    file.close();
    auto request = makeRequest(path);
    request.operation = dedup::DatabaseQueryHelperOperation::VerifyDuplicateGroupPage;
    request.cacheScope = request.scopes.first();
    request.cacheScopePathKey = dedup::binaryPathKeyForDatabase(
      QStringView(request.cacheScope)).value();
    request.discoverGroupScopes = true;
    const auto encodedRequest = dedup::encodeDatabaseQueryHelperRequest(request);
    QVERIFY2(encodedRequest.has_value(), encodedRequest ? "" : qPrintable(encodedRequest.error()));
    const auto decodedRequest = dedup::decodeDatabaseQueryHelperRequest(*encodedRequest);
    QVERIFY(decodedRequest.has_value());
    QVERIFY(decodedRequest->discoverGroupScopes);
    QCOMPARE(decodedRequest->scopes, request.scopes);
    request.operation = dedup::DatabaseQueryHelperOperation::VerifyCachePage;
    QVERIFY(!dedup::encodeDatabaseQueryHelperRequest(request));

    dedup::DatabaseQueryHelperEvent event;
    event.operation = dedup::DatabaseQueryHelperOperation::VerifyDuplicateGroupPage;
    event.success = true;
    event.groupScopeDiscoveryComplete = true;
    event.groupMemberScopes = request.scopes;
    const auto encodedEvent = dedup::encodeDatabaseQueryHelperEvent(event);
    QVERIFY2(encodedEvent.has_value(), encodedEvent ? "" : qPrintable(encodedEvent.error()));
    const auto decodedEvent = dedup::decodeDatabaseQueryHelperEvent(*encodedEvent);
    QVERIFY(decodedEvent.has_value());
    QVERIFY(decodedEvent->groupScopeDiscoveryComplete);
    QCOMPARE(decodedEvent->groupMemberScopes, event.groupMemberScopes);

    auto object = QJsonDocument::fromJson(*encodedEvent).object();
    object.insert(QStringLiteral("groupScopeDiscoveryComplete"), false);
    QVERIFY(!dedup::decodeDatabaseQueryHelperEvent(QJsonDocument(object).toJson()));
    object.insert(QStringLiteral("groupScopeDiscoveryComplete"), true);
    QJsonArray oversized;
    for (int index = 0; index <= dedup::kDatabaseQueryHelperMaxScopes; ++index)
      oversized.push_back(QStringLiteral("C:/fixture"));
    object.insert(QStringLiteral("groupMemberScopes"), oversized);
    QVERIFY(!dedup::decodeDatabaseQueryHelperEvent(QJsonDocument(object).toJson()));
    event.cancelled = true;
    QVERIFY(!dedup::encodeDatabaseQueryHelperEvent(event));
    event.groupScopeDiscoveryComplete = false;
    event.groupMemberScopes.clear();
    const auto incomplete = dedup::encodeDatabaseQueryHelperEvent(event);
    QVERIFY(incomplete.has_value());
    QVERIFY(!dedup::decodeDatabaseQueryHelperEvent(*incomplete)->groupScopeDiscoveryComplete);
  }

  void clientDiscoversGroupScopesWithoutOpeningUnrelatedRoots()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("group-scopes.sqlite"));
    QString error;
    QVERIFY2(createBulkFilesFixture(path, 2, &error), qPrintable(error));
    QStringList scopes;
    for (int index = 0; index < 7; ++index)
      scopes.push_back(QDir(directory.path()).filePath(QStringLiteral("unavailable-%1").arg(index)));
    const QString connection = QStringLiteral("group_scopes_%1")
      .arg(QUuid::createUuid().toString(QUuid::Id128));
    {
      QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
      const auto closeDatabase = qScopeGuard([&]() {
        database.close();
        database = QSqlDatabase();
        QSqlDatabase::removeDatabase(connection);
      });
      database.setDatabaseName(path);
      QVERIFY(database.open());
      QSqlQuery query(database);
      // Covers publication-swapped names and the limited membership. Both configured roots are
      // unavailable and must never be opened here.
      QVERIFY(query.exec(QStringLiteral("DROP INDEX idx_files_group_active")));
      QVERIFY(query.exec(QStringLiteral("DROP INDEX idx_scan_publish_group_active")));
      QVERIFY(query.exec(QStringLiteral(
        "CREATE INDEX idx_scan_publish_group_active ON files("
        "media_type,hash,size_bytes,width,height) "
        "WHERE typeof(hash)='blob' AND length(hash)=32")));
      QVERIFY(query.exec(QStringLiteral(
        "CREATE INDEX idx_files_group_active ON scan_publish_files("
        "media_type,hash,size_bytes,width,height) "
        "WHERE typeof(hash)='blob' AND length(hash)=32")));
      const auto moveRow = [&](int id, int scope) {
        const QString member = QDir(scopes.at(scope)).filePath(QStringLiteral("cached.jpg"));
        qint64 dirId = 0;
        QString leafName;
        if (!dedup::ensureFileDirectoryForPath(database, member, &dirId, &leafName))
          return false;
        if (!query.prepare(QStringLiteral("UPDATE files SET dir_id=?,leaf_name=? WHERE file_id=?")))
          return false;
        query.addBindValue(dirId);
        query.addBindValue(leafName);
        query.addBindValue(id);
        return query.exec();
      };
      QVERIFY(moveRow(1, 2));
      QVERIFY(moveRow(2, 5));
      auto request = makeRequest(path);
      request.operation = dedup::DatabaseQueryHelperOperation::VerifyDuplicateGroupPage;
      request.group = bulkFixtureGroup();
      request.scopes = scopes;
      request.cacheScope = scopes.first();
      request.cacheScopePathKey = dedup::binaryPathKeyForDatabase(
        QStringView(request.cacheScope)).value();
      request.discoverGroupScopes = true;
      request.verificationGeneration = 1;
      dedup::DatabaseQueryHelperClient client;
      const auto first = client.run(request);
      QVERIFY2(first.success, qPrintable(first.errorMessage));
      QVERIFY(first.groupScopeDiscoveryComplete);
      QCOMPARE(first.groupMemberScopes, QStringList({scopes.at(2), scopes.at(5)}));
      QCOMPARE(first.cacheCleanup.checkedPaths, 0);
      QVERIFY(first.cacheCleanup.sweepSeeds.isEmpty());

      QVERIFY(moveRow(2, 6));
      ++request.verificationGeneration;
      request.recheckChangedContent = true;
      const auto refreshed = client.run(request);
      QVERIFY2(refreshed.success, qPrintable(refreshed.errorMessage));
      QVERIFY(refreshed.groupScopeDiscoveryComplete);
      QCOMPARE(refreshed.groupMemberScopes, QStringList({scopes.at(2), scopes.at(6)}));

      QVERIFY(query.exec(QStringLiteral("DROP INDEX idx_scan_publish_group_active")));
      const auto failed = client.run(request);
      QVERIFY(!failed.success);
      QVERIFY(!failed.groupScopeDiscoveryComplete);
      QVERIFY(failed.groupMemberScopes.isEmpty());
    }
  }

  void clientRejectsMissingSourceBeforeLaunchingHelper()
  {
    dedup::DatabaseQueryHelperClient::Options options;
    options.helperPath = QDir(QCoreApplication::applicationDirPath())
                           .filePath(QStringLiteral("does-not-exist.exe"));
    dedup::DatabaseQueryHelperClient client(options);
    dedup::DatabaseQueryHelperRequest request;
    request.databasePath = QStringLiteral("C:/does-not-exist/cache.sqlite");
    const auto result = client.run(request);
    QCOMPARE(result.errorCode, dedup::DatabaseQueryHelperClient::ErrorCode::InvalidRequest);
    QVERIFY(!result.success);
  }

  void clientCancellationReapsUncooperativeHelper()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("query.sqlite"));
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QVERIFY(file.write("fixture") > 0);
    file.close();

    dedup::DatabaseQueryHelperClient::Options options;
    options.helperPath = QDir(QCoreApplication::applicationDirPath())
                           .filePath(QStringLiteral("fs_dedup_database_relocation_helper_hang.exe"));
    options.cancellationGraceMs = 50;
    dedup::DatabaseQueryHelperClient client(options);
    const auto request = makeRequest(path);
    std::atomic_bool cancellation = false;
    std::thread cancelThread([&cancellation]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(150));
      cancellation.store(true, std::memory_order_release);
    });
    qint64 helperProcessId = 0;
    QStringList messages;
    capturedMessages = &messages;
    const auto previousMessageHandler = qInstallMessageHandler(&captureMessages);
    auto restoreMessageHandler = qScopeGuard([previousMessageHandler]() {
      capturedMessages = nullptr;
      qInstallMessageHandler(previousMessageHandler);
    });
    QElapsedTimer timer;
    timer.start();
    const auto result = client.run(
      request,
      &cancellation,
      {},
      [&helperProcessId](const qint64 processId) { helperProcessId = processId; });
    cancelThread.join();
    QVERIFY(result.cancelled);
    QCOMPARE(result.errorCode, dedup::DatabaseQueryHelperClient::ErrorCode::Cancelled);
    QVERIFY(helperProcessId > 0);
    QVERIFY2(
      std::none_of(
        messages.cbegin(), messages.cend(), [](const QString& message) {
          return message.contains(
            QStringLiteral("QProcess: Destroyed while process"), Qt::CaseInsensitive);
        }),
      qPrintable(messages.join(QStringLiteral("\n"))));
#ifdef Q_OS_WIN
    QVERIFY(!processIsAlive(helperProcessId));
#endif
    QVERIFY2(timer.elapsed() < 2000, qPrintable(QString::number(timer.elapsed())));
  }

  void clientCancellationKillsHelperWithoutSpendingTheGrace()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("query.sqlite"));
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QVERIFY(file.write("fixture") > 0);
    file.close();

    dedup::DatabaseQueryHelperClient::Options options;  // default grace: 250 ms
    options.helperPath = QDir(QCoreApplication::applicationDirPath())
                           .filePath(QStringLiteral("fs_dedup_database_relocation_helper_hang.exe"));
    // terminate() cannot reach a helper without an event loop, so a stop that waits for it burns
    // the whole 250 ms grace and never gives a sample under 200 ms. A loaded machine may need a
    // second try.
    qint64 elapsedMs = 0;
    for (int attempt = 0; attempt < 3; ++attempt)
    {
      dedup::DatabaseQueryHelperClient client(options);
      std::atomic_bool cancellation = false;
      QElapsedTimer sinceCancel;
      const auto result = client.run(
        makeRequest(path), &cancellation, {},
        [&](const qint64) {
          cancellation.store(true, std::memory_order_release);
          sinceCancel.start();
        });
      QVERIFY(result.cancelled);
      QVERIFY(sinceCancel.isValid());
      elapsedMs = sinceCancel.elapsed();
      if (elapsedMs < 200)
      {
        break;
      }
    }
    QVERIFY2(elapsedMs < 200, qPrintable(QString::number(elapsedMs)));
  }

  void clientLoadsRealLoadGroupsViewFixture()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("small-groups.sqlite"));
    QString fixtureError;
    // Eight virtual duplicate rows are enough to show that the view fixture gives a real LoadGroups
    // aggregate. The cancellation test then uses a much larger virtual input.
    QVERIFY2(
      createSlowGroupsViewFixture(path, 3, &fixtureError),
      qPrintable(fixtureError));

    auto request = makeRequest(path);
    request.operation = dedup::DatabaseQueryHelperOperation::LoadGroups;
    request.maxGroups = 1;
    request.offsetGroups = 0;
    request.groupSort = 0;
    request.group = {};
    request.includeTotalGroupCount = true;

    dedup::DatabaseQueryHelperClient client;
    const auto result = client.run(request);
    QVERIFY2(result.success, qPrintable(result.errorMessage));
    QCOMPARE(result.groups.size(), 1);
    QCOMPARE(result.groups.first().occurrences, 8);
    QCOMPARE(result.totalGroupCount, qint64{1});
    QCOMPARE(result.matchingGroupCount, qint64{1});
    QVERIFY(result.totalGroupCountKnown);
    QCOMPARE(result.groups.first().samplePath, QStringLiteral("C:/fixture/generated.jpg"));
  }

  void clientCancellationReapsRealLoadGroupsHelperDuringAggregate()
  {
#ifndef Q_OS_WIN
    QSKIP("The bounded child CPU observation is Windows-specific.");
#else
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("slow-groups.sqlite"));
    QString fixtureError;
    // 2^24 virtual duplicate rows keep the fixture tiny but hold the production GROUP BY/COUNT(*)
    // OVER() query in SQLite long enough for the cancellation monitor to see helper CPU time.
    QVERIFY2(
      createSlowGroupsViewFixture(path, 24, &fixtureError),
      qPrintable(fixtureError));

    auto request = makeRequest(path);
    request.operation = dedup::DatabaseQueryHelperOperation::LoadGroups;
    request.maxGroups = 1;
    request.offsetGroups = 0;
    request.groupSort = 0;
    request.includeTotalGroupCount = true;
    request.groupsSummaryPath = DuplicateQueryService::newGroupsSummaryPath();
    request.groupsSummaryRevision = 1;
    const auto removeSummary = qScopeGuard([&]() {
      DuplicateQueryService::removeGroupsSummary(request.groupsSummaryPath);
    });

    dedup::DatabaseQueryHelperClient client;
    std::atomic_bool cancellation = false;
    std::atomic_bool progressSeen = false;
    std::atomic_bool monitorStop = false;
    std::atomic_bool observedBusy = false;
    std::atomic<qint64> observedCpuDeltaMs{-1};
    std::atomic<qint64> cancellationIssuedMs{-1};
    qint64 helperProcessId = 0;
    std::thread monitorThread;
    auto stopMonitor = qScopeGuard([&]() {
      monitorStop.store(true, std::memory_order_release);
      if (monitorThread.joinable())
        monitorThread.join();
    });

    QStringList messages;
    capturedMessages = &messages;
    const auto previousMessageHandler = qInstallMessageHandler(&captureMessages);
    auto restoreMessageHandler = qScopeGuard([previousMessageHandler]() {
      capturedMessages = nullptr;
      qInstallMessageHandler(previousMessageHandler);
    });

    QElapsedTimer timer;
    timer.start();
    const auto startedAt = std::chrono::steady_clock::now();
    const auto elapsedSinceStartMs = [&startedAt]() -> qint64 {
      return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - startedAt)
        .count();
    };
    const auto result = client.run(
      request,
      &cancellation,
      [&progressSeen](const dedup::DatabaseQueryHelperEvent& event) {
        if (event.type == dedup::DatabaseQueryHelperEventType::Progress
            && event.stage == QStringLiteral("Opening read-only database"))
        {
          progressSeen.store(true, std::memory_order_release);
        }
      },
      [&helperProcessId, &monitorThread, &monitorStop, &progressSeen, &observedBusy,
       &observedCpuDeltaMs, &cancellation, &cancellationIssuedMs, &elapsedSinceStartMs](
        const qint64 processId) {
        helperProcessId = processId;
        monitorThread = std::thread(
          [processId, &monitorStop, &progressSeen, &observedBusy, &observedCpuDeltaMs,
           &cancellation, &cancellationIssuedMs, &elapsedSinceStartMs]() {
            QElapsedTimer monitorTimer;
            monitorTimer.start();
            while (!monitorStop.load(std::memory_order_acquire)
                   && !progressSeen.load(std::memory_order_acquire)
                   && monitorTimer.elapsed() < 15000)
            {
              std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }

            qint64 baselineCpuMs = -1;
            while (!monitorStop.load(std::memory_order_acquire)
                   && processIsAlive(processId) && monitorTimer.elapsed() < 15000)
            {
              if (progressSeen.load(std::memory_order_acquire))
              {
                qint64 currentCpuMs = 0;
                if (processCpuMilliseconds(processId, &currentCpuMs))
                {
                  if (baselineCpuMs < 0)
                    baselineCpuMs = currentCpuMs;
                  const qint64 deltaMs = currentCpuMs - baselineCpuMs;
                  if (deltaMs >= 50)
                  {
                    observedCpuDeltaMs.store(deltaMs, std::memory_order_release);
                    observedBusy.store(true, std::memory_order_release);
                    cancellationIssuedMs.store(
                      elapsedSinceStartMs(), std::memory_order_release);
                    cancellation.store(true, std::memory_order_release);
                    return;
                  }
                }
              }
              std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }

            // Limits the test time if a platform or build changes the child CPU accounting
            // resolution. The assertions below still fail if cancellation was not seen during real
            // SQL work.
            cancellationIssuedMs.store(
              elapsedSinceStartMs(), std::memory_order_release);
            cancellation.store(true, std::memory_order_release);
          });
      });
    const qint64 clientReturnedMs = elapsedSinceStartMs();

    stopMonitor.dismiss();
    monitorStop.store(true, std::memory_order_release);
    if (monitorThread.joinable())
      monitorThread.join();
    capturedMessages = nullptr;
    qInstallMessageHandler(previousMessageHandler);
    restoreMessageHandler.dismiss();

    QVERIFY(progressSeen.load(std::memory_order_acquire));
    QVERIFY2(
      observedBusy.load(std::memory_order_acquire),
      qPrintable(QStringLiteral("The real LoadGroups helper did not reach measurable SQL CPU; "
                               "observed delta=%1 ms, elapsed=%2 ms.")
                   .arg(observedCpuDeltaMs.load(std::memory_order_acquire))
                   .arg(timer.elapsed())));
    QVERIFY(result.cancelled);
    // Cancelling keeps the file (a completed summary stays valid), so what a killed build leaves
    // behind must never read as a complete summary. The rollback journal restores the empty
    // reservation on the next open.
    if (QFileInfo::exists(request.groupsSummaryPath))
    {
      const QString leftover =
        QStringLiteral("summary_leftover_") + QUuid::createUuid().toString(QUuid::Id128);
      {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), leftover);
        db.setDatabaseName(request.groupsSummaryPath);
        QVERIFY(db.open());
        QSqlQuery meta(db);
        QVERIFY(!meta.exec(QStringLiteral("SELECT cache_key FROM summary_meta")) || !meta.next());
        meta.finish();
        db.close();
      }
      QSqlDatabase::removeDatabase(leftover);
    }
    QCOMPARE(result.errorCode, dedup::DatabaseQueryHelperClient::ErrorCode::Cancelled);
    QVERIFY(helperProcessId > 0);
    QVERIFY(!processIsAlive(helperProcessId));
    const qint64 issuedMs = cancellationIssuedMs.load(std::memory_order_acquire);
    QVERIFY2(
      issuedMs >= 0,
      qPrintable(QStringLiteral("Cancellation was never issued; client elapsed=%1 ms.")
                   .arg(clientReturnedMs)));
    QVERIFY2(
      clientReturnedMs >= issuedMs,
      qPrintable(QStringLiteral("Client returned before cancellation: returned=%1 ms, issued=%2 ms.")
                   .arg(clientReturnedMs)
                   .arg(issuedMs)));
    QVERIFY2(
      clientReturnedMs - issuedMs <= 2000,
      qPrintable(QStringLiteral("Helper return/reap exceeded 2 s after cancellation: %1 ms.")
                   .arg(clientReturnedMs - issuedMs)));
    QVERIFY2(
      std::none_of(
        messages.cbegin(), messages.cend(), [](const QString& message) {
          return message.contains(
            QStringLiteral("QProcess: Destroyed while process"), Qt::CaseInsensitive);
        }),
      qPrintable(messages.join(QStringLiteral("\n"))));
    QVERIFY2(timer.elapsed() < 20000, qPrintable(QString::number(timer.elapsed())));
#endif
  }

  void directoryIssueHelperCancellationReapsUncooperativeProcess()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("issues.sqlite"));
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QVERIFY(file.write("fixture") > 0);
    file.close();

    dedup::DatabaseQueryHelperClient::Options options;
    options.helperPath = QDir(QCoreApplication::applicationDirPath())
                           .filePath(QStringLiteral("fs_dedup_database_relocation_helper_hang.exe"));
    options.cancellationGraceMs = 50;
    dedup::DatabaseQueryHelperClient client(options);
    auto request = makeRequest(path);
    request.operation = dedup::DatabaseQueryHelperOperation::CountDirectoryIssues;
    request.directoryIssueSessionId = 17;
    request.directoryIssueExcludedScopes = {QStringLiteral("I:/System Volume Information")};
    std::atomic_bool cancellation = false;
    std::thread cancelThread([&cancellation]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(150));
      cancellation.store(true, std::memory_order_release);
    });
    QElapsedTimer timer;
    timer.start();
    const auto result = client.run(request, &cancellation);
    cancelThread.join();
    QVERIFY(result.cancelled);
    QCOMPARE(result.errorCode, dedup::DatabaseQueryHelperClient::ErrorCode::Cancelled);
    QVERIFY2(timer.elapsed() < 2000, qPrintable(QString::number(timer.elapsed())));
#ifdef Q_OS_WIN
    QVERIFY(!processIsAlive(result.helperProcessId));
#endif
  }

  void clientInspectsStorageInDisposableHelper()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("storage.sqlite"));
    const QString connection = QStringLiteral("storage_helper_fixture_%1")
                                 .arg(QUuid::createUuid().toString(QUuid::Id128));
    {
      QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
      database.setDatabaseName(path);
      QVERIFY2(database.open(), qPrintable(database.lastError().text()));
      QSqlQuery query(database);
      QVERIFY2(
        query.exec(QStringLiteral(
          "CREATE TABLE fixture(id INTEGER PRIMARY KEY, value TEXT NOT NULL)")),
        qPrintable(query.lastError().text()));
      QVERIFY(query.exec(QStringLiteral("INSERT INTO fixture(value) VALUES ('one')")));
      database.close();
    }
    QSqlDatabase::removeDatabase(connection);

    auto request = makeRequest(path);
    request.operation = dedup::DatabaseQueryHelperOperation::InspectStorage;
    request.storageLargestObjectLimit = dedup::kDatabaseQueryHelperDefaultStorageObjectLimit;
    dedup::DatabaseQueryHelperClient client;
    const auto result = client.run(request);
    QVERIFY2(result.success, qPrintable(result.errorMessage));
    QVERIFY(result.storageDiagnostics.available);
    QCOMPARE(
      result.storageDiagnostics.databasePath,
      QFileInfo(path).absoluteFilePath());
    QVERIFY(result.storageDiagnostics.pageSize > 0);
    QVERIFY(result.storageDiagnostics.pageCount > 0);
    QVERIFY(result.storageDiagnostics.largestObjects.size()
            <= dedup::kDatabaseQueryHelperDefaultStorageObjectLimit);
    QVERIFY(result.helperProcessId > 0);
    QVERIFY(result.storageDiagnostics.detailsRequested);
    request.storageIncludeDetails = false;
    const auto summary = client.run(request);
    QVERIFY2(summary.success, qPrintable(summary.errorMessage));
    QVERIFY(summary.storageDiagnostics.summaryComplete);
    QVERIFY(!summary.storageDiagnostics.detailsRequested);
    QVERIFY(!summary.storageDiagnostics.detailsComplete);
    QVERIFY(summary.storageDiagnostics.measuredAtMs > 0);
    QCOMPARE(summary.storageDiagnostics.mainBytes, result.storageDiagnostics.mainBytes);
    QCOMPARE(summary.storageDiagnostics.pageCount, result.storageDiagnostics.pageCount);
    QCOMPARE(summary.storageDiagnostics.canonicalFileRows, qint64{-1});
    QVERIFY(summary.storageDiagnostics.largestObjects.isEmpty());
  }

  void clientStorageDiagnosticsCancellationReapsUncooperativeHelper()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("storage.sqlite"));
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QVERIFY(file.write("fixture") > 0);
    file.close();

    dedup::DatabaseQueryHelperClient::Options options;
    options.helperPath = QDir(QCoreApplication::applicationDirPath())
                           .filePath(QStringLiteral("fs_dedup_database_relocation_helper_hang.exe"));
    options.cancellationGraceMs = 50;
    options.wallTimeoutMs = dedup::kDatabaseQueryHelperStorageDiagnosticsTimeoutMs;
    dedup::DatabaseQueryHelperClient client(options);
    auto request = makeRequest(path);
    request.operation = dedup::DatabaseQueryHelperOperation::InspectStorage;
    std::atomic_bool cancellation = false;
    std::thread cancelThread([&cancellation]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(150));
      cancellation.store(true, std::memory_order_release);
    });
    QElapsedTimer timer;
    timer.start();
    const auto result = client.run(request, &cancellation);
    cancelThread.join();
    QVERIFY(result.cancelled);
    QCOMPARE(result.errorCode, dedup::DatabaseQueryHelperClient::ErrorCode::Cancelled);
    QVERIFY(result.helperProcessId > 0);
    QVERIFY2(timer.elapsed() < 2000, qPrintable(QString::number(timer.elapsed())));
#ifdef Q_OS_WIN
    QVERIFY(!processIsAlive(result.helperProcessId));
#endif
  }

  void clientStorageDiagnosticsTimeoutIsBoundedAndReapsHelper()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("storage.sqlite"));
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QVERIFY(file.write("fixture") > 0);
    file.close();

    dedup::DatabaseQueryHelperClient::Options options;
    options.helperPath = QDir(QCoreApplication::applicationDirPath())
                           .filePath(QStringLiteral("fs_dedup_database_relocation_helper_hang.exe"));
    options.wallTimeoutMs = 250;
    options.cancellationGraceMs = 50;
    dedup::DatabaseQueryHelperClient client(options);
    auto request = makeRequest(path);
    request.operation = dedup::DatabaseQueryHelperOperation::InspectStorage;
    QElapsedTimer timer;
    timer.start();
    const auto result = client.run(request);
    QVERIFY(!result.success);
    QVERIFY(result.helperFailed);
    QCOMPARE(result.errorCode, dedup::DatabaseQueryHelperClient::ErrorCode::TimedOut);
    QVERIFY(result.helperProcessId > 0);
    QVERIFY2(timer.elapsed() < 2000, qPrintable(QString::number(timer.elapsed())));
#ifdef Q_OS_WIN
    QVERIFY(!processIsAlive(result.helperProcessId));
#endif
  }

  void groupSummaryReusesSortedPages()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("sorted-summary.sqlite"));
    QString error;
    QVERIFY2(createBulkFilesFixture(path, 30, &error), qPrintable(error));
    const QString connection = QStringLiteral("summary_sort_seed_") + QUuid::createUuid().toString(QUuid::Id128);
    {
      QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
      db.setDatabaseName(path);
      QVERIFY(db.open());
      QSqlQuery update(db);
      // a/b have equal totals but different savings; c has the smallest
      // nonzero total and the largest savings; a/d tie; e reclaims zero.
      const int boundaries[] = {0, 4, 12, 24, 28, 30};
      const int sizes[] = {100, 50, 32, 100, 0};
      for (int group = 0; group < 5; ++group)
      {
        QVERIFY(update.prepare(QStringLiteral(
          "UPDATE files SET hash=?,size_bytes=?,created_ms=?,modified_ms=?,accessed_ms=0 "
          "WHERE file_id>? AND file_id<=?")));
        update.addBindValue(QByteArray::fromHex(QByteArray(64, static_cast<char>('a' + group))));
        update.addBindValue(sizes[group]);
        update.addBindValue(group == 0 ? 0 : group == 1 ? 2 : 1);
        update.addBindValue(group == 0 ? 10 : group == 1 ? 30 : 20);
        update.addBindValue(boundaries[group]);
        update.addBindValue(boundaries[group + 1]);
        QVERIFY2(update.exec(), qPrintable(update.lastError().text()));
      }
      QVERIFY(update.exec(QStringLiteral("INSERT INTO scan_discovery_sessions VALUES(1,0)")));
      QVERIFY(update.exec(QStringLiteral("UPDATE files SET discovery_session_id=1 WHERE file_id>12")));
    }
    QSqlDatabase::removeDatabase(connection);
    auto request = makeRequest(path);
    request.operation = dedup::DatabaseQueryHelperOperation::LoadGroups;
    request.group = {};
    request.maxGroups = 2;
    request.groupsSummaryPath = DuplicateQueryService::newGroupsSummaryPath();
    request.groupsSummaryRevision = 1;
    const auto removeSummary = qScopeGuard([&]() {
      DuplicateQueryService::removeGroupsSummary(request.groupsSummaryPath);
    });
    dedup::DatabaseQueryHelperClient client;
    for (int sort = 0; sort <= 7; ++sort)
    {
      request.groupSort = sort;
      request.minimumCopies = sort >= 6 || sort % 2 == 0 ? 2 : 8;
      for (const int offset : {0, 2, 4, 99})
      {
        request.offsetGroups = offset;
        auto directRequest = request;
        directRequest.groupsSummaryPath.clear();
        const auto direct = client.run(directRequest);
        QVERIFY2(direct.success, qPrintable(direct.errorMessage));
        const auto cached = client.run(request);
        QVERIFY2(cached.success, qPrintable(cached.errorMessage));
        QVERIFY2(cached.manifestPath == request.groupsSummaryPath,
                 qPrintable(QString::fromUtf8(cached.standardError)));
        QCOMPARE(cached.groupsSummaryCacheHit, sort != 0 || offset != 0);
        QVERIFY2(cached.groupsLoadPhaseTimings.contains(
                   cached.groupsSummaryCacheHit ? QStringLiteral("read=") : QStringLiteral("index=")),
                 qPrintable(cached.groupsLoadPhaseTimings));
        // A hit never builds; the one miss must.
        QVERIFY2(cached.groupsLoadPhaseTimings.contains(QStringLiteral("step1=")) != cached.groupsSummaryCacheHit,
                 qPrintable(cached.groupsLoadPhaseTimings));
        QVERIFY2(direct.groupsLoadPhaseTimings.contains(QStringLiteral("direct=")),
                 qPrintable(direct.groupsLoadPhaseTimings));
        QCOMPARE(cached.totalGroupCount, qint64{5});
        QCOMPARE(cached.totalGroupCount, direct.totalGroupCount);
        QCOMPARE(cached.matchingGroupCount, request.minimumCopies == 2 ? qint64{5} : qint64{2});
        QCOMPARE(cached.matchingGroupCount, direct.matchingGroupCount);
        QVERIFY(cached.totalGroupCountKnown);
        QCOMPARE(cached.groups.size(), direct.groups.size());
        QCOMPARE(cached.groups.size(), qMin(qint64{2}, qMax(qint64{0}, cached.matchingGroupCount - offset)));
        for (qsizetype row = 0; row < cached.groups.size(); ++row)
        {
          const auto& actual = cached.groups.at(row);
          const auto& expected = direct.groups.at(row);
          QCOMPARE(actual.key, expected.key);
          QCOMPARE(actual.occurrences, expected.occurrences);
          QCOMPARE(actual.totalBytes, expected.totalBytes);
          QCOMPARE(actual.oldestMs, expected.oldestMs);
          QCOMPARE(actual.newestMs, expected.newestMs);
          QCOMPARE(actual.samplePath, expected.samplePath);
          QCOMPARE(actual.containsPartialResult, expected.containsPartialResult);
          QVERIFY(actual.occurrences >= request.minimumCopies);
          if (sort >= 6)
          {
            const QByteArray expectedHashes = sort == 6 ? QByteArray("cbade") : QByteArray("eadbc");
            QCOMPARE(actual.hashHex, QString(64, QLatin1Char(expectedHashes.at(offset + row))));
            const qint64 expectedSavings[] = {300, 350, 352, 300, 0};
            QCOMPARE(actual.totalBytes - actual.sizeBytes,
                     expectedSavings[expectedHashes.at(offset + row) - 'a']);
          }
        }
      }
    }
    // Threshold changes share one unfiltered summary, including the inclusive boundaries and a view
    // with no matching rows.
    request.groupSort = 0;
    request.offsetGroups = 0;
    const QByteArray summaryBefore = [&]() {
      QFile file(request.groupsSummaryPath);
      return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
    }();
    QVERIFY(!summaryBefore.isEmpty());
    for (const int minimum : {4, 5, 8, 9, 12, 13, std::numeric_limits<int>::max()})
    {
      request.minimumCopies = minimum;
      auto directRequest = request;
      directRequest.groupsSummaryPath.clear();
      const auto direct = client.run(directRequest);
      QVERIFY2(direct.success, qPrintable(direct.errorMessage));
      const auto cached = client.run(request);
      QVERIFY2(cached.success, qPrintable(cached.errorMessage));
      QVERIFY(cached.groupsSummaryCacheHit);
      QVERIFY2(!cached.groupsLoadPhaseTimings.contains(QStringLiteral("step1=")),
               qPrintable(cached.groupsLoadPhaseTimings));
      const qint64 matching = minimum <= 4 ? 4 : minimum <= 8 ? 2 : minimum <= 12 ? 1 : 0;
      QCOMPARE(cached.totalGroupCount, qint64{5});
      QCOMPARE(direct.totalGroupCount, qint64{5});
      QCOMPARE(cached.matchingGroupCount, matching);
      QCOMPARE(direct.matchingGroupCount, matching);
      QCOMPARE(cached.groups.size(), qMin(qint64{2}, matching));
      QCOMPARE(direct.groups.size(), cached.groups.size());
      for (qsizetype index = 0; index < cached.groups.size(); ++index)
        QCOMPARE(cached.groups.at(index).key, direct.groups.at(index).key);
    }
    QFile summaryFile(request.groupsSummaryPath);
    QVERIFY(summaryFile.open(QIODevice::ReadOnly));
    QCOMPARE(summaryFile.readAll(), summaryBefore);
    summaryFile.close();

    auto progressiveRequest = request;
    progressiveRequest.groupsSummaryPath.clear();
    progressiveRequest.minimumCopies = 8;
    progressiveRequest.includeTotalGroupCount = false;
    const auto progressive = client.run(progressiveRequest);
    QVERIFY2(progressive.success, qPrintable(progressive.errorMessage));
    QVERIFY(!progressive.totalGroupCountKnown);
    QCOMPARE(progressive.groups.size(), 2);
    for (const auto& group : progressive.groups)
      QVERIFY(group.occurrences >= 8);
    progressiveRequest.includeTotalGroupCount = true;
    progressiveRequest.maxGroups = 0;
    const auto countOnly = client.run(progressiveRequest);
    QVERIFY2(countOnly.success, qPrintable(countOnly.errorMessage));
    QVERIFY(countOnly.groups.isEmpty());
    QCOMPARE(countOnly.totalGroupCount, qint64{5});
    QCOMPARE(countOnly.matchingGroupCount, qint64{2});
  }

  void cancelledSummaryRequestKeepsSummaryFile()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("cancelled-summary.sqlite"));
    QString error;
    QVERIFY2(createBulkFilesFixture(path, 4, &error), qPrintable(error));
    auto request = makeRequest(path);
    request.operation = dedup::DatabaseQueryHelperOperation::LoadGroups;
    request.group = {};
    request.groupsSummaryPath = DuplicateQueryService::newGroupsSummaryPath();
    request.groupsSummaryRevision = 1;
    const auto removeSummary = qScopeGuard([&]() {
      DuplicateQueryService::removeGroupsSummary(request.groupsSummaryPath);
    });
    dedup::DatabaseQueryHelperClient client;
    const auto built = client.run(request);
    QVERIFY2(built.success, qPrintable(built.errorMessage));
    QVERIFY(QFileInfo::exists(request.groupsSummaryPath));
    // A cancelled request leaves a completed summary alone, so the next request must be served from
    // it without a rebuild.
    std::atomic_bool cancelToken{true};
    const auto cancelled = client.run(request, &cancelToken);
    QVERIFY(!cancelled.success);
    QVERIFY(QFileInfo::exists(request.groupsSummaryPath));
    const auto reread = client.run(request);
    QVERIFY2(reread.success, qPrintable(reread.errorMessage));
    QVERIFY(reread.groupsSummaryCacheHit);
  }

  void groupSummaryIgnoresGenerationAndEpochBumps()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("epoch-summary.sqlite"));
    QString error;
    QVERIFY2(createBulkFilesFixture(path, 4, &error), qPrintable(error));
    auto request = makeRequest(path);
    request.operation = dedup::DatabaseQueryHelperOperation::LoadGroups;
    request.group = {};
    request.groupsSummaryPath = DuplicateQueryService::newGroupsSummaryPath();
    request.groupsSummaryRevision = 1;
    request.committedResultsGeneration = 1;
    request.dataEpoch = 1;
    const auto removeSummary = qScopeGuard([&]() {
      DuplicateQueryService::removeGroupsSummary(request.groupsSummaryPath);
    });
    dedup::DatabaseQueryHelperClient client;
    const auto built = client.run(request);
    QVERIFY2(built.success, qPrintable(built.errorMessage));
    QVERIFY(!built.groupsSummaryCacheHit);
    // The summary revision alone versions the source data (see groupsSummaryKey).
    ++request.committedResultsGeneration;
    ++request.dataEpoch;
    const auto reread = client.run(request);
    QVERIFY2(reread.success, qPrintable(reread.errorMessage));
    QVERIFY(reread.groupsSummaryCacheHit);
    QVERIFY2(!reread.groupsLoadPhaseTimings.contains(QStringLiteral("step1=")),
             qPrintable(reread.groupsLoadPhaseTimings));
  }

  void groupSummaryInvalidatesAfterViewAndDataChanges()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("changing-summary.sqlite"));
    QString error;
    QVERIFY2(createBulkFilesFixture(path, 4, &error), qPrintable(error));
    auto request = makeRequest(path);
    request.operation = dedup::DatabaseQueryHelperOperation::LoadGroups;
    request.group = {};
    request.groupsSummaryPath = DuplicateQueryService::newGroupsSummaryPath();
    request.groupsSummaryRevision = 1;
    const auto removeSummary = qScopeGuard([&]() {
      DuplicateQueryService::removeGroupsSummary(request.groupsSummaryPath);
    });
    dedup::DatabaseQueryHelperClient client;
    auto result = client.run(request);
    QVERIFY2(result.success, qPrintable(result.errorMessage));
    QCOMPARE(result.groups.size(), 1);
    QCOMPARE(result.groups.first().occurrences, 4);
    QVERIFY(!result.groupsSummaryCacheHit);
    result = client.run(request);
    QVERIFY(result.success);
    QVERIFY(result.groupsSummaryCacheHit);

    request.excludedScopes.push_back(QStringLiteral("C:/fixture"));
    result = client.run(request);
    QVERIFY2(result.success, qPrintable(result.errorMessage));
    QVERIFY(!result.groupsSummaryCacheHit);
    QCOMPARE(result.totalGroupCount, qint64{0});
    QVERIFY(result.groups.isEmpty());
    request.excludedScopes.removeLast();
    result = client.run(request);
    QVERIFY(result.success);
    QCOMPARE(result.groups.first().occurrences, 4);
    QVERIFY(!result.groupsSummaryCacheHit);

    const QString connection = QStringLiteral("summary_change_") + QUuid::createUuid().toString(QUuid::Id128);
    QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
    const auto close = qScopeGuard([&]() {
      db.close();
      db = QSqlDatabase();
      QSqlDatabase::removeDatabase(connection);
    });
    db.setDatabaseName(path);
    QVERIFY(db.open());
    {
      QSqlQuery update(db);
      QVERIFY(update.exec(QStringLiteral("DELETE FROM files WHERE file_id=4")));
    }
    // A known change set patches only that group instead of rebuilding.
    request.groupsSummaryPatchBaseRevision = request.groupsSummaryRevision;
    request.groupsSummaryPatchGroupKeys = {result.groups.first().key};
    ++request.groupsSummaryRevision;
    result = client.run(request);
    QVERIFY2(result.success, qPrintable(result.errorMessage));
    QCOMPARE(result.groups.first().occurrences, 3);
    QCOMPARE(result.totalGroupCount, qint64{1});
    QVERIFY(result.groupsSummaryCacheHit);
    QVERIFY2(result.groupsLoadPhaseTimings.contains(QStringLiteral("patch=")),
             qPrintable(result.groupsLoadPhaseTimings));
    // Findings are not part of the summary key. Their writer reports the groups it changed and the
    // summary patches only those.
    const QString groupKey = result.groups.first().key;
    const auto patchTo = [&](const QStringList& keys) {
      request.groupsSummaryPatchBaseRevision = request.groupsSummaryRevision;
      request.groupsSummaryPatchGroupKeys = keys;
      ++request.groupsSummaryRevision;
      return client.run(request);
    };
    const auto directOccurrences = [&]() {
      auto direct = request;
      direct.groupsSummaryPath.clear();
      direct.groupsSummaryPatchBaseRevision = 0;
      direct.groupsSummaryPatchGroupKeys.clear();
      const auto loaded = client.run(direct);
      return loaded.success && !loaded.groups.isEmpty() ? loaded.groups.first().occurrences : -1;
    };
    {
      QSqlQuery update(db);
      QVERIFY(update.exec(QStringLiteral(
        "CREATE TABLE cache_validation_findings("
        "path_key BLOB PRIMARY KEY,path TEXT NOT NULL DEFAULT '',resolved_ms INTEGER)")));
      QVERIFY(update.exec(QStringLiteral(
        "INSERT INTO cache_validation_findings(path_key,path,resolved_ms) "
        "SELECT dir.dir_key || CAST(files.leaf_name AS BLOB), "
        "dir.dir_path || files.leaf_name, NULL "
        "FROM files JOIN file_directories AS dir ON dir.dir_id = files.dir_id "
        "WHERE files.file_id=3")));
    }
    result = patchTo({groupKey});
    QVERIFY2(result.success, qPrintable(result.errorMessage));
    QVERIFY(result.groupsSummaryCacheHit);
    QCOMPARE(result.groups.first().occurrences, 2);
    QCOMPARE(directOccurrences(), 2);
    {
      QSqlQuery update(db);
      QVERIFY(update.exec(QStringLiteral("UPDATE cache_validation_findings SET resolved_ms=1")));
    }
    result = patchTo({groupKey});
    QVERIFY2(result.success, qPrintable(result.errorMessage));
    QVERIFY(result.groupsSummaryCacheHit);
    QCOMPARE(result.groups.first().occurrences, 3);
    QCOMPARE(directOccurrences(), 3);
    // An unreported change with a stale base must rebuild, never patch.
    {
      QSqlQuery update(db);
      QVERIFY(update.exec(QStringLiteral("UPDATE scan_runs SET finished_ms=0")));
    }
    request.groupsSummaryPatchBaseRevision = request.groupsSummaryRevision - 1;
    request.groupsSummaryPatchGroupKeys = {groupKey};
    ++request.groupsSummaryRevision;
    result = client.run(request);
    QVERIFY2(result.success, qPrintable(result.errorMessage));
    QVERIFY(!result.groupsSummaryCacheHit);
    QCOMPARE(result.totalGroupCount, qint64{0});
    QVERIFY(result.groups.isEmpty());
  }

  void groupSummaryPageQueriesWalkSortIndexes()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("indexed-summary.sqlite"));
    QString error;
    QVERIFY2(createBulkFilesFixture(path, 4, &error), qPrintable(error));
    auto request = makeRequest(path);
    request.operation = dedup::DatabaseQueryHelperOperation::LoadGroups;
    request.group = {};
    request.groupsSummaryPath = DuplicateQueryService::newGroupsSummaryPath();
    request.groupsSummaryRevision = 1;
    // The build indexes sort 0 and the requesting sort; other sorts scan the summary.
    request.groupSort = 6;
    const auto removeSummary = qScopeGuard([&]() {
      DuplicateQueryService::removeGroupsSummary(request.groupsSummaryPath);
    });
    dedup::DatabaseQueryHelperClient client;
    const auto built = client.run(request);
    QVERIFY2(built.success, qPrintable(built.errorMessage));
    QCOMPARE(built.manifestPath, request.groupsSummaryPath);
    // Copied from duplicateGroupOrderByClause() and from the page query in
    // DatabaseManager::loadDuplicateGroupsSummaryFromDatabase. The copies have to match.
    const QStringList orderBy{
      QStringLiteral("copies DESC, total_size DESC, hash ASC, size_bytes ASC, "
                     "media_type ASC, width ASC, height ASC"),
      QStringLiteral("total_size DESC, copies DESC, hash ASC, size_bytes ASC, "
                     "media_type ASC, width ASC, height ASC"),
      QStringLiteral("total_size ASC, copies DESC, hash ASC, size_bytes ASC, "
                     "media_type ASC, width ASC, height ASC"),
      QStringLiteral("size_bytes DESC, copies DESC, hash ASC, media_type ASC, width ASC, height ASC"),
      QStringLiteral("CASE WHEN oldest_touch <= 0 THEN 1 ELSE 0 END ASC, "
                     "oldest_touch ASC, copies DESC, hash ASC, size_bytes ASC, "
                     "media_type ASC, width ASC, height ASC"),
      QStringLiteral("newest_touch DESC, copies DESC, hash ASC, size_bytes ASC, "
                     "media_type ASC, width ASC, height ASC"),
      QStringLiteral("(total_size - size_bytes) DESC, copies DESC, hash ASC, size_bytes ASC, "
                     "media_type ASC, width ASC, height ASC"),
      QStringLiteral("(total_size - size_bytes) ASC, copies DESC, hash ASC, size_bytes ASC, "
                     "media_type ASC, width ASC, height ASC")};
    const QString connection = QStringLiteral("summary_plan_") + QUuid::createUuid().toString(QUuid::Id128);
    const auto assertIndexPlan = [&](const int sort, const int minimumCopies) {
      const auto removeConn = qScopeGuard([&]() { QSqlDatabase::removeDatabase(connection); });
      QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
      const auto closeDb = qScopeGuard([&]() {
        db.close();
        db = QSqlDatabase();
      });
      db.setDatabaseName(request.groupsSummaryPath);
      db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
      QVERIFY2(db.open(), qPrintable(db.lastError().text()));
      {
        QSqlQuery plan(db);
        QVERIFY(plan.prepare(
          QStringLiteral("EXPLAIN QUERY PLAN SELECT hash,size_bytes,media_type,width,height,copies,"
                         "total_size,oldest_touch,newest_touch,sample_path,contains_partial FROM groups ")
          + (minimumCopies > 2 ? QStringLiteral("WHERE copies >= ? ") : QString())
          + QStringLiteral("ORDER BY ") + orderBy.at(sort) + QStringLiteral(" LIMIT ? OFFSET ?")));
        if (minimumCopies > 2)
          plan.addBindValue(minimumCopies);
        plan.addBindValue(2);
        plan.addBindValue(0);
        QVERIFY2(plan.exec(), qPrintable(plan.lastError().text()));
        QStringList details;
        while (plan.next())
          details << plan.value(3).toString();
        const QString text = details.join(QLatin1Char('\n'));
        QVERIFY2(!text.contains(QStringLiteral("TEMP B-TREE")),
                 qPrintable(QStringLiteral("sort %1, minimum %2:\n%3").arg(sort).arg(minimumCopies).arg(text)));
      }
    };
    const auto hasIndex = [&](const QString& indexName) {
      bool found = false;
      {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        db.setDatabaseName(request.groupsSummaryPath);
        db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
        if (db.open())
        {
          QSqlQuery q(db);
          if (q.prepare(QStringLiteral("SELECT 1 FROM sqlite_schema WHERE type='index' AND name=?")))
          {
            q.addBindValue(indexName);
            found = q.exec() && q.next();
          }
          db.close();
        }
      }
      QSqlDatabase::removeDatabase(connection);
      return found;
    };

    // Build indexes sort 0 and the requesting sort (6) upfront, leaving unused sorts unindexed.
    QVERIFY(hasIndex(QStringLiteral("groups_sort_0")));
    QVERIFY(hasIndex(QStringLiteral("groups_sort_6")));
    QVERIFY(!hasIndex(QStringLiteral("groups_sort_2")));
    // Two copies is the unfiltered page; a higher threshold adds the filter, which only
    // sort 0 (copies first) can still serve from its index.
    for (const auto& [sort, minimumCopies] : {std::pair{0, 2}, std::pair{6, 2}, std::pair{0, 3}})
      assertIndexPlan(sort, minimumCopies);

    // Asking for a sort without an index hits the existing summary and creates the index on first
    // use, with no rollback journal left behind.
    request.groupSort = 2;
    const auto lazyHit = client.run(request);
    QVERIFY2(lazyHit.success, qPrintable(lazyHit.errorMessage));
    QVERIFY(lazyHit.groupsSummaryCacheHit);
    QVERIFY(!QFileInfo::exists(request.groupsSummaryPath + QStringLiteral("-journal")));
    QVERIFY(hasIndex(QStringLiteral("groups_sort_2")));
    assertIndexPlan(2, 2);
  }

  void groupSummaryPatchKeepsTotalCountExact()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("counted-summary.sqlite"));
    QString error;
    QVERIFY2(createBulkFilesFixture(path, 6, &error), qPrintable(error));
    const QString connection = QStringLiteral("summary_count_") + QUuid::createUuid().toString(QUuid::Id128);
    QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
    const auto close = qScopeGuard([&]() {
      db.close();
      db = QSqlDatabase();
      QSqlDatabase::removeDatabase(connection);
    });
    db.setDatabaseName(path);
    QVERIFY(db.open());
    const auto setHash = [&](const int fileId, const char letter) {
      QSqlQuery update(db);
      if (!update.prepare(QStringLiteral("UPDATE files SET hash=? WHERE file_id=?")))
        return false;
      update.addBindValue(QByteArray::fromHex(QByteArray(64, letter)));
      update.addBindValue(fileId);
      return update.exec();
    };
    // Groups a (files 1-2) and b (3-4); c (5) and d (6) have one copy each.
    const char letters[] = "aabbcd";
    for (int fileId = 1; fileId <= 6; ++fileId)
      QVERIFY(setHash(fileId, letters[fileId - 1]));
    const auto groupKey = [](const char letter) {
      return dedup::buildGroupKey(
        QString(64, QLatin1Char(letter)), 42, dedup::MediaType::Photo, 640, 480);
    };
    auto request = makeRequest(path);
    request.operation = dedup::DatabaseQueryHelperOperation::LoadGroups;
    request.group = {};
    request.groupsSummaryPath = DuplicateQueryService::newGroupsSummaryPath();
    request.groupsSummaryRevision = 1;
    const auto removeSummary = qScopeGuard([&]() {
      DuplicateQueryService::removeGroupsSummary(request.groupsSummaryPath);
    });
    // total_count, COUNT(*) and the former two-copy COUNT path, read from the file.
    const auto summaryCounts = [&]() {
      QList<qint64> counts;
      const QString name = QStringLiteral("summary_counts_") + QUuid::createUuid().toString(QUuid::Id128);
      {
        QSqlDatabase summary = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
        summary.setDatabaseName(request.groupsSummaryPath);
        summary.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
        if (summary.open())
        {
          {
            QSqlQuery query(summary);
            for (const QString& sql : {QStringLiteral("SELECT total_count FROM summary_meta"),
                                       QStringLiteral("SELECT COUNT(*) FROM groups"),
                                       QStringLiteral("SELECT COUNT(*) FROM groups WHERE copies >= 2")})
            {
              if (query.exec(sql) && query.next())
                counts << query.value(0).toLongLong();
            }
          }
          summary.close();
        }
      }
      QSqlDatabase::removeDatabase(name);
      return counts;
    };
    dedup::DatabaseQueryHelperClient client;
    const auto patchTo = [&](const QStringList& keys) {
      request.groupsSummaryPatchBaseRevision = request.groupsSummaryRevision;
      request.groupsSummaryPatchGroupKeys = keys;
      ++request.groupsSummaryRevision;
      return client.run(request);
    };
    auto result = client.run(request);
    QVERIFY2(result.success, qPrintable(result.errorMessage));
    QCOMPARE(result.totalGroupCount, qint64{2});
    QCOMPARE(summaryCounts(), (QList<qint64>{2, 2, 2}));

    // A group vanishes: b drops to one copy.
    QVERIFY(QSqlQuery(db).exec(QStringLiteral("DELETE FROM files WHERE file_id=4")));
    result = patchTo({groupKey('b')});
    QVERIFY2(result.success, qPrintable(result.errorMessage));
    QVERIFY(result.groupsSummaryCacheHit);
    QCOMPARE(result.totalGroupCount, qint64{1});
    QCOMPARE(result.matchingGroupCount, qint64{1});
    QCOMPARE(summaryCounts(), (QList<qint64>{1, 1, 1}));

    // A group appears (c gains a copy) beside an unchanged group and a missing one.
    QVERIFY(setHash(6, 'c'));
    result = patchTo({groupKey('a'), groupKey('c'), groupKey('d')});
    QVERIFY2(result.success, qPrintable(result.errorMessage));
    QVERIFY(result.groupsSummaryCacheHit);
    QCOMPARE(result.totalGroupCount, qint64{2});
    QCOMPARE(result.matchingGroupCount, qint64{2});
    QCOMPARE(summaryCounts(), (QList<qint64>{2, 2, 2}));
  }

  void groupSummaryBuildStampsResultsRevision()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("stamped-summary.sqlite"));
    const QString plainPath = QDir(directory.path()).filePath(QStringLiteral("unstamped-summary.sqlite"));
    QString error;
    QVERIFY2(createBulkFilesFixture(path, 4, &error), qPrintable(error));
    QVERIFY2(addResultsRevisionObjects(path, &error), qPrintable(error));
    QVERIFY2(createBulkFilesFixture(plainPath, 4, &error), qPrintable(error));
    auto request = makeSummaryRequest(path);
    auto plainRequest = makeSummaryRequest(plainPath);
    const auto removeSummaries = qScopeGuard([&]() {
      DuplicateQueryService::removeGroupsSummary(request.groupsSummaryPath);
      DuplicateQueryService::removeGroupsSummary(plainRequest.groupsSummaryPath);
    });
    dedup::DatabaseQueryHelperClient client;
    const auto built = client.run(request);
    QVERIFY2(built.success, qPrintable(built.errorMessage));
    QCOMPARE(built.manifestPath, request.groupsSummaryPath);
    // The stamp is the token the build read; the view key is a SHA-256 hex digest.
    QCOMPARE(fixtureValue(request.groupsSummaryPath,
                          QStringLiteral("SELECT typeof(db_revision) FROM summary_meta")).toString(),
             QStringLiteral("integer"));
    QCOMPARE(fixtureValue(request.groupsSummaryPath, QStringLiteral("SELECT db_revision FROM summary_meta"))
               .toLongLong(),
             fixtureValue(path, QStringLiteral("SELECT revision FROM results_revision")).toLongLong());
    QCOMPARE(fixtureValue(request.groupsSummaryPath,
                          QStringLiteral("SELECT length(view_key) FROM summary_meta")).toInt(), 64);
    // Without the objects the summary still builds and serves but is never adoptable.
    const auto plain = client.run(plainRequest);
    QVERIFY2(plain.success, qPrintable(plain.errorMessage));
    QCOMPARE(plain.manifestPath, plainRequest.groupsSummaryPath);
    QCOMPARE(fixtureValue(plainRequest.groupsSummaryPath,
                          QStringLiteral("SELECT typeof(db_revision)||':'||view_key FROM summary_meta"))
               .toString(),
             QStringLiteral("null:"));
  }

  void groupSummaryAdoptsAcrossSessionRevision()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("adopted-summary.sqlite"));
    QString error;
    QVERIFY2(createBulkFilesFixture(path, 6, &error), qPrintable(error));
    QVERIFY2(addResultsRevisionObjects(path, &error), qPrintable(error));
    // Group a (files 1-2) and the four-copy group c sort differently by total size.
    error = execFixtureSql(path, {QStringLiteral("UPDATE files SET hash=X'%1' WHERE file_id<=2")
                                    .arg(QString(64, QLatin1Char('a')))});
    QVERIFY2(error.isEmpty(), qPrintable(error));
    auto request = makeSummaryRequest(path);
    const auto removeSummary = qScopeGuard([&]() {
      DuplicateQueryService::removeGroupsSummary(request.groupsSummaryPath);
    });
    dedup::DatabaseQueryHelperClient client;
    const auto built = client.run(request);
    QVERIFY2(built.success, qPrintable(built.errorMessage));
    QVERIFY(!built.groupsSummaryCacheHit);
    QCOMPARE(built.groups.size(), 2);
    // A later session starts from another summary revision; the unchanged file is adopted.
    request.groupsSummaryRevision = quint64{1} << 40;
    const auto adopted = client.run(request);
    QVERIFY2(adopted.success, qPrintable(adopted.errorMessage));
    QVERIFY(adopted.groupsSummaryCacheHit);
    QVERIFY2(adopted.groupsLoadPhaseTimings.contains(QStringLiteral("adopt="))
               && !adopted.groupsLoadPhaseTimings.contains(QStringLiteral("step1=")),
             qPrintable(adopted.groupsLoadPhaseTimings));
    QString mismatch = pageMismatch(adopted, built);
    QVERIFY2(mismatch.isEmpty(), qPrintable(mismatch));
    // Adoption re-stamped the session key, so the same revision is a plain hit.
    const auto reread = client.run(request);
    QVERIFY2(reread.success, qPrintable(reread.errorMessage));
    QVERIFY(reread.groupsSummaryCacheHit);
    QVERIFY2(!reread.groupsLoadPhaseTimings.contains(QStringLiteral("adopt=")),
             qPrintable(reread.groupsLoadPhaseTimings));
    // The group sort is not part of the saved stamp.
    ++request.groupsSummaryRevision;
    request.groupSort = 2;
    const auto sorted = client.run(request);
    QVERIFY2(sorted.success, qPrintable(sorted.errorMessage));
    QVERIFY(sorted.groupsSummaryCacheHit);
    QVERIFY2(sorted.groupsLoadPhaseTimings.contains(QStringLiteral("adopt="))
               && !sorted.groupsLoadPhaseTimings.contains(QStringLiteral("step1=")),
             qPrintable(sorted.groupsLoadPhaseTimings));
    auto direct = request;
    direct.groupsSummaryPath.clear();
    mismatch = pageMismatch(sorted, client.run(direct));
    QVERIFY2(mismatch.isEmpty(), qPrintable(mismatch));
    QCOMPARE(sorted.groups.first().hashHex, QString(64, QLatin1Char('a')));
  }

  void groupSummaryAdoptRefusesUnprovenState_data()
  {
    QTest::addColumn<QString>("change");
    for (const char* change : {"raw files delete", "findings insert", "scan_runs finalize", "coverage flip",
                               "sweeps availability", "exclusion added", "scopes changed",
                               "dropped trigger", "rotated lineage", "null stamp after patch", "copied cache"})
      QTest::newRow(change) << QString::fromLatin1(change);
  }

  void groupSummaryAdoptRefusesUnprovenState()
  {
    QFETCH(QString, change);
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("refused-summary.sqlite"));
    QString error;
    QVERIFY2(createBulkFilesFixture(path, 6, &error), qPrintable(error));
    QVERIFY2(addResultsRevisionObjects(path, &error), qPrintable(error));
    // File 1 is in a session with complete coverage, file 6 under an online sweep scope.
    error = execFixtureSql(
      path, {QStringLiteral("INSERT INTO scan_discovery_sessions VALUES(1,1)"),
             QStringLiteral("UPDATE files SET discovery_session_id=1 WHERE file_id=1"),
             QStringLiteral("CREATE TABLE cache_validation_sweeps("
                            "scope_path_key BLOB PRIMARY KEY,availability INTEGER NOT NULL)"),
             QStringLiteral(
               "INSERT INTO cache_validation_sweeps SELECT dir.dir_key,1 "
               "FROM files JOIN file_directories AS dir ON dir.dir_id=files.dir_id "
               "WHERE files.file_id=6")});
    QVERIFY2(error.isEmpty(), qPrintable(error));
    auto request = makeSummaryRequest(path);
    const auto removeSummary = qScopeGuard([&]() {
      DuplicateQueryService::removeGroupsSummary(request.groupsSummaryPath);
    });
    dedup::DatabaseQueryHelperClient client;
    const auto built = client.run(request);
    QVERIFY2(built.success, qPrintable(built.errorMessage));
    QCOMPARE(fixtureValue(request.groupsSummaryPath,
                          QStringLiteral("SELECT typeof(db_revision) FROM summary_meta")).toString(),
             QStringLiteral("integer"));
    QStringList statements;
    if (change == QLatin1String("raw files delete"))
      statements << QStringLiteral("DELETE FROM files WHERE file_id=5");
    else if (change == QLatin1String("findings insert"))
      statements << QStringLiteral(
        "INSERT INTO cache_validation_findings(path_key,path,resolved_ms) "
        "SELECT dir.dir_key || CAST(files.leaf_name AS BLOB), "
        "dir.dir_path || files.leaf_name, NULL "
        "FROM files JOIN file_directories AS dir ON dir.dir_id=files.dir_id "
        "WHERE files.file_id=5");
    else if (change == QLatin1String("scan_runs finalize"))
      statements << QStringLiteral("UPDATE scan_runs SET finished_ms=2 WHERE id=1");
    else if (change == QLatin1String("coverage flip"))
      statements << QStringLiteral("UPDATE scan_discovery_sessions SET coverage_state=0 WHERE id=1");
    else if (change == QLatin1String("sweeps availability"))
      statements << QStringLiteral("UPDATE cache_validation_sweeps SET availability=2");
    else if (change == QLatin1String("dropped trigger"))
      statements << QStringLiteral("DROP TRIGGER trg_results_revision_run_delete");
    else if (change == QLatin1String("rotated lineage"))
      statements << QStringLiteral("UPDATE results_revision SET lineage=randomblob(16)");
    else if (change == QLatin1String("exclusion added"))
      request.excludedScopes << QStringLiteral("C:/fixture");
    else if (change == QLatin1String("scopes changed"))
      request.scopes << QStringLiteral("D:/elsewhere");
    else if (change == QLatin1String("null stamp after patch"))
    {
      // An unlogged write patched in session clears the saved stamp.
      error = execFixtureSql(path, {QStringLiteral("DELETE FROM files WHERE file_id=5")});
      QVERIFY2(error.isEmpty(), qPrintable(error));
      request.groupsSummaryPatchBaseRevision = 1;
      request.groupsSummaryPatchGroupKeys = {bulkFixtureGroup().key};
      request.groupsSummaryRevision = 2;
      const auto patched = client.run(request);
      QVERIFY2(patched.success, qPrintable(patched.errorMessage));
      QVERIFY2(patched.groupsLoadPhaseTimings.contains(QStringLiteral("patch=")),
               qPrintable(patched.groupsLoadPhaseTimings));
      request.groupsSummaryPatchBaseRevision = 0;
      request.groupsSummaryPatchGroupKeys.clear();
    }
    else if (change == QLatin1String("copied cache"))
    {
      const QString copy = QDir(directory.path()).filePath(QStringLiteral("copied-summary.sqlite"));
      QVERIFY(QFile::copy(path, copy));
      const QString summaryPath = request.groupsSummaryPath;
      request = makeSummaryRequest(copy);
      request.groupsSummaryPath = summaryPath;
    }
    else
      QFAIL("Unknown change.");
    error = execFixtureSql(path, statements);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    // A later session: only adoption could serve the file, and it must refuse.
    request.groupsSummaryRevision = 3;
    const auto rebuilt = client.run(request);
    QVERIFY2(rebuilt.success, qPrintable(rebuilt.errorMessage));
    QVERIFY(!rebuilt.groupsSummaryCacheHit);
    QVERIFY2(rebuilt.groupsLoadPhaseTimings.contains(QStringLiteral("step1="))
               && !rebuilt.groupsLoadPhaseTimings.contains(QStringLiteral("adopt=")),
             qPrintable(rebuilt.groupsLoadPhaseTimings));
    auto direct = request;
    direct.groupsSummaryPath.clear();
    const QString mismatch = pageMismatch(rebuilt, client.run(direct));
    QVERIFY2(mismatch.isEmpty(), qPrintable(mismatch));
  }

  void groupSummaryPatchClearsDurableStamp()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("patched-summary.sqlite"));
    QString error;
    QVERIFY2(createBulkFilesFixture(path, 4, &error), qPrintable(error));
    QVERIFY2(addResultsRevisionObjects(path, &error), qPrintable(error));
    auto request = makeSummaryRequest(path);
    const auto removeSummary = qScopeGuard([&]() {
      DuplicateQueryService::removeGroupsSummary(request.groupsSummaryPath);
    });
    dedup::DatabaseQueryHelperClient client;
    const auto built = client.run(request);
    QVERIFY2(built.success, qPrintable(built.errorMessage));
    const QString stampSql = QStringLiteral("SELECT typeof(db_revision) FROM summary_meta");
    QCOMPARE(fixtureValue(request.groupsSummaryPath, stampSql).toString(), QStringLiteral("integer"));
    error = execFixtureSql(path, {QStringLiteral("DELETE FROM files WHERE file_id=4")});
    QVERIFY2(error.isEmpty(), qPrintable(error));
    request.groupsSummaryPatchBaseRevision = request.groupsSummaryRevision;
    request.groupsSummaryPatchGroupKeys = {bulkFixtureGroup().key};
    ++request.groupsSummaryRevision;
    const auto patched = client.run(request);
    QVERIFY2(patched.success, qPrintable(patched.errorMessage));
    QVERIFY(patched.groupsSummaryCacheHit);
    QVERIFY2(patched.groupsLoadPhaseTimings.contains(QStringLiteral("patch="))
               && !patched.groupsLoadPhaseTimings.contains(QStringLiteral("adopt=")),
             qPrintable(patched.groupsLoadPhaseTimings));
    QCOMPARE(patched.groups.first().occurrences, 3);
    // The raw delete left no link, so no chain proves the patch against the stamp. It is proven
    // only against this session's base: the view key stays and adoption is off.
    QCOMPARE(fixtureValue(request.groupsSummaryPath, stampSql).toString(), QStringLiteral("null"));
    QCOMPARE(fixtureValue(request.groupsSummaryPath,
                          QStringLiteral("SELECT length(view_key) FROM summary_meta")).toInt(), 64);
  }

  void groupSummaryAdoptPatchesLoggedPrune()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("pruned-summary.sqlite"));
    QString error;
    QVERIFY2(createBulkFilesFixture(path, 6, &error), qPrintable(error));
    QVERIFY2(addResultsRevisionObjects(path, &error), qPrintable(error));
    // Group a (files 1-2) and the four-copy group c (files 3-6), shaped before the stamp.
    const QString hashA = QString(64, QLatin1Char('a'));
    error = execFixtureSql(path, {QStringLiteral("UPDATE files SET hash=X'%1' WHERE file_id<=2").arg(hashA)});
    QVERIFY2(error.isEmpty(), qPrintable(error));
    auto request = makeSummaryRequest(path);
    auto fresh = makeSummaryRequest(path);
    const auto removeSummaries = qScopeGuard([&]() {
      DuplicateQueryService::removeGroupsSummary(request.groupsSummaryPath);
      DuplicateQueryService::removeGroupsSummary(fresh.groupsSummaryPath);
    });
    dedup::DatabaseQueryHelperClient client;
    const auto built = client.run(request);
    QVERIFY2(built.success, qPrintable(built.errorMessage));
    QCOMPARE(built.totalGroupCount, qint64{2});
    // The Recycle Bin takes one copy of each: a vanishes, c keeps three.
    const QString keyA = dedup::buildGroupKey(hashA, 42, dedup::MediaType::Photo, 640, 480);
    error = execFixtureSql(
      path, loggedPruneSql(QStringLiteral("DELETE FROM files WHERE file_id IN (2,6)"),
                           {keyA, bulkFixtureGroup().key}));
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(fixtureValue(path, QStringLiteral("SELECT COUNT(*) FROM results_revision_log "
                                               "WHERE end_revision IS NOT base_revision")).toInt(), 1);
    // A later session sends no keys: only the logged chain can serve the file.
    request.groupsSummaryRevision = quint64{1} << 40;
    const auto adopted = client.run(request);
    QVERIFY2(adopted.success, qPrintable(adopted.errorMessage));
    QVERIFY(adopted.groupsSummaryCacheHit);
    QVERIFY2(adopted.groupsLoadPhaseTimings.contains(QStringLiteral("adopt="))
               && !adopted.groupsLoadPhaseTimings.contains(QStringLiteral("step1=")),
             qPrintable(adopted.groupsLoadPhaseTimings));
    QCOMPARE(adopted.totalGroupCount, qint64{1});
    QCOMPARE(adopted.groups.first().occurrences, 3);
    // Re-stamped at the current token, so the next launch adopts without a patch.
    QCOMPARE(fixtureValue(request.groupsSummaryPath,
                          QStringLiteral("SELECT typeof(db_revision) FROM summary_meta")).toString(),
             QStringLiteral("integer"));
    QCOMPARE(fixtureValue(request.groupsSummaryPath, QStringLiteral("SELECT db_revision FROM summary_meta"))
               .toLongLong(),
             fixtureValue(path, QStringLiteral("SELECT revision FROM results_revision")).toLongLong());
    fresh.groupsSummaryRevision = request.groupsSummaryRevision;
    const auto rebuilt = client.run(fresh);
    QVERIFY2(rebuilt.groupsLoadPhaseTimings.contains(QStringLiteral("step1=")),
             qPrintable(rebuilt.groupsLoadPhaseTimings));
    const QString mismatch = pageMismatch(adopted, rebuilt);
    QVERIFY2(mismatch.isEmpty(), qPrintable(mismatch));
  }

  void groupSummaryPatchKeepsStampOnLoggedChain()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("chained-summary.sqlite"));
    QString error;
    QVERIFY2(createBulkFilesFixture(path, 4, &error), qPrintable(error));
    QVERIFY2(addResultsRevisionObjects(path, &error), qPrintable(error));
    auto request = makeSummaryRequest(path);
    const auto removeSummary = qScopeGuard([&]() {
      DuplicateQueryService::removeGroupsSummary(request.groupsSummaryPath);
    });
    dedup::DatabaseQueryHelperClient client;
    const auto built = client.run(request);
    QVERIFY2(built.success, qPrintable(built.errorMessage));
    const QStringList keys{bulkFixtureGroup().key};
    error = execFixtureSql(path, loggedPruneSql(QStringLiteral("DELETE FROM files WHERE file_id=4"), keys));
    QVERIFY2(error.isEmpty(), qPrintable(error));
    // The controller reports the same prune in session.
    request.groupsSummaryPatchBaseRevision = request.groupsSummaryRevision;
    request.groupsSummaryPatchGroupKeys = keys;
    ++request.groupsSummaryRevision;
    const auto patched = client.run(request);
    QVERIFY2(patched.success, qPrintable(patched.errorMessage));
    QVERIFY(patched.groupsSummaryCacheHit);
    QVERIFY2(patched.groupsLoadPhaseTimings.contains(QStringLiteral("patch="))
               && !patched.groupsLoadPhaseTimings.contains(QStringLiteral("adopt=")),
             qPrintable(patched.groupsLoadPhaseTimings));
    QCOMPARE(patched.groups.first().occurrences, 3);
    // The logged chain also proves the patch against the stamp, so it advances instead of clearing.
    QCOMPARE(fixtureValue(request.groupsSummaryPath,
                          QStringLiteral("SELECT typeof(db_revision) FROM summary_meta")).toString(),
             QStringLiteral("integer"));
    QCOMPARE(fixtureValue(request.groupsSummaryPath, QStringLiteral("SELECT db_revision FROM summary_meta"))
               .toLongLong(),
             fixtureValue(path, QStringLiteral("SELECT revision FROM results_revision")).toLongLong());
    // A restart adopts the patched file as it is.
    request.groupsSummaryPatchBaseRevision = 0;
    request.groupsSummaryPatchGroupKeys.clear();
    request.groupsSummaryRevision = quint64{1} << 40;
    const auto adopted = client.run(request);
    QVERIFY2(adopted.success, qPrintable(adopted.errorMessage));
    QVERIFY(adopted.groupsSummaryCacheHit);
    QVERIFY2(adopted.groupsLoadPhaseTimings.contains(QStringLiteral("adopt="))
               && !adopted.groupsLoadPhaseTimings.contains(QStringLiteral("step1=")),
             qPrintable(adopted.groupsLoadPhaseTimings));
    const QString mismatch = pageMismatch(adopted, patched);
    QVERIFY2(mismatch.isEmpty(), qPrintable(mismatch));
  }

  void groupSummaryAdoptRefusesUnloggedWriteAfterPrune()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("gap-summary.sqlite"));
    QString error;
    QVERIFY2(createBulkFilesFixture(path, 6, &error), qPrintable(error));
    QVERIFY2(addResultsRevisionObjects(path, &error), qPrintable(error));
    auto request = makeSummaryRequest(path);
    const auto removeSummary = qScopeGuard([&]() {
      DuplicateQueryService::removeGroupsSummary(request.groupsSummaryPath);
    });
    dedup::DatabaseQueryHelperClient client;
    const auto built = client.run(request);
    QVERIFY2(built.success, qPrintable(built.errorMessage));
    error = execFixtureSql(
      path, loggedPruneSql(QStringLiteral("DELETE FROM files WHERE file_id=6"), {bulkFixtureGroup().key}));
    QVERIFY2(error.isEmpty(), qPrintable(error));
    // No link starts at the prune's end token, so the chain cannot reach the current one.
    error = execFixtureSql(path, {QStringLiteral("DELETE FROM files WHERE file_id=5")});
    QVERIFY2(error.isEmpty(), qPrintable(error));
    request.groupsSummaryRevision = quint64{1} << 40;
    const auto rebuilt = client.run(request);
    QVERIFY2(rebuilt.success, qPrintable(rebuilt.errorMessage));
    QVERIFY(!rebuilt.groupsSummaryCacheHit);
    QVERIFY2(rebuilt.groupsLoadPhaseTimings.contains(QStringLiteral("step1="))
               && !rebuilt.groupsLoadPhaseTimings.contains(QStringLiteral("adopt=")),
             qPrintable(rebuilt.groupsLoadPhaseTimings));
    QCOMPARE(rebuilt.groups.first().occurrences, 4);
    auto direct = request;
    direct.groupsSummaryPath.clear();
    const QString mismatch = pageMismatch(rebuilt, client.run(direct));
    QVERIFY2(mismatch.isEmpty(), qPrintable(mismatch));
  }

  void summaryAdoptIgnoresOnlineOnlySweepTransitionsButRebuildsOnUnavailable()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("sweep-summary.sqlite"));
    QString error;
    QVERIFY2(createBulkFilesFixture(path, 4, &error), qPrintable(error));
    QVERIFY2(addResultsRevisionObjects(path, &error), qPrintable(error));
    const auto rootScopeKey = dedup::binaryPathKeyForDatabase(u"C:/fixture");
    const auto childScopeKey = dedup::binaryPathKeyForDatabase(u"C:/fixture/online-child");
    QVERIFY(rootScopeKey.has_value() && childScopeKey.has_value());
    const QString rootHex = QString::fromLatin1(rootScopeKey->toHex());
    const QString childHex = QString::fromLatin1(childScopeKey->toHex());
    {
      const QString connName =
        QStringLiteral("sweep_setup_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
      const auto rmConn = qScopeGuard([&]() { QSqlDatabase::removeDatabase(connName); });
      QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connName);
      db.setDatabaseName(path);
      QVERIFY(db.open());
      const auto closeDb = qScopeGuard([&]() { db.close(); });
      qint64 childDirId = 0;
      QString leafA;
      QString leafB;
      QVERIFY2(
        dedup::ensureFileDirectoryForPath(
          db, u"C:/fixture/online-child/a.jpg", &childDirId, &leafA, &error),
        qPrintable(error));
      QVERIFY2(
        dedup::ensureFileDirectoryForPath(
          db, u"C:/fixture/online-child/b.jpg", &childDirId, &leafB, &error),
        qPrintable(error));
      const QByteArray childHash = QByteArray::fromHex(QByteArray(64, 'd'));
      QSqlQuery ins(db);
      QVERIFY(ins.prepare(QStringLiteral(
        "INSERT INTO files(file_id,dir_id,leaf_name,hash,size_bytes,media_type,width,height,"
        "created_ms,modified_ms,accessed_ms,discovery_session_id,last_seen_run) "
        "VALUES(?,?,?,?,50,1,640,480,1,2,0,0,1)")));
      for (const auto& [fileId, leaf] : {std::pair{10, leafA}, std::pair{11, leafB}})
      {
        ins.bindValue(0, fileId);
        ins.bindValue(1, childDirId);
        ins.bindValue(2, leaf);
        ins.bindValue(3, childHash);
        QVERIFY2(ins.exec(), qPrintable(ins.lastError().text()));
      }
      QVERIFY(ins.exec(QStringLiteral(
        "CREATE TABLE cache_validation_sweeps("
        "scope_path_key BLOB PRIMARY KEY,availability INTEGER NOT NULL)")));
      QVERIFY(ins.exec(QStringLiteral(
        "INSERT INTO cache_validation_sweeps(scope_path_key,availability) VALUES(X'%1',0)")
                         .arg(rootHex)));
    }

    auto request = makeSummaryRequest(path);
    const auto removeSummary = qScopeGuard([&]() {
      DuplicateQueryService::removeGroupsSummary(request.groupsSummaryPath);
    });
    dedup::DatabaseQueryHelperClient client;
    const auto built = client.run(request);
    QVERIFY2(built.success, qPrintable(built.errorMessage));
    QVERIFY2(built.groupsLoadPhaseTimings.contains(QStringLiteral("step1=")),
             qPrintable(built.groupsLoadPhaseTimings));
    QCOMPARE(built.totalGroupCount, qint64{2});

    // 0 -> 1 (online) with no unavailable scopes must adopt on restart without rebuilding.
    error = execFixtureSql(
      path,
      {QStringLiteral("UPDATE cache_validation_sweeps SET availability=1 WHERE scope_path_key=X'%1'")
         .arg(rootHex)});
    QVERIFY2(error.isEmpty(), qPrintable(error));
    request.groupsSummaryRevision = quint64{1} << 40;
    const auto adopted = client.run(request);
    QVERIFY2(adopted.success, qPrintable(adopted.errorMessage));
    QVERIFY(adopted.groupsSummaryCacheHit);
    QVERIFY2(adopted.groupsLoadPhaseTimings.contains(QStringLiteral("adopt="))
               && !adopted.groupsLoadPhaseTimings.contains(QStringLiteral("step1=")),
             qPrintable(adopted.groupsLoadPhaseTimings));
    QCOMPARE(adopted.totalGroupCount, qint64{2});

    // 1 -> 2 (unavailable) changes query visibility and must rebuild.
    error = execFixtureSql(
      path,
      {QStringLiteral("UPDATE cache_validation_sweeps SET availability=2 WHERE scope_path_key=X'%1'")
         .arg(rootHex)});
    QVERIFY2(error.isEmpty(), qPrintable(error));
    request.groupsSummaryRevision = (quint64{1} << 40) + 1;
    const auto unavailableRebuilt = client.run(request);
    QVERIFY2(unavailableRebuilt.success, qPrintable(unavailableRebuilt.errorMessage));
    QVERIFY(!unavailableRebuilt.groupsSummaryCacheHit);
    QVERIFY2(unavailableRebuilt.groupsLoadPhaseTimings.contains(QStringLiteral("step1=")),
             qPrintable(unavailableRebuilt.groupsLoadPhaseTimings));
    QCOMPARE(unavailableRebuilt.totalGroupCount, qint64{0});

    // Adding an online child (availability=1) under an unavailable parent (availability=2) must
    // change the summary key and rebuild, so the child's group comes back.
    error = execFixtureSql(
      path,
      {QStringLiteral(
         "INSERT INTO cache_validation_sweeps(scope_path_key,availability) VALUES(X'%1',1)")
         .arg(childHex)});
    QVERIFY2(error.isEmpty(), qPrintable(error));
    request.groupsSummaryRevision = (quint64{1} << 40) + 2;
    const auto childOnlineRebuilt = client.run(request);
    QVERIFY2(childOnlineRebuilt.success, qPrintable(childOnlineRebuilt.errorMessage));
    QVERIFY(!childOnlineRebuilt.groupsSummaryCacheHit);
    QVERIFY2(childOnlineRebuilt.groupsLoadPhaseTimings.contains(QStringLiteral("step1=")),
             qPrintable(childOnlineRebuilt.groupsLoadPhaseTimings));
    QCOMPARE(childOnlineRebuilt.totalGroupCount, qint64{1});

    // Recovering the root back to availability=1 (last unavailable scope gone) must rebuild
    // and restore both groups.
    error = execFixtureSql(
      path,
      {QStringLiteral("UPDATE cache_validation_sweeps SET availability=1 WHERE scope_path_key=X'%1'")
         .arg(rootHex)});
    QVERIFY2(error.isEmpty(), qPrintable(error));
    request.groupsSummaryRevision = (quint64{1} << 40) + 3;
    const auto recoveredRebuilt = client.run(request);
    QVERIFY2(recoveredRebuilt.success, qPrintable(recoveredRebuilt.errorMessage));
    QVERIFY(!recoveredRebuilt.groupsSummaryCacheHit);
    QVERIFY2(recoveredRebuilt.groupsLoadPhaseTimings.contains(QStringLiteral("step1=")),
             qPrintable(recoveredRebuilt.groupsLoadPhaseTimings));
    QCOMPARE(recoveredRebuilt.totalGroupCount, qint64{2});
  }

  void groupSummaryHotJournalRollsBackBeforeAdopt()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("journal-summary.sqlite"));
    QString error;
    QVERIFY2(createBulkFilesFixture(path, 4, &error), qPrintable(error));
    QVERIFY2(addResultsRevisionObjects(path, &error), qPrintable(error));
    auto request = makeSummaryRequest(path);
    const auto removeSummary = qScopeGuard([&]() {
      DuplicateQueryService::removeGroupsSummary(request.groupsSummaryPath);
    });
    dedup::DatabaseQueryHelperClient client;
    const auto built = client.run(request);
    QVERIFY2(built.success, qPrintable(built.errorMessage));
    QCOMPARE(built.totalGroupCount, qint64{1});
    const QString journalPath = request.groupsSummaryPath + QStringLiteral("-journal");
    // A crash image: the file holds a committed torn total, the journal the original page.
    const auto tear = [&]() {
      const QString name = QStringLiteral("summary_tear_") + QUuid::createUuid().toString(QUuid::Id128);
      QByteArray journal;
      bool torn = false;
      {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
        db.setDatabaseName(request.groupsSummaryPath);
        if (db.open())
        {
          QSqlQuery query(db);
          // Without sync SQLite writes the journal header at once, so the copy is hot.
          torn = query.exec(QStringLiteral("PRAGMA synchronous=OFF"))
                 && query.exec(QStringLiteral("BEGIN IMMEDIATE"))
                 && query.exec(QStringLiteral("UPDATE summary_meta SET total_count=total_count+100"));
          {
            // Closed before COMMIT, which deletes the journal.
            QFile live(journalPath);
            if (torn && live.open(QIODevice::ReadOnly))
              journal = live.readAll();
          }
          torn = query.exec(QStringLiteral("COMMIT")) && torn;
        }
        db.close();
      }
      QSqlDatabase::removeDatabase(name);
      QFile file(journalPath);
      return torn && !journal.isEmpty() && file.open(QIODevice::WriteOnly | QIODevice::NewOnly)
             && file.write(journal) == journal.size();
    };
    QVERIFY(tear());
    // Same revision: a read-only reader must never serve the torn total.
    const auto adopted = client.run(request);
    QVERIFY2(adopted.success, qPrintable(adopted.errorMessage));
    QVERIFY(adopted.groupsSummaryCacheHit);
    QVERIFY2(adopted.groupsLoadPhaseTimings.contains(QStringLiteral("adopt=")),
             qPrintable(adopted.groupsLoadPhaseTimings));
    QCOMPARE(adopted.totalGroupCount, qint64{1});
    QVERIFY(!QFileInfo::exists(journalPath));
    // The rolled-back stamp no longer matches once the source changed.
    QVERIFY(tear());
    error = execFixtureSql(path, {QStringLiteral("DELETE FROM files WHERE file_id=4")});
    QVERIFY2(error.isEmpty(), qPrintable(error));
    ++request.groupsSummaryRevision;
    const auto rebuilt = client.run(request);
    QVERIFY2(rebuilt.success, qPrintable(rebuilt.errorMessage));
    QVERIFY(!rebuilt.groupsSummaryCacheHit);
    QVERIFY2(rebuilt.groupsLoadPhaseTimings.contains(QStringLiteral("step1="))
               && !rebuilt.groupsLoadPhaseTimings.contains(QStringLiteral("adopt=")),
             qPrintable(rebuilt.groupsLoadPhaseTimings));
    QCOMPARE(rebuilt.totalGroupCount, qint64{1});
    QCOMPARE(rebuilt.groups.first().occurrences, 3);
  }

  void groupSummaryBuildRefusedWhenSidecarSurvives()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("sidecar-summary.sqlite"));
    QString error;
    QVERIFY2(createBulkFilesFixture(path, 4, &error), qPrintable(error));
    auto request = makeSummaryRequest(path);
    const auto removeSummary = qScopeGuard([&]() {
      DuplicateQueryService::removeGroupsSummary(request.groupsSummaryPath);
    });
    dedup::DatabaseQueryHelperClient client;
    const auto built = client.run(request);
    QVERIFY2(built.success, qPrintable(built.errorMessage));
    QCOMPARE(built.manifestPath, request.groupsSummaryPath);
    // SQLite ignores this empty directory but it cannot be removed as a file: only the refusal blocks a build.
    const QString sidecar = request.groupsSummaryPath + QStringLiteral("-wal");
    QVERIFY(QDir().mkdir(sidecar));
    const auto removeSidecar = qScopeGuard([&]() { QDir().rmdir(sidecar); });
    // A new key with no revision objects to adopt by: nothing may serve the existing file.
    ++request.groupsSummaryRevision;
    const auto result = client.run(request);
    QVERIFY2(result.success, qPrintable(result.errorMessage));
    QVERIFY(!result.groupsSummaryCacheHit);
    QVERIFY(result.manifestPath.isEmpty());
    QVERIFY2(result.groupsLoadPhaseTimings.contains(QStringLiteral("direct="))
               && !result.groupsLoadPhaseTimings.contains(QStringLiteral("step1=")),
             qPrintable(result.groupsLoadPhaseTimings));
    QVERIFY(!QFileInfo::exists(request.groupsSummaryPath));
    QCOMPARE(result.groups.size(), 1);
    QCOMPARE(result.groups.first().occurrences, 4);
  }

  void groupSummaryPathValidationIsStructural()
  {
    QTemporaryDir root;
    QVERIFY(root.isValid());
    const QString name = QStringLiteral("0123456789abcdef-0123456789abcdef-0123456789abcdef.sqlite");
    const QString summaries = QDir(root.path()).filePath(QStringLiteral("group-summaries"));
    QVERIFY(QDir().mkpath(summaries));
    QVERIFY(DuplicateQueryService::validGroupsSummaryPath(QDir(summaries).filePath(name)));
    const QStringList rejected{
      QDir(QDir::tempPath()).filePath(
        QStringLiteral("fs-dedup-groups-manifest-123-0123456789abcdef0123456789abcdef.sqlite")),
      QDir(root.path()).filePath(QStringLiteral("other/") + name),
      QDir(summaries).filePath(QString(name).replace(0, 1, QLatin1Char('A'))),
      QDir(summaries).filePath(QString(name).replace(0, 1, QLatin1Char('g'))),
      QDir(summaries).filePath(name.left(name.size() - 1)),
      QDir(summaries).filePath(name + QStringLiteral("-journal")),
      QStringLiteral("group-summaries/") + name};
    for (const QString& path : rejected)
      QVERIFY2(!DuplicateQueryService::validGroupsSummaryPath(path), qPrintable(path));
    const QString folder =
      QDir(summaries).filePath(QStringLiteral("fedcba9876543210-fedcba9876543210-fedcba9876543210.sqlite"));
    QVERIFY(QDir().mkpath(folder));
    QVERIFY(!DuplicateQueryService::validGroupsSummaryPath(folder));
#ifdef Q_OS_WIN
    const QString junction = QDir(root.path()).filePath(QStringLiteral("linked/group-summaries"));
    QVERIFY(createJunction(junction, QDir(root.path()).filePath(QStringLiteral("target"))));
    const auto removeJunction = qScopeGuard([&]() { QDir().rmdir(junction); });
    QVERIFY(!DuplicateQueryService::validGroupsSummaryPath(QDir(junction).filePath(name)));
#endif
    // Empty tags become random digits; given tags are kept.
    const QString fresh = DuplicateQueryService::newGroupsSummaryPath();
    QVERIFY2(DuplicateQueryService::validGroupsSummaryPath(fresh), qPrintable(fresh));
    QVERIFY(fresh != DuplicateQueryService::newGroupsSummaryPath());
    const QString tagged = DuplicateQueryService::newGroupsSummaryPath(
      QStringLiteral("00000000000000aa"), QStringLiteral("00000000000000bb"));
    QVERIFY2(DuplicateQueryService::validGroupsSummaryPath(tagged), qPrintable(tagged));
    QVERIFY(QFileInfo(tagged).fileName().startsWith(QStringLiteral("00000000000000aa-00000000000000bb-")));
  }

  void groupSummaryRetentionKeepsNewestPerCache()
  {
    const QString directory = DuplicateQueryService::groupsSummaryDirectory();
    QVERIFY(!directory.isEmpty());
    const QString cache = QStringLiteral("00000000000000aa");
    const QString viewA = QStringLiteral("000000000000000a");
    const QString viewB = QStringLiteral("000000000000000b");
    DuplicateQueryService::pruneGroupsSummaries(cache, {}, 0);
    const auto create = [&](const QString& name, const int ageSeconds) {
      const QString path = QDir(directory).filePath(name);
      QFile file(path);
      if (!file.open(QIODevice::WriteOnly) || file.write("x") != 1 || !file.flush()
          || !file.setFileTime(QDateTime::currentDateTimeUtc().addSecs(-ageSeconds),
                               QFileDevice::FileModificationTime))
        return QString();
      return path;
    };
    const QString oldA = create(cache + QLatin1Char('-') + viewA + QStringLiteral("-0000000000000001.sqlite"), 300);
    const QString newA = create(cache + QLatin1Char('-') + viewA + QStringLiteral("-0000000000000002.sqlite"), 100);
    const QString onlyB = create(cache + QLatin1Char('-') + viewB + QStringLiteral("-0000000000000003.sqlite"), 200);
    const QString foreign =
      create(QStringLiteral("00000000000000bb-") + viewA + QStringLiteral("-0000000000000004.sqlite"), 0);
    const QString orphan =
      create(cache + QLatin1Char('-') + viewA + QStringLiteral("-0000000000000005.sqlite-journal"), 0);
    const QString liveJournal = create(QFileInfo(newA).fileName() + QStringLiteral("-journal"), 0);
    const QString unrelated = create(QStringLiteral("legacy.sqlite"), 0);
    const auto cleanup = qScopeGuard([&]() {
      DuplicateQueryService::pruneGroupsSummaries(cache, {}, 0);
      QFile::remove(unrelated);
    });
    for (const QString& path : {oldA, newA, onlyB, foreign, orphan, liveJournal, unrelated})
      QVERIFY(!path.isEmpty());

    QCOMPARE(DuplicateQueryService::groupsSummaryPathForView(cache, viewA, {}), newA);
    QCOMPARE(DuplicateQueryService::groupsSummaryPathForView(cache, viewA, {newA}), oldA);
    const QString fresh =
      DuplicateQueryService::groupsSummaryPathForView(cache, QStringLiteral("000000000000000c"), {});
    QVERIFY(!QFileInfo::exists(fresh));
    QVERIFY(QFileInfo(fresh).fileName().startsWith(cache + QStringLiteral("-000000000000000c-")));

    DuplicateQueryService::pruneGroupsSummaries(cache, {oldA}, 2);
    QVERIFY(QFileInfo::exists(oldA));
    QVERIFY(QFileInfo::exists(newA));
    QVERIFY(QFileInfo::exists(liveJournal));
    QVERIFY(!QFileInfo::exists(onlyB));
    QVERIFY(!QFileInfo::exists(foreign));
    QVERIFY(!QFileInfo::exists(orphan));
    QVERIFY(QFileInfo::exists(unrelated));
    DuplicateQueryService::pruneGroupsSummaries(cache, {}, 0);
    QVERIFY(!QFileInfo::exists(oldA));
    QVERIFY(!QFileInfo::exists(newA));
    QVERIFY(!QFileInfo::exists(liveJournal));
  }

  void clientLoadsGroupsInDisposableHelper()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("query.sqlite"));
    const QString connection = QStringLiteral("query_helper_fixture_%1")
                                 .arg(QUuid::createUuid().toString(QUuid::Id128));
    {
      QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
      database.setDatabaseName(path);
      QVERIFY2(database.open(), database.lastError().text().toUtf8().constData());
      QString foreignKeyError;
      QVERIFY2(enableForeignKeys(database, &foreignKeyError), qPrintable(foreignKeyError));
      QString schemaError;
      QVERIFY2(dedup::ensureDatabaseSchema(database, &schemaError), qPrintable(schemaError));
      QSqlQuery insert(database);
      QVERIFY(insert.exec(QStringLiteral(
        "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode,is_partial) VALUES (1,0,1,0,0)")));
      const QByteArray hash = QByteArray::fromHex(QByteArray(64, 'b'));
      QVERIFY(insert.prepare(QStringLiteral(
        "INSERT INTO files(file_id,dir_id,leaf_name,hash,size_bytes,media_type,width,height,"
        "created_ms,modified_ms,accessed_ms,volume_serial,physical_file_id,change_time_100ns,"
        "link_count,reparse_tag,last_seen_run,discovery_session_id) "
        "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)")));
      int fileId = 1;
      for (const QString& filePath : {QStringLiteral("C:/fixture/a.png"), QStringLiteral("C:/fixture/b.png")})
      {
        qint64 dirId = 0;
        QString leafName;
        QString dirError;
        QVERIFY2(
          dedup::ensureFileDirectoryForPath(database, filePath, &dirId, &leafName, &dirError),
          qPrintable(dirError));
        insert.bindValue(0, fileId++);
        insert.bindValue(1, dirId);
        insert.bindValue(2, leafName);
        insert.bindValue(3, hash);
        insert.bindValue(4, 42);
        insert.bindValue(5, 1);
        insert.bindValue(6, 10);
        insert.bindValue(7, 10);
        insert.bindValue(8, 1);
        insert.bindValue(9, 2);
        insert.bindValue(10, 0);
        insert.bindValue(11, 1);
        insert.bindValue(12, QByteArray(16, '\0'));
        insert.bindValue(13, 0);
        insert.bindValue(14, 1);
        insert.bindValue(15, 0);
        insert.bindValue(16, 1);
        insert.bindValue(17, 0);
        QVERIFY2(insert.exec(), insert.lastError().text().toUtf8().constData());
      }
      database.close();
    }
    QSqlDatabase::removeDatabase(connection);

    auto request = makeRequest(path);
    request.operation = dedup::DatabaseQueryHelperOperation::LoadGroups;
    request.maxGroups = 10;
    request.maxFiles = -1;
    request.group = {};
    dedup::DatabaseQueryHelperClient client;
    const auto result = client.run(request);
    QVERIFY2(result.success, result.errorMessage.toUtf8().constData());
    QCOMPARE(result.groups.size(), 1);
    QCOMPARE(result.groups.first().occurrences, 2);
    QCOMPARE(result.groups.first().hashHex, QString(64, QLatin1Char('b')));
    QVERIFY(result.helperProcessId > 0);
  }

  void clientLoads450BulkFilesInDisposableHelper()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("bulk-450.sqlite"));
    QString fixtureError;
    QVERIFY2(
      createBulkFilesFixture(path, 450, &fixtureError),
      qPrintable(fixtureError));

    auto request = makeRequest(path);
    request.operation = dedup::DatabaseQueryHelperOperation::LoadBulkFiles;
    request.group = bulkFixtureGroup();
    request.maxFiles = 450;
    request.excludedScopes.clear();

    dedup::DatabaseQueryHelperClient client;
    const auto result = client.run(request);
    QVERIFY2(result.success, qPrintable(result.errorMessage));
    QCOMPARE(result.files.size(), 450);
    QVERIFY(result.helperProcessId > 0);
    QCOMPARE(result.files.first().path, QStringLiteral("C:/fixture/bulk-00000.jpg"));
    QCOMPARE(result.files.last().path, QStringLiteral("C:/fixture/bulk-00449.jpg"));
    QSet<QString> paths;
    for (const auto& file : result.files)
      paths.insert(file.path);
    QCOMPARE(paths.size(), 450);
  }

  void clientLoadsBulkProbeSentinelFor10001RowsInDisposableHelper()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("bulk-sentinel.sqlite"));
    QString fixtureError;
    QVERIFY2(
      createBulkFilesFixture(path, dedup::kDatabaseQueryHelperMaxBulkProbeFiles, &fixtureError),
      qPrintable(fixtureError));

    auto request = makeRequest(path);
    request.operation = dedup::DatabaseQueryHelperOperation::LoadBulkFiles;
    request.group = bulkFixtureGroup();
    request.maxFiles = dedup::kDatabaseQueryHelperMaxBulkProbeFiles;
    request.excludedScopes.clear();

    dedup::DatabaseQueryHelperClient client;
    const auto result = client.run(request);
    QVERIFY2(result.success, qPrintable(result.errorMessage));
    QCOMPARE(result.files.size(), dedup::kDatabaseQueryHelperMaxBulkProbeFiles);
    QCOMPARE(result.files.first().path, QStringLiteral("C:/fixture/bulk-00000.jpg"));
    QCOMPARE(
      result.files.last().path,
      QStringLiteral("C:/fixture/bulk-%1.jpg")
        .arg(dedup::kDatabaseQueryHelperMaxBulkProbeFiles - 1, 5, 10, QLatin1Char('0')));
  }

  void clientVerifiesBoundedCachePageInDisposableHelper()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("cache-page.sqlite"));
    QStringList cachedPaths;
    QVector<dedup::PhysicalFileIdentity> inspectedFiles;
    for (int index = 0; index < 3; ++index)
    {
      const QString cachedPath = QDir(directory.path()).filePath(
        QStringLiteral("cached-photo-%1.jpg").arg(index));
      QFile cachedFile(cachedPath);
      QVERIFY(cachedFile.open(QIODevice::WriteOnly));
      QCOMPARE(cachedFile.write("verified fixture"), qint64{16});
      cachedFile.close();
      const auto inspected = dedup::inspectPhysicalFile(dedup::nativePath(cachedPath));
      QVERIFY(inspected.has_value());
      cachedPaths.push_back(cachedPath);
      inspectedFiles.push_back(inspected->identity);
    }
    const QString connection = QStringLiteral("cache_page_fixture_%1")
                                 .arg(QUuid::createUuid().toString(QUuid::Id128));
    {
      QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
      database.setDatabaseName(path);
      QVERIFY2(database.open(), qPrintable(database.lastError().text()));
      QString foreignKeyError;
      QVERIFY2(enableForeignKeys(database, &foreignKeyError), qPrintable(foreignKeyError));
      QString schemaError;
      QVERIFY2(dedup::ensureDatabaseSchema(database, &schemaError), qPrintable(schemaError));
      QSqlQuery query(database);
      QVERIFY(query.exec(QStringLiteral(
        "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode) VALUES(1,0,1,0)")));
      QVERIFY2(query.prepare(QStringLiteral(
        "INSERT INTO files(file_id,dir_id,leaf_name,hash,size_bytes,media_type,width,height,"
        "volume_serial,physical_file_id,change_time_100ns,link_count,reparse_tag,created_ms,"
        "modified_ms,accessed_ms,attributes,last_seen_run) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)")),
        qPrintable(query.lastError().text()));
      for (qsizetype index = 0; index < cachedPaths.size(); ++index)
      {
        const auto& inspected = inspectedFiles.at(index);
        qint64 dirId = 0;
        QString leafName;
        QVERIFY2(
          dedup::ensureFileDirectoryForPath(
            database, cachedPaths.at(index), &dirId, &leafName, &schemaError),
          qPrintable(schemaError));
        query.bindValue(0, static_cast<qint64>(index + 1));
        query.bindValue(1, dirId);
        query.bindValue(2, leafName);
        query.bindValue(3, QByteArray::fromHex(QByteArray(
          64, static_cast<char>('a' + static_cast<int>(index)))));
        query.bindValue(4, inspected.sizeBytes);
        query.bindValue(5, 1);
        query.bindValue(6, -1);
        query.bindValue(7, -1);
        query.bindValue(8, dedup::unsignedIdentityValueToSqlInteger(inspected.volumeSerial));
        query.bindValue(9, dedup::fileIdBytes(inspected.fileId));
        query.bindValue(10, inspected.changeTime);
        query.bindValue(11, static_cast<qulonglong>(inspected.linkCount));
        query.bindValue(12, static_cast<qulonglong>(inspected.reparseTag));
        query.bindValue(13, 0);
        query.bindValue(14, 0);
        query.bindValue(15, 0);
        query.bindValue(16, static_cast<qulonglong>(inspected.attributes));
        query.bindValue(17, 1);
        QVERIFY2(query.exec(), qPrintable(query.lastError().text()));
      }
      database.close();
    }
    QSqlDatabase::removeDatabase(connection);

    auto request = makeRequest(path);
    request.operation = dedup::DatabaseQueryHelperOperation::VerifyCachePage;
    request.group = {};
    request.cacheScope = QDir(directory.path()).absolutePath();
    request.cacheScopePathKey =
      dedup::binaryPathKeyForDatabase(QStringView(request.cacheScope)).value_or(QByteArray{});
    request.cacheMaxRows = 64;
    request.cacheMaxElapsedMs = 500;
    QVERIFY(!request.cacheScopePathKey.isEmpty());

    QStringList stages;
    dedup::DatabaseQueryHelperClient client;

    // Cancelling before helper admission must leave the manual lane resumable even though there is
    // no Data frame and so no cursor. A default false `moreRemaining` does not prove that the scope
    // is exhausted.
    std::atomic_bool cancelBeforeData = true;
    const auto cancelledBeforeData = client.run(request, &cancelBeforeData);
    QVERIFY(cancelledBeforeData.cancelled);
    QVERIFY(cancelledBeforeData.cacheCleanup.cancelled);
    QVERIFY(cancelledBeforeData.cacheCleanup.moreRemaining);
    QCOMPARE(cancelledBeforeData.cacheCleanup.checkedPaths, 0);

    // Cancel at the second path-progress event. By then the first row's Data frame has been
    // consumed and the next native open is still running. The cancelled result must keep the
    // streamed prefix and its cursor and must not turn into an exhausted/default one.
    std::atomic_bool cancelAfterData = false;
    int cachePathsSeen = 0;
    const auto cancelledAfterData = client.run(
      request,
      &cancelAfterData,
      [&cancelAfterData, &cachePathsSeen](const dedup::DatabaseQueryHelperEvent& event) {
        if (event.operation == dedup::DatabaseQueryHelperOperation::VerifyCachePage
            && !event.cachePath.isEmpty()
            && ++cachePathsSeen == 2)
          cancelAfterData.store(true, std::memory_order_release);
      });
    QVERIFY2(cancelledAfterData.cancelled, qPrintable(cancelledAfterData.errorMessage));
    QVERIFY(cancelledAfterData.cacheCleanup.cancelled);
    QVERIFY(cancelledAfterData.cacheCleanup.moreRemaining);
    QVERIFY2(cancelledAfterData.cacheCleanup.checkedPaths >= 1,
             qPrintable(QStringLiteral("cache paths seen: %1").arg(cachePathsSeen)));
    QVERIFY(!cancelledAfterData.cacheCleanup.resumeAfterPathKeyBlob.isEmpty());
    qint64 streamedChecked = 0;
    QByteArray lastStreamedCursor;
    for (const auto& chunk : cancelledAfterData.cacheCleanupChunks)
    {
      streamedChecked += chunk.checkedPaths;
      if (chunk.checkedPaths > 0 && !chunk.resumeAfterPathKeyBlob.isEmpty())
        lastStreamedCursor = chunk.resumeAfterPathKeyBlob;
    }
    QCOMPARE(streamedChecked, cancelledAfterData.cacheCleanup.checkedPaths);
    QCOMPARE(lastStreamedCursor, cancelledAfterData.cacheCleanup.resumeAfterPathKeyBlob);

    const auto result = client.run(
      request, nullptr,
      [&stages](const dedup::DatabaseQueryHelperEvent& event) { stages.push_back(event.stage); });
    QVERIFY2(result.success, qPrintable(result.errorMessage));
    QCOMPARE(result.cacheCleanup.checkedPaths, 3);
    QCOMPARE(result.cacheCleanup.verifiedPathKeys.size(), 3);
    QSet<QString> verified(result.cacheCleanup.verifiedPathKeys.begin(),
                           result.cacheCleanup.verifiedPathKeys.end());
    QCOMPARE(verified, QSet<QString>(cachedPaths.begin(), cachedPaths.end()));
    QCOMPARE(result.cacheCleanup.sweepSeeds.size(), 1);
    QVERIFY(result.cacheCleanup.sweepSeeds.first().authorized);
    QVERIFY(stages.join(QLatin1Char(' ')).contains(
      QStringLiteral("Authorizing"), Qt::CaseInsensitive));

    // The foreground coordinator runs the same helper operation with a larger slice. It must still
    // be a secure metadata-only pass that streams finished rows through the existing protocol.
    request.cacheVerificationMode =
      dedup::DatabaseQueryHelperCacheVerificationMode::ManualFull;
    request.cacheVerificationOrder =
      dedup::DatabaseQueryHelperCacheVerificationOrder::OldestFirst;
    request.cacheOrderingLane =
      dedup::DatabaseQueryHelperCacheOrderingLane::Timestamped;
    request.cacheMaxRows = 4096;
    request.cacheMaxElapsedMs = 2000;
    request.cachePreferOldest = true;
    const auto manualResult = client.run(request);
    QVERIFY2(manualResult.success, qPrintable(manualResult.errorMessage));
    QCOMPARE(manualResult.cacheCleanup.checkedPaths, 3);
  }

  void clientRefusesCachedRowUnderSkippedFolderSpelledInAnotherCase()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("skipped-case.sqlite"));
    // On disk and in the cache the folder is "blocked". The user's skipped
    // folder is configured as "Blocked".
    QVERIFY(QDir(directory.path()).mkdir(QStringLiteral("blocked")));
    const QString keptPath = QDir(directory.path()).filePath(QStringLiteral("kept-photo.jpg"));
    const QString skippedPath =
      QDir(directory.path()).filePath(QStringLiteral("blocked/skipped-photo.jpg"));
    const QString skippedFolder = QDir(directory.path()).filePath(QStringLiteral("Blocked"));
    const QStringList cachedPaths{keptPath, skippedPath};
    QVector<dedup::PhysicalFileIdentity> inspectedFiles;
    for (const QString& cachedPath : cachedPaths)
    {
      QFile cachedFile(cachedPath);
      QVERIFY(cachedFile.open(QIODevice::WriteOnly));
      QCOMPARE(cachedFile.write("verified fixture"), qint64{16});
      cachedFile.close();
      const auto inspected = dedup::inspectPhysicalFile(dedup::nativePath(cachedPath));
      QVERIFY(inspected.has_value());
      inspectedFiles.push_back(inspected->identity);
    }

    // Proves the mismatch: the exact-case key range of the configured folder misses the cached row,
    // but the path text contains it.
    QByteArray skippedPrefix =
      dedup::binaryPathKeyForDatabase(QStringView(skippedFolder)).value_or(QByteArray{});
    QVERIFY(!skippedPrefix.isEmpty());
    skippedPrefix.append(QByteArray("/\0", 2));
    const QByteArray skippedKey =
      dedup::binaryPathKeyForDatabase(QStringView(skippedPath)).value_or(QByteArray{});
    QVERIFY(!skippedKey.isEmpty());
    QVERIFY(!skippedKey.startsWith(skippedPrefix));
    QVERIFY(dedup::pathContains(skippedFolder, skippedPath));
    QVERIFY(!dedup::pathContains(skippedFolder, keptPath));

    // Both cached rows carry this one duplicate signature, so the targeted
    // group check below selects both of them.
    dedup::DuplicateGroup group;
    group.hashHex = QString(64, QLatin1Char('a'));
    group.sizeBytes = 16;
    group.mediaType = dedup::MediaType::Photo;
    group.width = -1;
    group.height = -1;
    group.occurrences = 2;
    group.key = dedup::buildGroupKey(
      group.hashHex, group.sizeBytes, group.mediaType, group.width, group.height);

    const QString connection = QStringLiteral("skipped_case_fixture_%1")
                                 .arg(QUuid::createUuid().toString(QUuid::Id128));
    {
      QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
      database.setDatabaseName(path);
      QVERIFY2(database.open(), qPrintable(database.lastError().text()));
      QString foreignKeyError;
      QVERIFY2(enableForeignKeys(database, &foreignKeyError), qPrintable(foreignKeyError));
      QString schemaError;
      QVERIFY2(dedup::ensureDatabaseSchema(database, &schemaError), qPrintable(schemaError));
      QSqlQuery query(database);
      QVERIFY(query.exec(QStringLiteral(
        "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode) VALUES(1,0,1,0)")));
      QVERIFY2(query.prepare(QStringLiteral(
        "INSERT INTO files(file_id,dir_id,leaf_name,hash,size_bytes,media_type,width,height,"
        "volume_serial,physical_file_id,change_time_100ns,link_count,reparse_tag,created_ms,"
        "modified_ms,accessed_ms,attributes,last_seen_run) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)")),
        qPrintable(query.lastError().text()));
      for (qsizetype index = 0; index < cachedPaths.size(); ++index)
      {
        const auto& inspected = inspectedFiles.at(index);
        qint64 dirId = 0;
        QString leafName;
        QVERIFY2(
          dedup::ensureFileDirectoryForPath(
            database, cachedPaths.at(index), &dirId, &leafName, &schemaError),
          qPrintable(schemaError));
        query.bindValue(0, static_cast<qint64>(index + 1));
        query.bindValue(1, dirId);
        query.bindValue(2, leafName);
        query.bindValue(3, QByteArray::fromHex(group.hashHex.toLatin1()));
        query.bindValue(4, group.sizeBytes);
        query.bindValue(5, static_cast<int>(group.mediaType));
        query.bindValue(6, group.width);
        query.bindValue(7, group.height);
        query.bindValue(8, dedup::unsignedIdentityValueToSqlInteger(inspected.volumeSerial));
        query.bindValue(9, dedup::fileIdBytes(inspected.fileId));
        query.bindValue(10, inspected.changeTime);
        query.bindValue(11, static_cast<qulonglong>(inspected.linkCount));
        query.bindValue(12, static_cast<qulonglong>(inspected.reparseTag));
        query.bindValue(13, 0);
        query.bindValue(14, 0);
        query.bindValue(15, 0);
        query.bindValue(16, static_cast<qulonglong>(inspected.attributes));
        query.bindValue(17, 1);
        QVERIFY2(query.exec(), qPrintable(query.lastError().text()));
      }
      database.close();
    }
    QSqlDatabase::removeDatabase(connection);

    dedup::DatabaseQueryHelperClient client;

    // Run 1: cache verification as the idle cache cleanup sends it. The skipped folder is only in
    // the lexical list and has no key range at all.
    auto request = makeRequest(path);
    request.operation = dedup::DatabaseQueryHelperOperation::VerifyCachePage;
    request.group = {};
    request.cacheScope = QDir(directory.path()).absolutePath();
    request.cacheScopePathKey =
      dedup::binaryPathKeyForDatabase(QStringView(request.cacheScope)).value_or(QByteArray{});
    request.cacheMaxRows = 64;
    request.cacheMaxElapsedMs = 500;
    request.preserveUncertainRows = true;
    QVERIFY(!request.cacheScopePathKey.isEmpty());
    request.excludedScopes.clear();
    request.lexicalExcludedScopes = {skippedFolder};

    QStringList announcedPaths;
    const auto result = client.run(
      request, nullptr,
      [&announcedPaths](const dedup::DatabaseQueryHelperEvent& event) {
        if (!event.cachePath.isEmpty())
          announcedPaths.push_back(event.cachePath);
      });
    QVERIFY2(result.success, qPrintable(result.errorMessage));
    // The row is still counted as checked, so a manual run's remainder stays
    // consistent with its target count.
    QCOMPARE(result.cacheCleanup.checkedPaths, 2);
    // The file under the skipped folder exists and matches its cached row, but it is not verified.
    // It goes to excludedPathKeys (not stalePathKeys) without being opened.
    QCOMPARE(result.cacheCleanup.verifiedPathKeys, QStringList{keptPath});
    QVERIFY(result.cacheCleanup.stalePathKeys.isEmpty());
    QCOMPARE(result.cacheCleanup.excludedPathKeys, QStringList{skippedPath});
    QVERIFY(result.cacheCleanup.unresolvedFindings.isEmpty());
    QVERIFY(result.cacheCleanup.deferredPathKeys.isEmpty());
    QVERIFY(announcedPaths.contains(keptPath));
    QVERIFY(!announcedPaths.contains(skippedPath));

    // Run 2: the foreground duplicate-group check before "Keep best", as the reconciliation sender
    // builds it. The skipped folder is in both lists, but its exact-case key range misses the
    // cached row (asserted above).
    auto groupRequest = makeRequest(path);
    groupRequest.operation = dedup::DatabaseQueryHelperOperation::VerifyDuplicateGroupPage;
    groupRequest.group = group;
    groupRequest.cacheScope = request.cacheScope;
    groupRequest.cacheScopePathKey = request.cacheScopePathKey;
    groupRequest.cacheMaxRows = 64;
    groupRequest.cacheMaxElapsedMs = 500;
    groupRequest.verificationGeneration = 1;
    groupRequest.recheckChangedContent = true;
    groupRequest.excludedScopes = {skippedFolder};
    groupRequest.lexicalExcludedScopes = {skippedFolder};

    QStringList groupAnnouncedPaths;
    const auto groupResult = client.run(
      groupRequest, nullptr,
      [&groupAnnouncedPaths](const dedup::DatabaseQueryHelperEvent& event) {
        if (!event.cachePath.isEmpty())
          groupAnnouncedPaths.push_back(event.cachePath);
      });
    // Success means "Keep best" is not blocked by the refused row.
    QVERIFY2(groupResult.success, qPrintable(groupResult.errorMessage));
    QCOMPARE(groupResult.cacheCleanup.checkedPaths, 2);
    QVERIFY(groupResult.cacheCleanup.stalePathKeys.isEmpty());
    QCOMPARE(groupResult.cacheCleanup.excludedPathKeys, QStringList{skippedPath});
    QCOMPARE(groupResult.cacheCleanup.verifiedPathKeys, QStringList{keptPath});
    QVERIFY(groupResult.cacheCleanup.contentRechecks.isEmpty());
    QVERIFY(groupAnnouncedPaths.contains(keptPath));
    QVERIFY(!groupAnnouncedPaths.contains(skippedPath));
  }

  void clientSeesEditsOnVolumesWithoutChangeTime()
  {
#ifdef Q_OS_WIN
    std::unique_ptr<QTemporaryDir> root;
    QString cachedPath;
    const QByteArray contents("sixteen byte txt");
    for (wchar_t letter = L'A'; letter <= L'Z' && !root; ++letter)
    {
      const wchar_t volumeRoot[] = {letter, L':', L'\\', L'\0'};
      if (GetDriveTypeW(volumeRoot) != DRIVE_FIXED) continue;
      auto candidate = std::make_unique<QTemporaryDir>(
        QStringLiteral("%1:/fsdc-write-time-XXXXXX").arg(QChar(letter)));
      if (!candidate->isValid()) continue;
      cachedPath = QDir(candidate->path()).filePath(QStringLiteral("photo.jpg"));
      QFile file(cachedPath);
      if (!file.open(QIODevice::WriteOnly) || file.write(contents) != contents.size()) continue;
      file.close();
      const auto inspected = dedup::inspectPhysicalFile(dedup::nativePath(cachedPath));
      if (inspected && inspected->identity.changeTime == 0) root = std::move(candidate);
    }
    if (!root) QSKIP("No writable local volume without change times is mounted.");

    dedup::PhysicalFileIdentity identity;
    {
      const auto inspected = dedup::inspectPhysicalFile(dedup::nativePath(cachedPath));
      QVERIFY(inspected.has_value());
      identity = inspected->identity;
    }
    const qint64 storedModifiedMs = QFileInfo(cachedPath).lastModified().toMSecsSinceEpoch();
    QCOMPARE(identity.lastWriteMs, storedModifiedMs);

    dedup::DuplicateGroup group;
    group.hashHex = QString::fromLatin1(
      QCryptographicHash::hash(contents, QCryptographicHash::Sha256).toHex());
    group.sizeBytes = contents.size();
    group.mediaType = dedup::MediaType::Photo;
    group.width = -1;
    group.height = -1;
    group.occurrences = 1;
    group.key = dedup::buildGroupKey(
      group.hashHex, group.sizeBytes, group.mediaType, group.width, group.height);

    QTemporaryDir databaseDirectory;
    QVERIFY(databaseDirectory.isValid());
    const QString path = QDir(databaseDirectory.path()).filePath(QStringLiteral("write-time.sqlite"));
    const QString connection = QStringLiteral("write_time_fixture_%1")
                                 .arg(QUuid::createUuid().toString(QUuid::Id128));
    const auto closeFixture = qScopeGuard([&] { QSqlDatabase::removeDatabase(connection); });
    QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
    database.setDatabaseName(path);
    QVERIFY2(database.open(), qPrintable(database.lastError().text()));
    QString error;
    QVERIFY2(enableForeignKeys(database, &error), qPrintable(error));
    QVERIFY2(dedup::ensureDatabaseSchema(database, &error), qPrintable(error));
    {
      QSqlQuery query(database);
      QVERIFY(query.exec(QStringLiteral(
        "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode) VALUES(1,0,1,0)")));
      qint64 dirId = 0;
      QString leafName;
      QVERIFY2(
        dedup::ensureFileDirectoryForPath(database, cachedPath, &dirId, &leafName, &error),
        qPrintable(error));
      QVERIFY2(query.prepare(QStringLiteral(
        "INSERT INTO files(file_id,dir_id,leaf_name,hash,size_bytes,media_type,width,height,"
        "volume_serial,physical_file_id,change_time_100ns,link_count,modified_ms,attributes,"
        "last_seen_run) VALUES(1,?,?,?,?,1,-1,-1,?,?,0,?,?,?,1)")),
        qPrintable(query.lastError().text()));
      query.addBindValue(dirId);
      query.addBindValue(leafName);
      query.addBindValue(QByteArray::fromHex(group.hashHex.toLatin1()));
      query.addBindValue(group.sizeBytes);
      query.addBindValue(dedup::unsignedIdentityValueToSqlInteger(identity.volumeSerial));
      query.addBindValue(dedup::fileIdBytes(identity.fileId));
      query.addBindValue(static_cast<qulonglong>(identity.linkCount));
      query.addBindValue(storedModifiedMs);
      query.addBindValue(static_cast<qulonglong>(identity.attributes));
      QVERIFY2(query.exec(), qPrintable(query.lastError().text()));
    }

    dedup::DatabaseQueryHelperClient client;
    auto pageRequest = makeRequest(path);
    pageRequest.operation = dedup::DatabaseQueryHelperOperation::VerifyCachePage;
    pageRequest.group = {};
    pageRequest.excludedScopes.clear();
    pageRequest.lexicalExcludedScopes.clear();
    pageRequest.cacheScope = QDir(root->path()).absolutePath();
    pageRequest.cacheScopePathKey =
      dedup::binaryPathKeyForDatabase(QStringView(pageRequest.cacheScope)).value_or(QByteArray{});
    pageRequest.cacheMaxRows = 64;
    pageRequest.cacheMaxElapsedMs = 500;
    const auto untouched = client.run(pageRequest);
    QVERIFY2(untouched.success, qPrintable(untouched.errorMessage));
    QCOMPARE(untouched.cacheCleanup.verifiedPathKeys, QStringList{cachedPath});

    // The bytes stay the same, so the group check below can prove the row and refresh it.
    QFile edited(cachedPath);
    QVERIFY(edited.open(QIODevice::ReadWrite));
    QVERIFY(edited.setFileTime(
      QDateTime::fromMSecsSinceEpoch(storedModifiedMs + 10'000), QFileDevice::FileModificationTime));
    edited.close();
    const auto changed = client.run(pageRequest);
    QVERIFY2(changed.success, qPrintable(changed.errorMessage));
    QCOMPARE(changed.cacheCleanup.changedPathKeys, QStringList{cachedPath});

    auto groupRequest = pageRequest;
    groupRequest.operation = dedup::DatabaseQueryHelperOperation::VerifyDuplicateGroupPage;
    groupRequest.group = group;
    groupRequest.verificationGeneration = 1;
    groupRequest.recheckChangedContent = true;
    const auto rechecked = client.run(groupRequest);
    QVERIFY2(rechecked.success, qPrintable(rechecked.errorMessage));
    QCOMPARE(rechecked.cacheCleanup.contentRechecks.size(), 1);
    QVERIFY2(
      DatabaseManager::applyCacheValidationResultToDatabase(
        database, rechecked.cacheCleanup, &error),
      qPrintable(error));
    {
      QSqlQuery stored(database);
      QVERIFY(stored.exec(QStringLiteral("SELECT modified_ms FROM files")) && stored.next());
      QCOMPARE(stored.value(0).toLongLong(), storedModifiedMs + 10'000);
    }
    database.close();
    database = {};
#else
    QSKIP("Native file identities are Windows-only.");
#endif
  }

  void clientAllowsInitialManualScopeIdentityBindingAndRejectsReplacement()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("initial-binding.sqlite"));
    const QString cachedPath = QDir(directory.path()).filePath(QStringLiteral("cached-photo.jpg"));
    QFile cachedFile(cachedPath);
    QVERIFY(cachedFile.open(QIODevice::WriteOnly));
    QCOMPARE(cachedFile.write("verified fixture"), qint64{16});
    cachedFile.close();
    const auto inspected = dedup::inspectPhysicalFile(dedup::nativePath(cachedPath));
    QVERIFY(inspected.has_value());

    const QString scope = QDir(directory.path()).absolutePath();
    const QByteArray scopePathKey =
      dedup::binaryPathKeyForDatabase(QStringView(scope)).value_or(QByteArray{});
    QVERIFY(!scopePathKey.isEmpty());
    const auto inspectedRoot =
      dedup::inspectPhysicalDirectoryForTraversal(dedup::nativePath(scope));
    QVERIFY(inspectedRoot.has_value());
    const QString connection = QStringLiteral("initial_binding_fixture_%1")
                                 .arg(QUuid::createUuid().toString(QUuid::Id128));
    {
      QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
      database.setDatabaseName(path);
      QVERIFY2(database.open(), qPrintable(database.lastError().text()));
      QString foreignKeyError;
      QVERIFY2(enableForeignKeys(database, &foreignKeyError), qPrintable(foreignKeyError));
      QString schemaError;
      QVERIFY2(dedup::ensureDatabaseSchema(database, &schemaError), qPrintable(schemaError));
      QSqlQuery query(database);
      QVERIFY(query.exec(QStringLiteral(
        "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode) VALUES(1,0,1,0)")));
      qint64 dirId = 0;
      QString leafName;
      QVERIFY2(
        dedup::ensureFileDirectoryForPath(database, cachedPath, &dirId, &leafName, &schemaError),
        qPrintable(schemaError));
      QVERIFY2(query.prepare(QStringLiteral(
        "INSERT INTO files(file_id,dir_id,leaf_name,hash,size_bytes,media_type,width,height,"
        "volume_serial,physical_file_id,change_time_100ns,link_count,reparse_tag,created_ms,"
        "modified_ms,accessed_ms,attributes,last_seen_run) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)")),
        qPrintable(query.lastError().text()));
      query.bindValue(0, qint64{1});
      query.bindValue(1, dirId);
      query.bindValue(2, leafName);
      query.bindValue(3, QByteArray::fromHex(QByteArray(64, 'a')));
      query.bindValue(4, inspected->identity.sizeBytes);
      query.bindValue(5, 1);
      query.bindValue(6, -1);
      query.bindValue(7, -1);
      query.bindValue(8, dedup::unsignedIdentityValueToSqlInteger(inspected->identity.volumeSerial));
      query.bindValue(9, dedup::fileIdBytes(inspected->identity.fileId));
      query.bindValue(10, inspected->identity.changeTime);
      query.bindValue(11, static_cast<qulonglong>(inspected->identity.linkCount));
      query.bindValue(12, static_cast<qulonglong>(inspected->identity.reparseTag));
      query.bindValue(13, 0);
      query.bindValue(14, 0);
      query.bindValue(15, 0);
      query.bindValue(16, static_cast<qulonglong>(inspected->identity.attributes));
      query.bindValue(17, 1);
      QVERIFY2(query.exec(), qPrintable(query.lastError().text()));
      QVERIFY2(query.exec(QStringLiteral(
        "INSERT INTO cache_validation_runs(id,configuration_digest,created_ms) "
        "VALUES(7,zeroblob(32),1)")),
        qPrintable(query.lastError().text()));
      QVERIFY(query.prepare(QStringLiteral(
        "INSERT INTO cache_validation_run_scopes(run_id,scope_path_key,scope_locator,"
        "root_volume_serial,root_file_id) VALUES(?,?,?,?,?)")));
      query.bindValue(0, 7);
      query.bindValue(1, scopePathKey);
      query.bindValue(2, scope);
      query.bindValue(3, 0);
      query.bindValue(4, QByteArray(16, '\0'));
      QVERIFY2(query.exec(), qPrintable(query.lastError().text()));
      // A ManualFull run must not trust a stale automatic-maintenance binding. Its proof is the
      // run-scope reservation above.
      QVERIFY(query.prepare(QStringLiteral(
        "INSERT INTO cache_validation_sweeps("
        "scope_path_key,scope_locator,root_volume_serial,root_file_id) VALUES(?,?,?,?)")));
      query.bindValue(0, scopePathKey);
      query.bindValue(1, scope);
      query.bindValue(2, qlonglong{1});
      query.bindValue(3, QByteArray(16, 's'));
      QVERIFY2(query.exec(), qPrintable(query.lastError().text()));
      database.close();
    }
    QSqlDatabase::removeDatabase(connection);

    auto request = makeRequest(path);
    request.operation = dedup::DatabaseQueryHelperOperation::VerifyCachePage;
    request.cacheScope = scope;
    request.cacheScopePathKey = scopePathKey;
    request.cacheRunId = 7;
    request.cacheMaxRows = 64;
    request.cacheMaxElapsedMs = 500;
    request.cacheVerificationMode =
      dedup::DatabaseQueryHelperCacheVerificationMode::ManualFull;
    dedup::DatabaseQueryHelperClient client;
    const auto initial = client.run(request);
    QVERIFY2(initial.success, qPrintable(initial.errorMessage));
    QCOMPARE(initial.cacheCleanup.checkedPaths, 1);
    QCOMPARE(initial.cacheCleanup.sweepSeeds.size(), 1);
    const auto& initialSeed = initial.cacheCleanup.sweepSeeds.first();
    QVERIFY(initialSeed.authorized);
    QCOMPARE(initialSeed.rootVolumeSerial, inspectedRoot->identity.volumeSerial);
    QCOMPARE(initialSeed.rootFileId, dedup::fileIdBytes(inspectedRoot->identity.fileId));

    const QString mismatchConnection = QStringLiteral("initial_binding_mismatch_%1")
                                         .arg(QUuid::createUuid().toString(QUuid::Id128));
    {
      QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), mismatchConnection);
      database.setDatabaseName(path);
      QVERIFY2(database.open(), qPrintable(database.lastError().text()));
      QString foreignKeyError;
      QVERIFY2(enableForeignKeys(database, &foreignKeyError), qPrintable(foreignKeyError));
      QSqlQuery query(database);
      QVERIFY(query.prepare(QStringLiteral(
        "UPDATE cache_validation_run_scopes SET root_volume_serial=?,root_file_id=? "
        "WHERE run_id=? AND scope_path_key=?")));
      query.bindValue(0, dedup::unsignedIdentityValueToSqlInteger(inspectedRoot->identity.volumeSerial));
      query.bindValue(1, QByteArray(16, 'x'));
      query.bindValue(2, 7);
      query.bindValue(3, scopePathKey);
      QVERIFY2(query.exec(), qPrintable(query.lastError().text()));
      database.close();
    }
    QSqlDatabase::removeDatabase(mismatchConnection);

    const auto mismatch = client.run(request);
    QVERIFY2(mismatch.success, qPrintable(mismatch.errorMessage));
    QCOMPARE(mismatch.cacheCleanup.checkedPaths, 0);
    QCOMPARE(mismatch.cacheCleanup.sweepSeeds.size(), 1);
    QVERIFY(!mismatch.cacheCleanup.sweepSeeds.first().authorized);
    QVERIFY(mismatch.cacheCleanup.sweepSeeds.first().lastError.contains(
      QStringLiteral("identity changed"), Qt::CaseInsensitive));
  }

  void clientAdvancesOldestTimestampedLaneAfterLegacyLane()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("lane-order.sqlite"));
    const QString scope = QDir(directory.path()).absolutePath();
    const QByteArray scopePathKey =
      dedup::binaryPathKeyForDatabase(QStringView(scope)).value_or(QByteArray{});
    QVERIFY(!scopePathKey.isEmpty());
    const auto inspectedRoot =
      dedup::inspectPhysicalDirectoryForTraversal(dedup::nativePath(scope));
    QVERIFY(inspectedRoot.has_value());

    const QStringList cachedPaths{
      QDir(directory.path()).filePath(QStringLiteral("legacy-photo.jpg")),
      QDir(directory.path()).filePath(QStringLiteral("timestamped-photo.jpg"))};
    QVector<dedup::PhysicalFileIdentity> inspectedFiles;
    inspectedFiles.reserve(cachedPaths.size());
    for (const QString& cachedPath : cachedPaths)
    {
      QFile cachedFile(cachedPath);
      QVERIFY(cachedFile.open(QIODevice::WriteOnly));
      QCOMPARE(cachedFile.write("verified fixture"), qint64{16});
      cachedFile.close();
      const auto inspected = dedup::inspectPhysicalFile(dedup::nativePath(cachedPath));
      QVERIFY(inspected.has_value());
      inspectedFiles.push_back(inspected->identity);
    }
    const QByteArray legacyKey =
      dedup::binaryPathKeyForDatabase(QStringView(cachedPaths.at(0))).value_or(QByteArray{});
    const QByteArray timestampedKey =
      dedup::binaryPathKeyForDatabase(QStringView(cachedPaths.at(1))).value_or(QByteArray{});
    QVERIFY(!legacyKey.isEmpty());
    QVERIFY(!timestampedKey.isEmpty());

    const QString connection = QStringLiteral("lane_order_fixture_%1")
                                 .arg(QUuid::createUuid().toString(QUuid::Id128));
    {
      QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
      database.setDatabaseName(path);
      QVERIFY2(database.open(), qPrintable(database.lastError().text()));
      QString foreignKeyError;
      QVERIFY2(enableForeignKeys(database, &foreignKeyError), qPrintable(foreignKeyError));
      QString schemaError;
      QVERIFY2(dedup::ensureDatabaseSchema(database, &schemaError), qPrintable(schemaError));
      QSqlQuery query(database);
      QVERIFY(query.exec(QStringLiteral(
        "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode) VALUES(1,0,1,0)")));
      QVERIFY(query.prepare(QStringLiteral(
        "INSERT INTO files(file_id,dir_id,leaf_name,hash,size_bytes,media_type,width,height,"
        "volume_serial,physical_file_id,change_time_100ns,link_count,reparse_tag,created_ms,"
        "modified_ms,accessed_ms,attributes,last_seen_run,first_indexed_ms,last_attempt_ms,"
        "last_successful_ms,last_manual_run_id) "
        "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)")));
      for (qsizetype index = 0; index < cachedPaths.size(); ++index)
      {
        const auto& inspected = inspectedFiles.at(index);
        qint64 dirId = 0;
        QString leafName;
        QVERIFY2(
          dedup::ensureFileDirectoryForPath(
            database, cachedPaths.at(index), &dirId, &leafName, &schemaError),
          qPrintable(schemaError));
        query.bindValue(0, static_cast<qint64>(index + 1));
        query.bindValue(1, dirId);
        query.bindValue(2, leafName);
        query.bindValue(3, QByteArray::fromHex(QByteArray(
          64, static_cast<char>('a' + static_cast<int>(index)))));
        query.bindValue(4, inspected.sizeBytes);
        query.bindValue(5, 1);
        query.bindValue(6, -1);
        query.bindValue(7, -1);
        query.bindValue(
          8,
          index == 0 ? qint64{0}
                     : dedup::unsignedIdentityValueToSqlInteger(inspected.volumeSerial));
        query.bindValue(
          9, index == 0 ? QByteArray::fromRawData("", 0) : dedup::fileIdBytes(inspected.fileId));
        query.bindValue(10, inspected.changeTime);
        query.bindValue(11, static_cast<qulonglong>(inspected.linkCount));
        query.bindValue(12, static_cast<qulonglong>(inspected.reparseTag));
        query.bindValue(13, 0);
        query.bindValue(14, 0);
        query.bindValue(15, 0);
        query.bindValue(16, static_cast<qulonglong>(inspected.attributes));
        query.bindValue(17, 1);
        query.bindValue(18, index == 1 ? 20 : 0);
        query.bindValue(19, index == 1 ? 10 : 0);
        query.bindValue(20, 0);
        query.bindValue(21, 0);
        QVERIFY2(query.exec(), qPrintable(query.lastError().text()));
      }
      QVERIFY2(query.exec(QStringLiteral(
        "INSERT INTO cache_validation_runs(id,configuration_digest,created_ms) "
        "VALUES(7,zeroblob(32),1)")),
        qPrintable(query.lastError().text()));
      QVERIFY(query.prepare(QStringLiteral(
        "INSERT INTO cache_validation_run_scopes(run_id,scope_path_key,scope_locator,"
        "root_volume_serial,root_file_id) VALUES(?,?,?,?,?)")));
      query.bindValue(0, 7);
      query.bindValue(1, scopePathKey);
      query.bindValue(2, scope);
      query.bindValue(3, dedup::unsignedIdentityValueToSqlInteger(inspectedRoot->identity.volumeSerial));
      query.bindValue(4, dedup::fileIdBytes(inspectedRoot->identity.fileId));
      QVERIFY2(query.exec(), qPrintable(query.lastError().text()));
      QVERIFY(query.prepare(QStringLiteral(
        "INSERT INTO cache_validation_sweeps(scope_path_key,scope_locator,root_file_id,"
        "cursor_path_key,state) VALUES(?,?,?, ?,1)")));
      query.bindValue(0, scopePathKey);
      query.bindValue(1, scope);
      query.bindValue(2, QByteArray(16, '\0'));
      query.bindValue(3, QByteArray(256, static_cast<char>(0xff)));
      QVERIFY2(query.exec(), qPrintable(query.lastError().text()));
      database.close();
    }
    QSqlDatabase::removeDatabase(connection);

    auto request = makeRequest(path);
    request.operation = dedup::DatabaseQueryHelperOperation::VerifyCachePage;
    request.cacheScope = scope;
    request.cacheScopePathKey = scopePathKey;
    request.cacheRunId = 7;
    request.cacheTargetGeneration = 1;
    request.cacheMaxRows = 1;
    request.cacheMaxElapsedMs = 2'000;
    request.cacheVerificationMode =
      dedup::DatabaseQueryHelperCacheVerificationMode::ManualFull;
    request.cacheVerificationOrder =
      dedup::DatabaseQueryHelperCacheVerificationOrder::OldestFirst;
    request.cachePreferOldest = true;
    request.cacheTimestampLane =
      dedup::DatabaseQueryHelperCacheTimestampLane::NeverSuccessfullyVerified;

    dedup::DatabaseQueryHelperClient client;
    request.cacheOrderingLane = dedup::DatabaseQueryHelperCacheOrderingLane::Untracked;
    const auto legacy = client.run(request);
    QVERIFY2(legacy.success, qPrintable(legacy.errorMessage));
    QCOMPARE(legacy.cacheCleanup.checkedPaths, 1);
    QCOMPARE(legacy.cacheCleanup.validationRunId, qint64{7});
    QCOMPARE(legacy.cacheCleanup.changedPathKeys, QStringList{cachedPaths.at(0)});
    QCOMPARE(legacy.cacheCleanup.resumeAfterPathKeyBlob, legacyKey);

    // Save the first row's state as the writer does. The next timestamped lane then doesn't overlap
    // the legacy lane, and the test can count every row of this run once.
    {
      const QString stateConnection = QStringLiteral("lane_state_%1")
                                        .arg(QUuid::createUuid().toString(QUuid::Id128));
      QSqlDatabase stateDb = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), stateConnection);
      stateDb.setDatabaseName(path);
      QVERIFY2(stateDb.open(), qPrintable(stateDb.lastError().text()));
      QString stateForeignKeyError;
      QVERIFY2(enableForeignKeys(stateDb, &stateForeignKeyError), qPrintable(stateForeignKeyError));
      QSqlQuery stateQuery(stateDb);
      QVERIFY(stateQuery.prepare(QStringLiteral(
        "UPDATE files SET first_indexed_ms=?,last_attempt_ms=?,last_successful_ms=?,"
        "last_manual_run_id=? WHERE file_id=?")));
      stateQuery.bindValue(0, 0);
      stateQuery.bindValue(1, 100);
      stateQuery.bindValue(2, 100);
      stateQuery.bindValue(3, 7);
      stateQuery.bindValue(4, qint64{1});
      QVERIFY2(stateQuery.exec(), qPrintable(stateQuery.lastError().text()));
      stateDb.close();
      stateDb = QSqlDatabase();
      QSqlDatabase::removeDatabase(stateConnection);
    }
    QCOMPARE(legacy.cacheCleanup.validationRunId, qint64{7});
    QCOMPARE(legacy.cacheCleanup.targetGeneration, qint64{1});

    request.cacheOrderingLane = dedup::DatabaseQueryHelperCacheOrderingLane::Timestamped;
    request.cacheCursorPathKey.clear();
    request.cacheCursorRowId = 0;
    request.cacheCursorLastAttemptMs = 0;
    request.cacheCursorLastSuccessfulMs = 0;
    request.cacheCursorFirstIndexedMs = 0;
    const auto timestamped = client.run(request);
    QVERIFY2(timestamped.success, qPrintable(timestamped.errorMessage));
    QCOMPARE(timestamped.cacheCleanup.checkedPaths, 1);
    QCOMPARE(timestamped.cacheCleanup.validationRunId, qint64{7});
    QCOMPARE(timestamped.cacheCleanup.verifiedPathKeys, QStringList{cachedPaths.at(1)});
    QCOMPARE(timestamped.cacheCleanup.resumeAfterPathKeyBlob, timestampedKey);
    QCOMPARE(timestamped.cacheCleanup.resumeAfterLastAttemptMs, qint64{10});
    QCOMPARE(timestamped.cacheCleanup.resumeAfterFirstIndexedMs, qint64{20});

    {
      const QString stateConnection = QStringLiteral("lane_state_after_%1")
                                        .arg(QUuid::createUuid().toString(QUuid::Id128));
      QSqlDatabase stateDb = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), stateConnection);
      stateDb.setDatabaseName(path);
      QVERIFY2(stateDb.open(), qPrintable(stateDb.lastError().text()));
      QString stateForeignKeyError;
      QVERIFY2(enableForeignKeys(stateDb, &stateForeignKeyError), qPrintable(stateForeignKeyError));
      QSqlQuery stateQuery(stateDb);
      QVERIFY(stateQuery.prepare(QStringLiteral(
        "UPDATE files SET last_attempt_ms=?,last_successful_ms=?,"
        "last_manual_run_id=? WHERE file_id=?")));
      stateQuery.bindValue(0, 200);
      stateQuery.bindValue(1, 200);
      stateQuery.bindValue(2, 7);
      stateQuery.bindValue(3, qint64{2});
      QVERIFY2(stateQuery.exec(), qPrintable(stateQuery.lastError().text()));
      stateDb.close();
      stateDb = QSqlDatabase();
      QSqlDatabase::removeDatabase(stateConnection);
    }

    // A continuation in the finished timestamped lane must be terminal. Neither row may be selected
    // again for the same validation run.
    request.cacheTimestampLane = dedup::DatabaseQueryHelperCacheTimestampLane::SuccessfullyVerified;
    request.cacheCursorPathKey.clear();
    request.cacheCursorRowId = 0;
    request.cacheCursorLastAttemptMs = 0;
    request.cacheCursorLastSuccessfulMs = 0;
    request.cacheCursorFirstIndexedMs = 0;
    const auto completed = client.run(request);
    QVERIFY2(completed.success, qPrintable(completed.errorMessage));
    QCOMPARE(completed.cacheCleanup.checkedPaths, 0);
    QVERIFY(!completed.cacheCleanup.moreRemaining);

    request.cacheCursorPathKey = timestamped.cacheCleanup.resumeAfterPathKeyBlob;
    request.cacheCursorRowId = timestamped.cacheCleanup.resumeAfterRowId;
    request.cacheCursorLastAttemptMs = timestamped.cacheCleanup.resumeAfterLastAttemptMs;
    request.cacheCursorLastSuccessfulMs = timestamped.cacheCleanup.resumeAfterLastSuccessfulMs;
    request.cacheCursorFirstIndexedMs = timestamped.cacheCleanup.resumeAfterFirstIndexedMs;
    const auto exhausted = client.run(request);
    QVERIFY2(exhausted.success, qPrintable(exhausted.errorMessage));
    QCOMPARE(exhausted.cacheCleanup.checkedPaths, 0);
    QVERIFY(!exhausted.cacheCleanup.moreRemaining);

    // Canonical-order ManualFull uses the same secure verifier query without a timestamp lane. Rows
    // this run already stamped must still be excluded if its cursor restarts from the beginning.
    request.cacheVerificationOrder =
      dedup::DatabaseQueryHelperCacheVerificationOrder::Canonical;
    request.cachePreferOldest = false;
    request.cacheOrderingLane = dedup::DatabaseQueryHelperCacheOrderingLane::Untracked;
    request.cacheCursorPathKey.clear();
    request.cacheCursorRowId = 0;
    request.cacheCursorLastAttemptMs = 0;
    request.cacheCursorLastSuccessfulMs = 0;
    request.cacheCursorFirstIndexedMs = 0;
    const auto canonicalAlreadyHandled = client.run(request);
    QVERIFY2(canonicalAlreadyHandled.success, qPrintable(canonicalAlreadyHandled.errorMessage));
    QCOMPARE(canonicalAlreadyHandled.cacheCleanup.checkedPaths, 0);
    QVERIFY(!canonicalAlreadyHandled.cacheCleanup.moreRemaining);
  }

  void protocolAndClientSupportOver512SkippedFoldersViaChunkedFrames()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString scope = QDir(directory.path()).absolutePath();
    const QString path = QDir(scope).filePath(QStringLiteral("many-skips.sqlite"));
    const QString keptPath = QDir(scope).filePath(QStringLiteral("kept.jpg"));
    const QString targetDir = QDir(scope).filePath(QStringLiteral("skipped-0599"));
    QVERIFY(QDir().mkpath(targetDir));
    const QString skippedPath = QDir(targetDir).filePath(QStringLiteral("blocked.jpg"));
    for (const QString& filePath : {keptPath, skippedPath})
    {
      QFile file(filePath);
      QVERIFY(file.open(QIODevice::WriteOnly));
      QCOMPARE(file.write("duplicate content"), qint64{17});
      file.close();
    }
    const auto keptInfo = dedup::inspectPhysicalFile(dedup::nativePath(keptPath));
    const auto skippedInfo = dedup::inspectPhysicalFile(dedup::nativePath(skippedPath));
    QVERIFY(keptInfo.has_value() && skippedInfo.has_value());

    const QString connection = QStringLiteral("many_skips_") + QUuid::createUuid().toString(QUuid::Id128);
    {
      QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
      db.setDatabaseName(path);
      QVERIFY2(db.open(), qPrintable(db.lastError().text()));
      QString error;
      QVERIFY2(enableForeignKeys(db, &error), qPrintable(error));
      QVERIFY2(dedup::ensureDatabaseSchema(db, &error), qPrintable(error));
      QSqlQuery q(db);
      QVERIFY(q.exec(QStringLiteral(
        "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode) VALUES(1,0,1,0)")));
      QVERIFY(q.prepare(QStringLiteral(
        "INSERT INTO files(file_id,dir_id,leaf_name,hash,size_bytes,media_type,width,height,"
        "volume_serial,physical_file_id,change_time_100ns,link_count,reparse_tag,created_ms,"
        "modified_ms,accessed_ms,attributes,last_seen_run) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,1)")));
      const QList<std::pair<QString, dedup::PhysicalFileIdentity>> rows{
        {keptPath, keptInfo->identity}, {skippedPath, skippedInfo->identity}};
      for (qsizetype i = 0; i < rows.size(); ++i)
      {
        qint64 dirId = 0;
        QString leafName;
        QVERIFY2(dedup::ensureFileDirectoryForPath(db, rows.at(i).first, &dirId, &leafName, &error),
                 qPrintable(error));
        const auto& id = rows.at(i).second;
        q.bindValue(0, static_cast<qint64>(i + 1));
        q.bindValue(1, dirId);
        q.bindValue(2, leafName);
        q.bindValue(3, QByteArray::fromHex(QByteArray(64, 'c')));
        q.bindValue(4, static_cast<qint64>(id.sizeBytes));
        q.bindValue(5, 1);
        q.bindValue(6, -1);
        q.bindValue(7, -1);
        q.bindValue(8, dedup::unsignedIdentityValueToSqlInteger(id.volumeSerial));
        q.bindValue(9, dedup::fileIdBytes(id.fileId));
        q.bindValue(10, id.changeTime);
        q.bindValue(11, static_cast<qulonglong>(id.linkCount));
        q.bindValue(12, static_cast<qulonglong>(id.reparseTag));
        q.bindValue(13, 0);
        q.bindValue(14, 0);
        q.bindValue(15, 0);
        q.bindValue(16, static_cast<qulonglong>(id.attributes));
        QVERIFY2(q.exec(), qPrintable(q.lastError().text()));
      }
      db.close();
    }
    QSqlDatabase::removeDatabase(connection);

    auto request = makeRequest(path);
    request.operation = dedup::DatabaseQueryHelperOperation::VerifyCachePage;
    request.group = {};
    request.cacheScope = scope;
    request.cacheScopePathKey =
      dedup::binaryPathKeyForDatabase(QStringView(scope)).value_or(QByteArray{});
    request.cacheMaxRows = 64;
    request.cacheMaxElapsedMs = 1500;
    request.excludedScopes.clear();
    // 600 distinct skipped folders, more than kDatabaseQueryHelperMaxScopes = 512. The 600th is
    // spelled in a different letter case than the cached path.
    for (int index = 0; index < 600; ++index)
    {
      request.lexicalExcludedScopes.push_back(
        QDir(scope).filePath(QStringLiteral("Skipped-%1").arg(index, 4, 10, QLatin1Char('0'))));
    }

    const auto frames = dedup::encodeDatabaseQueryHelperRequestFrames(request);
    QVERIFY2(frames.has_value(), frames ? "" : qPrintable(frames.error()));
    QCOMPARE(frames->size(), 3);  // 1 header + 2 chunks (512 + 88)
    const auto header = dedup::decodeDatabaseQueryHelperRequest(frames->at(0));
    QVERIFY2(header.has_value(), header ? "" : qPrintable(header.error()));
    QCOMPARE(header->lexicalExcludedScopeChunks, 2);
    QVERIFY(header->lexicalExcludedScopes.isEmpty());
    const auto chunk0 = dedup::decodeDatabaseQueryHelperLexicalExcludedChunk(frames->at(1));
    const auto chunk1 = dedup::decodeDatabaseQueryHelperLexicalExcludedChunk(frames->at(2));
    QVERIFY(chunk0.has_value() && chunk1.has_value());
    QCOMPARE(chunk0->sequence, 0);
    QVERIFY(!chunk0->finalChunk);
    QCOMPARE(chunk0->scopes.size(), dedup::kDatabaseQueryHelperMaxScopes);
    QCOMPARE(chunk1->sequence, 1);
    QVERIFY(chunk1->finalChunk);
    QCOMPARE(chunk1->scopes.size(), 600 - dedup::kDatabaseQueryHelperMaxScopes);

    // Malformed chunk frames and ambiguous headers must be refused.
    auto badHeader = *header;
    badHeader.lexicalExcludedScopes = {QStringLiteral("C:/inline")};
    QVERIFY(!dedup::encodeDatabaseQueryHelperRequest(badHeader).has_value());
    dedup::DatabaseQueryHelperLexicalExcludedChunk badChunk = *chunk0;
    badChunk.scopes.clear();
    QVERIFY(!dedup::encodeDatabaseQueryHelperLexicalExcludedChunk(badChunk).has_value());
    QJsonObject unknownField = QJsonDocument::fromJson(frames->at(1)).object();
    unknownField.insert(QStringLiteral("extra"), true);
    QVERIFY(!dedup::decodeDatabaseQueryHelperLexicalExcludedChunk(
      QJsonDocument(unknownField).toJson(QJsonDocument::Compact)).has_value());

    // End-to-end execution through the real disposable query helper.
    dedup::DatabaseQueryHelperClient client;
    QStringList announcedPaths;
    const auto result = client.run(
      request, nullptr,
      [&announcedPaths](const dedup::DatabaseQueryHelperEvent& event) {
        if (!event.cachePath.isEmpty())
          announcedPaths.push_back(event.cachePath);
      });
    QVERIFY2(result.success, qPrintable(result.errorMessage));
    QCOMPARE(result.cacheCleanup.checkedPaths, 2);
    QCOMPARE(result.cacheCleanup.verifiedPathKeys, QStringList{keptPath});
    QVERIFY(result.cacheCleanup.stalePathKeys.isEmpty());
    QCOMPARE(result.cacheCleanup.excludedPathKeys, QStringList{skippedPath});
    QVERIFY(announcedPaths.contains(keptPath));
    QVERIFY(!announcedPaths.contains(skippedPath));
  }

  void clientPreservesCursorWhenHelperKilledRightAfterUnannouncedRow()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString scope = QDir(directory.path()).absolutePath();
    const QString path = QDir(scope).filePath(QStringLiteral("hang-after-unannounced.sqlite"));
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QVERIFY(file.write("fixture") > 0);
    file.close();

    const QString row1Path = QDir(scope).filePath(QStringLiteral("a-announced.jpg"));
    const QByteArray row1Key =
      dedup::binaryPathKeyForDatabase(QStringView(row1Path)).value_or(QByteArray{});
    const QString row2Path = QDir(scope).filePath(QStringLiteral("b-skipped/hidden.jpg"));
    const QByteArray row2Key =
      dedup::binaryPathKeyForDatabase(QStringView(row2Path)).value_or(QByteArray{});
    QVERIFY(!row1Key.isEmpty() && !row2Key.isEmpty());

    dedup::DatabaseQueryHelperClient::Options options;
    options.helperPath = QCoreApplication::applicationFilePath();
    options.wallTimeoutMs = 1000;
    options.cancellationGraceMs = 50;
    dedup::DatabaseQueryHelperClient client(options);

    const auto restoreCue = qScopeGuard([]() { qunsetenv("FSDC_TEST_HELPER_HANG_CUE"); });

    // Case 1 & 2: the helper hangs right after delivering Row 2 (unannounced) while
    // currentCachePath still holds Row 1 (announced earlier). The client must NOT make up a timeout
    // outcome for Row 1 or rewind the cursor.
    for (const bool preserveUncertain : {false, true})
    {
      qputenv("FSDC_TEST_HELPER_HANG_CUE", QByteArrayLiteral("after-unannounced-row"));
      auto request = makeRequest(path);
      request.operation = dedup::DatabaseQueryHelperOperation::VerifyCachePage;
      request.group = {};
      request.cacheScope = scope;
      request.cacheScopePathKey =
        dedup::binaryPathKeyForDatabase(QStringView(scope)).value_or(QByteArray{});
      request.cacheMaxRows = 64;
      request.cacheMaxElapsedMs = 1500;
      request.preserveUncertainRows = preserveUncertain;
      request.cacheVerificationMode =
        preserveUncertain ? dedup::DatabaseQueryHelperCacheVerificationMode::AutomaticSlice
                          : dedup::DatabaseQueryHelperCacheVerificationMode::ManualFull;
      request.cacheRunId = preserveUncertain ? 0 : 7;

      const auto result = client.run(request);
      QVERIFY2(result.success, qPrintable(result.errorMessage));
      QVERIFY(result.helperFailed);
      QCOMPARE(result.errorCode, dedup::DatabaseQueryHelperClient::ErrorCode::TimedOut);
      QVERIFY(result.cacheCleanup.moreRemaining);
      QCOMPARE(result.cacheCleanup.checkedPaths, 2);
      QCOMPARE(result.cacheCleanup.unresolvedPaths, 0);
      QVERIFY(result.cacheCleanup.unresolvedFindings.isEmpty());
      QVERIFY(result.cacheCleanup.deferredPathKeys.isEmpty());
      QCOMPARE(result.cacheCleanup.verifiedPathKeys, QStringList{row1Path});
      QCOMPARE(result.cacheCleanup.excludedPathKeys, QStringList{row2Path});
      QCOMPARE(result.cacheCleanup.resumeAfterPathKey, row2Path);
      QCOMPARE(result.cacheCleanup.resumeAfterPathKeyBlob, row2Key);
      QCOMPARE(result.cacheCleanup.resumeAfterRowId, qint64{2});
      QCOMPARE(result.cacheCleanup.resumeAfterLastAttemptMs, qint64{11});
      QCOMPARE(result.cacheCleanup.resumeAfterLastSuccessfulMs, qint64{21});
      QCOMPARE(result.cacheCleanup.resumeAfterFirstIndexedMs, qint64{31});
      // Seed frame + Row 1 frame + Row 2 frame, with no made-up 4th chunk.
      QCOMPARE(result.cacheCleanupChunks.size(), 3);
    }

    // Control: hanging while an announced row has not been delivered yet MUST
    // synthesize the unresolved outcome and advance the cursor to Row 1.
    qputenv("FSDC_TEST_HELPER_HANG_CUE", QByteArrayLiteral("during-announced-row"));
    auto controlRequest = makeRequest(path);
    controlRequest.operation = dedup::DatabaseQueryHelperOperation::VerifyCachePage;
    controlRequest.group = {};
    controlRequest.cacheScope = scope;
    controlRequest.cacheScopePathKey =
      dedup::binaryPathKeyForDatabase(QStringView(scope)).value_or(QByteArray{});
    controlRequest.cacheMaxRows = 64;
    controlRequest.cacheMaxElapsedMs = 1500;
    controlRequest.preserveUncertainRows = false;
    controlRequest.cacheVerificationMode =
      dedup::DatabaseQueryHelperCacheVerificationMode::ManualFull;
    controlRequest.cacheRunId = 7;

    const auto control = client.run(controlRequest);
    QVERIFY2(control.success, qPrintable(control.errorMessage));
    QVERIFY(control.helperFailed);
    QCOMPARE(control.errorCode, dedup::DatabaseQueryHelperClient::ErrorCode::TimedOut);
    QCOMPARE(control.cacheCleanup.checkedPaths, 1);
    QCOMPARE(control.cacheCleanup.unresolvedPaths, 1);
    QCOMPARE(control.cacheCleanup.unresolvedFindings.size(), 1);
    QCOMPARE(control.cacheCleanup.unresolvedFindings.first().path, row1Path);
    QCOMPARE(control.cacheCleanup.resumeAfterPathKey, row1Path);
    QCOMPARE(control.cacheCleanup.resumeAfterPathKeyBlob, row1Key);
    QCOMPARE(control.cacheCleanup.resumeAfterRowId, qint64{1});
  }

  void verifyCachePageMarksSweepCompleteOnFinalEmptyProbe()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("sweep-complete.sqlite"));
    const QString smallScope = QDir(directory.path()).filePath(QStringLiteral("small-scope"));
    const QString emptyScope = QDir(directory.path()).filePath(QStringLiteral("empty-scope"));
    const QString batchScope = QDir(directory.path()).filePath(QStringLiteral("batch-scope"));
    QVERIFY(QDir().mkpath(smallScope));
    QVERIFY(QDir().mkpath(emptyScope));
    QVERIFY(QDir().mkpath(batchScope));

    QVector<std::pair<QString, dedup::PhysicalFileIdentity>> seededFiles;
    seededFiles.reserve(73);
    const auto createSeedFile = [&](const QString& filePath) {
      QFile file(filePath);
      QVERIFY(file.open(QIODevice::WriteOnly));
      QCOMPARE(file.write("sweep fixture"), qint64{13});
      file.close();
      const auto inspected = dedup::inspectPhysicalFile(dedup::nativePath(filePath));
      QVERIFY(inspected.has_value());
      seededFiles.push_back({filePath, inspected->identity});
    };
    for (int index = 0; index < 3; ++index)
    {
      createSeedFile(QDir(smallScope).filePath(QStringLiteral("small-%1.jpg").arg(index)));
    }
    for (int index = 0; index < 70; ++index)
    {
      createSeedFile(
        QDir(batchScope).filePath(QStringLiteral("batch-%1.jpg").arg(index, 3, 10, QLatin1Char('0'))));
    }

    const QString connection = QStringLiteral("sweep_complete_fixture_%1")
                                 .arg(QUuid::createUuid().toString(QUuid::Id128));
    {
      QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
      database.setDatabaseName(path);
      QVERIFY2(database.open(), qPrintable(database.lastError().text()));
      QString error;
      QVERIFY2(enableForeignKeys(database, &error), qPrintable(error));
      QVERIFY2(dedup::ensureDatabaseSchema(database, &error), qPrintable(error));
      QSqlQuery query(database);
      QVERIFY2(query.exec(QStringLiteral(
                 "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode) VALUES(1,0,1,0)")),
               qPrintable(query.lastError().text()));
      QVERIFY(database.transaction());
      QHash<QString, qint64> dirIdByParent;
      QVERIFY2(query.prepare(QStringLiteral(
                 "INSERT INTO files(file_id,dir_id,leaf_name,hash,size_bytes,media_type,width,height,"
                 "volume_serial,physical_file_id,change_time_100ns,link_count,reparse_tag,created_ms,"
                 "modified_ms,accessed_ms,attributes,last_seen_run) "
                 "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,1)")),
               qPrintable(query.lastError().text()));
      for (qsizetype index = 0; index < seededFiles.size(); ++index)
      {
        const QString& filePath = seededFiles.at(index).first;
        const auto& identity = seededFiles.at(index).second;
        const QFileInfo info(filePath);
        const QString parentPath = info.absolutePath();
        qint64 dirId = dirIdByParent.value(parentPath, 0);
        QString leafName = info.fileName();
        if (dirId <= 0)
        {
          QVERIFY2(
            dedup::ensureFileDirectoryForPath(database, filePath, &dirId, &leafName, &error),
            qPrintable(error));
          dirIdByParent.insert(parentPath, dirId);
        }
        QByteArray digest(32, '\0');
        digest[0] = static_cast<char>((index / 256) & 0xff);
        digest[1] = static_cast<char>(index & 0xff);
        query.bindValue(0, static_cast<qint64>(index + 1));
        query.bindValue(1, dirId);
        query.bindValue(2, leafName);
        query.bindValue(3, digest);
        query.bindValue(4, static_cast<qint64>(identity.sizeBytes));
        query.bindValue(5, 1);
        query.bindValue(6, -1);
        query.bindValue(7, -1);
        query.bindValue(8, dedup::unsignedIdentityValueToSqlInteger(identity.volumeSerial));
        query.bindValue(9, dedup::fileIdBytes(identity.fileId));
        query.bindValue(10, identity.changeTime);
        query.bindValue(11, static_cast<qulonglong>(identity.linkCount));
        query.bindValue(12, static_cast<qulonglong>(identity.reparseTag));
        query.bindValue(13, 0);
        query.bindValue(14, 0);
        query.bindValue(15, 0);
        query.bindValue(16, static_cast<qulonglong>(identity.attributes));
        QVERIFY2(query.exec(), qPrintable(query.lastError().text()));
      }
      QVERIFY2(database.commit(), qPrintable(database.lastError().text()));
      database.close();
    }
    QSqlDatabase::removeDatabase(connection);

    struct SweepRow
    {
      int state = -1;
      QByteArray cursorPathKey;
      qint64 cursorRowId = -1;
      qint64 lastStartedMs = -1;
      qint64 lastCompletedMs = -1;
      qint64 checkedCount = -1;
    };
    const auto applyAndReadSweep = [&](const DatabaseManager::CacheCleanupResult& cleanup,
                                       const QByteArray& scopeKey) -> SweepRow {
      SweepRow row;
      const QString applyConn = QStringLiteral("sweep_apply_%1")
                                  .arg(QUuid::createUuid().toString(QUuid::Id128));
      {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), applyConn);
        db.setDatabaseName(path);
        if (!db.open())
          return row;
        QString error;
        if (!enableForeignKeys(db, &error))
          return row;
        if (!DatabaseManager::applyCacheValidationResultToDatabase(db, cleanup, &error))
          return row;
        QSqlQuery q(db);
        if (q.prepare(QStringLiteral(
              "SELECT state,cursor_path_key,cursor_rowid,last_started_ms,last_completed_ms,"
              "checked_count FROM cache_validation_sweeps WHERE scope_path_key=?")))
        {
          q.bindValue(0, scopeKey);
          if (q.exec() && q.next())
          {
            row.state = q.value(0).toInt();
            row.cursorPathKey = q.value(1).toByteArray();
            row.cursorRowId = q.value(2).toLongLong();
            row.lastStartedMs = q.value(3).toLongLong();
            row.lastCompletedMs = q.value(4).toLongLong();
            row.checkedCount = q.value(5).toLongLong();
          }
        }
        db.close();
      }
      QSqlDatabase::removeDatabase(applyConn);
      return row;
    };

    const auto makeAutoRequest = [&](const QString& scope, const int maxRows) {
      auto req = makeRequest(path);
      req.operation = dedup::DatabaseQueryHelperOperation::VerifyCachePage;
      req.group = {};
      req.cacheScope = QDir(scope).absolutePath();
      req.cacheScopePathKey =
        dedup::binaryPathKeyForDatabase(QStringView(req.cacheScope)).value_or(QByteArray{});
      req.cacheVerificationMode = dedup::DatabaseQueryHelperCacheVerificationMode::AutomaticSlice;
      req.preserveUncertainRows = true;
      req.cacheMaxRows = maxRows;
      req.cacheMaxElapsedMs = 1500;
      req.excludedScopes.clear();
      return req;
    };

    dedup::DatabaseQueryHelperClient client;

    // 1. Three rows finish in one slice. The batched SQL fetch still streams 1 seed frame + 3
    //   per-row Data frames and marks the sweep Complete (state=2) right away.
    const auto smallReq = makeAutoRequest(smallScope, 512);
    QVERIFY(!smallReq.cacheScopePathKey.isEmpty());
    const auto smallResult = client.run(smallReq);
    QVERIFY2(smallResult.success, qPrintable(smallResult.errorMessage));
    QVERIFY(!smallResult.cacheCleanup.moreRemaining);
    QCOMPARE(smallResult.cacheCleanup.checkedPaths, 3);
    QCOMPARE(smallResult.cacheCleanupChunks.size(), 4);
    QCOMPARE(smallResult.cacheCleanupChunks.at(0).checkedPaths, 0);
    for (int i = 1; i <= 3; ++i)
      QCOMPARE(smallResult.cacheCleanupChunks.at(i).checkedPaths, 1);
    QCOMPARE(smallResult.cacheCleanup.sweepProgress.size(), 1);
    QVERIFY(smallResult.cacheCleanup.sweepProgress.constFirst().completed);
    QVERIFY(!smallResult.cacheCleanup.sweepProgress.constFirst().moreRemaining);
    QCOMPARE(smallResult.cacheCleanup.sweepProgress.constFirst().checkedPaths, qint64{3});
    const SweepRow smallRow = applyAndReadSweep(smallResult.cacheCleanup, smallReq.cacheScopePathKey);
    QCOMPARE(smallRow.state, 2);
    QVERIFY(smallRow.cursorPathKey.isEmpty());
    QCOMPARE(smallRow.cursorRowId, qint64{0});
    QVERIFY(smallRow.lastStartedMs > 0);
    QVERIFY(smallRow.lastCompletedMs > 0);
    QCOMPARE(smallRow.checkedCount, qint64{3});

    // 2. The exact cap (3 files with cap=3) leaves state=Running with a cursor. The follow-up empty
    //   probe loads that cursor and emits the zero-delta completion marker, which sets
    //   state=Complete and clears the cursor.
    const auto capReq = makeAutoRequest(smallScope, 3);
    const auto capSlice1 = client.run(capReq);
    QVERIFY2(capSlice1.success, qPrintable(capSlice1.errorMessage));
    QVERIFY(capSlice1.cacheCleanup.moreRemaining);
    QCOMPARE(capSlice1.cacheCleanup.checkedPaths, 3);
    QCOMPARE(capSlice1.cacheCleanup.sweepProgress.size(), 1);
    QVERIFY(!capSlice1.cacheCleanup.sweepProgress.constFirst().completed);
    const SweepRow capRow1 = applyAndReadSweep(capSlice1.cacheCleanup, capReq.cacheScopePathKey);
    QCOMPARE(capRow1.state, 1);
    QVERIFY(!capRow1.cursorPathKey.isEmpty());
    QVERIFY(capRow1.cursorRowId > 0);
    QCOMPARE(capRow1.checkedCount, qint64{6});

    const auto capSlice2 = client.run(smallReq);
    QVERIFY2(capSlice2.success, qPrintable(capSlice2.errorMessage));
    QVERIFY(!capSlice2.cacheCleanup.moreRemaining);
    QCOMPARE(capSlice2.cacheCleanup.checkedPaths, 0);
    QCOMPARE(capSlice2.cacheCleanup.sweepProgress.size(), 1);
    QVERIFY(capSlice2.cacheCleanup.sweepProgress.constFirst().completed);
    QVERIFY(!capSlice2.cacheCleanup.sweepProgress.constFirst().moreRemaining);
    const SweepRow capRow2 = applyAndReadSweep(capSlice2.cacheCleanup, smallReq.cacheScopePathKey);
    QCOMPARE(capRow2.state, 2);
    QVERIFY(capRow2.cursorPathKey.isEmpty());
    QCOMPARE(capRow2.cursorRowId, qint64{0});
    QVERIFY(capRow2.lastCompletedMs > 0);
    QCOMPARE(capRow2.checkedCount, qint64{6});

    // 3. An empty scope (0 indexed rows) goes straight to Complete with checked_count=0 and an
    //   empty cursor.
    const auto emptyReq = makeAutoRequest(emptyScope, 512);
    QVERIFY(!emptyReq.cacheScopePathKey.isEmpty());
    const auto emptyResult = client.run(emptyReq);
    QVERIFY2(emptyResult.success, qPrintable(emptyResult.errorMessage));
    QVERIFY(!emptyResult.cacheCleanup.moreRemaining);
    QCOMPARE(emptyResult.cacheCleanup.checkedPaths, 0);
    QCOMPARE(emptyResult.cacheCleanup.sweepProgress.size(), 1);
    QVERIFY(emptyResult.cacheCleanup.sweepProgress.constFirst().completed);
    const SweepRow emptyRow = applyAndReadSweep(emptyResult.cacheCleanup, emptyReq.cacheScopePathKey);
    QCOMPARE(emptyRow.state, 2);
    QVERIFY(emptyRow.cursorPathKey.isEmpty());
    QCOMPARE(emptyRow.cursorRowId, qint64{0});
    QVERIFY(emptyRow.lastCompletedMs > 0);
    QCOMPARE(emptyRow.checkedCount, qint64{0});

    // 4. AutomaticSlice > 64 rows (70 rows under the 512 cap) finishes in one batched SQL fetch but
    //   still streams 70 per-row Data frames. The protocol accepts 512 and rejects 513 for
    //   AutomaticSlice.
    auto overCapReq = makeAutoRequest(batchScope, 513);
    QVERIFY(!dedup::encodeDatabaseQueryHelperRequest(overCapReq).has_value());
    const auto batchReq = makeAutoRequest(batchScope, 512);
    QVERIFY(dedup::encodeDatabaseQueryHelperRequest(batchReq).has_value());
    QVERIFY(!batchReq.cacheScopePathKey.isEmpty());
    const auto batchResult = client.run(batchReq);
    QVERIFY2(batchResult.success, qPrintable(batchResult.errorMessage));
    QVERIFY(!batchResult.cacheCleanup.moreRemaining);
    QCOMPARE(batchResult.cacheCleanup.checkedPaths, 70);
    QCOMPARE(batchResult.cacheCleanup.verifiedPathKeys.size(), 70);
    QCOMPARE(batchResult.cacheCleanupChunks.size(), 71);
    QCOMPARE(batchResult.cacheCleanupChunks.at(0).checkedPaths, 0);
    for (int i = 1; i <= 70; ++i)
      QCOMPARE(batchResult.cacheCleanupChunks.at(i).checkedPaths, 1);
    QCOMPARE(batchResult.cacheCleanup.sweepProgress.size(), 1);
    QVERIFY(batchResult.cacheCleanup.sweepProgress.constFirst().completed);
    const SweepRow batchRow = applyAndReadSweep(batchResult.cacheCleanup, batchReq.cacheScopePathKey);
    QCOMPARE(batchRow.state, 2);
    QVERIFY(batchRow.cursorPathKey.isEmpty());
    QCOMPARE(batchRow.cursorRowId, qint64{0});
    QVERIFY(batchRow.lastCompletedMs > 0);
    QCOMPARE(batchRow.checkedCount, qint64{70});
  }

  void unifiedSummaryReusesSingleCacheAcrossMediaModesAndReportsExactOverviewMetrics()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("unified-overview.sqlite"));
    QString error;
    QVERIFY2(createBulkFilesFixture(path, 2, &error), qPrintable(error));
    QVERIFY2(addResultsRevisionObjects(path, &error), qPrintable(error));
    // Replace bulk fixture rows with controlled photos (12-copy group + 2-copy group) and video (3-copy group).
    {
      const QString connName =
        QStringLiteral("unified_seed_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
      const auto rmConn = qScopeGuard([&]() { QSqlDatabase::removeDatabase(connName); });
      QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connName);
      db.setDatabaseName(path);
      QVERIFY(db.open());
      const auto closeDb = qScopeGuard([&]() { db.close(); });
      QSqlQuery clear(db);
      QVERIFY2(clear.exec(QStringLiteral("DELETE FROM files")), qPrintable(clear.lastError().text()));

      QSqlQuery ins(db);
      QVERIFY(ins.prepare(QStringLiteral(
        "INSERT INTO files(file_id,dir_id,leaf_name,hash,size_bytes,media_type,width,height,"
        "created_ms,modified_ms,accessed_ms,discovery_session_id,last_seen_run) "
        "VALUES(?,?,?,?,?,?,?,?,1000,2000,0,0,1)")));
      qint64 nextFileId = 1;
      const auto insertGroup = [&](const char hexChar, const qint64 sizeBytes,
                                   const dedup::MediaType mediaType, const int copies,
                                   const QString& prefix) {
        const QByteArray digest = QByteArray::fromHex(QByteArray(64, hexChar));
        for (int i = 0; i < copies; ++i)
        {
          qint64 dirId = 0;
          QString leaf;
          const QString fullPath =
            QStringLiteral("C:/fixture/%1_%2.%3")
              .arg(prefix)
              .arg(i, 2, 10, QLatin1Char('0'))
              .arg(mediaType == dedup::MediaType::Photo ? QStringLiteral("jpg") : QStringLiteral("mp4"));
          QVERIFY2(dedup::ensureFileDirectoryForPath(db, fullPath, &dirId, &leaf, &error),
                   qPrintable(error));
          ins.bindValue(0, nextFileId++);
          ins.bindValue(1, dirId);
          ins.bindValue(2, leaf);
          ins.bindValue(3, digest);
          ins.bindValue(4, sizeBytes);
          ins.bindValue(5, static_cast<int>(mediaType));
          ins.bindValue(6, 1920);
          ins.bindValue(7, 1080);
          QVERIFY2(ins.exec(), qPrintable(ins.lastError().text()));
        }
      };
      // 12-copy photo group: size=1000 -> reclaimable = 11 * 1000 = 11000 (high copy >= 10)
      insertGroup('a', 1000, dedup::MediaType::Photo, 12, QStringLiteral("burst"));
      // 2-copy photo group: size=2500 -> reclaimable = 1 * 2500 = 2500
      insertGroup('b', 2500, dedup::MediaType::Photo, 2, QStringLiteral("portrait"));
      // 3-copy video group: size=4000 -> reclaimable = 2 * 4000 = 8000
      insertGroup('c', 4000, dedup::MediaType::Video, 3, QStringLiteral("clip"));
    }

    // View tag must ignore MediaMode.
    const QStringList scopes{QStringLiteral("C:/fixture")};
    const QString tagBoth = DuplicateQueryService::groupsSummaryViewTag(dedup::MediaMode::Both, scopes, {});
    const QString tagPhotos = DuplicateQueryService::groupsSummaryViewTag(dedup::MediaMode::Photos, scopes, {});
    const QString tagVideos = DuplicateQueryService::groupsSummaryViewTag(dedup::MediaMode::Videos, scopes, {});
    QCOMPARE(tagPhotos, tagBoth);
    QCOMPARE(tagVideos, tagBoth);

    auto request = makeSummaryRequest(path);
    request.groupSort = 6;  // Reclaimable descending
    const auto removeSummary = qScopeGuard([&]() {
      DuplicateQueryService::removeGroupsSummary(request.groupsSummaryPath);
    });
    dedup::DatabaseQueryHelperClient client;

    // 1. Initial load in Both builds unified v2 summary and returns exact overviewMetrics.
    const auto bothBuilt = client.run(request);
    QVERIFY2(bothBuilt.success, qPrintable(bothBuilt.errorMessage));
    QVERIFY(!bothBuilt.groupsSummaryCacheHit);
    QCOMPARE(bothBuilt.totalGroupCount, qint64{3});
    QCOMPARE(bothBuilt.matchingGroupCount, qint64{3});
    QCOMPARE(bothBuilt.groups.size(), 3);
    QVERIFY(bothBuilt.overviewMetrics.valid);
    QCOMPARE(bothBuilt.overviewMetrics.totalGroupCount, qint64{3});
    QCOMPARE(bothBuilt.overviewMetrics.totalReclaimableBytes, qint64{21500});
    QCOMPARE(bothBuilt.overviewMetrics.photoGroupCount, qint64{2});
    QCOMPARE(bothBuilt.overviewMetrics.photoReclaimableBytes, qint64{13500});
    QCOMPARE(bothBuilt.overviewMetrics.videoGroupCount, qint64{1});
    QCOMPARE(bothBuilt.overviewMetrics.videoReclaimableBytes, qint64{8000});
    QCOMPARE(bothBuilt.overviewMetrics.highCopyGroupCount, qint64{1});
    QCOMPARE(bothBuilt.overviewMetrics.highCopyReclaimableBytes, qint64{11000});
    QCOMPARE(
      fixtureValue(request.groupsSummaryPath, QStringLiteral("SELECT schema_version FROM summary_meta")).toInt(),
      2);

    // 2. Switch Both -> Photos -> Videos -> Both: every switch is a cache hit on the SAME summary file.
    for (const auto mode : {dedup::MediaMode::Photos, dedup::MediaMode::Videos, dedup::MediaMode::Both})
    {
      request.mediaMode = mode;
      const auto switched = client.run(request);
      QVERIFY2(switched.success, qPrintable(switched.errorMessage));
      QVERIFY2(switched.groupsSummaryCacheHit, qPrintable(switched.groupsLoadPhaseTimings));
      QVERIFY2(!switched.groupsLoadPhaseTimings.contains(QStringLiteral("step1=")),
               qPrintable(switched.groupsLoadPhaseTimings));
      QCOMPARE(switched.manifestPath, request.groupsSummaryPath);
      QVERIFY(switched.overviewMetrics.valid);
      QCOMPARE(switched.overviewMetrics, bothBuilt.overviewMetrics);
      auto direct = request;
      direct.groupsSummaryPath.clear();
      const QString mismatch = pageMismatch(switched, client.run(direct));
      QVERIFY2(mismatch.isEmpty(), qPrintable(mismatch));
    }

    // 3. Lazy (media_type, <sort>) index was created on Photos/Videos query without TEMP B-TREE.
    QCOMPARE(
      fixtureValue(request.groupsSummaryPath,
                   QStringLiteral("SELECT 1 FROM sqlite_schema WHERE type='index' AND name='groups_media_sort_6'"))
        .toInt(),
      1);
    {
      const QString planConn =
        QStringLiteral("unified_plan_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
      const auto rmPlan = qScopeGuard([&]() { QSqlDatabase::removeDatabase(planConn); });
      QSqlDatabase planDb = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), planConn);
      planDb.setDatabaseName(request.groupsSummaryPath);
      planDb.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
      QVERIFY(planDb.open());
      const auto closePlan = qScopeGuard([&]() { planDb.close(); });
      QSqlQuery plan(planDb);
      QVERIFY(plan.prepare(QStringLiteral(
        "EXPLAIN QUERY PLAN SELECT hash,size_bytes,media_type,width,height,copies,"
        "total_size,oldest_touch,newest_touch,sample_path,contains_partial FROM groups "
        "WHERE media_type = ? ORDER BY (total_size - size_bytes) DESC, copies DESC, hash ASC, "
        "size_bytes ASC, media_type ASC, width ASC, height ASC LIMIT ? OFFSET ?")));
      plan.addBindValue(1);
      plan.addBindValue(20);
      plan.addBindValue(0);
      QVERIFY2(plan.exec(), qPrintable(plan.lastError().text()));
      QStringList lines;
      while (plan.next())
        lines << plan.value(3).toString();
      const QString planText = lines.join(QLatin1Char('\n'));
      QVERIFY2(planText.contains(QStringLiteral("groups_media_sort_6"))
                 && !planText.contains(QStringLiteral("TEMP B-TREE")),
               qPrintable(planText));
    }
  }

  void incrementalSummaryPatchRefreshesOverviewMetrics()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("patch-overview.sqlite"));
    QString error;
    QVERIFY2(createBulkFilesFixture(path, 2, &error), qPrintable(error));
    QVERIFY2(addResultsRevisionObjects(path, &error), qPrintable(error));
    QString photo10Key;
    QString photo2Key;
    QString video3Key;
    {
      const QString connName =
        QStringLiteral("patch_ov_seed_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
      const auto rmConn = qScopeGuard([&]() { QSqlDatabase::removeDatabase(connName); });
      QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connName);
      db.setDatabaseName(path);
      QVERIFY(db.open());
      const auto closeDb = qScopeGuard([&]() { db.close(); });
      QSqlQuery clear(db);
      QVERIFY2(clear.exec(QStringLiteral("DELETE FROM files")), qPrintable(clear.lastError().text()));
      QSqlQuery ins(db);
      QVERIFY(ins.prepare(QStringLiteral(
        "INSERT INTO files(file_id,dir_id,leaf_name,hash,size_bytes,media_type,width,height,"
        "created_ms,modified_ms,accessed_ms,discovery_session_id,last_seen_run) "
        "VALUES(?,?,?,?,?,?,?,?,1000,2000,0,0,1)")));
      qint64 nextFileId = 1;
      const auto insertGroup = [&](const char hexChar, const qint64 sizeBytes,
                                   const dedup::MediaType mediaType, const int copies,
                                   const QString& prefix, QString* outKey) {
        const QString hex = QString(64, QLatin1Char(hexChar));
        const QByteArray digest = QByteArray::fromHex(hex.toLatin1());
        for (int i = 0; i < copies; ++i)
        {
          qint64 dirId = 0;
          QString leaf;
          const QString fullPath =
            QStringLiteral("C:/fixture/%1_%2.%3")
              .arg(prefix)
              .arg(i, 2, 10, QLatin1Char('0'))
              .arg(mediaType == dedup::MediaType::Photo ? QStringLiteral("jpg") : QStringLiteral("mp4"));
          QVERIFY2(dedup::ensureFileDirectoryForPath(db, fullPath, &dirId, &leaf, &error),
                   qPrintable(error));
          ins.bindValue(0, nextFileId++);
          ins.bindValue(1, dirId);
          ins.bindValue(2, leaf);
          ins.bindValue(3, digest);
          ins.bindValue(4, sizeBytes);
          ins.bindValue(5, static_cast<int>(mediaType));
          ins.bindValue(6, 1280);
          ins.bindValue(7, 720);
          QVERIFY2(ins.exec(), qPrintable(ins.lastError().text()));
        }
        *outKey = dedup::buildGroupKey(hex, sizeBytes, mediaType, 1280, 720);
      };
      // file_id 1..10: 10-copy photo (size 500 -> reclaim 4500, high-copy)
      insertGroup('a', 500, dedup::MediaType::Photo, 10, QStringLiteral("p10"), &photo10Key);
      // file_id 11..12: 2-copy photo (size 700 -> reclaim 700)
      insertGroup('b', 700, dedup::MediaType::Photo, 2, QStringLiteral("p2"), &photo2Key);
      // file_id 13..15: 3-copy video (size 1200 -> reclaim 2400)
      insertGroup('c', 1200, dedup::MediaType::Video, 3, QStringLiteral("v3"), &video3Key);
    }

    auto request = makeSummaryRequest(path);
    const auto removeSummary = qScopeGuard([&]() {
      DuplicateQueryService::removeGroupsSummary(request.groupsSummaryPath);
    });
    dedup::DatabaseQueryHelperClient client;
    const auto built = client.run(request);
    QVERIFY2(built.success, qPrintable(built.errorMessage));
    QVERIFY(built.overviewMetrics.valid);
    QCOMPARE(built.overviewMetrics.totalGroupCount, qint64{3});
    QCOMPARE(built.overviewMetrics.totalReclaimableBytes, qint64{7600});
    QCOMPARE(built.overviewMetrics.photoGroupCount, qint64{2});
    QCOMPARE(built.overviewMetrics.photoReclaimableBytes, qint64{5200});
    QCOMPARE(built.overviewMetrics.videoGroupCount, qint64{1});
    QCOMPARE(built.overviewMetrics.videoReclaimableBytes, qint64{2400});
    QCOMPARE(built.overviewMetrics.highCopyGroupCount, qint64{1});
    QCOMPARE(built.overviewMetrics.highCopyReclaimableBytes, qint64{4500});

    // Delete 1 copy from p10 (drops to 9 -> no longer high-copy, reclaimable drops 4500->4000),
    // 1 copy from p2 (drops to 1 -> removed as duplicate group, reclaimable drops 700->0),
    // 1 copy from v3 (drops to 2 -> reclaimable drops 2400->1200).
    error = execFixtureSql(
      path,
      loggedPruneSql(QStringLiteral("DELETE FROM files WHERE file_id IN (10, 12, 15)"),
                     {photo10Key, photo2Key, video3Key}));
    QVERIFY2(error.isEmpty(), qPrintable(error));

    request.groupsSummaryPatchBaseRevision = 1;
    request.groupsSummaryRevision = 2;
    request.groupsSummaryPatchGroupKeys = {photo10Key, photo2Key, video3Key};
    const auto patched = client.run(request);
    QVERIFY2(patched.success, qPrintable(patched.errorMessage));
    QVERIFY(patched.groupsSummaryCacheHit);
    QVERIFY2(patched.groupsLoadPhaseTimings.contains(QStringLiteral("patch="))
               && !patched.groupsLoadPhaseTimings.contains(QStringLiteral("step1=")),
             qPrintable(patched.groupsLoadPhaseTimings));
    QVERIFY(patched.overviewMetrics.valid);
    QCOMPARE(patched.overviewMetrics.totalGroupCount, qint64{2});
    QCOMPARE(patched.overviewMetrics.totalReclaimableBytes, qint64{5200});
    QCOMPARE(patched.overviewMetrics.photoGroupCount, qint64{1});
    QCOMPARE(patched.overviewMetrics.photoReclaimableBytes, qint64{4000});
    QCOMPARE(patched.overviewMetrics.videoGroupCount, qint64{1});
    QCOMPARE(patched.overviewMetrics.videoReclaimableBytes, qint64{1200});
    QCOMPARE(patched.overviewMetrics.highCopyGroupCount, qint64{0});
    QCOMPARE(patched.overviewMetrics.highCopyReclaimableBytes, qint64{0});
  }

  void samplePathSearchEscapesSqlLikeWildcardsLiterally()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("search-escape.sqlite"));
    QString error;
    QVERIFY2(createBulkFilesFixture(path, 2, &error), qPrintable(error));
    {
      const QString connName =
        QStringLiteral("search_seed_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
      const auto rmConn = qScopeGuard([&]() { QSqlDatabase::removeDatabase(connName); });
      QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connName);
      db.setDatabaseName(path);
      QVERIFY(db.open());
      const auto closeDb = qScopeGuard([&]() { db.close(); });
      QSqlQuery clear(db);
      QVERIFY2(clear.exec(QStringLiteral("DELETE FROM files")), qPrintable(clear.lastError().text()));
      QSqlQuery ins(db);
      QVERIFY(ins.prepare(QStringLiteral(
        "INSERT INTO files(file_id,dir_id,leaf_name,hash,size_bytes,media_type,width,height,"
        "created_ms,modified_ms,accessed_ms,discovery_session_id,last_seen_run) "
        "VALUES(?,?,?,?,500,1,800,600,1000,2000,0,0,1)")));
      qint64 nextFileId = 1;
      const auto insertPair = [&](const char hexChar, const QString& pathA, const QString& pathB) {
        const QByteArray digest = QByteArray::fromHex(QByteArray(64, hexChar));
        for (const QString& fullPath : {pathA, pathB})
        {
          qint64 dirId = 0;
          QString leaf;
          QVERIFY2(dedup::ensureFileDirectoryForPath(db, fullPath, &dirId, &leaf, &error),
                   qPrintable(error));
          ins.bindValue(0, nextFileId++);
          ins.bindValue(1, dirId);
          ins.bindValue(2, leaf);
          ins.bindValue(3, digest);
          QVERIFY2(ins.exec(), qPrintable(ins.lastError().text()));
        }
      };
      insertPair('a', QStringLiteral("C:/fixture/IMG_100%_final.jpg"),
                 QStringLiteral("C:/fixture/z_copy_a.jpg"));
      insertPair('b', QStringLiteral("C:/fixture/IMG_1000_final.jpg"),
                 QStringLiteral("C:/fixture/z_copy_b.jpg"));
      // Distractor containing "Xfinal" (no underscore) to prove '_' is not a LIKE wildcard.
      insertPair('c', QStringLiteral("C:/fixture/IMG_Xfinal.jpg"),
                 QStringLiteral("C:/fixture/z_copy_c.jpg"));
      insertPair('d', QStringLiteral("C:/fixture/sub/folder_a.jpg"),
                 QStringLiteral("C:/fixture/sub/z_copy_d.jpg"));
    }

    auto request = makeSummaryRequest(path);
    const auto removeSummary = qScopeGuard([&]() {
      DuplicateQueryService::removeGroupsSummary(request.groupsSummaryPath);
    });
    dedup::DatabaseQueryHelperClient client;

    // Build unfiltered summary first.
    const auto unfiltered = client.run(request);
    QVERIFY2(unfiltered.success, qPrintable(unfiltered.errorMessage));
    QCOMPARE(unfiltered.groups.size(), 4);
    QCOMPARE(unfiltered.matchingGroupCount, qint64{4});

    // Search "100%" must match ONLY IMG_100%_final.jpg, not IMG_1000_final.jpg.
    request.searchQuery = QStringLiteral("100%");
    const auto percentMatch = client.run(request);
    QVERIFY2(percentMatch.success, qPrintable(percentMatch.errorMessage));
    QVERIFY(percentMatch.groupsSummaryCacheHit);
    QCOMPARE(percentMatch.matchingGroupCount, qint64{1});
    QCOMPARE(percentMatch.groups.size(), 1);
    QVERIFY2(percentMatch.groups.constFirst().samplePath.contains(QStringLiteral("IMG_100%_final.jpg")),
             qPrintable(percentMatch.groups.constFirst().samplePath));
    auto directPercent = request;
    directPercent.groupsSummaryPath.clear();
    QVERIFY2(pageMismatch(percentMatch, client.run(directPercent)).isEmpty(),
             qPrintable(pageMismatch(percentMatch, client.run(directPercent))));

    // Case-insensitive match with '%' literal: "img_100%" matches ONLY IMG_100%_final.jpg.
    request.searchQuery = QStringLiteral("img_100%");
    const auto lowerPercentMatch = client.run(request);
    QVERIFY2(lowerPercentMatch.success, qPrintable(lowerPercentMatch.errorMessage));
    QVERIFY(lowerPercentMatch.groupsSummaryCacheHit);
    QCOMPARE(lowerPercentMatch.matchingGroupCount, qint64{1});
    QCOMPARE(lowerPercentMatch.groups.size(), 1);
    QVERIFY2(lowerPercentMatch.groups.constFirst().samplePath.contains(QStringLiteral("IMG_100%_final.jpg")),
             qPrintable(lowerPercentMatch.groups.constFirst().samplePath));
    auto directLowerPercent = request;
    directLowerPercent.groupsSummaryPath.clear();
    QVERIFY2(pageMismatch(lowerPercentMatch, client.run(directLowerPercent)).isEmpty(),
             qPrintable(pageMismatch(lowerPercentMatch, client.run(directLowerPercent))));

    // Search "_final" must match ONLY the two "_final" files and NOT IMG_Xfinal.jpg or sub/folder_a.jpg.
    request.searchQuery = QStringLiteral("_final");
    const auto underscoreMatch = client.run(request);
    QVERIFY2(underscoreMatch.success, qPrintable(underscoreMatch.errorMessage));
    QVERIFY(underscoreMatch.groupsSummaryCacheHit);
    QCOMPARE(underscoreMatch.matchingGroupCount, qint64{2});
    QCOMPARE(underscoreMatch.groups.size(), 2);
    for (const auto& group : underscoreMatch.groups)
      QVERIFY2(group.samplePath.contains(QStringLiteral("_final")), qPrintable(group.samplePath));
    auto directUnderscore = request;
    directUnderscore.groupsSummaryPath.clear();
    QVERIFY2(pageMismatch(underscoreMatch, client.run(directUnderscore)).isEmpty(),
             qPrintable(pageMismatch(underscoreMatch, client.run(directUnderscore))));

    // Case-insensitive match "FINAL" matches all 3 *final* groups (including IMG_Xfinal.jpg).
    request.searchQuery = QStringLiteral("FINAL");
    const auto upperFinalMatch = client.run(request);
    QVERIFY2(upperFinalMatch.success, qPrintable(upperFinalMatch.errorMessage));
    QVERIFY(upperFinalMatch.groupsSummaryCacheHit);
    QCOMPARE(upperFinalMatch.matchingGroupCount, qint64{3});
    QCOMPARE(upperFinalMatch.groups.size(), 3);
    auto directUpperFinal = request;
    directUpperFinal.groupsSummaryPath.clear();
    QVERIFY2(pageMismatch(upperFinalMatch, client.run(directUpperFinal)).isEmpty(),
             qPrintable(pageMismatch(upperFinalMatch, client.run(directUpperFinal))));

    // Backslash queries ("\" and "100\%") must succeed without a SQLite ESCAPE syntax error and
    // match literally: 0 matches against canonical '/' paths, and '\' never acts as a wildcard
    // escape.
    for (const QString& backslashQuery : {QStringLiteral("\\"), QStringLiteral("100\\%")})
    {
      request.searchQuery = backslashQuery;
      const auto backslashResult = client.run(request);
      QVERIFY2(backslashResult.success, qPrintable(backslashResult.errorMessage));
      QVERIFY(backslashResult.groupsSummaryCacheHit);
      QCOMPARE(backslashResult.matchingGroupCount, qint64{0});
      QCOMPARE(backslashResult.groups.size(), 0);
      auto directBackslash = request;
      directBackslash.groupsSummaryPath.clear();
      QVERIFY2(pageMismatch(backslashResult, client.run(directBackslash)).isEmpty(),
               qPrintable(pageMismatch(backslashResult, client.run(directBackslash))));
    }

    // Also verify literal backslash matching directly on a summary row containing '\' in sample_path.
    {
      const QString bsConn =
        QStringLiteral("bs_direct_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
      const auto rmBs = qScopeGuard([&]() { QSqlDatabase::removeDatabase(bsConn); });
      QSqlDatabase bsDb = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), bsConn);
      bsDb.setDatabaseName(QStringLiteral(":memory:"));
      QVERIFY(bsDb.open());
      const auto closeBs = qScopeGuard([&]() { bsDb.close(); });
      QSqlQuery q(bsDb);
      QVERIFY(q.exec(QStringLiteral(
        "CREATE TABLE groups("
        "hash BLOB,size_bytes INTEGER,media_type INTEGER,width INTEGER,height INTEGER,"
        "copies INTEGER,total_size INTEGER,oldest_touch INTEGER,newest_touch INTEGER,"
        "sample_path TEXT,contains_partial INTEGER,"
        "PRIMARY KEY(hash,size_bytes,media_type,width,height)) WITHOUT ROWID")));
      QVERIFY(q.exec(QStringLiteral(
        "CREATE TABLE summary_meta(cache_key TEXT,total_count INTEGER,view_key TEXT,db_revision INTEGER,"
        "schema_version INTEGER,total_group_count INTEGER,total_reclaimable_bytes INTEGER,"
        "photo_group_count INTEGER,photo_reclaimable_bytes INTEGER,"
        "video_group_count INTEGER,video_reclaimable_bytes INTEGER,"
        "high_copy_group_count INTEGER,high_copy_reclaimable_bytes INTEGER)")));
      QVERIFY(q.exec(QStringLiteral(
        "INSERT INTO summary_meta VALUES('k',2,'v',1,2,2,1000,2,1000,0,0,0,0)")));
      QVERIFY(q.prepare(QStringLiteral(
        "INSERT INTO groups VALUES(?,500,1,100,100,2,1000,1,2,?,0)")));
      q.bindValue(0, QByteArray::fromHex(QByteArray(64, '1')));
      q.bindValue(1, QStringLiteral("C:\\fixture\\sub\\100\\%_win.jpg"));
      QVERIFY(q.exec());
      q.bindValue(0, QByteArray::fromHex(QByteArray(64, '2')));
      q.bindValue(1, QStringLiteral("C:/fixture/sub/100%_posix.jpg"));
      QVERIFY(q.exec());

      qint64 matching = 0;
      QString queryError;
      const auto bsMatches = DatabaseManager::loadDuplicateGroupsSummaryFromDatabase(
        bsDb, 50, 0, 0, &queryError, nullptr, 2, &matching,
        dedup::MediaMode::Both, QStringLiteral("100\\%"));
      QVERIFY2(queryError.isEmpty(), qPrintable(queryError));
      QCOMPARE(matching, qint64{1});
      QCOMPARE(bsMatches.size(), 1);
      QCOMPARE(bsMatches.constFirst().samplePath, QStringLiteral("C:\\fixture\\sub\\100\\%_win.jpg"));
    }

    // Empty query restores full unfiltered page.
    request.searchQuery.clear();
    const auto restored = client.run(request);
    QVERIFY2(restored.success, qPrintable(restored.errorMessage));
    QVERIFY(restored.groupsSummaryCacheHit);
    QCOMPARE(restored.matchingGroupCount, qint64{4});
    QCOMPARE(restored.groups.size(), 4);
  }

  void legacySummaryMetaWithoutOverviewColumnsRebuildsCleanly()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("legacy-v1-meta.sqlite"));
    QString error;
    QVERIFY2(createBulkFilesFixture(path, 4, &error), qPrintable(error));
    QVERIFY2(addResultsRevisionObjects(path, &error), qPrintable(error));

    auto request = makeSummaryRequest(path);
    const auto removeSummary = qScopeGuard([&]() {
      DuplicateQueryService::removeGroupsSummary(request.groupsSummaryPath);
    });

    // A legacy v1 group_summary SQLite file without schema_version and the Overview columns.
    {
      const QString connName =
        QStringLiteral("legacy_v1_create_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
      const auto rmConn = qScopeGuard([&]() { QSqlDatabase::removeDatabase(connName); });
      QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connName);
      db.setDatabaseName(request.groupsSummaryPath);
      QVERIFY(db.open());
      const auto closeDb = qScopeGuard([&]() { db.close(); });
      QSqlQuery q(db);
      QVERIFY2(q.exec(QStringLiteral(
                 "CREATE TABLE groups("
                 "hash BLOB,size_bytes INTEGER,media_type INTEGER,width INTEGER,height INTEGER,"
                 "copies INTEGER,total_size INTEGER,oldest_touch INTEGER,newest_touch INTEGER,"
                 "sample_path TEXT,contains_partial INTEGER,"
                 "PRIMARY KEY(hash,size_bytes,media_type,width,height)) WITHOUT ROWID")),
               qPrintable(q.lastError().text()));
      QVERIFY2(q.exec(QStringLiteral(
                 "CREATE TABLE summary_meta(cache_key TEXT NOT NULL,total_count INTEGER NOT NULL,"
                 "view_key TEXT NOT NULL,db_revision INTEGER)")),
               qPrintable(q.lastError().text()));
      QVERIFY2(q.exec(QStringLiteral(
                 "INSERT INTO summary_meta(cache_key,total_count,view_key,db_revision) "
                 "VALUES('stale-v1-key',1,'legacy-view',1)")),
               qPrintable(q.lastError().text()));
    }

    dedup::DatabaseQueryHelperClient client;
    const auto rebuilt = client.run(request);
    QVERIFY2(rebuilt.success, qPrintable(rebuilt.errorMessage));
    QVERIFY(rebuilt.errorMessage.isEmpty());
    QVERIFY(!rebuilt.groupsSummaryCacheHit);
    QVERIFY2(rebuilt.groupsLoadPhaseTimings.contains(QStringLiteral("step1=")),
             qPrintable(rebuilt.groupsLoadPhaseTimings));
    QVERIFY(rebuilt.overviewMetrics.valid);
    QCOMPARE(rebuilt.overviewMetrics.totalGroupCount, qint64{1});
    QCOMPARE(rebuilt.overviewMetrics.photoGroupCount, qint64{1});
    // createBulkFilesFixture(path, 4) seeds 4 copies of size_bytes = 42 -> reclaimable = 3 * 42 = 126.
    QCOMPARE(rebuilt.overviewMetrics.totalReclaimableBytes, qint64{126});
    QCOMPARE(
      fixtureValue(request.groupsSummaryPath, QStringLiteral("SELECT schema_version FROM summary_meta")).toInt(),
      2);
  }

  void corruptedOverviewMetricsExceedingTotalRebuildsCleanly()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("corrupt-overview-bounds.sqlite"));
    QString error;
    QVERIFY2(createBulkFilesFixture(path, 4, &error), qPrintable(error));
    QVERIFY2(addResultsRevisionObjects(path, &error), qPrintable(error));

    auto request = makeSummaryRequest(path);
    const auto removeSummary = qScopeGuard([&]() {
      DuplicateQueryService::removeGroupsSummary(request.groupsSummaryPath);
    });

    dedup::DatabaseQueryHelperClient client;
    const auto built = client.run(request);
    QVERIFY2(built.success, qPrintable(built.errorMessage));
    QVERIFY(built.overviewMetrics.valid);
    QCOMPARE(built.overviewMetrics.totalGroupCount, qint64{1});
    QCOMPARE(built.overviewMetrics.photoGroupCount, qint64{1});

    // Corrupt v2 summary_meta so photo_group_count exceeds total_group_count.
    {
      const QString connName =
        QStringLiteral("corrupt_bounds_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
      const auto rmConn = qScopeGuard([&]() { QSqlDatabase::removeDatabase(connName); });
      QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connName);
      db.setDatabaseName(request.groupsSummaryPath);
      QVERIFY(db.open());
      const auto closeDb = qScopeGuard([&]() { db.close(); });
      QSqlQuery q(db);
      QVERIFY2(
        q.exec(QStringLiteral("UPDATE summary_meta SET photo_group_count = total_group_count + 5")),
        qPrintable(q.lastError().text()));
    }

    const auto rebuilt = client.run(request);
    QVERIFY2(rebuilt.success, qPrintable(rebuilt.errorMessage));
    QVERIFY(rebuilt.errorMessage.isEmpty());
    QVERIFY(!rebuilt.groupsSummaryCacheHit);
    QVERIFY(rebuilt.overviewMetrics.valid);
    QCOMPARE(rebuilt.overviewMetrics.totalGroupCount, qint64{1});
    QCOMPARE(rebuilt.overviewMetrics.photoGroupCount, qint64{1});
    QCOMPARE(
      fixtureValue(request.groupsSummaryPath, QStringLiteral("SELECT photo_group_count FROM summary_meta"))
        .toLongLong(),
      qint64{1});
  }

  void cancelledSummaryReadDoesNotReportValidWithNonZeroTotals()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("cancelled-read-summary.sqlite"));
    QString error;
    QVERIFY2(createBulkFilesFixture(path, 4, &error), qPrintable(error));

    DuplicateQueryService::GroupsRequest request;
    request.databasePath = path;
    request.mediaMode = dedup::MediaMode::Both;
    request.scopes = {QStringLiteral("C:/fixture")};
    request.maxGroups = 50;
    request.includeTotalGroupCount = true;
    request.groupsSummaryPath = DuplicateQueryService::newGroupsSummaryPath();
    request.groupsSummaryRevision = 1;
    request.context.operationId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const auto removeSummary = qScopeGuard([&]() {
      DuplicateQueryService::removeGroupsSummary(request.groupsSummaryPath);
    });

    const auto built = DuplicateQueryService::loadGroups(request);
    QVERIFY2(!built.error.has_value(), built.error ? qPrintable(built.error->message) : "");
    QVERIFY(!built.cancelled);
    QCOMPARE(built.totalGroupCount, qint64{1});
    QCOMPARE(built.groups.size(), 1);
    QVERIFY(built.overviewMetrics.valid);

    auto token = std::make_shared<std::atomic_bool>(false);
    request.context.cancellationToken = token;
    request.context.operationId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    bool hookCalled = false;
    request.beforeSummaryReadForTesting = [&]() {
      hookCalled = true;
      token->store(true, std::memory_order_release);
    };

    const auto cancelled = DuplicateQueryService::loadGroups(request);
    QVERIFY(hookCalled);
    QVERIFY(cancelled.cancelled);
    QVERIFY(!cancelled.groupsSummaryCacheHit);
    QVERIFY(cancelled.groupsSummaryPath.isEmpty());
    QVERIFY(cancelled.groups.isEmpty());
    QCOMPARE(cancelled.totalGroupCount, qint64{0});
    QCOMPARE(cancelled.matchingGroupCount, qint64{0});
    QVERIFY(!cancelled.overviewMetrics.valid);
    QVERIFY(QFileInfo::exists(request.groupsSummaryPath));

    request.beforeSummaryReadForTesting = {};
    token->store(false, std::memory_order_release);
    request.context.operationId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const auto reread = DuplicateQueryService::loadGroups(request);
    QVERIFY2(!reread.error.has_value(), reread.error ? qPrintable(reread.error->message) : "");
    QVERIFY(!reread.cancelled);
    QVERIFY(reread.groupsSummaryCacheHit);
    QCOMPARE(reread.totalGroupCount, qint64{1});
    QCOMPARE(reread.groups.size(), 1);
  }

  void cancelledPostBuildSummaryReadPreservesCommittedSummary()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("cancelled-post-build.sqlite"));
    QString error;
    QVERIFY2(createBulkFilesFixture(path, 4, &error), qPrintable(error));

    DuplicateQueryService::GroupsRequest request;
    request.databasePath = path;
    request.mediaMode = dedup::MediaMode::Both;
    request.scopes = {QStringLiteral("C:/fixture")};
    request.maxGroups = 50;
    request.includeTotalGroupCount = true;
    request.groupsSummaryPath = DuplicateQueryService::newGroupsSummaryPath();
    request.groupsSummaryRevision = 1;
    request.context.operationId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    auto token = std::make_shared<std::atomic_bool>(false);
    request.context.cancellationToken = token;
    bool hookCalled = false;
    request.beforeSummaryReadForTesting = [&]() {
      hookCalled = true;
      token->store(true, std::memory_order_release);
    };
    const auto removeSummary = qScopeGuard([&]() {
      DuplicateQueryService::removeGroupsSummary(request.groupsSummaryPath);
    });

    QVERIFY(!QFileInfo::exists(request.groupsSummaryPath));
    const auto cancelled = DuplicateQueryService::loadGroups(request);
    QVERIFY(hookCalled);
    QVERIFY(cancelled.cancelled);
    QVERIFY(!cancelled.error.has_value());
    QVERIFY(cancelled.groups.isEmpty());
    QCOMPARE(cancelled.totalGroupCount, qint64{0});
    QCOMPARE(cancelled.matchingGroupCount, qint64{0});
    QVERIFY(!cancelled.overviewMetrics.valid);
    QVERIFY2(QFileInfo::exists(request.groupsSummaryPath),
             "A committed summary must not be deleted when only the post-build read is cancelled.");

    request.beforeSummaryReadForTesting = {};
    token->store(false, std::memory_order_release);
    request.context.operationId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const auto served = DuplicateQueryService::loadGroups(request);
    QVERIFY2(!served.error.has_value(), served.error ? qPrintable(served.error->message) : "");
    QVERIFY(!served.cancelled);
    QVERIFY(served.groupsSummaryCacheHit);
    QCOMPARE(served.totalGroupCount, qint64{1});
    QCOMPARE(served.groups.size(), 1);
  }

  void preHelperFailuresPreserveExistingSummary()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("pre-helper-preserve.sqlite"));
    QString error;
    QVERIFY2(createBulkFilesFixture(path, 4, &error), qPrintable(error));

    auto request = makeSummaryRequest(path);
    const auto removeSummary = qScopeGuard([&]() {
      DuplicateQueryService::removeGroupsSummary(request.groupsSummaryPath);
    });

    dedup::DatabaseQueryHelperClient client;
    const auto built = client.run(request);
    QVERIFY2(built.success, qPrintable(built.errorMessage));
    QVERIFY(QFileInfo::exists(request.groupsSummaryPath));

    // InvalidRequest before spawning helper must preserve the existing summary.
    {
      auto invalidRequest = request;
      invalidRequest.databasePath.clear();
      const auto failed = client.run(invalidRequest);
      QVERIFY(!failed.success);
      QCOMPARE(failed.errorCode, dedup::DatabaseQueryHelperClient::ErrorCode::InvalidRequest);
      QVERIFY(QFileInfo::exists(request.groupsSummaryPath));
    }

    // HelperMissing before spawning helper must preserve the existing summary.
    {
      dedup::DatabaseQueryHelperClient::Options options;
      options.helperPath = QDir(directory.path()).filePath(QStringLiteral("missing-helper.exe"));
      dedup::DatabaseQueryHelperClient missingClient(options);
      const auto failed = missingClient.run(request);
      QVERIFY(!failed.success);
      QCOMPARE(failed.errorCode, dedup::DatabaseQueryHelperClient::ErrorCode::HelperMissing);
      QVERIFY(QFileInfo::exists(request.groupsSummaryPath));
    }

    // ProcessLaunch failure must preserve the existing summary.
    {
      const QString fakeHelper = QDir(directory.path()).filePath(QStringLiteral("not-an-exe.txt"));
      QFile file(fakeHelper);
      QVERIFY(file.open(QIODevice::WriteOnly));
      QVERIFY(file.write("not executable") > 0);
      file.close();
      dedup::DatabaseQueryHelperClient::Options options;
      options.helperPath = fakeHelper;
      dedup::DatabaseQueryHelperClient launchFailClient(options);
      const auto failed = launchFailClient.run(request);
      QVERIFY(!failed.success);
      QCOMPARE(failed.errorCode, dedup::DatabaseQueryHelperClient::ErrorCode::ProcessLaunch);
      QVERIFY(QFileInfo::exists(request.groupsSummaryPath));
    }

    const auto reread = client.run(request);
    QVERIFY2(reread.success, qPrintable(reread.errorMessage));
    QVERIFY(reread.groupsSummaryCacheHit);
    QCOMPARE(reread.totalGroupCount, qint64{1});
  }

  void nonAsciiSamplePathSearchIsCaseInsensitiveAndEscapesMetacharacters()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("non-ascii-search.sqlite"));
    QString error;
    QVERIFY2(createBulkFilesFixture(path, 2, &error), qPrintable(error));
    {
      const QString connName =
        QStringLiteral("non_ascii_seed_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
      const auto rmConn = qScopeGuard([&]() { QSqlDatabase::removeDatabase(connName); });
      QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connName);
      db.setDatabaseName(path);
      QVERIFY(db.open());
      const auto closeDb = qScopeGuard([&]() { db.close(); });
      QSqlQuery clear(db);
      QVERIFY2(clear.exec(QStringLiteral("DELETE FROM files")), qPrintable(clear.lastError().text()));
      QSqlQuery ins(db);
      QVERIFY(ins.prepare(QStringLiteral(
        "INSERT INTO files(file_id,dir_id,leaf_name,hash,size_bytes,media_type,width,height,"
        "created_ms,modified_ms,accessed_ms,discovery_session_id,last_seen_run) "
        "VALUES(?,?,?,?,500,1,800,600,1000,2000,0,0,1)")));
      qint64 nextFileId = 1;
      const auto insertPair = [&](const char hexChar, const QString& pathA, const QString& pathB) {
        const QByteArray digest = QByteArray::fromHex(QByteArray(64, hexChar));
        for (const QString& fullPath : {pathA, pathB})
        {
          qint64 dirId = 0;
          QString leaf;
          QVERIFY2(dedup::ensureFileDirectoryForPath(db, fullPath, &dirId, &leaf, &error),
                   qPrintable(error));
          ins.bindValue(0, nextFileId++);
          ins.bindValue(1, dirId);
          ins.bindValue(2, leaf);
          ins.bindValue(3, digest);
          QVERIFY2(ins.exec(), qPrintable(ins.lastError().text()));
        }
      };
      // Use UTF-16 escape sequences so source encoding cannot affect Polish/French letters.
      insertPair('a', QStringLiteral("C:/fixture/Photos/\u0141\u00D3D\u0179.mp4"),
                 QStringLiteral("C:/fixture/z_copy_a.mp4"));
      insertPair('b', QStringLiteral("C:/fixture/Photos/ZDJ\u0118CIE.jpg"),
                 QStringLiteral("C:/fixture/z_copy_b.jpg"));
      insertPair('c', QStringLiteral("C:/fixture/Photos/CAF\u00C9.jpg"),
                 QStringLiteral("C:/fixture/z_copy_c.jpg"));
      insertPair('d', QStringLiteral("C:/fixture/Photos/\u0142\u00F3d\u017A_lower.mp4"),
                 QStringLiteral("C:/fixture/z_copy_d.mp4"));
      insertPair('e', QStringLiteral("C:/fixture/Photos/caf\u00E9_lower.jpg"),
                 QStringLiteral("C:/fixture/z_copy_e.jpg"));
      insertPair('f', QStringLiteral("C:/fixture/Photos/\u017C\u00F3\u0142\u0107_100%.jpg"),
                 QStringLiteral("C:/fixture/z_copy_f.jpg"));
      insertPair('1', QStringLiteral("C:/fixture/Photos/\u017C\u00F3\u0142\u0107X1000.jpg"),
                 QStringLiteral("C:/fixture/z_copy_1.jpg"));
    }

    auto request = makeSummaryRequest(path);
    const auto removeSummary = qScopeGuard([&]() {
      DuplicateQueryService::removeGroupsSummary(request.groupsSummaryPath);
    });
    dedup::DatabaseQueryHelperClient client;

    const auto built = client.run(request);
    QVERIFY2(built.success, qPrintable(built.errorMessage));
    QCOMPARE(built.matchingGroupCount, qint64{7});

    const auto verifyQuery = [&](const QString& term, const qint64 expectedCount) {
      request.searchQuery = term;
      const auto summaryRes = client.run(request);
      QVERIFY2(summaryRes.success, qPrintable(summaryRes.errorMessage));
      QVERIFY(summaryRes.groupsSummaryCacheHit);
      QCOMPARE(summaryRes.matchingGroupCount, expectedCount);
      QCOMPARE(summaryRes.groups.size(), expectedCount);
      auto direct = request;
      direct.groupsSummaryPath.clear();
      const auto directRes = client.run(direct);
      const QString mismatch = pageMismatch(summaryRes, directRes);
      QVERIFY2(mismatch.isEmpty(), qPrintable(mismatch));
    };

    verifyQuery(QStringLiteral("\u0142\u00F3d\u017A"), 2);
    verifyQuery(QStringLiteral("\u0141\u00D3D\u0179"), 2);
    verifyQuery(QStringLiteral("zdj\u0119cie"), 1);
    verifyQuery(QStringLiteral("ZDJ\u0118CIE"), 1);
    verifyQuery(QStringLiteral("caf\u00E9"), 2);
    verifyQuery(QStringLiteral("CAF\u00C9"), 2);
    // LIKE metacharacters '%' and '_' stay literal on the non-ASCII GLOB path.
    verifyQuery(QStringLiteral("\u017B\u00D3\u0141\u0106_100%"), 1);

    // Windows forbids '*' and '?' in real paths, so test the GLOB ('*', '?', '[') and LIKE ('%',
    // '_', '\') metacharacters directly on summary rows.
    const QString metaConn =
      QStringLiteral("non_ascii_meta_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
    const auto rmMeta = qScopeGuard([&]() { QSqlDatabase::removeDatabase(metaConn); });
    QSqlDatabase metaDb = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), metaConn);
    metaDb.setDatabaseName(QStringLiteral(":memory:"));
    QVERIFY(metaDb.open());
    const auto closeMeta = qScopeGuard([&]() { metaDb.close(); });
    QSqlQuery q(metaDb);
    QVERIFY(q.exec(QStringLiteral(
      "CREATE TABLE groups("
      "hash BLOB,size_bytes INTEGER,media_type INTEGER,width INTEGER,height INTEGER,"
      "copies INTEGER,total_size INTEGER,oldest_touch INTEGER,newest_touch INTEGER,"
      "sample_path TEXT,contains_partial INTEGER,"
      "PRIMARY KEY(hash,size_bytes,media_type,width,height)) WITHOUT ROWID")));
    QVERIFY(q.exec(QStringLiteral(
      "CREATE TABLE summary_meta(cache_key TEXT,total_count INTEGER,view_key TEXT,db_revision INTEGER,"
      "schema_version INTEGER,total_group_count INTEGER,total_reclaimable_bytes INTEGER,"
      "photo_group_count INTEGER,photo_reclaimable_bytes INTEGER,"
      "video_group_count INTEGER,video_reclaimable_bytes INTEGER,"
      "high_copy_group_count INTEGER,high_copy_reclaimable_bytes INTEGER)")));
    QVERIFY(q.exec(QStringLiteral(
      "INSERT INTO summary_meta VALUES('k',5,'v',1,2,5,2500,5,2500,0,0,0,0)")));
    QVERIFY(q.prepare(QStringLiteral(
      "INSERT INTO groups VALUES(?,500,1,100,100,2,1000,1,2,?,0)")));
    const QString literalPath =
      QStringLiteral("D:/Photos/\u017C\u00F3\u0142\u0107_*?[%]_\\.jpg");
    const QStringList rows{
      literalPath,
      QStringLiteral("D:/Photos/\u017C\u00F3\u0142\u0107_XXX.jpg"),
      QStringLiteral("D:/Photos/\u017C\u00F3\u0142\u0107_a?[%]_\\.jpg"),
      QStringLiteral("D:/Photos/\u017C\u00F3\u0142\u0107_*X[%]_\\.jpg"),
      QStringLiteral("D:/Photos/\u017C\u00F3\u0142\u0107_*?X%]_\\.jpg"),
    };
    for (int i = 0; i < rows.size(); ++i)
    {
      q.bindValue(0, QByteArray::fromHex(QByteArray(64, static_cast<char>('1' + i))));
      q.bindValue(1, rows.at(i));
      QVERIFY(q.exec());
    }
    qint64 matching = 0;
    QString queryError;
    const auto matches = DatabaseManager::loadDuplicateGroupsSummaryFromDatabase(
      metaDb, 50, 0, 0, &queryError, nullptr, 2, &matching,
      dedup::MediaMode::Both, QStringLiteral("\u017B\u00D3\u0141\u0106_*?[%]_\\"));
    QVERIFY2(queryError.isEmpty(), qPrintable(queryError));
    QCOMPARE(matching, qint64{1});
    QCOMPARE(matches.size(), 1);
    QCOMPARE(matches.constFirst().samplePath, literalPath);
  }

  void locationPageOldestQueryUsesCoveringIndexWithoutTempBTree()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("location-oldest-plan.sqlite"));
    QString error;
    QVERIFY2(createBulkFilesFixture(path, 2, &error), qPrintable(error));
    {
      const QString connName =
        QStringLiteral("loc_oldest_seed_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
      const auto rmConn = qScopeGuard([&]() { QSqlDatabase::removeDatabase(connName); });
      QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connName);
      db.setDatabaseName(path);
      QVERIFY(db.open());
      const auto closeDb = qScopeGuard([&]() { db.close(); });
      QSqlQuery clear(db);
      QVERIFY2(clear.exec(QStringLiteral("DELETE FROM files")), qPrintable(clear.lastError().text()));
      QSqlQuery ins(db);
      QVERIFY(ins.prepare(QStringLiteral(
        "INSERT INTO files(file_id,dir_id,leaf_name,hash,size_bytes,media_type,width,height,"
        "created_ms,modified_ms,accessed_ms,discovery_session_id,last_seen_run) "
        "VALUES(?,?,?,?,42,1,640,480,?,?,?,0,1)")));
      const QByteArray digest = QByteArray::fromHex(QByteArray(64, 'c'));
      struct SeedRow
      {
        const char* leaf;
        qint64 createdMs;
        qint64 modifiedMs;
        qint64 accessedMs;
      };
      const SeedRow rows[]{
        {"a_missing_ts.jpg", 0, 0, 0},
        {"b_oldest_100.jpg", 100, 200, 0},
        {"c_oldest_100.jpg", 100, 250, 0},
        {"d_oldest_50.jpg", 50, 300, 0},
      };
      qint64 dirId = 0;
      QString ignoredLeaf;
      QVERIFY2(dedup::ensureFileDirectoryForPath(
                 db, u"C:/fixture/a_missing_ts.jpg", &dirId, &ignoredLeaf, &error),
               qPrintable(error));
      for (int i = 0; i < 4; ++i)
      {
        ins.bindValue(0, i + 1);
        ins.bindValue(1, dirId);
        ins.bindValue(2, QString::fromLatin1(rows[i].leaf));
        ins.bindValue(3, digest);
        ins.bindValue(4, rows[i].createdMs);
        ins.bindValue(5, rows[i].modifiedMs);
        ins.bindValue(6, rows[i].accessedMs);
        QVERIFY2(ins.exec(), qPrintable(ins.lastError().text()));
      }
    }

    DuplicateQueryService::LocationIndexRequest indexRequest;
    indexRequest.databasePath = path;
    indexRequest.group = bulkFixtureGroup();
    indexRequest.scopes = {QStringLiteral("C:/fixture")};
    indexRequest.context.operationId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const auto indexResult = DuplicateQueryService::buildLocationIndex(indexRequest);
    const auto removeManifest = qScopeGuard([&]() {
      DuplicateQueryService::removeLocationManifest(indexResult.manifestPath);
    });
    QVERIFY2(!indexResult.error.has_value(), indexResult.error ? qPrintable(indexResult.error->message) : "");
    QCOMPARE(indexResult.locations.size(), 1);
    const QByteArray locationKey = indexResult.locations.constFirst().locationKey;

    // Verify EXPLAIN QUERY PLAN for both first page and cursor page on fileSort == 1 (Oldest).
    {
      const QString planConn =
        QStringLiteral("loc_oldest_plan_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
      const auto rmPlan = qScopeGuard([&]() { QSqlDatabase::removeDatabase(planConn); });
      QSqlDatabase planDb = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), planConn);
      planDb.setDatabaseName(indexResult.manifestPath);
      planDb.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
      QVERIFY(planDb.open());
      const auto closePlan = qScopeGuard([&]() { planDb.close(); });

      const auto checkPlan = [&](const QString& sql, const QVariantList& binds) {
        QSqlQuery plan(planDb);
        QVERIFY2(plan.prepare(sql), qPrintable(plan.lastError().text()));
        for (const QVariant& bind : binds)
          plan.addBindValue(bind);
        QVERIFY2(plan.exec(), qPrintable(plan.lastError().text()));
        QStringList lines;
        while (plan.next())
          lines << plan.value(3).toString();
        const QString planText = lines.join(QLatin1Char('\n'));
        QVERIFY2(planText.contains(QStringLiteral("location_files_loc_oldest"))
                   && !planText.contains(QStringLiteral("TEMP B-TREE")),
                 qPrintable(planText));
      };

      const QString orderSql = QStringLiteral(
        " ORDER BY CASE WHEN oldest_ms>0 THEN oldest_ms ELSE 9223372036854775807 END ASC,"
        "name_folded ASC,path_key ASC LIMIT ?");
      checkPlan(
        QStringLiteral(
          "EXPLAIN QUERY PLAN SELECT path_key,path,name_folded,size_bytes,width,height,created_ms,"
          "modified_ms,accessed_ms,oldest_ms,newest_ms,media_type,belongs_partial,oldest_rank "
          "FROM location_files WHERE location_key=?")
          + orderSql,
        {locationKey, 3});
      checkPlan(
        QStringLiteral(
          "EXPLAIN QUERY PLAN SELECT path_key,path,name_folded,size_bytes,width,height,created_ms,"
          "modified_ms,accessed_ms,oldest_ms,newest_ms,media_type,belongs_partial,oldest_rank "
          "FROM location_files WHERE location_key=?"
          " AND ((CASE WHEN oldest_ms>0 THEN oldest_ms ELSE 9223372036854775807 END) > ? OR "
          "((CASE WHEN oldest_ms>0 THEN oldest_ms ELSE 9223372036854775807 END) = ? AND "
          "(name_folded > ? OR (name_folded = ? AND path_key > ?))))")
          + orderSql,
        {locationKey, qint64{100}, qint64{100}, QStringLiteral("b_oldest_100.jpg"),
         QStringLiteral("b_oldest_100.jpg"), QByteArray(), 3});
    }

    DuplicateQueryService::LocationPageRequest pageRequest;
    pageRequest.manifestPath = indexResult.manifestPath;
    pageRequest.locationKey = locationKey;
    pageRequest.fileSort = 1;
    pageRequest.pageSize = 2;
    pageRequest.context.operationId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const auto page1 = DuplicateQueryService::loadLocationPage(pageRequest);
    QVERIFY2(!page1.error.has_value(), page1.error ? qPrintable(page1.error->message) : "");
    QVERIFY(page1.hasMore);
    QCOMPARE(page1.files.size(), 2);
    QCOMPARE(page1.files.at(0).file.path, QStringLiteral("C:/fixture/d_oldest_50.jpg"));
    QCOMPARE(page1.files.at(1).file.path, QStringLiteral("C:/fixture/b_oldest_100.jpg"));

    pageRequest.after = page1.next;
    pageRequest.context.operationId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const auto page2 = DuplicateQueryService::loadLocationPage(pageRequest);
    QVERIFY2(!page2.error.has_value(), page2.error ? qPrintable(page2.error->message) : "");
    QVERIFY(!page2.hasMore);
    QCOMPARE(page2.files.size(), 2);
    QCOMPARE(page2.files.at(0).file.path, QStringLiteral("C:/fixture/c_oldest_100.jpg"));
    QCOMPARE(page2.files.at(1).file.path, QStringLiteral("C:/fixture/a_missing_ts.jpg"));
  }

  void locationPagePropagatesMetaAndQueryErrors()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("location-errors.sqlite"));
    QString error;
    QVERIFY2(createBulkFilesFixture(path, 3, &error), qPrintable(error));

    DuplicateQueryService::LocationIndexRequest indexRequest;
    indexRequest.databasePath = path;
    indexRequest.group = bulkFixtureGroup();
    indexRequest.scopes = {QStringLiteral("C:/fixture")};
    indexRequest.context.operationId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const auto indexResult = DuplicateQueryService::buildLocationIndex(indexRequest);
    const auto removeManifest = qScopeGuard([&]() {
      DuplicateQueryService::removeLocationManifest(indexResult.manifestPath);
    });
    QVERIFY2(!indexResult.error.has_value(), indexResult.error ? qPrintable(indexResult.error->message) : "");
    QCOMPARE(indexResult.locations.size(), 1);
    const QByteArray locationKey = indexResult.locations.constFirst().locationKey;

    // Missing manifest_meta must fail instead of returning zeroes silently.
    error = execFixtureSql(indexResult.manifestPath, {QStringLiteral("DROP TABLE manifest_meta")});
    QVERIFY2(error.isEmpty(), qPrintable(error));
    DuplicateQueryService::LocationPageRequest pageRequest;
    pageRequest.manifestPath = indexResult.manifestPath;
    pageRequest.locationKey = locationKey;
    pageRequest.fileSort = 1;
    pageRequest.pageSize = 10;
    pageRequest.context.operationId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const auto missingMeta = DuplicateQueryService::loadLocationPage(pageRequest);
    QVERIFY(missingMeta.error.has_value());
    QVERIFY(missingMeta.files.isEmpty());
    QVERIFY(!missingMeta.hasMore);
    QVERIFY(!missingMeta.next.valid);

    // Row-iteration query error must fail cleanly instead of returning a truncated page.
    const QString corruptManifest = QDir(directory.path()).filePath(QStringLiteral("corrupt-loc.sqlite"));
    const QByteArray keyHex = locationKey.toHex();
    error = execFixtureSql(
      corruptManifest,
      {
        QStringLiteral(
          "CREATE TABLE manifest_meta(total_count INTEGER,best_oldest INTEGER,"
          "best_oldest_count INTEGER,best_created INTEGER,best_created_count INTEGER,newest INTEGER)"),
        QStringLiteral("INSERT INTO manifest_meta VALUES(2,100,1,100,1,200)"),
        QStringLiteral(
          "CREATE VIEW location_files AS "
          "SELECT X'%1' AS location_key, X'01' AS path_key, 'C:/fixture/a.jpg' AS path, "
          "'a.jpg' AS name_folded, 42 AS size_bytes, 640 AS width, 480 AS height, "
          "100 AS created_ms, 200 AS modified_ms, 0 AS accessed_ms, 100 AS oldest_ms, "
          "200 AS newest_ms, 1 AS media_type, 0 AS belongs_partial, 1 AS oldest_rank "
          "UNION ALL "
          "SELECT X'%1' AS location_key, X'02' AS path_key, json('{bad') AS path, "
          "'b.jpg' AS name_folded, 42 AS size_bytes, 640 AS width, 480 AS height, "
          "100 AS created_ms, 200 AS modified_ms, 0 AS accessed_ms, 100 AS oldest_ms, "
          "200 AS newest_ms, 1 AS media_type, 0 AS belongs_partial, 2 AS oldest_rank")
          .arg(QString::fromLatin1(keyHex)),
      });
    QVERIFY2(error.isEmpty(), qPrintable(error));
    pageRequest.manifestPath = corruptManifest;
    pageRequest.context.operationId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const auto rowError = DuplicateQueryService::loadLocationPage(pageRequest);
    QVERIFY(rowError.error.has_value());
    QVERIFY(rowError.files.isEmpty());
    QVERIFY(!rowError.hasMore);
    QVERIFY(!rowError.next.valid);
  }

  void filteredSummaryWindowCountHandlesAllPageOffsetsAndZeroMatches()
  {
    const QString connectionName =
      QStringLiteral("summary_window_count_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
    const auto removeConn = qScopeGuard([&]() { QSqlDatabase::removeDatabase(connectionName); });
    QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
    db.setDatabaseName(QStringLiteral(":memory:"));
    QVERIFY(db.open());
    const auto closeDb = qScopeGuard([&]() {
      db.close();
      db = QSqlDatabase();
    });

    QSqlQuery q(db);
    QVERIFY(q.exec(QStringLiteral(
      "CREATE TABLE groups("
      "hash BLOB,size_bytes INTEGER,media_type INTEGER,width INTEGER,height INTEGER,"
      "copies INTEGER,total_size INTEGER,oldest_touch INTEGER,newest_touch INTEGER,"
      "sample_path TEXT,contains_partial INTEGER,"
      "PRIMARY KEY(hash,size_bytes,media_type,width,height)) WITHOUT ROWID")));
    QVERIFY(q.exec(QStringLiteral(
      "CREATE TABLE summary_meta(cache_key TEXT,total_count INTEGER,view_key TEXT,db_revision INTEGER,"
      "schema_version INTEGER,total_group_count INTEGER,total_reclaimable_bytes INTEGER,"
      "photo_group_count INTEGER,photo_reclaimable_bytes INTEGER,"
      "video_group_count INTEGER,video_reclaimable_bytes INTEGER,"
      "high_copy_group_count INTEGER,high_copy_reclaimable_bytes INTEGER)")));
    QVERIFY(q.exec(QStringLiteral(
      "INSERT INTO summary_meta VALUES('k',7,'v',1,2,7,14000,5,10000,2,4000,4,10000)")));

    struct SeedGroup
    {
      char hexDigit;
      qint64 sizeBytes;
      int mediaType;
      int copies;
      const char* samplePath;
    };
    const SeedGroup rows[]{
      {'1', 1000, 1, 5, "D:/Photos/album/a.jpg"},
      {'2', 900, 1, 4, "D:/Photos/album/b.jpg"},
      {'3', 800, 1, 3, "D:/Photos/album/c.jpg"},
      {'4', 700, 2, 3, "D:/Videos/album/d.mp4"},
      {'5', 600, 1, 2, "D:/Photos/album/e.jpg"},
      {'6', 500, 1, 2, "D:/Photos/other/f.jpg"},
      {'7', 400, 2, 2, "D:/Videos/other/g.mp4"},
    };
    QVERIFY(q.prepare(QStringLiteral(
      "INSERT INTO groups VALUES(?,?,?,100,100,?,?,1,2,?,0)")));
    for (const SeedGroup& row : rows)
    {
      q.bindValue(0, QByteArray::fromHex(QByteArray(64, row.hexDigit)));
      q.bindValue(1, row.sizeBytes);
      q.bindValue(2, row.mediaType);
      q.bindValue(3, row.copies);
      q.bindValue(4, row.sizeBytes * row.copies);
      q.bindValue(5, QString::fromLatin1(row.samplePath));
      QVERIFY2(q.exec(), qPrintable(q.lastError().text()));
    }

    // Filtered search (5 matches for "album") across page 0, mid-page, partial last page,
    // out-of-range offsets, and maxGroups == 0.
    qint64 matching = -1;
    QString error;
    const auto page0 = DatabaseManager::loadDuplicateGroupsSummaryFromDatabase(
      db, 2, 0, 1, &error, nullptr, 2, &matching, dedup::MediaMode::Both, QStringLiteral("album"));
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(matching, qint64{5});
    QCOMPARE(page0.size(), 2);

    matching = -1;
    const auto pageMid = DatabaseManager::loadDuplicateGroupsSummaryFromDatabase(
      db, 2, 2, 1, &error, nullptr, 2, &matching, dedup::MediaMode::Both, QStringLiteral("album"));
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(matching, qint64{5});
    QCOMPARE(pageMid.size(), 2);

    matching = -1;
    const auto pageTail = DatabaseManager::loadDuplicateGroupsSummaryFromDatabase(
      db, 2, 4, 1, &error, nullptr, 2, &matching, dedup::MediaMode::Both, QStringLiteral("album"));
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(matching, qint64{5});
    QCOMPARE(pageTail.size(), 1);

    matching = -1;
    const auto pagePastEnd = DatabaseManager::loadDuplicateGroupsSummaryFromDatabase(
      db, 2, 5, 1, &error, nullptr, 2, &matching, dedup::MediaMode::Both, QStringLiteral("album"));
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(matching, qint64{5});
    QVERIFY(pagePastEnd.isEmpty());

    matching = -1;
    const auto pageFarPastEnd = DatabaseManager::loadDuplicateGroupsSummaryFromDatabase(
      db, 2, 99, 1, &error, nullptr, 2, &matching, dedup::MediaMode::Both, QStringLiteral("album"));
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(matching, qint64{5});
    QVERIFY(pageFarPastEnd.isEmpty());

    matching = -1;
    const auto countOnlySearch = DatabaseManager::loadDuplicateGroupsSummaryFromDatabase(
      db, 0, 0, 1, &error, nullptr, 2, &matching, dedup::MediaMode::Both, QStringLiteral("album"));
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(matching, qint64{5});
    QVERIFY(countOnlySearch.isEmpty());

    // Empty-match search returns 0 rows and matchingGroupCount == 0 at offset 0 and offset > 0.
    matching = -1;
    const auto emptyZeroOffset = DatabaseManager::loadDuplicateGroupsSummaryFromDatabase(
      db, 10, 0, 1, &error, nullptr, 2, &matching, dedup::MediaMode::Both, QStringLiteral("nope"));
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(matching, qint64{0});
    QVERIFY(emptyZeroOffset.isEmpty());

    matching = -1;
    const auto emptyPositiveOffset = DatabaseManager::loadDuplicateGroupsSummaryFromDatabase(
      db, 10, 5, 1, &error, nullptr, 2, &matching, dedup::MediaMode::Both, QStringLiteral("nope"));
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(matching, qint64{0});
    QVERIFY(emptyPositiveOffset.isEmpty());

    // Copy-count filter on non-zero sort (4 groups with copies >= 3) uses window count + fallback.
    matching = -1;
    const auto copiesSort1 = DatabaseManager::loadDuplicateGroupsSummaryFromDatabase(
      db, 2, 0, 1, &error, nullptr, 3, &matching, dedup::MediaMode::Both, QString());
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(matching, qint64{4});
    QCOMPARE(copiesSort1.size(), 2);
    QVERIFY(copiesSort1.at(0).totalBytes >= copiesSort1.at(1).totalBytes);

    matching = -1;
    const auto copiesSort1PastEnd = DatabaseManager::loadDuplicateGroupsSummaryFromDatabase(
      db, 2, 10, 1, &error, nullptr, 3, &matching, dedup::MediaMode::Both, QString());
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(matching, qint64{4});
    QVERIFY(copiesSort1PastEnd.isEmpty());

    // Copy-count filter on sort 0 (indexed range scan path) and maxGroups == 0.
    matching = -1;
    const auto copiesSort0 = DatabaseManager::loadDuplicateGroupsSummaryFromDatabase(
      db, 2, 0, 0, &error, nullptr, 3, &matching, dedup::MediaMode::Both, QString());
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(matching, qint64{4});
    QCOMPARE(copiesSort0.size(), 2);

    matching = -1;
    const auto copiesCountOnly = DatabaseManager::loadDuplicateGroupsSummaryFromDatabase(
      db, 0, 0, 0, &error, nullptr, 3, &matching, dedup::MediaMode::Both, QString());
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(matching, qint64{4});
    QVERIFY(copiesCountOnly.isEmpty());
  }
};

int main(int argc, char* argv[])
{
  if (argc == 2 && std::strcmp(argv[1], "--stdio-single-operation") == 0)
    return runHangOnCueHelperFixture(argc, argv);
  QCoreApplication app(argc, argv);
  DatabaseQueryHelperTests tc;
  return QTest::qExec(&tc, argc, argv);
}
#include "DatabaseQueryHelperTests.moc"
