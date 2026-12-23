#include "DatabaseManager.h"
#include "DatabaseSchema.h"
#include "DatabaseStorageLocation.h"
#include "FileIdentityQt.h"
#include "IntrinsicPathPolicy.h"
#include "PathUtils.h"
#include "ProductionQueryIndexManifest.h"
#include "TrashJournal.h"

#include <QtCore/QCryptographicHash>
#include <QtCore/QCoreApplication>
#include <QtCore/QDebug>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QHash>
#include <QtCore/QPair>
#include <QtCore/QRandomGenerator>
#include <QtCore/QScopeGuard>
#include <QtCore/QSet>
#include <QtCore/QSettings>
#include <QtCore/QTemporaryDir>
#include <QtCore/QUrl>
#include <QtCore/QUuid>
#include <QtSql/QSqlDatabase>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <QtTest/QTest>
#include <algorithm>
#include <atomic>
#include <filesystem>
#include <functional>
#include <limits>
#include <optional>

#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>

namespace {

class ScopedDatabase final
{
private:
  QString m_name;

public:
  explicit ScopedDatabase(const QString& path)
    : m_name(QStringLiteral("schema_reset_test_%1").arg(QUuid::createUuid().toString(QUuid::Id128)))
    , database(QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_name))
  {
    database.setDatabaseName(path);
  }

  ~ScopedDatabase()
  {
    database.close();
    database = QSqlDatabase();
    QSqlDatabase::removeDatabase(m_name);
  }

  QSqlDatabase database;
};

QByteArray fileHash(const QString& path)
{
  QFile file(path);
  if (!file.open(QIODevice::ReadOnly))
  {
    return {};
  }
  return QCryptographicHash::hash(file.readAll(), QCryptographicHash::Sha256);
}

bool createLegacyFixture(const QString& path, const bool activeTrash, QString* errorMessage)
{
  ScopedDatabase fixture(path);
  if (!fixture.database.open())
  {
    *errorMessage = fixture.database.lastError().text();
    return false;
  }
  QSqlQuery query(fixture.database);
  const QStringList statements{
    QStringLiteral("CREATE TABLE scopes(path TEXT PRIMARY KEY)"),
    QStringLiteral("CREATE TABLE excluded_scopes(path TEXT PRIMARY KEY)"),
    QStringLiteral(
      "CREATE TABLE scope_preferences("
      "scope_kind INTEGER NOT NULL,path TEXT NOT NULL,enabled INTEGER NOT NULL,"
      "PRIMARY KEY(scope_kind,path)) WITHOUT ROWID"),
    QStringLiteral(
      "CREATE TABLE scope_locator_exclusions("
      "path TEXT PRIMARY KEY,anchor_scope TEXT NOT NULL,"
      "source_issue_id INTEGER NOT NULL,created_ms INTEGER NOT NULL)"),
    QStringLiteral(
      "CREATE TABLE scan_runs("
      "id INTEGER PRIMARY KEY AUTOINCREMENT,started_ms INTEGER NOT NULL,"
      "finished_ms INTEGER NOT NULL DEFAULT 0,media_mode INTEGER NOT NULL,"
      "is_partial INTEGER NOT NULL DEFAULT 0)"),
    QStringLiteral(
      "CREATE TABLE files("
      "path TEXT PRIMARY KEY,path_key TEXT,hash_hex TEXT NOT NULL,size_bytes INTEGER NOT NULL,"
      "media_type INTEGER NOT NULL,width INTEGER NOT NULL DEFAULT -1,"
      "height INTEGER NOT NULL DEFAULT -1,last_seen_run INTEGER NOT NULL DEFAULT 0)"),
    QStringLiteral("INSERT INTO scopes(path) VALUES('C:/photos')"),
    QStringLiteral("INSERT INTO excluded_scopes(path) VALUES('C:/photos/private')"),
    QStringLiteral(
      "INSERT INTO scope_preferences(scope_kind,path,enabled) "
      "VALUES(0,'C:/photos',0),(1,'C:/photos/private',1)"),
    QStringLiteral(
      "INSERT INTO scope_locator_exclusions(path,anchor_scope,source_issue_id,created_ms) "
      "VALUES('C:/photos/private','C:/photos',77,1234)"),
    QStringLiteral(
      "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode,is_partial) "
      "VALUES(1,10,20,0,1)"),
    QStringLiteral(
      "INSERT INTO files(path,path_key,hash_hex,size_bytes,media_type,last_seen_run) "
      "VALUES('C:/photos/a.jpg','c:/photos/a.jpg',"
      "'0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef',10,1,1)"),
    QStringLiteral("PRAGMA user_version = 5"),
  };
  for (const QString& statement : statements)
  {
    if (!query.exec(statement))
    {
      *errorMessage = query.lastError().text();
      return false;
    }
  }

  const auto journal = TrashJournal::ensureSchema(fixture.database);
  if (!journal)
  {
    *errorMessage = journal.error().message;
    return false;
  }
  const qint64 finishedAt = activeTrash ? 0 : 30;
  if (!query.prepare(QStringLiteral(
        "INSERT INTO trash_operations("
        "operation_id,state,created_at_ms,updated_at_ms,finished_at_ms,error) "
        "VALUES(7,?,?,30,?,'')")))
  {
    *errorMessage = query.lastError().text();
    return false;
  }
  query.bindValue(0, activeTrash ? QStringLiteral("pending") : QStringLiteral("reconciled"));
  query.bindValue(1, 20);
  if (activeTrash)
  {
    query.bindValue(2, QVariant());
  }
  else
  {
    query.bindValue(2, finishedAt);
  }
  if (!query.exec())
  {
    *errorMessage = query.lastError().text();
    return false;
  }
  query.finish();
  query.prepare(QStringLiteral(
    "INSERT INTO trash_items("
    "item_id,operation_id,ordinal,state,original_path,staged_path,path_key,volume_serial,"
    "file_id,expected_sha256,error,created_at_ms,updated_at_ms) "
    "VALUES(11,7,0,?,'C:/photos/a.jpg','','c:/photos/a.jpg',?,?,?,'',20,30)"));
  query.bindValue(0, activeTrash ? QStringLiteral("pending") : QStringLiteral("reconciled"));
  query.bindValue(1, QByteArray(8, '\0'));
  query.bindValue(2, QByteArray(16, '\1'));
  query.bindValue(3, QByteArray(32, '\2'));
  if (!query.exec())
  {
    *errorMessage = query.lastError().text();
    return false;
  }
  return true;
}

// This is the physical row shape emitted by the released schema-v7 writer,
// rather than a current-v9 database with only PRAGMA user_version changed.
// Keep the wide text-hash tables here so startup/reset tests exercise the
// actual compatibility boundary that cannot be handled by CREATE TABLE IF
// NOT EXISTS.
bool createPhysicalV7Fixture(const QString& path, QString* errorMessage)
{
  ScopedDatabase fixture(path);
  if (!fixture.database.open())
  {
    *errorMessage = fixture.database.lastError().text();
    return false;
  }
  QSqlQuery query(fixture.database);
  const QStringList statements{
    QStringLiteral("CREATE TABLE scopes(path TEXT PRIMARY KEY)"),
    QStringLiteral("CREATE TABLE excluded_scopes(path TEXT PRIMARY KEY)"),
    QStringLiteral(
      "CREATE TABLE scope_preferences("
      "scope_kind INTEGER NOT NULL,path TEXT NOT NULL,enabled INTEGER NOT NULL,"
      "PRIMARY KEY(scope_kind,path)) WITHOUT ROWID"),
    QStringLiteral(
      "CREATE TABLE scope_locator_exclusions("
      "path TEXT PRIMARY KEY,anchor_scope TEXT NOT NULL,"
      "source_issue_id INTEGER NOT NULL,created_ms INTEGER NOT NULL)"),
    QStringLiteral(
      "CREATE TABLE scan_runs("
      "id INTEGER PRIMARY KEY AUTOINCREMENT,started_ms INTEGER NOT NULL,"
      "finished_ms INTEGER NOT NULL DEFAULT 0,media_mode INTEGER NOT NULL,"
      "is_partial INTEGER NOT NULL DEFAULT 0)"),
    QStringLiteral(
      "CREATE TABLE files("
      "path TEXT PRIMARY KEY,path_key BLOB,hash_hex TEXT NOT NULL,"
      "size_bytes INTEGER NOT NULL,media_type INTEGER NOT NULL,"
      "width INTEGER NOT NULL DEFAULT -1,height INTEGER NOT NULL DEFAULT -1,"
      "created_ms INTEGER NOT NULL DEFAULT 0,modified_ms INTEGER NOT NULL DEFAULT 0,"
      "accessed_ms INTEGER NOT NULL DEFAULT 0,oldest_touch_ms INTEGER NOT NULL DEFAULT 0,"
      "newest_touch_ms INTEGER NOT NULL DEFAULT 0,volume_serial INTEGER NOT NULL DEFAULT 0,"
      "file_id BLOB,change_time_100ns INTEGER NOT NULL DEFAULT 0,"
      "link_count INTEGER NOT NULL DEFAULT 0,reparse_tag INTEGER NOT NULL DEFAULT 0,"
      "last_seen_run INTEGER NOT NULL DEFAULT 0,discovery_session_id INTEGER NOT NULL DEFAULT 0)"),
    QStringLiteral(
      "CREATE TABLE scan_publish_files("
      "path TEXT PRIMARY KEY,path_key BLOB,hash_hex TEXT NOT NULL,"
      "size_bytes INTEGER NOT NULL,media_type INTEGER NOT NULL,"
      "width INTEGER NOT NULL DEFAULT -1,height INTEGER NOT NULL DEFAULT -1,"
      "created_ms INTEGER NOT NULL DEFAULT 0,modified_ms INTEGER NOT NULL DEFAULT 0,"
      "accessed_ms INTEGER NOT NULL DEFAULT 0,oldest_touch_ms INTEGER NOT NULL DEFAULT 0,"
      "newest_touch_ms INTEGER NOT NULL DEFAULT 0,volume_serial INTEGER NOT NULL DEFAULT 0,"
      "file_id BLOB,change_time_100ns INTEGER NOT NULL DEFAULT 0,"
      "link_count INTEGER NOT NULL DEFAULT 0,reparse_tag INTEGER NOT NULL DEFAULT 0,"
      "last_seen_run INTEGER NOT NULL DEFAULT 0,discovery_session_id INTEGER NOT NULL DEFAULT 0)"),
    QStringLiteral(
      "CREATE TABLE scan_stage_files("
      "path TEXT NOT NULL,path_key BLOB NOT NULL,hash_hex TEXT NOT NULL,"
      "size_bytes INTEGER NOT NULL,media_type INTEGER NOT NULL,"
      "width INTEGER NOT NULL DEFAULT -1,height INTEGER NOT NULL DEFAULT -1,"
      "created_ms INTEGER NOT NULL DEFAULT 0,modified_ms INTEGER NOT NULL DEFAULT 0,"
      "accessed_ms INTEGER NOT NULL DEFAULT 0,oldest_touch_ms INTEGER NOT NULL DEFAULT 0,"
      "newest_touch_ms INTEGER NOT NULL DEFAULT 0,"
      "volume_serial INTEGER NOT NULL DEFAULT 0,file_id BLOB,"
      "change_time_100ns INTEGER NOT NULL DEFAULT 0,link_count INTEGER NOT NULL DEFAULT 0,"
      "reparse_tag INTEGER NOT NULL DEFAULT 0,last_seen_run INTEGER NOT NULL,"
      "skip_reason INTEGER NOT NULL DEFAULT 0,discovery_session_id INTEGER NOT NULL DEFAULT 0,"
      "PRIMARY KEY(last_seen_run,path_key),"
      "FOREIGN KEY(last_seen_run) REFERENCES scan_runs(id) ON DELETE CASCADE)"),
    QStringLiteral("INSERT INTO scopes(path) VALUES('C:/photos')"),
    QStringLiteral("INSERT INTO excluded_scopes(path) VALUES('C:/photos/private')"),
    QStringLiteral(
      "INSERT INTO scope_preferences(scope_kind,path,enabled) "
      "VALUES(0,'C:/photos',1),(1,'C:/photos/private',0)"),
    QStringLiteral(
      "INSERT INTO scope_locator_exclusions(path,anchor_scope,source_issue_id,created_ms) "
      "VALUES('C:/photos/private','C:/photos',77,1234)"),
    QStringLiteral(
      "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode,is_partial) "
      "VALUES(1,10,20,0,1)"),
    QStringLiteral(
      "INSERT INTO files(path,path_key,hash_hex,size_bytes,media_type,last_seen_run) "
      "VALUES('C:/photos/a.jpg',X'633A2F70686F746F732F612E6A7067',"
      "'0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef',10,1,1)"),
    QStringLiteral("PRAGMA user_version = 7"),
  };
  for (const QString& statement : statements)
  {
    if (!query.exec(statement))
    {
      *errorMessage = query.lastError().text();
      return false;
    }
  }

  const auto journal = TrashJournal::ensureSchema(fixture.database);
  if (!journal)
  {
    *errorMessage = journal.error().message;
    return false;
  }
  if (!query.exec(QStringLiteral(
        "INSERT INTO trash_operations(operation_id,state,created_at_ms,updated_at_ms,"
        "finished_at_ms,error) VALUES(7,'reconciled',20,30,30,'')")))
  {
    *errorMessage = query.lastError().text();
    return false;
  }
  if (!query.exec(QStringLiteral(
        "INSERT INTO trash_items(item_id,operation_id,ordinal,state,original_path,staged_path,"
        "path_key,volume_serial,file_id,expected_sha256,error,created_at_ms,updated_at_ms) "
        "VALUES(11,7,0,'reconciled','C:/photos/a.jpg','',"
        "X'633A2F70686F746F732F612E6A7067',X'0000000000000000',"
        "X'01010101010101010101010101010101',"
        "X'0202020202020202020202020202020202020202020202020202020202020202','',20,30)")))
  {
    *errorMessage = query.lastError().text();
    return false;
  }
  return true;
}

bool createV8ProductionQueryFixture(QSqlDatabase& database, QString* errorMessage);

bool createDetachedPhysicalV8Fixture(const QString& path, QString* errorMessage)
{
  ScopedDatabase fixture(path);
  if (!fixture.database.open())
  {
    *errorMessage = fixture.database.lastError().text();
    return false;
  }
  if (!createV8ProductionQueryFixture(fixture.database, errorMessage))
  {
    return false;
  }
  QSqlQuery query(fixture.database);
  if (
    !query.exec(QStringLiteral(
      "CREATE TABLE database_configuration_split("
      "singleton INTEGER PRIMARY KEY CHECK(singleton=1),"
      "state INTEGER NOT NULL CHECK(state BETWEEN 0 AND 2),"
      "imported_ms INTEGER NOT NULL DEFAULT 0,"
      "detached_ms INTEGER NOT NULL DEFAULT 0)"))
    || !query.exec(QStringLiteral(
      "INSERT INTO database_configuration_split(singleton,state,imported_ms,detached_ms) "
      "VALUES(1,2,100,200)")))
  {
    *errorMessage = query.lastError().text();
    return false;
  }
  return true;
}

// The fixture carries one finished Trash journal entry whose original_path is `trashTag`. A clean
// reset copies only the Trash journal into the fresh cache, so recovery tests can tell which file
// won: a promoted replacement keeps its own tag, while a reset from an incompatible cache carries
// that source's journal.
bool createCurrentFixture(const QString& path, const QString& trashTag, QString* errorMessage)
{
  ScopedDatabase fixture(path);
  if (!fixture.database.open())
  {
    *errorMessage = fixture.database.lastError().text();
    return false;
  }
  if (!dedup::initializeEmptyDatabaseSchema(fixture.database, errorMessage))
  {
    return false;
  }
  const auto journal = TrashJournal::ensureSchema(fixture.database);
  if (!journal)
  {
    *errorMessage = journal.error().message;
    return false;
  }
  QSqlQuery insert(fixture.database);
  if (!insert.exec(QStringLiteral(
        "INSERT INTO trash_operations(operation_id,state,created_at_ms,updated_at_ms,"
        "finished_at_ms,error) VALUES(9,'reconciled',20,30,30,'')")))
  {
    *errorMessage = insert.lastError().text();
    return false;
  }
  if (!insert.prepare(QStringLiteral(
        "INSERT INTO trash_items(item_id,operation_id,ordinal,state,original_path,staged_path,"
        "path_key,volume_serial,file_id,expected_sha256,error,created_at_ms,updated_at_ms) "
        "VALUES(19,9,0,'reconciled',?,'',?,?,?,?,'',20,30)")))
  {
    *errorMessage = insert.lastError().text();
    return false;
  }
  insert.bindValue(0, trashTag);
  insert.bindValue(1, trashTag.toLower().toUtf8());
  insert.bindValue(2, QByteArray(8, '\0'));
  insert.bindValue(3, QByteArray(16, '\1'));
  insert.bindValue(4, QByteArray(32, '\2'));
  if (!insert.exec())
  {
    *errorMessage = insert.lastError().text();
    return false;
  }
  QSqlQuery durableMainFile(fixture.database);
  if (
    !durableMainFile.exec(QStringLiteral("PRAGMA journal_mode = DELETE")) || !durableMainFile.next()
    || durableMainFile.value(0).toString().compare(QStringLiteral("delete"), Qt::CaseInsensitive)
         != 0)
  {
    *errorMessage = durableMainFile.lastError().isValid()
                      ? durableMainFile.lastError().text()
                      : QStringLiteral("The current-schema fixture could not leave WAL mode.");
    return false;
  }
  return true;
}

int scalarInt(QSqlDatabase& database, const QString& sql)
{
  QSqlQuery query(database);
  return query.exec(sql) && query.next() ? query.value(0).toInt() : -1;
}

QByteArray testSha256Digest(const unsigned char value)
{
  return QByteArray(32, static_cast<char>(value));
}

struct IntrinsicDuplicateGroupFixture final
{
  QStringList allPaths;
  QStringList visiblePaths;
};

IntrinsicDuplicateGroupFixture makeIntrinsicDuplicateGroupFixture(
  const QString& temporaryDirectory, const QStringList& applicationDirectories)
{
  IntrinsicDuplicateGroupFixture fixture;
  fixture.allPaths = {
    QStringLiteral("//server/share/Windows/hidden.jpg"),
    QStringLiteral("//server/share/users/Windows/visible-unc.jpg"),
    QStringLiteral("//?/UNC/server/share/Windows/hidden-extended-unc.jpg"),
    QStringLiteral("//?/UNC/server/share/users/Windows/visible-extended-unc.jpg"),
    QStringLiteral("C:/Windows/hidden-drive.jpg"),
    QStringLiteral("C:/Users/Windows/visible-drive.jpg")};
  fixture.visiblePaths = {
    QStringLiteral("//server/share/users/Windows/visible-unc.jpg"),
    QStringLiteral("//?/UNC/server/share/users/Windows/visible-extended-unc.jpg"),
    QStringLiteral("C:/Users/Windows/visible-drive.jpg")};
  for (const QString& applicationDirectory : applicationDirectories)
  {
    fixture.allPaths.push_back(applicationDirectory + QStringLiteral("/hidden-app.jpg"));
  }
  const QString applicationLookalike = QDir::fromNativeSeparators(
    QDir(temporaryDirectory).filePath(
      QFileInfo(applicationDirectories.constFirst()).fileName()
      + QStringLiteral("/visible-application-lookalike.jpg")));
  fixture.allPaths.push_back(applicationLookalike);
  fixture.visiblePaths.push_back(applicationLookalike);
  return fixture;
}

bool seedIntrinsicDuplicateGroupFixture(
  const QSqlDatabase& db,
  const IntrinsicDuplicateGroupFixture& fixture,
  const QByteArray& duplicateHash,
  const int sizeBytes,
  QString* errorMessage)
{
  QSqlQuery seed(db);
  if (!seed.exec(QStringLiteral(
        "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode,is_partial) "
        "VALUES(1,1,2,0,0)")))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = seed.lastError().text();
    }
    return false;
  }

  QSqlQuery files(db);
  if (!files.prepare(QStringLiteral(
        "INSERT INTO files(dir_id,leaf_name,hash,size_bytes,media_type,last_seen_run) "
        "VALUES(?,?,?,?,1,1)")))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = files.lastError().text();
    }
    return false;
  }
  for (qsizetype index = 0; index < fixture.allPaths.size(); ++index)
  {
    const QString& fullPath = fixture.allPaths.at(index);
    const qsizetype slash = fullPath.lastIndexOf(QLatin1Char('/'));
    const QString dirPath = slash >= 0 ? fullPath.left(slash + 1) : QString{};
    const QString leafName = slash >= 0 ? fullPath.mid(slash + 1) : fullPath;
    const QByteArray dirKey =
      dirPath.startsWith(QStringLiteral("//?/"))
        ? QByteArray("intrinsic-ext-dir-") + QByteArray::number(index)
        : dedup::binaryPathKeyForDatabase(QStringView(dirPath))
            .value_or(QByteArray("intrinsic-dir-") + QByteArray::number(index));
    qint64 dirId = 0;
    QSqlDatabase mutableDb(db);
    if (!dedup::ensureFileDirectoryId(mutableDb, dirPath, dirKey, &dirId, errorMessage))
    {
      return false;
    }
    files.bindValue(0, dirId);
    files.bindValue(1, leafName);
    files.bindValue(2, duplicateHash);
    files.bindValue(3, sizeBytes);
    if (!files.exec())
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = files.lastError().text();
      }
      return false;
    }
    files.finish();
  }
  return true;
}

struct ProductionQueryCase final
{
  QString name;
  QString v8Sql;
  QString v9Sql;
};

struct ProductionQuerySuiteTiming final
{
  qint64 p95Nanoseconds = 0;
  QVector<qint64> samples;
};

struct ProductionQuerySuiteComparison final
{
  ProductionQuerySuiteTiming v8;
  ProductionQuerySuiteTiming v9;
};

bool executeSchemaQuery(QSqlDatabase& database, const QString& sql, QString* errorMessage)
{
  QSqlQuery query(database);
  if (!query.exec(sql))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = query.lastError().text();
    }
    return false;
  }
  return true;
}

bool createV8ProductionQueryFixture(QSqlDatabase& database, QString* errorMessage)
{
  const QStringList statements{
    QStringLiteral("PRAGMA auto_vacuum=INCREMENTAL"),
    QStringLiteral("PRAGMA journal_mode=DELETE"),
    QStringLiteral("PRAGMA synchronous=OFF"),
    QStringLiteral("PRAGMA temp_store=MEMORY"),
    QStringLiteral(
      "CREATE TABLE files("
      "path TEXT PRIMARY KEY,path_key TEXT NOT NULL,hash_hex TEXT NOT NULL,"
      "size_bytes INTEGER NOT NULL,media_type INTEGER NOT NULL,width INTEGER NOT NULL DEFAULT -1,"
      "height INTEGER NOT NULL DEFAULT -1,created_ms INTEGER NOT NULL DEFAULT 0,"
      "modified_ms INTEGER NOT NULL DEFAULT 0,accessed_ms INTEGER NOT NULL DEFAULT 0,"
      "oldest_touch_ms INTEGER NOT NULL DEFAULT 0,newest_touch_ms INTEGER NOT NULL DEFAULT 0,"
      "volume_serial INTEGER NOT NULL DEFAULT 0,file_id BLOB,"
      "change_time_100ns INTEGER NOT NULL DEFAULT 0,link_count INTEGER NOT NULL DEFAULT 0,"
      "reparse_tag INTEGER NOT NULL DEFAULT 0,last_seen_run INTEGER NOT NULL DEFAULT 0)"),
    QStringLiteral(
      "CREATE UNIQUE INDEX idx_files_path_key_unique ON files(path_key)"),
    QStringLiteral(
      "CREATE INDEX idx_files_cleanup_walk ON files(path_key,path,last_seen_run) "
      "WHERE path<>'' AND length(path_key)>0"),
    QStringLiteral(
      "CREATE INDEX idx_files_group ON files(hash_hex,size_bytes,media_type,width,height)"),
    QStringLiteral("CREATE INDEX idx_files_seen ON files(last_seen_run,media_type)"),
    QStringLiteral(
      "CREATE INDEX idx_files_physical_identity ON files(volume_serial,file_id) "
      "WHERE volume_serial<>0 AND file_id IS NOT NULL"),
    QStringLiteral(
      "CREATE INDEX idx_files_invalid_cache_rows ON files(path_key) WHERE path='' "
      "OR length(path_key)=0 OR size_bytes<0 OR media_type NOT IN (1,2) "
      "OR hash_hex IS NULL OR hash_hex='' OR length(hash_hex)<>64 "
      "OR hash_hex GLOB '*[^0-9A-Fa-f]*'"),
    QStringLiteral(
      "CREATE INDEX idx_files_group_active ON files(media_type,hash_hex,size_bytes,width,height) "
      "WHERE hash_hex<>''"),
    QStringLiteral(
      "CREATE INDEX idx_files_duplicate_group_load ON files("
      "media_type,hash_hex,size_bytes,width,height,last_seen_run) "
      "WHERE hash_hex<>'' AND path<>'' AND length(path_key)>0"),
    QStringLiteral(
      "CREATE INDEX idx_files_scope_duplicate_group_load ON files("
      "path_key,media_type,hash_hex,size_bytes,width,height,last_seen_run) "
      "WHERE hash_hex<>'' AND path<>'' AND length(path_key)>0"),
    QStringLiteral(
      "CREATE INDEX idx_files_duplicate_file_path_load ON files("
      "hash_hex,size_bytes,media_type,width,height,path) "
      "WHERE hash_hex<>'' AND path<>'' AND length(path_key)>0"),
    QStringLiteral(
      "CREATE TABLE cache_validation_file_state("
      "path_key TEXT PRIMARY KEY,volume_serial INTEGER NOT NULL DEFAULT 0,"
      "first_indexed_ms INTEGER NOT NULL DEFAULT 0,last_attempt_ms INTEGER NOT NULL DEFAULT 0,"
      "last_successful_ms INTEGER NOT NULL DEFAULT 0,last_manual_run_id INTEGER NOT NULL DEFAULT 0)"),
    QStringLiteral(
      "CREATE INDEX idx_cache_validation_file_state_unverified ON "
      "cache_validation_file_state(volume_serial,last_attempt_ms,first_indexed_ms,path_key) "
      "WHERE last_successful_ms=0"),
    QStringLiteral(
      "CREATE INDEX idx_cache_validation_file_state_verified ON "
      "cache_validation_file_state(volume_serial,last_successful_ms,first_indexed_ms,path_key) "
      "WHERE last_successful_ms>0"),
    QStringLiteral("PRAGMA user_version=8"),
  };
  for (const QString& statement : statements)
  {
    if (!executeSchemaQuery(database, statement, errorMessage))
    {
      return false;
    }
  }
  return true;
}

bool seedProductionQueryRows(
  QSqlDatabase& database, const bool v9, const int rowCount, QString* errorMessage)
{
  if (!database.transaction())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = database.lastError().text();
    }
    return false;
  }
  auto rollback = qScopeGuard([&] { static_cast<void>(database.rollback()); });
  QSqlQuery insert(database);
  const QString sql = v9
                        ? QStringLiteral(
                            "INSERT INTO files(file_id,dir_id,leaf_name,hash,size_bytes,media_type,"
                            "width,height,volume_serial,physical_file_id,last_seen_run,"
                            "discovery_session_id,first_indexed_ms,last_attempt_ms,"
                            "last_successful_ms,last_manual_run_id) "
                            "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)")
                        : QStringLiteral(
                            "INSERT INTO files(path,path_key,hash_hex,size_bytes,media_type,width,"
                            "height,volume_serial,file_id,last_seen_run) VALUES(?,?,?,?,?,?,?,?,?,?)");
  if (!insert.prepare(sql))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = insert.lastError().text();
    }
    return false;
  }

  struct RowData final
  {
    QString path;
    QString textPathKey;
    qint64 dirId = 0;
    QString leafName;
    QString hashHex;
    QByteArray hash;
    QByteArray physicalId;
  };
  QHash<QString, qint64> dirIdsByPath;
  QVector<RowData> rows;
  rows.reserve(rowCount);
  for (int row = 0; row < rowCount; ++row)
  {
    const QString path = QStringLiteral("C:/production-query-fixture/volume-%1/deep/branch-%2/"
                                        "asset-%3-original-camera-file.jpg")
                            .arg(row % 8, 2, 10, QLatin1Char('0'))
                            .arg(row % 64, 2, 10, QLatin1Char('0'))
                            .arg(row, 8, 10, QLatin1Char('0'));
    const QString textPathKey = path.toLower();
    const QByteArray hash = QCryptographicHash::hash(
      QByteArrayLiteral("production-query-hash-") + QByteArray::number(row % 257),
      QCryptographicHash::Sha256);
    qint64 dirId = 0;
    QString leafName;
    if (v9)
    {
      const auto split = dedup::splitCanonicalFilePath(QStringView(path));
      if (!split.has_value())
      {
        if (errorMessage != nullptr)
        {
          *errorMessage = QStringLiteral("Invalid fixture path.");
        }
        return false;
      }
      leafName = split->leafName;
      auto found = dirIdsByPath.constFind(split->dirPath);
      if (found != dirIdsByPath.cend())
      {
        dirId = found.value();
      }
      else
      {
        if (!dedup::ensureFileDirectoryId(
              database, split->dirPath, split->dirKey, &dirId, errorMessage))
        {
          return false;
        }
        dirIdsByPath.insert(split->dirPath, dirId);
      }
    }
    rows.push_back(RowData{
      path,
      textPathKey,
      dirId,
      leafName,
      QString::fromLatin1(hash.toHex()),
      hash,
      QByteArray(16, static_cast<char>(row % 97 + 1))});
  }

  for (int row = 0; row < rows.size(); ++row)
  {
    const RowData& value = rows.at(row);
    if (v9)
    {
      insert.bindValue(0, row + 1);
      insert.bindValue(1, value.dirId);
      insert.bindValue(2, value.leafName);
      insert.bindValue(3, value.hash);
      insert.bindValue(4, 4096 + row % 1'000'000);
      insert.bindValue(5, 1);
      insert.bindValue(6, -1);
      insert.bindValue(7, -1);
      insert.bindValue(8, row % 8 + 1);
      insert.bindValue(9, value.physicalId);
      insert.bindValue(10, 1);
      insert.bindValue(11, 1);
      insert.bindValue(12, 1'700'000'000'000LL + row);
      insert.bindValue(13, 1'700'000'001'000LL + row);
      insert.bindValue(14, row % 2 == 0 ? QVariant(0) : QVariant(1'700'000'002'000LL + row));
      insert.bindValue(15, 0);
    }
    else
    {
      insert.bindValue(0, value.path);
      insert.bindValue(1, value.textPathKey);
      insert.bindValue(2, value.hashHex);
      insert.bindValue(3, 4096 + row % 1'000'000);
      insert.bindValue(4, 1);
      insert.bindValue(5, -1);
      insert.bindValue(6, -1);
      insert.bindValue(7, row % 8 + 1);
      insert.bindValue(8, value.physicalId);
      insert.bindValue(9, 1);
    }
    if (!insert.exec())
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = insert.lastError().text();
      }
      return false;
    }
    insert.finish();
  }
  if (!database.commit())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = database.lastError().text();
    }
    return false;
  }
  rollback.dismiss();

  if (v9)
  {
    return true;
  }

  QSqlQuery state(database);
  const QString stateSql = QStringLiteral(
    "INSERT INTO cache_validation_file_state("
    "path_key,volume_serial,first_indexed_ms,last_attempt_ms,"
    "last_successful_ms,last_manual_run_id) VALUES(?,?,?,?,?,?)");
  if (!state.prepare(stateSql))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = state.lastError().text();
    }
    return false;
  }
  if (!database.transaction())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = database.lastError().text();
    }
    return false;
  }
  auto stateRollback = qScopeGuard([&] { static_cast<void>(database.rollback()); });
  for (int row = 0; row < rows.size(); ++row)
  {
    const RowData& value = rows.at(row);
    state.bindValue(0, value.textPathKey);
    state.bindValue(1, row % 8 + 1);
    state.bindValue(2, 1'700'000'000'000LL + row);
    state.bindValue(3, 1'700'000'001'000LL + row);
    state.bindValue(4, row % 2 == 0 ? QVariant(0) : QVariant(1'700'000'002'000LL + row));
    state.bindValue(5, 0);
    if (!state.exec())
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = state.lastError().text();
      }
      return false;
    }
    state.finish();
  }
  if (!database.commit())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = database.lastError().text();
    }
    return false;
  }
  stateRollback.dismiss();
  return true;
}

std::optional<ProductionQuerySuiteComparison> measureProductionQuerySuitePair(
  QSqlDatabase& v8Database,
  const QVector<QString>& v8Queries,
  QSqlDatabase& v9Database,
  const QVector<QString>& v9Queries,
  QString* errorMessage)
{
  const auto prepare = [&](QSqlDatabase& database, const QVector<QString>& queries) {
    QVector<QSqlQuery> prepared;
    prepared.reserve(queries.size());
    for (const QString& sql : queries)
    {
      QSqlQuery query(database);
      query.setForwardOnly(true);
      if (!query.prepare(sql))
      {
        if (errorMessage != nullptr)
        {
          *errorMessage = query.lastError().text() + QStringLiteral(" SQL=") + sql;
        }
        return std::optional<QVector<QSqlQuery>>{};
      }
      prepared.push_back(std::move(query));
    }
    return std::optional<QVector<QSqlQuery>>(std::move(prepared));
  };
  const auto v8Prepared = prepare(v8Database, v8Queries);
  const auto v9Prepared = prepare(v9Database, v9Queries);
  if (!v8Prepared.has_value() || !v9Prepared.has_value())
  {
    return std::nullopt;
  }
  QVector<QSqlQuery> v8 = std::move(*v8Prepared);
  QVector<QSqlQuery> v9 = std::move(*v9Prepared);

  const auto runSuite = [&](QVector<QSqlQuery>& prepared, const int rounds) -> std::optional<qint64> {
    QElapsedTimer timer;
    timer.start();
    for (int round = 0; round < rounds; ++round)
    {
      for (QSqlQuery& query : prepared)
      {
        if (!query.exec())
        {
          if (errorMessage != nullptr)
          {
            *errorMessage = query.lastError().text();
          }
          return std::nullopt;
        }
        while (query.next())
        {
          Q_UNUSED(query.value(0));
        }
        if (query.lastError().isValid())
        {
          if (errorMessage != nullptr)
          {
            *errorMessage = query.lastError().text();
          }
          return std::nullopt;
        }
        query.finish();
      }
    }
    return qMax<qint64>(1, timer.nsecsElapsed() / qMax(1, rounds));
  };

  for (int warmup = 0; warmup < 4; ++warmup)
  {
    if (!runSuite(v8, 8).has_value() || !runSuite(v9, 8).has_value())
    {
      return std::nullopt;
    }
  }

  ProductionQuerySuiteComparison result;
  constexpr int kSamples = 23;
  result.v8.samples.reserve(kSamples);
  result.v9.samples.reserve(kSamples);
  for (int sample = 0; sample < kSamples; ++sample)
  {
    const auto first = sample % 2 == 0 ? runSuite(v8, 32) : runSuite(v9, 32);
    const auto second = sample % 2 == 0 ? runSuite(v9, 32) : runSuite(v8, 32);
    if (!first.has_value() || !second.has_value())
    {
      return std::nullopt;
    }
    if (sample % 2 == 0)
    {
      result.v8.samples.push_back(*first);
      result.v9.samples.push_back(*second);
    }
    else
    {
      result.v9.samples.push_back(*first);
      result.v8.samples.push_back(*second);
    }
  }
  const auto setP95 = [](ProductionQuerySuiteTiming& timing) {
    std::ranges::sort(timing.samples);
    const qsizetype p95Rank = qMax<qsizetype>(1, (timing.samples.size() * 95 + 99) / 100);
    timing.p95Nanoseconds = timing.samples.at(qMin(timing.samples.size() - 1, p95Rank - 1));
  };
  setP95(result.v8);
  setP95(result.v9);
  return result;
}

// Name and owner of every results revision trigger on a never-swapped cache.
const QVector<QPair<QString, QString>>& expectedResultsRevisionTriggers()
{
  static const QVector<QPair<QString, QString>> triggers{
    {QStringLiteral("trg_results_revision_live_insert"), QStringLiteral("files")},
    {QStringLiteral("trg_results_revision_live_delete"), QStringLiteral("files")},
    {QStringLiteral("trg_results_revision_live_update"), QStringLiteral("files")},
    {QStringLiteral("trg_results_revision_publish_insert"), QStringLiteral("scan_publish_files")},
    {QStringLiteral("trg_results_revision_publish_delete"), QStringLiteral("scan_publish_files")},
    {QStringLiteral("trg_results_revision_publish_update"), QStringLiteral("scan_publish_files")},
    {QStringLiteral("trg_results_revision_run_insert"), QStringLiteral("scan_runs")},
    {QStringLiteral("trg_results_revision_run_delete"), QStringLiteral("scan_runs")},
    {QStringLiteral("trg_results_revision_run_update"), QStringLiteral("scan_runs")},
    {QStringLiteral("trg_results_revision_session_insert"), QStringLiteral("scan_discovery_sessions")},
    {QStringLiteral("trg_results_revision_session_delete"), QStringLiteral("scan_discovery_sessions")},
    {QStringLiteral("trg_results_revision_session_update"), QStringLiteral("scan_discovery_sessions")},
    {QStringLiteral("trg_results_revision_finding_insert"), QStringLiteral("cache_validation_findings")},
    {QStringLiteral("trg_results_revision_finding_delete"), QStringLiteral("cache_validation_findings")},
    {QStringLiteral("trg_results_revision_finding_update"), QStringLiteral("cache_validation_findings")}};
  return triggers;
}

int resultsRevisionTriggerCount(QSqlDatabase& database)
{
  return scalarInt(
    database,
    QStringLiteral(
      "SELECT COUNT(*) FROM sqlite_schema "
      "WHERE type='trigger' AND instr(lower(sql),'results_revision')>0"));
}

// Leaves a current cache without the results-revision objects.
bool dropResultsRevisionObjects(QSqlDatabase& database, QString* errorMessage)
{
  for (const auto& trigger : expectedResultsRevisionTriggers())
  {
    if (!executeSchemaQuery(
          database, QStringLiteral("DROP TRIGGER ") + trigger.first, errorMessage))
    {
      return false;
    }
  }
  return executeSchemaQuery(
    database, QStringLiteral("DROP TABLE results_revision"), errorMessage);
}

// One recoverable row in an unfinished, non-partial run: startup recovery moves it.
bool seedRecoverableUnfinishedRun(QSqlDatabase& database, const int runId, QString* errorMessage)
{
  qint64 dirId = 0;
  QString leafName;
  const QString path = QStringLiteral("C:/recover/%1.jpg").arg(runId);
  return executeSchemaQuery(
           database,
           QStringLiteral(
             "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode,is_partial) "
             "VALUES(%1,1,0,0,0)")
             .arg(runId),
           errorMessage)
         && dedup::ensureFileDirectoryForPath(database, path, &dirId, &leafName, errorMessage)
         && executeSchemaQuery(
           database,
           QStringLiteral(
             "INSERT INTO files(dir_id,leaf_name,hash,size_bytes,media_type,last_seen_run) "
             "VALUES(%1,'%2',zeroblob(32),10,1,%3)")
             .arg(dirId)
             .arg(leafName)
             .arg(runId),
           errorMessage);
}

// The summary build reads a WAL cache whose writer stays open,
// through a source opened like the query helper's.
struct SummaryBuildFixture final
{
  QTemporaryDir directory;
  QString cachePath;
  QString summaryFolder;
  std::optional<ScopedDatabase> writer;
  std::optional<ScopedDatabase> source;
};

// The cache's own key, so the sweeps prefix filter sees real separators.
QByteArray summaryTestPathKey(const QString& path)
{
  return dedup::binaryPathKeyForDatabase(QStringView(path)).value_or(path.toUtf8());
}

// file_id,path,customDirKey,hash,size_bytes,media_type,width,height,
// created_ms,modified_ms,last_seen_run,discovery_session_id
struct SummaryTestRow final
{
  qint64 fileId = 0;
  QString path;
  QByteArray customDirKey;
  QByteArray hash;
  qint64 sizeBytes = 0;
  int mediaType = 1;
  int width = -1;
  int height = -1;
  qint64 createdMs = 0;
  qint64 modifiedMs = 0;
  int lastSeenRun = 1;
  int discoverySessionId = 0;
};
using SummaryTestRows = QList<SummaryTestRow>;

bool openSummaryBuildFixture(SummaryBuildFixture& fixture, const bool swapped, QString* errorMessage)
{
  if (!fixture.directory.isValid())
  {
    *errorMessage = QStringLiteral("The temporary directory is unavailable.");
    return false;
  }
  fixture.cachePath = fixture.directory.filePath(QStringLiteral("cache.sqlite"));
  fixture.summaryFolder = fixture.directory.filePath(QStringLiteral("summaries"));
  if (!QDir().mkpath(fixture.summaryFolder))
  {
    *errorMessage = QStringLiteral("The summary folder could not be created.");
    return false;
  }
  fixture.writer.emplace(fixture.cachePath);
  QSqlDatabase& writer = fixture.writer->database;
  if (!writer.open())
  {
    *errorMessage = writer.lastError().text();
    return false;
  }
  if (!dedup::initializeEmptyDatabaseSchema(writer, errorMessage)
      || !executeSchemaQuery(writer, QStringLiteral("PRAGMA journal_mode=WAL"), errorMessage))
    return false;
  // ScanWorker's publication swap: the rows then live in the former staging table.
  const QStringList swap{
    QStringLiteral("BEGIN IMMEDIATE"),
    QStringLiteral("ALTER TABLE files RENAME TO files_swap_retired"),
    QStringLiteral("ALTER TABLE scan_publish_files RENAME TO files"),
    QStringLiteral("ALTER TABLE files_swap_retired RENAME TO scan_publish_files"),
    QStringLiteral("COMMIT")};
  for (const QString& statement : swapped ? swap : QStringList())
  {
    if (!executeSchemaQuery(writer, statement, errorMessage))
      return false;
  }
  // Run 1 finished, 2 unfinished, 3 finished partial; session 1 has open coverage.
  return executeSchemaQuery(
           writer,
           QStringLiteral(
             "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode,is_partial) "
             "VALUES(1,1,2,0,0),(2,1,0,0,0),(3,1,2,0,1)"),
           errorMessage)
         && executeSchemaQuery(
           writer,
           QStringLiteral(
             "INSERT INTO scan_discovery_sessions("
             "id,configuration_digest,generation,state,coverage_state,media_mode,created_ms,updated_ms) "
             "VALUES(1,zeroblob(32),1,0,0,0,1,1),(2,zeroblob(32),1,5,1,0,1,1)"),
           errorMessage);
}

bool openSummaryBuildSource(SummaryBuildFixture& fixture, const bool immutable, QString* errorMessage)
{
  fixture.source.emplace(QString());
  QSqlDatabase& source = fixture.source->database;
  source.setDatabaseName(
    QString::fromUtf8(QUrl::fromLocalFile(fixture.cachePath).toEncoded())
    + (immutable ? QStringLiteral("?mode=ro&immutable=1") : QStringLiteral("?mode=ro")));
  source.setConnectOptions(QStringLiteral("QSQLITE_OPEN_URI"));
  if (!source.open())
  {
    *errorMessage = source.lastError().text();
    return false;
  }
  return executeSchemaQuery(source, QStringLiteral("PRAGMA busy_timeout = 100"), errorMessage)
         && executeSchemaQuery(source, QStringLiteral("PRAGMA query_only = ON"), errorMessage);
}

bool insertSummaryTestRows(QSqlDatabase& database, const SummaryTestRows& rows, QString* errorMessage)
{
  if (!database.transaction())
  {
    *errorMessage = database.lastError().text();
    return false;
  }
  auto rollback = qScopeGuard([&] { static_cast<void>(database.rollback()); });
  QHash<QByteArray, qint64> dirIds;
  QSqlQuery insert(database);
  if (!insert.prepare(QStringLiteral(
        "INSERT INTO files(file_id,dir_id,leaf_name,hash,size_bytes,media_type,width,height,"
        "created_ms,modified_ms,accessed_ms,last_seen_run,discovery_session_id) "
        "VALUES(?,?,?,?,?,?,?,?,?,?,0,?,?)")))
  {
    *errorMessage = insert.lastError().text();
    return false;
  }
  for (const SummaryTestRow& row : rows)
  {
    const auto split = dedup::splitCanonicalFilePath(QStringView(row.path));
    if (!split.has_value())
    {
      *errorMessage = QStringLiteral("Invalid summary test row path: ") + row.path;
      return false;
    }
    const QByteArray effectiveKey =
      row.customDirKey.isEmpty() ? split->dirKey : row.customDirKey;
    qint64 dirId = dirIds.value(effectiveKey, 0);
    if (dirId <= 0)
    {
      if (!dedup::ensureFileDirectoryId(
            database, split->dirPath, effectiveKey, &dirId, errorMessage))
      {
        return false;
      }
      dirIds.insert(effectiveKey, dirId);
    }
    insert.bindValue(0, row.fileId);
    insert.bindValue(1, dirId);
    insert.bindValue(2, split->leafName);
    insert.bindValue(3, row.hash);
    insert.bindValue(4, row.sizeBytes);
    insert.bindValue(5, row.mediaType);
    insert.bindValue(6, row.width);
    insert.bindValue(7, row.height);
    insert.bindValue(8, row.createdMs);
    insert.bindValue(9, row.modifiedMs);
    insert.bindValue(10, row.lastSeenRun);
    insert.bindValue(11, row.discoverySessionId);
    if (!insert.exec())
    {
      *errorMessage = insert.lastError().text();
      return false;
    }
  }
  insert.finish();
  rollback.dismiss();
  if (!database.commit())
  {
    *errorMessage = database.lastError().text();
    return false;
  }
  return true;
}

// About 3000 rows on ids drawn from all of int64, plus the edge cases the summary must preserve.
SummaryTestRows randomSummaryTestRows(const quint32 seed)
{
  QRandomGenerator random(seed);
  constexpr qint64 kFirstId = std::numeric_limits<qint64>::min() + 1;
  constexpr qint64 kLastId = std::numeric_limits<qint64>::max();
  QSet<qint64> ids{kFirstId, kLastId, -5};
  const auto newId = [&]() {
    qint64 id = 0;
    do
      id = static_cast<qint64>(random.generate64());
    while (ids.contains(id));
    ids.insert(id);
    return id;
  };
  const auto hashFor = [seed](const int group) {
    return QCryptographicHash::hash(
      QByteArray::number(seed) + '-' + QByteArray::number(group), QCryptographicHash::Sha256);
  };
  const QStringList folders{
    QStringLiteral("c:/s0/a"), QStringLiteral("c:/s0/b"), QStringLiteral("c:/s0/ex"),
    QStringLiteral("c:/s1/keep"), QStringLiteral("c:/s1/gone"), QStringLiteral("d:/out")};
  const qint64 touches[] = {0, -7, 5, 5, 1000};
  SummaryTestRows rows;
  for (int group = 0; group < 600; ++group)
  {
    const QByteArray hash = hashFor(group);
    const qint64 size = random.bounded(1, 1 << 30);
    const int media = 1 + random.bounded(2);
    const int width = random.bounded(4) == 0 ? -1 : 640;
    // Every ninth signature has a single row.
    const int copies = group % 9 == 0 ? 1 : 2 + random.bounded(6);
    for (int copy = 0; copy < copies; ++copy)
    {
      const QString path = folders.at(random.bounded(static_cast<int>(folders.size())))
                           + QStringLiteral("/g%1-c%2.jpg").arg(group).arg(copy);
      // Rare rows: invalid hash, media 3, unfinished run, partial run, open or closed session.
      const int roll = random.bounded(40);
      rows << SummaryTestRow{newId(),
                             path,
                             {},
                             roll == 0 ? QByteArray("") : hash,
                             size,
                             roll == 1 ? 3 : media,
                             width,
                             480,
                             touches[random.bounded(5)],
                             touches[random.bounded(5)],
                             roll == 2 ? 2 : roll == 3 ? 3 : 1,
                             roll == 4 ? 1 : roll == 5 ? 2 : 0};
    }
  }
  const auto special = [&](const int group, const qint64 id, const QString& path,
                           const QByteArray& customDirKey, const int session = 0) {
    rows << SummaryTestRow{id, path, customDirKey, hashFor(1000 + group), qint64{4096} + group, 1,
                           640, 480, qint64{5}, qint64{5}, 1, session};
  };
  const auto textRow = [&](const int group, const qint64 id, const QString& path, const int session = 0) {
    special(group, id, path, {}, session);
  };
  const QString a = QStringLiteral("c:/s0/a/");
  // BINARY order puts X before x.
  textRow(1, newId(), a + QStringLiteral("x.jpg"));
  textRow(1, newId(), a + QStringLiteral("X.jpg"));
  // UTF-8 bytes put U+FF21 first; UTF-16 order would put U+1F600 first.
  const char32_t smile[] = {0x1F600};
  textRow(2, newId(), a + QString::fromUcs4(smile, 1) + QStringLiteral(".jpg"));
  textRow(2, newId(), a + QChar(0xFF21) + QStringLiteral(".jpg"));
  // Identical path text under two directory keys: a tie no MIN choice can expose.
  const QString tie = QStringLiteral("c:/s0/b/tie.jpg");
  textRow(3, newId(), tie);
  special(3, newId(), tie, summaryTestPathKey(QStringLiteral("c:/s0/b/")) + QByteArrayLiteral("\x01\x00"));
  textRow(3, newId(), QStringLiteral("c:/s0/b/zz.jpg"));
  textRow(4, newId(), QStringLiteral("c:/s0/b/blob.jpg"));
  textRow(4, newId(), QStringLiteral("c:/s0/b/text.jpg"));
  textRow(5, newId(), QStringLiteral("c:/s0/b/blob2.jpg"));
  textRow(5, newId(), QStringLiteral("c:/s0/b/blob1.jpg"));
  // A candidate whose filters leave one row: absent from every summary.
  textRow(6, newId(), a + QStringLiteral("lonely.jpg"));
  textRow(6, newId(), QStringLiteral("c:/s0/ex/hidden.jpg"));
  // The minimum path is on the highest id, another copy on the lowest.
  textRow(7, kFirstId, a + QStringLiteral("zz-first.jpg"));
  textRow(7, -5, a + QStringLiteral("mm-middle.jpg"));
  textRow(7, kLastId, a + QStringLiteral("00-min.jpg"));
  // An open session on one copy marks the whole group partial.
  textRow(8, newId(), a + QStringLiteral("p1.jpg"), 1);
  textRow(8, newId(), a + QStringLiteral("p2.jpg"));
  return rows;
}

bool seedRandomSummaryFixture(QSqlDatabase& writer, const quint32 seed, QString* errorMessage)
{
  const SummaryTestRows rows = randomSummaryTestRows(seed);
  if (!insertSummaryTestRows(writer, rows, errorMessage))
    return false;
  // Unresolved findings hide three rows; a resolved one hides nothing.
  QSqlQuery finding(writer);
  if (!finding.prepare(QStringLiteral(
        "INSERT INTO cache_validation_findings("
        "path_key,path,scope_path_key,scope_locator,reason,first_seen_ms,last_seen_ms,resolved_ms) "
        "VALUES(?,?,?,'C:/s0',1,1,1,?)")))
  {
    *errorMessage = finding.lastError().text();
    return false;
  }
  for (const int index : {10, 20, 30, 40})
  {
    const auto split = dedup::splitCanonicalFilePath(QStringView(rows.at(index).path));
    if (!split.has_value())
    {
      *errorMessage = QStringLiteral("Invalid finding fixture path.");
      return false;
    }
    const QString canonicalPath = split->dirPath + split->leafName;
    finding.bindValue(0, summaryTestPathKey(canonicalPath));
    finding.bindValue(1, canonicalPath);
    finding.bindValue(2, summaryTestPathKey(QStringLiteral("C:/s0")));
    finding.bindValue(3, index == 40 ? QVariant(qint64{9}) : QVariant());
    if (!finding.exec())
    {
      *errorMessage = finding.lastError().text();
      return false;
    }
  }
  // C:/s1 is unavailable except its nested, re-enabled keep folder.
  QSqlQuery sweeps(writer);
  if (!sweeps.prepare(QStringLiteral(
        "INSERT INTO cache_validation_sweeps(scope_path_key,scope_locator,availability) "
        "VALUES(?,'C:/s1',2),(?,'C:/s1/keep',1)")))
  {
    *errorMessage = sweeps.lastError().text();
    return false;
  }
  sweeps.bindValue(0, summaryTestPathKey(QStringLiteral("C:/s1")));
  sweeps.bindValue(1, summaryTestPathKey(QStringLiteral("C:/s1/keep")));
  if (!sweeps.exec())
  {
    *errorMessage = sweeps.lastError().text();
    return false;
  }
  return true;
}

const QStringList& summaryTestScopes()
{
  static const QStringList scopes{QStringLiteral("C:/s0"), QStringLiteral("C:/s1")};
  return scopes;
}

const QStringList& summaryTestExclusions()
{
  static const QStringList excluded{QStringLiteral("C:/s0/ex")};
  return excluded;
}

// Reserves the file like the query service, then builds through the production entry point.
bool buildSummaryForTest(
  QSqlDatabase& source, const QString& summaryPath, QString* errorMessage,
  const std::function<QString()>& cacheKey = {}, const std::atomic_bool* cancel = nullptr)
{
  QFile reservation(summaryPath);
  if (!reservation.open(QIODevice::WriteOnly | QIODevice::NewOnly))
  {
    *errorMessage = reservation.errorString();
    return false;
  }
  reservation.close();
  return DatabaseManager::buildDuplicateGroupsSummaryFromDatabase(
    source, summaryPath,
    cacheKey ? cacheKey : std::function<QString()>([]() { return QStringLiteral("summary-test-key"); }),
    dedup::MediaMode::Both, summaryTestScopes(), summaryTestExclusions(), errorMessage, cancel);
}

// Every row with each column's storage class, then the meta row and the index set.
QStringList summaryContents(const QString& summaryPath)
{
  QStringList contents;
  const QString name =
    QStringLiteral("summary_contents_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  {
    QSqlDatabase summary = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
    summary.setDatabaseName(summaryPath);
    summary.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
    if (!summary.open())
      contents << QStringLiteral("open failed: ") + summary.lastError().text();
    QString row;
    for (const QString& column :
         {QStringLiteral("hash"), QStringLiteral("size_bytes"), QStringLiteral("media_type"),
          QStringLiteral("width"), QStringLiteral("height"), QStringLiteral("copies"),
          QStringLiteral("total_size"), QStringLiteral("oldest_touch"), QStringLiteral("newest_touch"),
          QStringLiteral("sample_path"), QStringLiteral("contains_partial")})
      row += QStringLiteral("typeof(%1)||':'||quote(%1)||'|'||").arg(column);
    QSqlQuery query(summary);
    for (const QString& sql :
         {QStringLiteral("SELECT ") + row
            + QStringLiteral("'' FROM groups ORDER BY hash,size_bytes,media_type,width,height"),
          QStringLiteral(
            "SELECT 'meta '||quote(cache_key)||'|'||quote(total_count)||'|'||quote(view_key)||'|'"
            "||quote(db_revision) FROM summary_meta"),
          QStringLiteral("SELECT 'index '||name||':'||ifnull(sql,'') FROM sqlite_schema "
                         "WHERE type='index' ORDER BY name")})
    {
      if (!query.exec(sql))
        contents << QStringLiteral("query failed: ") + query.lastError().text();
      while (query.next())
        contents << query.value(0).toString();
    }
  }
  QSqlDatabase::removeDatabase(name);
  return contents;
}

std::optional<DatabaseManager::CacheValidationFileState>
loadCacheValidationFileState(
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
  DatabaseManager::CacheValidationFileState state;
  state.fileId = query.value(0).toLongLong();
  state.pathKey = pathKey;
  state.volumeSerial = dedup::unsignedIdentityValueFromSqlInteger(query.value(1).toLongLong());
  state.firstIndexedMs = query.value(2).toLongLong();
  state.lastAttemptMs = query.value(3).toLongLong();
  state.lastSuccessfulMs = query.value(4).toLongLong();
  state.lastManualRunId = query.value(5).toLongLong();
  return state;
}

}  // namespace

class DatabaseSchemaResetTests final : public QObject
{
  Q_OBJECT

private slots:
  void emptyDatabaseCreatesSchemaV7AndDurableFrontier();
  void pathUtilsSplitComposeAndRangeHelpers();
  void completionQueueDirectoryForeignKeyIndexSupportsCascades();
  void schemaV9EnablesIncrementalVacuumAndDropsUnusedValidationIndexes();
  void compactDiscoveryRowsUseAtLeastThirtyPercentLessSpaceThanV8();
  void productionQueryP95StaysWithinTenPercentOfV8Fixture();
  void productionQueryPlansUsePathKeyAndGroupIndexes();
  void trashValidationQueriesUseIndexesAtProductionBatchSizes();
  void startupMissingRunPreflightSeeksDistinctRuns();
  void legacyV9PhysicalLayoutRequiresResetWithoutMutation();
  void nonBaselineSchemaVersionsRequireConfirmedReset();
  void storageDiagnosticsToleratesOptionalDbstat();
  void storageDiagnosticsFailsClosedForNonRegularWalSidecar();
  void incrementalVacuumCapsPagesAndRejectsNonIncremental();
  void compactScanCacheRequiresConfirmationAndValidatesReplacement();
  void compactScanCacheUpgradesLegacyAutoVacuumMode();
  void compactScanCacheReclaimsWalDatabase();
  void compactScanCacheRejectsDroppedValidationTrigger();
  void compactScanCacheRejectsWrongPublicationIndexDefinition();
  void compactScanCacheRejectsIdenticallyCorruptedPublicationIndexes();
  void compactScanCacheRejectsIdenticallyCorruptedValidationTriggers();
  void compactScanCacheRejectsMalformedForeignKey();
  void interruptedRecoveryNeverInstallsNonIncrementalReplacement();
  void compactScanCacheRejectsInsufficientReserveAndUnfinishedTrash();
  void cacheValidationFileStateAndRunPersistence();
  void discoverySessionUniqueCheckedDefaultsUnknownForLegacyInsert();
  void cacheValidationPersistenceRollsBackAfterCommitBusy();
  void cacheValidationMetadataSurvivesVacuum();
  void cacheValidationRunExcludesHandledRowsAndCountsRemaining();
  void cacheValidationTargetCountAssignsOverlappingScopesOnce();
  void cacheValidationUnknownVolumeUsesLegacyLaneOncePerRun();
  void cacheValidationManualVolumeMismatchUsesSameEligibleSet();
  void cacheValidationUsesCanonicalCursorAndAtomicOutcomes();
  void cacheValidationExcludedReasonRoutesToExcludedPathKeysAndDeletesRow();
  void invalidCacheCleanupUsesPartialIndexAndRemainsBounded();
  void intrinsicProtectedSqlFilterUsesExactRootComponent();
  void intrinsicProtectedSqlFilterLegacyFallbackPreservesDuplicateGroupAggregate();
  void intrinsicProtectedSqlFilterFailsClosedForDotAliases();
  void intrinsicProtectedSqlFilterHidesOnlyCurrentApplicationDirectoryPrefix();
  void intrinsicProtectedSqlFilterHandlesVolumeGuidRoots();
  void intrinsicProtectedPruneUsesBoundedRowidPagesAndHonorsCancellation();
  void intrinsicProtectedPruneCompactedSpoolUsesCompositeCursor();
  void storageManifestRoutesCleanAndExistingInstalls();
  void storageManifestRelocationPhasesAreAtomicAndDeterministic();
  void storageManifestRejectsPhysicalSubstitutionAndUnboundPendingRecords();
  void storageManifestRejectsOversizedInputBeforeJsonMaterialization();
  void storageManifestSourceCleanupFailsClosedOnIdentityMismatch();
  void storageManifestClearsRelocationAfterSourceReactivation();
  void explicitDatabaseManagerPathRebindRequiresClosedConnection();
  void activeDatabaseRetainsIdentityLeaseAgainstPathReplacement();
  void activeDatabaseRejectsMultiplyLinkedLeafBeforeOpen();
  void directoryIssuePagesFilterExclusionsAndClearHistory();
  void directoryIssueFiltersIgnoreCaseOfNonAsciiNames_data();
  void directoryIssueFiltersIgnoreCaseOfNonAsciiNames();
  void cancelledDirectoryIssueHistoryClearRollsBackAtomically();
  void legacySchemaIsDetectedWithoutMutation();
  void physicalV7SchemaIsDetectedWithoutMutation();
  void resetRequiresExplicitConfirmation();
  void confirmedResetPreservesConfigurationAndTrashJournal();
  void detachedV8ResetPreservesOnlyTrashJournal();
  void detachedPhysicalV8ResetPreservesOnlyTrashJournal();
  void resetKeepsUnreadableCacheUnderAnotherName_data();
  void resetKeepsUnreadableCacheUnderAnotherName();
  void resetLeavesLockedCacheInPlace();
  void resetSetsDamagedCacheAsideDespiteUnfinishedTrash_data();
  void resetSetsDamagedCacheAsideDespiteUnfinishedTrash();
  void unreadableLeftoverDoesNotBlockResetOfReadableCache();
  void currentCacheResetRequiresConfirmationAndResetsCache();
  void activeTrashRecoveryRejectsReset();
  void resetRollbackPreservesUnrelatedCurrentOnIdentityMismatch();
  void resetFinalizationPreservesReplacedBackupOnIdentityMismatch();
  void interruptedResetRecoveryCoversEveryReplacementBoundary();
  void interruptedResetNeverDeletesOnlyInvalidDatabase_data();
  void interruptedResetNeverDeletesOnlyInvalidDatabase();
  void resultsRevisionObjectsCreatedForFreshDatabase();
  void resultsRevisionObjectsAddedToExistingCacheWithoutReset();
  void resultsRevisionEnsureIsIdempotentAndWritesNothing();
  void resultsRevisionRepairRotatesLineage_data();
  void resultsRevisionRepairRotatesLineage();
  void resultsRevisionEnsureFailureDoesNotBlockOpen();
  void resultsRevisionEnsureRunsBeforeIncompleteRunRecovery();
  void resultsRevisionSurvivesPublicationSwap();
  void resultsRevisionTriggersCoverStatementForms_data();
  void resultsRevisionTriggersCoverStatementForms();
  void groupsSummaryMatchesDirectAggregate_data();
  void groupsSummaryMatchesDirectAggregate();
  void groupsSummaryKeySharesRowSnapshot();
  void groupsSummaryCancelLeavesNoSummary();
  void retiredIndexesAreDroppedInBothOrientations();
  void initializeEmptyDatabaseSchemaCreatesIntrinsicProtectedPruneState();
  void loadCacheValidationScopeSummariesReadsFindingDetailFallback();
  void applyCacheValidationPreservesCompleteStateOnTransientOfflineAndAdvancesLastStartedOnNewPass();
  void applyCacheValidationSkipsConcurrentlyDeletedUnresolvedFindingRow();
  void cacheValidationReportsReadErrorInsideAPage();
};

void DatabaseSchemaResetTests::storageManifestRoutesCleanAndExistingInstalls()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());

  const QString cleanRoaming = directory.filePath(QStringLiteral("clean/roaming"));
  const QString cleanLocal = directory.filePath(QStringLiteral("clean/local"));
  QVERIFY(QDir().mkpath(cleanRoaming));
  QVERIFY(QDir().mkpath(cleanLocal));
  auto clean = dedup::DatabaseStorageManifest::resolve({cleanRoaming, cleanLocal});
  if (!clean) QFAIL(qPrintable(clean.error()));
  QCOMPARE(
    clean->databasePath, QDir(cleanLocal).filePath(QStringLiteral("dedup_cache_safe.sqlite")));
  QCOMPARE(clean->databasePath, clean->defaultDatabasePath);
  QVERIFY(QFileInfo::exists(clean->manifestPath));
  QCOMPARE(clean->footprintBytes, qint64{0});

  QFile database(clean->databasePath);
  QVERIFY(database.open(QIODevice::WriteOnly));
  QCOMPARE(database.write(QByteArray(11, 'd')), qint64{11});
  database.close();
  QFile wal(clean->databasePath + QStringLiteral("-wal"));
  QVERIFY(wal.open(QIODevice::WriteOnly));
  QCOMPARE(wal.write(QByteArray(17, 'w')), qint64{17});
  wal.close();
  auto cleanReloaded = dedup::DatabaseStorageManifest::resolve({cleanRoaming, cleanLocal});
  if (!cleanReloaded) QFAIL(qPrintable(cleanReloaded.error()));
  QCOMPARE(cleanReloaded->footprintBytes, qint64{28});

  const QString existingRoaming = directory.filePath(QStringLiteral("existing/roaming"));
  const QString existingLocal = directory.filePath(QStringLiteral("existing/local"));
  QVERIFY(QDir().mkpath(existingRoaming));
  QVERIFY(QDir().mkpath(existingLocal));
  // A Roaming database is never adopted without a manifest that selects it. It is never silently
  // abandoned either, because it may hold the only Recycle Bin recovery journal. Resolution fails
  // and records no manifest, so the user must choose the database explicitly.
  const QString roamingDatabasePath =
    QDir(existingRoaming).filePath(QStringLiteral("dedup_cache_safe.sqlite"));
  QFile roamingDatabase(roamingDatabasePath);
  QVERIFY(roamingDatabase.open(QIODevice::WriteOnly));
  QCOMPARE(roamingDatabase.write("roaming"), qint64{7});
  roamingDatabase.close();
  const auto existing = dedup::DatabaseStorageManifest::resolve({existingRoaming, existingLocal});
  QVERIFY(!existing.has_value());
  QVERIFY2(
    existing.error().contains(QStringLiteral("no storage manifest selects it")),
    qPrintable(existing.error()));
  QVERIFY(!QFileInfo::exists(
    QDir(existingLocal).filePath(QFileInfo(clean->manifestPath).fileName())));
  QVERIFY(!QFileInfo::exists(
    QDir(existingLocal).filePath(QStringLiteral("dedup_cache_safe.sqlite"))));
  QCOMPARE(fileHash(roamingDatabasePath), QCryptographicHash::hash(
    QByteArrayLiteral("roaming"), QCryptographicHash::Sha256));

  QFile corrupt(clean->manifestPath);
  QVERIFY(corrupt.open(QIODevice::WriteOnly | QIODevice::Truncate));
  QCOMPARE(corrupt.write("{not-json"), qint64{9});
  corrupt.close();
  const auto rejected = dedup::DatabaseStorageManifest::resolve({cleanRoaming, cleanLocal});
  QVERIFY(!rejected.has_value());
  QVERIFY(rejected.error().contains(QStringLiteral("valid JSON")));
}

void DatabaseSchemaResetTests::storageManifestRejectsOversizedInputBeforeJsonMaterialization()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString roaming = directory.filePath(QStringLiteral("roaming"));
  const QString local = directory.filePath(QStringLiteral("local"));
  QVERIFY(QDir().mkpath(roaming));
  QVERIFY(QDir().mkpath(local));

  auto initial = dedup::DatabaseStorageManifest::resolve({roaming, local});
  if (!initial)
  {
    QFAIL(qPrintable(initial.error()));
  }
  QFile oversized(initial->manifestPath);
  QVERIFY(oversized.open(QIODevice::WriteOnly | QIODevice::Truncate));
  const QByteArray payload(1024 * 1024 + 1, 'x');
  QCOMPARE(oversized.write(payload), static_cast<qint64>(payload.size()));
  oversized.close();

  const auto rejected = dedup::DatabaseStorageManifest::resolve({roaming, local});
  QVERIFY(!rejected.has_value());
  QVERIFY(rejected.error().contains(QStringLiteral("bounded size"), Qt::CaseInsensitive));
}

void DatabaseSchemaResetTests::storageManifestRelocationPhasesAreAtomicAndDeterministic()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString roaming = directory.filePath(QStringLiteral("roaming"));
  const QString local = directory.filePath(QStringLiteral("local"));
  const QString destinationDirectory = directory.filePath(QStringLiteral("destination"));
  QVERIFY(QDir().mkpath(roaming));
  QVERIFY(QDir().mkpath(local));
  QVERIFY(QDir().mkpath(destinationDirectory));

  auto location = dedup::DatabaseStorageManifest::resolve({roaming, local});
  if (!location) QFAIL(qPrintable(location.error()));
  const QString sourceDatabasePath = location->databasePath;
  QFile source(sourceDatabasePath);
  QVERIFY(source.open(QIODevice::WriteOnly | QIODevice::NewOnly));
  QCOMPARE(source.write(QByteArrayLiteral("source database")), qint64{15});
  source.close();
  dedup::PendingDatabaseRelocation pending;
  pending.operationId = QStringLiteral("relocation-1");
  pending.sourceDatabasePath = location->databasePath;
  pending.destinationDatabasePath =
    QDir(destinationDirectory).filePath(QStringLiteral("dedup_cache_safe.sqlite"));
  pending.temporaryDatabasePath =
    QDir(destinationDirectory).filePath(QStringLiteral("dedup_cache_safe.sqlite.relocating-1"));

  location = dedup::DatabaseStorageManifest::beginRelocation(*location, pending);
  if (!location) QFAIL(qPrintable(location.error()));
  QVERIFY(location->pendingRelocation.has_value());
  QVERIFY(location->pendingRelocation->sourceDatabaseIdentity.has_value());
  QVERIFY(location->pendingRelocation->sourceParentIdentity.has_value());
  QVERIFY(location->pendingRelocation->destinationParentIdentity.has_value());
  QCOMPARE(location->pendingRelocation->phase, dedup::DatabaseRelocationPhase::Copying);
  QCOMPARE(
    location->pendingRecoveryAction,
    dedup::DatabaseRelocationRecoveryAction::RemoveIncompleteTemporaryAndRetry);

  auto staleAdvance =
    dedup::DatabaseStorageManifest::markDestinationPublished(*location, QStringLiteral("wrong"));
  QVERIFY(!staleAdvance.has_value());
  const auto prematurePublished =
    dedup::DatabaseStorageManifest::markDestinationPublished(*location, pending.operationId);
  QVERIFY(!prematurePublished.has_value());
  QFile prepared(pending.temporaryDatabasePath);
  QVERIFY(prepared.open(QIODevice::WriteOnly | QIODevice::NewOnly));
  QCOMPARE(prepared.write(QByteArrayLiteral("prepared database")), qint64{17});
  prepared.close();
  location = dedup::DatabaseStorageManifest::markCopyReady(*location, pending.operationId);
  if (!location) QFAIL(qPrintable(location.error()));
  QVERIFY(location->pendingRelocation->preparedDatabaseIdentity.has_value());
  QCOMPARE(location->pendingRelocation->phase, dedup::DatabaseRelocationPhase::CopyReady);
  QCOMPARE(
    location->pendingRecoveryAction,
    dedup::DatabaseRelocationRecoveryAction::ResumeDestinationPublication);
  QVERIFY(QFile::rename(pending.temporaryDatabasePath, pending.destinationDatabasePath));
  location =
    dedup::DatabaseStorageManifest::markDestinationPublished(*location, pending.operationId);
  if (!location) QFAIL(qPrintable(location.error()));
  QVERIFY(location->pendingRelocation->publishedDatabaseIdentity.has_value());
  QCOMPARE(
    location->pendingRecoveryAction,
    dedup::DatabaseRelocationRecoveryAction::ResumeDestinationActivation);
  const auto unsafeClear =
    dedup::DatabaseStorageManifest::clearPendingRelocation(*location, pending.operationId);
  QVERIFY(!unsafeClear.has_value());

  location = dedup::DatabaseStorageManifest::activateDestination(*location, pending.operationId);
  if (!location) QFAIL(qPrintable(location.error()));
  QCOMPARE(location->databasePath, pending.destinationDatabasePath);
  QCOMPARE(
    location->pendingRecoveryAction, dedup::DatabaseRelocationRecoveryAction::FinishSourceCleanup);

  const auto wrongRollback = dedup::DatabaseStorageManifest::reactivateSourceAfterActivationFailure(
    *location, QStringLiteral("wrong"));
  QVERIFY(!wrongRollback.has_value());
  QCOMPARE(location->databasePath, pending.destinationDatabasePath);
  location = dedup::DatabaseStorageManifest::reactivateSourceAfterActivationFailure(
    *location, pending.operationId);
  if (!location) QFAIL(qPrintable(location.error()));
  QCOMPARE(location->databasePath, sourceDatabasePath);
  QCOMPARE(
    location->pendingRelocation->phase,
    dedup::DatabaseRelocationPhase::SourceReactivatedAfterActivationFailure);
  QCOMPARE(
    location->pendingRecoveryAction,
    dedup::DatabaseRelocationRecoveryAction::ResolveDestinationActivationFailure);

  auto reloaded = dedup::DatabaseStorageManifest::resolve({roaming, local});
  if (!reloaded) QFAIL(qPrintable(reloaded.error()));
  QCOMPARE(reloaded->databasePath, sourceDatabasePath);
  QCOMPARE(
    reloaded->pendingRelocation->phase,
    dedup::DatabaseRelocationPhase::SourceReactivatedAfterActivationFailure);
  reloaded = dedup::DatabaseStorageManifest::activateDestination(*reloaded, pending.operationId);
  if (!reloaded) QFAIL(qPrintable(reloaded.error()));
  QCOMPARE(reloaded->databasePath, pending.destinationDatabasePath);
  reloaded = dedup::DatabaseStorageManifest::clearPendingRelocation(*reloaded, pending.operationId);
  if (!reloaded) QFAIL(qPrintable(reloaded.error()));
  QVERIFY(!reloaded->pendingRelocation.has_value());
  QCOMPARE(reloaded->pendingRecoveryAction, dedup::DatabaseRelocationRecoveryAction::None);
}

void DatabaseSchemaResetTests::
  storageManifestRejectsPhysicalSubstitutionAndUnboundPendingRecords()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString roaming = directory.filePath(QStringLiteral("roaming"));
  const QString local = directory.filePath(QStringLiteral("local"));
  const QString destinationDirectory = directory.filePath(QStringLiteral("destination"));
  QVERIFY(QDir().mkpath(roaming));
  QVERIFY(QDir().mkpath(local));
  QVERIFY(QDir().mkpath(destinationDirectory));

  auto location = dedup::DatabaseStorageManifest::resolve({roaming, local});
  if (!location) QFAIL(qPrintable(location.error()));
  QFile source(location->databasePath);
  QVERIFY(source.open(QIODevice::WriteOnly | QIODevice::NewOnly));
  QCOMPARE(source.write(QByteArrayLiteral("original")), qint64{8});
  source.close();

  dedup::PendingDatabaseRelocation pending;
  pending.operationId = QStringLiteral("identity-substitution");
  pending.sourceDatabasePath = location->databasePath;
  pending.destinationDatabasePath =
    QDir(destinationDirectory).filePath(QStringLiteral("dedup_cache_safe.sqlite"));
  pending.temporaryDatabasePath =
    QDir(destinationDirectory).filePath(QStringLiteral("dedup_cache_safe.sqlite.relocating-id"));
  location = dedup::DatabaseStorageManifest::beginRelocation(*location, pending);
  if (!location) QFAIL(qPrintable(location.error()));

  const QString displacedSource = location->databasePath + QStringLiteral(".displaced");
  QVERIFY(QFile::rename(location->databasePath, displacedSource));
  QFile replacement(location->databasePath);
  QVERIFY(replacement.open(QIODevice::WriteOnly | QIODevice::NewOnly));
  QCOMPARE(replacement.write(QByteArrayLiteral("original")), qint64{8});
  replacement.close();
  QFile prepared(pending.temporaryDatabasePath);
  QVERIFY(prepared.open(QIODevice::WriteOnly | QIODevice::NewOnly));
  QCOMPARE(prepared.write(QByteArrayLiteral("prepared")), qint64{8});
  prepared.close();
  const auto rejected =
    dedup::DatabaseStorageManifest::markCopyReady(*location, pending.operationId);
  QVERIFY(!rejected.has_value());
  QVERIFY(rejected.error().contains(QStringLiteral("different physical object")));
  location =
    dedup::DatabaseStorageManifest::clearPendingRelocation(*location, pending.operationId);
  if (!location) QFAIL(qPrintable(location.error()));

  // A pending record without saved identities is rejected.
  QFile manifest(location->manifestPath);
  QVERIFY(manifest.open(QIODevice::WriteOnly | QIODevice::Truncate));
  const QByteArray unboundJson =
    QStringLiteral(
      R"({"version":1,"activeDatabasePath":"%1","pendingRelocation":{"operationId":"unbound-pending","sourceDatabasePath":"%1","destinationDatabasePath":"%2","temporaryDatabasePath":"%3","phase":"copying"}})")
      .arg(
        location->databasePath,
        QDir(destinationDirectory).filePath(QStringLiteral("dedup_cache_safe.sqlite")),
        QDir(destinationDirectory).filePath(QStringLiteral("dedup_cache_safe.sqlite.unbound-temp")))
      .toUtf8();
  QCOMPARE(manifest.write(unboundJson), static_cast<qint64>(unboundJson.size()));
  manifest.close();
  const auto unbound = dedup::DatabaseStorageManifest::resolve({roaming, local});
  QVERIFY(!unbound.has_value());
  QVERIFY2(unbound.error().contains(QStringLiteral("identity")), qPrintable(unbound.error()));
}

void DatabaseSchemaResetTests::storageManifestSourceCleanupFailsClosedOnIdentityMismatch()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString roaming = directory.filePath(QStringLiteral("roaming"));
  const QString local = directory.filePath(QStringLiteral("local"));
  const QString destinationDirectory = directory.filePath(QStringLiteral("destination"));
  QVERIFY(QDir().mkpath(roaming));
  QVERIFY(QDir().mkpath(local));
  QVERIFY(QDir().mkpath(destinationDirectory));
  auto location = dedup::DatabaseStorageManifest::resolve({roaming, local});
  if (!location) QFAIL(qPrintable(location.error()));
  QFile source(location->databasePath);
  QVERIFY(source.open(QIODevice::WriteOnly | QIODevice::NewOnly));
  QCOMPARE(source.write(QByteArrayLiteral("source")), qint64{6});
  source.close();

  dedup::PendingDatabaseRelocation pending;
  pending.operationId = QStringLiteral("cleanup-identity");
  pending.sourceDatabasePath = location->databasePath;
  pending.destinationDatabasePath =
    QDir(destinationDirectory).filePath(QStringLiteral("dedup_cache_safe.sqlite"));
  pending.temporaryDatabasePath =
    QDir(destinationDirectory).filePath(QStringLiteral("dedup_cache_safe.sqlite.relocating-clean"));
  location = dedup::DatabaseStorageManifest::beginRelocation(*location, pending);
  if (!location) QFAIL(qPrintable(location.error()));
  QVERIFY(QFile::copy(location->databasePath, pending.temporaryDatabasePath));
  location = dedup::DatabaseStorageManifest::markCopyReady(*location, pending.operationId);
  if (!location) QFAIL(qPrintable(location.error()));
  QVERIFY(QFile::rename(pending.temporaryDatabasePath, pending.destinationDatabasePath));
  location =
    dedup::DatabaseStorageManifest::markDestinationPublished(*location, pending.operationId);
  if (!location) QFAIL(qPrintable(location.error()));
  location = dedup::DatabaseStorageManifest::activateDestination(*location, pending.operationId);
  if (!location) QFAIL(qPrintable(location.error()));
  auto cleanup =
    dedup::DatabaseStorageManifest::validateSourceCleanup(*location, pending.operationId);
  if (!cleanup) QFAIL(qPrintable(cleanup.error()));

  const QString original = pending.sourceDatabasePath + QStringLiteral(".original");
  QVERIFY(QFile::rename(pending.sourceDatabasePath, original));
  QVERIFY(QFile::copy(original, pending.sourceDatabasePath));
  cleanup = dedup::DatabaseStorageManifest::validateSourceCleanup(*location, pending.operationId);
  QVERIFY(!cleanup.has_value());
  QVERIFY(cleanup.error().contains(QStringLiteral("different physical object")));
  QVERIFY(QFileInfo::exists(pending.sourceDatabasePath));
  QVERIFY(QFileInfo::exists(original));
}

void DatabaseSchemaResetTests::storageManifestClearsRelocationAfterSourceReactivation()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const dedup::DatabaseStorageRoots roots{
    directory.filePath(QStringLiteral("roaming")), directory.filePath(QStringLiteral("local"))};
  const QString destinationDirectory = directory.filePath(QStringLiteral("destination"));
  for (const QString& path :
       {roots.roamingAppDataDirectory, roots.localAppDataDirectory, destinationDirectory})
    QVERIFY(QDir().mkpath(path));

  auto location = dedup::DatabaseStorageManifest::resolve(roots);
  if (!location) QFAIL(qPrintable(location.error()));
  const QString sourcePath = location->databasePath;
  QFile source(sourcePath);
  QVERIFY(source.open(QIODevice::WriteOnly | QIODevice::NewOnly));
  QCOMPARE(source.write("source"), qint64{6});
  source.close();

  dedup::PendingDatabaseRelocation pending;
  pending.operationId = QStringLiteral("reactivated");
  pending.sourceDatabasePath = sourcePath;
  pending.destinationDatabasePath =
    QDir(destinationDirectory).filePath(QStringLiteral("dedup_cache_safe.sqlite"));
  pending.temporaryDatabasePath =
    pending.destinationDatabasePath + QStringLiteral(".relocation-reactivated.tmp");
  pending.intent = dedup::DatabaseRelocationIntent::UseExisting;
  pending.intentRecorded = true;
  QVERIFY(QFile::copy(sourcePath, pending.destinationDatabasePath));
  location = dedup::DatabaseStorageManifest::beginRelocation(*location, pending);
  if (!location) QFAIL(qPrintable(location.error()));
  for (const auto advance :
       {&dedup::DatabaseStorageManifest::markCopyReady,
        &dedup::DatabaseStorageManifest::markDestinationPublished,
        &dedup::DatabaseStorageManifest::activateDestination,
        &dedup::DatabaseStorageManifest::reactivateSourceAfterActivationFailure})
  {
    location = advance(*location, pending.operationId);
    if (!location) QFAIL(qPrintable(location.error()));
  }

  const auto cleanup =
    dedup::DatabaseStorageManifest::validateTemporaryCleanup(*location, pending.operationId);
  QVERIFY2(cleanup.has_value(), cleanup ? "" : qPrintable(cleanup.error()));
  location = dedup::DatabaseStorageManifest::clearPendingRelocation(*location, pending.operationId);
  if (!location) QFAIL(qPrintable(location.error()));
  QCOMPARE(location->databasePath, sourcePath);
  QCOMPARE(location->inactiveBackupDatabasePath, QString());

  pending.operationId = QStringLiteral("next");
  pending.temporaryDatabasePath =
    pending.destinationDatabasePath + QStringLiteral(".relocation-next.tmp");
  location = dedup::DatabaseStorageManifest::beginRelocation(*location, pending);
  if (!location) QFAIL(qPrintable(location.error()));
}

void DatabaseSchemaResetTests::explicitDatabaseManagerPathRebindRequiresClosedConnection()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString firstPath = directory.filePath(QStringLiteral("first.sqlite"));
  const QString secondPath = directory.filePath(QStringLiteral("second.sqlite"));
  DatabaseManager manager(firstPath);
  QCOMPARE(manager.databasePath(), firstPath);
  QString error;
  QVERIFY2(manager.initialize(&error), qPrintable(error));
  QVERIFY(!manager.rebindDatabasePath(secondPath, &error));
  QVERIFY(error.contains(QStringLiteral("closed")));
  QCOMPARE(manager.databasePath(), firstPath);
  manager.close();
  QVERIFY2(manager.rebindDatabasePath(secondPath, &error), qPrintable(error));
  QCOMPARE(manager.databasePath(), secondPath);
  QVERIFY2(manager.initialize(&error), qPrintable(error));
  QCOMPARE(
    manager.databaseFootprintBytes(),
    dedup::DatabaseStorageManifest::databaseFootprintBytes(secondPath));
  QVERIFY(QFileInfo::exists(firstPath));
  QVERIFY(QFileInfo::exists(secondPath));
}

void DatabaseSchemaResetTests::activeDatabaseRetainsIdentityLeaseAgainstPathReplacement()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString databasePath = directory.filePath(QStringLiteral("active.sqlite"));
  const QString movedPath = directory.filePath(QStringLiteral("active-moved.sqlite"));
  DatabaseManager manager(databasePath);
  QString error;
  QVERIFY2(manager.initialize(&error), qPrintable(error));

  // A validated QSQLITE connection holds the same file and parent namespace while it is open, so
  // replacing the file by path is refused.
  QVERIFY(!QFile::rename(databasePath, movedPath));
  QVERIFY(QFileInfo::exists(databasePath));
  QVERIFY(!QFileInfo::exists(movedPath));
  manager.close();
}

void DatabaseSchemaResetTests::activeDatabaseRejectsMultiplyLinkedLeafBeforeOpen()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString databasePath = directory.filePath(QStringLiteral("multiply-linked.sqlite"));
  const QString hardLinkPath = directory.filePath(QStringLiteral("multiply-linked-alias.sqlite"));
  {
    QFile seed(databasePath);
    QVERIFY(seed.open(QIODevice::WriteOnly));
    QVERIFY(seed.write(QByteArrayLiteral("not a database")) > 0);
  }
  QVERIFY(CreateHardLinkW(
             reinterpret_cast<LPCWSTR>(hardLinkPath.utf16()),
             reinterpret_cast<LPCWSTR>(databasePath.utf16()),
             nullptr)
          != FALSE);

  DatabaseManager manager(databasePath);
  QString error;
  QVERIFY(!manager.initialize(&error));
  QVERIFY2(
    error.contains(QStringLiteral("multiply linked"), Qt::CaseInsensitive), qPrintable(error));

  // The rejected connection must not keep a delete/rename lease, and the caller must still be able
  // to recover the original object by its own identity.
  const QString movedPath = directory.filePath(QStringLiteral("multiply-linked-moved.sqlite"));
  QVERIFY(QFile::rename(databasePath, movedPath));
  QVERIFY(QFileInfo::exists(hardLinkPath));
}

// PHASE3-TEMP: removed before hand-off.
void DatabaseSchemaResetTests::emptyDatabaseCreatesSchemaV7AndDurableFrontier()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  ScopedDatabase database(directory.filePath(QStringLiteral("fresh.sqlite")));
  QVERIFY(database.database.open());
  QString error;
  QVERIFY2(
    dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));
  QCOMPARE(
    scalarInt(database.database, QStringLiteral("PRAGMA user_version")),
    dedup::kCurrentDatabaseSchemaVersion);

  QSqlQuery fileColumns(database.database);
  QVERIFY2(fileColumns.exec(QStringLiteral("PRAGMA table_info(files)")),
           qPrintable(fileColumns.lastError().text()));
  QHash<QString, QVariantList> columns;
  while (fileColumns.next())
  {
    columns.insert(
      fileColumns.value(1).toString(),
      QVariantList{fileColumns.value(2), fileColumns.value(3), fileColumns.value(5)});
  }
  QCOMPARE(columns.value(QStringLiteral("file_id")).at(0).toString().toUpper(),
           QStringLiteral("INTEGER"));
  QCOMPARE(columns.value(QStringLiteral("file_id")).at(2).toInt(), 1);
  QCOMPARE(columns.value(QStringLiteral("dir_id")).at(0).toString().toUpper(),
           QStringLiteral("INTEGER"));
  QCOMPARE(columns.value(QStringLiteral("leaf_name")).at(0).toString().toUpper(),
           QStringLiteral("TEXT"));
  QCOMPARE(columns.value(QStringLiteral("hash")).at(0).toString().toUpper(),
           QStringLiteral("BLOB"));
  QCOMPARE(columns.value(QStringLiteral("physical_file_id")).at(0).toString().toUpper(),
           QStringLiteral("BLOB"));
  QVERIFY(!columns.contains(QStringLiteral("hash_hex")));
  QVERIFY(!columns.contains(QStringLiteral("path")));
  QVERIFY(!columns.contains(QStringLiteral("path_key")));
  QVERIFY(!columns.contains(QStringLiteral("oldest_touch_ms")));
  QVERIFY(!columns.contains(QStringLiteral("newest_touch_ms")));
  QVERIFY(columns.contains(QStringLiteral("first_indexed_ms")));
  QVERIFY(columns.contains(QStringLiteral("last_attempt_ms")));
  QVERIFY(columns.contains(QStringLiteral("last_successful_ms")));
  QVERIFY(columns.contains(QStringLiteral("last_manual_run_id")));

  QSqlQuery dirColumns(database.database);
  QVERIFY2(dirColumns.exec(QStringLiteral("PRAGMA table_info(file_directories)")),
           qPrintable(dirColumns.lastError().text()));
  QSet<QString> dirColumnNames;
  while (dirColumns.next())
  {
    dirColumnNames.insert(dirColumns.value(1).toString());
  }
  QVERIFY(dirColumnNames.contains(QStringLiteral("dir_id")));
  QVERIFY(dirColumnNames.contains(QStringLiteral("dir_path")));
  QVERIFY(dirColumnNames.contains(QStringLiteral("dir_key")));
  QCOMPARE(
    scalarInt(
      database.database,
      QStringLiteral(
        "SELECT COUNT(*) FROM sqlite_schema WHERE type='table' "
        "AND name='cache_validation_file_state'")),
    0);

  qint64 dirId = 0;
  QString leafName;
  QVERIFY2(
    dedup::ensureFileDirectoryForPath(
      database.database, QStringLiteral("C:/a.jpg"), &dirId, &leafName, &error),
    qPrintable(error));
  QVERIFY(dirId > 0);
  QCOMPARE(leafName, QStringLiteral("a.jpg"));
  const QByteArray digest(32, static_cast<char>(0xA5));
  const QByteArray physicalId(16, static_cast<char>(0x5A));
  QSqlQuery insert(database.database);
  QVERIFY2(insert.prepare(QStringLiteral(
             "INSERT INTO files(dir_id,leaf_name,hash,size_bytes,media_type,physical_file_id) "
             "VALUES(?,?,?,?,?,?)")),
           qPrintable(insert.lastError().text()));
  insert.addBindValue(dirId);
  insert.addBindValue(leafName);
  insert.addBindValue(digest);
  insert.addBindValue(qint64{1});
  insert.addBindValue(1);
  insert.addBindValue(physicalId);
  QVERIFY2(insert.exec(), qPrintable(insert.lastError().text()));
  const qint64 canonicalFileId = insert.lastInsertId().toLongLong();
  QVERIFY(canonicalFileId > 0);

  QSqlQuery binary(database.database);
  QVERIFY2(binary.prepare(QStringLiteral(
             "SELECT file_id,typeof(hash),length(hash),hash,physical_file_id "
             "FROM files WHERE dir_id=? AND leaf_name=?")),
           qPrintable(binary.lastError().text()));
  binary.addBindValue(dirId);
  binary.addBindValue(leafName);
  QVERIFY2(binary.exec(), qPrintable(binary.lastError().text()));
  QVERIFY(binary.next());
  QCOMPARE(binary.value(0).toLongLong(), canonicalFileId);
  QCOMPARE(binary.value(1).toString(), QStringLiteral("blob"));
  QCOMPARE(binary.value(2).toInt(), 32);
  QCOMPARE(binary.value(3).toByteArray(), digest);
  QCOMPARE(binary.value(4).toByteArray(), physicalId);

  bool resetRequired = true;
  int sourceVersion = 0;
  resetRequired =
    dedup::databaseSchemaRequiresCleanReset(database.database, &sourceVersion, &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QVERIFY(!resetRequired);
  QCOMPARE(sourceVersion, dedup::kCurrentDatabaseSchemaVersion);

  const QStringList tables{
     QStringLiteral("scan_discovery_sessions"),
     QStringLiteral("scan_discovery_gc_cursor"),
     QStringLiteral("scan_discovery_membership_prefixes"),
     QStringLiteral("scan_discovery_candidate_membership"),
     QStringLiteral("scan_discovery_scopes"),
    QStringLiteral("scan_discovery_volumes"),
    QStringLiteral("scan_discovery_volume_deferrals"),
    QStringLiteral("scan_discovery_volume_admission"),
    QStringLiteral("scan_discovery_dirs"),
    QStringLiteral("scan_directory_completion_queue"),
    QStringLiteral("scan_directory_issues"),
    QStringLiteral("scan_discovery_files"),
    QStringLiteral("scan_discovery_file_spool"),
    QStringLiteral("scan_change_queue"),
    QStringLiteral("file_directories"),
    QStringLiteral("cache_validation_sweeps"),
    QStringLiteral("cache_validation_findings"),
    QStringLiteral("cache_validation_requeue"),
    QStringLiteral("cache_validation_runs"),
    QStringLiteral("cache_validation_run_scopes"),
  };
  for (const QString& table : tables)
  {
    QSqlQuery exists(database.database);
    QVERIFY(
      exists.prepare(QStringLiteral("SELECT 1 FROM sqlite_schema WHERE type='table' AND name=?")));
    exists.bindValue(0, table);
    QVERIFY(exists.exec());
    QVERIFY2(exists.next(), qPrintable(table));
  }
  // Configuration lives only in the separate profile store. A copy in the scan cache could drift
  // from the profile.
  QCOMPARE(
    scalarInt(
      database.database,
      QStringLiteral(
        "SELECT COUNT(*) FROM sqlite_schema WHERE type='table' AND name IN "
        "('scopes','excluded_scopes','scope_preferences','scope_locator_exclusions',"
        "'database_configuration_split')")),
    0);

  for (const QString& table :
       {QStringLiteral("files"),
        QStringLiteral("scan_stage_files"),
        QStringLiteral("scan_publish_files")})
  {
    QSqlQuery tableColumns(database.database);
    QVERIFY(tableColumns.exec(QStringLiteral("PRAGMA table_info(%1)").arg(table)));
    bool found = false;
    while (tableColumns.next())
    {
      found = found || tableColumns.value(1).toString() == QStringLiteral("discovery_session_id");
    }
    QVERIFY2(found, qPrintable(table));
  }

  // Startup schema repair puts a verifier abandoned by a crash back in the queue with its cursor
  // and counters intact.
  QSqlQuery abandoned(database.database);
  QVERIFY(abandoned.exec(QStringLiteral(
    "INSERT INTO cache_validation_sweeps(" \
    "scope_path_key,scope_locator,root_volume_serial,root_file_id,state,last_started_ms," \
    "checked_count) VALUES(X'0102','C:/cache',7,zeroblob(16),1,123,9)")));
  QVERIFY2(
    dedup::ensureDatabaseSchema(database.database, &error), qPrintable(error));
  QSqlQuery recovered(database.database);
  QVERIFY(recovered.exec(QStringLiteral(
    "SELECT state,cursor_path_key,cursor_rowid,checked_count,last_error " \
    "FROM cache_validation_sweeps WHERE scope_path_key=X'0102'")));
  QVERIFY(recovered.next());
  QCOMPARE(recovered.value(0).toInt(), 0);
  QCOMPARE(recovered.value(1).toByteArray(), QByteArray{});
  QCOMPARE(recovered.value(2).toLongLong(), qint64{0});
  QCOMPARE(recovered.value(3).toLongLong(), qint64{9});
  QVERIFY(recovered.value(4).toString().contains(QStringLiteral("queued"), Qt::CaseInsensitive));
}

void DatabaseSchemaResetTests::completionQueueDirectoryForeignKeyIndexSupportsCascades()
{
  constexpr int kQueuedDirectories = 256;
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  ScopedDatabase database(directory.filePath(QStringLiteral("completion-queue-index.sqlite")));
  QVERIFY(database.database.open());
  QString error;
  QVERIFY2(
    dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));
  QSqlQuery setup(database.database);
  QVERIFY2(
    setup.exec(QStringLiteral("PRAGMA foreign_keys=ON")), qPrintable(setup.lastError().text()));
  QCOMPARE(scalarInt(database.database, QStringLiteral("PRAGMA foreign_keys")), 1);

  QVERIFY2(
    setup.exec(QStringLiteral(
      "INSERT INTO scan_discovery_sessions(" \
      "configuration_digest,generation,state,coverage_state,media_mode,created_ms,updated_ms) " \
      "VALUES(zeroblob(32),1,0,0,0,1,1)")),
    qPrintable(setup.lastError().text()));
  const qint64 sessionId = scalarInt(
    database.database, QStringLiteral("SELECT id FROM scan_discovery_sessions"));
  QVERIFY(sessionId > 0);

  QSqlQuery directories(database.database);
  QVERIFY2(
    directories.prepare(QStringLiteral(
      "WITH RECURSIVE numbers(value) AS ("
      "SELECT 1 UNION ALL SELECT value+1 FROM numbers WHERE value<?) "
      "INSERT INTO scan_discovery_dirs(" \
      "session_id,scope_ordinal,generation,relative_path,relative_path_key,volume_key," \
      "directory_file_id,state,pending_file_jobs) " \
      "SELECT ?,0,1,printf('directory-%04d',value),"
      "CAST(printf('directory-key-%04d',value) AS BLOB),zeroblob(8),zeroblob(16),2,0 "
      "FROM numbers")),
    qPrintable(directories.lastError().text()));
  directories.bindValue(0, kQueuedDirectories);
  directories.bindValue(1, sessionId);
  QVERIFY2(directories.exec(), qPrintable(directories.lastError().text()));

  QVERIFY2(
    setup.exec(QStringLiteral(
      "INSERT INTO scan_directory_completion_queue(session_id,directory_id,queued_ms) "
      "SELECT session_id,id,100 FROM scan_discovery_dirs WHERE session_id=%1")
               .arg(sessionId)),
    qPrintable(setup.lastError().text()));
  QCOMPARE(
    scalarInt(
      database.database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_directory_completion_queue WHERE session_id=%1")
        .arg(sessionId)),
    kQueuedDirectories);
  QVERIFY2(
    setup.exec(QStringLiteral("ANALYZE scan_directory_completion_queue")),
    qPrintable(setup.lastError().text()));

  const auto assertDirectoryLookupUsesIndex = [&]() {
    QCOMPARE(
      scalarInt(
        database.database,
        QStringLiteral(
          "SELECT COUNT(*) FROM pragma_index_info("
          "'idx_scan_directory_completion_queue_directory') "
          "WHERE seqno=0 AND name='directory_id'")),
      1);
    QSqlQuery plan(database.database);
    QVERIFY(plan.prepare(QStringLiteral(
      "EXPLAIN QUERY PLAN SELECT 1 FROM scan_directory_completion_queue "
      "WHERE directory_id=?")));
    plan.addBindValue(
      scalarInt(
        database.database,
        QStringLiteral(
          "SELECT directory_id FROM scan_directory_completion_queue WHERE session_id=%1 "
          "LIMIT 1")
          .arg(sessionId)));
    QVERIFY2(plan.exec(), qPrintable(plan.lastError().text()));
    QString details;
    while (plan.next())
    {
      details += plan.value(3).toString() + QLatin1Char('\n');
    }
    // After ANALYZE, SQLite may pick a primary-key skip-scan that costs the same on a
    // single-session fixture. So require an indexed directory lookup without naming the index. The
    // leading-column assertion above proves that the child-FK index exists before and after the
    // upgrade.
    QVERIFY2(
      details.contains(QStringLiteral("SEARCH scan_directory_completion_queue"))
        && details.contains(QStringLiteral("directory_id=?")),
      qPrintable(details));
    QVERIFY2(
      !details.contains(QStringLiteral("SCAN scan_directory_completion_queue")),
      qPrintable(details));
  };
  assertDirectoryLookupUsesIndex();

  // An existing v9 database may have been opened before this child-FK index existed. The normal
  // idempotent schema pass must recreate it.
  QVERIFY2(
    setup.exec(QStringLiteral("DROP INDEX idx_scan_directory_completion_queue_directory")),
    qPrintable(setup.lastError().text()));
  QVERIFY2(dedup::ensureDatabaseSchema(database.database, &error), qPrintable(error));
  assertDirectoryLookupUsesIndex();

  const qint64 directoryId = scalarInt(
    database.database,
    QStringLiteral(
      "SELECT directory_id FROM scan_directory_completion_queue WHERE session_id=%1 LIMIT 1")
      .arg(sessionId));
  QVERIFY(directoryId > 0);
  QSqlQuery removeDirectory(database.database);
  QVERIFY2(
    removeDirectory.prepare(QStringLiteral("DELETE FROM scan_discovery_dirs WHERE id=?")),
    qPrintable(removeDirectory.lastError().text()));
  removeDirectory.addBindValue(directoryId);
  QVERIFY2(removeDirectory.exec(), qPrintable(removeDirectory.lastError().text()));
  QCOMPARE(
    scalarInt(
      database.database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_directory_completion_queue WHERE directory_id=%1")
        .arg(directoryId)),
    0);
}

void DatabaseSchemaResetTests::compactDiscoveryRowsUseAtLeastThirtyPercentLessSpaceThanV8()
{
  // Compares allocated page growth instead of compressed file sizes. Both sides have the same
  // metadata and scheduler indexes. Only the layout differs: v8 repeats full relative/path keys, v9
  // stores directory+leaf. Twenty thousand rows make page rounding irrelevant and still keep this
  // storage gate cheap.
  constexpr int kRowCount = 20'000;
  QTemporaryDir directory;
  QVERIFY(directory.isValid());

  ScopedDatabase compact(directory.filePath(QStringLiteral("compact-v9.sqlite")));
  QVERIFY(compact.database.open());
  QString error;
  QVERIFY2(
    dedup::initializeEmptyDatabaseSchema(compact.database, &error), qPrintable(error));
  QSqlQuery compactSetup(compact.database);
  QVERIFY2(compactSetup.exec(QStringLiteral(
             "INSERT INTO scan_discovery_sessions("
             "configuration_digest,generation,state,media_mode,created_ms,updated_ms) "
             "VALUES(zeroblob(32),1,0,0,1,1)")),
           qPrintable(compactSetup.lastError().text()));
  const qint64 compactSessionId = compactSetup.lastInsertId().toLongLong();
  QVERIFY(compactSessionId > 0);
  QVERIFY2(compactSetup.prepare(QStringLiteral(
             "INSERT INTO scan_discovery_dirs("
             "session_id,scope_ordinal,generation,relative_path,relative_path_key,"
             "volume_key,directory_file_id,state) VALUES(?,0,1,?,?,?,zeroblob(16),0)")),
           qPrintable(compactSetup.lastError().text()));
  const QString sharedDirectory = QStringLiteral(
    "Users/example/Archive/Very Long Shared Directory/Camera Uploads/2024/"
    "Original Unmodified Photographs/Event Alpha/Source Material");
  compactSetup.addBindValue(compactSessionId);
  compactSetup.addBindValue(sharedDirectory);
  compactSetup.addBindValue(sharedDirectory.toUtf8());
  compactSetup.addBindValue(QByteArrayLiteral("volume"));
  QVERIFY2(compactSetup.exec(), qPrintable(compactSetup.lastError().text()));
  const qint64 compactDirectoryId = compactSetup.lastInsertId().toLongLong();
  QVERIFY(compactDirectoryId > 0);

  const auto allocatedBytes = [](QSqlDatabase& database) {
    const qint64 pageCount = scalarInt(database, QStringLiteral("PRAGMA page_count"));
    const qint64 pageSize = scalarInt(database, QStringLiteral("PRAGMA page_size"));
    return pageCount * pageSize;
  };
  const qint64 compactBaseBytes = allocatedBytes(compact.database);
  QVERIFY(compactBaseBytes > 0);
  QVERIFY(compact.database.transaction());
  QSqlQuery compactInsert(compact.database);
  QVERIFY2(compactInsert.prepare(QStringLiteral(
             "INSERT INTO scan_discovery_file_spool("
             "session_id,directory_id,entry_kind,entry_key,leaf_name,volume_serial,file_id,"
             "parent_volume_serial,parent_file_id,media_type,size_bytes,file_created_ms,"
             "file_modified_ms,file_accessed_ms,attributes,created_ms,updated_ms) "
             "VALUES(?,?,0,?,?,zeroblob(8),?,zeroblob(8),zeroblob(16),1,4096,1,2,3,0,4,4)")),
           qPrintable(compactInsert.lastError().text()));
  for (int row = 0; row < kRowCount; ++row)
  {
    const QString leafName = QStringLiteral("IMG_%1_original_camera_file.jpg")
                               .arg(row, 8, 10, QLatin1Char('0'));
    QByteArray leafKey("LK\1", 3);
    leafKey.append(reinterpret_cast<const char*>(leafName.utf16()), leafName.size() * 2);
    QByteArray fileId(16, '\0');
    const quint64 ordinal = static_cast<quint64>(row + 1);
    for (int byte = 0; byte < 8; ++byte)
    {
      fileId[byte] = static_cast<char>((ordinal >> (byte * 8)) & 0xffU);
    }
    compactInsert.bindValue(0, compactSessionId);
    compactInsert.bindValue(1, compactDirectoryId);
    compactInsert.bindValue(2, leafKey);
    compactInsert.bindValue(3, leafName);
    compactInsert.bindValue(4, fileId);
    QVERIFY2(compactInsert.exec(), qPrintable(compactInsert.lastError().text()));
  }
  QVERIFY(compact.database.commit());
  const qint64 compactRowBytes = allocatedBytes(compact.database) - compactBaseBytes;
  QVERIFY(compactRowBytes > 0);

  ScopedDatabase legacy(directory.filePath(QStringLiteral("legacy-v8.sqlite")));
  QVERIFY(legacy.database.open());
  QSqlQuery legacySetup(legacy.database);
  const QStringList legacyStatements{
    QStringLiteral("PRAGMA auto_vacuum=INCREMENTAL"),
    QStringLiteral("VACUUM"),
    QStringLiteral(
      "CREATE TABLE scan_discovery_file_spool("
      "id INTEGER PRIMARY KEY AUTOINCREMENT,session_id INTEGER NOT NULL,"
      "directory_id INTEGER NOT NULL,relative_path TEXT NOT NULL,"
      "path_key BLOB NOT NULL,volume_serial BLOB NOT NULL,file_id BLOB NOT NULL,"
      "parent_volume_serial BLOB NOT NULL,parent_file_id BLOB NOT NULL,"
      "media_type INTEGER NOT NULL,size_bytes INTEGER NOT NULL,file_created_ms INTEGER NOT NULL,"
      "file_modified_ms INTEGER NOT NULL,file_accessed_ms INTEGER NOT NULL,"
      "attributes INTEGER NOT NULL,created_ms INTEGER NOT NULL,updated_ms INTEGER NOT NULL,"
      "UNIQUE(session_id,path_key))"),
    QStringLiteral(
      "CREATE INDEX idx_scan_discovery_file_spool_pending "
      "ON scan_discovery_file_spool(session_id,id)"),
    QStringLiteral(
      "CREATE INDEX idx_scan_discovery_file_spool_directory "
      "ON scan_discovery_file_spool(directory_id,id)"),
  };
  for (const QString& statement : legacyStatements)
  {
    QVERIFY2(legacySetup.exec(statement), qPrintable(legacySetup.lastError().text()));
  }
  const qint64 legacyBaseBytes = allocatedBytes(legacy.database);
  QVERIFY(legacyBaseBytes > 0);
  QVERIFY(legacy.database.transaction());
  QSqlQuery legacyInsert(legacy.database);
  QVERIFY2(legacyInsert.prepare(QStringLiteral(
             "INSERT INTO scan_discovery_file_spool("
             "session_id,directory_id,relative_path,path_key,volume_serial,file_id,"
             "parent_volume_serial,parent_file_id,media_type,size_bytes,file_created_ms,"
             "file_modified_ms,file_accessed_ms,attributes,created_ms,updated_ms) "
             "VALUES(1,1,?,?,zeroblob(8),?,zeroblob(8),zeroblob(16),1,4096,1,2,3,0,4,4)")),
           qPrintable(legacyInsert.lastError().text()));
  for (int row = 0; row < kRowCount; ++row)
  {
    const QString leafName = QStringLiteral("IMG_%1_original_camera_file.jpg")
                               .arg(row, 8, 10, QLatin1Char('0'));
    const QString relativePath = sharedDirectory + QLatin1Char('/') + leafName;
    const QString absolutePath = QStringLiteral("C:/Media/") + relativePath;
    QByteArray pathKey("PK\1", 3);
    pathKey.append(reinterpret_cast<const char*>(absolutePath.utf16()), absolutePath.size() * 2);
    QByteArray fileId(16, '\0');
    const quint64 ordinal = static_cast<quint64>(row + 1);
    for (int byte = 0; byte < 8; ++byte)
    {
      fileId[byte] = static_cast<char>((ordinal >> (byte * 8)) & 0xffU);
    }
    legacyInsert.bindValue(0, relativePath);
    legacyInsert.bindValue(1, pathKey);
    legacyInsert.bindValue(2, fileId);
    QVERIFY2(legacyInsert.exec(), qPrintable(legacyInsert.lastError().text()));
  }
  QVERIFY(legacy.database.commit());
  const qint64 legacyRowBytes = allocatedBytes(legacy.database) - legacyBaseBytes;
  QVERIFY(legacyRowBytes > 0);

  const double compactRatio = static_cast<double>(compactRowBytes)
                              / static_cast<double>(legacyRowBytes);
  qInfo().noquote()
    << QStringLiteral("Discovery row benchmark: v9=%1 bytes, v8=%2 bytes, reduction=%3%")
         .arg(compactRowBytes)
         .arg(legacyRowBytes)
         .arg((1.0 - compactRatio) * 100.0, 0, 'f', 2);
  QVERIFY2(
    compactRatio <= 0.70,
    qPrintable(QStringLiteral(
                 "Compact discovery used %1 bytes versus v8's %2 bytes (%3%); expected at "
                 "least a 30% reduction.")
                 .arg(compactRowBytes)
                 .arg(legacyRowBytes)
                 .arg(compactRatio * 100.0, 0, 'f', 2)));
}

void DatabaseSchemaResetTests::productionQueryP95StaysWithinTenPercentOfV8Fixture()
{
  // Read-only Release gate. Both databases hold the same canonical rows and validation state and
  // differ only in layout (v8 text/hex, v9 integer/BLOB). Each sample runs the whole production
  // index manifest repeatedly and alternates the database order, so the OS page cache can't keep
  // favoring one schema.
  constexpr int kRowCount = 12'000;
  QTemporaryDir directory;
  QVERIFY(directory.isValid());

  const QString v8Path = directory.filePath(QStringLiteral("production-query-v8.sqlite"));
  const QString v9Path = directory.filePath(QStringLiteral("production-query-v9.sqlite"));
  ScopedDatabase v8(v8Path);
  ScopedDatabase v9(v9Path);
  QVERIFY2(v8.database.open(), qPrintable(v8.database.lastError().text()));
  QVERIFY2(v9.database.open(), qPrintable(v9.database.lastError().text()));

  QString error;
  QVERIFY2(createV8ProductionQueryFixture(v8.database, &error), qPrintable(error));
  QVERIFY2(
    dedup::initializeEmptyDatabaseSchema(v9.database, &error), qPrintable(error));
  QVERIFY2(seedProductionQueryRows(v8.database, false, kRowCount, &error), qPrintable(error));
  QVERIFY2(seedProductionQueryRows(v9.database, true, kRowCount, &error), qPrintable(error));
  QCOMPARE(scalarInt(v8.database, QStringLiteral("SELECT COUNT(*) FROM files")), kRowCount);
  QCOMPARE(scalarInt(v9.database, QStringLiteral("SELECT COUNT(*) FROM files")), kRowCount);
  QCOMPARE(
    scalarInt(v8.database, QStringLiteral("SELECT COUNT(*) FROM cache_validation_file_state")),
    kRowCount);
  QCOMPARE(
    scalarInt(v9.database, QStringLiteral("SELECT COUNT(*) FROM files WHERE last_attempt_ms > 0")),
    kRowCount);

  const auto v9QueryFor = [&](const QString& name) -> QString {
    for (const test_support::ProductionQueryIndexManifestEntry& entry :
         test_support::productionQueryIndexManifest())
    {
      if (entry.queryName == name)
      {
        const QString prefix = QStringLiteral("EXPLAIN QUERY PLAN ");
        return entry.explainSql.startsWith(prefix)
                 ? entry.explainSql.sliced(prefix.size())
                 : entry.explainSql;
      }
    }
    return {};
  };
  const QStringList names{
    QStringLiteral("canonical_path_lookup"),
    QStringLiteral("validation_untracked_keyset"),
    QStringLiteral("validation_unverified_age"),
    QStringLiteral("validation_verified_age"),
    QStringLiteral("invalid_cache_cleanup"),
    QStringLiteral("duplicate_group_load"),
    QStringLiteral("duplicate_file_path_load")};
  QVector<ProductionQueryCase> cases;
  cases.reserve(names.size());
  for (const QString& name : names)
  {
    const QString v9Sql = v9QueryFor(name);
    QVERIFY2(!v9Sql.isEmpty(), qPrintable(QStringLiteral("Missing query manifest entry: %1").arg(name)));

    QString v8Sql;
    if (name == QStringLiteral("canonical_path_lookup"))
    {
      v8Sql = QStringLiteral(
        "SELECT rowid FROM files INDEXED BY idx_files_path_key_unique "
        "WHERE path_key='c:/production-query-fixture/missing.jpg' LIMIT 1");
    }
    else if (name == QStringLiteral("validation_untracked_keyset"))
    {
      v8Sql = QStringLiteral(
        "SELECT rowid FROM files INDEXED BY idx_files_cleanup_walk "
        "WHERE path<>'' AND length(path_key)>0 ORDER BY path_key,rowid LIMIT 1");
    }
    else if (name == QStringLiteral("validation_unverified_age"))
    {
      v8Sql = QStringLiteral(
        "SELECT path_key FROM cache_validation_file_state "
        "INDEXED BY idx_cache_validation_file_state_unverified "
        "WHERE last_successful_ms=0 AND volume_serial<>0 "
        "ORDER BY volume_serial,last_attempt_ms,first_indexed_ms,path_key LIMIT 1");
    }
    else if (name == QStringLiteral("validation_verified_age"))
    {
      v8Sql = QStringLiteral(
        "SELECT path_key FROM cache_validation_file_state "
        "INDEXED BY idx_cache_validation_file_state_verified "
        "WHERE last_successful_ms>0 AND volume_serial<>0 "
        "ORDER BY volume_serial,last_successful_ms,first_indexed_ms,path_key LIMIT 1");
    }
    else if (name == QStringLiteral("invalid_cache_cleanup"))
    {
      v8Sql = QStringLiteral(
        "SELECT rowid FROM files INDEXED BY idx_files_invalid_cache_rows "
        "WHERE length(hash_hex)<>64 LIMIT 1");
    }
    else if (name == QStringLiteral("duplicate_group_load"))
    {
      v8Sql = QStringLiteral(
        "SELECT rowid FROM files INDEXED BY idx_files_duplicate_group_load "
        "WHERE media_type=1 AND hash_hex<>'' AND length(hash_hex)=64 "
        "AND hash_hex NOT GLOB '*[^0-9A-Fa-f]*' AND path<>'' AND length(path_key)>0 LIMIT 1");
    }
    else if (name == QStringLiteral("duplicate_file_path_load"))
    {
      v8Sql = QStringLiteral(
        "SELECT path FROM files INDEXED BY idx_files_duplicate_file_path_load "
        "WHERE hash_hex='aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa' "
        "AND hash_hex<>'' AND length(hash_hex)=64 AND size_bytes=1 AND media_type=1 "
        "AND width=-1 AND height=-1 "
        "AND path<>'' AND length(path_key)>0 ORDER BY path LIMIT 1");
    }
    QVERIFY2(!v8Sql.isEmpty(), qPrintable(QStringLiteral("Missing v8 query shape: %1").arg(name)));
    cases.push_back(ProductionQueryCase{name, v8Sql, v9Sql});
  }

  QVector<QString> v8Queries;
  QVector<QString> v9Queries;
  v8Queries.reserve(cases.size());
  v9Queries.reserve(cases.size());
  for (const ProductionQueryCase& query : std::as_const(cases))
  {
    v8Queries.push_back(query.v8Sql);
    v9Queries.push_back(query.v9Sql);
  }
  const auto comparison =
    measureProductionQuerySuitePair(v8.database, v8Queries, v9.database, v9Queries, &error);
  QVERIFY2(comparison.has_value(), qPrintable(error));
  QVERIFY(comparison->v8.p95Nanoseconds > 0);
  QVERIFY(comparison->v9.p95Nanoseconds > 0);
  const double ratio = static_cast<double>(comparison->v9.p95Nanoseconds)
                       / static_cast<double>(comparison->v8.p95Nanoseconds);
  qInfo().noquote()
    << QStringLiteral(
         "production_query_p95 v8_ns=%1 v9_ns=%2 ratio=%3 v8_samples=%4 v9_samples=%5")
         .arg(comparison->v8.p95Nanoseconds)
         .arg(comparison->v9.p95Nanoseconds)
         .arg(ratio, 0, 'f', 4)
         .arg(QStringList{QString::number(comparison->v8.samples.constFirst()),
                          QString::number(comparison->v8.samples.constLast())}
                .join(','))
         .arg(QStringList{QString::number(comparison->v9.samples.constFirst()),
                          QString::number(comparison->v9.samples.constLast())}
                .join(','));
#ifdef QT_NO_DEBUG
  QVERIFY2(
    comparison->v9.p95Nanoseconds * 100 <= comparison->v8.p95Nanoseconds * 110,
    qPrintable(QStringLiteral(
                 "The v9 production query suite p95 regressed by more than 10%%: v8=%1 ns, "
                 "v9=%2 ns, ratio=%3")
                 .arg(comparison->v8.p95Nanoseconds)
                 .arg(comparison->v9.p95Nanoseconds)
                 .arg(ratio, 0, 'f', 4)));
#endif
}

void DatabaseSchemaResetTests::productionQueryPlansUsePathKeyAndGroupIndexes()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  ScopedDatabase database(directory.filePath(QStringLiteral("production-query-plans.sqlite")));
  QVERIFY2(database.database.open(), qPrintable(database.database.lastError().text()));
  QString error;
  QVERIFY2(dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));
  // Production never runs ANALYZE, so these are the plans users get. The rows are here because an
  // empty table could hide a planner edge case.
  constexpr int kRowCount = 512;
  QVERIFY2(
    seedProductionQueryRows(database.database, true, kRowCount, &error), qPrintable(error));
  QCOMPARE(scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM files")), kRowCount);

  const auto queryPlan = [&](const QString& sql, const int placeholderCount) -> QString {
    QSqlQuery plan(database.database);
    if (!plan.prepare(QStringLiteral("EXPLAIN QUERY PLAN ") + sql))
    {
      return QStringLiteral("prepare failed: ") + plan.lastError().text();
    }
    for (int index = 0; index < placeholderCount; ++index)
    {
      plan.addBindValue(QByteArrayLiteral("plan-probe"));
    }
    if (!plan.exec())
    {
      return QStringLiteral("exec failed: ") + plan.lastError().text();
    }
    QStringList details;
    while (plan.next())
    {
      details.push_back(plan.value(3).toString());
    }
    return details.join(QStringLiteral(" | "));
  };

  // Normalized directory + leaf lookups must probe idx_files_dir_leaf_unique, never scan files.
  for (const QString& planText :
       {queryPlan(DatabaseManager::deleteFilesByPathSqlForTesting(3, true), 6),
        queryPlan(DatabaseManager::deleteFilesByPathSqlForTesting(3, false), 6),
        queryPlan(DatabaseManager::validateTrashCandidatesSqlForTesting(database.database, 3), 6)})
  {
    QVERIFY2(
      planText.contains(QStringLiteral("INDEX idx_files_dir_leaf_unique")), qPrintable(planText));
    QVERIFY2(!planText.contains(QStringLiteral("SCAN files")), qPrintable(planText));
  }

  // The partial-results pre-check must stay on the two tiny marker tables.
  const QString markersPlan =
    queryPlan(DatabaseManager::hasPartialResultsMarkerSqlForTesting(), 0);
  QVERIFY2(
    markersPlan.contains(QStringLiteral("scan_discovery_sessions")), qPrintable(markersPlan));
  QVERIFY2(markersPlan.contains(QStringLiteral("scan_runs")), qPrintable(markersPlan));
  QVERIFY2(!markersPlan.contains(QStringLiteral("files")), qPrintable(markersPlan));

  // The duplicate-group aggregate probes files through the media_type equality
  // on a group-load index and groups in index order: no bare scan, no sort.
  const QString aggregatePlan = queryPlan(
    DatabaseManager::duplicateGroupsAggregateSqlForTesting(
      database.database, dedup::MediaMode::Photos),
    0);
  QVERIFY2(
    aggregatePlan.contains(QStringLiteral("SEARCH files USING INDEX idx_files_")),
    qPrintable(aggregatePlan));
  QVERIFY2(!aggregatePlan.contains(QStringLiteral("SCAN files")), qPrintable(aggregatePlan));
  QVERIFY2(
    !aggregatePlan.contains(QStringLiteral("TEMP B-TREE FOR GROUP BY")), qPrintable(aggregatePlan));
}

void DatabaseSchemaResetTests::trashValidationQueriesUseIndexesAtProductionBatchSizes()
{
  const auto verifyOrientation = [](const bool swapped) {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    ScopedDatabase database(directory.filePath(
      swapped ? QStringLiteral("trash-plans-swapped.sqlite")
              : QStringLiteral("trash-plans-normal.sqlite")));
    QVERIFY2(database.database.open(), qPrintable(database.database.lastError().text()));
    QString error;
    QVERIFY2(dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));
    if (swapped)
    {
      const QStringList swapStatements{
        QStringLiteral("BEGIN IMMEDIATE"),
        QStringLiteral("ALTER TABLE files RENAME TO files_swap_retired"),
        QStringLiteral("ALTER TABLE scan_publish_files RENAME TO files"),
        QStringLiteral("ALTER TABLE files_swap_retired RENAME TO scan_publish_files"),
        QStringLiteral("COMMIT")};
      for (const QString& statement : swapStatements)
      {
        QVERIFY2(executeSchemaQuery(database.database, statement, &error), qPrintable(error));
      }
    }

    // Production never runs ANALYZE. Add rows so the plans reflect real unanalyzed statistics.
    constexpr int kRowCount = 512;
    QVERIFY2(
      seedProductionQueryRows(database.database, true, kRowCount, &error), qPrintable(error));
    QCOMPARE(scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM files")), kRowCount);
    QCOMPARE(
      scalarInt(
        database.database,
        QStringLiteral("SELECT COUNT(*) FROM sqlite_schema WHERE name = 'sqlite_stat1'")),
      0);

    const QString orientationLabel =
      swapped ? QStringLiteral("swapped") : QStringLiteral("normal");
    const QString expectedDirLeafIndex =
      swapped ? QStringLiteral("idx_scan_publish_dir_leaf_unique")
              : QStringLiteral("idx_files_dir_leaf_unique");
    const QString expectedGroupActiveIndex =
      swapped ? QStringLiteral("idx_scan_publish_group_active")
              : QStringLiteral("idx_files_group_active");

    const auto queryPlan =
      [&](const QString& sql, const QVector<QVariant>& bindValues) -> QString {
      QSqlQuery plan(database.database);
      if (!plan.prepare(QStringLiteral("EXPLAIN QUERY PLAN ") + sql))
      {
        return QStringLiteral("prepare failed: ") + plan.lastError().text();
      }
      for (const QVariant& value : bindValues)
      {
        plan.addBindValue(value);
      }
      if (!plan.exec())
      {
        return QStringLiteral("exec failed: ") + plan.lastError().text();
      }
      QStringList details;
      while (plan.next())
      {
        details.push_back(plan.value(3).toString());
      }
      return details.join(QStringLiteral(" | "));
    };

    constexpr int kPathBatchSize = 256;
    QVector<QVariant> pathBinds;
    pathBinds.reserve(kPathBatchSize * 2);
    for (int index = 0; index < kPathBatchSize; ++index)
    {
      pathBinds.push_back(QByteArrayLiteral("dir-key-probe"));
      pathBinds.push_back(QStringLiteral("leaf_%1.jpg").arg(index));
    }

    const QString validateInfoPlan = queryPlan(
      DatabaseManager::validateTrashCandidatesSqlForTesting(database.database, kPathBatchSize),
      pathBinds);
    QVERIFY2(
      validateInfoPlan.contains(expectedDirLeafIndex),
      qPrintable(QStringLiteral("[%1 validateTrashCandidates n=256] %2")
                   .arg(orientationLabel, validateInfoPlan)));
    QVERIFY2(
      !validateInfoPlan.contains(QStringLiteral("idx_files_seen"))
        && !validateInfoPlan.contains(QStringLiteral("idx_scan_publish_seen")),
      qPrintable(QStringLiteral("[%1 validateTrashCandidates n=256] %2")
                   .arg(orientationLabel, validateInfoPlan)));
    QVERIFY2(
      !validateInfoPlan.contains(QStringLiteral("SCAN files")),
      qPrintable(QStringLiteral("[%1 validateTrashCandidates n=256] %2")
                   .arg(orientationLabel, validateInfoPlan)));

    constexpr int kSignatureBatchSize = 128;
    QVector<QVariant> signatureBinds;
    signatureBinds.reserve(kSignatureBatchSize * 5);
    const QByteArray dummyDigest(32, '\x2a');
    for (int index = 0; index < kSignatureBatchSize; ++index)
    {
      signatureBinds.push_back(dummyDigest);
      signatureBinds.push_back(qint64{4096 + index});
      signatureBinds.push_back(1);
      signatureBinds.push_back(-1);
      signatureBinds.push_back(-1);
    }

    QVERIFY(
      DatabaseManager::validateTrashCandidateGroupCountSqlForTesting(database.database, 0)
        .isEmpty());
    const QString groupCountPlan = queryPlan(
      DatabaseManager::validateTrashCandidateGroupCountSqlForTesting(
        database.database, kSignatureBatchSize),
      signatureBinds);
    QVERIFY2(
      groupCountPlan.contains(expectedGroupActiveIndex),
      qPrintable(QStringLiteral("[%1 validateTrashCandidateGroupCount n=128] %2")
                   .arg(orientationLabel, groupCountPlan)));
    QVERIFY2(
      !groupCountPlan.contains(QStringLiteral("idx_files_seen"))
        && !groupCountPlan.contains(QStringLiteral("idx_scan_publish_seen")),
      qPrintable(QStringLiteral("[%1 validateTrashCandidateGroupCount n=128] %2")
                   .arg(orientationLabel, groupCountPlan)));
    QVERIFY2(
      !groupCountPlan.contains(QStringLiteral("SCAN files")),
      qPrintable(QStringLiteral("[%1 validateTrashCandidateGroupCount n=128] %2")
                   .arg(orientationLabel, groupCountPlan)));

    for (const bool returnGroupSignatures : {true, false})
    {
      const QString deletePlan = queryPlan(
        DatabaseManager::deleteFilesByPathSqlForTesting(kPathBatchSize, returnGroupSignatures),
        pathBinds);
      QVERIFY2(
        deletePlan.contains(expectedDirLeafIndex),
        qPrintable(QStringLiteral("[%1 deleteFilesByPath n=256 returning=%2] %3")
                     .arg(orientationLabel)
                     .arg(returnGroupSignatures ? 1 : 0)
                     .arg(deletePlan)));
      QVERIFY2(
        !deletePlan.contains(QStringLiteral("SCAN files")),
        qPrintable(QStringLiteral("[%1 deleteFilesByPath n=256 returning=%2] %3")
                     .arg(orientationLabel)
                     .arg(returnGroupSignatures ? 1 : 0)
                     .arg(deletePlan)));
    }
  };

  verifyOrientation(false);
  verifyOrientation(true);
}

void DatabaseSchemaResetTests::startupMissingRunPreflightSeeksDistinctRuns()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  ScopedDatabase database(directory.filePath(QStringLiteral("missing-run-preflight.sqlite")));
  QVERIFY2(database.database.open(), qPrintable(database.database.lastError().text()));
  QString error;
  QVERIFY2(dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));

  // The manifest entry carries the exact statement startup executes.
  const QString prefix = QStringLiteral("EXPLAIN QUERY PLAN ");
  QString explainSql;
  for (const test_support::ProductionQueryIndexManifestEntry& entry :
       test_support::productionQueryIndexManifest())
  {
    if (entry.queryName == QStringLiteral("startup_missing_run_preflight"))
    {
      explainSql = entry.explainSql;
    }
  }
  QVERIFY2(explainSql.startsWith(prefix), "No startup_missing_run_preflight manifest entry.");
  const QString preflightSql = explainSql.sliced(prefix.size());
  // The anti-join the preflight replaced: the result oracle for every input.
  const QString oracleSql = QStringLiteral(
    "SELECT 1 FROM files LEFT JOIN scan_runs ON scan_runs.id = files.last_seen_run "
    "WHERE scan_runs.id IS NULL LIMIT 1");
  // -1 is an SQL error, so a broken statement cannot pass as "no missing run".
  const auto hasRows = [&](const QString& sql) {
    QSqlQuery query(database.database);
    if (!query.exec(sql))
    {
      return -1;
    }
    return query.next() ? 1 : 0;
  };

  QCOMPARE(hasRows(oracleSql), 0);  // empty files table
  QCOMPARE(hasRows(preflightSql), hasRows(oracleSql));

  // 512 rows on run 1 while scan_runs holds 2, 4, 6: the smallest value is missing.
  QVERIFY2(
    executeSchemaQuery(
      database.database,
      QStringLiteral(
        "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode,is_partial) "
        "VALUES(2,1,2,0,0),(4,1,2,0,0),(6,1,2,0,0)"),
      &error),
    qPrintable(error));
  QVERIFY2(seedProductionQueryRows(database.database, true, 512, &error), qPrintable(error));
  QCOMPARE(hasRows(oracleSql), 1);
  QCOMPARE(hasRows(preflightSql), hasRows(oracleSql));

  struct Case final
  {
    const char* name;
    QString setup;
    int expected;
  };
  const QVector<Case> cases{
    {"all runs present", QStringLiteral("UPDATE files SET last_seen_run=2+2*(file_id%3)"), 0},
    {"missing between runs", QStringLiteral("UPDATE files SET last_seen_run=3 WHERE file_id=1"), 1},
    {"missing above every run",
     QStringLiteral("UPDATE files SET last_seen_run=7 WHERE file_id=1"),
     1},
    {"column default run 0", QStringLiteral("UPDATE files SET last_seen_run=0 WHERE file_id=1"), 1},
    {"non-integer run", QStringLiteral("UPDATE files SET last_seen_run='x' WHERE file_id=1"), 1},
    {"repaired", QStringLiteral("UPDATE files SET last_seen_run=4 WHERE file_id=1"), 0}};
  for (const Case& testCase : cases)
  {
    QVERIFY2(executeSchemaQuery(database.database, testCase.setup, &error), qPrintable(error));
    const int oracle = hasRows(oracleSql);
    QVERIFY2(oracle == testCase.expected, testCase.name);  // the fixture is the input it names
    QVERIFY2(hasRows(preflightSql) == oracle, testCase.name);
  }
  // NULL is the one value the two statements would disagree on (MIN skips it), so
  // the column has to keep rejecting it.
  QVERIFY(!executeSchemaQuery(
    database.database,
    QStringLiteral("UPDATE files SET last_seen_run=NULL WHERE file_id=1"),
    &error));

  // Nothing missing is the every-startup case: it must seek, not walk files.
  const auto planOf = [&](const QString& sql) -> QString {
    QSqlQuery plan(database.database);
    if (!plan.exec(sql))
    {
      return QStringLiteral("exec failed: ") + plan.lastError().text();
    }
    QStringList details;
    while (plan.next())
    {
      details.push_back(plan.value(3).toString());
    }
    return details.join(QStringLiteral(" | "));
  };
  const QString preflightPlan = planOf(explainSql);
  QVERIFY2(preflightPlan.contains(QStringLiteral("last_seen_run>?")), qPrintable(preflightPlan));
  QVERIFY2(!preflightPlan.contains(QStringLiteral("SCAN files")), qPrintable(preflightPlan));
  // The anti-join shows what that assertion rules out.
  const QString oraclePlan = planOf(prefix + oracleSql);
  QVERIFY2(oraclePlan.contains(QStringLiteral("SCAN files")), qPrintable(oraclePlan));
  QVERIFY2(!preflightPlan.contains(QStringLiteral("TEMP B-TREE")), qPrintable(preflightPlan));

  // A dense range of consecutive run ids (e.g. per-file sequential runs) must be skipped in one
  // jump, without a seek per run id.
  QVERIFY2(executeSchemaQuery(database.database, QStringLiteral("DELETE FROM files"), &error),
           qPrintable(error));
  QVERIFY2(executeSchemaQuery(database.database, QStringLiteral("DELETE FROM scan_runs"), &error),
           qPrintable(error));
  QVERIFY2(executeSchemaQuery(
             database.database,
             QStringLiteral(
               "WITH RECURSIVE seq(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM seq WHERE n < 256) "
               "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode,is_partial) "
               "SELECT n,1,2,0,0 FROM seq"),
             &error),
           qPrintable(error));
  QVERIFY2(seedProductionQueryRows(database.database, true, 256, &error), qPrintable(error));
  QVERIFY2(
    executeSchemaQuery(database.database, QStringLiteral("UPDATE files SET last_seen_run=file_id"), &error),
    qPrintable(error));
  QCOMPARE(hasRows(oracleSql), 0);
  QCOMPARE(hasRows(preflightSql), 0);
  const QString countPrefix =
    QStringLiteral("SELECT 1 FROM seen WHERE run IS NOT NULL "
                   "AND NOT EXISTS (SELECT 1 FROM scan_runs WHERE scan_runs.id = seen.run) LIMIT 1");
  QVERIFY(preflightSql.endsWith(countPrefix));
  const QString seenStepsSql =
    preflightSql.left(preflightSql.size() - countPrefix.size()) + QStringLiteral("SELECT COUNT(*) FROM seen");
  QCOMPARE(scalarInt(database.database, seenStepsSql), 2);

  // Removing one run in the middle creates two islands and must be caught in 2 steps.
  QVERIFY2(
    executeSchemaQuery(database.database, QStringLiteral("DELETE FROM scan_runs WHERE id=128"), &error),
    qPrintable(error));
  QCOMPARE(hasRows(oracleSql), 1);
  QCOMPARE(hasRows(preflightSql), 1);
  QCOMPARE(scalarInt(database.database, seenStepsSql), 2);
}

void DatabaseSchemaResetTests::schemaV9EnablesIncrementalVacuumAndDropsUnusedValidationIndexes()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  ScopedDatabase database(directory.filePath(QStringLiteral("schema-v9-storage.sqlite")));
  QVERIFY(database.database.open());
  QString error;
  QVERIFY2(
    dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));

  QCOMPARE(
    scalarInt(database.database, QStringLiteral("PRAGMA auto_vacuum")),
    2); // SQLITE_AUTO_VACUUM_INCREMENTAL
  QCOMPARE(
    scalarInt(database.database, QStringLiteral("PRAGMA user_version")),
    dedup::kCurrentDatabaseSchemaVersion);
  QCOMPARE(
    scalarInt(
      database.database,
      QStringLiteral(
        "SELECT COUNT(*) FROM sqlite_schema WHERE type='index' AND name IN "
        "('idx_cache_validation_file_state_oldest',"
        "'idx_cache_validation_file_state_manual')")),
    0);

  // Each manifest shape goes through SQLite's planner and must still use its named index on a fresh
  // v9 database. Dropping an index without a replacement fails here.
  for (const test_support::ProductionQueryIndexManifestEntry& entry :
       test_support::productionQueryIndexManifest())
  {
    QSqlQuery index(database.database);
    QVERIFY2(index.prepare(QStringLiteral(
                            "SELECT tbl_name,sql FROM sqlite_schema WHERE type='index' AND name=?")),
               qPrintable(index.lastError().text()));
    index.bindValue(0, entry.indexName);
    QVERIFY2(index.exec(), qPrintable(index.lastError().text()));
    QVERIFY2(index.next(), qPrintable(entry.indexName));
    QVERIFY2(!index.value(1).toString().isEmpty(), qPrintable(entry.indexName));
    if (!entry.alternateIndexName.isEmpty())
    {
      const QString canonicalSql = index.value(1).toString();
      QCOMPARE(index.value(0).toString(), QStringLiteral("files"));
      index.finish();
      index.bindValue(0, entry.alternateIndexName);
      QVERIFY2(index.exec(), qPrintable(index.lastError().text()));
      QVERIFY2(index.next(), qPrintable(entry.alternateIndexName));
      QCOMPARE(index.value(0).toString(), QStringLiteral("scan_publish_files"));
      QVERIFY2(!index.value(1).toString().isEmpty(), qPrintable(entry.alternateIndexName));
      QString normalizedCanonical = canonicalSql.toLower();
      QString normalizedStaging = index.value(1).toString().toLower();
      normalizedCanonical.replace(entry.indexName.toLower(), QStringLiteral("idx_publication"));
      normalizedStaging.replace(
        entry.alternateIndexName.toLower(), QStringLiteral("idx_publication"));
      normalizedStaging.replace(QStringLiteral("scan_publish_files"), QStringLiteral("files"));
      QCOMPARE(normalizedCanonical.simplified(), normalizedStaging.simplified());
    }

    QSqlQuery explain(database.database);
    QVERIFY2(
      explain.exec(entry.explainSql),
      qPrintable(entry.queryName + QStringLiteral(": ") + explain.lastError().text()));
    QStringList details;
    while (explain.next())
    {
      details.push_back(explain.value(3).toString());
    }
    const QString plan = details.join(QStringLiteral(" | "));
    QVERIFY2(
      plan.contains(entry.indexName),
      qPrintable(entry.queryName + QStringLiteral(": ") + plan));
  }

  // A baseline cache from before the scoped group-load pair was dropped still has it. The
  // idempotent pass removes the pair without a reset.
  QVERIFY2(
    executeSchemaQuery(
      database.database,
      QStringLiteral("CREATE INDEX idx_files_scope_duplicate_group_load ON files(leaf_name)"),
      &error),
    qPrintable(error));

  // Once rows and trigger state exist, initializing the current schema again is still idempotent
  // and the shape detector still accepts the compact layout.
  dedup::SchemaMaintenanceStatus status;
  QVERIFY2(!dedup::databaseSchemaRequiresCleanReset(database.database, nullptr, &error), qPrintable(error));
  QVERIFY2(dedup::ensureDatabaseSchema(database.database, &error, &status), qPrintable(error));
  QVERIFY(!status.cleanResetRequired);
  QCOMPARE(
    scalarInt(
      database.database,
      QStringLiteral(
        "SELECT COUNT(*) FROM sqlite_schema WHERE type='index' AND name IN "
        "('idx_files_scope_duplicate_group_load',"
        "'idx_scan_publish_scope_duplicate_group_load')")),
    0);

  // The baseline has no additive column upgrades. A baseline-stamped cache with a missing staging
  // column fails the strict layout gate and is offered a clean reset, with no repair in place.
  QSqlQuery alter(database.database);
  QVERIFY2(alter.exec(QStringLiteral("ALTER TABLE scan_stage_files DROP COLUMN cloud_verified")),
           qPrintable(alter.lastError().text()));
  error.clear();
  QVERIFY(dedup::databaseSchemaRequiresCleanReset(database.database, nullptr, &error));
  QVERIFY2(error.isEmpty(), qPrintable(error));
  status = {};
  QVERIFY2(dedup::ensureDatabaseSchema(database.database, &error, &status), qPrintable(error));
  QVERIFY(status.cleanResetRequired);
  QCOMPARE(scalarInt(database.database, QStringLiteral(
    "SELECT COUNT(*) FROM pragma_table_info('scan_stage_files') WHERE name='cloud_verified'")), 0);
}

void DatabaseSchemaResetTests::legacyV9PhysicalLayoutRequiresResetWithoutMutation()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("legacy-v9-layout.sqlite"));
  {
    ScopedDatabase database(path);
    QVERIFY(database.database.open());
    QSqlQuery create(database.database);
    QVERIFY2(create.exec(QStringLiteral(
               "CREATE TABLE files(path TEXT PRIMARY KEY,path_key BLOB,hash_hex TEXT NOT NULL,"
               "file_id BLOB)")),
             qPrintable(create.lastError().text()));
    QVERIFY2(create.exec(QStringLiteral(
               "CREATE TABLE scan_publish_files(path TEXT PRIMARY KEY,path_key BLOB,"
               "hash_hex TEXT NOT NULL,file_id BLOB)")),
             qPrintable(create.lastError().text()));
    QVERIFY2(create.exec(QStringLiteral(
               "CREATE TABLE scan_stage_files(path TEXT,path_key BLOB,hash_hex TEXT NOT NULL,"
               "file_id BLOB)")),
             qPrintable(create.lastError().text()));
    QVERIFY2(create.exec(QStringLiteral(
               "CREATE TABLE cache_validation_file_state(path_key BLOB PRIMARY KEY) WITHOUT ROWID")),
             qPrintable(create.lastError().text()));
    // Stamped with the baseline version, so the version check passes and only the strict physical
    // layout gate can demand the reset.
    QVERIFY2(
      create.exec(
        QStringLiteral("PRAGMA user_version=%1").arg(dedup::kCurrentDatabaseSchemaVersion)),
      qPrintable(create.lastError().text()));
  }

  const QByteArray before = fileHash(path);
  ScopedDatabase database(path);
  QVERIFY(database.database.open());
  QString error;
  int sourceVersion = 0;
  QVERIFY(dedup::databaseSchemaRequiresCleanReset(database.database, &sourceVersion, &error));
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(sourceVersion, dedup::kCurrentDatabaseSchemaVersion);

  dedup::SchemaMaintenanceStatus status;
  QVERIFY2(dedup::ensureDatabaseSchema(database.database, &error, &status), qPrintable(error));
  QVERIFY(status.cleanResetRequired);
  QCOMPARE(status.sourceSchemaVersion, dedup::kCurrentDatabaseSchemaVersion);
  database.database.close();
  QCOMPARE(fileHash(path), before);
}

void DatabaseSchemaResetTests::nonBaselineSchemaVersionsRequireConfirmedReset()
{
  for (const int version : {1, 3, 7, 8, 9, 42})
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString connection = QStringLiteral("non_baseline_%1").arg(version);
    {
      QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
      db.setDatabaseName(QDir(directory.path()).filePath(QStringLiteral("cache.sqlite")));
      QVERIFY(db.open());
      QSqlQuery query(db);
      QVERIFY(query.exec(QStringLiteral("CREATE TABLE files(x INTEGER)")));
      QVERIFY(query.exec(QStringLiteral("PRAGMA user_version = %1").arg(version)));
      const QByteArray before = fileHash(db.databaseName());
      int source = -1;
      QString error;
      QVERIFY2(dedup::databaseSchemaRequiresCleanReset(db, &source, &error), qPrintable(error));
      QCOMPARE(source, version);
      dedup::SchemaMaintenanceStatus status;
      QVERIFY2(dedup::ensureDatabaseSchema(db, &error, &status), qPrintable(error));
      QVERIFY(status.cleanResetRequired);
      // Nothing may be mutated before the user confirms the reset.
      QVERIFY(query.exec(QStringLiteral("PRAGMA user_version")) && query.next());
      QCOMPARE(query.value(0).toInt(), version);
      QCOMPARE(fileHash(db.databaseName()), before);
      db.close();
    }
    QSqlDatabase::removeDatabase(connection);
  }
}

void DatabaseSchemaResetTests::storageDiagnosticsToleratesOptionalDbstat()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("storage-diagnostics.sqlite"));
  {
    ScopedDatabase database(path);
    QVERIFY(database.database.open());
    QString error;
    QVERIFY2(
      dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));

    qint64 diagDirId = 0;
    QVERIFY2(
      dedup::ensureFileDirectoryId(
        database.database,
        QStringLiteral("diag/"),
        QByteArray("diag-key"),
        &diagDirId,
        &error),
      qPrintable(error));
    QSqlQuery file(database.database);
    QVERIFY(file.prepare(QStringLiteral(
      "INSERT INTO files(dir_id,leaf_name,hash,size_bytes,media_type) "
      "VALUES(?,?,?,?,?)")));
    file.bindValue(0, diagDirId);
    file.bindValue(1, QStringLiteral("diagnostics.bin"));
    file.bindValue(2, QByteArray(32, static_cast<char>(0xAA)));
    file.bindValue(3, 4096);
    file.bindValue(4, 0);
    QVERIFY2(file.exec(), qPrintable(file.lastError().text()));
  }

  const qint64 before = QDateTime::currentMSecsSinceEpoch();
  const auto summary = DatabaseManager::inspectStorageAtPath(path, 3, false);
  QVERIFY2(summary.available, qPrintable(summary.errorMessage));
  QVERIFY(summary.summaryComplete);
  QVERIFY(!summary.detailsRequested);
  QVERIFY(!summary.detailsComplete);
  QVERIFY(summary.measuredAtMs >= before);
  QCOMPARE(summary.mainBytes, QFileInfo(path).size());
  QCOMPARE(summary.allocatedBytes, summary.pageCount * summary.pageSize);
  QCOMPARE(summary.reclaimableBytes, summary.freelistPages * summary.pageSize);
  QCOMPARE(summary.canonicalFileRows, qint64{-1});
  QCOMPARE(summary.discoverySessions, qint64{-1});
  QVERIFY(summary.largestObjects.isEmpty());
  QVERIFY(!summary.objectBreakdownAvailable);
  QVERIFY(summary.objectBreakdownError.isEmpty());

  const DatabaseManager::StorageDiagnostics diagnostics =
    DatabaseManager::inspectStorageAtPath(path, 3);
  QVERIFY2(diagnostics.available, qPrintable(diagnostics.errorMessage));
  QVERIFY(diagnostics.summaryComplete);
  QVERIFY(diagnostics.detailsRequested);
  QVERIFY(diagnostics.detailsComplete);
  QCOMPARE(diagnostics.databasePath, QFileInfo(path).absoluteFilePath());
  QVERIFY(diagnostics.mainBytes > 0);
  QVERIFY(diagnostics.pageSize > 0);
  QVERIFY(diagnostics.pageCount > 0);
  QVERIFY(diagnostics.allocatedBytes > 0);
  QVERIFY(diagnostics.reclaimableBytes >= 0);
  QCOMPARE(diagnostics.schemaVersion, dedup::kCurrentDatabaseSchemaVersion);
  QCOMPARE(diagnostics.autoVacuumMode, 2);
  QCOMPARE(diagnostics.canonicalFileRows, qint64{1});
  QVERIFY(diagnostics.largestObjects.size() <= 3);
  QVERIFY2(
    diagnostics.objectBreakdownAvailable,
    qPrintable(diagnostics.objectBreakdownError));
  QVERIFY(!diagnostics.largestObjects.isEmpty());
  QVERIFY(diagnostics.objectBreakdownError.isEmpty());
  QVERIFY(!diagnostics.objectBreakdownError.contains(
    QStringLiteral("no such table"), Qt::CaseInsensitive));
  QVERIFY(!diagnostics.objectBreakdownError.contains(
    QStringLiteral("unable to execute"), Qt::CaseInsensitive));
  bool sawPortableEstimate = false;
  for (const DatabaseManager::StorageObjectFootprint& object : diagnostics.largestObjects)
  {
    QVERIFY(!object.name.isEmpty());
    QVERIFY(object.bytes > 0);
    if (object.type.contains(QStringLiteral("(estimated)")))
    {
      sawPortableEstimate = true;
      QVERIFY(object.type == QStringLiteral("table (estimated)")
              || object.type == QStringLiteral("index (estimated)"));
      if (object.type == QStringLiteral("table (estimated)"))
      {
        const bool hasPrecomputedCount =
          object.name == QStringLiteral("scan_discovery_sessions")
          || object.name == QStringLiteral("scan_discovery_file_spool")
          || object.name == QStringLiteral("scan_discovery_files")
          || object.name == QStringLiteral("scan_discovery_dirs")
          || object.name == QStringLiteral("file_directories")
          || object.name == QStringLiteral("files");
        if (!hasPrecomputedCount)
        {
          // A rowid estimate must never be shown as an exact table row count.
          QVERIFY2(object.rows == qint64{-1}, qPrintable(object.name));
        }
      }
    }
  }
  if (sawPortableEstimate)
  {
    // The deployed Qt SQLite plugin has no dbstat. The fallback must still return useful object
    // sizes with an explicit label.
    QVERIFY(diagnostics.largestObjects.size() <= 3);
  }
  bool dbstatAvailable = false;
  {
    ScopedDatabase probe(path);
    QVERIFY(probe.database.open());
    QSqlQuery dbstat(probe.database);
    dbstatAvailable = dbstat.exec(QStringLiteral("SELECT 1 FROM dbstat LIMIT 1"));
  }
  if (!dbstatAvailable)
  {
    QVERIFY(sawPortableEstimate);
  }

  const QString emptyPath = directory.filePath(QStringLiteral("storage-diagnostics-empty.sqlite"));
  {
    ScopedDatabase emptyDatabase(emptyPath);
    QVERIFY(emptyDatabase.database.open());
  }
  const DatabaseManager::StorageDiagnostics emptyDiagnostics =
    DatabaseManager::inspectStorageAtPath(emptyPath, 3);
  QVERIFY2(emptyDiagnostics.available, qPrintable(emptyDiagnostics.errorMessage));
  if (!emptyDiagnostics.objectBreakdownAvailable)
  {
    QVERIFY(emptyDiagnostics.largestObjects.isEmpty());
    QVERIFY(emptyDiagnostics.objectBreakdownError.contains(
      QStringLiteral("object page statistics"), Qt::CaseInsensitive));
    QVERIFY(!emptyDiagnostics.objectBreakdownError.contains(
      QStringLiteral("no such table"), Qt::CaseInsensitive));
    QVERIFY(!emptyDiagnostics.objectBreakdownError.contains(
      QStringLiteral("unable to execute"), Qt::CaseInsensitive));
  }
}

void DatabaseSchemaResetTests::storageDiagnosticsFailsClosedForNonRegularWalSidecar()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("storage-diagnostics-sidecar.sqlite"));
  QString error;
  QVERIFY2(createCurrentFixture(path, QStringLiteral("C:/photos"), &error), qPrintable(error));

  const QString walPath = path + QStringLiteral("-wal");
  QVERIFY2(QDir().mkpath(walPath), qPrintable(walPath));

  const DatabaseManager::StorageDiagnostics diagnostics =
    DatabaseManager::inspectStorageAtPath(path, 3);
  QVERIFY(!diagnostics.available);
  QCOMPARE(diagnostics.walBytes, qint64{-1});
  QVERIFY2(
    diagnostics.errorMessage.contains(QStringLiteral("WAL"), Qt::CaseInsensitive)
      && diagnostics.errorMessage.contains(QStringLiteral("regular"), Qt::CaseInsensitive)
      && diagnostics.errorMessage.contains(QStringLiteral("sidecar"), Qt::CaseInsensitive),
    qPrintable(diagnostics.errorMessage));
}

void DatabaseSchemaResetTests::incrementalVacuumCapsPagesAndRejectsNonIncremental()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());

  const QString noOpPath = directory.filePath(QStringLiteral("incremental-empty.sqlite"));
  {
    ScopedDatabase database(noOpPath);
    QVERIFY(database.database.open());
    QSqlQuery mode(database.database);
    QVERIFY2(
      mode.exec(QStringLiteral("PRAGMA auto_vacuum = INCREMENTAL")),
      qPrintable(mode.lastError().text()));
    const DatabaseManager::IncrementalVacuumResult result =
      DatabaseManager::incrementalVacuumAtSafeBoundary(database.database, 9000);
    QCOMPARE(result.requestedPages, 4096);
    QVERIFY(result.completed);
    QVERIFY(!result.attempted);
    QCOMPARE(result.freelistPagesBefore, qint64{0});
    QCOMPARE(result.freelistPagesAfter, qint64{0});
  }

  const QString incrementalPath = directory.filePath(QStringLiteral("incremental.sqlite"));
  {
    ScopedDatabase database(incrementalPath);
    QVERIFY(database.database.open());
    QString error;
    QVERIFY2(
      dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));

    QSqlQuery create(database.database);
    QVERIFY(create.exec(QStringLiteral("PRAGMA journal_mode=WAL")));
    QVERIFY(create.next());
    QCOMPARE(create.value(0).toString().toLower(), QStringLiteral("wal"));
    create.finish();
    QVERIFY(create.exec(QStringLiteral("PRAGMA synchronous=FULL")));
    QVERIFY2(
      create.exec(QStringLiteral(
        "CREATE TABLE vacuum_payload(id INTEGER PRIMARY KEY,payload BLOB NOT NULL)")),
      qPrintable(create.lastError().text()));
    QVERIFY(database.database.transaction());
    QSqlQuery insert(database.database);
    QVERIFY(insert.prepare(QStringLiteral("INSERT INTO vacuum_payload(payload) VALUES(?)")));
    const QByteArray payload(4096, 'v');
    for (int index = 0; index < 4096; ++index)
    {
      insert.bindValue(0, payload);
      QVERIFY2(insert.exec(), qPrintable(insert.lastError().text()));
    }
    QVERIFY(database.database.commit());
    QSqlQuery remove(database.database);
    QVERIFY2(remove.exec(QStringLiteral("DELETE FROM vacuum_payload")), qPrintable(remove.lastError().text()));

    QElapsedTimer vacuumTimer;
    vacuumTimer.start();
    const DatabaseManager::IncrementalVacuumResult result =
      DatabaseManager::incrementalVacuumAtSafeBoundary(database.database, 100000);
    const qint64 vacuumElapsedMs = vacuumTimer.elapsed();
    QCOMPARE(result.requestedPages, 4096);
    QVERIFY(result.attempted);
    QVERIFY2(result.completed, qPrintable(result.errorMessage));
    QVERIFY(result.freelistPagesBefore > 0);
    QCOMPARE(result.freelistPagesBefore - result.freelistPagesAfter, qint64{4096});
    QVERIFY(result.reclaimedBytes > 0);
    qInfo().nospace() << "Incremental vacuum requested=" << result.requestedPages
      << " reclaimed_pages=" << result.freelistPagesBefore - result.freelistPagesAfter
      << " initial_freelist=" << result.freelistPagesBefore
      << " reclaimed_bytes=" << result.reclaimedBytes
      << " checkpoint_wal_bytes=" << result.checkpoint.walBytesBefore
      << " elapsed_ms=" << vacuumElapsedMs;

    // The vacuum PRAGMA must be fully retired before its follow-up checkpoint
    // and before the caller can issue another statement on this connection.
    // This keeps a non-empty freelist from being reported as a self-pinned
    // writer/reader boundary.
    QSqlQuery followUp(database.database);
    QVERIFY2(
      followUp.exec(QStringLiteral("PRAGMA freelist_count")),
      qPrintable(followUp.lastError().text()));
    QVERIFY(followUp.next());
    QCOMPARE(followUp.value(0).toLongLong(), result.freelistPagesAfter);
    followUp.finish();

    // This helper never commits or rolls back the caller's transaction. The marker must still be
    // there until we undo it.
    QVERIFY(database.database.transaction());
    QVERIFY(create.exec(QStringLiteral("INSERT INTO vacuum_payload(payload) VALUES(X'01')")));
    const auto held = DatabaseManager::incrementalVacuumAtSafeBoundary(database.database, 8);
    QVERIFY(!held.completed);
    QVERIFY(!held.attempted);
    QVERIFY(!held.errorMessage.isEmpty());
    QCOMPARE(scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM vacuum_payload")), 1);
    QVERIFY(database.database.rollback());
    QCOMPARE(scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM vacuum_payload")), 0);
  }

  const QString nonIncrementalPath = directory.filePath(QStringLiteral("non-incremental.sqlite"));
  {
    ScopedDatabase database(nonIncrementalPath);
    QVERIFY(database.database.open());
    QSqlQuery create(database.database);
    QVERIFY2(
      create.exec(QStringLiteral("CREATE TABLE payload(id INTEGER PRIMARY KEY,payload BLOB)")),
      qPrintable(create.lastError().text()));
    const DatabaseManager::IncrementalVacuumResult result =
      DatabaseManager::incrementalVacuumAtSafeBoundary(database.database, 4096);
    QVERIFY(!result.completed);
    QVERIFY(!result.attempted);
    QVERIFY(result.errorMessage.contains(
      QStringLiteral("not in incremental auto-vacuum mode"), Qt::CaseInsensitive));
  }
}

void DatabaseSchemaResetTests::compactScanCacheRequiresConfirmationAndValidatesReplacement()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("compact.sqlite"));
  {
    ScopedDatabase database(path);
    QVERIFY(database.database.open());
    QString error;
    QVERIFY2(
      dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));
    QSqlQuery create(database.database);
    QVERIFY2(
      create.exec(QStringLiteral(
        "CREATE TABLE compact_payload(id INTEGER PRIMARY KEY,payload BLOB NOT NULL)")),
      qPrintable(create.lastError().text()));
    QVERIFY(database.database.transaction());
    QSqlQuery insert(database.database);
    QVERIFY(insert.prepare(QStringLiteral("INSERT INTO compact_payload(payload) VALUES(?)")));
    const QByteArray payload(4096, 'c');
    for (int index = 0; index < 4096; ++index)
    {
      insert.bindValue(0, payload);
      QVERIFY2(insert.exec(), qPrintable(insert.lastError().text()));
    }
    QVERIFY(database.database.commit());
    QSqlQuery remove(database.database);
    QVERIFY2(remove.exec(QStringLiteral("DELETE FROM compact_payload")), qPrintable(remove.lastError().text()));
  }

  const qint64 beforeBytes = QFileInfo(path).size();
  const DatabaseManager::CompactResult notConfirmed = DatabaseManager::compactScanCacheAtPath(
    path, DatabaseManager::CleanResetConfirmation::NotConfirmed, 0);
  QVERIFY(!notConfirmed.compacted);
  QVERIFY(notConfirmed.errorMessage.contains(QStringLiteral("not explicitly confirmed"), Qt::CaseInsensitive));
  QCOMPARE(QFileInfo(path).size(), beforeBytes);

  const DatabaseManager::CompactResult compacted = DatabaseManager::compactScanCacheAtPath(
    path, DatabaseManager::CleanResetConfirmation::Confirmed, 0);
  QVERIFY2(compacted.compacted, qPrintable(compacted.errorMessage));
  QVERIFY(compacted.sourceBytes >= beforeBytes);
  QVERIFY(compacted.compactedBytes > 0);
  QVERIFY(compacted.reclaimedBytes > 0);
  QVERIFY(!QFileInfo::exists(path + QStringLiteral(".scan-cache-reset-new")));
  QVERIFY(!QFileInfo::exists(path + QStringLiteral(".scan-cache-reset-backup")));

  const DatabaseManager::StorageDiagnostics diagnostics =
    DatabaseManager::inspectStorageAtPath(path, 1);
  QVERIFY2(diagnostics.available, qPrintable(diagnostics.errorMessage));
  QCOMPARE(diagnostics.schemaVersion, dedup::kCurrentDatabaseSchemaVersion);
  QCOMPARE(diagnostics.autoVacuumMode, 2);
  QVERIFY(diagnostics.reclaimableBytes <= diagnostics.allocatedBytes);
  {
    ScopedDatabase database(path);
    QVERIFY(database.database.open());
    QCOMPARE(scalarInt(database.database, QStringLiteral("PRAGMA auto_vacuum")), 2);
    QCOMPARE(scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM compact_payload")), 0);
    QSqlQuery quickCheck(database.database);
    QVERIFY(quickCheck.exec(QStringLiteral("PRAGMA quick_check")));
    QVERIFY(quickCheck.next());
    QCOMPARE(quickCheck.value(0).toString(), QStringLiteral("ok"));
  }
}

void DatabaseSchemaResetTests::compactScanCacheUpgradesLegacyAutoVacuumMode()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("compact-legacy-vacuum.sqlite"));
  {
    ScopedDatabase database(path);
    QVERIFY(database.database.open());
    QString error;
    QVERIFY2(
      dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));

    // A v9 cache from before the incremental-vacuum policy can still have the default NONE mode.
    // Put the fixture into that state so VACUUM INTO has to set the requested mode on its output.
    QSqlQuery mode(database.database);
    QVERIFY2(
      mode.exec(QStringLiteral("PRAGMA auto_vacuum = NONE")), qPrintable(mode.lastError().text()));
    QVERIFY2(
      mode.exec(QStringLiteral("VACUUM")), qPrintable(mode.lastError().text()));
    QCOMPARE(scalarInt(database.database, QStringLiteral("PRAGMA auto_vacuum")), 0);
  }

  const DatabaseManager::CompactResult compacted = DatabaseManager::compactScanCacheAtPath(
    path, DatabaseManager::CleanResetConfirmation::Confirmed, 0);
  QVERIFY2(compacted.compacted, qPrintable(compacted.errorMessage));
  {
    ScopedDatabase database(path);
    QVERIFY(database.database.open());
    QCOMPARE(scalarInt(database.database, QStringLiteral("PRAGMA auto_vacuum")), 2);
    QSqlQuery quickCheck(database.database);
    QVERIFY2(quickCheck.exec(QStringLiteral("PRAGMA quick_check")), qPrintable(quickCheck.lastError().text()));
    QVERIFY(quickCheck.next());
    QCOMPARE(quickCheck.value(0).toString(), QStringLiteral("ok"));
  }
}

void DatabaseSchemaResetTests::compactScanCacheReclaimsWalDatabase()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("compact-wal.sqlite"));
  QString error;
  {
    DatabaseManager manager(path);
    QVERIFY2(manager.initialize(&error), qPrintable(error));
  }
  {
    ScopedDatabase database(path);
    QVERIFY(database.database.open());
    QSqlQuery query(database.database);
    QVERIFY(query.exec(QStringLiteral("PRAGMA journal_mode")) && query.next());
    QCOMPARE(query.value(0).toString(), QStringLiteral("wal"));
    for (const char* sql :
         {"CREATE TABLE filler(payload BLOB)", "INSERT INTO filler VALUES(zeroblob(8388608))",
          "DROP TABLE filler", "PRAGMA wal_checkpoint(TRUNCATE)"})
      QVERIFY2(query.exec(QLatin1StringView(sql)), qPrintable(query.lastError().text()));
  }
  const DatabaseManager::CompactResult compacted = DatabaseManager::compactScanCacheAtPath(
    path, DatabaseManager::CleanResetConfirmation::Confirmed, 0);
  QVERIFY2(compacted.compacted, qPrintable(compacted.errorMessage));
  QVERIFY(compacted.reclaimedBytes >= 8'388'608);
}

void DatabaseSchemaResetTests::compactScanCacheRejectsDroppedValidationTrigger()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("compact-dropped-trigger.sqlite"));
  QString error;
  QVERIFY2(createCurrentFixture(path, QStringLiteral("C:/photos"), &error), qPrintable(error));
  {
    ScopedDatabase database(path);
    QVERIFY(database.database.open());
    QSqlQuery drop(database.database);
    QVERIFY2(
      drop.exec(QStringLiteral("DROP TRIGGER trg_scan_completion_queue_session_insert")),
      qPrintable(drop.lastError().text()));
  }
  const qint64 sourceBytes = QFileInfo(path).size();

  const DatabaseManager::CompactResult result = DatabaseManager::compactScanCacheAtPath(
    path, DatabaseManager::CleanResetConfirmation::Confirmed, 0);
  QVERIFY(!result.compacted);
  QVERIFY(result.errorMessage.contains(QStringLiteral("storage contract"), Qt::CaseInsensitive));
  QVERIFY(result.errorMessage.contains(QStringLiteral("contract"), Qt::CaseInsensitive));
  QCOMPARE(QFileInfo(path).size(), sourceBytes);
  QVERIFY(!QFileInfo::exists(path + QStringLiteral(".scan-cache-reset-new")));
  QVERIFY(!QFileInfo::exists(path + QStringLiteral(".scan-cache-reset-backup")));
}

void DatabaseSchemaResetTests::compactScanCacheRejectsWrongPublicationIndexDefinition()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("compact-wrong-index.sqlite"));
  QString error;
  QVERIFY2(createCurrentFixture(path, QStringLiteral("C:/photos"), &error), qPrintable(error));
  {
    ScopedDatabase database(path);
    QVERIFY(database.database.open());
    QSqlQuery alter(database.database);
    QVERIFY2(
      alter.exec(QStringLiteral("DROP INDEX idx_files_group_active")),
      qPrintable(alter.lastError().text()));
    QVERIFY2(
      alter.exec(QStringLiteral(
        "CREATE INDEX idx_files_group_active ON files(leaf_name)")),
      qPrintable(alter.lastError().text()));
  }
  const qint64 sourceBytes = QFileInfo(path).size();

  const DatabaseManager::CompactResult result = DatabaseManager::compactScanCacheAtPath(
    path, DatabaseManager::CleanResetConfirmation::Confirmed, 0);
  QVERIFY(!result.compacted);
  QVERIFY(result.errorMessage.contains(QStringLiteral("storage contract"), Qt::CaseInsensitive));
  QVERIFY(result.errorMessage.contains(QStringLiteral("contract"), Qt::CaseInsensitive));
  QCOMPARE(QFileInfo(path).size(), sourceBytes);
  QVERIFY(!QFileInfo::exists(path + QStringLiteral(".scan-cache-reset-new")));
  QVERIFY(!QFileInfo::exists(path + QStringLiteral(".scan-cache-reset-backup")));
}

void DatabaseSchemaResetTests::compactScanCacheRejectsIdenticallyCorruptedPublicationIndexes()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("compact-corrupt-index-pair.sqlite"));
  QString error;
  QVERIFY2(createCurrentFixture(path, QStringLiteral("C:/photos"), &error), qPrintable(error));
  {
    ScopedDatabase database(path);
    QVERIFY(database.database.open());
    QSqlQuery alter(database.database);
    QVERIFY2(
      alter.exec(QStringLiteral("DROP INDEX idx_files_group_active")),
      qPrintable(alter.lastError().text()));
    QVERIFY2(
      alter.exec(QStringLiteral("DROP INDEX idx_scan_publish_group_active")),
      qPrintable(alter.lastError().text()));
    QVERIFY2(
      alter.exec(QStringLiteral("CREATE INDEX idx_files_group_active ON files(leaf_name)")),
      qPrintable(alter.lastError().text()));
    QVERIFY2(
      alter.exec(QStringLiteral(
        "CREATE INDEX idx_scan_publish_group_active ON scan_publish_files(leaf_name)")),
      qPrintable(alter.lastError().text()));
  }
  const qint64 sourceBytes = QFileInfo(path).size();

  const DatabaseManager::CompactResult result = DatabaseManager::compactScanCacheAtPath(
    path, DatabaseManager::CleanResetConfirmation::Confirmed, 0);
  QVERIFY(!result.compacted);
  QVERIFY(result.errorMessage.contains(QStringLiteral("storage contract"), Qt::CaseInsensitive));
  QVERIFY(result.errorMessage.contains(QStringLiteral("contract"), Qt::CaseInsensitive));
  QCOMPARE(QFileInfo(path).size(), sourceBytes);
  QVERIFY(!QFileInfo::exists(path + QStringLiteral(".scan-cache-reset-new")));
  QVERIFY(!QFileInfo::exists(path + QStringLiteral(".scan-cache-reset-backup")));
}

void DatabaseSchemaResetTests::compactScanCacheRejectsIdenticallyCorruptedValidationTriggers()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("compact-corrupt-trigger-pair.sqlite"));
  QString error;
  QVERIFY2(createCurrentFixture(path, QStringLiteral("C:/photos"), &error), qPrintable(error));
  {
    ScopedDatabase database(path);
    QVERIFY(database.database.open());
    QSqlQuery alter(database.database);
    QVERIFY2(
      alter.exec(QStringLiteral("DROP TRIGGER trg_scan_completion_queue_session_insert")),
      qPrintable(alter.lastError().text()));
    QVERIFY2(
      alter.exec(QStringLiteral("DROP TRIGGER trg_scan_completion_queue_session_update")),
      qPrintable(alter.lastError().text()));
    QVERIFY2(
      alter.exec(QStringLiteral(
        "CREATE TRIGGER trg_scan_completion_queue_session_insert "
        "BEFORE INSERT ON scan_directory_completion_queue "
        "BEGIN SELECT RAISE(ABORT,'completion queue session mismatch'); END")),
      qPrintable(alter.lastError().text()));
    QVERIFY2(
      alter.exec(QStringLiteral(
        "CREATE TRIGGER trg_scan_completion_queue_session_update "
        "BEFORE UPDATE ON scan_directory_completion_queue "
        "BEGIN SELECT RAISE(ABORT,'completion queue session mismatch'); END")),
      qPrintable(alter.lastError().text()));
  }
  const qint64 sourceBytes = QFileInfo(path).size();

  const DatabaseManager::CompactResult result = DatabaseManager::compactScanCacheAtPath(
    path, DatabaseManager::CleanResetConfirmation::Confirmed, 0);
  QVERIFY(!result.compacted);
  QVERIFY(result.errorMessage.contains(QStringLiteral("storage contract"), Qt::CaseInsensitive));
  QVERIFY(result.errorMessage.contains(QStringLiteral("contract"), Qt::CaseInsensitive));
  QCOMPARE(QFileInfo(path).size(), sourceBytes);
  QVERIFY(!QFileInfo::exists(path + QStringLiteral(".scan-cache-reset-new")));
  QVERIFY(!QFileInfo::exists(path + QStringLiteral(".scan-cache-reset-backup")));
}

void DatabaseSchemaResetTests::compactScanCacheRejectsMalformedForeignKey()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("compact-malformed-fk.sqlite"));
  QString error;
  QVERIFY2(createCurrentFixture(path, QStringLiteral("C:/photos"), &error), qPrintable(error));
  {
    ScopedDatabase database(path);
    QVERIFY(database.database.open());
    QSqlQuery alter(database.database);
    QVERIFY2(
      alter.exec(QStringLiteral("DROP TABLE scan_change_queue")),
      qPrintable(alter.lastError().text()));
    QVERIFY2(
      alter.exec(QStringLiteral(
        "CREATE TABLE scan_change_queue("
        "id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "session_id INTEGER NOT NULL,"
        "volume_key BLOB NOT NULL,"
        "usn INTEGER NOT NULL,"
        "reason_mask INTEGER NOT NULL,"
        "file_id BLOB NOT NULL,"
        "parent_file_id BLOB NOT NULL,"
        "old_path_key BLOB,"
        "new_path_key BLOB,"
        "change_kind INTEGER NOT NULL,"
        "state INTEGER NOT NULL DEFAULT 0,"
        "error TEXT NOT NULL DEFAULT '',"
        "UNIQUE(session_id,volume_key,usn,file_id,reason_mask),"
        "FOREIGN KEY(session_id) REFERENCES scan_runs(id) ON DELETE CASCADE)")),
      qPrintable(alter.lastError().text()));
  }
  const qint64 sourceBytes = QFileInfo(path).size();

  const DatabaseManager::CompactResult result = DatabaseManager::compactScanCacheAtPath(
    path, DatabaseManager::CleanResetConfirmation::Confirmed, 0);
  QVERIFY(!result.compacted);
  QVERIFY(result.errorMessage.contains(QStringLiteral("storage contract"), Qt::CaseInsensitive));
  QVERIFY(result.errorMessage.contains(QStringLiteral("contract"), Qt::CaseInsensitive));
  QCOMPARE(QFileInfo(path).size(), sourceBytes);
  QVERIFY(!QFileInfo::exists(path + QStringLiteral(".scan-cache-reset-new")));
  QVERIFY(!QFileInfo::exists(path + QStringLiteral(".scan-cache-reset-backup")));
}

void DatabaseSchemaResetTests::interruptedRecoveryNeverInstallsNonIncrementalReplacement()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("recovery-non-incremental.sqlite"));
  const QString replacementPath = path + QStringLiteral(".scan-cache-reset-new");
  const QByteArray invalidMain("not a sqlite database");
  QFile mainFile(path);
  QVERIFY(mainFile.open(QIODevice::WriteOnly));
  QCOMPARE(mainFile.write(invalidMain), invalidMain.size());
  mainFile.close();

  QString error;
  QVERIFY2(createCurrentFixture(replacementPath, QStringLiteral("C:/replacement"), &error), qPrintable(error));
  {
    ScopedDatabase replacement(replacementPath);
    QVERIFY(replacement.database.open());
    QSqlQuery mode(replacement.database);
    QVERIFY2(
      mode.exec(QStringLiteral("PRAGMA auto_vacuum = NONE")),
      qPrintable(mode.lastError().text()));
    QVERIFY2(mode.exec(QStringLiteral("VACUUM")), qPrintable(mode.lastError().text()));
    QCOMPARE(scalarInt(replacement.database, QStringLiteral("PRAGMA auto_vacuum")), 0);
  }
  const QByteArray replacementHash = fileHash(replacementPath);

  DatabaseManager::CleanResetResult result;
  QVERIFY2(
    DatabaseManager::resetScanCacheAtPath(
      path, DatabaseManager::CleanResetConfirmation::Confirmed, &result, &error),
    qPrintable(error));
  QCOMPARE(QFileInfo(path).size(), 0);
  QVERIFY(!QFileInfo::exists(replacementPath));
  QCOMPARE(
    fileHash(result.damagedDatabasePath + QStringLiteral(".scan-cache-reset-new")),
    replacementHash);
  QFile verify(result.damagedDatabasePath);
  QVERIFY(verify.open(QIODevice::ReadOnly));
  QCOMPARE(verify.readAll(), invalidMain);
}

void DatabaseSchemaResetTests::compactScanCacheRejectsInsufficientReserveAndUnfinishedTrash()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());

  const QString reservePath = directory.filePath(QStringLiteral("reserve.sqlite"));
  {
    ScopedDatabase database(reservePath);
    QVERIFY(database.database.open());
    QString error;
    QVERIFY2(
      dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));
  }
  const qint64 beforeBytes = QFileInfo(reservePath).size();
  const DatabaseManager::CompactResult insufficient = DatabaseManager::compactScanCacheAtPath(
    reservePath,
    DatabaseManager::CleanResetConfirmation::Confirmed,
    std::numeric_limits<qint64>::max());
  QVERIFY(!insufficient.compacted);
  QVERIFY(insufficient.errorMessage.contains(QStringLiteral("requires"), Qt::CaseInsensitive));
  QCOMPARE(QFileInfo(reservePath).size(), beforeBytes);
  QVERIFY(!QFileInfo::exists(reservePath + QStringLiteral(".scan-cache-reset-new")));
  QVERIFY(!QFileInfo::exists(reservePath + QStringLiteral(".scan-cache-reset-backup")));

  const QString trashPath = directory.filePath(QStringLiteral("unfinished-trash.sqlite"));
  {
    ScopedDatabase database(trashPath);
    QVERIFY(database.database.open());
    QString error;
    QVERIFY2(
      dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));
    QSqlQuery journalSchema(database.database);
    QVERIFY2(
      journalSchema.exec(QStringLiteral(
        "CREATE TABLE trash_operations("
        "operation_id INTEGER PRIMARY KEY,state TEXT NOT NULL,created_at_ms INTEGER NOT NULL,"
        "updated_at_ms INTEGER NOT NULL,finished_at_ms INTEGER,error TEXT NOT NULL DEFAULT '')")),
      qPrintable(journalSchema.lastError().text()));
    QSqlQuery unfinished(database.database);
    QVERIFY2(
      unfinished.exec(QStringLiteral(
        "INSERT INTO trash_operations"
        "(operation_id,state,created_at_ms,updated_at_ms,finished_at_ms,error) "
        "VALUES(901,'pending',1,1,NULL,'')")),
      qPrintable(unfinished.lastError().text()));
  }
  const qint64 trashBytes = QFileInfo(trashPath).size();
  const DatabaseManager::CompactResult blocked = DatabaseManager::compactScanCacheAtPath(
    trashPath, DatabaseManager::CleanResetConfirmation::Confirmed, 0);
  QVERIFY(!blocked.compacted);
  QVERIFY(blocked.errorMessage.contains(QStringLiteral("Trash recovery is incomplete"), Qt::CaseInsensitive));
  QCOMPARE(QFileInfo(trashPath).size(), trashBytes);
  QVERIFY(!QFileInfo::exists(trashPath + QStringLiteral(".scan-cache-reset-new")));
  QVERIFY(!QFileInfo::exists(trashPath + QStringLiteral(".scan-cache-reset-backup")));
}

void DatabaseSchemaResetTests::cacheValidationUsesCanonicalCursorAndAtomicOutcomes()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  ScopedDatabase database(directory.filePath(QStringLiteral("cache-validation.sqlite")));
  QVERIFY(database.database.open());
  QString error;
  QVERIFY2(
    dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));

  QSqlQuery run(database.database);
  QVERIFY(run.exec(QStringLiteral(
    "INSERT INTO scan_runs(started_ms,finished_ms,media_mode,is_partial) VALUES(1,2,0,0)")));
  const QString root = QDir(directory.path()).absolutePath().replace(QLatin1Char('\\'), QLatin1Char('/'));
  const QString samePath = root + QStringLiteral("/same.jpg");
  const QString changedPath = root + QStringLiteral("/changed.jpg");
  const QString missingPath = root + QStringLiteral("/missing.jpg");
  const QString unavailablePath = root + QStringLiteral("/unavailable.jpg");
  const QString scope = root + QStringLiteral("/scope");
  const auto scopeKey = dedup::binaryPathKeyForDatabase(QStringView(scope));
  QVERIFY(scopeKey.has_value());

  auto insertFile = [&](const QString& path, const qint64 rowId) {
    qint64 fileDirId = 0;
    QString fileLeafName;
    QString dirError;
    QVERIFY2(
      dedup::ensureFileDirectoryForPath(
        database.database, path, &fileDirId, &fileLeafName, &dirError),
      qPrintable(dirError));
    QSqlQuery insert(database.database);
    QVERIFY(insert.prepare(QStringLiteral(
      "INSERT INTO files(file_id,dir_id,leaf_name,hash,size_bytes,media_type,width,height,"
      "volume_serial,physical_file_id,change_time_100ns,link_count,reparse_tag,last_seen_run) "
      "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,1)")));
    insert.bindValue(0, rowId);
    insert.bindValue(1, fileDirId);
    insert.bindValue(2, fileLeafName);
    insert.bindValue(
      3,
      QByteArray::fromHex(
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"));
    insert.bindValue(4, 10);
    insert.bindValue(5, 1);
    insert.bindValue(6, -1);
    insert.bindValue(7, -1);
    insert.bindValue(8, 7);
    insert.bindValue(9, QByteArray(16, '\x01'));
    insert.bindValue(10, 11);
    insert.bindValue(11, 1);
    insert.bindValue(12, 0);
    QVERIFY2(insert.exec(), qPrintable(insert.lastError().text()));
  };
  insertFile(samePath, 1);
  insertFile(changedPath, 2);
  insertFile(missingPath, 3);
  insertFile(unavailablePath, 4);

  // The verifier reaches each untracked page through idx_file_directories_dir_key and
  // idx_files_dir_leaf_unique. It must not start at last_seen_run.
  QSqlQuery plan(database.database);
  QVERIFY(plan.exec(QStringLiteral(
    "EXPLAIN QUERY PLAN SELECT files.file_id,dir.dir_key,files.leaf_name "
    "FROM file_directories AS dir INDEXED BY idx_file_directories_dir_key "
    "JOIN files AS files INDEXED BY idx_files_dir_leaf_unique ON files.dir_id=dir.dir_id "
    "JOIN scan_runs AS completed_run "
    "ON completed_run.id=files.last_seen_run AND completed_run.finished_ms>0 "
    "WHERE dir.dir_path IS NOT NULL AND dir.dir_path<>'' "
    "AND dir.dir_key IS NOT NULL AND length(dir.dir_key)>0 "
    "AND files.leaf_name IS NOT NULL AND files.leaf_name<>'' "
    "ORDER BY dir.dir_key ASC,files.leaf_name ASC LIMIT 64")));
  QStringList planDetails;
  while (plan.next())
  {
    planDetails.push_back(plan.value(3).toString());
  }
  const QString planText = planDetails.join(QStringLiteral(" | "));
  QVERIFY2(planText.contains(QStringLiteral("idx_file_directories_dir_key")), qPrintable(planText));
  QVERIFY2(planText.contains(QStringLiteral("idx_files_dir_leaf_unique")), qPrintable(planText));
  QVERIFY2(!planText.contains(QStringLiteral("idx_files_seen")), qPrintable(planText));
  QVERIFY2(!planText.contains(QStringLiteral("TEMP B-TREE"), Qt::CaseInsensitive), qPrintable(planText));

  DatabaseManager::CacheCleanupOptions firstOptions;
  firstOptions.maxCheckedPaths = 2;
  firstOptions.resumeAfterRowId = 0;
  firstOptions.sweepSeeds.push_back(
    DatabaseManager::CacheCleanupResult::SweepSeed{
      *scopeKey, scope, 7, QByteArray(16, '\x01'), true, {}});
  const auto probe = [scope, scopeKey](const DatabaseManager::CacheValidationRow& row) {
    DatabaseManager::CacheValidationObservation observation;
    observation.scopeLocator = scope;
    observation.scopePathKey = *scopeKey;
    if (row.path.endsWith(QStringLiteral("same.jpg")))
    {
      observation.state = dedup::LocalFileState::RegularFile;
      observation.metadataMatches = true;
    }
    else if (row.path.endsWith(QStringLiteral("changed.jpg")))
    {
      observation.state = dedup::LocalFileState::RegularFile;
      observation.metadataMatches = false;
      observation.reason = DatabaseManager::CacheCleanupResult::FindingReason::Changed;
    }
    else if (row.path.endsWith(QStringLiteral("missing.jpg")))
    {
      observation.state = dedup::LocalFileState::MissingOrNotRegularFile;
      observation.reason = DatabaseManager::CacheCleanupResult::FindingReason::Missing;
    }
    else
    {
      observation.state = dedup::LocalFileState::Unknown;
      observation.reason = DatabaseManager::CacheCleanupResult::FindingReason::Unavailable;
      observation.detail = QStringLiteral("fixture unavailable");
    }
    return observation;
  };

  const auto first = DatabaseManager::verifyStaleCacheRowsFromDatabase(
    database.database, nullptr, probe, {}, firstOptions);
  QCOMPARE(first.checkedPaths, 2);
  QVERIFY(first.moreRemaining);
  QVERIFY(!first.resumeAfterPathKeyBlob.isEmpty());
  QVERIFY(first.resumeAfterRowId > 0);

  DatabaseManager::CacheCleanupOptions secondOptions;
  secondOptions.maxCheckedPaths = 8;
  secondOptions.resumeAfterPathKeyBlob = first.resumeAfterPathKeyBlob;
  secondOptions.resumeAfterRowId = first.resumeAfterRowId;
  secondOptions.sweepSeeds = firstOptions.sweepSeeds;
  const auto second = DatabaseManager::verifyStaleCacheRowsFromDatabase(
    database.database, nullptr, probe, {}, secondOptions);
  QCOMPARE(second.checkedPaths, 2);
  QCOMPARE(first.checkedPaths + second.checkedPaths, 4);
  QVERIFY2(
    DatabaseManager::applyCacheValidationResultToDatabase(
      database.database, first, &error, nullptr),
    qPrintable(error));
  QVERIFY2(
    DatabaseManager::applyCacheValidationResultToDatabase(
      database.database, second, &error, nullptr),
    qPrintable(error));
  QCOMPARE(scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM files")), 2);
  QCOMPARE(
    scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM cache_validation_findings")),
    1);
  QCOMPARE(
    scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM cache_validation_requeue")),
    1);
  const auto summary = DatabaseManager::loadCacheValidationScopeSummariesFromDatabase(
    database.database, nullptr);
  QVERIFY(summary.schemaAvailable);
  QCOMPARE(summary.scopes.size(), 1);
  QCOMPARE(summary.scopes.first().scopePathKey, *scopeKey);
  QCOMPARE(summary.scopes.first().checkedCount, qint64{4});
  QCOMPARE(summary.scopes.first().removedCount, qint64{1});
  QCOMPARE(summary.scopes.first().changedCount, qint64{1});
  QCOMPARE(summary.scopes.first().unresolvedCount, qint64{1});
  QCOMPARE(summary.scopes.first().activeFindingCount, qint64{1});
  QVERIFY(summary.scopes.first().available);
  QVERIFY(summary.scopes.first().cursorPathKey.isEmpty());
  QCOMPARE(summary.scopes.first().cursorRowId, qint64{0});
}

void DatabaseSchemaResetTests::cacheValidationExcludedReasonRoutesToExcludedPathKeysAndDeletesRow()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  ScopedDatabase database(directory.filePath(QStringLiteral("excluded-reason-cache.sqlite")));
  QVERIFY(database.database.open());
  QString error;
  QVERIFY2(dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));

  QSqlQuery seed(database.database);
  QVERIFY2(seed.exec(QStringLiteral(
             "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode,is_partial) "
             "VALUES(1,1,2,0,0)")),
           qPrintable(seed.lastError().text()));
  const QString scope = QDir(directory.path()).absolutePath();
  const auto scopeKey = dedup::binaryPathKeyForDatabase(QStringView(scope));
  QVERIFY(scopeKey.has_value());
  const QString keptPath = QDir(scope).filePath(QStringLiteral("kept.jpg"));
  const QString skippedPath = QDir(scope).filePath(QStringLiteral("skip/hidden.jpg"));
  const QByteArray digest = QByteArray::fromHex(QByteArray(64, 'b'));
  const auto insertFile = [&](const QString& path, const qint64 fileId) {
    qint64 dirId = 0;
    QString leafName;
    QVERIFY2(dedup::ensureFileDirectoryForPath(database.database, path, &dirId, &leafName, &error),
             qPrintable(error));
    QSqlQuery insert(database.database);
    QVERIFY(insert.prepare(QStringLiteral(
      "INSERT INTO files(file_id,dir_id,leaf_name,hash,size_bytes,media_type,width,height,"
      "volume_serial,physical_file_id,change_time_100ns,link_count,reparse_tag,last_seen_run) "
      "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,1)")));
    insert.bindValue(0, fileId);
    insert.bindValue(1, dirId);
    insert.bindValue(2, leafName);
    insert.bindValue(3, digest);
    insert.bindValue(4, 128);
    insert.bindValue(5, 1);
    insert.bindValue(6, -1);
    insert.bindValue(7, -1);
    insert.bindValue(8, 7);
    insert.bindValue(9, QByteArray(16, '\x01'));
    insert.bindValue(10, 11);
    insert.bindValue(11, 1);
    insert.bindValue(12, 0);
    QVERIFY2(insert.exec(), qPrintable(insert.lastError().text()));
  };
  insertFile(keptPath, 1);
  insertFile(skippedPath, 2);

  DatabaseManager::CacheCleanupOptions options;
  options.maxCheckedPaths = 8;
  options.sweepSeeds.push_back(DatabaseManager::CacheCleanupResult::SweepSeed{
    *scopeKey, scope, 7, QByteArray(16, '\x01'), true, {}});
  const auto probe = [scope, scopeKey](const DatabaseManager::CacheValidationRow& row) {
    DatabaseManager::CacheValidationObservation observation;
    observation.scopeLocator = scope;
    observation.scopePathKey = *scopeKey;
    if (row.path.endsWith(QStringLiteral("hidden.jpg"), Qt::CaseInsensitive))
    {
      observation.state = dedup::LocalFileState::MissingOrNotRegularFile;
      observation.reason = DatabaseManager::CacheCleanupResult::FindingReason::Excluded;
      observation.detail = QStringLiteral("The cached path is under a skipped folder.");
    }
    else
    {
      observation.state = dedup::LocalFileState::RegularFile;
      observation.metadataMatches = true;
    }
    return observation;
  };
  const auto verified = DatabaseManager::verifyStaleCacheRowsFromDatabase(
    database.database, nullptr, probe, {}, options);
  QCOMPARE(verified.checkedPaths, 2);
  QCOMPARE(verified.verifiedPathKeys.size(), 1);
  QCOMPARE(dedup::normalizePathForCompare(verified.verifiedPathKeys.first()),
           dedup::normalizePathForCompare(keptPath));
  QVERIFY(verified.stalePathKeys.isEmpty());
  QCOMPARE(verified.excludedPathKeys.size(), 1);
  QCOMPARE(dedup::normalizePathForCompare(verified.excludedPathKeys.first()),
           dedup::normalizePathForCompare(skippedPath));
  QVERIFY(verified.unresolvedFindings.isEmpty());
  QCOMPARE(verified.sweepProgress.size(), 1);
  QCOMPARE(verified.sweepProgress.first().removedPaths, qint64{1});

  DatabaseManager::CacheCleanupResult publication;
  QVERIFY2(DatabaseManager::applyCacheValidationResultToDatabase(
             database.database, verified, &error, nullptr, &publication),
           qPrintable(error));
  QCOMPARE(scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM files")), 1);
  QCOMPARE(publication.affectedDuplicateGroups.size(), 1);
  QCOMPARE(publication.affectedDuplicateGroups.first().occurrencesBefore, qint64{2});
  QCOMPARE(publication.affectedDuplicateGroups.first().occurrencesAfter, qint64{1});
}

void DatabaseSchemaResetTests::invalidCacheCleanupUsesPartialIndexAndRemainsBounded()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  ScopedDatabase database(directory.filePath(QStringLiteral("invalid-cache-cleanup.sqlite")));
  QVERIFY(database.database.open());
  QString error;
  QVERIFY2(
    dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));

  const QStringList invalidPredicates{
    QStringLiteral("dir_id <= 0"),
    QStringLiteral("leaf_name = ''"),
    QStringLiteral("size_bytes < 0"),
    QStringLiteral("media_type NOT IN (1, 2)"),
    QStringLiteral("length(hash) <> 32"),
  };

  // Each term on its own implies the OR-connected partial-index predicate, so SQLite can use the
  // anomaly index. It doesn't have to scan the multi-million-row files table or reject INDEXED BY
  // as unsatisfiable.
  for (const QString& predicate : invalidPredicates)
  {
    QSqlQuery plan(database.database);
    const bool planned = plan.exec(
      QStringLiteral(
        "EXPLAIN QUERY PLAN SELECT file_id FROM files "
        "INDEXED BY idx_files_invalid_cache_rows WHERE ")
      + predicate + QStringLiteral(" LIMIT 1"));
    QVERIFY2(
      planned,
      qPrintable(QStringLiteral("%1: %2").arg(predicate, plan.lastError().text())));
    QStringList details;
    while (plan.next())
    {
      details.push_back(plan.value(3).toString());
    }
    const QString planText = details.join(QStringLiteral(" | "));
    QVERIFY2(
      planText.contains(QStringLiteral("idx_files_invalid_cache_rows")), qPrintable(planText));
    QVERIFY2(
      !planText.contains(QStringLiteral("TEMP B-TREE"), Qt::CaseInsensitive), qPrintable(planText));
  }

  qint64 invalidTestDirId = 0;
  QString ignoredLeaf;
  QVERIFY2(
    dedup::ensureFileDirectoryForPath(
      database.database, QStringLiteral("C:/invalid-test/probe.jpg"), &invalidTestDirId, &ignoredLeaf, &error),
    qPrintable(error));
  const QByteArray validHash(32, static_cast<char>(0xAA));
  auto insert = [&](const qint64 dirIdValue,
                    const QString& leafName,
                    const QByteArray& hash,
                    const qint64 size,
                    const int mediaType) {
    QSqlQuery query(database.database);
    QVERIFY(query.prepare(QStringLiteral(
      "INSERT INTO files(dir_id,leaf_name,hash,size_bytes,media_type) VALUES(?,?,?,?,?)")));
    query.bindValue(0, dirIdValue);
    query.bindValue(1, leafName);
    query.bindValue(2, hash);
    query.bindValue(3, size);
    query.bindValue(4, mediaType);
    QVERIFY2(query.exec(), qPrintable(query.lastError().text()));
  };

  insert(invalidTestDirId, QStringLiteral("valid.jpg"), validHash, 1, 1);
  insert(0, QStringLiteral("no-dir.jpg"), validHash, 1, 1);
  insert(invalidTestDirId, QStringLiteral(""), validHash, 1, 1);
  insert(invalidTestDirId, QStringLiteral("negative-size.jpg"), validHash, -1, 1);
  insert(invalidTestDirId, QStringLiteral("invalid-media.jpg"), validHash, 1, 3);
  insert(invalidTestDirId, QStringLiteral("empty-hash.jpg"), QByteArray("", 0), 1, 1);

  const QString invalidWhere = invalidPredicates.join(QStringLiteral(" OR "));
  QCOMPARE(
    scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM files WHERE ") + invalidWhere),
    5);

  const std::atomic_bool cancelled{true};
  QCOMPARE(
    DatabaseManager::deleteInvalidCacheRowsFromDatabase(database.database, 3, &error, &cancelled),
    0);
  QCOMPARE(
    scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM files WHERE ") + invalidWhere),
    5);

  error.clear();
  QCOMPARE(
    DatabaseManager::deleteInvalidCacheRowsFromDatabase(database.database, 3, &error), 3);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(
    scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM files WHERE ") + invalidWhere),
    2);
  QCOMPARE(scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM files")), 3);

  error.clear();
  QCOMPARE(
    DatabaseManager::deleteInvalidCacheRowsFromDatabase(database.database, 64, &error), 2);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(
    scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM files WHERE ") + invalidWhere),
    0);
  QCOMPARE(scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM files")), 1);
  QCOMPARE(
    scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM files WHERE leaf_name='valid.jpg'")),
    1);
}

void DatabaseSchemaResetTests::intrinsicProtectedSqlFilterUsesExactRootComponent()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  ScopedDatabase database(directory.filePath(QStringLiteral("intrinsic-path-filter.sqlite")));
  QVERIFY(database.database.open());
  QString error;
  QVERIFY2(
    dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));

  const QByteArray duplicateHash = testSha256Digest(0xAA);
  const QStringList applicationDirectories = dedup::intrinsicApplicationDirectoryPrefixes();
  QVERIFY(!applicationDirectories.isEmpty());
  const IntrinsicDuplicateGroupFixture fixture =
    makeIntrinsicDuplicateGroupFixture(directory.path(), applicationDirectories);
  QVERIFY2(
    seedIntrinsicDuplicateGroupFixture(database.database, fixture, duplicateHash, 42, &error),
    qPrintable(error));

  // The root component is protected, but a directory with the same name below the share/user root
  // is ordinary user data and must stay queryable.
  const QStringList issuePaths{
    QStringLiteral("//server/share/Windows"),
    QStringLiteral("//server/share/users/Windows"),
    QStringLiteral("//?/UNC/server/share/Windows"),
    QStringLiteral("//?/UNC/server/share/users/Windows"),
    QStringLiteral("C:/Windows"),
    QStringLiteral("C:/Users/Windows")};
  QSqlQuery issues(database.database);
  QVERIFY(issues.prepare(QStringLiteral(
    "INSERT INTO scan_directory_issues("
    "session_id,scope_ordinal,scope_path_key,directory_path_key,scope_locator,"
    "directory_locator,reason_category,reason_text,first_seen_ms,last_seen_ms,occurrence_count) "
    "VALUES(1,0,?,?,?, ?,0,'test issue',1,1,1)")));
  for (qsizetype index = 0; index < issuePaths.size(); ++index)
  {
    issues.bindValue(0, QByteArray("scope-") + QByteArray::number(index));
    issues.bindValue(1, QByteArray("directory-") + QByteArray::number(index));
    issues.bindValue(
      2,
      index < 2
        ? QStringLiteral("//server/share")
        : (index < 4 ? QStringLiteral("//?/UNC/server/share") : QStringLiteral("C:/")));
    issues.bindValue(3, issuePaths.at(index));
    QVERIFY2(issues.exec(), qPrintable(issues.lastError().text()));
    issues.finish();
  }

  const DatabaseManager::DirectoryIssueCounts counts =
    DatabaseManager::countDirectoryIssuesFromDatabase(database.database, 1);
  QVERIFY2(counts.errorMessage.isEmpty(), qPrintable(counts.errorMessage));
  QCOMPARE(counts.activeCount, qint64{3});
  QCOMPARE(counts.totalHistoryCount, qint64{3});

  DatabaseManager::DirectoryIssuePageRequest issueRequest;
  issueRequest.currentSessionId = 1;
  issueRequest.pageSize = 16;
  const DatabaseManager::DirectoryIssuePage issuePage =
    DatabaseManager::loadDirectoryIssuePageFromDatabase(database.database, issueRequest);
  QVERIFY2(issuePage.errorMessage.isEmpty(), qPrintable(issuePage.errorMessage));
  QCOMPARE(issuePage.rows.size(), 3);
  const QStringList visibleIssuePaths{
    issuePage.rows.at(0).directoryLocator,
    issuePage.rows.at(1).directoryLocator,
    issuePage.rows.at(2).directoryLocator};
  QVERIFY(visibleIssuePaths.contains(QStringLiteral("//server/share/users/Windows")));
  QVERIFY(visibleIssuePaths.contains(QStringLiteral("//?/UNC/server/share/users/Windows")));
  QVERIFY(visibleIssuePaths.contains(QStringLiteral("C:/Users/Windows")));
  QVERIFY(!visibleIssuePaths.contains(QStringLiteral("//server/share/Windows")));
  QVERIFY(!visibleIssuePaths.contains(QStringLiteral("//?/UNC/server/share/Windows")));
  QVERIFY(!visibleIssuePaths.contains(QStringLiteral("C:/Windows")));

  qint64 totalGroupCount = -1;
  error.clear();
  const QVector<dedup::DuplicateGroup> groups = DatabaseManager::loadDuplicateGroupsFromDatabase(
    database.database,
    dedup::MediaMode::Both,
    {},
    {},
    1,
    &error,
    nullptr,
    0,
    0,
    &totalGroupCount,
    true);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  const int expectedVisibleFileCount = static_cast<int>(fixture.visiblePaths.size());
  const int expectedProtectedFileCount = static_cast<int>(fixture.allPaths.size())
                                         - expectedVisibleFileCount;
  QCOMPARE(groups.size(), 1);
  QCOMPARE(totalGroupCount, qint64{1});
  QCOMPARE(groups.constFirst().sizeBytes, 42);
  QCOMPARE(groups.constFirst().occurrences, expectedVisibleFileCount);
  QCOMPARE(
    groups.constFirst().totalBytes,
    static_cast<qint64>(expectedVisibleFileCount) * 42);
  const QVector<dedup::DuplicateFile> visibleFiles =
    DatabaseManager::loadFilesForGroupFromDatabase(database.database, groups.constFirst());
  QCOMPARE(visibleFiles.size(), expectedVisibleFileCount);
  QStringList visibleFilePaths;
  for (const dedup::DuplicateFile& file : visibleFiles)
  {
    visibleFilePaths.push_back(file.path);
  }
  for (const QString& visiblePath : fixture.visiblePaths)
  {
    QVERIFY(visibleFilePaths.contains(visiblePath));
  }
  for (const QString& hiddenPath : fixture.allPaths)
  {
    if (!fixture.visiblePaths.contains(hiddenPath))
    {
      QVERIFY(!visibleFilePaths.contains(hiddenPath));
    }
  }

  // Legacy protected rows are removed in small writer quanta. The first page must select protected
  // candidates directly. Filtering in C++ would use the page up on ordinary rows.
  QString pruneError;
  const auto firstPrune = DatabaseManager::pruneIntrinsicProtectedRowsFromDatabase(
    database.database, 1, &pruneError);
  QVERIFY2(pruneError.isEmpty(), qPrintable(pruneError));
  QCOMPARE(firstPrune.cacheRowsRemoved, 1);
  QVERIFY(firstPrune.moreRemaining);
  const auto secondPrune = DatabaseManager::pruneIntrinsicProtectedRowsFromDatabase(
    database.database, 64, &pruneError);
  QVERIFY2(pruneError.isEmpty(), qPrintable(pruneError));
  QCOMPARE(secondPrune.cacheRowsRemoved, expectedProtectedFileCount - 1);
  QCOMPARE(secondPrune.issueRowsRemoved, 3);
  QVERIFY(!secondPrune.moreRemaining);
  QCOMPARE(
    scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM files")),
    expectedVisibleFileCount);
  QCOMPARE(
    scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues")),
    3);
}

void DatabaseSchemaResetTests::intrinsicProtectedSqlFilterLegacyFallbackPreservesDuplicateGroupAggregate()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  ScopedDatabase database(
    directory.filePath(QStringLiteral("intrinsic-path-filter-legacy.sqlite")));
  QVERIFY(database.database.open());
  QString error;
  QVERIFY2(
    dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));

  // Simulates a legacy cache without the additive validation tables. The current files/hash layout
  // stays, so this covers only the validation-filter fallback and no full legacy schema migration.
  QSqlQuery drop(database.database);
  QVERIFY2(
    drop.exec(QStringLiteral("DROP TABLE IF EXISTS cache_validation_findings")),
    qPrintable(drop.lastError().text()));
  QVERIFY2(
    drop.exec(QStringLiteral("DROP TABLE IF EXISTS cache_validation_sweeps")),
    qPrintable(drop.lastError().text()));

  const QByteArray duplicateHash = testSha256Digest(0xAA);
  const QStringList applicationDirectories = dedup::intrinsicApplicationDirectoryPrefixes();
  QVERIFY(!applicationDirectories.isEmpty());
  const IntrinsicDuplicateGroupFixture fixture =
    makeIntrinsicDuplicateGroupFixture(directory.path(), applicationDirectories);
  QVERIFY2(
    seedIntrinsicDuplicateGroupFixture(database.database, fixture, duplicateHash, 42, &error),
    qPrintable(error));

  const int expectedVisibleFileCount = static_cast<int>(fixture.visiblePaths.size());
  qint64 totalGroupCount = -1;
  error.clear();
  const QVector<dedup::DuplicateGroup> groups = DatabaseManager::loadDuplicateGroupsFromDatabase(
    database.database,
    dedup::MediaMode::Both,
    {},
    {},
    1,
    &error,
    nullptr,
    0,
    0,
    &totalGroupCount,
    true);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(groups.size(), 1);
  QCOMPARE(totalGroupCount, qint64{1});
  QCOMPARE(groups.constFirst().sizeBytes, 42);
  QCOMPARE(groups.constFirst().occurrences, expectedVisibleFileCount);
  QCOMPARE(
    groups.constFirst().totalBytes,
    static_cast<qint64>(expectedVisibleFileCount) * 42);

  const QVector<dedup::DuplicateFile> visibleFiles =
    DatabaseManager::loadFilesForGroupFromDatabase(database.database, groups.constFirst());
  QCOMPARE(visibleFiles.size(), expectedVisibleFileCount);
  QStringList visibleFilePaths;
  for (const dedup::DuplicateFile& file : visibleFiles)
  {
    visibleFilePaths.push_back(file.path);
  }
  for (const QString& visiblePath : fixture.visiblePaths)
  {
    QVERIFY(visibleFilePaths.contains(visiblePath));
  }
  for (const QString& hiddenPath : fixture.allPaths)
  {
    if (!fixture.visiblePaths.contains(hiddenPath))
    {
      QVERIFY(!visibleFilePaths.contains(hiddenPath));
    }
  }
}

void DatabaseSchemaResetTests::intrinsicProtectedSqlFilterFailsClosedForDotAliases()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  ScopedDatabase database(directory.filePath(QStringLiteral("intrinsic-dot-alias-filter.sqlite")));
  QVERIFY(database.database.open());
  QString error;
  QVERIFY2(
    dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));

  const QStringList applicationDirectories = dedup::intrinsicApplicationDirectoryPrefixes();
  QVERIFY(!applicationDirectories.isEmpty());
  const QString applicationDirectory = applicationDirectories.constFirst();
  const QFileInfo applicationInfo(applicationDirectory);
  const QString applicationAlias = applicationDirectory + QStringLiteral("/../")
                                  + applicationInfo.fileName()
                                  + QStringLiteral("/legacy-alias.bin");
  const QStringList paths{
    QStringLiteral("C:/foo/../Windows/hidden-dotdot.jpg"),
    QStringLiteral("C:/foo/./Windows/hidden-dot.jpg"),
    applicationAlias,
    QStringLiteral("C:/Users/Windows/visible-nested.jpg"),
    QStringLiteral("C:/ordinary/visible.jpg")};

  QSqlQuery insert(database.database);
  QVERIFY(insert.prepare(QStringLiteral(
    "INSERT INTO files(dir_id,leaf_name,hash,size_bytes,media_type) VALUES(?,?,?,?,1)")));
  for (qsizetype index = 0; index < paths.size(); ++index)
  {
    const QString& fullPath = paths.at(index);
    const qsizetype slash =
      qMax(fullPath.lastIndexOf(QLatin1Char('/')), fullPath.lastIndexOf(QLatin1Char('\\')));
    const QString dirPath = slash >= 0 ? fullPath.left(slash + 1) : QString{};
    const QString leafName = slash >= 0 ? fullPath.mid(slash + 1) : fullPath;
    const QByteArray dirKey =
      dedup::binaryPathKeyForDatabase(QStringView(dirPath))
        .value_or(QByteArray("dot-alias-") + QByteArray::number(index));
    qint64 dirId = 0;
    QString dirError;
    QVERIFY2(
      dedup::ensureFileDirectoryId(database.database, dirPath, dirKey, &dirId, &dirError),
      qPrintable(dirError));
    insert.bindValue(0, dirId);
    insert.bindValue(1, leafName);
    insert.bindValue(2, testSha256Digest(0xBB));
    insert.bindValue(3, 8);
    QVERIFY2(insert.exec(), qPrintable(insert.lastError().text()));
    insert.finish();
  }

  const QString policy =
    dedup::intrinsicProtectedPathSqlClause(QStringLiteral("(dir.dir_path || files.leaf_name)"));
  QSqlQuery visible(database.database);
  QVERIFY(visible.prepare(QStringLiteral(
    "SELECT dir.dir_path || files.leaf_name FROM files "
    "JOIN file_directories AS dir ON dir.dir_id = files.dir_id "
    "WHERE %1 ORDER BY files.rowid").arg(policy)));
  QVERIFY2(visible.exec(), qPrintable(visible.lastError().text()));
  QStringList visiblePaths;
  while (visible.next())
  {
    visiblePaths.push_back(visible.value(0).toString());
  }

  // Dot aliases are not canonical saved locators, so the SQL readers leave them out on purpose.
  // Otherwise an alias of a protected root (or the process directory) could become actionable
  // before native authorization can prove its component stack.
  const QStringList expectedVisiblePaths{
    QStringLiteral("C:/Users/Windows/visible-nested.jpg"),
    QStringLiteral("C:/ordinary/visible.jpg")};
  QCOMPARE(visiblePaths, expectedVisiblePaths);
}

void DatabaseSchemaResetTests::intrinsicProtectedSqlFilterHidesOnlyCurrentApplicationDirectoryPrefix()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  ScopedDatabase database(directory.filePath(QStringLiteral("intrinsic-app-path-filter.sqlite")));
  QVERIFY(database.database.open());
  QString error;
  QVERIFY2(
    dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));

  const QStringList applicationDirectories = dedup::intrinsicApplicationDirectoryPrefixes();
  QVERIFY(!applicationDirectories.isEmpty());
  const QString visibleLookalike = QDir::fromNativeSeparators(
    QDir(directory.path()).filePath(
      QFileInfo(applicationDirectories.constFirst()).fileName()
      + QStringLiteral("/visible-lookalike.jpg")));

  QSqlQuery insert(database.database);
  QVERIFY(insert.prepare(QStringLiteral(
    "INSERT INTO files(dir_id,leaf_name,hash,size_bytes,media_type) VALUES(?,?,?,?,1)")));
  QStringList paths;
  for (const QString& applicationDirectory : applicationDirectories)
  {
    paths.push_back(applicationDirectory + QStringLiteral("/hidden-app.jpg"));
  }
  paths.push_back(visibleLookalike);
  for (qsizetype index = 0; index < paths.size(); ++index)
  {
    const QString& fullPath = paths.at(index);
    const qsizetype slash = fullPath.lastIndexOf(QLatin1Char('/'));
    const QString dirPath = slash >= 0 ? fullPath.left(slash + 1) : QString{};
    const QString leafName = slash >= 0 ? fullPath.mid(slash + 1) : fullPath;
    const QByteArray dirKey =
      dedup::binaryPathKeyForDatabase(QStringView(dirPath))
        .value_or(QByteArray("application-path-") + QByteArray::number(index));
    qint64 dirId = 0;
    QString dirError;
    QVERIFY2(
      dedup::ensureFileDirectoryId(database.database, dirPath, dirKey, &dirId, &dirError),
      qPrintable(dirError));
    insert.bindValue(0, dirId);
    insert.bindValue(1, leafName);
    insert.bindValue(2, testSha256Digest(0xBB));
    insert.bindValue(3, 8);
    QVERIFY2(insert.exec(), qPrintable(insert.lastError().text()));
    insert.finish();
  }

  const QString policy =
    dedup::intrinsicProtectedPathSqlClause(QStringLiteral("(dir.dir_path || files.leaf_name)"));
  QSqlQuery visible(database.database);
  QVERIFY(visible.prepare(QStringLiteral(
    "SELECT dir.dir_path || files.leaf_name FROM files "
    "JOIN file_directories AS dir ON dir.dir_id = files.dir_id WHERE %1").arg(policy)));
  QVERIFY2(visible.exec(), qPrintable(visible.lastError().text()));
  QVERIFY(visible.next());
  QCOMPARE(visible.value(0).toString(), visibleLookalike);
  QVERIFY(!visible.next());

  const auto pruned = DatabaseManager::pruneIntrinsicProtectedRowsFromDatabase(
    database.database, 64, &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(pruned.cacheRowsRemoved, applicationDirectories.size());
  QCOMPARE(scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM files")), 1);
  QSqlQuery retained(database.database);
  QVERIFY(retained.prepare(QStringLiteral(
    "SELECT COUNT(*) FROM files JOIN file_directories AS dir ON dir.dir_id = files.dir_id "
    "WHERE (dir.dir_path || files.leaf_name)=?")));
  retained.bindValue(0, visibleLookalike);
  QVERIFY2(retained.exec(), qPrintable(retained.lastError().text()));
  QVERIFY(retained.next());
  QCOMPARE(retained.value(0).toInt(), 1);
}

void DatabaseSchemaResetTests::intrinsicProtectedPruneUsesBoundedRowidPagesAndHonorsCancellation()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  ScopedDatabase database(directory.filePath(QStringLiteral("intrinsic-prune-pages.sqlite")));
  QVERIFY(database.database.open());
  QString error;
  QVERIFY2(
    dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));

  qint64 ordinaryDirId = 0;
  QString ordinaryLeaf;
  QVERIFY2(
    dedup::ensureFileDirectoryForPath(
      database.database, QStringLiteral("C:/ordinary/page-0.jpg"), &ordinaryDirId, &ordinaryLeaf, &error),
    qPrintable(error));
  qint64 protectedDirId = 0;
  QString protectedLeaf;
  QVERIFY2(
    dedup::ensureFileDirectoryForPath(
      database.database, QStringLiteral("C:/Windows/late-protected.jpg"), &protectedDirId, &protectedLeaf, &error),
    qPrintable(error));
  QSqlQuery insert(database.database);
  QVERIFY(insert.prepare(QStringLiteral(
    "INSERT INTO files(dir_id,leaf_name,hash,size_bytes,media_type) VALUES(?,?,?,?,1)")));
  const QByteArray validHash = testSha256Digest(0xAA);
  constexpr int ordinaryRows = 32;
  for (int index = 0; index < ordinaryRows; ++index)
  {
    insert.bindValue(0, ordinaryDirId);
    insert.bindValue(1, QStringLiteral("page-%1.jpg").arg(index));
    insert.bindValue(2, validHash);
    insert.bindValue(3, 1);
    QVERIFY2(insert.exec(), qPrintable(insert.lastError().text()));
    insert.finish();
  }
  insert.bindValue(0, protectedDirId);
  insert.bindValue(1, protectedLeaf);
  insert.bindValue(2, validHash);
  insert.bindValue(3, 1);
  QVERIFY2(insert.exec(), qPrintable(insert.lastError().text()));
  insert.finish();

  // The first page holds only ordinary rows. It must return after four rowid reads and not run the
  // protected-path expression over the whole table to find the late legacy row.
  QString pruneError;
  const auto first = DatabaseManager::pruneIntrinsicProtectedRowsFromDatabase(
    database.database, 4, &pruneError);
  QVERIFY2(pruneError.isEmpty(), qPrintable(pruneError));
  QCOMPARE(first.cacheRowsRemoved, 0);
  QVERIFY(first.moreRemaining);
  QCOMPARE(
    scalarInt(
      database.database,
      QStringLiteral("SELECT cursor_rowid FROM intrinsic_protected_prune_state WHERE id=1")),
    4);
  QCOMPARE(scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM files")), ordinaryRows + 1);

  // Cancelling before the next page is admitted does no harm and leaves the saved cursor alone, so
  // a later maintenance pass can resume at the same boundary.
  std::atomic_bool cancelled{true};
  const auto cancelledResult = DatabaseManager::pruneIntrinsicProtectedRowsFromDatabase(
    database.database, 64, &pruneError, &cancelled);
  QVERIFY2(pruneError.isEmpty(), qPrintable(pruneError));
  QCOMPARE(cancelledResult.cacheRowsRemoved, 0);
  QCOMPARE(
    scalarInt(
      database.database,
      QStringLiteral("SELECT cursor_rowid FROM intrinsic_protected_prune_state WHERE id=1")),
    4);
  QCOMPARE(scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM files")), ordinaryRows + 1);

  cancelled.store(false, std::memory_order_release);
  const auto completed = DatabaseManager::pruneIntrinsicProtectedRowsFromDatabase(
    database.database, 64, &pruneError, &cancelled);
  QVERIFY2(pruneError.isEmpty(), qPrintable(pruneError));
  QCOMPARE(completed.cacheRowsRemoved, 1);
  QVERIFY(!completed.moreRemaining);
  QCOMPARE(
    scalarInt(
      database.database,
      QStringLiteral(
        "SELECT COUNT(*) FROM files JOIN file_directories AS dir ON dir.dir_id = files.dir_id "
        "WHERE dir.dir_path = 'c:/windows/' AND files.leaf_name = 'late-protected.jpg'")),
    0);
  QCOMPARE(scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM files")), ordinaryRows);
}

void DatabaseSchemaResetTests::intrinsicProtectedPruneCompactedSpoolUsesCompositeCursor()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  ScopedDatabase database(directory.filePath(QStringLiteral("intrinsic-prune-spool.sqlite")));
  QVERIFY(database.database.open());
  QString error;
  QVERIFY2(
    dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));

  QSqlQuery seed(database.database);
  QVERIFY2(
    seed.exec(QStringLiteral(
      "INSERT INTO scan_discovery_sessions("
      "id,configuration_digest,generation,state,coverage_state,media_mode,authorization_epoch,"
      "created_ms,updated_ms) VALUES(1,zeroblob(32),1,4,0,0,1,100,100)")),
    qPrintable(seed.lastError().text()));
  QVERIFY2(
    seed.exec(QStringLiteral(
      "INSERT INTO scan_discovery_scopes("
      "session_id,scope_kind,ordinal,locator,path_key,root_volume_serial,root_file_id,volume_key,enabled) "
      "VALUES(1,0,0,'C:/',X'0102',zeroblob(8),zeroblob(16),X'11',1)")),
    qPrintable(seed.lastError().text()));
  QVERIFY2(
    seed.exec(QStringLiteral(
      "INSERT INTO scan_discovery_volumes(session_id,volume_key,volume_serial,journal_supported,state) "
      "VALUES(1,X'11',zeroblob(8),0,0)")),
    qPrintable(seed.lastError().text()));
  QVERIFY2(
    seed.exec(QStringLiteral(
      "INSERT INTO scan_discovery_dirs("
      "id,session_id,scope_ordinal,generation,relative_path,relative_path_key,volume_key,"
      "directory_file_id,state) VALUES "
      "(10,1,0,1,'ordinary',X'10',X'11',zeroblob(16),2),"
      "(20,1,0,1,'Windows/System32',X'20',X'11',zeroblob(16),2)")),
    qPrintable(seed.lastError().text()));

  const auto insertCompact = [&](const qint64 dirId, const QString& leafName) {
    QByteArray key("LK\1", 3);
    key.append(reinterpret_cast<const char*>(leafName.utf16()), leafName.size() * 2);
    QSqlQuery q(database.database);
    QVERIFY2(
      q.prepare(QStringLiteral(
        "INSERT INTO scan_discovery_file_spool("
        "session_id,directory_id,entry_kind,entry_key,leaf_name,volume_serial,file_id,"
        "parent_volume_serial,parent_file_id,media_type,created_ms,updated_ms) "
        "VALUES(1,?,0,?,?,zeroblob(8),zeroblob(16),zeroblob(8),zeroblob(16),1,100,100)")),
      qPrintable(q.lastError().text()));
    q.bindValue(0, dirId);
    q.bindValue(1, key);
    q.bindValue(2, leafName);
    QVERIFY2(q.exec(), qPrintable(q.lastError().text()));
  };
  const auto insertLegacy = [&](const qint64 dirId, const QString& relPath, const QByteArray& key) {
    QSqlQuery q(database.database);
    QVERIFY2(
      q.prepare(QStringLiteral(
        "INSERT INTO scan_discovery_file_spool("
        "session_id,directory_id,entry_kind,entry_key,relative_path,volume_serial,file_id,"
        "parent_volume_serial,parent_file_id,media_type,created_ms,updated_ms) "
        "VALUES(1,?,1,?,?,zeroblob(8),zeroblob(16),zeroblob(8),zeroblob(16),1,100,100)")),
      qPrintable(q.lastError().text()));
    q.bindValue(0, dirId);
    q.bindValue(1, key);
    q.bindValue(2, relPath);
    QVERIFY2(q.exec(), qPrintable(q.lastError().text()));
  };

  insertCompact(10, QStringLiteral("keep-a.jpg"));
  insertCompact(10, QStringLiteral("keep-b.jpg"));
  insertLegacy(10, QStringLiteral("ordinary/keep-legacy.jpg"), QByteArrayLiteral("leg-keep"));
  insertCompact(20, QStringLiteral("drop-a.jpg"));
  insertCompact(20, QStringLiteral("drop-b.jpg"));
  insertLegacy(20, QStringLiteral("Windows/System32/drop-legacy.jpg"), QByteArrayLiteral("leg-drop"));

  QString pruneError;
  const auto first = DatabaseManager::pruneIntrinsicProtectedRowsFromDatabase(
    database.database, 2, &pruneError);
  QVERIFY2(pruneError.isEmpty(), qPrintable(pruneError));
  QVERIFY(first.moreRemaining);
  QSqlQuery cursorState(database.database);
  QVERIFY2(
    cursorState.exec(QStringLiteral(
      "SELECT table_index,cursor_rowid,length(cursor_key) "
      "FROM intrinsic_protected_prune_state WHERE id=1")),
    qPrintable(cursorState.lastError().text()));
  QVERIFY(cursorState.next());
  QCOMPARE(cursorState.value(0).toInt(), 8);
  QCOMPARE(cursorState.value(1).toLongLong(), qint64{0});
  QVERIFY(cursorState.value(2).toInt() >= 18);
  cursorState.finish();

  int totalSpoolRemoved = first.frontierRowsRemoved;
  bool more = first.moreRemaining;
  int iterations = 0;
  while (more && iterations++ < 16)
  {
    const auto step = DatabaseManager::pruneIntrinsicProtectedRowsFromDatabase(
      database.database, 2, &pruneError);
    QVERIFY2(pruneError.isEmpty(), qPrintable(pruneError));
    totalSpoolRemoved += step.frontierRowsRemoved;
    more = step.moreRemaining;
  }
  QVERIFY(!more);
  // 3 protected spool rows (2 compact + 1 legacy) plus 1 protected directory row (id=20).
  QCOMPARE(totalSpoolRemoved, 4);
  QCOMPARE(
    scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool")),
    3);
  QCOMPARE(
    scalarInt(
      database.database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool WHERE directory_id=20")),
    0);
  QCOMPARE(
    scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs")),
    1);
}

void DatabaseSchemaResetTests::intrinsicProtectedSqlFilterHandlesVolumeGuidRoots()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  ScopedDatabase database(directory.filePath(QStringLiteral("intrinsic-volume-guid.sqlite")));
  QVERIFY(database.database.open());
  QString error;
  QVERIFY2(
    dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));

  QSqlQuery insert(database.database);
  QVERIFY(insert.prepare(QStringLiteral(
    "INSERT INTO files(dir_id,leaf_name,hash,size_bytes,media_type) VALUES(?,?,?,?,1)")));
  const QString guid = QStringLiteral("00112233-4455-6677-8899-aabbccddeeff");
  const QStringList paths{
    QStringLiteral("//?/Volume{%1}/System Volume Information/hidden-a.jpg").arg(guid),
    QStringLiteral("//./Volume{%1}/System Volume Information/hidden-b.jpg").arg(guid),
    QStringLiteral("//?/Volume{%1}/Users/System Volume Information/visible-a.jpg").arg(guid),
    QStringLiteral("//./Volume{%1}/Users/Recycled/visible-b.jpg").arg(guid)};
  for (qsizetype index = 0; index < paths.size(); ++index)
  {
    const QString& fullPath = paths.at(index);
    const qsizetype slash = fullPath.lastIndexOf(QLatin1Char('/'));
    const QString dirPath = slash >= 0 ? fullPath.left(slash + 1) : QString{};
    const QString leafName = slash >= 0 ? fullPath.mid(slash + 1) : fullPath;
    const QByteArray dirKey = QByteArray("volume-guid-") + QByteArray::number(index);
    qint64 dirId = 0;
    QString dirError;
    QVERIFY2(
      dedup::ensureFileDirectoryId(database.database, dirPath, dirKey, &dirId, &dirError),
      qPrintable(dirError));
    insert.bindValue(0, dirId);
    insert.bindValue(1, leafName);
    insert.bindValue(2, testSha256Digest(0xAA));
    insert.bindValue(3, 1);
    QVERIFY2(insert.exec(), qPrintable(insert.lastError().text()));
    insert.finish();
  }

  const QString policy =
    dedup::intrinsicProtectedPathSqlClause(QStringLiteral("(dir.dir_path || files.leaf_name)"));
  QSqlQuery count(database.database);
  QVERIFY(count.prepare(QStringLiteral(
    "SELECT COUNT(*) FROM files JOIN file_directories AS dir ON dir.dir_id = files.dir_id "
    "WHERE NOT (%1)").arg(policy)));
  QVERIFY2(count.exec(), qPrintable(count.lastError().text()));
  QVERIFY(count.next());
  QCOMPARE(count.value(0).toInt(), 2);

  QSqlQuery visible(database.database);
  QVERIFY(visible.prepare(QStringLiteral(
    "SELECT dir.dir_path || files.leaf_name FROM files "
    "JOIN file_directories AS dir ON dir.dir_id = files.dir_id "
    "WHERE %1 ORDER BY files.rowid").arg(policy)));
  QVERIFY2(visible.exec(), qPrintable(visible.lastError().text()));
  QStringList visiblePaths;
  while (visible.next())
    visiblePaths.push_back(visible.value(0).toString());
  QCOMPARE(visiblePaths.size(), 2);
  QVERIFY(visiblePaths.contains(paths.at(2)));
  QVERIFY(visiblePaths.contains(paths.at(3)));
}

void DatabaseSchemaResetTests::cacheValidationRunExcludesHandledRowsAndCountsRemaining()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  ScopedDatabase database(directory.filePath(QStringLiteral("manual-run-filter.sqlite")));
  QVERIFY(database.database.open());
  QString error;
  QVERIFY2(
    dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));

  QSqlQuery run(database.database);
  QVERIFY(run.exec(QStringLiteral(
    "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode,is_partial) "
    "VALUES(1,1,2,0,0)")));
  const QString firstPath = QStringLiteral("C:/manual-verification/first.jpg");
  const QString secondPath = QStringLiteral("C:/manual-verification/second.jpg");
  const auto firstKey = dedup::binaryPathKeyForDatabase(QStringView(firstPath));
  const auto secondKey = dedup::binaryPathKeyForDatabase(QStringView(secondPath));
  QVERIFY(firstKey.has_value());
  QVERIFY(secondKey.has_value());

  auto insertFile = [&](const QString& path, const QByteArray& /*key*/, const qint64 rowId) {
    qint64 fileDirId = 0;
    QString fileLeafName;
    QString dirError;
    QVERIFY2(
      dedup::ensureFileDirectoryForPath(
        database.database, path, &fileDirId, &fileLeafName, &dirError),
      qPrintable(dirError));
    QSqlQuery insert(database.database);
    QVERIFY(insert.prepare(QStringLiteral(
      "INSERT INTO files(file_id,dir_id,leaf_name,hash,size_bytes,media_type,width,height,"
      "volume_serial,physical_file_id,change_time_100ns,link_count,reparse_tag,last_seen_run) "
      "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,1)")));
    insert.bindValue(0, rowId);
    insert.bindValue(1, fileDirId);
    insert.bindValue(2, fileLeafName);
    insert.bindValue(3, testSha256Digest(0xAA));
    insert.bindValue(4, 10);
    insert.bindValue(5, 1);
    insert.bindValue(6, -1);
    insert.bindValue(7, -1);
    insert.bindValue(8, 7);
    insert.bindValue(9, QByteArray(16, '\x01'));
    insert.bindValue(10, 11);
    insert.bindValue(11, 1);
    insert.bindValue(12, 0);
    QVERIFY2(insert.exec(), qPrintable(insert.lastError().text()));
  };
  insertFile(firstPath, *firstKey, 1);
  insertFile(secondPath, *secondKey, 2);

  // The first row validated and the second ended unresolved. Both must get the same manual run id
  // atomically so a continuation can't count either one again.
  DatabaseManager::CacheCleanupResult applied;
  applied.validationRunId = 77;
  applied.verifiedPathKeys = {firstPath};
  applied.unresolvedFindings.push_back({
    *secondKey,
    secondPath,
    {},
    {},
    DatabaseManager::CacheCleanupResult::FindingReason::Unavailable,
    QStringLiteral("fixture unavailable")});
  QVERIFY2(
    DatabaseManager::applyCacheValidationResultToDatabase(
      database.database, applied, &error, nullptr),
    qPrintable(error));

  const auto firstState = loadCacheValidationFileState(
    database.database, *firstKey, &error);
  const auto secondState = loadCacheValidationFileState(
    database.database, *secondKey, &error);
  QVERIFY(firstState.has_value());
  QVERIFY(secondState.has_value());
  QCOMPARE(firstState->lastManualRunId, qint64{77});
  QCOMPARE(secondState->lastManualRunId, qint64{77});
  QCOMPARE(secondState->lastSuccessfulMs, qint64{0});

  DatabaseManager::CacheValidationCountRequest verifiedCount;
  verifiedCount.runId = 77;
  verifiedCount.lane = DatabaseManager::CacheValidationOrderingLane::Timestamped;
  verifiedCount.timestampLane = DatabaseManager::CacheValidationTimestampLane::SuccessfullyVerified;
  verifiedCount.volumeSerial = 7;
  const auto verifiedRemaining =
    DatabaseManager::countCacheValidationEligibleRowsFromDatabase(
      database.database, verifiedCount);
  QVERIFY2(verifiedRemaining.complete, qPrintable(verifiedRemaining.errorMessage));
  QCOMPARE(verifiedRemaining.count, qint64{0});

  DatabaseManager::CacheValidationCountRequest unresolvedCount = verifiedCount;
  unresolvedCount.timestampLane = DatabaseManager::CacheValidationTimestampLane::NeverSuccessfullyVerified;
  const auto unresolvedRemaining =
    DatabaseManager::countCacheValidationEligibleRowsFromDatabase(
      database.database, unresolvedCount);
  QVERIFY2(unresolvedRemaining.complete, qPrintable(unresolvedRemaining.errorMessage));
  QCOMPARE(unresolvedRemaining.count, qint64{0});

  const auto remainingRows = [&](const DatabaseManager::CacheCleanupOptions& options) {
    const auto page = DatabaseManager::verifyStaleCacheRowsFromDatabase(
      database.database, nullptr, {}, {}, options);
    return page.errorMessage.isEmpty() ? page.checkedPaths : -1;
  };
  DatabaseManager::CacheCleanupOptions timestamped;
  timestamped.validationRunId = 77;
  timestamped.prioritizeOldest = true;
  timestamped.orderingLane = DatabaseManager::CacheValidationOrderingLane::Timestamped;
  timestamped.volumeSerial = 7;
  timestamped.timestampLane = DatabaseManager::CacheValidationTimestampLane::SuccessfullyVerified;
  QCOMPARE(remainingRows(timestamped), 0);
  timestamped.timestampLane =
    DatabaseManager::CacheValidationTimestampLane::NeverSuccessfullyVerified;
  QCOMPARE(remainingRows(timestamped), 0);
  // The same rows are eligible for any other run.
  timestamped.validationRunId = 78;
  QCOMPARE(remainingRows(timestamped), 1);

  // Canonical target preparation must also skip state rows stamped by the resumed run. Otherwise
  // the controller's total is larger than the work left and is counted again after every
  // continuation.
  DatabaseManager::CacheValidationCountRequest canonicalCount;
  canonicalCount.runId = 77;
  canonicalCount.lane = DatabaseManager::CacheValidationOrderingLane::Untracked;
  const auto canonicalRemaining =
    DatabaseManager::countCacheValidationEligibleRowsFromDatabase(
      database.database, canonicalCount);
  QVERIFY2(canonicalRemaining.complete, qPrintable(canonicalRemaining.errorMessage));
  QCOMPARE(canonicalRemaining.count, qint64{0});
  DatabaseManager::CacheCleanupOptions canonicalOptions;
  canonicalOptions.validationRunId = 77;
  QCOMPARE(remainingRows(canonicalOptions), 0);
}

void DatabaseSchemaResetTests::cacheValidationTargetCountAssignsOverlappingScopesOnce()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  ScopedDatabase database(directory.filePath(QStringLiteral("overlapping-scope-count.sqlite")));
  QVERIFY(database.database.open());
  QString error;
  QVERIFY2(
    dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));

  QSqlQuery run(database.database);
  QVERIFY(run.exec(QStringLiteral(
    "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode,is_partial) "
    "VALUES(1,1,2,0,0)")));

  const QString parentScope = QStringLiteral("C:/verification-root");
  const QString nestedScope = parentScope + QStringLiteral("/nested");
  const QStringList paths{
    parentScope + QStringLiteral("/root.jpg"),
    nestedScope + QStringLiteral("/child.jpg"),
    parentScope + QStringLiteral("/nested-sibling/sibling.jpg"),
  };
  QSqlQuery insert(database.database);
  QVERIFY(insert.prepare(QStringLiteral(
    "INSERT INTO files(dir_id,leaf_name,hash,size_bytes,media_type,width,height,last_seen_run) "
    "VALUES(?,?,?,?,1,-1,-1,1)")));
  for (qsizetype index = 0; index < paths.size(); ++index)
  {
    qint64 scopeDirId = 0;
    QString scopeLeafName;
    QVERIFY2(
      dedup::ensureFileDirectoryForPath(
        database.database, paths.at(index), &scopeDirId, &scopeLeafName, &error),
      qPrintable(error));
    insert.bindValue(0, scopeDirId);
    insert.bindValue(1, scopeLeafName);
    QByteArray digest(32, '\0');
    digest.back() = static_cast<char>(index + 1);
    insert.bindValue(2, digest);
    insert.bindValue(3, 1024 + index);
    QVERIFY2(insert.exec(), qPrintable(insert.lastError().text()));
  }

  auto scopePrefix = [](const QString& locator) {
    QByteArray prefix = dedup::binaryPathKeyForDatabase(QStringView(locator)).value_or(QByteArray{});
    if (prefix.size() < 2 || prefix.at(prefix.size() - 2) != '/'
        || prefix.at(prefix.size() - 1) != '\0')
    {
      prefix.append('/');
      prefix.append('\0');
    }
    return prefix;
  };

  DatabaseManager::CacheValidationCountRequest parentCount;
  parentCount.targetGeneration = 1;
  parentCount.scopePathKeyPrefix = scopePrefix(parentScope);
  parentCount.excludedScopePathKeyPrefixes = {scopePrefix(nestedScope)};
  const auto parent = DatabaseManager::countCacheValidationEligibleRowsFromDatabase(
    database.database, parentCount);
  QVERIFY2(parent.complete, qPrintable(parent.errorMessage));
  QCOMPARE(parent.count, qint64{2});

  DatabaseManager::CacheValidationCountRequest nestedCount;
  nestedCount.targetGeneration = 1;
  nestedCount.scopePathKeyPrefix = scopePrefix(nestedScope);
  const auto nested = DatabaseManager::countCacheValidationEligibleRowsFromDatabase(
    database.database, nestedCount);
  QVERIFY2(nested.complete, qPrintable(nested.errorMessage));
  QCOMPARE(nested.count, qint64{1});
  QCOMPARE(parent.count + nested.count, qint64{paths.size()});
}

void DatabaseSchemaResetTests::cacheValidationUnknownVolumeUsesLegacyLaneOncePerRun()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  ScopedDatabase database(directory.filePath(QStringLiteral("unknown-volume-lane.sqlite")));
  QVERIFY(database.database.open());
  QString error;
  QVERIFY2(
    dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));

  QSqlQuery run(database.database);
  QVERIFY(run.exec(QStringLiteral(
    "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode,is_partial) "
    "VALUES(1,1,2,0,0)")));
  const QString scope = QStringLiteral("C:/unknown-volume");
  const QString path = scope + QStringLiteral("/one.jpg");
  const auto scopeKey = dedup::binaryPathKeyForDatabase(QStringView(scope));
  const auto pathKey = dedup::binaryPathKeyForDatabase(QStringView(path));
  QVERIFY(scopeKey.has_value());
  QVERIFY(pathKey.has_value());
  QByteArray scopePrefix = *scopeKey;
  scopePrefix.append('/');
  scopePrefix.append('\0');

  qint64 dirId = 0;
  QString leafName;
  QVERIFY2(
    dedup::ensureFileDirectoryForPath(database.database, path, &dirId, &leafName, &error),
    qPrintable(error));

  QSqlQuery insert(database.database);
  QVERIFY(insert.prepare(QStringLiteral(
    "INSERT INTO files(dir_id,leaf_name,hash,size_bytes,media_type,volume_serial,last_seen_run) "
    "VALUES(?,?,?,?,?,0,1)")));
  insert.bindValue(0, dirId);
  insert.bindValue(1, leafName);
  insert.bindValue(2, testSha256Digest(0xAA));
  insert.bindValue(3, 10);
  insert.bindValue(4, 1);
  QVERIFY2(insert.exec(), qPrintable(insert.lastError().text()));

  const auto initialState = loadCacheValidationFileState(
    database.database, *pathKey, &error);
  QVERIFY2(initialState.has_value(), qPrintable(error));
  QCOMPARE(initialState->volumeSerial, quint64{0});

  DatabaseManager::CacheValidationCountRequest legacyCount;
  legacyCount.runId = 77;
  legacyCount.targetGeneration = 1;
  legacyCount.lane = DatabaseManager::CacheValidationOrderingLane::Untracked;
  legacyCount.untrackedOnly = true;
  legacyCount.scopePathKeyPrefix = scopePrefix;
  auto counted = DatabaseManager::countCacheValidationEligibleRowsFromDatabase(
    database.database, legacyCount);
  QVERIFY2(counted.complete, qPrintable(counted.errorMessage));
  QCOMPARE(counted.count, qint64{1});

  DatabaseManager::CacheValidationCountRequest timestampCount = legacyCount;
  timestampCount.lane = DatabaseManager::CacheValidationOrderingLane::Timestamped;
  timestampCount.untrackedOnly = false;
  timestampCount.timestampLane =
    DatabaseManager::CacheValidationTimestampLane::NeverSuccessfullyVerified;
  timestampCount.volumeSerial = 123;
  counted = DatabaseManager::countCacheValidationEligibleRowsFromDatabase(
    database.database, timestampCount);
  QVERIFY2(counted.complete, qPrintable(counted.errorMessage));
  QCOMPARE(counted.count, qint64{0});

  QSqlQuery plan(database.database);
  QVERIFY(plan.exec(QStringLiteral(
    "EXPLAIN QUERY PLAN SELECT files.file_id "
    "FROM file_directories AS dir INDEXED BY idx_file_directories_dir_key "
    "JOIN files AS files INDEXED BY idx_files_dir_leaf_unique ON files.dir_id=dir.dir_id "
    "JOIN scan_runs AS run ON run.id=files.last_seen_run AND run.finished_ms>0 "
    "WHERE dir.dir_path IS NOT NULL AND dir.dir_path<>'' "
    "AND dir.dir_key IS NOT NULL AND length(dir.dir_key)>0 "
    "AND files.leaf_name IS NOT NULL AND files.leaf_name<>'' "
    "AND files.volume_serial=0 "
    "ORDER BY dir.dir_key,files.leaf_name LIMIT 1")));
  QStringList planDetails;
  while (plan.next())
  {
    planDetails.push_back(plan.value(3).toString());
  }
  const QString planText = planDetails.join(QStringLiteral(" | "));
  QVERIFY2(planText.contains(QStringLiteral("idx_file_directories_dir_key")), qPrintable(planText));
  QVERIFY2(planText.contains(QStringLiteral("idx_files_dir_leaf_unique")), qPrintable(planText));
  QVERIFY2(
    !planText.contains(QStringLiteral("TEMP B-TREE"), Qt::CaseInsensitive), qPrintable(planText));

  DatabaseManager::CacheCleanupOptions options;
  options.maxCheckedPaths = 1;
  options.maxElapsedMs = 1000;
  options.prioritizeOldest = true;
  options.orderingLane = DatabaseManager::CacheValidationOrderingLane::Untracked;
  options.validationRunId = 77;
  options.targetGeneration = 1;
  options.scopePathKeyPrefix = scopePrefix;
  options.volumeSerial = 123;
  options.sweepSeeds.push_back(DatabaseManager::CacheCleanupResult::SweepSeed{
    *scopeKey, scope, 123, QByteArray(16, '\x01'), true, {}});
  const auto verified = DatabaseManager::verifyStaleCacheRowsFromDatabase(
    database.database,
    nullptr,
    [scope, scopeKey](const DatabaseManager::CacheValidationRow&) {
      DatabaseManager::CacheValidationObservation observation;
      observation.scopeLocator = scope;
      observation.scopePathKey = *scopeKey;
      observation.state = dedup::LocalFileState::RegularFile;
      observation.metadataMatches = true;
      return observation;
    },
    {},
    options);
  QCOMPARE(verified.checkedPaths, 1);
  QCOMPARE(verified.verifiedPathKeys.size(), 1);
  QVERIFY2(
    DatabaseManager::applyCacheValidationResultToDatabase(
      database.database, verified, &error),
    qPrintable(error));

  const auto handledState = loadCacheValidationFileState(
    database.database, *pathKey, &error);
  QVERIFY2(handledState.has_value(), qPrintable(error));
  QCOMPARE(handledState->lastManualRunId, qint64{77});

  const auto sameRun = DatabaseManager::verifyStaleCacheRowsFromDatabase(
    database.database,
    nullptr,
    [](const DatabaseManager::CacheValidationRow&) {
      return DatabaseManager::CacheValidationObservation{};
    },
    {},
    options);
  QCOMPARE(sameRun.checkedPaths, 0);
  counted = DatabaseManager::countCacheValidationEligibleRowsFromDatabase(
    database.database, legacyCount);
  QVERIFY2(counted.complete, qPrintable(counted.errorMessage));
  QCOMPARE(counted.count, qint64{0});

  options.validationRunId = 78;
  legacyCount.runId = 78;
  const auto nextRun = DatabaseManager::verifyStaleCacheRowsFromDatabase(
    database.database,
    nullptr,
    [](const DatabaseManager::CacheValidationRow&) {
      return DatabaseManager::CacheValidationObservation{};
    },
    {},
    options);
  QCOMPARE(nextRun.checkedPaths, 1);
  counted = DatabaseManager::countCacheValidationEligibleRowsFromDatabase(
    database.database, legacyCount);
  QVERIFY2(counted.complete, qPrintable(counted.errorMessage));
  QCOMPARE(counted.count, qint64{1});
}

void DatabaseSchemaResetTests::cacheValidationManualVolumeMismatchUsesSameEligibleSet()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  ScopedDatabase database(directory.filePath(QStringLiteral("manual-volume-mismatch.sqlite")));
  QVERIFY(database.database.open());
  QString error;
  QVERIFY2(
    dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));

  QSqlQuery run(database.database);
  QVERIFY(run.exec(QStringLiteral(
    "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode,is_partial) "
    "VALUES(1,1,2,0,0)")));
  const QString scope = QStringLiteral("C:/manual-volume");
  const QString path = scope + QStringLiteral("/stale.jpg");
  const auto scopeKey = dedup::binaryPathKeyForDatabase(QStringView(scope));
  const auto pathKey = dedup::binaryPathKeyForDatabase(QStringView(path));
  QVERIFY(scopeKey.has_value());
  QVERIFY(pathKey.has_value());
  QByteArray scopePrefix = *scopeKey;
  scopePrefix.append('/');
  scopePrefix.append('\0');

  qint64 mismatchDirId = 0;
  QString mismatchLeaf;
  QVERIFY2(
    dedup::ensureFileDirectoryForPath(
      database.database, path, &mismatchDirId, &mismatchLeaf, &error),
    qPrintable(error));
  QSqlQuery insert(database.database);
  QVERIFY(insert.prepare(QStringLiteral(
    "INSERT INTO files(dir_id,leaf_name,hash,size_bytes,media_type,volume_serial,last_seen_run,"
    "last_attempt_ms) VALUES(?,?,?,?,?,?,1,10)")));
  insert.bindValue(0, mismatchDirId);
  insert.bindValue(1, mismatchLeaf);
  insert.bindValue(2, testSha256Digest(0xAA));
  insert.bindValue(3, 10);
  insert.bindValue(4, 1);
  insert.bindValue(5, 8);
  QVERIFY2(insert.exec(), qPrintable(insert.lastError().text()));

  // The reservation happens before the helper binds the run scope to its current physical root. The
  // volume-agnostic lane union still counts this row once.
  DatabaseManager::CacheValidationCountRequest reservationLegacy;
  reservationLegacy.runId = 77;
  reservationLegacy.targetGeneration = 1;
  reservationLegacy.lane = DatabaseManager::CacheValidationOrderingLane::Untracked;
  reservationLegacy.untrackedOnly = true;
  reservationLegacy.scopePathKeyPrefix = scopePrefix;
  const auto legacyReserved = DatabaseManager::countCacheValidationEligibleRowsFromDatabase(
    database.database, reservationLegacy);
  QVERIFY2(legacyReserved.complete, qPrintable(legacyReserved.errorMessage));
  QCOMPARE(legacyReserved.count, qint64{0});

  DatabaseManager::CacheValidationCountRequest reservationTimestamped;
  reservationTimestamped.runId = 77;
  reservationTimestamped.targetGeneration = 1;
  reservationTimestamped.lane = DatabaseManager::CacheValidationOrderingLane::Timestamped;
  reservationTimestamped.timestampLane =
    DatabaseManager::CacheValidationTimestampLane::NeverSuccessfullyVerified;
  reservationTimestamped.scopePathKeyPrefix = scopePrefix;
  const auto timestampedReserved = DatabaseManager::countCacheValidationEligibleRowsFromDatabase(
    database.database, reservationTimestamped);
  QVERIFY2(timestampedReserved.complete, qPrintable(timestampedReserved.errorMessage));
  QCOMPARE(timestampedReserved.count, qint64{1});
  const qint64 reservedTotal = legacyReserved.count + timestampedReserved.count;

  // Once the helper authorizes root volume 7, the stale volume-8 row moves into the canonical
  // legacy lane. The volume-7 timestamp lane stays an equality lookup and keeps the validation-age
  // index order.
  DatabaseManager::CacheValidationCountRequest helperLegacy = reservationLegacy;
  helperLegacy.volumeSerial = 7;
  const auto legacyEligible = DatabaseManager::countCacheValidationEligibleRowsFromDatabase(
    database.database, helperLegacy);
  QVERIFY2(legacyEligible.complete, qPrintable(legacyEligible.errorMessage));
  QCOMPARE(legacyEligible.count, qint64{1});
  DatabaseManager::CacheValidationCountRequest helperTimestamped = reservationTimestamped;
  helperTimestamped.volumeSerial = 7;
  const auto timestampedEligible = DatabaseManager::countCacheValidationEligibleRowsFromDatabase(
    database.database, helperTimestamped);
  QVERIFY2(timestampedEligible.complete, qPrintable(timestampedEligible.errorMessage));
  QCOMPARE(timestampedEligible.count, qint64{0});
  QCOMPARE(legacyEligible.count + timestampedEligible.count, reservedTotal);

  QSqlQuery timestampedPlan(database.database);
  QVERIFY(timestampedPlan.prepare(QStringLiteral(
    "EXPLAIN QUERY PLAN SELECT files.file_id "
    "FROM files INDEXED BY idx_files_validation_unverified "
    "JOIN scan_runs AS run ON run.id=files.last_seen_run AND run.finished_ms>0 "
    "WHERE files.last_successful_ms=0 AND files.volume_serial<>0 AND files.volume_serial=? "
    "AND files.last_manual_run_id<>? "
    "ORDER BY files.last_attempt_ms,files.first_indexed_ms,files.file_id LIMIT 65")));
  timestampedPlan.bindValue(0, 7);
  timestampedPlan.bindValue(1, 77);
  QVERIFY2(timestampedPlan.exec(), qPrintable(timestampedPlan.lastError().text()));
  QStringList planDetails;
  while (timestampedPlan.next())
    planDetails.push_back(timestampedPlan.value(3).toString());
  const QString planText = planDetails.join(QStringLiteral(" | "));
  QVERIFY2(
    planText.contains(QStringLiteral("idx_files_validation_unverified")),
    qPrintable(planText));
  QVERIFY2(
    !planText.contains(QStringLiteral("TEMP B-TREE"), Qt::CaseInsensitive),
    qPrintable(planText));

  DatabaseManager::CacheCleanupOptions options;
  options.maxCheckedPaths = 64;
  options.maxElapsedMs = 1'000;
  options.prioritizeOldest = true;
  options.orderingLane = DatabaseManager::CacheValidationOrderingLane::Untracked;
  options.timestampLane = DatabaseManager::CacheValidationTimestampLane::NeverSuccessfullyVerified;
  options.validationRunId = 77;
  options.targetGeneration = 1;
  options.scopePathKeyPrefix = scopePrefix;
  options.volumeSerial = 7;
  const auto verified = DatabaseManager::verifyStaleCacheRowsFromDatabase(
    database.database,
    nullptr,
    [](const DatabaseManager::CacheValidationRow&) {
      DatabaseManager::CacheValidationObservation observation;
      observation.state = dedup::LocalFileState::RegularFile;
      observation.metadataMatches = true;
      return observation;
    },
    {},
    options);
  QCOMPARE(verified.checkedPaths, reservedTotal);
  QCOMPARE(verified.verifiedPathKeys.size(), 1);
}

void DatabaseSchemaResetTests::discoverySessionUniqueCheckedDefaultsUnknownForLegacyInsert()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  ScopedDatabase fixture(directory.filePath(QStringLiteral("unique-checked.sqlite")));
  QVERIFY2(fixture.database.open(), qPrintable(fixture.database.lastError().text()));
  QString error;
  QVERIFY2(
    dedup::initializeEmptyDatabaseSchema(fixture.database, &error), qPrintable(error));

  // Uses only the columns the old writer knew. The additive columns must stay unknown and not turn
  // into a known empty count.
  QSqlQuery insert(fixture.database);
  QVERIFY2(insert.prepare(QStringLiteral(
             "INSERT INTO scan_discovery_sessions("
             "configuration_digest,generation,state,coverage_state,media_mode,"
             "authorization_epoch,created_ms,updated_ms) VALUES(?,1,0,0,0,1,10,10)")),
           qPrintable(insert.lastError().text()));
  insert.addBindValue(QByteArray(32, static_cast<char>(0x41)));
  QVERIFY2(insert.exec(), qPrintable(insert.lastError().text()));
  const qint64 sessionId = insert.lastInsertId().toLongLong();
  QVERIFY(sessionId > 0);
  QCOMPARE(
    scalarInt(
      fixture.database,
      QStringLiteral("SELECT unique_checked_count FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    0);
  QCOMPARE(
    scalarInt(
      fixture.database,
      QStringLiteral(
        "SELECT unique_checked_count_valid FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    0);
}

void DatabaseSchemaResetTests::cacheValidationReportsReadErrorInsideAPage()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString databasePath = directory.filePath(QStringLiteral("damaged-page.sqlite"));
  const QByteArray needle("b-needle-row-in-a-later-page.jpg");
  {
    ScopedDatabase database(databasePath);
    QVERIFY(database.database.open());
    QString error;
    QVERIFY2(dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));
    QSqlQuery run(database.database);
    QVERIFY(run.exec(QStringLiteral(
      "INSERT INTO scan_runs(started_ms,finished_ms,media_mode,is_partial) VALUES(1,2,0,0)")));
    qint64 dirId = 0;
    QString leafName;
    QVERIFY2(
      dedup::ensureFileDirectoryForPath(
        database.database, QStringLiteral("C:/damaged/any.jpg"), &dirId, &leafName, &error),
      qPrintable(error));
    QVERIFY(database.database.transaction());
    QSqlQuery insert(database.database);
    QVERIFY(insert.prepare(QStringLiteral(
      "INSERT INTO files(dir_id,leaf_name,hash,size_bytes,media_type,last_seen_run) "
      "VALUES(?,?,?,10,1,1)")));
    for (int index = 0; index < 400; ++index)
    {
      insert.bindValue(0, dirId);
      insert.bindValue(
        1, index == 399 ? QString::fromLatin1(needle)
                        : QStringLiteral("a-%1.jpg").arg(index, 5, 10, QLatin1Char('0')));
      insert.bindValue(2, QByteArray(32, static_cast<char>(0x23)));
      QVERIFY2(insert.exec(), qPrintable(insert.lastError().text()));
    }
    QVERIFY(database.database.commit());
    QSqlQuery checkpoint(database.database);
    QVERIFY(checkpoint.exec(QStringLiteral("PRAGMA wal_checkpoint(TRUNCATE)")));
  }

  QFile file(databasePath);
  QVERIFY(file.open(QIODevice::ReadWrite));
  const QByteArray bytes = file.readAll();
  const qsizetype pageSize =
    (static_cast<uchar>(bytes.at(16)) << 8) | static_cast<uchar>(bytes.at(17));
  QVERIFY(pageSize >= 512);
  int damagedPages = 0;
  for (qsizetype at = bytes.indexOf(needle); at >= 0; at = bytes.indexOf(needle, at + 1))
  {
    QVERIFY(file.seek(at / pageSize * pageSize));
    QCOMPARE(file.write(QByteArray(pageSize, '\0')), qint64{pageSize});
    ++damagedPages;
  }
  file.close();
  QVERIFY(damagedPages > 0);

  ScopedDatabase database(databasePath);
  QVERIFY(database.database.open());
  DatabaseManager::CacheCleanupOptions options;
  options.maxCheckedPaths = 1'000;
  const auto page = DatabaseManager::verifyStaleCacheRowsFromDatabase(
    database.database, nullptr, {}, {}, options);
  QVERIFY2(
    !page.errorMessage.isEmpty(),
    qPrintable(QStringLiteral("checked=%1 more=%2").arg(page.checkedPaths).arg(page.moreRemaining)));
}

void DatabaseSchemaResetTests::cacheValidationFileStateAndRunPersistence()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  ScopedDatabase database(directory.filePath(QStringLiteral("validation-state.sqlite")));
  QVERIFY(database.database.open());
  QString error;
  QVERIFY2(
    dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));

  QSqlQuery run(database.database);
  QVERIFY(run.exec(QStringLiteral(
    "INSERT INTO scan_runs(started_ms,finished_ms,media_mode,is_partial) VALUES(1,2,0,0)")));
  const QString path = directory.filePath(QStringLiteral("one.jpg")).replace(QLatin1Char('\\'), '/');
  const auto pathKey = dedup::binaryPathKeyForDatabase(QStringView(path));
  QVERIFY(pathKey.has_value());
  qint64 dirId = 0;
  QString leafName;
  QVERIFY2(
    dedup::ensureFileDirectoryForPath(database.database, path, &dirId, &leafName, &error),
    qPrintable(error));
  QSqlQuery insert(database.database);
  QVERIFY(insert.prepare(QStringLiteral(
    "INSERT INTO files(dir_id,leaf_name,hash,size_bytes,media_type,last_seen_run) "
    "VALUES(?,?,?,?,?,1)")));
  insert.bindValue(0, dirId);
  insert.bindValue(1, leafName);
  insert.bindValue(
    2,
    QByteArray::fromHex(
      "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"));
  insert.bindValue(3, 10);
  insert.bindValue(4, 1);
  QVERIFY2(insert.exec(), qPrintable(insert.lastError().text()));

  // Fresh files start with unknown validation timestamps. No date is made up from
  // scan_runs.started_ms.
  auto state = loadCacheValidationFileState(
    database.database, *pathKey, &error);
  QVERIFY2(state.has_value(), qPrintable(error));
  QCOMPARE(state->firstIndexedMs, qint64{0});
  QCOMPARE(state->lastAttemptMs, qint64{0});

  QVERIFY(DatabaseManager::markCacheValidationPathsVerifiedToDatabase(
    database.database, {*pathKey}, 500, 0, &error));
  state = loadCacheValidationFileState(
    database.database, *pathKey, &error);
  QVERIFY2(state.has_value(), qPrintable(error));
  // A legacy row has no known insertion time. Verification records its attempt/success but must not
  // make up firstIndexedMs.
  QCOMPARE(state->firstIndexedMs, qint64{0});
  QCOMPARE(state->lastSuccessfulMs, qint64{500});
  QSqlQuery setStateVolume(database.database);
  QVERIFY(setStateVolume.prepare(QStringLiteral(
    "UPDATE files SET volume_serial=? WHERE dir_id=? AND leaf_name=?")));
  setStateVolume.bindValue(0, 7);
  setStateVolume.bindValue(1, dirId);
  setStateVolume.bindValue(2, leafName);
  QVERIFY(setStateVolume.exec());

  DatabaseManager::CacheValidationCountRequest timestampedCount;
  timestampedCount.lane = DatabaseManager::CacheValidationOrderingLane::Timestamped;
  timestampedCount.timestampLane = DatabaseManager::CacheValidationTimestampLane::SuccessfullyVerified;
  const auto count = DatabaseManager::countCacheValidationEligibleRowsFromDatabase(
    database.database, timestampedCount);
  QVERIFY2(count.complete, qPrintable(count.errorMessage));
  QCOMPARE(count.count, qint64{1});
  const auto verifyPage = [&](const DatabaseManager::CacheCleanupOptions& options) {
    return DatabaseManager::verifyStaleCacheRowsFromDatabase(
      database.database, nullptr, {}, {}, options);
  };
  DatabaseManager::CacheCleanupOptions timestampedPage;
  timestampedPage.prioritizeOldest = true;
  timestampedPage.orderingLane = DatabaseManager::CacheValidationOrderingLane::Timestamped;
  timestampedPage.timestampLane =
    DatabaseManager::CacheValidationTimestampLane::SuccessfullyVerified;
  timestampedPage.volumeSerial = 7;
  timestampedPage.maxCheckedPaths = 2;
  const auto page = verifyPage(timestampedPage);
  QVERIFY2(page.errorMessage.isEmpty(), qPrintable(page.errorMessage));
  QCOMPARE(page.checkedPaths, 1);
  QCOMPARE(page.resumeAfterPathKeyBlob, *pathKey);

  DatabaseManager::CacheValidationCountRequest canonicalCount;
  canonicalCount.lane = DatabaseManager::CacheValidationOrderingLane::Untracked;
  const auto canonicalCountResult = DatabaseManager::countCacheValidationEligibleRowsFromDatabase(
    database.database, canonicalCount);
  QVERIFY2(canonicalCountResult.complete, qPrintable(canonicalCountResult.errorMessage));
  QCOMPARE(canonicalCountResult.count, qint64{1});
  DatabaseManager::CacheValidationCountRequest untrackedCount = canonicalCount;
  untrackedCount.untrackedOnly = true;
  const auto untrackedCountResult = DatabaseManager::countCacheValidationEligibleRowsFromDatabase(
    database.database, untrackedCount);
  QVERIFY2(untrackedCountResult.complete, qPrintable(untrackedCountResult.errorMessage));
  QCOMPARE(untrackedCountResult.count, qint64{0});
  DatabaseManager::CacheCleanupOptions canonicalPage;
  canonicalPage.maxCheckedPaths = 2;
  const auto canonicalPageResult = verifyPage(canonicalPage);
  QVERIFY2(canonicalPageResult.errorMessage.isEmpty(), qPrintable(canonicalPageResult.errorMessage));
  QCOMPARE(canonicalPageResult.checkedPaths, 1);
  QCOMPARE(canonicalPageResult.resumeAfterPathKeyBlob, *pathKey);

  // The timestamped cursor binds five values (age, age, first-index, first-index,
  // file id). A wrong binding makes Qt reject the query or restarts the page.
  timestampedPage.resumeAfterPathKeyBlob = page.resumeAfterPathKeyBlob;
  timestampedPage.resumeAfterRowId = page.resumeAfterRowId;
  timestampedPage.resumeAfterLastAttemptMs = page.resumeAfterLastAttemptMs;
  timestampedPage.resumeAfterLastSuccessfulMs = page.resumeAfterLastSuccessfulMs;
  timestampedPage.resumeAfterFirstIndexedMs = page.resumeAfterFirstIndexedMs;
  const auto afterTimestampedPage = verifyPage(timestampedPage);
  QVERIFY2(
    afterTimestampedPage.errorMessage.isEmpty(), qPrintable(afterTimestampedPage.errorMessage));
  QCOMPARE(afterTimestampedPage.checkedPaths, 0);

  QSqlQuery timestampedPlan(database.database);
  QVERIFY(timestampedPlan.prepare(QStringLiteral(
    "EXPLAIN QUERY PLAN SELECT files.file_id,files.dir_id,files.leaf_name "
    "FROM files AS files INDEXED BY idx_files_validation_verified "
    "JOIN scan_runs AS run ON run.id=files.last_seen_run AND run.finished_ms>0 "
    "WHERE files.volume_serial<>0 AND files.volume_serial=? AND files.last_successful_ms>0 "
    "ORDER BY files.last_successful_ms,files.first_indexed_ms,files.file_id "
    "LIMIT 2")));
  timestampedPlan.bindValue(0, 7);
  QVERIFY(timestampedPlan.exec());
  QStringList timestampedPlanDetails;
  while (timestampedPlan.next())
  {
    timestampedPlanDetails.push_back(timestampedPlan.value(3).toString());
  }
  const QString timestampedPlanText = timestampedPlanDetails.join(QStringLiteral(" | "));
  QVERIFY2(
    timestampedPlanText.contains(QStringLiteral("idx_files_validation_verified")),
    qPrintable(timestampedPlanText));
  QVERIFY2(!timestampedPlanText.contains(QStringLiteral("SCAN files")), qPrintable(timestampedPlanText));
  QVERIFY2(
    !timestampedPlanText.contains(QStringLiteral("TEMP B-TREE"), Qt::CaseInsensitive),
    qPrintable(timestampedPlanText));

  // Publication records an insertion time only for a new or replaced physical row. A republished
  // row with the same identity keeps unknown firstIndexedMs (0), found by comparing with
  // scan_publish_files.
  const QByteArray originalFileId(16, '\x03');
  const QByteArray replacementFileId(16, '\x04');
  const qint64 canonicalFileId =
    scalarInt(database.database, QStringLiteral("SELECT file_id FROM files"));
  QVERIFY(canonicalFileId > 0);
  QSqlQuery updateFile(database.database);
  QVERIFY(updateFile.prepare(QStringLiteral(
    "UPDATE files SET volume_serial=?,physical_file_id=?,last_seen_run=? "
    "WHERE dir_id=? AND leaf_name=?")));
  updateFile.bindValue(0, 7);
  updateFile.bindValue(1, originalFileId);
  updateFile.bindValue(2, 2);
  updateFile.bindValue(3, dirId);
  updateFile.bindValue(4, leafName);
  QVERIFY(updateFile.exec());
  QVERIFY(updateFile.prepare(QStringLiteral(
    "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode,is_partial) "
    "VALUES(2,10,20,0,0)")));
  QVERIFY(updateFile.exec());
  QVERIFY(updateFile.prepare(QStringLiteral(
    "INSERT INTO scan_publish_files(file_id,dir_id,leaf_name,hash,size_bytes,media_type,"
    "volume_serial,physical_file_id,last_seen_run) VALUES(?,?,?,?,?,?,?,?,1)")));
  updateFile.bindValue(0, canonicalFileId);
  updateFile.bindValue(1, dirId);
  updateFile.bindValue(2, leafName);
  updateFile.bindValue(
    3,
    QByteArray::fromHex(
      "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"));
  updateFile.bindValue(4, 10);
  updateFile.bindValue(5, 1);
  updateFile.bindValue(6, 7);
  updateFile.bindValue(7, originalFileId);
  QVERIFY(updateFile.exec());
  QVERIFY(updateFile.prepare(QStringLiteral(
    "INSERT INTO scan_stage_files(dir_id,leaf_name,hash,size_bytes,media_type,volume_serial,"
    "physical_file_id,last_seen_run,skip_reason) VALUES(?,?,?,?,?,?,?,2,0)")));
  updateFile.bindValue(0, dirId);
  updateFile.bindValue(1, leafName);
  updateFile.bindValue(
    2,
    QByteArray::fromHex(
      "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"));
  updateFile.bindValue(3, 10);
  updateFile.bindValue(4, 1);
  updateFile.bindValue(5, 7);
  updateFile.bindValue(6, originalFileId);
  QVERIFY(updateFile.exec());
  QVERIFY(updateFile.prepare(QStringLiteral(
    "UPDATE files SET first_indexed_ms=0,last_attempt_ms=0,last_successful_ms=0,"
    "last_manual_run_id=0 WHERE file_id=?")));
  updateFile.bindValue(0, canonicalFileId);
  QVERIFY(updateFile.exec());
  QVERIFY2(
    DatabaseManager::markCacheValidationScanRunVerifiedToDatabase(
      database.database, 2, 700, 2, &error),
    qPrintable(error));
  state = loadCacheValidationFileState(
    database.database, *pathKey, &error);
  QVERIFY(state.has_value());
  QCOMPARE(state->firstIndexedMs, qint64{0});
  QCOMPARE(state->lastSuccessfulMs, qint64{700});

  QVERIFY(updateFile.prepare(QStringLiteral(
    "UPDATE files SET physical_file_id=?,last_seen_run=? WHERE dir_id=? AND leaf_name=?")));
  updateFile.bindValue(0, replacementFileId);
  updateFile.bindValue(1, 3);
  updateFile.bindValue(2, dirId);
  updateFile.bindValue(3, leafName);
  QVERIFY(updateFile.exec());
  QVERIFY(updateFile.prepare(QStringLiteral(
    "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode,is_partial) "
    "VALUES(3,30,40,0,0)")));
  QVERIFY(updateFile.exec());
  QVERIFY(updateFile.prepare(QStringLiteral(
    "INSERT INTO scan_stage_files(dir_id,leaf_name,hash,size_bytes,media_type,volume_serial,"
    "physical_file_id,last_seen_run,skip_reason) VALUES(?,?,?,?,?,?,?,3,0)")));
  updateFile.bindValue(0, dirId);
  updateFile.bindValue(1, leafName);
  updateFile.bindValue(
    2,
    QByteArray::fromHex(
      "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"));
  updateFile.bindValue(3, 10);
  updateFile.bindValue(4, 1);
  updateFile.bindValue(5, 7);
  updateFile.bindValue(6, replacementFileId);
  QVERIFY(updateFile.exec());
  QVERIFY2(
    DatabaseManager::markCacheValidationScanRunVerifiedToDatabase(
      database.database, 3, 800, 3, &error),
    qPrintable(error));
  state = loadCacheValidationFileState(
    database.database, *pathKey, &error);
  QVERIFY(state.has_value());
  QCOMPARE(state->firstIndexedMs, qint64{800});
  QCOMPARE(state->lastSuccessfulMs, qint64{800});

  DatabaseManager::CacheValidationRunRecord record;
  record.configurationDigest = QByteArray(32, '\x01');
  record.targetGeneration = 7;
  record.createdMs = 600;
  record.updatedMs = 600;
  qint64 runId = 0;
  QVERIFY2(
    DatabaseManager::createCacheValidationRunToDatabase(
      database.database, record, &runId, &error),
    qPrintable(error));
  QVERIFY(runId > 0);
  DatabaseManager::CacheValidationRunScopeRecord scope;
  scope.runId = runId;
  scope.scopePathKey = QByteArrayLiteral("scope");
  scope.scopeLocator = QStringLiteral("C:/scope");
  scope.rootFileId = QByteArray(16, '\x02');
  scope.orderingLane = DatabaseManager::CacheValidationOrderingLane::Timestamped;
  scope.timestampLane = DatabaseManager::CacheValidationTimestampLane::SuccessfullyVerified;
  scope.cursorPathKey = QByteArrayLiteral("cursor");
  scope.cursorRowId = 42;
  scope.cursorLastAttemptMs = 601;
  scope.cursorLastSuccessfulMs = 602;
  scope.cursorFirstIndexedMs = 603;
  QVERIFY2(
    DatabaseManager::upsertCacheValidationRunScopeToDatabase(
      database.database, scope, &error),
    qPrintable(error));
  DatabaseManager::CacheValidationRunScopeRecord pendingIdentityScope;
  pendingIdentityScope.runId = runId;
  pendingIdentityScope.scopePathKey = QByteArrayLiteral("zz-pending-scope");
  pendingIdentityScope.scopeLocator = QStringLiteral("D:/pending");
  // The first run reservation happens before per-scope authorization has captured a physical root
  // identity. The database layer must save a fixed-width zero identity here, because an empty BLOB
  // is invalid.
  QVERIFY2(
    DatabaseManager::upsertCacheValidationRunScopeToDatabase(
      database.database, pendingIdentityScope, &error),
    qPrintable(error));
  const auto pendingScopes = DatabaseManager::loadCacheValidationRunScopesFromDatabase(
    database.database, runId, &error);
  QVERIFY2(!pendingScopes.isEmpty(), qPrintable(error));
  const auto pendingIdentityIt = std::find_if(
    pendingScopes.cbegin(), pendingScopes.cend(), [](const auto& candidate) {
      return candidate.scopePathKey == QByteArrayLiteral("zz-pending-scope");
    });
  QVERIFY(pendingIdentityIt != pendingScopes.cend());
  QCOMPARE(pendingIdentityIt->rootFileId, QByteArray(16, '\0'));
  const auto loadedRun = DatabaseManager::loadCacheValidationRunFromDatabase(
    database.database, runId, &error);
  QVERIFY2(loadedRun.has_value(), qPrintable(error));
  QCOMPARE(loadedRun->targetGeneration, qint64{7});
  auto newerRun = *loadedRun;
  newerRun.state = DatabaseManager::CacheValidationRunState::Completed;
  newerRun.updatedMs = 900;
  QVERIFY2(
    DatabaseManager::updateCacheValidationRunToDatabase(
      database.database, newerRun, &error),
    qPrintable(error));
  auto staleRun = newerRun;
  staleRun.state = DatabaseManager::CacheValidationRunState::Running;
  staleRun.updatedMs = 800;
  QVERIFY2(
    DatabaseManager::updateCacheValidationRunToDatabase(
      database.database, staleRun, &error),
    qPrintable(error));
  const auto settledRun = DatabaseManager::loadCacheValidationRunFromDatabase(
    database.database, runId, &error);
  QVERIFY2(settledRun.has_value(), qPrintable(error));
  QCOMPARE(settledRun->state, DatabaseManager::CacheValidationRunState::Completed);
  QCOMPARE(settledRun->updatedMs, qint64{900});
  const auto loadedScopes = DatabaseManager::loadCacheValidationRunScopesFromDatabase(
    database.database, runId, &error);
  QVERIFY2(!loadedScopes.isEmpty(), qPrintable(error));
  QCOMPARE(
    loadedScopes.front().orderingLane,
    DatabaseManager::CacheValidationOrderingLane::Timestamped);
  QCOMPARE(
    loadedScopes.front().timestampLane,
    DatabaseManager::CacheValidationTimestampLane::SuccessfullyVerified);
  QCOMPARE(loadedScopes.front().cursorPathKey, QByteArrayLiteral("cursor"));
  QCOMPARE(loadedScopes.front().cursorRowId, qint64{42});
  QCOMPARE(loadedScopes.front().cursorLastAttemptMs, qint64{601});
  QCOMPARE(loadedScopes.front().cursorLastSuccessfulMs, qint64{602});
  QCOMPARE(loadedScopes.front().cursorFirstIndexedMs, qint64{603});

  QSqlQuery remove(database.database);
  QVERIFY(remove.prepare(QStringLiteral("DELETE FROM files WHERE dir_id=? AND leaf_name=?")));
  remove.bindValue(0, dirId);
  remove.bindValue(1, leafName);
  QVERIFY(remove.exec());
  QVERIFY(!loadCacheValidationFileState(
             database.database, *pathKey, &error)
              .has_value());
}

void DatabaseSchemaResetTests::cacheValidationPersistenceRollsBackAfterCommitBusy()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString databasePath = directory.filePath(QStringLiteral("cache-validation-commit.sqlite"));

  ScopedDatabase writer(databasePath);
  QVERIFY2(writer.database.open(), qPrintable(writer.database.lastError().text()));
  QString schemaError;
  QVERIFY2(
    dedup::initializeEmptyDatabaseSchema(writer.database, &schemaError),
    qPrintable(schemaError));

  QSqlQuery writerPragma(writer.database);
  QVERIFY2(
    writerPragma.exec(QStringLiteral("PRAGMA journal_mode=DELETE")) && writerPragma.next(),
    qPrintable(writerPragma.lastError().text()));
  QCOMPARE(writerPragma.value(0).toString().toLower(), QStringLiteral("delete"));
  QVERIFY(writerPragma.exec(QStringLiteral("PRAGMA busy_timeout=1")));

  const QString statePath = QStringLiteral("C:/cache/commit-busy.jpg");
  const auto statePathKey = dedup::binaryPathKeyForDatabase(QStringView(statePath));
  QVERIFY(statePathKey.has_value());
  qint64 stateDirId = 0;
  QString stateLeafName;
  QVERIFY2(
    dedup::ensureFileDirectoryForPath(
      writer.database, statePath, &stateDirId, &stateLeafName, &schemaError),
    qPrintable(schemaError));
  QSqlQuery seedFile(writer.database);
  QVERIFY(seedFile.prepare(QStringLiteral(
    "INSERT INTO files(dir_id,leaf_name,hash,size_bytes,media_type) VALUES(?,?,?,?,?)")));
  seedFile.bindValue(0, stateDirId);
  seedFile.bindValue(1, stateLeafName);
  seedFile.bindValue(2, testSha256Digest(0xCC));
  seedFile.bindValue(3, 1);
  seedFile.bindValue(4, 1);
  QVERIFY2(seedFile.exec(), qPrintable(seedFile.lastError().text()));
  const qint64 stateFileId = seedFile.lastInsertId().toLongLong();
  QVERIFY(stateFileId > 0);

  ScopedDatabase reader(databasePath);
  QVERIFY2(reader.database.open(), qPrintable(reader.database.lastError().text()));
  QSqlQuery hold(reader.database);
  QVERIFY2(hold.exec(QStringLiteral("BEGIN")), qPrintable(hold.lastError().text()));
  QVERIFY2(
    hold.exec(QStringLiteral("SELECT COUNT(*) FROM files")) && hold.next(),
    qPrintable(hold.lastError().text()));

  DatabaseManager::CacheValidationFileState state;
  state.fileId = stateFileId;
  state.pathKey = *statePathKey;
  state.volumeSerial = 7;
  state.lastAttemptMs = 100;
  state.lastSuccessfulMs = 100;
  QString persistenceError;
  QVERIFY(!DatabaseManager::upsertCacheValidationFileStateToDatabase(
    writer.database, state, &persistenceError, true));
  QVERIFY2(!persistenceError.isEmpty(), "The forced busy COMMIT did not report an error.");

  QVERIFY2(hold.exec(QStringLiteral("ROLLBACK")), qPrintable(hold.lastError().text()));
  hold.finish();

  persistenceError.clear();
  QVERIFY2(
    DatabaseManager::upsertCacheValidationFileStateToDatabase(
      writer.database, state, &persistenceError, true),
    qPrintable(persistenceError));
  QCOMPARE(
    scalarInt(
      writer.database,
      QStringLiteral(
        "SELECT COUNT(*) FROM files "
        "WHERE file_id=%1 AND last_successful_ms=100")
        .arg(stateFileId)),
    1);
}

void DatabaseSchemaResetTests::cacheValidationMetadataSurvivesVacuum()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  ScopedDatabase database(directory.filePath(QStringLiteral("validation-vacuum.sqlite")));
  QVERIFY(database.database.open());
  QString error;
  QVERIFY2(
    dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));

  QSqlQuery seed(database.database);
  QVERIFY2(
    seed.exec(QStringLiteral(
      "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode,is_partial) "
      "VALUES(41,100,200,0,0)")),
    qPrintable(seed.lastError().text()));

  const QString path = directory.filePath(QStringLiteral("vacuum.jpg"))
                         .replace(QLatin1Char('\\'), QLatin1Char('/'));
  const auto pathKey = dedup::binaryPathKeyForDatabase(QStringView(path));
  QVERIFY(pathKey.has_value());
  qint64 vacuumDirId = 0;
  QString vacuumLeafName;
  QVERIFY2(
    dedup::ensureFileDirectoryForPath(
      database.database, path, &vacuumDirId, &vacuumLeafName, &error),
    qPrintable(error));
  QVERIFY(seed.prepare(QStringLiteral(
    "INSERT INTO files(dir_id,leaf_name,hash,size_bytes,media_type,last_seen_run) "
    "VALUES(?,?,?,?,?,41)")));
  seed.bindValue(0, vacuumDirId);
  seed.bindValue(1, vacuumLeafName);
  seed.bindValue(
    2,
    QByteArray::fromHex(
      "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"));
  seed.bindValue(3, 1234);
  seed.bindValue(4, 1);
  QVERIFY2(seed.exec(), qPrintable(seed.lastError().text()));

  const QByteArray statePathKey = *pathKey;
  QVERIFY(DatabaseManager::markCacheValidationPathsVerifiedToDatabase(
    database.database, {statePathKey}, 300, 17, &error));
  QSqlQuery setVolume(database.database);
  QVERIFY(setVolume.prepare(QStringLiteral(
    "UPDATE files SET volume_serial=?,first_indexed_ms=? WHERE dir_id=? AND leaf_name=?")));
  setVolume.bindValue(0, 9);
  setVolume.bindValue(1, 250);
  setVolume.bindValue(2, vacuumDirId);
  setVolume.bindValue(3, vacuumLeafName);
  QVERIFY2(setVolume.exec(), qPrintable(setVolume.lastError().text()));

  DatabaseManager::CacheValidationRunRecord run;
  run.configurationDigest = QByteArray(32, '\x11');
  run.targetGeneration = 41;
  run.mode = DatabaseManager::CacheValidationRunMode::ManualFull;
  run.ordering = DatabaseManager::CacheValidationRunOrdering::OldestFirst;
  run.state = DatabaseManager::CacheValidationRunState::Running;
  run.createdMs = 301;
  run.startedMs = 302;
  run.updatedMs = 303;
  run.checkedCount = 4;
  run.remainingCount = 12;
  run.removedCount = 1;
  run.changedCount = 2;
  run.unresolvedCount = 3;
  run.currentScopePathKey = QByteArrayLiteral("scope");
  run.lastError = QStringLiteral("retained for vacuum round-trip");
  qint64 runId = 0;
  QVERIFY2(
    DatabaseManager::createCacheValidationRunToDatabase(
      database.database, run, &runId, &error),
    qPrintable(error));
  QVERIFY(runId > 0);

  DatabaseManager::CacheValidationRunScopeRecord scope;
  scope.runId = runId;
  scope.scopePathKey = QByteArrayLiteral("scope");
  scope.scopeLocator = QStringLiteral("C:/scope");
  scope.rootVolumeSerial = 9;
  scope.rootFileId = QByteArray(16, '\x22');
  scope.orderingLane = DatabaseManager::CacheValidationOrderingLane::Timestamped;
  scope.timestampLane = DatabaseManager::CacheValidationTimestampLane::SuccessfullyVerified;
  scope.cursorPathKey = statePathKey;
  scope.cursorRowId = 17;
  scope.cursorLastAttemptMs = 304;
  scope.cursorLastSuccessfulMs = 305;
  scope.cursorFirstIndexedMs = 250;
  scope.state = DatabaseManager::CacheValidationRunState::Paused;
  scope.checkedCount = 4;
  scope.remainingCount = 12;
  scope.removedCount = 1;
  scope.changedCount = 2;
  scope.unresolvedCount = 3;
  scope.lastAttemptMs = 306;
  scope.lastError = QStringLiteral("scope detail");
  QVERIFY2(
    DatabaseManager::upsertCacheValidationRunScopeToDatabase(
      database.database, scope, &error),
    qPrintable(error));

  QSqlQuery journalMode(database.database);
  QVERIFY2(
    journalMode.exec(QStringLiteral("PRAGMA journal_mode = DELETE")),
    qPrintable(journalMode.lastError().text()));
  QVERIFY2(
    journalMode.next(), qPrintable(journalMode.lastError().text()));
  seed.finish();
  setVolume.finish();
  journalMode.finish();
  QSqlQuery vacuum(database.database);
  QVERIFY2(vacuum.exec(QStringLiteral("VACUUM")), qPrintable(vacuum.lastError().text()));
  QCOMPARE(
    scalarInt(database.database, QStringLiteral("PRAGMA user_version")),
    dedup::kCurrentDatabaseSchemaVersion);

  const auto stateAfter = loadCacheValidationFileState(
    database.database, statePathKey, &error);
  QVERIFY2(stateAfter.has_value(), qPrintable(error));
  QCOMPARE(stateAfter->volumeSerial, quint64{9});
  QCOMPARE(stateAfter->firstIndexedMs, qint64{250});
  QCOMPARE(stateAfter->lastSuccessfulMs, qint64{300});
  QCOMPARE(stateAfter->lastManualRunId, qint64{17});

  const auto runAfter = DatabaseManager::loadCacheValidationRunFromDatabase(
    database.database, runId, &error);
  QVERIFY2(runAfter.has_value(), qPrintable(error));
  QCOMPARE(runAfter->targetGeneration, qint64{41});
  QCOMPARE(runAfter->state, DatabaseManager::CacheValidationRunState::Running);
  QCOMPARE(runAfter->checkedCount, qint64{4});
  QCOMPARE(runAfter->remainingCount, qint64{12});
  QCOMPARE(runAfter->lastError, QStringLiteral("retained for vacuum round-trip"));

  const auto scopesAfter = DatabaseManager::loadCacheValidationRunScopesFromDatabase(
    database.database, runId, &error);
  QVERIFY2(scopesAfter.size() == 1, qPrintable(error));
  QCOMPARE(scopesAfter.constFirst().scopePathKey, QByteArrayLiteral("scope"));
  QCOMPARE(scopesAfter.constFirst().cursorPathKey, statePathKey);
  QCOMPARE(scopesAfter.constFirst().cursorRowId, qint64{17});
  QCOMPARE(scopesAfter.constFirst().cursorLastSuccessfulMs, qint64{305});
  QCOMPARE(
    scopesAfter.constFirst().state, DatabaseManager::CacheValidationRunState::Paused);
  QCOMPARE(scopesAfter.constFirst().lastError, QStringLiteral("scope detail"));

  // VACUUM may reassign rowids, so an update after it must still use the saved run identity.
  auto resumed = *runAfter;
  resumed.state = DatabaseManager::CacheValidationRunState::Running;
  resumed.updatedMs = 400;
  resumed.checkedCount = 5;
  QVERIFY2(
    DatabaseManager::updateCacheValidationRunToDatabase(
      database.database, resumed, &error),
    qPrintable(error));
  const auto resumedAfter = DatabaseManager::loadCacheValidationRunFromDatabase(
    database.database, runId, &error);
  QVERIFY2(resumedAfter.has_value(), qPrintable(error));
  QCOMPARE(resumedAfter->state, DatabaseManager::CacheValidationRunState::Running);
  QCOMPARE(resumedAfter->checkedCount, qint64{5});
}

void DatabaseSchemaResetTests::directoryIssueFiltersIgnoreCaseOfNonAsciiNames_data()
{
  QTest::addColumn<QString>("scope");
  QTest::addColumn<QString>("folder");
  QTest::addColumn<QString>("excluded");
  QTest::addColumn<QString>("scopeFilter");
  QTest::addColumn<bool>("isExcluded");
  QTest::addColumn<bool>("scopeMatches");
  const auto row = [](const char* name, const char* scope, const char* folder, const char* excluded,
                      const char* scopeFilter, const bool isExcluded, const bool scopeMatches) {
    QTest::newRow(name) << QString::fromUtf8(scope) << QString::fromUtf8(folder)
                        << QString::fromUtf8(excluded) << QString::fromUtf8(scopeFilter)
                        << isExcluded << scopeMatches;
  };
  row("capital", "D:/Zdjęcia/Łódź", "D:/Zdjęcia/Łódź/Święta/sub", "D:/Zdjęcia/Łódź/Święta",
      "D:/Zdjęcia/Łódź", true, true);
  row("folder itself", "D:/Zdjęcia/Łódź", "D:/Zdjęcia/Łódź/Święta", "D:/Zdjęcia/Łódź/Święta",
      "d:/zdjęcia/łódź", true, true);
  row("ascii", "D:/Photos", "D:/Photos/Easter/sub", "d:\\photos\\EASTER", "d:\\PHOTOS", true, true);
  row("sibling", "D:/Zdjęcia", "D:/Zdjęcia/Święta 2", "D:/Zdjęcia/Święta", "D:/Zdję", false, false);
  row("wildcards", "D:/P1", "D:/P1/abXcd", "D:/P1/ab_cd", "D:/P[1]", false, false);
  row("whole drive", "D:/", "D:/x/y", "D:/", "D:/", true, true);
}

void DatabaseSchemaResetTests::directoryIssueFiltersIgnoreCaseOfNonAsciiNames()
{
  QFETCH(QString, scope);
  QFETCH(QString, folder);
  QFETCH(QString, excluded);
  QFETCH(QString, scopeFilter);
  QFETCH(bool, isExcluded);
  QFETCH(bool, scopeMatches);
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  ScopedDatabase database(directory.filePath(QStringLiteral("issues.sqlite")));
  QVERIFY(database.database.open());
  QString error;
  QVERIFY2(dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));
  QSqlQuery seed(database.database);
  QVERIFY2(
    seed.exec(QStringLiteral(
      "INSERT INTO scan_discovery_sessions("
      "id,configuration_digest,generation,state,coverage_state,media_mode,"
      "authorization_epoch,created_ms,updated_ms) VALUES(1,zeroblob(32),1,0,0,0,1,10,10)")),
    qPrintable(seed.lastError().text()));
  QVERIFY(seed.prepare(QStringLiteral(
    "INSERT INTO scan_directory_issues("
    "session_id,scope_ordinal,scope_path_key,directory_path_key,scope_locator,directory_locator,"
    "reason_category,reason_text,first_seen_ms,last_seen_ms,occurrence_count) "
    "VALUES(1,0,X'01',X'02',?,?,0,'access denied',5,5,1)")));
  seed.addBindValue(scope);
  seed.addBindValue(folder);
  QVERIFY2(seed.exec(), qPrintable(seed.lastError().text()));

  const DatabaseManager::DirectoryIssueCounts badge =
    DatabaseManager::countDirectoryIssuesFromDatabase(database.database, 1, {excluded}, false);
  QVERIFY2(badge.errorMessage.isEmpty(), qPrintable(badge.errorMessage));
  QCOMPARE(badge.activeCount, qint64{isExcluded ? 0 : 1});

  using Activity = DatabaseManager::DirectoryIssueActivityFilter;
  const auto matching = [&](const Activity activity, const QString& scopeLocator) {
    DatabaseManager::DirectoryIssuePageRequest request;
    request.currentSessionId = 1;
    request.activityFilter = activity;
    request.scopeLocator = scopeLocator;
    request.enabledExcludedScopes = {excluded};
    const auto page =
      DatabaseManager::loadDirectoryIssuePageFromDatabase(database.database, request);
    return page.errorMessage.isEmpty() ? page.matchingCount : qint64{-1};
  };
  QCOMPARE(matching(Activity::Active, {}), qint64{isExcluded ? 0 : 1});
  QCOMPARE(matching(Activity::Excluded, {}), qint64{isExcluded ? 1 : 0});
  QCOMPARE(matching(Activity::All, scopeFilter), qint64{scopeMatches ? 1 : 0});
}

void DatabaseSchemaResetTests::directoryIssuePagesFilterExclusionsAndClearHistory()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("issues.sqlite"));
  ScopedDatabase database(path);
  QVERIFY(database.database.open());
  QString error;
  QVERIFY2(
    dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));

  QSqlQuery seed(database.database);
  const QStringList statements{
    QStringLiteral(
      "INSERT INTO scan_discovery_sessions("
      "id,configuration_digest,generation,state,coverage_state,media_mode,"
      "authorization_epoch,created_ms,updated_ms) "
      "VALUES(1,zeroblob(32),1,0,0,0,1,10,10),"
      "(2,X'0101010101010101010101010101010101010101010101010101010101010101',"
      "1,0,0,0,1,20,20),"
      "(3,X'0202020202020202020202020202020202020202020202020202020202020202',"
      "2,6,0,0,1,30,30)"),
    QStringLiteral(
      "INSERT INTO scan_directory_issues("
      "session_id,scope_ordinal,scope_path_key,directory_path_key,scope_locator,"
      "directory_locator,reason_category,reason_text,first_seen_ms,last_seen_ms,"
      "occurrence_count) VALUES"
      "(1,0,X'01',X'11','C:/scope','C:/scope/old',3,'old failure',100,100,1),"
      "(2,0,X'01',X'12','C:/scope','C:/scope/skipped/a',0,'access denied',200,200,1),"
      "(2,0,X'01',X'13','C:/scope','C:/scope/live/b',1,'identity changed',250,250,2),"
      "(2,0,X'02',X'14','D:/other','D:/other/c',2,'walk incomplete',300,300,1),"
      "(3,0,X'03',X'15','E:/failed','E:/failed/newest',3,'failed session',350,350,1)"),
  };
  for (const QString& statement : statements)
  {
    QVERIFY2(seed.exec(statement), qPrintable(seed.lastError().text()));
  }

  DatabaseManager::DirectoryIssuePageRequest request;
  const QStringList enabledExcludedScopes{QStringLiteral("C:/scope/skipped")};
  request.pageSize = 1;
  request.enabledExcludedScopes = enabledExcludedScopes;
  DatabaseManager::DirectoryIssuePage first =
    DatabaseManager::loadDirectoryIssuePageFromPath(path, request);
  QVERIFY2(first.errorMessage.isEmpty(), qPrintable(first.errorMessage));
  QCOMPARE(first.totalHistoryCount, qint64{5});
  QCOMPARE(first.activeCount, qint64{2});
  QCOMPARE(first.matchingCount, qint64{2});
  QCOMPARE(first.rows.size(), 1);
  QCOMPARE(first.rows.constFirst().directoryLocator, QStringLiteral("D:/other/c"));
  QVERIFY(first.hasMore);

  request.beforeLastSeenMs = first.nextLastSeenMs;
  request.beforeId = first.nextId;
  const DatabaseManager::DirectoryIssuePage second =
    DatabaseManager::loadDirectoryIssuePageFromDatabase(database.database, request);
  QVERIFY2(second.errorMessage.isEmpty(), qPrintable(second.errorMessage));
  QCOMPARE(second.rows.size(), 1);
  QCOMPARE(second.rows.constFirst().directoryLocator, QStringLiteral("C:/scope/live/b"));
  QVERIFY(!second.hasMore);

  request = {};
  request.currentSessionId = 2;
  request.activityFilter = DatabaseManager::DirectoryIssueActivityFilter::Excluded;
  request.enabledExcludedScopes = enabledExcludedScopes;
  const DatabaseManager::DirectoryIssuePage excluded =
    DatabaseManager::loadDirectoryIssuePageFromDatabase(database.database, request);
  QVERIFY2(excluded.errorMessage.isEmpty(), qPrintable(excluded.errorMessage));
  QCOMPARE(excluded.matchingCount, qint64{1});
  QCOMPARE(excluded.rows.constFirst().directoryLocator, QStringLiteral("C:/scope/skipped/a"));
  QVERIFY(excluded.rows.constFirst().excluded);

  request = {};
  request.currentSessionId = 2;
  request.sessionFilter = DatabaseManager::DirectoryIssueSessionFilter::History;
  request.activityFilter = DatabaseManager::DirectoryIssueActivityFilter::All;
  request.searchText = QStringLiteral("old");
  request.enabledExcludedScopes = enabledExcludedScopes;
  const DatabaseManager::DirectoryIssuePage history =
    DatabaseManager::loadDirectoryIssuePageFromDatabase(database.database, request);
  QCOMPARE(history.matchingCount, qint64{1});
  QCOMPARE(history.rows.constFirst().sessionId, qint64{1});

  // The badge uses the aggregate path instead of the sorted page query. It must report the same
  // active count for the current session, with exclusions filtered, without materializing any issue
  // rows.
  const DatabaseManager::DirectoryIssueCounts aggregate =
    DatabaseManager::countDirectoryIssuesFromDatabase(
      database.database, 2, enabledExcludedScopes);
  QVERIFY2(aggregate.errorMessage.isEmpty(), qPrintable(aggregate.errorMessage));
  QCOMPARE(aggregate.activeCount, qint64{2});
  QCOMPARE(aggregate.totalHistoryCount, qint64{5});
  QVERIFY(aggregate.historyCountIncluded);
  const DatabaseManager::DirectoryIssueCounts aggregateFromPath =
    DatabaseManager::countDirectoryIssuesFromPath(path, 2, enabledExcludedScopes);
  QVERIFY2(
    aggregateFromPath.errorMessage.isEmpty(), qPrintable(aggregateFromPath.errorMessage));
  QCOMPARE(aggregateFromPath.activeCount, qint64{2});
  QCOMPARE(aggregateFromPath.totalHistoryCount, qint64{5});
  QVERIFY(aggregateFromPath.historyCountIncluded);

  // The live badge must refresh without paying for the full history archive. A lazy result reports
  // the active count and marks the history total as unmeasured, which is different from zero.
  const DatabaseManager::DirectoryIssueCounts activeOnly =
    DatabaseManager::countDirectoryIssuesFromDatabase(
      database.database, 2, enabledExcludedScopes, false);
  QVERIFY2(activeOnly.errorMessage.isEmpty(), qPrintable(activeOnly.errorMessage));
  QCOMPARE(activeOnly.activeCount, qint64{2});
  QCOMPARE(activeOnly.totalHistoryCount, qint64{0});
  QVERIFY(!activeOnly.historyCountIncluded);

  const DatabaseManager::DirectoryIssueCounts activeOnlyFromPath =
    DatabaseManager::countDirectoryIssuesFromPath(
      path, 2, enabledExcludedScopes, false);
  QVERIFY2(
    activeOnlyFromPath.errorMessage.isEmpty(), qPrintable(activeOnlyFromPath.errorMessage));
  QCOMPARE(activeOnlyFromPath.activeCount, qint64{2});
  QVERIFY(!activeOnlyFromPath.historyCountIncluded);

  QSqlQuery aggregatePlan(database.database);
  QVERIFY(aggregatePlan.exec(QStringLiteral(
    "EXPLAIN QUERY PLAN SELECT COUNT(*) FROM scan_directory_issues "
    "WHERE session_id = 2 AND resolution = 0")));
  QString aggregatePlanText;
  while (aggregatePlan.next())
  {
    aggregatePlanText += aggregatePlan.value(3).toString();
  }
  QVERIFY2(
    aggregatePlanText.contains(QStringLiteral("idx_scan_directory_issues_active_session")),
    qPrintable(aggregatePlanText));
  QVERIFY(!aggregatePlanText.contains(QStringLiteral("USE TEMP B-TREE"), Qt::CaseInsensitive));

  QCOMPARE(
    DatabaseManager::countActiveDirectoryIssueDescendantsFromPath(
      path, QStringLiteral("C:/scope"), 0, &error, enabledExcludedScopes),
    qint64{1});
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QVERIFY2(
    DatabaseManager::clearDirectoryIssueHistoryFromDatabase(
      database.database, &error, true, 0, enabledExcludedScopes),
    qPrintable(error));
  QCOMPARE(
    scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues")), 2);
  QCOMPARE(
    scalarInt(
      database.database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_directory_issues "
        "WHERE session_id=2 AND directory_locator IN ('C:/scope/live/b','D:/other/c')")),
    2);
}

void DatabaseSchemaResetTests::cancelledDirectoryIssueHistoryClearRollsBackAtomically()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("issues-clear-cancel.sqlite"));
  ScopedDatabase database(path);
  QVERIFY(database.database.open());
  QString error;
  QVERIFY2(
    dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));

  QSqlQuery seed(database.database);
  QVERIFY2(seed.exec(QStringLiteral(
               "INSERT INTO scan_discovery_sessions("
               "id,configuration_digest,generation,state,coverage_state,media_mode,"
               "authorization_epoch,created_ms,updated_ms) VALUES "
               "(1,zeroblob(32),1,0,0,0,1,10,10),"
               "(2,zeroblob(32),2,0,0,0,1,20,20)")),
           qPrintable(seed.lastError().text()));
  QVERIFY2(seed.exec(QStringLiteral(
               "INSERT INTO scan_directory_issues("
               "session_id,scope_ordinal,scope_path_key,directory_path_key,scope_locator,"
               "directory_locator,reason_category,reason_text,first_seen_ms,last_seen_ms,"
               "occurrence_count) VALUES "
               "(1,0,X'01',X'11','C:/scope','C:/scope/active',0,'active',100,100,1),"
               "(2,0,X'02',X'12','D:/scope','D:/scope/history',0,'history',200,200,1)")),
           qPrintable(seed.lastError().text()));

  const int before = scalarInt(
    database.database, QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues"));
  QCOMPARE(before, 2);

  std::atomic_bool cancelled = true;
  QVERIFY(!DatabaseManager::clearDirectoryIssueHistoryFromDatabase(
    database.database, &error, true, 1, {}, &cancelled));
  QVERIFY2(error.contains(QStringLiteral("cancelled"), Qt::CaseInsensitive), qPrintable(error));
  QCOMPARE(
    scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues")),
    before);

  // The writer connection still works after the owned transaction was rolled back at the
  // cancellation boundary.
  cancelled.store(false, std::memory_order_release);
  QVERIFY2(
    DatabaseManager::clearDirectoryIssueHistoryFromDatabase(
      database.database, &error, true, 1, {}, &cancelled),
    qPrintable(error));
  QCOMPARE(
    scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues")),
    1);
}

void DatabaseSchemaResetTests::legacySchemaIsDetectedWithoutMutation()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("legacy.sqlite"));
  QString error;
  QVERIFY2(createLegacyFixture(path, false, &error), qPrintable(error));
  const QByteArray before = fileHash(path);

  {
    ScopedDatabase database(path);
    QVERIFY(database.database.open());
    dedup::SchemaMaintenanceStatus status;
    QVERIFY2(dedup::ensureDatabaseSchema(database.database, &error, &status), qPrintable(error));
    QVERIFY(status.cleanResetRequired);
    QCOMPARE(status.sourceSchemaVersion, 5);
    QCOMPARE(scalarInt(database.database, QStringLiteral("PRAGMA user_version")), 5);
  }
  QCOMPARE(fileHash(path), before);
}

void DatabaseSchemaResetTests::physicalV7SchemaIsDetectedWithoutMutation()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("physical-v7.sqlite"));
  QString error;
  QVERIFY2(createPhysicalV7Fixture(path, &error), qPrintable(error));
  const QByteArray before = fileHash(path);

  {
    ScopedDatabase database(path);
    QVERIFY(database.database.open());
    dedup::SchemaMaintenanceStatus status;
    QVERIFY2(dedup::ensureDatabaseSchema(database.database, &error, &status), qPrintable(error));
    QVERIFY(status.cleanResetRequired);
    QCOMPARE(status.sourceSchemaVersion, 7);
    QCOMPARE(scalarInt(database.database, QStringLiteral("PRAGMA user_version")), 7);
    QCOMPARE(
      scalarInt(
        database.database,
        QStringLiteral(
          "SELECT COUNT(*) FROM pragma_table_info('files') WHERE name='hash_hex'")),
      1);
    QCOMPARE(
      scalarInt(
        database.database,
        QStringLiteral(
          "SELECT COUNT(*) FROM pragma_table_info('files') WHERE name='hash'")),
      0);
  }
  // The startup probe must not write to a physical v7 cache. Reset is a separate explicit
  // operation.
  QCOMPARE(fileHash(path), before);

  DatabaseManager::CleanResetResult reset;
  QVERIFY2(
    DatabaseManager::resetScanCacheAtPath(
      path, DatabaseManager::CleanResetConfirmation::Confirmed, &reset, &error),
    qPrintable(error));
  QVERIFY(reset.resetPerformed);

  ScopedDatabase database(path);
  QVERIFY(database.database.open());
  QCOMPARE(
    scalarInt(database.database, QStringLiteral("PRAGMA user_version")),
    dedup::kCurrentDatabaseSchemaVersion);
  QCOMPARE(scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM files")), 0);
  // Configuration lives in the profile store; only the Trash journal survives.
  QCOMPARE(
    scalarInt(
      database.database,
      QStringLiteral(
        "SELECT COUNT(*) FROM sqlite_schema WHERE type='table' AND name IN "
        "('scopes','excluded_scopes','scope_preferences','scope_locator_exclusions')")),
    0);
  QCOMPARE(
    scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM trash_items")), 1);
}

void DatabaseSchemaResetTests::resetRequiresExplicitConfirmation()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("legacy.sqlite"));
  QString error;
  QVERIFY2(createLegacyFixture(path, false, &error), qPrintable(error));
  const QByteArray before = fileHash(path);
  DatabaseManager::CleanResetResult result;
  QVERIFY(!DatabaseManager::resetScanCacheAtPath(
    path, DatabaseManager::CleanResetConfirmation::NotConfirmed, &result, &error));
  QVERIFY(!result.resetPerformed);
  QCOMPARE(fileHash(path), before);
}

void DatabaseSchemaResetTests::confirmedResetPreservesConfigurationAndTrashJournal()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("legacy.sqlite"));
  const QString preferencesPath = directory.filePath(QStringLiteral("ui-preferences.ini"));
  QString error;
  QVERIFY2(createLegacyFixture(path, false, &error), qPrintable(error));
  {
    QSettings preferences(preferencesPath, QSettings::IniFormat);
    preferences.setValue(QStringLiteral("window/minimizeToTray"), true);
    preferences.setValue(QStringLiteral("window/customState"), QStringLiteral("preserve-me"));
    preferences.sync();
    QCOMPARE(preferences.status(), QSettings::NoError);
  }
  const QByteArray preferencesBefore = fileHash(preferencesPath);

  DatabaseManager::CleanResetResult result;
  QVERIFY2(
    DatabaseManager::resetScanCacheAtPath(
      path, DatabaseManager::CleanResetConfirmation::Confirmed, &result, &error),
    qPrintable(error));
  QVERIFY(result.resetPerformed);
  QCOMPARE(result.preservedTrashOperations, 1);
  QCOMPARE(result.preservedTrashItems, 1);
  QVERIFY(!QFileInfo::exists(path + QStringLiteral(".scan-cache-reset-new")));
  QVERIFY(!QFileInfo::exists(path + QStringLiteral(".scan-cache-reset-backup")));
  QCOMPARE(fileHash(preferencesPath), preferencesBefore);
  {
    QSettings preferences(preferencesPath, QSettings::IniFormat);
    QCOMPARE(preferences.value(QStringLiteral("window/minimizeToTray")).toBool(), true);
    QCOMPARE(
      preferences.value(QStringLiteral("window/customState")).toString(),
      QStringLiteral("preserve-me"));
  }

  ScopedDatabase database(path);
  QVERIFY(database.database.open());
  QCOMPARE(
    scalarInt(database.database, QStringLiteral("PRAGMA user_version")),
    dedup::kCurrentDatabaseSchemaVersion);
  QCOMPARE(scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM files")), 0);
  QCOMPARE(scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM scan_runs")), 0);
  // Old configuration tables in the cache are not carried into the fresh one. The profile store
  // owns configuration.
  QCOMPARE(
    scalarInt(
      database.database,
      QStringLiteral(
        "SELECT COUNT(*) FROM sqlite_schema WHERE type='table' AND name IN "
        "('scopes','excluded_scopes','scope_preferences','scope_locator_exclusions')")),
    0);
  QCOMPARE(
    scalarInt(
      database.database, QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues WHERE id=77")),
    0);
  QCOMPARE(
    scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM trash_operations")), 1);
  QCOMPARE(scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM trash_items")), 1);
  QSqlQuery quickCheck(database.database);
  QVERIFY(quickCheck.exec(QStringLiteral("PRAGMA quick_check")));
  QVERIFY(quickCheck.next());
  QCOMPARE(quickCheck.value(0).toString(), QStringLiteral("ok"));
  QVERIFY(!quickCheck.next());
}

void DatabaseSchemaResetTests::detachedV8ResetPreservesOnlyTrashJournal()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("detached-v8.sqlite"));
  QString error;
  QVERIFY2(createLegacyFixture(path, false, &error), qPrintable(error));
  DatabaseManager::CleanResetResult legacyReset;
  QVERIFY2(
    DatabaseManager::resetScanCacheAtPath(
      path,
      DatabaseManager::CleanResetConfirmation::Confirmed,
      &legacyReset,
      &error),
    qPrintable(error));

  DatabaseManager::CleanResetResult result;
  QVERIFY2(
    DatabaseManager::resetScanCacheAtPath(
      path, DatabaseManager::CleanResetConfirmation::Confirmed, &result, &error),
    qPrintable(error));
  QVERIFY(result.resetPerformed);
  QCOMPARE(result.preservedTrashOperations, 1);
  QCOMPARE(result.preservedTrashItems, 1);

  ScopedDatabase database(path);
  QVERIFY(database.database.open());
  QCOMPARE(
    scalarInt(database.database, QStringLiteral("PRAGMA user_version")),
    dedup::kCurrentDatabaseSchemaVersion);
  QCOMPARE(
    scalarInt(
      database.database,
      QStringLiteral(
        "SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND "
        "name IN ('scopes','excluded_scopes','scope_preferences',"
        "'scope_locator_exclusions')")),
    0);
  QCOMPARE(scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM files")), 0);
  QCOMPARE(scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM scan_runs")), 0);
  QCOMPARE(scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM trash_operations")), 1);
  QCOMPARE(scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM trash_items")), 1);
}

void DatabaseSchemaResetTests::detachedPhysicalV8ResetPreservesOnlyTrashJournal()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("detached-physical-v8.sqlite"));
  QString error;
  QVERIFY2(createDetachedPhysicalV8Fixture(path, &error), qPrintable(error));

  DatabaseManager::CleanResetResult result;
  QVERIFY2(
    DatabaseManager::resetScanCacheAtPath(
      path, DatabaseManager::CleanResetConfirmation::Confirmed, &result, &error),
    qPrintable(error));
  QVERIFY(result.resetPerformed);
  QCOMPARE(result.preservedTrashOperations, 0);
  QCOMPARE(result.preservedTrashItems, 0);

  ScopedDatabase database(path);
  QVERIFY(database.database.open());
  QCOMPARE(
    scalarInt(database.database, QStringLiteral("PRAGMA user_version")),
    dedup::kCurrentDatabaseSchemaVersion);
  QCOMPARE(
    scalarInt(
      database.database,
      QStringLiteral(
        "SELECT COUNT(*) FROM sqlite_schema WHERE type='table' AND name IN "
        "('scopes','excluded_scopes','scope_preferences','scope_locator_exclusions')")),
    0);
  QCOMPARE(scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM files")), 0);
}

void DatabaseSchemaResetTests::resetKeepsUnreadableCacheUnderAnotherName_data()
{
  QTest::addColumn<int>("intactBytes");
  QTest::newRow("not a database") << 0;
  QTest::newRow("header only") << 100;
}

void DatabaseSchemaResetTests::resetKeepsUnreadableCacheUnderAnotherName()
{
  QFETCH(int, intactBytes);
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("cache.sqlite"));
  QString error;
  {
    DatabaseManager healthy(path);
    QVERIFY2(healthy.initialize(&error), qPrintable(error));
  }
  {
    QFile file(path);
    QVERIFY(file.open(QIODevice::ReadWrite));
    QVERIFY(file.seek(intactBytes));
    const QByteArray damage(16'384 - intactBytes, 'x');
    QCOMPARE(file.write(damage), damage.size());
  }
  const QByteArray damaged = fileHash(path);
  {
    DatabaseManager unreadable(path);
    QVERIFY(!unreadable.initialize(&error));
  }

  DatabaseManager::CleanResetResult result;
  QVERIFY2(
    DatabaseManager::resetScanCacheAtPath(
      path, DatabaseManager::CleanResetConfirmation::Confirmed, &result, &error),
    qPrintable(error));
  QVERIFY(result.resetPerformed);
  QCOMPARE(QFileInfo(result.damagedDatabasePath).absolutePath(), QFileInfo(path).absolutePath());
  QCOMPARE(fileHash(result.damagedDatabasePath), damaged);

  DatabaseManager fresh(path);
  QVERIFY2(fresh.initialize(&error), qPrintable(error));
  QVERIFY(!fresh.schemaUpgradeInfo().resetRequired);
}

void DatabaseSchemaResetTests::resetLeavesLockedCacheInPlace()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("cache.sqlite"));
  QString error;
  {
    DatabaseManager healthy(path);
    QVERIFY2(healthy.initialize(&error), qPrintable(error));
  }
  {
    ScopedDatabase other(path);
    QVERIFY(other.database.open());
    QSqlQuery lock(other.database);
    QVERIFY(lock.exec(QStringLiteral("PRAGMA locking_mode = EXCLUSIVE")));
    QVERIFY(lock.exec(QStringLiteral("BEGIN EXCLUSIVE")));
    DatabaseManager::CleanResetResult result;
    QVERIFY(!DatabaseManager::resetScanCacheAtPath(
      path, DatabaseManager::CleanResetConfirmation::Confirmed, &result, &error));
    QVERIFY(!error.isEmpty());
    QVERIFY(result.damagedDatabasePath.isEmpty());
  }
  QCOMPARE(
    QDir(directory.path()).entryList({QStringLiteral("*.damaged-*")}, QDir::Files), QStringList{});
  DatabaseManager reopened(path);
  QVERIFY2(reopened.initialize(&error), qPrintable(error));
}

void DatabaseSchemaResetTests::resetSetsDamagedCacheAsideDespiteUnfinishedTrash_data()
{
  QTest::addColumn<QString>("stagedPath");
  QTest::addColumn<QString>("journalSuffix");
  QTest::addColumn<QString>("unreadableSuffix");
  QTest::addColumn<bool>("setAside");
  const QString inBin = QStringLiteral("C:\\$Recycle.Bin\\S-1-5-21-1\\$RABCDEF.jpg");
  const QString outsideBin = QStringLiteral("C:\\photos\\.dedup-staged-1.jpg");
  const QString replacement = QStringLiteral(".scan-cache-reset-new");
  const QString backup = QStringLiteral(".scan-cache-reset-backup");
  QTest::newRow("not moved yet") << QString() << QString() << QString() << true;
  QTest::newRow("in the bin") << inBin << QString() << QString() << true;
  QTest::newRow("renamed outside the bin") << outsideBin << QString() << QString() << false;
  QTest::newRow("interrupted reset, in the bin") << inBin << QString() << replacement << true;
  QTest::newRow("interrupted reset, renamed outside the bin")
    << outsideBin << QString() << replacement << false;
  QTest::newRow("only a backup, in the bin") << inBin << backup << QString() << true;
  QTest::newRow("only a backup, renamed outside the bin")
    << outsideBin << backup << QString() << false;
}

void DatabaseSchemaResetTests::resetSetsDamagedCacheAsideDespiteUnfinishedTrash()
{
  QFETCH(QString, stagedPath);
  QFETCH(QString, journalSuffix);
  QFETCH(QString, unreadableSuffix);
  QFETCH(bool, setAside);
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString databasePath = directory.filePath(QStringLiteral("cache.sqlite"));
  const QString path = databasePath + journalSuffix;
  const QByteArray needle("needle-row-on-its-own-page");
  QString error;
  QVERIFY2(createLegacyFixture(path, true, &error), qPrintable(error));
  {
    ScopedDatabase database(path);
    QVERIFY(database.database.open());
    QSqlQuery query(database.database);
    QVERIFY(query.prepare(QStringLiteral("UPDATE trash_items SET staged_path=?")));
    query.bindValue(0, stagedPath.isNull() ? QStringLiteral("") : stagedPath);
    QVERIFY2(query.exec(), qPrintable(query.lastError().text()));
    QVERIFY(query.exec(QStringLiteral("CREATE TABLE damaged_fixture(value TEXT)")));
    QVERIFY(query.prepare(QStringLiteral("INSERT INTO damaged_fixture VALUES(?)")));
    query.bindValue(0, QString::fromLatin1(needle));
    QVERIFY(query.exec());
    QVERIFY(query.exec(QStringLiteral("PRAGMA wal_checkpoint(TRUNCATE)")));
  }
  {
    QFile file(path);
    QVERIFY(file.open(QIODevice::ReadWrite));
    const QByteArray bytes = file.readAll();
    const qsizetype pageSize =
      (static_cast<uchar>(bytes.at(16)) << 8) | static_cast<uchar>(bytes.at(17));
    const qsizetype at = bytes.indexOf(needle);
    QVERIFY(pageSize >= 512 && at > pageSize);
    QVERIFY(file.seek(at / pageSize * pageSize));
    QCOMPARE(file.write(QByteArray(pageSize, 'x')), qint64{pageSize});
  }
  const QByteArray damaged = fileHash(path);
  if (!unreadableSuffix.isEmpty())
  {
    QFile unreadable(databasePath + unreadableSuffix);
    QVERIFY(unreadable.open(QIODevice::WriteOnly));
    QVERIFY(unreadable.write("not a sqlite database") > 0);
  }

  DatabaseManager::CleanResetResult result;
  const bool reset = DatabaseManager::resetScanCacheAtPath(
    databasePath, DatabaseManager::CleanResetConfirmation::Confirmed, &result, &error);
  QVERIFY2(reset == setAside, qPrintable(error));
  QCOMPARE(result.damagedDatabasePath.isEmpty(), !setAside);
  QCOMPARE(result.unfinishedTrashOperations, setAside ? 1 : 0);
  QCOMPARE(fileHash(setAside ? result.damagedDatabasePath : path), damaged);
}

void DatabaseSchemaResetTests::unreadableLeftoverDoesNotBlockResetOfReadableCache()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("cache.sqlite"));
  QString error;
  QVERIFY2(createLegacyFixture(path, false, &error), qPrintable(error));
  QFile leftover(path + QStringLiteral(".scan-cache-reset-new"));
  QVERIFY(leftover.open(QIODevice::WriteOnly));
  QVERIFY(leftover.write("not a sqlite database") > 0);
  leftover.close();

  DatabaseManager::CleanResetResult result;
  QVERIFY2(
    DatabaseManager::resetScanCacheAtPath(
      path, DatabaseManager::CleanResetConfirmation::Confirmed, &result, &error),
    qPrintable(error));
  QVERIFY(result.resetPerformed);
  QVERIFY(result.damagedDatabasePath.isEmpty());
  QVERIFY(!leftover.exists());
}

void DatabaseSchemaResetTests::currentCacheResetRequiresConfirmationAndResetsCache()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("current-reset-alias.sqlite"));
  {
    ScopedDatabase database(path);
    QVERIFY(database.database.open());
    QString error;
    QVERIFY2(
      dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));
    qint64 aliasDirId = 0;
    QVERIFY2(
      dedup::ensureFileDirectoryId(
        database.database,
        QStringLiteral("alias/"),
        QByteArray("alias-key"),
        &aliasDirId,
        &error),
      qPrintable(error));
    QSqlQuery file(database.database);
    QVERIFY(file.prepare(QStringLiteral(
      "INSERT INTO files(dir_id,leaf_name,hash,size_bytes,media_type) VALUES(?,?,?,?,?)")));
    file.bindValue(0, aliasDirId);
    file.bindValue(1, QStringLiteral("alias.bin"));
    file.bindValue(2, testSha256Digest(0xBB));
    file.bindValue(3, 1234);
    file.bindValue(4, 0);
    QVERIFY2(file.exec(), qPrintable(file.lastError().text()));
    // Discarded cache data need not pass integrity checks to be reset.
    QSqlQuery discarded(database.database);
    QVERIFY(discarded.exec(QStringLiteral("PRAGMA foreign_keys = OFF")));
    QVERIFY(discarded.exec(QStringLiteral("CREATE TABLE discarded_parent(id INTEGER PRIMARY KEY)")));
    QVERIFY(discarded.exec(QStringLiteral(
      "CREATE TABLE discarded_child(parent_id INTEGER REFERENCES discarded_parent(id))")));
    QVERIFY(discarded.exec(QStringLiteral("INSERT INTO discarded_child VALUES(42)")));
    QVERIFY(discarded.exec(QStringLiteral("PRAGMA foreign_key_check")));
    QVERIFY(discarded.next());
  }

  const QByteArray before = fileHash(path);
  const QString interruptedBackup = directory.filePath(QStringLiteral("old-cache.sqlite"));
  QVERIFY(QFile::copy(path, interruptedBackup));
  DatabaseManager::CleanResetResult result;
  QString error;
  QVERIFY(!DatabaseManager::resetScanCacheAtPath(
    path, DatabaseManager::CleanResetConfirmation::NotConfirmed, &result, &error));
  QVERIFY(!result.resetPerformed);
  QVERIFY(error.contains(QStringLiteral("not explicitly confirmed"), Qt::CaseInsensitive));
  QCOMPARE(fileHash(path), before);

  error.clear();
  QVERIFY2(
    DatabaseManager::resetScanCacheAtPath(
      path, DatabaseManager::CleanResetConfirmation::Confirmed, &result, &error),
    qPrintable(error));
  QVERIFY(result.resetPerformed);
  QVERIFY(!QFileInfo::exists(path + QStringLiteral(".scan-cache-reset-new")));
  QVERIFY(!QFileInfo::exists(path + QStringLiteral(".scan-cache-reset-backup")));

  // Reopening after publication must finish off a leftover backup without validating the discarded
  // tables or asking for another reset.
  const QString backupPath = path + QStringLiteral(".scan-cache-reset-backup");
  QVERIFY(QFile::rename(interruptedBackup, backupPath));
  {
    DatabaseManager reopened(path);
    QVERIFY2(reopened.initialize(&error), qPrintable(error));
    QVERIFY(!QFileInfo::exists(backupPath));
    QVERIFY(!QFileInfo::exists(backupPath + QStringLiteral("-wal")));
    QVERIFY(!QFileInfo::exists(backupPath + QStringLiteral("-shm")));
  }

  ScopedDatabase database(path);
  QVERIFY(database.database.open());
  QCOMPARE(
    scalarInt(database.database, QStringLiteral("PRAGMA user_version")),
    dedup::kCurrentDatabaseSchemaVersion);
  QCOMPARE(scalarInt(database.database, QStringLiteral("PRAGMA auto_vacuum")), 2);
  QCOMPARE(scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM files")), 0);
}

void DatabaseSchemaResetTests::activeTrashRecoveryRejectsReset()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("active.sqlite"));
  QString error;
  QVERIFY2(createLegacyFixture(path, true, &error), qPrintable(error));
  const QByteArray before = fileHash(path);
  DatabaseManager::CleanResetResult result;
  QVERIFY(!DatabaseManager::resetScanCacheAtPath(
    path, DatabaseManager::CleanResetConfirmation::Confirmed, &result, &error));
  QVERIFY(error.contains(QStringLiteral("Trash recovery is incomplete")));
  QVERIFY(!result.resetPerformed);
  QCOMPARE(fileHash(path), before);
}

void DatabaseSchemaResetTests::resetRollbackPreservesUnrelatedCurrentOnIdentityMismatch()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("identity-mismatch.sqlite"));
  const QString backupPath = path + QStringLiteral(".scan-cache-reset-backup");
  QString error;
  QVERIFY2(createCurrentFixture(path, QStringLiteral("Z:/unrelated"), &error), qPrintable(error));
  QVERIFY2(createLegacyFixture(backupPath, false, &error), qPrintable(error));
  const QByteArray mainBefore = fileHash(path);
  const QByteArray backupBefore = fileHash(backupPath);

  dedup::PhysicalFileIdentity wrongPublishedIdentity;
  {
    const auto backup = dedup::inspectPhysicalFile(
      std::filesystem::path(backupPath.toStdWString()),
      {},
      dedup::FileContentLeaseMode::NoDeleteSharing);
    QVERIFY(backup.has_value());
    wrongPublishedIdentity = backup->identity;
  }

  QVERIFY(!DatabaseManager::restoreResetDatabaseBackupAtPath(
    path, &error, &wrongPublishedIdentity, nullptr));
  QVERIFY(error.contains(QStringLiteral("unrelated current database"), Qt::CaseInsensitive));
  QCOMPARE(fileHash(path), mainBefore);
  QCOMPARE(fileHash(backupPath), backupBefore);
}

void DatabaseSchemaResetTests::resetFinalizationPreservesReplacedBackupOnIdentityMismatch()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("backup-mismatch.sqlite"));
  const QString backupPath = path + QStringLiteral(".scan-cache-reset-backup");
  QString error;
  QVERIFY2(createCurrentFixture(path, QStringLiteral("Z:/published"), &error), qPrintable(error));
  QVERIFY2(createLegacyFixture(backupPath, false, &error), qPrintable(error));
  const QByteArray mainBefore = fileHash(path);
  const QByteArray backupBefore = fileHash(backupPath);

  dedup::PhysicalFileIdentity publishedIdentity;
  {
    const auto main = dedup::inspectPhysicalFile(
      std::filesystem::path(path.toStdWString()),
      {},
      dedup::FileContentLeaseMode::NoDeleteSharing);
    QVERIFY(main.has_value());
    publishedIdentity = main->identity;
  }
  QVERIFY(!DatabaseManager::finalizeResetDatabaseBackupAtPath(
    path, &error, &publishedIdentity, &publishedIdentity));
  QVERIFY2(
    error.contains(QStringLiteral("identity-authorized cleanup"), Qt::CaseInsensitive),
    qPrintable(error));
  QCOMPARE(fileHash(path), mainBefore);
  QCOMPARE(fileHash(backupPath), backupBefore);
}

void DatabaseSchemaResetTests::interruptedResetRecoveryCoversEveryReplacementBoundary()
{
  // A reset from the incompatible fixture gives a fresh baseline cache with only that source's
  // Trash journal entry (C:/photos/a.jpg). A promoted replacement keeps its own
  // createCurrentFixture tag.
  const QString incompatibleSourceTrash = QStringLiteral("C:/photos/a.jpg");
  const auto verifyCurrentDatabase = [](const QString& path, const QString& expectedTrashTag) {
    ScopedDatabase database(path);
    QVERIFY(database.database.open());
    QCOMPARE(
      scalarInt(database.database, QStringLiteral("PRAGMA user_version")),
      dedup::kCurrentDatabaseSchemaVersion);
    QCOMPARE(
      scalarInt(
        database.database,
        QStringLiteral("SELECT COUNT(*) FROM sqlite_schema WHERE type='table' AND name='scopes'")),
      0);
    QCOMPARE(scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM trash_items")), 1);
    QSqlQuery trash(database.database);
    QVERIFY(trash.prepare(QStringLiteral("SELECT COUNT(*) FROM trash_items WHERE original_path=?")));
    trash.bindValue(0, expectedTrashTag);
    QVERIFY(trash.exec());
    QVERIFY(trash.next());
    QCOMPARE(trash.value(0).toInt(), 1);
    QSqlQuery quickCheck(database.database);
    QVERIFY(quickCheck.exec(QStringLiteral("PRAGMA quick_check")));
    QVERIFY(quickCheck.next());
    QCOMPARE(quickCheck.value(0).toString(), QStringLiteral("ok"));
    QVERIFY(!quickCheck.next());
  };

  {
    // Crash before the old main is renamed: the valid legacy main still wins and the prepared
    // replacement is discarded.
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath(QStringLiteral("before-backup.sqlite"));
    QString error;
    QVERIFY2(createLegacyFixture(path, false, &error), qPrintable(error));
    QVERIFY2(
      createCurrentFixture(
        path + QStringLiteral(".scan-cache-reset-new"), QStringLiteral("Z:/prepared-only"), &error),
      qPrintable(error));
    DatabaseManager::CleanResetResult result;
    QVERIFY2(
      DatabaseManager::resetScanCacheAtPath(
        path, DatabaseManager::CleanResetConfirmation::Confirmed, &result, &error),
      qPrintable(error));
    QVERIFY(result.resetPerformed);
    verifyCurrentDatabase(path, incompatibleSourceTrash);
    QVERIFY(!QFileInfo::exists(path + QStringLiteral(".scan-cache-reset-new")));
    QVERIFY(!QFileInfo::exists(path + QStringLiteral(".scan-cache-reset-backup")));
  }

  {
    // Crash after the old main is renamed but before the replacement is
    // published: the validated replacement wins and the backup is removed.
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath(QStringLiteral("after-backup.sqlite"));
    QString error;
    QVERIFY2(
      createLegacyFixture(path + QStringLiteral(".scan-cache-reset-backup"), false, &error),
      qPrintable(error));
    QVERIFY2(
      createCurrentFixture(
        path + QStringLiteral(".scan-cache-reset-new"), QStringLiteral("Z:/replacement"), &error),
      qPrintable(error));
    // The recovered main is a valid baseline cache, so the confirmed reset goes ahead and carries
    // over only the winner's Trash journal.
    DatabaseManager::CleanResetResult result;
    QVERIFY2(
      DatabaseManager::resetScanCacheAtPath(
        path, DatabaseManager::CleanResetConfirmation::Confirmed, &result, &error),
      qPrintable(error));
    QVERIFY(result.resetPerformed);
    verifyCurrentDatabase(path, QStringLiteral("Z:/replacement"));
    QVERIFY(!QFileInfo::exists(path + QStringLiteral(".scan-cache-reset-new")));
    // A delete-pending backup can still show its name until the last native validation handle
    // closes. Recovery is complete anyway: the main is the validated replacement and the backup
    // can't be reopened for mutation.
  }

  {
    // A valid legacy main wins over a redundant backup. Recovery removes the backup and the reset
    // can proceed.
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath(QStringLiteral("legacy-main-with-backup.sqlite"));
    QString error;
    QVERIFY2(createLegacyFixture(path, false, &error), qPrintable(error));
    QVERIFY2(
      createCurrentFixture(
        path + QStringLiteral(".scan-cache-reset-backup"),
        QStringLiteral("Z:/obsolete-backup"),
        &error),
      qPrintable(error));
    DatabaseManager::CleanResetResult result;
    QVERIFY2(
      DatabaseManager::resetScanCacheAtPath(
        path, DatabaseManager::CleanResetConfirmation::Confirmed, &result, &error),
      qPrintable(error));
    QVERIFY(result.resetPerformed);
    verifyCurrentDatabase(path, incompatibleSourceTrash);
    QVERIFY(!QFileInfo::exists(path + QStringLiteral(".scan-cache-reset-backup")));
  }

  {
    // Crash after publication but before backup cleanup: the current main stays and the short-lived
    // legacy backup is removed.
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath(QStringLiteral("after-publication.sqlite"));
    QString error;
    QVERIFY2(createCurrentFixture(path, QStringLiteral("Z:/published"), &error), qPrintable(error));
    QVERIFY2(
      createLegacyFixture(path + QStringLiteral(".scan-cache-reset-backup"), false, &error),
      qPrintable(error));
    // The recovered main is a valid baseline cache, so the confirmed reset goes ahead and carries
    // over only the winner's Trash journal.
    DatabaseManager::CleanResetResult result;
    QVERIFY2(
      DatabaseManager::resetScanCacheAtPath(
        path, DatabaseManager::CleanResetConfirmation::Confirmed, &result, &error),
      qPrintable(error));
    QVERIFY(result.resetPerformed);
    verifyCurrentDatabase(path, QStringLiteral("Z:/published"));
    QVERIFY(!QFileInfo::exists(path + QStringLiteral(".scan-cache-reset-backup")));
  }

  {
    // If publication never produced a replacement, the separately validated backup is restored and
    // the reset can safely run again.
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath(QStringLiteral("backup-only.sqlite"));
    QString error;
    QVERIFY2(
      createLegacyFixture(path + QStringLiteral(".scan-cache-reset-backup"), false, &error),
      qPrintable(error));
    DatabaseManager::CleanResetResult result;
    QVERIFY2(
      DatabaseManager::resetScanCacheAtPath(
        path, DatabaseManager::CleanResetConfirmation::Confirmed, &result, &error),
      qPrintable(error));
    QVERIFY(result.resetPerformed);
    verifyCurrentDatabase(path, incompatibleSourceTrash);
    QVERIFY(!QFileInfo::exists(path + QStringLiteral(".scan-cache-reset-backup")));
  }

  {
    // An invalid main is replaced only after the sibling replacement has passed its own schema and
    // integrity validation.
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath(QStringLiteral("invalid-main.sqlite"));
    QFile invalidMain(path);
    QVERIFY(invalidMain.open(QIODevice::WriteOnly));
    QCOMPARE(invalidMain.write("invalid"), qint64{7});
    invalidMain.close();
    QString error;
    QVERIFY2(
      createCurrentFixture(
        path + QStringLiteral(".scan-cache-reset-new"),
        QStringLiteral("Z:/validated-replacement"),
        &error),
      qPrintable(error));
    // The recovered main is a valid baseline cache, so the confirmed reset goes ahead and carries
    // over only the winner's Trash journal.
    DatabaseManager::CleanResetResult result;
    QVERIFY2(
      DatabaseManager::resetScanCacheAtPath(
        path, DatabaseManager::CleanResetConfirmation::Confirmed, &result, &error),
      qPrintable(error));
    QVERIFY(result.resetPerformed);
    verifyCurrentDatabase(path, QStringLiteral("Z:/validated-replacement"));
    QVERIFY(!QFileInfo::exists(path + QStringLiteral(".scan-cache-reset-new")));
  }
}

void DatabaseSchemaResetTests::interruptedResetNeverDeletesOnlyInvalidDatabase_data()
{
  QTest::addColumn<QStringList>("suffixes");
  QTest::newRow("main and replacement") << QStringList{{}, QStringLiteral(".scan-cache-reset-new")};
  QTest::newRow("main and backup") << QStringList{{}, QStringLiteral(".scan-cache-reset-backup")};
  QTest::newRow("no main") << QStringList{QStringLiteral(".scan-cache-reset-backup")};
}

void DatabaseSchemaResetTests::interruptedResetNeverDeletesOnlyInvalidDatabase()
{
  QFETCH(QStringList, suffixes);
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("damaged.sqlite"));
  for (const QString& suffix : std::as_const(suffixes))
  {
    QFile file(path + suffix);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QVERIFY(file.write("not a sqlite database" + suffix.toLatin1()) > 0);
  }

  QString error;
  {
    DatabaseManager unreadable(path);
    QVERIFY(!unreadable.initialize(&error));
  }
  for (const QString& suffix : std::as_const(suffixes))
  {
    QVERIFY(QFileInfo::exists(path + suffix));
  }

  DatabaseManager::CleanResetResult result;
  QVERIFY2(
    DatabaseManager::resetScanCacheAtPath(
      path, DatabaseManager::CleanResetConfirmation::Confirmed, &result, &error),
    qPrintable(error));
  QVERIFY(result.resetPerformed);
  QVERIFY(QFileInfo::exists(result.damagedDatabasePath));
  const QStringList kept =
    QDir(directory.path()).entryList({QStringLiteral("*.damaged-*")}, QDir::Files);
  QCOMPARE(kept.size(), suffixes.size());
  for (const QString& name : kept)
  {
    QFile file(directory.filePath(name));
    QVERIFY(file.open(QIODevice::ReadOnly));
    const QByteArray content = file.readAll();
    QVERIFY(content.startsWith("not a sqlite database"));
    QVERIFY(name.toLatin1().endsWith(content.mid(21)));
  }

  DatabaseManager fresh(path);
  QVERIFY2(fresh.initialize(&error), qPrintable(error));
  QVERIFY(!fresh.schemaUpgradeInfo().resetRequired);
}

void DatabaseSchemaResetTests::resultsRevisionObjectsCreatedForFreshDatabase()
{
  ScopedDatabase database(QStringLiteral(":memory:"));
  QVERIFY2(database.database.open(), qPrintable(database.database.lastError().text()));
  QString error;
  QVERIFY2(dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));

  const auto state = dedup::readResultsRevisionState(database.database);
  QVERIFY(state.has_value());
  QCOMPARE(state->lineage.size(), qsizetype{16});
  QCOMPARE(
    scalarInt(
      database.database,
      QStringLiteral(
        "SELECT COUNT(*) FROM results_revision WHERE id=1 AND typeof(lineage)='blob' "
        "AND length(lineage)=16 AND typeof(revision)='integer'")),
    1);
  QCOMPARE(scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM results_revision")), 1);
  QCOMPARE(resultsRevisionTriggerCount(database.database), 15);
  for (const auto& [name, owner] : expectedResultsRevisionTriggers())
  {
    QSqlQuery trigger(database.database);
    QVERIFY(trigger.prepare(
      QStringLiteral("SELECT tbl_name FROM sqlite_schema WHERE type='trigger' AND name=?")));
    trigger.addBindValue(name);
    QVERIFY2(trigger.exec() && trigger.next(), qPrintable(name));
    QCOMPARE(trigger.value(0).toString(), owner);
  }
  QVERIFY2(dedup::validateCurrentStorageLayout(database.database, &error), qPrintable(error));
}

void DatabaseSchemaResetTests::resultsRevisionObjectsAddedToExistingCacheWithoutReset()
{
  ScopedDatabase database(QStringLiteral(":memory:"));
  QVERIFY2(database.database.open(), qPrintable(database.database.lastError().text()));
  QString error;
  QVERIFY2(dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));
  QVERIFY2(dropResultsRevisionObjects(database.database, &error), qPrintable(error));
  QVERIFY2(
    executeSchemaQuery(
      database.database,
      QStringLiteral(
        "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode,is_partial) "
        "VALUES(1,1,2,0,0)"),
      &error),
    qPrintable(error));
  QVERIFY(!dedup::readResultsRevisionState(database.database).has_value());
  QCOMPARE(resultsRevisionTriggerCount(database.database), 0);
  // The objects are not part of the strict layout: an older cache stays valid.
  QVERIFY2(dedup::validateCurrentStorageLayout(database.database, &error), qPrintable(error));

  dedup::SchemaMaintenanceStatus status;
  QVERIFY2(dedup::ensureDatabaseSchema(database.database, &error, &status), qPrintable(error));
  QVERIFY(!status.cleanResetRequired);
  QCOMPARE(status.sourceSchemaVersion, dedup::kCurrentDatabaseSchemaVersion);
  QCOMPARE(
    scalarInt(database.database, QStringLiteral("PRAGMA user_version")),
    dedup::kCurrentDatabaseSchemaVersion);
  QCOMPARE(scalarInt(database.database, QStringLiteral("SELECT COUNT(*) FROM scan_runs")), 1);
  QVERIFY(dedup::readResultsRevisionState(database.database).has_value());
  QCOMPARE(resultsRevisionTriggerCount(database.database), 15);
  QVERIFY2(dedup::validateCurrentStorageLayout(database.database, &error), qPrintable(error));
}

void DatabaseSchemaResetTests::resultsRevisionEnsureIsIdempotentAndWritesNothing()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("revision-idempotent.sqlite"));
  QString error;
  {
    ScopedDatabase first(path);
    QVERIFY2(first.database.open(), qPrintable(first.database.lastError().text()));
    QVERIFY2(dedup::initializeEmptyDatabaseSchema(first.database, &error), qPrintable(error));
  }

  ScopedDatabase second(path);
  QVERIFY2(second.database.open(), qPrintable(second.database.lastError().text()));
  const auto before = dedup::readResultsRevisionState(second.database);
  QVERIFY(before.has_value());
  const int schemaVersionBefore =
    scalarInt(second.database, QStringLiteral("PRAGMA schema_version"));
  QVERIFY2(dedup::ensureDatabaseSchema(second.database, &error), qPrintable(error));
  const auto after = dedup::readResultsRevisionState(second.database);
  QVERIFY(after.has_value());
  QCOMPARE(after->lineage, before->lineage);
  QCOMPARE(after->revision, before->revision);
  QCOMPARE(scalarInt(second.database, QStringLiteral("PRAGMA schema_version")), schemaVersionBefore);
  QCOMPARE(scalarInt(second.database, QStringLiteral("SELECT total_changes()")), 0);
}

void DatabaseSchemaResetTests::resultsRevisionRepairRotatesLineage_data()
{
  QTest::addColumn<QStringList>("damage");
  const QString bump =
    QStringLiteral("BEGIN UPDATE results_revision SET revision=random() WHERE id=1; END");
  QTest::newRow("dropped trigger")
    << QStringList{QStringLiteral("DROP TRIGGER trg_results_revision_run_update")};
  QTest::newRow("changed trigger SQL") << QStringList{
    QStringLiteral("DROP TRIGGER trg_results_revision_finding_delete"),
    QStringLiteral(
      "CREATE TRIGGER trg_results_revision_finding_delete "
      "AFTER DELETE ON cache_validation_findings ")
      + bump};
  QTest::newRow("foreign trigger writing the token") << QStringList{QStringLiteral(
    "CREATE TRIGGER foreign_token_writer AFTER INSERT ON scan_volume_journals "
    "BEGIN UPDATE results_revision SET revision=0 WHERE id=1; END")};
  QTest::newRow("altered table DDL")
    << QStringList{QStringLiteral("ALTER TABLE results_revision ADD COLUMN extra INTEGER")};
  QTest::newRow("both insert twins on one table") << QStringList{
    QStringLiteral("DROP TRIGGER trg_results_revision_live_insert"),
    QStringLiteral(
      "CREATE TRIGGER trg_results_revision_live_insert AFTER INSERT ON scan_publish_files ")
      + bump};
  QTest::newRow("missing row") << QStringList{QStringLiteral("DELETE FROM results_revision")};
  QTest::newRow("non-integer revision")
    << QStringList{QStringLiteral("UPDATE results_revision SET revision='stale'")};
}

void DatabaseSchemaResetTests::resultsRevisionRepairRotatesLineage()
{
  QFETCH(QStringList, damage);
  ScopedDatabase database(QStringLiteral(":memory:"));
  QVERIFY2(database.database.open(), qPrintable(database.database.lastError().text()));
  QString error;
  QVERIFY2(dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));
  const auto before = dedup::readResultsRevisionState(database.database);
  QVERIFY(before.has_value());
  for (const QString& statement : damage)
  {
    QVERIFY2(executeSchemaQuery(database.database, statement, &error), qPrintable(error));
  }
  QVERIFY(!dedup::readResultsRevisionState(database.database).has_value());

  dedup::SchemaMaintenanceStatus status;
  QVERIFY2(dedup::ensureDatabaseSchema(database.database, &error, &status), qPrintable(error));
  QVERIFY(!status.cleanResetRequired);
  const auto after = dedup::readResultsRevisionState(database.database);
  QVERIFY(after.has_value());
  QVERIFY(after->lineage != before->lineage);
  QCOMPARE(resultsRevisionTriggerCount(database.database), 15);
  QCOMPARE(
    scalarInt(
      database.database,
      QStringLiteral("SELECT COUNT(*) FROM pragma_table_info('results_revision')")),
    3);
  QVERIFY2(dedup::validateCurrentStorageLayout(database.database, &error), qPrintable(error));
}

void DatabaseSchemaResetTests::resultsRevisionEnsureFailureDoesNotBlockOpen()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("revision-failure.sqlite"));
  QString error;
  {
    ScopedDatabase fixture(path);
    QVERIFY2(fixture.database.open(), qPrintable(fixture.database.lastError().text()));
    QVERIFY2(dedup::initializeEmptyDatabaseSchema(fixture.database, &error), qPrintable(error));
    QVERIFY2(dropResultsRevisionObjects(fixture.database, &error), qPrintable(error));
  }

  // A foreign view holds the table name, so the repair's DROP TABLE fails.
  {
    ScopedDatabase database(path);
    QVERIFY2(database.database.open(), qPrintable(database.database.lastError().text()));
    QVERIFY2(
      executeSchemaQuery(
        database.database,
        QStringLiteral("CREATE VIEW results_revision AS SELECT 1 AS id"),
        &error),
      qPrintable(error));
    dedup::SchemaMaintenanceStatus status;
    QVERIFY2(dedup::ensureDatabaseSchema(database.database, &error, &status), qPrintable(error));
    QVERIFY(!status.cleanResetRequired);
    QVERIFY(!dedup::readResultsRevisionState(database.database).has_value());
    QCOMPARE(resultsRevisionTriggerCount(database.database), 0);
    // The rollback left no trigger without its table, so covered writes still work.
    QVERIFY2(
      executeSchemaQuery(
        database.database,
        QStringLiteral(
          "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode,is_partial) "
          "VALUES(1,1,2,0,0)"),
        &error),
      qPrintable(error));
    QVERIFY2(
      executeSchemaQuery(database.database, QStringLiteral("DROP VIEW results_revision"), &error),
      qPrintable(error));
  }

  // A busy lock is not tested. It would fail the existing writes in ensureDatabaseSchema first, and
  // production runs WAL, where a reader never blocks the repair's COMMIT. A later ensure repairs
  // once the blocker is gone.
  {
    ScopedDatabase database(path);
    QVERIFY2(database.database.open(), qPrintable(database.database.lastError().text()));
    QVERIFY2(dedup::ensureDatabaseSchema(database.database, &error), qPrintable(error));
    QVERIFY(dedup::readResultsRevisionState(database.database).has_value());
  }
}

void DatabaseSchemaResetTests::resultsRevisionEnsureRunsBeforeIncompleteRunRecovery()
{
  ScopedDatabase database(QStringLiteral(":memory:"));
  QVERIFY2(database.database.open(), qPrintable(database.database.lastError().text()));
  QString error;
  QVERIFY2(dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));
  // An older build left an unfinished scan and never created the objects.
  QVERIFY2(dropResultsRevisionObjects(database.database, &error), qPrintable(error));
  QVERIFY2(seedRecoverableUnfinishedRun(database.database, 7, &error), qPrintable(error));

  bool recovered = false;
  std::optional<dedup::ResultsRevisionState> duringRecovery;
  dedup::setStartupRecoveryTestObserverForTesting(
    [&](const dedup::StartupRecoveryTestStats& stats) {
      recovered = stats.fullFilesCleanupAttempted;
      duringRecovery = dedup::readResultsRevisionState(database.database);
    });
  const auto observerGuard = qScopeGuard([]() {
    dedup::setStartupRecoveryTestObserverForTesting(dedup::StartupRecoveryTestObserver{});
  });

  QVERIFY2(dedup::ensureDatabaseSchema(database.database, &error), qPrintable(error));
  QVERIFY(recovered);
  // The objects existed while recovery wrote, so its writes went through the triggers.
  QVERIFY(duringRecovery.has_value());
  QCOMPARE(
    scalarInt(
      database.database, QStringLiteral("SELECT COUNT(*) FROM files WHERE last_seen_run=7")),
    0);
  const auto afterFirstOpen = dedup::readResultsRevisionState(database.database);
  QVERIFY(afterFirstOpen.has_value());
  QCOMPARE(afterFirstOpen->revision, duringRecovery->revision);

  // With the objects in place, the recovery writes themselves replace the token.
  // Run 8 is taken: recovery's own run row followed run 7.
  QVERIFY2(seedRecoverableUnfinishedRun(database.database, 20, &error), qPrintable(error));
  const auto beforeRecovery = dedup::readResultsRevisionState(database.database);
  QVERIFY(beforeRecovery.has_value());
  recovered = false;
  QVERIFY2(dedup::ensureDatabaseSchema(database.database, &error), qPrintable(error));
  QVERIFY(recovered);
  QCOMPARE(
    scalarInt(
      database.database, QStringLiteral("SELECT COUNT(*) FROM files WHERE last_seen_run=20")),
    0);
  const auto afterRecovery = dedup::readResultsRevisionState(database.database);
  QVERIFY(afterRecovery.has_value());
  QCOMPARE(afterRecovery->lineage, beforeRecovery->lineage);
  QVERIFY(afterRecovery->revision != beforeRecovery->revision);
}

void DatabaseSchemaResetTests::resultsRevisionSurvivesPublicationSwap()
{
  ScopedDatabase database(QStringLiteral(":memory:"));
  QVERIFY2(database.database.open(), qPrintable(database.database.lastError().text()));
  QString error;
  QVERIFY2(dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));
  QVERIFY2(
    executeSchemaQuery(
      database.database,
      QStringLiteral(
        "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode,is_partial) "
        "VALUES(1,1,0,0,0)"),
      &error),
    qPrintable(error));
  const auto beforeSwap = dedup::readResultsRevisionState(database.database);
  QVERIFY(beforeSwap.has_value());

  // ScanWorker's publication: the three renames and the run finalize in one transaction.
  const QStringList publication{
    QStringLiteral("BEGIN IMMEDIATE"),
    QStringLiteral("ALTER TABLE files RENAME TO files_swap_retired"),
    QStringLiteral("ALTER TABLE scan_publish_files RENAME TO files"),
    QStringLiteral("ALTER TABLE files_swap_retired RENAME TO scan_publish_files"),
    QStringLiteral("UPDATE scan_runs SET finished_ms=2 WHERE id=1"),
    QStringLiteral("COMMIT")};
  for (const QString& statement : publication)
  {
    QVERIFY2(executeSchemaQuery(database.database, statement, &error), qPrintable(error));
  }
  QCOMPARE(
    scalarInt(
      database.database,
      QStringLiteral(
        "SELECT COUNT(*) FROM sqlite_schema WHERE type='trigger' "
        "AND name='trg_results_revision_live_insert' AND tbl_name='scan_publish_files'")),
    1);
  const auto afterSwap = dedup::readResultsRevisionState(database.database);
  QVERIFY(afterSwap.has_value());
  QCOMPARE(afterSwap->lineage, beforeSwap->lineage);
  QVERIFY(afterSwap->revision != beforeSwap->revision);
  QVERIFY2(dedup::validateCurrentStorageLayout(database.database, &error), qPrintable(error));

  // The swapped orientation is not mistaken for damage.
  QVERIFY2(dedup::ensureDatabaseSchema(database.database, &error), qPrintable(error));
  const auto afterEnsure = dedup::readResultsRevisionState(database.database);
  QVERIFY(afterEnsure.has_value());
  QCOMPARE(afterEnsure->lineage, beforeSwap->lineage);
  QCOMPARE(afterEnsure->revision, afterSwap->revision);

  // The published table kept a complete trio: a write to the new files still bumps.
  qint64 swapDirId = 0;
  QString swapLeafName;
  QVERIFY2(
    dedup::ensureFileDirectoryForPath(
      database.database, QStringLiteral("C:/swap/a.jpg"), &swapDirId, &swapLeafName, &error),
    qPrintable(error));
  QVERIFY2(
    executeSchemaQuery(
      database.database,
      QStringLiteral(
        "INSERT INTO files(dir_id,leaf_name,hash,size_bytes,media_type,last_seen_run) "
        "VALUES(%1,'%2',zeroblob(32),1,1,1)")
        .arg(swapDirId)
        .arg(swapLeafName),
      &error),
    qPrintable(error));
  const auto afterInsert = dedup::readResultsRevisionState(database.database);
  QVERIFY(afterInsert.has_value());
  QVERIFY(afterInsert->revision != afterSwap->revision);
}

void DatabaseSchemaResetTests::resultsRevisionTriggersCoverStatementForms_data()
{
  QTest::addColumn<QString>("statement");
  QTest::addColumn<bool>("bumps");
  const QString insertFile = QStringLiteral(
    "INSERT INTO files(dir_id,leaf_name,hash,size_bytes,media_type,last_seen_run) ");
  const QString upsertFindingSql = QStringLiteral(
    "INSERT INTO cache_validation_findings("
    "path_key,path,scope_path_key,scope_locator,reason,first_seen_ms,last_seen_ms) "
    "VALUES(%1,'C:/forms/f.jpg',X'0A','C:/forms',1,1,2) "
    "ON CONFLICT(path_key) DO UPDATE SET resolved_ms=NULL,last_seen_ms=excluded.last_seen_ms");

  // files: the aggregate reads its rows directly.
  QTest::newRow("files insert")
    << insertFile + QStringLiteral("VALUES(1,'c.jpg',zeroblob(32),1,1,1)") << true;
  QTest::newRow("files insert select")
    << insertFile
         + QStringLiteral(
           "SELECT 1,'d.jpg',hash,size_bytes,media_type,last_seen_run "
           "FROM files WHERE file_id=1")
    << true;
  // REPLACE skips DELETE triggers (recursive_triggers is off); its INSERT still fires.
  QTest::newRow("files replace")
    << QStringLiteral(
         "REPLACE INTO files(file_id,dir_id,leaf_name,hash,size_bytes,media_type,last_seen_run) "
         "VALUES(1,1,'a.jpg',zeroblob(32),1,1,1)")
    << true;
  QTest::newRow("files upsert updating an aggregate column")
    << insertFile
         + QStringLiteral(
           "VALUES(1,'a.jpg',zeroblob(32),5,1,1) "
           "ON CONFLICT(dir_id,leaf_name) DO UPDATE SET size_bytes=excluded.size_bytes")
    << true;
  // DO UPDATE fires UPDATE triggers only, never AFTER INSERT.
  QTest::newRow("files upsert updating another column")
    << insertFile
         + QStringLiteral(
           "VALUES(1,'a.jpg',zeroblob(32),5,1,1) "
           "ON CONFLICT(dir_id,leaf_name) DO UPDATE SET volume_serial=excluded.size_bytes")
    << false;
  QTest::newRow("files delete") << QStringLiteral("DELETE FROM files WHERE file_id=2") << true;
  QTest::newRow("files delete without where") << QStringLiteral("DELETE FROM files") << true;
  QTest::newRow("files update of an aggregate column")
    << QStringLiteral("UPDATE files SET size_bytes=size_bytes+1 WHERE file_id=1") << true;
  QTest::newRow("files update of an aggregate column to its own value")
    << QStringLiteral("UPDATE files SET last_seen_run=last_seen_run WHERE file_id=1") << true;
  QTest::newRow("files update of non-aggregate columns")
    << QStringLiteral(
         "UPDATE files SET volume_serial=7,attributes=1 "
         "WHERE file_id=1")
    << false;

  // scan_publish_files carries the same trio: the swap turns it into files.
  QTest::newRow("publish insert")
    << QStringLiteral(
         "INSERT INTO scan_publish_files(dir_id,leaf_name,hash,size_bytes,media_type,last_seen_run) "
         "VALUES(1,'q.jpg',zeroblob(32),1,1,1)")
    << true;
  QTest::newRow("publish delete") << QStringLiteral("DELETE FROM scan_publish_files") << true;
  QTest::newRow("publish update of an aggregate column")
    << QStringLiteral("UPDATE scan_publish_files SET hash=zeroblob(32)") << true;
  QTest::newRow("publish update of a non-aggregate column")
    << QStringLiteral("UPDATE scan_publish_files SET volume_serial=5") << false;

  // scan_runs: only finished runs and their partial flag reach the aggregate.
  QTest::newRow("run insert")
    << QStringLiteral("INSERT INTO scan_runs(started_ms,finished_ms,media_mode) VALUES(3,0,0)")
    << true;
  QTest::newRow("run finalize")
    << QStringLiteral("UPDATE scan_runs SET finished_ms=3 WHERE id=2") << true;
  QTest::newRow("run partial flag")
    << QStringLiteral("UPDATE scan_runs SET is_partial=1 WHERE id=1") << true;
  QTest::newRow("run finish rewritten unchanged")
    << QStringLiteral("UPDATE scan_runs SET finished_ms=finished_ms WHERE id=1") << false;
  QTest::newRow("run start time")
    << QStringLiteral("UPDATE scan_runs SET started_ms=9 WHERE id=1") << false;
  QTest::newRow("run delete unfinished")
    << QStringLiteral("DELETE FROM scan_runs WHERE id=2") << false;
  QTest::newRow("run delete finished")
    << QStringLiteral("DELETE FROM scan_runs WHERE id=1") << true;

  // scan_discovery_sessions: only open coverage (coverage_state=0) reaches the aggregate.
  QTest::newRow("session insert")
    << QStringLiteral(
         "INSERT INTO scan_discovery_sessions("
         "configuration_digest,generation,state,coverage_state,media_mode,created_ms,updated_ms) "
         "VALUES(zeroblob(32),1,0,0,0,1,1)")
    << true;
  QTest::newRow("session coverage closed")
    << QStringLiteral("UPDATE scan_discovery_sessions SET state=5,coverage_state=1 WHERE id=1")
    << true;
  QTest::newRow("session coverage rewritten unchanged")
    << QStringLiteral("UPDATE scan_discovery_sessions SET coverage_state=0 WHERE id=1") << false;
  QTest::newRow("session other column")
    << QStringLiteral("UPDATE scan_discovery_sessions SET updated_ms=9 WHERE id=1") << false;
  QTest::newRow("session delete with open coverage")
    << QStringLiteral("DELETE FROM scan_discovery_sessions WHERE id=1") << true;
  QTest::newRow("session delete with closed coverage")
    << QStringLiteral("DELETE FROM scan_discovery_sessions WHERE id=2") << false;

  // cache_validation_findings: only unresolved findings reach the aggregate.
  QTest::newRow("finding insert")
    << QStringLiteral(
         "INSERT INTO cache_validation_findings("
         "path_key,path,scope_path_key,scope_locator,reason,first_seen_ms,last_seen_ms) "
         "VALUES(X'A3','C:/forms/f3.jpg',X'0A','C:/forms',1,1,1)")
    << true;
  QTest::newRow("finding upsert reopening a resolved finding")
    << upsertFindingSql.arg(QStringLiteral("X'A2'")) << true;
  QTest::newRow("finding upsert on an open finding")
    << upsertFindingSql.arg(QStringLiteral("X'A1'")) << false;
  QTest::newRow("finding resolved")
    << QStringLiteral("UPDATE cache_validation_findings SET resolved_ms=9 WHERE path_key=X'A1'")
    << true;
  QTest::newRow("finding resolution time changed")
    << QStringLiteral("UPDATE cache_validation_findings SET resolved_ms=10 WHERE path_key=X'A2'")
    << false;
  QTest::newRow("finding other column")
    << QStringLiteral(
         "UPDATE cache_validation_findings SET occurrence_count=occurrence_count+1 "
         "WHERE path_key=X'A1'")
    << false;
  QTest::newRow("finding delete open")
    << QStringLiteral("DELETE FROM cache_validation_findings WHERE path_key=X'A1'") << true;
  QTest::newRow("finding delete resolved")
    << QStringLiteral("DELETE FROM cache_validation_findings WHERE path_key=X'A2'") << false;

  // Sweeps have no trigger: their availability rows are part of the saved view key.
  QTest::newRow("sweep availability")
    << QStringLiteral("UPDATE cache_validation_sweeps SET availability=1") << false;
}

void DatabaseSchemaResetTests::resultsRevisionTriggersCoverStatementForms()
{
  QFETCH(QString, statement);
  QFETCH(bool, bumps);
  ScopedDatabase database(QStringLiteral(":memory:"));
  QVERIFY2(database.database.open(), qPrintable(database.database.lastError().text()));
  QString error;
  QVERIFY2(dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));
  const QStringList fixture{
    QStringLiteral(
      "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode,is_partial) "
      "VALUES(1,1,2,0,0),(2,1,0,0,0)"),
    QStringLiteral(
      "INSERT INTO file_directories(dir_id,dir_path,dir_key) "
      "VALUES(1,'c:/forms/',X'574C0101')"),
    QStringLiteral(
      "INSERT INTO files(file_id,dir_id,leaf_name,hash,size_bytes,media_type,last_seen_run) "
      "VALUES(1,1,'a.jpg',zeroblob(32),1,1,1),"
      "(2,1,'b.jpg',zeroblob(32),1,1,1)"),
    QStringLiteral(
      "INSERT INTO scan_publish_files("
      "file_id,dir_id,leaf_name,hash,size_bytes,media_type,last_seen_run) "
      "VALUES(10,1,'p.jpg',zeroblob(32),1,1,1)"),
    QStringLiteral(
      "INSERT INTO scan_discovery_sessions("
      "id,configuration_digest,generation,state,coverage_state,media_mode,created_ms,updated_ms) "
      "VALUES(1,zeroblob(32),1,0,0,0,1,1),(2,zeroblob(32),1,5,1,0,1,1)"),
    QStringLiteral(
      "INSERT INTO cache_validation_findings("
      "path_key,path,scope_path_key,scope_locator,reason,first_seen_ms,last_seen_ms,resolved_ms) "
      "VALUES(X'A1','C:/forms/f1.jpg',X'0A','C:/forms',1,1,1,NULL),"
      "(X'A2','C:/forms/f2.jpg',X'0A','C:/forms',1,1,1,5)"),
    QStringLiteral(
      "INSERT INTO cache_validation_sweeps(scope_path_key,scope_locator) "
      "VALUES(X'0A','C:/forms')")};
  for (const QString& setup : fixture)
  {
    QVERIFY2(executeSchemaQuery(database.database, setup, &error), qPrintable(error));
  }
  // Captured after the fixture, whose own writes replace the token.
  const auto before = dedup::readResultsRevisionState(database.database);
  QVERIFY(before.has_value());
  {
    QSqlQuery query(database.database);
    QVERIFY2(query.exec(statement), qPrintable(query.lastError().text()));
    // A statement that touches no row fires nothing and would pass a no-bump row vacuously.
    QVERIFY(query.numRowsAffected() > 0);
  }
  const auto after = dedup::readResultsRevisionState(database.database);
  QVERIFY(after.has_value());
  QCOMPARE(after->lineage, before->lineage);
  QCOMPARE(after->revision != before->revision, bumps);
}

void DatabaseSchemaResetTests::groupsSummaryMatchesDirectAggregate_data()
{
  // seed > 0: random rows; 0: an empty files table.
  QTest::addColumn<int>("seed");
  QTest::addColumn<bool>("swapped");
  QTest::addColumn<bool>("immutable");
  QTest::newRow("seed 1") << 1 << false << false;
  QTest::newRow("seed 2") << 2 << false << false;
  QTest::newRow("seed 3") << 3 << false << false;
  QTest::newRow("empty table") << 0 << false << false;
  QTest::newRow("swapped publication orientation") << 4 << true << false;
  QTest::newRow("immutable source without results token") << 5 << false << true;
}

void DatabaseSchemaResetTests::groupsSummaryMatchesDirectAggregate()
{
  QFETCH(int, seed);
  QFETCH(bool, swapped);
  QFETCH(bool, immutable);
  SummaryBuildFixture fixture;
  QString error;
  QVERIFY2(openSummaryBuildFixture(fixture, swapped, &error), qPrintable(error));
  QSqlDatabase& writer = fixture.writer->database;
  if (seed > 0)
    QVERIFY2(seedRandomSummaryFixture(writer, static_cast<quint32>(seed), &error), qPrintable(error));
  if (immutable)
  {
    QVERIFY2(dropResultsRevisionObjects(writer, &error), qPrintable(error));
    // immutable=1 ignores the WAL: every row must already be in the main file.
    QVERIFY2(executeSchemaQuery(writer, QStringLiteral("PRAGMA wal_checkpoint(TRUNCATE)"), &error),
             qPrintable(error));
  }
  QVERIFY2(openSummaryBuildSource(fixture, immutable, &error), qPrintable(error));
  QSqlDatabase& source = fixture.source->database;
  qint64 directTotal = -1;
  const QVector<dedup::DuplicateGroup> direct = DatabaseManager::loadDuplicateGroupsFromDatabase(
    source, dedup::MediaMode::Both, summaryTestScopes(), summaryTestExclusions(), -1, &error, nullptr, 0, 0,
    &directTotal, true);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(direct.size(), directTotal);
  if (seed > 0)
    QVERIFY(directTotal > 100);

  const QString summaryPath = QDir(fixture.summaryFolder).filePath(QStringLiteral("summary.sqlite"));
  QVERIFY2(buildSummaryForTest(source, summaryPath, &error), qPrintable(error));
  // Only the summary remains: no journal.
  QCOMPARE(QDir(fixture.summaryFolder).entryList(QDir::Files), QStringList{QStringLiteral("summary.sqlite")});
  const QStringList contents = summaryContents(summaryPath);
  const QString meta = QStringLiteral("meta 'summary-test-key'|%1|''|NULL").arg(directTotal);
  QVERIFY2(contents.contains(meta), qPrintable(contents.join(QLatin1Char('\n'))));
  ScopedDatabase summary(summaryPath);
  QVERIFY2(summary.database.open(), qPrintable(summary.database.lastError().text()));
  const QVector<dedup::DuplicateGroup> built =
    DatabaseManager::loadDuplicateGroupsSummaryFromDatabase(summary.database, -1, 0, 0, &error, nullptr);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  // Both loaders order by sort 0, which ends in the full signature.
  QCOMPARE(built.size(), direct.size());
  for (qsizetype row = 0; row < direct.size(); ++row)
  {
    // The key encodes hash, size, media type, width and height.
    QCOMPARE(built.at(row).key, direct.at(row).key);
    QCOMPARE(built.at(row).occurrences, direct.at(row).occurrences);
    QCOMPARE(built.at(row).totalBytes, direct.at(row).totalBytes);
    QCOMPARE(built.at(row).oldestMs, direct.at(row).oldestMs);
    QCOMPARE(built.at(row).newestMs, direct.at(row).newestMs);
    QCOMPARE(built.at(row).samplePath, direct.at(row).samplePath);
    QCOMPARE(built.at(row).containsPartialResult, direct.at(row).containsPartialResult);
  }
}

void DatabaseSchemaResetTests::groupsSummaryKeySharesRowSnapshot()
{
  SummaryBuildFixture fixture;
  QString error;
  QVERIFY2(openSummaryBuildFixture(fixture, false, &error), qPrintable(error));
  QSqlDatabase& writer = fixture.writer->database;
  QVERIFY2(seedRandomSummaryFixture(writer, 7, &error), qPrintable(error));
  QVERIFY2(openSummaryBuildSource(fixture, false, &error), qPrintable(error));
  QSqlDatabase& source = fixture.source->database;
  const auto directTotal = [&]() {
    qint64 total = -1;
    static_cast<void>(DatabaseManager::loadDuplicateGroupsFromDatabase(
      source, dedup::MediaMode::Both, summaryTestScopes(), summaryTestExclusions(), 0, &error, nullptr, 0, 0,
      &total, true));
    return total;
  };
  const qint64 before = directTotal();
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QVERIFY(before > 100);
  // The build calls the key right after a deferred BEGIN: its first read pins the snapshot,
  // then a commit hides C:/s0/a, which wholly holds special groups 1, 2, 7 and 8.
  QString hookError;
  int keyCalls = 0;
  int hiddenAtKey = -1;
  const auto cacheKey = [&]() {
    ++keyCalls;
    hiddenAtKey =
      scalarInt(source, QStringLiteral("SELECT COUNT(*) FROM cache_validation_sweeps WHERE availability=2"));
    static_cast<void>(executeSchemaQuery(
      writer,
      QStringLiteral("INSERT INTO cache_validation_sweeps(scope_path_key,scope_locator,availability) "
                     "VALUES(X'%1','C:/s0/a',2)")
        .arg(QString::fromLatin1(summaryTestPathKey(QStringLiteral("C:/s0/a")).toHex())),
      &hookError));
    return QStringLiteral("snapshot-key");
  };
  const QString summaryPath = QDir(fixture.summaryFolder).filePath(QStringLiteral("summary.sqlite"));
  QVERIFY2(buildSummaryForTest(source, summaryPath, &error, cacheKey), qPrintable(error));
  QVERIFY2(hookError.isEmpty(), qPrintable(hookError));
  // One key, read in the snapshot the rows share: only the seed's C:/s1 sweep.
  QCOMPARE(keyCalls, 1);
  QCOMPARE(hiddenAtKey, 1);
  const QStringList contents = summaryContents(summaryPath);
  const QString meta = QStringLiteral("meta 'snapshot-key'|%1|''|NULL").arg(before);
  QVERIFY2(contents.contains(meta), qPrintable(contents.join(QLatin1Char('\n'))));
  // Control: a new read sees the committed sweep.
  QVERIFY(directTotal() < before);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(QDir(fixture.summaryFolder).entryList(QDir::Files), QStringList{QStringLiteral("summary.sqlite")});
}

void DatabaseSchemaResetTests::groupsSummaryCancelLeavesNoSummary()
{
  SummaryBuildFixture fixture;
  QString error;
  QVERIFY2(openSummaryBuildFixture(fixture, false, &error), qPrintable(error));
  QVERIFY2(seedRandomSummaryFixture(fixture.writer->database, 11, &error), qPrintable(error));
  QVERIFY2(openSummaryBuildSource(fixture, false, &error), qPrintable(error));
  std::atomic_bool cancel{false};
  // Cancelled inside the open transaction, before any summary row is written.
  const auto cacheKey = [&]() {
    cancel = true;
    return QStringLiteral("cancel-key");
  };
  const QString summaryPath = QDir(fixture.summaryFolder).filePath(QStringLiteral("summary.sqlite"));
  QVERIFY(!buildSummaryForTest(fixture.source->database, summaryPath, &error, cacheKey, &cancel));
  QVERIFY(cancel.load());
  // Only the empty reservation remains: no journal.
  QCOMPARE(QDir(fixture.summaryFolder).entryList(QDir::Files), QStringList{QStringLiteral("summary.sqlite")});
  ScopedDatabase summary(summaryPath);
  QVERIFY2(summary.database.open(), qPrintable(summary.database.lastError().text()));
  QCOMPARE(scalarInt(summary.database, QStringLiteral("SELECT COUNT(*) FROM sqlite_schema WHERE name='groups'")),
           0);
  // The cleanup guard restored query_only and left no transaction, attachment or TEMP table behind.
  QCOMPARE(scalarInt(fixture.source->database, QStringLiteral("PRAGMA query_only")), 1);
  QVERIFY2(buildSummaryForTest(fixture.source->database,
                               QDir(fixture.summaryFolder).filePath(QStringLiteral("retry.sqlite")), &error),
           qPrintable(error));
}

void DatabaseSchemaResetTests::retiredIndexesAreDroppedInBothOrientations()
{
  const auto runOrientation = [&](const bool swapped) {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath(
      swapped ? QStringLiteral("retired-swapped.sqlite") : QStringLiteral("retired-normal.sqlite"));
    ScopedDatabase fixture(path);
    QVERIFY2(fixture.database.open(), qPrintable(fixture.database.lastError().text()));
    QString error;
    QVERIFY2(dedup::initializeEmptyDatabaseSchema(fixture.database, &error), qPrintable(error));

    if (swapped)
    {
      QVector<std::pair<QString, QString>> filesIndexes;
      QVector<std::pair<QString, QString>> stagingIndexes;
      QSqlQuery existing(fixture.database);
      QVERIFY2(
        existing.exec(QStringLiteral(
          "SELECT tbl_name,name,sql FROM sqlite_schema "
          "WHERE type='index' AND tbl_name IN ('files','scan_publish_files') AND sql IS NOT NULL")),
        qPrintable(existing.lastError().text()));
      while (existing.next())
      {
        const QString tbl = existing.value(0).toString();
        const QString idxName = existing.value(1).toString();
        const QString idxSql = existing.value(2).toString();
        if (tbl == QStringLiteral("files"))
          filesIndexes.push_back({idxName, idxSql});
        else
          stagingIndexes.push_back({idxName, idxSql});
      }
      existing.finish();
      QCOMPARE(filesIndexes.size(), 7);
      QCOMPARE(stagingIndexes.size(), 7);
      for (const auto& entry : filesIndexes)
        QVERIFY2(executeSchemaQuery(
          fixture.database, QStringLiteral("DROP INDEX IF EXISTS %1").arg(entry.first), &error),
          qPrintable(error));
      for (const auto& entry : stagingIndexes)
        QVERIFY2(executeSchemaQuery(
          fixture.database, QStringLiteral("DROP INDEX IF EXISTS %1").arg(entry.first), &error),
          qPrintable(error));
      for (const auto& entry : stagingIndexes)
      {
        QString sql = entry.second;
        sql.replace(QStringLiteral("ON scan_publish_files"), QStringLiteral("ON files"));
        QVERIFY2(executeSchemaQuery(fixture.database, sql, &error), qPrintable(error));
      }
      for (const auto& entry : filesIndexes)
      {
        QString sql = entry.second;
        sql.replace(QStringLiteral("ON files"), QStringLiteral("ON scan_publish_files"));
        QVERIFY2(executeSchemaQuery(fixture.database, sql, &error), qPrintable(error));
      }
    }

    const QString activeTbl = QStringLiteral("files");
    const QString inactiveTbl = QStringLiteral("scan_publish_files");
    const QStringList retiredDdls{
      QStringLiteral("CREATE INDEX IF NOT EXISTS idx_files_cleanup_cursor ON %1(dir_id,leaf_name)")
        .arg(swapped ? inactiveTbl : activeTbl),
      QStringLiteral("CREATE INDEX IF NOT EXISTS idx_scan_publish_cleanup_cursor ON %1(dir_id,leaf_name)")
        .arg(swapped ? activeTbl : inactiveTbl),
      QStringLiteral("CREATE INDEX IF NOT EXISTS idx_files_group ON %1(hash,size_bytes,media_type,width,height)")
        .arg(swapped ? inactiveTbl : activeTbl),
      QStringLiteral("CREATE INDEX IF NOT EXISTS idx_scan_publish_group ON %1(hash,size_bytes,media_type,width,height)")
        .arg(swapped ? activeTbl : inactiveTbl),
      QStringLiteral("CREATE INDEX IF NOT EXISTS idx_files_duplicate_group_load ON %1(media_type,hash,size_bytes,width,height,last_seen_run)")
        .arg(swapped ? inactiveTbl : activeTbl),
      QStringLiteral("CREATE INDEX IF NOT EXISTS idx_scan_publish_duplicate_group_load ON %1(media_type,hash,size_bytes,width,height,last_seen_run)")
        .arg(swapped ? activeTbl : inactiveTbl),
      QStringLiteral("CREATE INDEX IF NOT EXISTS idx_files_duplicate_file_path_load ON %1(hash,size_bytes,media_type,width,height,leaf_name)")
        .arg(swapped ? inactiveTbl : activeTbl),
      QStringLiteral("CREATE INDEX IF NOT EXISTS idx_scan_publish_duplicate_file_path_load ON %1(hash,size_bytes,media_type,width,height,leaf_name)")
        .arg(swapped ? activeTbl : inactiveTbl),
      QStringLiteral("CREATE INDEX IF NOT EXISTS idx_scan_discovery_dirs_volume_pending_files ON scan_discovery_dirs(session_id,volume_key,id) WHERE state IN (0,2) AND pending_file_jobs > 0"),
    };
    for (const QString& ddl : retiredDdls)
    {
      QVERIFY2(executeSchemaQuery(fixture.database, ddl, &error), qPrintable(error));
    }

    QVERIFY2(executeSchemaQuery(
      fixture.database,
      QStringLiteral("INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode,is_partial) VALUES(1,1,2,0,0)"),
      &error), qPrintable(error));
    const QByteArray digest(32, '\x42');
    for (const QString& filePath : {QStringLiteral("C:/photos/a.jpg"), QStringLiteral("C:/photos/b.jpg")})
    {
      qint64 dirId = 0;
      QString leafName;
      QVERIFY2(
        dedup::ensureFileDirectoryForPath(
          fixture.database, filePath, &dirId, &leafName, &error),
        qPrintable(error));
      QSqlQuery ins(fixture.database);
      QVERIFY(ins.prepare(QStringLiteral(
        "INSERT INTO files(dir_id,leaf_name,hash,size_bytes,media_type,width,height,"
        "created_ms,modified_ms,accessed_ms,last_seen_run,discovery_session_id) "
        "VALUES(?,?,?,?,?,?,?,?,?,?,?,?)")));
      ins.bindValue(0, dirId);
      ins.bindValue(1, leafName);
      ins.bindValue(2, digest);
      ins.bindValue(3, 123);
      ins.bindValue(4, 1);
      ins.bindValue(5, 10);
      ins.bindValue(6, 10);
      ins.bindValue(7, 1);
      ins.bindValue(8, 1);
      ins.bindValue(9, 1);
      ins.bindValue(10, 1);
      ins.bindValue(11, 0);
      QVERIFY2(ins.exec(), qPrintable(ins.lastError().text()));
    }

    dedup::SchemaMaintenanceStatus maintenance;
    QVERIFY2(dedup::ensureDatabaseSchema(fixture.database, &error, &maintenance),
             qPrintable(error));
    QVERIFY(!maintenance.cleanResetRequired);

    for (const QString& retiredName :
         {QStringLiteral("idx_files_cleanup_cursor"),
          QStringLiteral("idx_scan_publish_cleanup_cursor"),
          QStringLiteral("idx_files_group"),
          QStringLiteral("idx_scan_publish_group"),
          QStringLiteral("idx_files_duplicate_group_load"),
          QStringLiteral("idx_scan_publish_duplicate_group_load"),
          QStringLiteral("idx_files_duplicate_file_path_load"),
          QStringLiteral("idx_scan_publish_duplicate_file_path_load"),
          QStringLiteral("idx_scan_discovery_dirs_volume_pending_files")})
    {
      QCOMPARE(scalarInt(fixture.database, QStringLiteral(
        "SELECT COUNT(*) FROM sqlite_schema WHERE type='index' AND name='%1'").arg(retiredName)), 0);
    }

    const QString scope = QStringLiteral("C:/photos");
    DatabaseManager::CacheValidationCountRequest countReq;
    countReq.lane = DatabaseManager::CacheValidationOrderingLane::Untracked;
    countReq.untrackedOnly = true;
    const auto counted = DatabaseManager::countCacheValidationEligibleRowsFromDatabase(
      fixture.database, countReq);
    QVERIFY2(counted.complete, qPrintable(counted.errorMessage));
    QCOMPARE(counted.count, qint64{2});

    const auto groups = DatabaseManager::loadDuplicateGroupsFromDatabase(
      fixture.database, dedup::MediaMode::Both, {scope}, {}, 1, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(groups.size(), 1);
    const auto members = DatabaseManager::loadFilesForGroupFromDatabase(
      fixture.database, groups.at(0), {scope}, {}, -1, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(members.size(), 2);
  };

  runOrientation(false);
  runOrientation(true);
}

void DatabaseSchemaResetTests::pathUtilsSplitComposeAndRangeHelpers()
{
  const auto driveRoot = dedup::splitCanonicalFilePath(QStringLiteral("C:\\a.jpg"));
  QVERIFY(driveRoot.has_value());
  QCOMPARE(driveRoot->dirPath, QStringLiteral("C:/"));
  QCOMPARE(driveRoot->leafName, QStringLiteral("a.jpg"));
  QCOMPARE(
    dedup::composeBinaryPathKey(driveRoot->dirKey, driveRoot->leafName),
    dedup::binaryPathKeyForDatabase(QStringLiteral("C:/a.jpg")).value());

  const auto driveNested = dedup::splitCanonicalFilePath(QStringLiteral("D:/Photos/Zażółć/GĘŚLĄ.jpg"));
  QVERIFY(driveNested.has_value());
  QCOMPARE(driveNested->dirPath, QStringLiteral("D:/Photos/Zażółć/"));
  QCOMPARE(driveNested->leafName, QStringLiteral("GĘŚLĄ.jpg"));
  const QByteArray nestedKey =
    dedup::composeBinaryPathKey(driveNested->dirKey, driveNested->leafName);
  QCOMPARE(nestedKey, dedup::binaryPathKeyForDatabase(QStringLiteral("D:\\Photos\\Zażółć\\GĘŚLĄ.jpg")).value());
  QVERIFY(nestedKey != dedup::binaryPathKeyForDatabase(QStringLiteral("D:\\PHOTOS\\ZAŻÓŁĆ\\GĘŚLĄ.jpg")).value());
  const auto nestedRoundTrip = dedup::splitBinaryPathKey(nestedKey);
  QVERIFY(nestedRoundTrip.has_value());
  QCOMPARE(nestedRoundTrip->dirKey, driveNested->dirKey);
  QCOMPARE(nestedRoundTrip->leafName, driveNested->leafName);

  const char32_t smile[] = {0x1F600};
  const QString emojiLeaf = QString::fromUcs4(smile, 1) + QStringLiteral(".jpg");
  const auto emojiSplit = dedup::splitCanonicalFilePath(QStringView(QStringLiteral("c:/dir/") + emojiLeaf));
  QVERIFY(emojiSplit.has_value());
  QCOMPARE(emojiSplit->leafName, emojiLeaf);
  const QByteArray emojiKey = dedup::composeBinaryPathKey(emojiSplit->dirKey, emojiSplit->leafName);
  const auto emojiRoundTrip = dedup::splitBinaryPathKey(emojiKey);
  QVERIFY(emojiRoundTrip.has_value());
  QCOMPARE(emojiRoundTrip->dirKey, emojiSplit->dirKey);
  QCOMPARE(emojiRoundTrip->leafName, emojiLeaf);

  const auto uncNested = dedup::splitCanonicalFilePath(QStringLiteral("\\\\SERVER\\Share\\sub\\Image.PNG"));
  QVERIFY(uncNested.has_value());
  QCOMPARE(uncNested->dirPath, QStringLiteral("//SERVER/Share/sub/"));
  QCOMPARE(uncNested->leafName, QStringLiteral("Image.PNG"));
  const QByteArray uncKey = dedup::composeBinaryPathKey(uncNested->dirKey, uncNested->leafName);
  QCOMPARE(uncKey, dedup::binaryPathKeyForDatabase(QStringLiteral("//SERVER/Share/sub/Image.PNG")).value());
  const auto uncRoundTrip = dedup::splitBinaryPathKey(uncKey);
  QVERIFY(uncRoundTrip.has_value());
  QCOMPARE(uncRoundTrip->dirKey, uncNested->dirKey);
  QCOMPARE(uncRoundTrip->leafName, uncNested->leafName);

  const auto uncRoot = dedup::splitCanonicalFilePath(QStringLiteral("//server/share/top.jpg"));
  QVERIFY(uncRoot.has_value());
  QCOMPARE(uncRoot->dirPath, QStringLiteral("//server/share/"));
  QCOMPARE(uncRoot->leafName, QStringLiteral("top.jpg"));

  QVERIFY(!dedup::splitCanonicalFilePath(QString()).has_value());
  QVERIFY(!dedup::splitCanonicalFilePath(QStringLiteral("c:/")).has_value());
  QVERIFY(!dedup::splitCanonicalFilePath(QStringLiteral("c:/dir/")).has_value());
  QVERIFY(!dedup::splitCanonicalFilePath(QStringLiteral("relative/a.jpg")).has_value());
  QVERIFY(!dedup::splitCanonicalFilePath(QStringLiteral("//server/share")).has_value());
  QVERIFY(!dedup::splitCanonicalFilePath(QStringLiteral("//server/share/")).has_value());

  QVERIFY(!dedup::splitBinaryPathKey(QByteArray{}).has_value());
  QVERIFY(!dedup::splitBinaryPathKey(QByteArrayLiteral("WL")).has_value());
  QVERIFY(!dedup::splitBinaryPathKey(QByteArray("XX\x01\x01c\0:\0/\0a", 12)).has_value());
  QVERIFY(!dedup::splitBinaryPathKey(QByteArray("WL\x01\x03c\0:\0/\0a", 12)).has_value());
  QVERIFY(!dedup::splitBinaryPathKey(QByteArray("WL\x01\x01c\0:\0/", 11)).has_value());
  QVERIFY(!dedup::splitBinaryPathKey(QByteArray("WL\x01\x01c\0:\0/\0", 10)).has_value());
  QVERIFY(!dedup::splitBinaryPathKey(QByteArray("WL\x01\x01\0", 5)).has_value());

  const auto rootRange = dedup::directoryKeyRangeForScopePath(QStringLiteral("C:/"));
  QVERIFY(rootRange.has_value());
  QVERIFY(driveRoot->dirKey >= rootRange->prefix && driveRoot->dirKey < rootRange->upper);
  const auto scopeRange = dedup::directoryKeyRangeForScopePath(QStringLiteral("C:\\photos"));
  QVERIFY(scopeRange.has_value());
  QCOMPARE(
    *dedup::binaryPathKeyForDatabase(QStringLiteral("c:/photos/")).value().data() == scopeRange->prefix.data()[0],
    true);
  const auto childFile = dedup::splitCanonicalFilePath(QStringLiteral("C:/photos/sub/pic.jpg"));
  const auto siblingFile = dedup::splitCanonicalFilePath(QStringLiteral("C:/photos-other/pic.jpg"));
  QVERIFY(childFile.has_value() && siblingFile.has_value());
  QVERIFY(childFile->dirKey >= scopeRange->prefix && childFile->dirKey < scopeRange->upper);
  QVERIFY(siblingFile->dirKey < scopeRange->prefix || siblingFile->dirKey >= scopeRange->upper);
  const auto uncScopeRange = dedup::directoryKeyRangeForScopePath(QStringLiteral("//SERVER/Share/sub"));
  QVERIFY(uncScopeRange.has_value());
  QVERIFY(uncNested->dirKey >= uncScopeRange->prefix && uncNested->dirKey < uncScopeRange->upper);
  QVERIFY(!dedup::directoryKeyRangeForScopeKey(QByteArrayLiteral("WL")).has_value());
  QVERIFY(!dedup::directoryKeyRangeForScopePath(QStringLiteral("relative")).has_value());
}

void DatabaseSchemaResetTests::initializeEmptyDatabaseSchemaCreatesIntrinsicProtectedPruneState()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  ScopedDatabase database(directory.filePath(QStringLiteral("intrinsic-state-schema.sqlite")));
  QVERIFY(database.database.open());
  QString error;
  QVERIFY2(dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));

  QCOMPARE(
    scalarInt(
      database.database,
      QStringLiteral(
        "SELECT COUNT(*) FROM sqlite_schema WHERE type='table' "
        "AND name='intrinsic_protected_prune_state'")),
    1);

  // An initialized database must execute zero DDL during idle intrinsic pruning.
  const qint64 schemaVersionBefore =
    scalarInt(database.database, QStringLiteral("PRAGMA schema_version"));
  const auto firstPrune = DatabaseManager::pruneIntrinsicProtectedRowsFromDatabase(
    database.database, 64, &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QVERIFY2(firstPrune.errorMessage.isEmpty(), qPrintable(firstPrune.errorMessage));
  QVERIFY(!firstPrune.moreRemaining);
  QCOMPARE(
    scalarInt(database.database, QStringLiteral("PRAGMA schema_version")), schemaVersionBefore);

  // Legacy databases from before intrinsic_protected_prune_state must still self-heal when pruned.
  QVERIFY2(
    executeSchemaQuery(
      database.database, QStringLiteral("DROP TABLE intrinsic_protected_prune_state"), &error),
    qPrintable(error));
  QCOMPARE(
    scalarInt(
      database.database,
      QStringLiteral(
        "SELECT COUNT(*) FROM sqlite_schema WHERE type='table' "
        "AND name='intrinsic_protected_prune_state'")),
    0);
  const auto legacyPrune = DatabaseManager::pruneIntrinsicProtectedRowsFromDatabase(
    database.database, 64, &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QVERIFY2(legacyPrune.errorMessage.isEmpty(), qPrintable(legacyPrune.errorMessage));
  QVERIFY(!legacyPrune.moreRemaining);
  QCOMPARE(
    scalarInt(
      database.database,
      QStringLiteral(
        "SELECT COUNT(*) FROM sqlite_schema WHERE type='table' "
        "AND name='intrinsic_protected_prune_state'")),
    1);
}

void DatabaseSchemaResetTests::loadCacheValidationScopeSummariesReadsFindingDetailFallback()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  ScopedDatabase database(directory.filePath(QStringLiteral("summary-finding-fallback.sqlite")));
  QVERIFY(database.database.open());
  QString error;
  QVERIFY2(dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));

  const QString scope = QStringLiteral("C:/summary-fallback");
  const auto scopeKey = dedup::binaryPathKeyForDatabase(QStringView(scope));
  const QString filePath = scope + QStringLiteral("/locked.jpg");
  const auto fileKey = dedup::binaryPathKeyForDatabase(QStringView(filePath));
  QVERIFY(scopeKey.has_value() && fileKey.has_value());

  QSqlQuery insertSweep(database.database);
  QVERIFY(insertSweep.prepare(QStringLiteral(
    "INSERT INTO cache_validation_sweeps("
    "scope_path_key,scope_locator,root_volume_serial,root_file_id,state,availability,last_error) "
    "VALUES(?,?,7,?,2,1,'')")));
  insertSweep.bindValue(0, *scopeKey);
  insertSweep.bindValue(1, scope);
  insertSweep.bindValue(2, QByteArray(16, '\x01'));
  QVERIFY2(insertSweep.exec(), qPrintable(insertSweep.lastError().text()));

  QSqlQuery insertFinding(database.database);
  QVERIFY(insertFinding.prepare(QStringLiteral(
    "INSERT INTO cache_validation_findings("
    "path_key,path,scope_path_key,scope_locator,reason,detail,first_seen_ms,last_seen_ms,"
    "occurrence_count,resolved_ms) VALUES(?,?,?,?,1,'Access denied to file',10,20,1,NULL)")));
  insertFinding.bindValue(0, *fileKey);
  insertFinding.bindValue(1, filePath);
  insertFinding.bindValue(2, *scopeKey);
  insertFinding.bindValue(3, scope);
  QVERIFY2(insertFinding.exec(), qPrintable(insertFinding.lastError().text()));

  const auto fallbackSummary =
    DatabaseManager::loadCacheValidationScopeSummariesFromDatabase(database.database, nullptr);
  QVERIFY2(fallbackSummary.errorMessage.isEmpty(), qPrintable(fallbackSummary.errorMessage));
  QVERIFY(fallbackSummary.schemaAvailable);
  QCOMPARE(fallbackSummary.scopes.size(), 1);
  QCOMPARE(fallbackSummary.scopes.constFirst().activeFindingCount, qint64{1});
  QCOMPARE(
    fallbackSummary.scopes.constFirst().lastError, QStringLiteral("Access denied to file"));

  // Explicit sweep.last_error still takes precedence over active finding detail.
  QSqlQuery setError(database.database);
  QVERIFY(setError.prepare(QStringLiteral(
    "UPDATE cache_validation_sweeps SET last_error='Root changed' WHERE scope_path_key=?")));
  setError.bindValue(0, *scopeKey);
  QVERIFY2(setError.exec(), qPrintable(setError.lastError().text()));

  const auto explicitSummary =
    DatabaseManager::loadCacheValidationScopeSummariesFromDatabase(database.database, nullptr);
  QVERIFY2(explicitSummary.errorMessage.isEmpty(), qPrintable(explicitSummary.errorMessage));
  QCOMPARE(explicitSummary.scopes.size(), 1);
  QCOMPARE(explicitSummary.scopes.constFirst().lastError, QStringLiteral("Root changed"));
  QCOMPARE(explicitSummary.scopes.constFirst().activeFindingCount, qint64{1});
}

void DatabaseSchemaResetTests::
  applyCacheValidationPreservesCompleteStateOnTransientOfflineAndAdvancesLastStartedOnNewPass()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  ScopedDatabase database(directory.filePath(QStringLiteral("sweep-state-transitions.sqlite")));
  QVERIFY(database.database.open());
  QString error;
  QVERIFY2(dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));

  const QString scope = QStringLiteral("C:/sweep-transitions");
  const QString cursorPath = scope + QStringLiteral("/photo-1.jpg");
  const auto scopeKey = dedup::binaryPathKeyForDatabase(QStringView(scope));
  const auto cursorKey = dedup::binaryPathKeyForDatabase(QStringView(cursorPath));
  QVERIFY(scopeKey.has_value() && cursorKey.has_value());

  struct SweepSnapshot
  {
    int state = -1;
    int availability = -1;
    qint64 lastStartedMs = -1;
    qint64 lastCompletedMs = -1;
    QByteArray cursorPathKey;
    qint64 cursorRowId = -1;
    QString lastError;
  };
  const auto readSweep = [&]() {
    SweepSnapshot snapshot;
    QSqlQuery query(database.database);
    if (query.prepare(QStringLiteral(
          "SELECT state,availability,last_started_ms,last_completed_ms,cursor_path_key,"
          "cursor_rowid,last_error FROM cache_validation_sweeps WHERE scope_path_key=?")))
    {
      query.bindValue(0, *scopeKey);
      if (query.exec() && query.next())
      {
        snapshot.state = query.value(0).toInt();
        snapshot.availability = query.value(1).toInt();
        snapshot.lastStartedMs = query.value(2).toLongLong();
        snapshot.lastCompletedMs = query.value(3).toLongLong();
        snapshot.cursorPathKey = query.value(4).toByteArray();
        snapshot.cursorRowId = query.value(5).toLongLong();
        snapshot.lastError = query.value(6).toString();
      }
    }
    return snapshot;
  };

  // 1. Complete initial pass.
  DatabaseManager::CacheCleanupResult initialComplete;
  initialComplete.preserveUncertainRows = true;
  initialComplete.moreRemaining = false;
  initialComplete.sweepSeeds.push_back(
    {*scopeKey, scope, 7, QByteArray(16, '\x01'), true, {}});
  initialComplete.sweepProgress.push_back(
    {*scopeKey, scope, *cursorKey, 1, 1, 0, 0, 0, true, false, {}});
  QVERIFY2(
    DatabaseManager::applyCacheValidationResultToDatabase(
      database.database, initialComplete, &error),
    qPrintable(error));
  auto snap = readSweep();
  QCOMPARE(snap.state, static_cast<int>(DatabaseManager::CacheValidationSweepState::Complete));
  QCOMPARE(snap.availability, 1);
  QVERIFY(snap.lastStartedMs > 0);
  QVERIFY(snap.lastCompletedMs > 0);
  QVERIFY(snap.cursorPathKey.isEmpty());

  // Pin deterministic past timestamps to avoid wall-clock sleeps.
  QVERIFY2(
    executeSchemaQuery(
      database.database,
      QStringLiteral("UPDATE cache_validation_sweeps SET last_started_ms=1000,last_completed_ms=2000"),
      &error),
    qPrintable(error));

  // 2. A transient offline probe under preserveUncertainRows keeps the Complete state and the
  //   earlier availability/timestamps.
  DatabaseManager::CacheCleanupResult transientOffline;
  transientOffline.preserveUncertainRows = true;
  transientOffline.sweepSeeds.push_back(
    {*scopeKey, scope, 0, {}, false, QStringLiteral("Drive temporarily offline")});
  QVERIFY2(
    DatabaseManager::applyCacheValidationResultToDatabase(
      database.database, transientOffline, &error),
    qPrintable(error));
  snap = readSweep();
  QCOMPARE(snap.state, static_cast<int>(DatabaseManager::CacheValidationSweepState::Complete));
  QCOMPARE(snap.availability, 1);
  QCOMPARE(snap.lastStartedMs, qint64{1000});
  QCOMPARE(snap.lastCompletedMs, qint64{2000});
  QCOMPARE(snap.lastError, QStringLiteral("Drive temporarily offline"));

  // 3. Starting a new pass after Complete updates last_started_ms and sets Running.
  DatabaseManager::CacheCleanupResult pass2Start;
  pass2Start.preserveUncertainRows = true;
  pass2Start.moreRemaining = true;
  pass2Start.sweepSeeds.push_back(
    {*scopeKey, scope, 7, QByteArray(16, '\x01'), true, {}});
  pass2Start.sweepProgress.push_back(
    {*scopeKey, scope, *cursorKey, 1, 1, 0, 0, 0, false, true, {}});
  QVERIFY2(
    DatabaseManager::applyCacheValidationResultToDatabase(database.database, pass2Start, &error),
    qPrintable(error));
  snap = readSweep();
  QCOMPARE(snap.state, static_cast<int>(DatabaseManager::CacheValidationSweepState::Running));
  QVERIFY(snap.lastStartedMs > 1000);
  QCOMPARE(snap.lastCompletedMs, qint64{2000});
  QCOMPARE(snap.cursorPathKey, *cursorKey);
  QCOMPARE(snap.cursorRowId, qint64{1});

  // 4. Mid-pass slice while Running preserves last_started_ms.
  QVERIFY2(
    executeSchemaQuery(
      database.database, QStringLiteral("UPDATE cache_validation_sweeps SET last_started_ms=5000"),
      &error),
    qPrintable(error));
  QVERIFY2(
    DatabaseManager::applyCacheValidationResultToDatabase(database.database, pass2Start, &error),
    qPrintable(error));
  snap = readSweep();
  QCOMPARE(snap.state, static_cast<int>(DatabaseManager::CacheValidationSweepState::Running));
  QCOMPARE(snap.lastStartedMs, qint64{5000});

  // 5. Completing pass 2 clears the cursor and advances last_completed_ms but keeps
  //   last_started_ms.
  QVERIFY2(
    DatabaseManager::applyCacheValidationResultToDatabase(
      database.database, initialComplete, &error),
    qPrintable(error));
  snap = readSweep();
  QCOMPARE(snap.state, static_cast<int>(DatabaseManager::CacheValidationSweepState::Complete));
  QCOMPARE(snap.lastStartedMs, qint64{5000});
  QVERIFY(snap.lastCompletedMs > 2000);
  QVERIFY(snap.cursorPathKey.isEmpty());
  QCOMPARE(snap.cursorRowId, qint64{0});

  // 6. Non-preserve offline (manual verification) still transitions to Idle + unavailable.
  DatabaseManager::CacheCleanupResult manualOffline;
  manualOffline.preserveUncertainRows = false;
  manualOffline.sweepSeeds.push_back(
    {*scopeKey, scope, 0, {}, false, QStringLiteral("Scope unavailable")});
  QVERIFY2(
    DatabaseManager::applyCacheValidationResultToDatabase(
      database.database, manualOffline, &error),
    qPrintable(error));
  snap = readSweep();
  QCOMPARE(snap.state, static_cast<int>(DatabaseManager::CacheValidationSweepState::Idle));
  QCOMPARE(snap.availability, 2);
}

void DatabaseSchemaResetTests::applyCacheValidationSkipsConcurrentlyDeletedUnresolvedFindingRow()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  ScopedDatabase database(directory.filePath(QStringLiteral("concurrent_delete.sqlite")));
  QVERIFY2(database.database.open(), qPrintable(database.database.lastError().text()));

  QString error;
  QVERIFY2(dedup::initializeEmptyDatabaseSchema(database.database, &error), qPrintable(error));
  QSqlQuery runInsert(database.database);
  QVERIFY2(
    runInsert.exec(QStringLiteral(
      "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode,is_partial) "
      "VALUES(1,10,20,0,0)")),
    qPrintable(runInsert.lastError().text()));

  const QString firstPath = QStringLiteral("C:/concurrent/a.jpg");
  const QString secondPath = QStringLiteral("C:/concurrent/b.jpg");
  const QString deletedPath = QStringLiteral("C:/concurrent/deleted.jpg");
  const auto firstKey = dedup::binaryPathKeyForDatabase(QStringView(firstPath));
  const auto secondKey = dedup::binaryPathKeyForDatabase(QStringView(secondPath));
  const auto deletedKey = dedup::binaryPathKeyForDatabase(QStringView(deletedPath));
  QVERIFY(firstKey.has_value());
  QVERIFY(secondKey.has_value());
  QVERIFY(deletedKey.has_value());

  const auto insertFile = [&](const QString& path, const qint64 rowId) {
    qint64 dirId = 0;
    QString leafName;
    QString dirError;
    QVERIFY2(
      dedup::ensureFileDirectoryForPath(database.database, path, &dirId, &leafName, &dirError),
      qPrintable(dirError));
    QSqlQuery insert(database.database);
    QVERIFY(insert.prepare(QStringLiteral(
      "INSERT INTO files(file_id,dir_id,leaf_name,hash,size_bytes,media_type,width,height,"
      "volume_serial,physical_file_id,change_time_100ns,link_count,reparse_tag,last_seen_run) "
      "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,1)")));
    insert.bindValue(0, rowId);
    insert.bindValue(1, dirId);
    insert.bindValue(2, leafName);
    insert.bindValue(3, testSha256Digest(0xBB));
    insert.bindValue(4, 42);
    insert.bindValue(5, 1);
    insert.bindValue(6, -1);
    insert.bindValue(7, -1);
    insert.bindValue(8, 9);
    insert.bindValue(9, QByteArray(16, '\x02'));
    insert.bindValue(10, 22);
    insert.bindValue(11, 1);
    insert.bindValue(12, 0);
    QVERIFY2(insert.exec(), qPrintable(insert.lastError().text()));
  };
  insertFile(firstPath, 1);
  insertFile(secondPath, 2);
  insertFile(deletedPath, 3);

  // Simulate a concurrent scan removing row 3 before the validation batch commits.
  QSqlQuery removeRow(database.database);
  QVERIFY2(
    removeRow.exec(QStringLiteral("DELETE FROM files WHERE file_id = 3")),
    qPrintable(removeRow.lastError().text()));

  DatabaseManager::CacheCleanupResult applied;
  applied.validationRunId = 88;
  applied.verifiedPathKeys = {firstPath};
  applied.unresolvedFindings.push_back({
    *deletedKey,
    deletedPath,
    {},
    {},
    DatabaseManager::CacheCleanupResult::FindingReason::Unavailable,
    QStringLiteral("concurrently removed row")});
  applied.unresolvedFindings.push_back({
    *secondKey,
    secondPath,
    {},
    {},
    DatabaseManager::CacheCleanupResult::FindingReason::Unavailable,
    QStringLiteral("still present row")});

  QVERIFY2(
    DatabaseManager::applyCacheValidationResultToDatabase(
      database.database, applied, &error, nullptr),
    qPrintable(error));

  const auto firstState = loadCacheValidationFileState(
    database.database, *firstKey, &error);
  const auto secondState = loadCacheValidationFileState(
    database.database, *secondKey, &error);
  const auto deletedState = loadCacheValidationFileState(
    database.database, *deletedKey, &error);
  QVERIFY(firstState.has_value());
  QCOMPARE(firstState->lastManualRunId, qint64{88});
  QVERIFY(firstState->lastSuccessfulMs > 0);
  QVERIFY(secondState.has_value());
  QCOMPARE(secondState->lastManualRunId, qint64{88});
  QVERIFY(secondState->lastAttemptMs > 0);
  QCOMPARE(secondState->lastSuccessfulMs, qint64{0});
  QVERIFY(!deletedState.has_value());
}

QTEST_GUILESS_MAIN(DatabaseSchemaResetTests)

#include "DatabaseSchemaResetTests.moc"
