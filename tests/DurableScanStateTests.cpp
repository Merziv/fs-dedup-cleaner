#include "DatabaseSchema.h"
#include "CloudFileWorkerProtocol.h"
#include "DurableScanState.h"
#include "FileIdentity.h"
#include "FileIdentityQt.h"
#include "IntrinsicPathPolicy.h"
#include "PathUtils.h"

#include <QtCore/QCryptographicHash>
#include <QtCore/QCoreApplication>
#include <QtCore/QDataStream>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QHash>
#include <QtCore/QTemporaryDir>
#include <QtCore/QUuid>
#include <QtCore/QVariantList>
#include <QtSql/QSqlDatabase>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <QtSql/QSqlRecord>
#include <QtTest/QTest>
#include <algorithm>
#include <array>
#include <limits>
#include <tuple>
#include <utility>

namespace {

class TemporaryDatabase final
{
public:
  TemporaryDatabase()
    : m_connectionName(
        QStringLiteral("durable_scan_state_%1").arg(QUuid::createUuid().toString(QUuid::Id128)))
  {
    if (!m_directory.isValid())
    {
      m_error = QStringLiteral("Failed to create temporary directory.");
      return;
    }

    m_database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connectionName);
    m_database.setDatabaseName(QDir(m_directory.path()).filePath(QStringLiteral("scan.sqlite")));
    if (!m_database.open())
    {
      m_error = m_database.lastError().text();
      return;
    }

    QSqlQuery foreignKeys(m_database);
    if (!foreignKeys.exec(QStringLiteral("PRAGMA foreign_keys = ON")))
    {
      m_error = foreignKeys.lastError().text();
      return;
    }
    if (!dedup::ensureDatabaseSchema(m_database, &m_error))
    {
      return;
    }
  }

  ~TemporaryDatabase()
  {
    m_database.close();
    m_database = QSqlDatabase();
    QSqlDatabase::removeDatabase(m_connectionName);
  }

  [[nodiscard]] bool isValid() const
  {
    return m_error.isEmpty();
  }
  [[nodiscard]] const QString& error() const
  {
    return m_error;
  }
  [[nodiscard]] QSqlDatabase& database()
  {
    return m_database;
  }

private:
  QTemporaryDir m_directory;
  QString m_connectionName;
  QSqlDatabase m_database;
  QString m_error;
};

bool exec(QSqlDatabase& database, const QString& sql, QString* error = nullptr)
{
  QSqlQuery query(database);
  if (query.exec(sql))
  {
    return true;
  }
  if (error != nullptr)
  {
    *error = query.lastError().text();
  }
  return false;
}

// Production streams an enumeration as chunks and then publishes the parent;
// fixtures use the same two steps so they observe the real visibility rules.
bool commitEnumeration(
  QSqlDatabase& database,
  const dedup::DiscoveryDirectory& lease,
  const QVector<dedup::DiscoveryChildDirectory>& children,
  const QVector<dedup::DiscoveryFileCandidate>& files,
  QString* error)
{
  return dedup::DurableScanState::appendDirectoryEnumerationChunk(
           database, lease, children, files, error)
         && dedup::DurableScanState::finishDirectoryEnumeration(database, lease, error);
}

// Frontier and candidate rows carry the canonical absolute locator key;
// excluded-work repair matches only that key space.
QByteArray canonicalKey(const char* path)
{
  return dedup::binaryPathKeyForDatabase(QStringView(QString::fromUtf8(path)))
    .value_or(QByteArray());
}

qint64 scalar(QSqlDatabase& database, const QString& sql)
{
  QSqlQuery query(database);
  if (!query.exec(sql) || !query.next())
  {
    return -1;
  }
  return query.value(0).toLongLong();
}

QString textValue(QSqlDatabase& database, const QString& sql)
{
  QSqlQuery query(database);
  if (!query.exec(sql) || !query.next())
  {
    return QStringLiteral("<no row>");
  }
  return query.value(0).toString();
}

QByteArray bytes(const int count, const char value)
{
  return QByteArray(count, value);
}

bool sameWitnessIdentityForTest(
  const dedup::JournalMaterializationWitness& left,
  const dedup::JournalMaterializationWitness& right)
{
  return left.sessionId == right.sessionId && left.volumeKey == right.volumeKey
         && left.generation == right.generation
         && left.authorizationEpoch == right.authorizationEpoch
         && left.configurationDigest == right.configurationDigest
         && left.volumeSerial == right.volumeSerial && left.journalId == right.journalId
         && left.fixedFenceUsn == right.fixedFenceUsn
         && left.initialCursorUsn == right.initialCursorUsn;
}

qint64 seedSession(QSqlDatabase& database)
{
  QSqlQuery query(database);
  query.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_sessions("
    "configuration_digest, generation, state, coverage_state, media_mode, "
    "authorization_epoch, created_ms, updated_ms) "
    "VALUES(?, 1, 0, 0, 0, 1, 100, 100)"));
  query.addBindValue(bytes(32, '\x11'));
  if (!query.exec())
  {
    return 0;
  }
  return query.lastInsertId().toLongLong();
}

qint64 seedSession(
  QSqlDatabase& database,
  const QByteArray& configurationDigest,
  const int state = 0,
  const int generation = 1,
  const qint64 timestamp = 100)
{
  QSqlQuery query(database);
  query.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_sessions("
    "configuration_digest, generation, state, coverage_state, media_mode, "
    "authorization_epoch, created_ms, updated_ms) "
    "VALUES(?, ?, ?, ?, 0, 1, ?, ?)"));
  query.addBindValue(configurationDigest);
  query.addBindValue(generation);
  query.addBindValue(state);
  query.addBindValue(state == 5 ? 1 : 0);
  query.addBindValue(timestamp);
  query.addBindValue(timestamp);
  if (!query.exec())
  {
    return 0;
  }
  return query.lastInsertId().toLongLong();
}

bool seedIncludedScope(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QString& locator = QStringLiteral("C:/scope"))
{
  QSqlQuery scope(database);
  scope.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_scopes("
    "session_id, scope_kind, ordinal, locator, path_key, root_volume_serial, "
    "root_file_id, volume_key, enabled) "
    "VALUES(?, 0, 0, ?, ?, ?, ?, ?, 1)"));
  scope.addBindValue(sessionId);
  scope.addBindValue(locator);
  scope.addBindValue(bytes(8, '\x21'));
  scope.addBindValue(bytes(8, '\x33'));
  scope.addBindValue(bytes(16, '\x55'));
  scope.addBindValue(bytes(8, '\x22'));
  return scope.exec();
}

// Directory-issue recovery only trusts a scope root it can re-prove, so the
// recorded root identity must be the real one for recovery-path fixtures.
bool seedIncludedScopeFromDisk(
  QSqlDatabase& database, const qint64 sessionId, const QString& locator)
{
  const auto root = dedup::inspectPhysicalDirectoryForTraversal(dedup::nativePath(locator));
  if (!root)
  {
    return false;
  }
  QSqlQuery scope(database);
  scope.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_scopes("
    "session_id, scope_kind, ordinal, locator, path_key, root_volume_serial, "
    "root_file_id, volume_key, enabled) "
    "VALUES(?, 0, 0, ?, ?, ?, ?, ?, 1)"));
  scope.addBindValue(sessionId);
  scope.addBindValue(locator);
  scope.addBindValue(bytes(8, '!'));
  scope.addBindValue(dedup::volumeSerialBytes(root->identity.volumeSerial));
  scope.addBindValue(dedup::fileIdBytes(root->identity.fileId));
  scope.addBindValue(bytes(8, '"'));
  return scope.exec();
}

// Adds a frontier row below the seeded root.  `error` marks a terminal
// rejected row; state 2 with an error is a partially enumerated directory.
qint64 insertFrontierDirectory(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QString& relativePath,
  const QByteArray& pathKey,
  const int state,
  const QString& error = {},
  const QByteArray& fileId = bytes(16, 'f'),
  const qint64 parentDirectoryId = 0)
{
  QSqlQuery directory(database);
  directory.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs(session_id, scope_ordinal, generation, relative_path, "
    "relative_path_key, volume_key, directory_file_id, parent_directory_id, state, error) "
    "VALUES(?, 0, 1, ?, ?, ?, ?, ?, ?, ?)"));
  directory.addBindValue(sessionId);
  directory.addBindValue(relativePath.isNull() ? QStringLiteral("") : relativePath);
  directory.addBindValue(pathKey);
  directory.addBindValue(bytes(8, '"'));
  directory.addBindValue(fileId);
  directory.addBindValue(parentDirectoryId > 0 ? QVariant(parentDirectoryId) : QVariant());
  directory.addBindValue(state);
  directory.addBindValue(error.isNull() ? QStringLiteral("") : error);
  return directory.exec() ? directory.lastInsertId().toLongLong() : 0;
}

// Publishes a cached index row the way the scan does (normalized directory + leaf).
bool insertCachedFile(QSqlDatabase& database, const QString& path)
{
  qint64 dirId = 0;
  QString leafName;
  if (!dedup::ensureFileDirectoryForPath(database, path, &dirId, &leafName))
  {
    return false;
  }
  QSqlQuery file(database);
  file.prepare(QStringLiteral(
    "INSERT INTO files(dir_id, leaf_name, hash, size_bytes, media_type) VALUES(?, ?, X'', 1, 1)"));
  file.addBindValue(dirId);
  file.addBindValue(leafName);
  return file.exec();
}

qint64 cachedFileCount(QSqlDatabase& database, const QString& path)
{
  const auto split = dedup::splitCanonicalFilePath(QStringView(path));
  if (!split)
  {
    return -1;
  }
  QSqlQuery count(database);
  count.prepare(QStringLiteral(
    "SELECT COUNT(*) FROM files "
    "JOIN file_directories AS dir ON dir.dir_id = files.dir_id "
    "WHERE dir.dir_key = ? AND files.leaf_name = ?"));
  count.addBindValue(split->dirKey);
  count.addBindValue(split->leafName);
  return count.exec() && count.next() ? count.value(0).toLongLong() : -1;
}

dedup::DirectoryIssueFailureDetails missingComponentDetails(const quint32 nativeError = 2)
{
  return dedup::DirectoryIssueFailureDetails{
    .failureCode = static_cast<int>(dedup::FileIdentityErrorCode::PathNotFound),
    .failureOperation = static_cast<int>(dedup::FileIdentityOperation::OpenComponent),
    .nativeErrorDomain = static_cast<int>(dedup::NativeErrorDomain::Win32),
    .nativeError = nativeError,
    .detail = QStringLiteral("path-not-found")};
}

bool seedVolumeAndDirectory(QSqlDatabase& database, const qint64 sessionId)
{
  QSqlQuery volume(database);
  volume.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_volumes("
    "session_id, volume_key, volume_serial, journal_supported, journal_id, "
    "baseline_usn, cursor_usn, fence_usn, state) "
    "VALUES(?, ?, ?, 1, ?, 10, 10, 0, 0)"));
  volume.addBindValue(sessionId);
  volume.addBindValue(bytes(8, '\x22'));
  volume.addBindValue(bytes(8, '\x33'));
  volume.addBindValue(bytes(8, '\x44'));
  if (!volume.exec())
  {
    return false;
  }

  QSqlQuery directory(database);
  directory.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id, scope_ordinal, generation, relative_path, relative_path_key, "
    "volume_key, directory_file_id, state) "
    "VALUES(?, 0, 1, '', ?, ?, ?, 0)"));
  directory.addBindValue(sessionId);
  directory.addBindValue(bytes(1, '\x00'));
  directory.addBindValue(bytes(8, '\x22'));
  directory.addBindValue(bytes(16, '\x55'));
  return directory.exec();
}

dedup::JournalCandidateRecord journalCandidateForTest(const int index = 0)
{
  const QByteArray suffix = QByteArray::number(index);
  dedup::JournalCandidateRecord candidate;
  candidate.scopeOrdinal = 0;
  candidate.volumeKey = bytes(8, '\x22');
  candidate.path = QStringLiteral("C:/scope/journal-%1.jpg").arg(index);
  candidate.pathKey = QByteArrayLiteral("journal-path-") + suffix;
  candidate.relativePath = QStringLiteral("journal-%1.jpg").arg(index);
  candidate.volumeSerial = bytes(8, '\x33');
  candidate.fileId = QByteArrayLiteral("file-id-") + suffix.leftJustified(9, 'x');
  candidate.fileId.truncate(16);
  candidate.parentVolumeSerial = bytes(8, '\x33');
  candidate.parentFileId = bytes(16, '\x55');
  candidate.mediaType = dedup::MediaType::Photo;
  candidate.sizeBytes = 100 + index;
  candidate.fileCreatedMs = 1000 + index;
  candidate.fileModifiedMs = 2000 + index;
  candidate.fileAccessedMs = 3000 + index;
  candidate.attributes = 0;
  candidate.sourceUsn = 100 + index;
  candidate.operation = dedup::JournalMaterializationOperation::Add;
  return candidate;
}

dedup::DiscoveryCandidatePlanIdentity journalCandidateIdentityForTest()
{
  return dedup::DiscoveryCandidatePlanIdentity{
    .generation = 1,
    .authorizationEpoch = 1,
    .configurationDigest = bytes(32, '\x11'),
  };
}

bool seedSuccessorCounterState(
  QSqlDatabase& database, const qint64 sessionId, const int triggerRevision = 2)
{
  if (!exec(
        database,
        QStringLiteral(
          "CREATE TABLE IF NOT EXISTS scan_discovery_active_volume_counts ("
          "session_id INTEGER NOT NULL,volume_key BLOB NOT NULL,"
          "pending_count INTEGER NOT NULL DEFAULT 0,leased_count INTEGER NOT NULL DEFAULT 0,"
          "PRIMARY KEY(session_id,volume_key)) WITHOUT ROWID")))
  {
    return false;
  }
  if (!exec(
        database,
        QStringLiteral(
          "CREATE TABLE IF NOT EXISTS scan_discovery_active_volume_count_state ("
          "session_id INTEGER PRIMARY KEY,initialized INTEGER NOT NULL DEFAULT 0,"
          "trigger_revision INTEGER NOT NULL DEFAULT 0) WITHOUT ROWID")))
  {
    return false;
  }
  QSqlQuery state(database);
  state.prepare(QStringLiteral(
    "INSERT OR REPLACE INTO scan_discovery_active_volume_count_state"
    "(session_id,initialized,trigger_revision) VALUES(?,1,?)"));
  state.addBindValue(sessionId);
  state.addBindValue(triggerRevision);
  return state.exec();
}

bool seedSuccessorCounterRow(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QByteArray& volumeKey,
  const qint64 pending,
  const qint64 leased = 0)
{
  QSqlQuery row(database);
  row.prepare(QStringLiteral(
    "INSERT OR REPLACE INTO scan_discovery_active_volume_counts"
    "(session_id,volume_key,pending_count,leased_count) VALUES(?,?,?,?)"));
  row.addBindValue(sessionId);
  row.addBindValue(volumeKey);
  row.addBindValue(pending);
  row.addBindValue(leased);
  return row.exec();
}

bool insertSuccessorSpoolRow(
  QSqlDatabase& database,
  const qint64 sessionId,
  const qint64 directoryId,
  const QString& relativePath,
  const QByteArray& pathKey)
{
  QSqlQuery row(database);
  row.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_file_spool("
    "session_id,directory_id,entry_kind,entry_key,relative_path,volume_serial,file_id,parent_volume_serial,"
    "parent_file_id,media_type,size_bytes,file_created_ms,file_modified_ms,file_accessed_ms,"
    "attributes,created_ms,updated_ms) VALUES(?,?,1,?,?,?,?,?,?,1,0,0,0,0,0,100,100)"));
  row.addBindValue(sessionId);
  row.addBindValue(directoryId);
  row.addBindValue(pathKey);
  row.addBindValue(relativePath);
  row.addBindValue(bytes(8, '\x33'));
  row.addBindValue(bytes(16, '\x66'));
  row.addBindValue(bytes(8, '\x33'));
  row.addBindValue(bytes(16, '\x55'));
  return row.exec();
}

qint64 seedSuccessorVolumeAndDirectory(
  QSqlDatabase& database,
  const qint64 sessionId,
  const int ordinal,
  const QByteArray& volumeKey,
  const QByteArray& volumeSerial,
  const QByteArray& journalId,
  const QByteArray& directoryFileId)
{
  QSqlQuery volume(database);
  volume.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_volumes("
    "session_id,volume_key,volume_serial,journal_supported,journal_id,"
    "baseline_usn,cursor_usn,fence_usn,state) VALUES(?,?,?,1,?,10,10,0,0)"));
  volume.addBindValue(sessionId);
  volume.addBindValue(volumeKey);
  volume.addBindValue(volumeSerial);
  volume.addBindValue(journalId);
  if (!volume.exec())
  {
    return 0;
  }

  QSqlQuery directory(database);
  directory.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id,scope_ordinal,generation,relative_path,relative_path_key,"
    "volume_key,directory_file_id,state,pending_file_jobs) "
    "VALUES(?,?,1,'',?,?,?,2,1)"));
  directory.addBindValue(sessionId);
  directory.addBindValue(ordinal);
  directory.addBindValue(QByteArray(1, static_cast<char>(ordinal + 1)));
  directory.addBindValue(volumeKey);
  directory.addBindValue(directoryFileId);
  if (!directory.exec())
  {
    return 0;
  }
  return directory.lastInsertId().toLongLong();
}

bool seedSupersededFrontier(
  QSqlDatabase& database,
  const qint64 sessionId,
  const int rowCount,
  const bool includeCompletionQueue = true)
{
  if (
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_scopes WHERE session_id=%1")
        .arg(sessionId))
    == 0
    && !seedIncludedScope(database, sessionId))
  {
    return false;
  }
  if (
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_volumes WHERE session_id=%1")
        .arg(sessionId))
    == 0
    && !seedVolumeAndDirectory(database, sessionId))
  {
    return false;
  }
  const qint64 directoryId = scalar(
    database,
    QStringLiteral(
      "SELECT id FROM scan_discovery_dirs WHERE session_id=%1 ORDER BY id LIMIT 1").arg(sessionId));
  if (directoryId <= 0)
  {
    return false;
  }

  QSqlQuery spool(database);
  spool.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_file_spool("
    "session_id,directory_id,entry_kind,entry_key,relative_path,volume_serial,file_id,parent_volume_serial,"
    "parent_file_id,media_type,size_bytes,file_created_ms,file_modified_ms,file_accessed_ms,"
    "attributes,created_ms,updated_ms) VALUES(?,?,1,?,?,?,?,?,?,1,0,0,0,0,0,100,100)"));
  QSqlQuery files(database);
  files.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files("
    "session_id,directory_id,relative_path,path_key,volume_serial,file_id,"
    "media_type,size_bytes,created_ms,updated_ms) VALUES(?,?,?,?,?,?,1,0,100,100)"));
  QSqlQuery changes(database);
  changes.prepare(QStringLiteral(
    "INSERT INTO scan_change_queue("
    "session_id,volume_key,usn,reason_mask,file_id,parent_file_id,change_kind,state,error) "
    "VALUES(?,?,?,1,?,?,1,1,'')"));
  QVector<QByteArray> membershipKeys;
  membershipKeys.reserve(rowCount);
  for (int index = 0; index < rowCount; ++index)
  {
    const QByteArray suffix = QByteArray::number(index);
    const QByteArray pathKey = QByteArrayLiteral("retire-path-") + suffix;
    const QByteArray fileId = QByteArray(16, static_cast<char>(0x40 + (index % 32)));
    spool.bindValue(0, sessionId);
    spool.bindValue(1, directoryId);
    spool.bindValue(2, pathKey);
    spool.bindValue(3, QStringLiteral("retire-%1.jpg").arg(index));
    spool.bindValue(4, bytes(8, '\x33'));
    spool.bindValue(5, fileId);
    spool.bindValue(6, bytes(8, '\x33'));
    spool.bindValue(7, bytes(16, '\x55'));
    if (!spool.exec())
    {
      return false;
    }
    spool.finish();

    files.bindValue(0, sessionId);
    files.bindValue(1, directoryId);
    files.bindValue(2, QStringLiteral("retire-%1.jpg").arg(index));
    files.bindValue(3, pathKey);
    files.bindValue(4, bytes(8, '\x33'));
    files.bindValue(5, fileId);
    if (!files.exec())
    {
      return false;
    }
    files.finish();

    membershipKeys.push_back(pathKey);

    changes.bindValue(0, sessionId);
    changes.bindValue(1, bytes(8, '\x22'));
    changes.bindValue(2, index + 1);
    changes.bindValue(3, fileId);
    changes.bindValue(4, bytes(16, '\x55'));
    if (!changes.exec())
    {
      return false;
    }
    changes.finish();
  }
  if (!dedup::DurableScanState::upsertCandidateMembershipKeys(
        database, sessionId, 1, membershipKeys, nullptr, nullptr, std::nullopt, false))
  {
    return false;
  }
  if (includeCompletionQueue)
  {
    QSqlQuery queue(database);
    queue.prepare(QStringLiteral(
      "INSERT INTO scan_directory_completion_queue(session_id,directory_id,queued_ms) "
      "VALUES(?,?,100)"));
    queue.addBindValue(sessionId);
    queue.addBindValue(directoryId);
    if (!queue.exec())
    {
      return false;
    }
  }
  return exec(
    database,
    QStringLiteral("UPDATE scan_discovery_sessions SET state=4 WHERE id=%1").arg(sessionId));
}

bool seedCanonicalFile(QSqlDatabase& database, const qint64 sessionId)
{
  qint64 dirId = 0;
  QString leafName;
  if (!dedup::ensureFileDirectoryForPath(database, u"C:/canonical.jpg", &dirId, &leafName))
  {
    return false;
  }
  QSqlQuery query(database);
  query.prepare(QStringLiteral(
    "INSERT INTO files(dir_id,leaf_name,hash,size_bytes,media_type,last_seen_run,"
    "discovery_session_id) VALUES(?, ?, ?, 4, 1, 0, ?)"));
  query.addBindValue(dirId);
  query.addBindValue(leafName);
  query.addBindValue(
    QCryptographicHash::hash(QByteArrayLiteral("durable-canonical"), QCryptographicHash::Sha256));
  query.addBindValue(sessionId);
  return query.exec();
}

dedup::DiscoverySessionSeed supersededGcSeed(const int index)
{
  const char token = static_cast<char>('A' + (index % 26));
  dedup::DiscoverySessionSeed seed;
  seed.configurationDigest = bytes(32, token);
  seed.generation = 1;
  seed.mediaMode = dedup::MediaMode::Both;
  seed.authorizationEpoch = static_cast<quint64>(index + 1);
  seed.scopes = {dedup::DiscoveryScopeSeed{
    .scopeKind = 0,
    .ordinal = 0,
    .locator = QStringLiteral("C:/gc-scope-%1").arg(index),
    .pathKey = bytes(4, static_cast<char>(0x21 + (index % 20))),
    .rootVolumeSerial = bytes(8, '\x31'),
    .rootFileId = bytes(16, static_cast<char>(0x41 + (index % 20))),
    .volumeKey = bytes(8, static_cast<char>(0x51 + (index % 20)))} };
  seed.volumes = {dedup::DiscoveryVolumeSeed{
    .volumeKey = seed.scopes.constFirst().volumeKey,
    .volumeSerial = bytes(8, '\x31'),
    .journalSupported = false}};
  return seed;
}

bool insertDirectoryIssue(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QByteArray& scopePathKey,
  const QByteArray& directoryPathKey,
  const QString& scopeLocator,
  const QString& directoryLocator,
  const QString& reason,
  const int failureCode = -1,
  const int failureOperation = -1,
  const int nativeErrorDomain = 0,
  const quint32 nativeError = 0,
  const QString& failureDetail = {})
{
  QSqlQuery issue(database);
  issue.prepare(QStringLiteral(
    "INSERT INTO scan_directory_issues("
    "session_id, scope_ordinal, scope_path_key, directory_path_key, scope_locator, "
    "directory_locator, reason_category, reason_text, first_seen_ms, last_seen_ms, "
    "occurrence_count, failure_code, failure_operation, native_error_domain, native_error, "
    "failure_detail) VALUES(?, 0, ?, ?, ?, ?, 0, ?, 100, 100, 1, ?, ?, ?, ?, ?)"));
  issue.addBindValue(sessionId);
  issue.addBindValue(scopePathKey);
  issue.addBindValue(directoryPathKey);
  issue.addBindValue(scopeLocator);
  issue.addBindValue(directoryLocator);
  issue.addBindValue(reason);
  issue.addBindValue(failureCode);
  issue.addBindValue(failureOperation);
  issue.addBindValue(nativeErrorDomain);
  issue.addBindValue(nativeError);
  issue.addBindValue(failureDetail.isNull() ? QStringLiteral("") : failureDetail);
  if (!issue.exec())
  {
    return false;
  }
  return true;
}

// Resolution of the one issue recorded for a directory; -1 when there is none.
qint64 directoryIssueResolution(QSqlDatabase& database, const QString& directoryLocator)
{
  QSqlQuery issue(database);
  issue.prepare(QStringLiteral(
    "SELECT resolution FROM scan_directory_issues WHERE directory_locator=?"));
  issue.addBindValue(directoryLocator);
  return issue.exec() && issue.next() ? issue.value(0).toLongLong() : -1;
}

struct IncompleteTraversalRestartSeed final
{
  qint64 sessionId = 0;
  QByteArray scopePathKey =
    dedup::binaryPathKeyForDatabase(QStringView(QStringLiteral("C:/scope"))).value();
  QByteArray volumeKey = bytes(8, '\x22');
  QByteArray volumeSerial = bytes(8, '\x22');
  QByteArray rootFileId = bytes(16, '\x55');
  QByteArray rootRelativePathKey = bytes(1, '\x00');
  qint64 rootDirectoryId = 0;
  qint64 issueId = 0;
};

std::optional<IncompleteTraversalRestartSeed> seedIncompleteTraversalRestartTarget(
  QSqlDatabase& database, QString* errorMessage = nullptr)
{
  IncompleteTraversalRestartSeed seed;
  seed.sessionId = seedSession(database);
  if (
    seed.sessionId <= 0 || !seedIncludedScope(database, seed.sessionId)
    || !seedVolumeAndDirectory(database, seed.sessionId))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("Could not seed the incomplete-traversal restart target.");
    }
    return std::nullopt;
  }
  QSqlQuery scope(database);
  scope.prepare(QStringLiteral(
    "UPDATE scan_discovery_scopes SET path_key=?,root_volume_serial=?,root_file_id=?,"
    "volume_key=? WHERE session_id=? AND scope_kind=0 AND ordinal=0"));
  scope.addBindValue(seed.scopePathKey);
  scope.addBindValue(seed.volumeSerial);
  scope.addBindValue(seed.rootFileId);
  scope.addBindValue(seed.volumeKey);
  scope.addBindValue(seed.sessionId);
  if (!scope.exec() || scope.numRowsAffected() != 1)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = scope.lastError().text();
    }
    return std::nullopt;
  }
  QSqlQuery volume(database);
  volume.prepare(QStringLiteral(
    "UPDATE scan_discovery_volumes SET volume_serial=? "
    "WHERE session_id=? AND volume_key=?"));
  volume.addBindValue(seed.volumeSerial);
  volume.addBindValue(seed.sessionId);
  volume.addBindValue(seed.volumeKey);
  if (!volume.exec() || volume.numRowsAffected() != 1)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = volume.lastError().text();
    }
    return std::nullopt;
  }
  seed.rootDirectoryId = scalar(
    database,
    QStringLiteral(
      "SELECT id FROM scan_discovery_dirs WHERE session_id=%1 AND scope_ordinal=0")
      .arg(seed.sessionId));
  if (seed.rootDirectoryId <= 0)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("The restart target root was not seeded.");
    }
    return std::nullopt;
  }

  QSqlQuery issue(database);
  issue.prepare(QStringLiteral(
    "INSERT INTO scan_directory_issues("
    "session_id,scope_ordinal,scope_path_key,directory_path_key,scope_locator,"
    "directory_locator,reason_category,reason_text,first_seen_ms,last_seen_ms,"
    "occurrence_count,failure_code,failure_operation,native_error_domain,native_error,"
    "failure_detail) VALUES(?,0,?,?,?, ?,2,?,100,100,1,-1,-1,0,0,'')"));
  issue.addBindValue(seed.sessionId);
  issue.addBindValue(seed.scopePathKey);
  issue.addBindValue(seed.rootRelativePathKey);
  issue.addBindValue(QStringLiteral("C:/scope"));
  issue.addBindValue(QStringLiteral("C:/scope"));
  issue.addBindValue(QStringLiteral("one child lacked stable identity"));
  if (!issue.exec())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = issue.lastError().text();
    }
    return std::nullopt;
  }
  seed.issueId = issue.lastInsertId().toLongLong();
  if (seed.issueId <= 0)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("The restart target issue was not seeded.");
    }
    return std::nullopt;
  }
  if (!exec(
        database,
        QStringLiteral(
          "UPDATE scan_discovery_sessions SET state=4,candidate_plan_state=0,"
          "candidate_count_valid=1,discovered_candidates=0 WHERE id=%1")
          .arg(seed.sessionId),
        errorMessage))
  {
    return std::nullopt;
  }
  return seed;
}

bool seedDistinctIncludedRestartScope(QSqlDatabase& database, const qint64 sessionId)
{
  const QByteArray volumeKey = bytes(8, '\x23');
  const QByteArray rootFileId = bytes(16, '\x56');
  QSqlQuery scope(database);
  scope.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_scopes("
    "session_id,scope_kind,ordinal,locator,path_key,root_volume_serial,root_file_id,"
    "volume_key,enabled) VALUES(?,0,1,'D:/other',?,?,?, ?,1)"));
  scope.addBindValue(sessionId);
  scope.addBindValue(
    dedup::binaryPathKeyForDatabase(QStringView(QStringLiteral("D:/other"))).value());
  scope.addBindValue(volumeKey);
  scope.addBindValue(rootFileId);
  scope.addBindValue(volumeKey);
  if (!scope.exec())
  {
    return false;
  }
  QSqlQuery volume(database);
  volume.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_volumes("
    "session_id,volume_key,volume_serial,journal_supported,journal_id,baseline_usn,"
    "cursor_usn,fence_usn,state) VALUES(?,?,?,1,?,10,10,10,0)"));
  volume.addBindValue(sessionId);
  volume.addBindValue(volumeKey);
  volume.addBindValue(volumeKey);
  volume.addBindValue(bytes(8, '\x45'));
  if (!volume.exec())
  {
    return false;
  }
  QSqlQuery directory(database);
  directory.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id,scope_ordinal,generation,relative_path,relative_path_key,volume_key,"
    "directory_file_id,state) VALUES(?,1,1,'',X'00',?,?,3)"));
  directory.addBindValue(sessionId);
  directory.addBindValue(volumeKey);
  directory.addBindValue(rootFileId);
  return directory.exec();
}

bool seedDistinctIncludedNonJournalRestartScope(
  QSqlDatabase& database, const qint64 sessionId)
{
  const QByteArray scopePathKey =
    dedup::binaryPathKeyForDatabase(QStringView(QStringLiteral("E:/other-nonjournal"))).value();
  const QByteArray volumeKey = bytes(8, '\x24');
  const QByteArray rootFileId = bytes(16, '\x57');
  QSqlQuery scope(database);
  scope.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_scopes("
    "session_id,scope_kind,ordinal,locator,path_key,root_volume_serial,root_file_id,"
    "volume_key,enabled) VALUES(?,0,2,'E:/other-nonjournal',?,?,?,?,1)"));
  scope.addBindValue(sessionId);
  scope.addBindValue(scopePathKey);
  scope.addBindValue(volumeKey);
  scope.addBindValue(rootFileId);
  scope.addBindValue(volumeKey);
  if (!scope.exec())
  {
    return false;
  }

  QSqlQuery volume(database);
  volume.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_volumes("
    "session_id,volume_key,volume_serial,journal_supported,journal_id,baseline_usn,"
    "cursor_usn,fence_usn,state) VALUES(?,?,?,0,NULL,0,0,0,3)"));
  volume.addBindValue(sessionId);
  volume.addBindValue(volumeKey);
  volume.addBindValue(volumeKey);
  if (!volume.exec())
  {
    return false;
  }

  QSqlQuery directory(database);
  directory.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id,scope_ordinal,generation,relative_path,relative_path_key,volume_key,"
    "directory_file_id,state) VALUES(?,2,1,'',X'00',?,?,3)"));
  directory.addBindValue(sessionId);
  directory.addBindValue(volumeKey);
  directory.addBindValue(rootFileId);
  return directory.exec();
}

bool seedUnaffectedNonJournalRestartScope(
  QSqlDatabase& database, const qint64 sessionId)
{
  const QByteArray scopePathKey =
    dedup::binaryPathKeyForDatabase(QStringView(QStringLiteral("F:/unaffected-nonjournal")))
      .value();
  const QByteArray volumeKey = bytes(8, '\x25');
  const QByteArray rootFileId = bytes(16, '\x58');
  QSqlQuery scope(database);
  scope.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_scopes("
    "session_id,scope_kind,ordinal,locator,path_key,root_volume_serial,root_file_id,"
    "volume_key,enabled) VALUES(?,0,3,'F:/unaffected-nonjournal',?,?,?,?,1)"));
  scope.addBindValue(sessionId);
  scope.addBindValue(scopePathKey);
  scope.addBindValue(volumeKey);
  scope.addBindValue(rootFileId);
  scope.addBindValue(volumeKey);
  if (!scope.exec())
  {
    return false;
  }

  QSqlQuery volume(database);
  volume.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_volumes("
    "session_id,volume_key,volume_serial,journal_supported,journal_id,baseline_usn,"
    "cursor_usn,fence_usn,state) VALUES(?,?,?,0,NULL,0,0,0,3)"));
  volume.addBindValue(sessionId);
  volume.addBindValue(volumeKey);
  volume.addBindValue(volumeKey);
  if (!volume.exec())
  {
    return false;
  }

  QSqlQuery directory(database);
  directory.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id,scope_ordinal,generation,relative_path,relative_path_key,volume_key,"
    "directory_file_id,state) VALUES(?,3,1,'',X'00',?,?,3)"));
  directory.addBindValue(sessionId);
  directory.addBindValue(volumeKey);
  directory.addBindValue(rootFileId);
  return directory.exec();
}

bool seedAdmittedNonJournalRecoveryShape(
  QSqlDatabase& database, const int shape, qint64* sessionIdOut, QString* errorMessage = nullptr)
{
  const qint64 sessionId = seedSession(database);
  if (
    sessionId <= 0 || !seedIncludedScope(database, sessionId)
    || !seedVolumeAndDirectory(database, sessionId)
    || !exec(
      database,
      QStringLiteral(
        "UPDATE scan_discovery_volumes SET journal_supported=0,journal_id=NULL,state=1 "
        "WHERE session_id=%1 AND volume_key=X'2222222222222222'")
        .arg(sessionId),
      errorMessage))
  {
    if (errorMessage != nullptr && errorMessage->isEmpty())
    {
      *errorMessage = QStringLiteral("Could not seed the admitted non-journal volume.");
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
  qint64 inserted = 0;
  if (
    !dedup::DurableScanState::registerDiscoveryCandidatePathKeys(
      database, sessionId, {QByteArrayLiteral("admitted-candidate")}, &inserted, errorMessage)
    || inserted != 1
    || !exec(
      database,
      QStringLiteral(
        "UPDATE scan_discovery_sessions SET state=4,candidate_plan_state=1,"
        "candidate_count_valid=1,discovered_candidates=1 WHERE id=%1")
        .arg(sessionId),
      errorMessage)
    || !database.commit())
  {
    database.rollback();
    if (errorMessage != nullptr && errorMessage->isEmpty())
    {
      *errorMessage = database.lastError().text();
    }
    return false;
  }

  const qint64 rootDirectoryId = scalar(
    database,
    QStringLiteral(
      "SELECT id FROM scan_discovery_dirs WHERE session_id=%1 AND scope_ordinal=0")
      .arg(sessionId));
  if (rootDirectoryId <= 0)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("The admitted recovery root was not seeded.");
    }
    return false;
  }

  bool shapeSeeded = false;
  if (shape == 0)
  {
    shapeSeeded = exec(
      database,
      QStringLiteral(
        "UPDATE scan_discovery_dirs SET state=1,lease_token=X'90909090909090909090909090909090' "
        "WHERE id=%1")
        .arg(rootDirectoryId),
      errorMessage);
  }
  else if (shape == 3)
  {
    // A cancelled lease can be returned to a pending root while retaining
    // its retry provenance.  It is not a fresh intentional reseed and must
    // still force the crash-recovery rebase.
    shapeSeeded = exec(
      database,
      QStringLiteral(
        "UPDATE scan_discovery_dirs SET state=0,retry_count=1 WHERE id=%1")
        .arg(rootDirectoryId),
      errorMessage);
  }
  else if (shape == 4 || shape == 5)
  {
    // Identity mismatch and malformed legacy volume keys must not be
    // mistaken for an intentional, unadmitted root restart.
    shapeSeeded = exec(
      database,
      shape == 4
        ? QStringLiteral(
            "UPDATE scan_discovery_volumes SET volume_serial=X'3434343434343434' "
            "WHERE session_id=%1").arg(sessionId)
        : QStringLiteral(
            "UPDATE scan_discovery_volumes SET volume_key=X'22' WHERE session_id=%1")
            .arg(sessionId),
      errorMessage);
    if (shapeSeeded && shape == 5)
    {
      shapeSeeded = exec(
        database,
        QStringLiteral(
          "UPDATE scan_discovery_scopes SET volume_key=X'22' WHERE session_id=%1")
          .arg(sessionId), errorMessage)
        && exec(
          database,
          QStringLiteral(
            "UPDATE scan_discovery_dirs SET volume_key=X'22' WHERE session_id=%1")
            .arg(sessionId), errorMessage);
    }
  }
  else if (shape == 1)
  {
    QSqlQuery child(database);
    child.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_dirs("
      "session_id,scope_ordinal,generation,relative_path,relative_path_key,volume_key,"
      "directory_file_id,parent_directory_id,state) VALUES(?,0,1,'admitted-child',X'01',?,?,?,0)"));
    child.bindValue(0, sessionId);
    child.bindValue(1, bytes(8, '\x22'));
    child.bindValue(2, bytes(16, '\x66'));
    child.bindValue(3, rootDirectoryId);
    shapeSeeded = child.exec();
    if (!shapeSeeded && errorMessage != nullptr)
    {
      *errorMessage = child.lastError().text();
    }
  }
  else if (shape == 2)
  {
    shapeSeeded = insertSuccessorSpoolRow(
      database, sessionId, rootDirectoryId, QStringLiteral("admitted-spool.jpg"),
      QByteArrayLiteral("admitted-spool-key"));
    if (!shapeSeeded && errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("Could not seed the admitted spool row.");
    }
  }
  else if (errorMessage != nullptr)
  {
    *errorMessage = QStringLiteral("The admitted recovery shape is invalid.");
  }

  if (shapeSeeded && sessionIdOut != nullptr)
  {
    *sessionIdOut = sessionId;
  }
  return shapeSeeded;
}

bool seedRestartMembership(
  QSqlDatabase& database,
  const IncompleteTraversalRestartSeed& seed,
  const QByteArray& siblingKey,
  QString* errorMessage = nullptr)
{
  const QByteArray targetChildKey =
    dedup::binaryPathKeyForDatabase(QStringView(QStringLiteral("C:/scope/old-child"))).value();
  if (!database.transaction())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = database.lastError().text();
    }
    return false;
  }
  qint64 inserted = 0;
  if (!dedup::DurableScanState::registerDiscoveryCandidatePathKeys(
        database, seed.sessionId, {targetChildKey, siblingKey}, &inserted, errorMessage)
      || inserted != 2
      || !database.commit())
  {
    database.rollback();
    if (errorMessage != nullptr && errorMessage->isEmpty())
    {
      *errorMessage = database.lastError().text();
    }
    return false;
  }
  return true;
}

bool insertMembershipRow(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QByteArray& pathKey,
  const int planGeneration = 1,
  const std::optional<int> checkedGeneration = std::nullopt,
  QString* errorMessage = nullptr)
{
  return dedup::DurableScanState::upsertCandidateMembershipKeys(
    database, sessionId, planGeneration, {pathKey}, nullptr, errorMessage, checkedGeneration,
    false);
}

qint64 membershipCountForKey(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QByteArray& pathKey,
  const std::optional<int> planGeneration = std::nullopt)
{
  const dedup::CompactMembershipKeyParts parts =
    dedup::DurableScanState::compactMembershipKeyParts(pathKey);
  QSqlQuery query(database);
  const QString sql = planGeneration.has_value()
    ? QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership AS membership "
        "JOIN scan_discovery_membership_prefixes AS prefix "
        "ON prefix.session_id=membership.session_id AND prefix.id=membership.prefix_id "
        "WHERE prefix.session_id=? AND prefix.dir_key=? AND membership.leaf_hash=? "
        "AND membership.plan_generation=?")
    : QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership AS membership "
        "JOIN scan_discovery_membership_prefixes AS prefix "
        "ON prefix.session_id=membership.session_id AND prefix.id=membership.prefix_id "
        "WHERE prefix.session_id=? AND prefix.dir_key=? AND membership.leaf_hash=?");
  if (!query.prepare(sql))
  {
    return -1;
  }
  query.addBindValue(sessionId);
  query.addBindValue(parts.dirKey);
  query.addBindValue(parts.leafHash);
  if (planGeneration.has_value())
  {
    query.addBindValue(*planGeneration);
  }
  if (!query.exec() || !query.next())
  {
    return -1;
  }
  return query.value(0).toLongLong();
}

qint64 deleteMembershipForKey(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QByteArray& pathKey,
  const std::optional<int> planGeneration = std::nullopt)
{
  const dedup::CompactMembershipKeyParts parts =
    dedup::DurableScanState::compactMembershipKeyParts(pathKey);
  QSqlQuery query(database);
  const QString sql = planGeneration.has_value()
    ? QStringLiteral(
        "DELETE FROM scan_discovery_candidate_membership "
        "WHERE session_id=? AND plan_generation=? AND leaf_hash=? "
        "AND prefix_id=(SELECT id FROM scan_discovery_membership_prefixes "
        "WHERE session_id=? AND dir_key=?)")
    : QStringLiteral(
        "DELETE FROM scan_discovery_candidate_membership "
        "WHERE session_id=? AND leaf_hash=? "
        "AND prefix_id=(SELECT id FROM scan_discovery_membership_prefixes "
        "WHERE session_id=? AND dir_key=?)");
  if (!query.prepare(sql))
  {
    return -1;
  }
  int bind = 0;
  query.bindValue(bind++, sessionId);
  if (planGeneration.has_value())
  {
    query.bindValue(bind++, *planGeneration);
  }
  query.bindValue(bind++, parts.leafHash);
  query.bindValue(bind++, sessionId);
  query.bindValue(bind++, parts.dirKey);
  if (!query.exec())
  {
    return -1;
  }
  return query.numRowsAffected();
}

qint64 setMembershipCheckedGeneration(
  QSqlDatabase& database,
  const qint64 sessionId,
  const int planGeneration,
  const QByteArray& pathKey,
  const int checkedGeneration)
{
  const dedup::CompactMembershipKeyParts parts =
    dedup::DurableScanState::compactMembershipKeyParts(pathKey);
  QSqlQuery query(database);
  if (!query.prepare(QStringLiteral(
        "UPDATE scan_discovery_candidate_membership SET checked_generation=? "
        "WHERE session_id=? AND plan_generation=? AND leaf_hash=? "
        "AND prefix_id=(SELECT id FROM scan_discovery_membership_prefixes "
        "WHERE session_id=? AND dir_key=?)")))
  {
    return -1;
  }
  query.bindValue(0, checkedGeneration);
  query.bindValue(1, sessionId);
  query.bindValue(2, planGeneration);
  query.bindValue(3, parts.leafHash);
  query.bindValue(4, sessionId);
  query.bindValue(5, parts.dirKey);
  if (!query.exec())
  {
    return -1;
  }
  return query.numRowsAffected();
}

qint64 checkedGenerationForKey(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QByteArray& pathKey)
{
  const dedup::CompactMembershipKeyParts parts =
    dedup::DurableScanState::compactMembershipKeyParts(pathKey);
  QSqlQuery query(database);
  if (!query.prepare(QStringLiteral(
        "SELECT membership.checked_generation "
        "FROM scan_discovery_candidate_membership AS membership "
        "JOIN scan_discovery_membership_prefixes AS prefix "
        "ON prefix.session_id=membership.session_id AND prefix.id=membership.prefix_id "
        "WHERE prefix.session_id=? AND prefix.dir_key=? AND membership.leaf_hash=?")))
  {
    return -1;
  }
  query.bindValue(0, sessionId);
  query.bindValue(1, parts.dirKey);
  query.bindValue(2, parts.leafHash);
  if (!query.exec() || !query.next())
  {
    return -1;
  }
  return query.value(0).toLongLong();
}

}  // namespace

class DurableScanStateTests final : public QObject
{
  Q_OBJECT

private slots:
  void successfulFilePruneEligibility_data();
  void successfulFilePruneEligibility();
  void successfulFilePruneAdvancesProtectedPagesAndRollsBackCursor();
  void schemaV7DefinesDurableFrontierWithBinaryKeys();
  void v9AdditivePreflightDoesNotRepairMalformedPeers();
  void candidatePlanMembershipTracksDeltasAndRejectsPostFenceAdmission();
  void journalSuccessorCopiesOnlyContractAndPreservesClosedSnapshot();
  void journalSuccessorInstallsCapturedFencesAtomically();
  void journalSuccessorAcceptsCompletedLegacyInvalidPlanWithoutMutatingOldSnapshot();
  void candidatePlanMembershipPublishesFullEnvelopeInBatches();
  void candidatePlanClosureDoesNotTouchCompletedFilesBeforeFence();
  void fallbackTraversalBarrierClosesPlanWithPendingValidationRows();
  void baselinePlanClosesAfterEnumerationWithPendingValidationRows();
  void candidatePlanClosureHonorsExpectedIdentityBeforeClosedFastPath();
  void compatibleSessionAuthorizationRebindPreservesPlanAndFencesOldOwners();
  void candidatePlanClosureFenceUsesSessionBoundIndexes();
  void candidatePlanFenceIgnoresDisabledAndExcludedFrontier();
  void candidatePlanClosureIgnoresCompletedRowsOutsideIncludedScopes();
  void candidatePlanMembershipReopensForNewGenerationWithoutRewritingHistory();
  void frontierRowsCascadeWithTheirSession();
  void leaseAndJournalCheckpointRollbackTogether();
  void interruptedLeasesRecoverToPending();
  void interruptedRecoveryUsesSessionScopedLeaseIndexesAndPreservesPeerFrontiers();
  void abandonedDirectoryLeaseRepeatsExactlyOnceAfterRecovery();
  void directoryEnumerationRequiresLeaseAndCommitsAtomically();
  void wideDirectoryEnumerationBatchesChildrenWithoutLosingCounts();
  void compactDiscoveryReconstructsUnicodeAndCaseDistinctLeafPaths();
  void compactJournalOwnerLookupUsesIndexedLeafAndLegacyPredicates();
  void compactPromotionDeduplicatesByDirectoryAndLeafKey();
  void retiredSessionCannotChangeState();
  void streamedDirectoryChunksStayHiddenAndRecoverWithoutResidue();
  void streamedFilePrefixCanBeCompletedBeforeDirectoryEnumerationFinishes();
  void streamedEnumerationCrashReplaysWithoutDirectoryOrFileOmission();
  void candidateCompletionCrashRollsBackFileAndDirectoryStateTogether();
  void boundedCompletionQueuePropagatesDeepAncestors();
  void boundedCompletionQueueUsesChildStateRangeForWideCompletedParent();
  void candidateCompletionTouchesOnlyAffectedDirectoriesAndRepairsCounters();
  void candidateCompletionReportsBoundedPerScopeDeltas();
  void repairSkipsWaitingParentsAndWakesAfterChildCompletion();
  void candidateCompletionDoesNotCompleteLeasedDirectoryWithRemainingSpool();
  void candidateCompletionUsesBoundedAffectedDirectoryPlans();
  void candidateCompletionRemainsBoundedInsideLargeDirectory();
  void completionQueueBlocksFinalizationAndPruning();
  void directoryIssueWriteFailureRollsBackTerminalDirectoryState();
  void directoryIssueRecoveryRequeuesBoundedAndResolvesOnEnumeration();
  void directoryIssueRecoveryKeepsUnsafeReasonAndTripsScopeCircuit();
  void directoryIssueRecoverySkipsProtectedRowsBeforeLimit();
  void directoryIssueManualRetrySupportsSingleAndScopeActions();
  void directoryIssueIdentityReplacementRetiresDescendants();
  void vanishedLeasedDirectoryRetiresWithoutIssueAndSessionCompletes();
  void vanishedRetirementRejectsNonAuthoritativeDetails();
  void replacedLeasedDirectoryRequeuesUnderNewIdentityWithoutIssue();
  void recoveryDropsMissingIssueFilesAndRejectedFrontier();
  void recoveryClearsPartialEnumerationRowForMissingIssue();
  void recoveryDoesNotMarkMissingWhenScopeRootReplaced();
  void recoveryRotatesBatchesWithoutStarvation();
  void recoveryDropsAndRequeuesReplacedDirectory();
  void recoveryResolvesOrphanOnlyAfterScopeWalkSettles();
  void recoveryPreservesHistoricalIssuesAfterRetirement_data();
  void recoveryPreservesHistoricalIssuesAfterRetirement();
  void recoveryNormalizesDriftedOrdinalsAndRemovedScopes();
  void rejectedDirectoryKeepsCoveragePartialAndRemainsTerminal();
  void partialEnumerationWarningPreservesSiblingWorkWithoutRetry();
  void traversalFailureRetriesWithoutIssueThenArchivesAfterBudget();
  void traversalRetryWaitsForDependentsThenRewalksWithoutDuplicates();
  void traversalRetryOfVanishedDirectoryDropsItWithoutIssue();
  void traversalRetryMarkerIsRequeuedByInterruptedWorkRecovery();
  void incompleteTraversalLocationRestartPreservesUnrelatedScopeAndResolves();
  void incompleteTraversalLocationRestartRejectsLeasesSharedVolumeAndOverlap();
  void incompleteTraversalLocationRestartRejectsStaleIdentityAndMissingVolume();
  void pendingFileCapStopsNewDirectoryLeases();
  void activeCandidateCountsExcludeSpoolAndDeferredVolumes();
  void successorWorkReturnsUnavailableForMissingOrStaleCounterMarker();
  void successorWorkIgnoresSpoolOnDeferredVolume();
  void successorWorkReturnsUnknownAfterDeferredSpoolPrefix();
  void successorWorkShortCircuitsSpoolWhenEligiblePendingExists();
  void activeCandidateCountersTrackPostInitializationTransitions();
  void candidateMembershipCheckIsIdempotentAndTransactional();
  void finishFileCandidatesSinglePassMembershipEnforcesOwnershipIdempotencyAndStaleIdentity();
  void activeCandidateCountersSurviveDirectoryCascadeOnSharedVolume();
  void preparedLeaseTargetAccountsForHeadAndSpool();
  void leaseMaterializesOnlySelectedCandidatesAcrossVolumes();
  void leaseHydratesCheckedGenerationHintsForCompactAndJournalCandidates();
  void deferredFilesPromoteWithoutExceedingPendingCap();
  void promoteDeferredFileCandidatesSeedsUninitializedSpoolCountersAndRebindsCloudWork();
  void deferredPromotionUsesVolumeIndexedDirectorySeekPlan();
  void deferredPromotionSkipsCompletedDirectoriesBeforeLimit();
  void deferredPromotionReconcilesCrossTableDuplicateCounters();
  void deferredPromotionUsesIdentityIndexesWithLargeHistory();
  void journalPageAdvancesCheckpointOnlyWithHandledRows();
  void journalDuplicateOrEmptyEnqueuePreservesCompletedSnapshot();
  void journalQueuePageSelectionIsBoundedAndUsnScoped();
  void journalQueuePageSelectionRejectsOversizedIntervals();
  void journalQueueDescriptorLoaderIsBoundedAndStateExplicit();
  void journalPageUsesHalfOpenUsnBoundary();
  void journalMaterializationWitnessSchemaDefaultsAndFreshReservation();
  void journalMaterializationAdmissionInvalidatesProofAndRejectsClosedPlan();
  void journalMaterializationWitnessFreezesIdentityAndCursor();
  void journalMaterializationAllowsProvisionalZeroFenceSnapshot();
  void journalMaterializationWitnessClosesPlanBeforeAppliedCursor();
  void journalMaterializationWitnessRejectsPendingOutsideCapturedInterval();
  void journalMaterializationRejectsUnownedPageAndRollsBack();
  void journalMaterializationOwnedValidationDistinguishesCandidateKinds();
  void returnLeasedFileJobsCanComposeInCallerTransaction();
  void preparedStageRunMarkerIsAtomicWithExactFileLease();
  void journalMaterializationWitnessRetiresAcrossRestarts();
  void journalMaterializationRejectsMalformedPersistedWitness();
  void journalMaterializationPruningIsBoundedAndPendingSafe();
  void journalCandidateLaneAdmitsIdempotentlyAndFindsPersistedEvent();
  void journalCandidateLaneLeasesReturnsAndFinishesExactOwner();
  void journalCandidateLaneRejectsActiveNormalOwnerOnPendingReplay();
  void journalCandidateLaneRecoversLeasesAndRejectsConflicts();
  void journalQueuePruningIsBoundedAndNeverTouchesPendingRows();
  void cacheValidationRequeueLeasesSettleAndRetryAcrossOperations();
  void supersededSessionLifecycleRetiresFrontierAndKeepsCanonicalState();
  void completedSupersededSessionRetainsCoverageWhileFrontierIsCollected();
  void supersededSessionGarbageCollectionResumesAfterReopen();
  void supersededSessionGarbageCollectionHonorsLeasesAndWalCap();
  void supersededSessionGarbageCollectionPreservesUnresolvedIssueHistory();
  void baselineIgnoresSupersededIssuesOutsideIncludedContract();
  void supersededSessionGarbageCollectionRemovesActiveCandidateCounters();
  void rollingStoragePressureReliefCheckpointsThenRunsOneBoundedGcPage();
  void supersededSessionMetadataRetirementSharesWalBudget();
  void supersededSessionGcLongPathIndexFanoutStaysWithinWalBudget();
  void compactSessionGcAdmission_data();
  void compactSessionGcAdmission();
  void supersededSessionGcExaminesDirectoryPagesAndSkipsBlockedSession();
  void supersededSessionGcDrainsJournalChildrenAndRepairsLatePhases();
  void supersededSessionGcRepairsCompletionQueueAfterRestart_data();
  void supersededSessionGcRepairsCompletionQueueAfterRestart();
  void supersededSessionGcAuditsMetadataBeyondFirstPage();
  void supersededSessionGcSkipsLeasedOldestAndRollsBackContinuation();
  void supersededSessionGcAtomicBoundaryResumesRemainingPhases_data();
  void supersededSessionGcAtomicBoundaryResumesRemainingPhases();
  void completedSessionGcIsBoundedAndPreservesActiveOwnership();
  void tenSupersededConfigurationsKeepOneResumableSession();
  void transactionAwareJournalPageRollsBackWithSiblingMutations();
  void fallbackRestartRetiresQueueWithoutAdvancingCursor();
  void subtreeRestartPreservesUnrelatedFrontierAndCursor();
  void completedJournalFrontierPrunesWithoutDroppingCheckpoint();
  void includedScopeReconciliationPreservesUnaffectedFrontier();
  void exclusionAddRetiresPendingSubtreeWork();
  void exclusionAddClosesIssuesUnderNonAsciiCapitalFolder();
  void locatorOnlyExclusionAddKeepsResumableSession();
  void exclusionAddOfIssueFolderKeepsExactCandidatePlan();
  void exclusionInsertionRemapsRetainedOrdinalWithoutBlockingResume();
  void invalidatedPartialCandidatePlanClosureSkipsFenceProbesAndRewrite();
  void swallowedChildExclusionMergesInPlaceWithoutReseedOrBaselineReset();
  void exclusionAddSkipsFrontierOrdinalRewriteAndPagesCancellably();
  void exclusionAddClosesNonAsciiIssuesCaseBlind();
  void exclusionAddPrunesCachedRowsCaseBlindWithoutTouchingStage();
  void exclusionAddDebitsCheckedAndMultiSpellingMembershipAndBlocksRecoveryResurrection();
  void excludedWorkRepairIsBoundedIdempotentAndPreservesIssueHistory();
  void excludedWorkRepairUsesIndexedCacheKeyLanes();
  void excludedWorkRepairUsesBoundedCanonicalDirectoryRanges();
  void excludedWorkRepairLeafPageAvoidsDepthSortAndPreservesParentSemantics();
  void excludedWorkRepairResolvesCurrentConfigurationSession();
  void excludedWorkRepairRejectsContractMismatchAndAmbiguousSession();
  void configurationClassificationDistinguishesResumeAndAffectedRestart();
  void configurationDigestIncludesIntrinsicPolicyVersion();
  void storageReserveCalculationCannotOverflow();
  void configurableStorageReserveClampsAndBoundsOverflow();
  void rollingSlotAdmissionUsesConservativeBoundedPrediction();
  void rollingSlotAdmissionSaturatesAndEnforcesMemoryBudget();
  void walSizeInspectionFailsClosedForInvalidSidecars();
  void rollingPrecommitCheckpointsBeforePredictedWarning();
  void rollingPrecommitRejectsPinnedWalReader();
  void rollingPrecommitTreatsSharedCacheTableLockAsReaderContention();
  void completionRequiresJournalFenceCatchup();
  void nonJournalCompletionRequiresUninterruptedConsistencyPass();
  void interruptedNonJournalConsistencyPassRestartsAtRoot();
  void intentionalRestartRecoveryPreservesDistinctMembership();
  void admittedNonJournalFrontierStillRebasesAfterFreshRootShape();
  void mixedFreshRestartAndAdmittedVolumeRebasesTogether();
  void mixedJournalRecoveryPreservesJournalPlanAndRestartsOnlyFallbackVolume();
  void fallbackMarkerAndAdmissionHistoryDoNotBlockBaseline();
  void recoveryPreservesCandidateCountAndSeedsLegacyLowerBound();
  void recoveryReopensCandidatePlanAfterNonJournalFrontierRebuild();
  void baselineRequiresVolumeStateForEveryEnabledRoot();
  void mediaModeTransitionPreservesNarrowingAndReseedsWidening();
  void mediaModeWideningRetiresOldFrontierAndDeduplicatesCurrentGeneration();
  void progressReportsBoundedScopeAndVolumeAggregates();
  void slowVolumeDeferralPersistsAndRetriesWithoutDroppingWork();
  void cloudFilePostponementPreservesWorkBackoffAndRejectsLateAttempts();
  void cloudDirectoryPostponementPreservesCommittedChildrenAcrossRecovery();
  void deferredVolumeIsExcludedFromDurableAdmission();
  void sparseDirectoryLeasesRotateDurablyAcrossVolumes();
  void singleFileLeasesDoNotStarveLaterVolumes();
  void imbalancedFileAdmissionBalancesBoundedLeaseRounds();
  void softLanesShareTheGlobalCandidateCap();
  void supersededSessionGcRangeDeletePreservesBoundariesAndActiveRows();
  void rollingStoragePressureReliefReclaimsMultipleFreelistPages();
  void successfulFilePruneSupportsExpandedPageAndPreservesDefaults();
  void boundedSpoolCountersTrackInsertPromoteDeleteAndDirectoryCascade();
  void prefetchDirectoryLeaseEnforcesSpoolWatermarksAndPerVolumeSoftCap();
  void compactCandidateMembershipNormalizesPrefixesAndSupportsScopeRestartAndGc();
  void compactFileSpoolWithoutRowidEnforcesPlansAndCascade();
};

void DurableScanStateTests::successfulFilePruneEligibility_data()
{
  QTest::addColumn<QString>("guard");
  for (const char* guard : {"eligible-compact", "eligible-legacy-row", "parent-pending", "parent-leased",
       "parent-rejected", "pending-file", "leased-file", "rejected-file", "legacy-session",
       "invalid-checked-count", "generation-mismatch", "unchecked-membership", "spool",
       "cloud-file", "cloud-directory", "journal-replay"})
    QTest::newRow(guard) << QString::fromLatin1(guard);
}

void DurableScanStateTests::successfulFilePruneEligibility()
{
  QFETCH(QString, guard);
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  auto& database = fixture.database();
  const qint64 session = seedSession(database);
  QVERIFY(session > 0 && seedIncludedScope(database, session) && seedVolumeAndDirectory(database, session));
  const qint64 directory = scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_dirs SET state=3,pending_file_jobs=0")));
  QVERIFY(exec(database, QStringLiteral(
    "UPDATE scan_discovery_sessions SET candidate_count_valid=1,unique_checked_count_valid=1,"
    "discovered_candidates=1,unique_checked_count=1")));
  const QString leaf = QStringLiteral("pruned.jpg");
  const auto key = dedup::binaryPathKeyForDatabase(QStringView(QStringLiteral("C:/scope/pruned.jpg")));
  QVERIFY(key.has_value());
  QByteArray leafKey("LK\1", 3);
  leafKey.append(reinterpret_cast<const char*>(leaf.utf16()), leaf.size() * 2);
  QSqlQuery file(database);
  QVERIFY(file.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files(session_id,directory_id,relative_path,path_key,leaf_name,leaf_key,"
    "volume_serial,file_id,parent_volume_serial,parent_file_id,state,created_ms,updated_ms) "
    "VALUES(?,?,?,?,?,?,zeroblob(8),zeroblob(16),zeroblob(8),zeroblob(16),2,100,100)")));
  const bool compact = guard != QStringLiteral("eligible-legacy-row");
  file.addBindValue(session);
  file.addBindValue(directory);
  file.addBindValue(compact ? QVariant{} : QVariant(leaf));
  file.addBindValue(compact ? QVariant{} : QVariant(*key));
  file.addBindValue(compact ? QVariant(leaf) : QVariant{});
  file.addBindValue(compact ? QVariant(leafKey) : QVariant{});
  QVERIFY2(file.exec(), qPrintable(file.lastError().text()));
  const qint64 fileId = file.lastInsertId().toLongLong();
  file.finish();
  QString membershipError;
  QVERIFY2(
    insertMembershipRow(database, session, *key, 1, 1, &membershipError),
    qPrintable(membershipError));
  if (guard == QStringLiteral("parent-pending") || guard == QStringLiteral("parent-leased"))
    QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_dirs SET state=%1,"
      "lease_token=CASE WHEN %1=1 THEN zeroblob(16) ELSE NULL END")
      .arg(guard.endsWith(QStringLiteral("leased")) ? 1 : 0)));
  else if (guard == QStringLiteral("parent-rejected"))
    QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_dirs SET error='incomplete'")));
  else if (guard == QStringLiteral("pending-file") || guard == QStringLiteral("leased-file")
           || guard == QStringLiteral("rejected-file"))
    QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_files SET state=%1")
      .arg(guard.startsWith(QStringLiteral("pending")) ? 0 : guard.startsWith(QStringLiteral("leased")) ? 1 : 3)));
  else if (guard == QStringLiteral("legacy-session"))
    QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_sessions SET candidate_count_valid=0")));
  else if (guard == QStringLiteral("invalid-checked-count"))
    QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_sessions SET unique_checked_count_valid=0")));
  else if (guard == QStringLiteral("unchecked-membership"))
    QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_candidate_membership SET checked_generation=0")));
  else if (guard == QStringLiteral("spool"))
    QVERIFY(exec(database, QStringLiteral(
      "INSERT INTO scan_discovery_file_spool(session_id,directory_id,entry_kind,entry_key,relative_path,"
      "volume_serial,file_id,parent_volume_serial,parent_file_id,created_ms,updated_ms) "
      "VALUES(%1,%2,1,X'01','pending.jpg',zeroblob(8),zeroblob(16),zeroblob(8),zeroblob(16),100,100)")
      .arg(session).arg(directory)));
  else if (guard.startsWith(QStringLiteral("cloud-")))
  {
    const bool isDirectory = guard.endsWith(QStringLiteral("directory"));
    QVERIFY(exec(database, QStringLiteral(
      "INSERT INTO scan_discovery_cloud_work(session_id,work_kind,work_id,%1,scope_ordinal,"
      "directory_path_key,generation,physical_file_id,attempt_token) "
      "VALUES(%2,%3,%4,%4,0,X'00',1,zeroblob(16),X'01')")
      .arg(isDirectory ? QStringLiteral("directory_id") : QStringLiteral("file_id"))
      .arg(session).arg(isDirectory ? 1 : 0).arg(isDirectory ? directory : fileId)));
  }
  else if (guard == QStringLiteral("journal-replay"))
  {
    QVERIFY(exec(database, QStringLiteral(
      "INSERT INTO scan_discovery_journal_materialization_witness(session_id,volume_key,generation,"
      "authorization_epoch,configuration_digest,volume_serial,journal_id,fixed_fence_usn,"
      "materialized_cursor_usn,created_ms,updated_ms) "
      "SELECT session_id,volume_key,1,1,X'01',volume_serial,journal_id,20,10,100,100 "
      "FROM scan_discovery_volumes")));
    QVERIFY(exec(database, QStringLiteral(
      "INSERT INTO scan_discovery_journal_materialization_dispositions(session_id,volume_key,queue_id,"
      "usn,path_key,operation,disposition,candidate_id,candidate_kind,created_ms,updated_ms) "
      "SELECT session_id,volume_key,1,10,X'01',0,0,%1,0,100,100 FROM scan_discovery_volumes").arg(fileId)));
  }
  QString error;
  dedup::SuccessfulFilePruneCursor cursor;
  const auto page = dedup::DurableScanState::pruneSuccessfulFileWorkPage(
    database, session, guard == QStringLiteral("generation-mismatch") ? 2 : 1,
    directory, cursor, &error);
  QVERIFY2(page.has_value(), qPrintable(error));
  const bool accepted = guard.startsWith(QStringLiteral("eligible-"));
  QCOMPARE(page->rowsRemoved, qint64{accepted ? 1 : 0});
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files")), qint64{accepted ? 0 : 1});
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs")), qint64{1});
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_candidate_membership")), qint64{1});
  QCOMPARE(scalar(database, QStringLiteral("SELECT unique_checked_count FROM scan_discovery_sessions")), qint64{1});
  QCOMPARE(scalar(database, QStringLiteral("SELECT discovered_candidates FROM scan_discovery_sessions")), qint64{1});
}

void DurableScanStateTests::successfulFilePruneAdvancesProtectedPagesAndRollsBackCursor()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  auto& database = fixture.database();
  const qint64 session = seedSession(database);
  QVERIFY(session > 0 && seedIncludedScope(database, session) && seedVolumeAndDirectory(database, session));
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_dirs SET state=3,error='retained issue'")));
  for (int index = 0; index < 35; ++index)
    QVERIFY(insertFrontierDirectory(database, session, QStringLiteral("blocked-%1").arg(index),
      QByteArray::number(index), 3, QStringLiteral("retained issue")) > 0);
  const qint64 directory = insertFrontierDirectory(database, session, QStringLiteral("ready"),
    QByteArrayLiteral("ready-directory"), 3);
  QVERIFY(directory > 0);
  QVERIFY(exec(database, QStringLiteral(
    "UPDATE scan_discovery_sessions SET candidate_count_valid=1,unique_checked_count_valid=1,"
    "discovered_candidates=130,unique_checked_count=1")));
  QVERIFY(exec(database, QStringLiteral(
    "WITH RECURSIVE n(x) AS(SELECT 1 UNION ALL SELECT x+1 FROM n WHERE x<130) "
    "INSERT INTO scan_discovery_files(session_id,directory_id,relative_path,path_key,volume_serial,"
    "file_id,state,created_ms,updated_ms) SELECT %1,%2,printf('file-%d.jpg',x),"
    "CAST(printf('key-%d',x) AS BLOB),zeroblob(8),randomblob(16),2,100,100 FROM n")
    .arg(session).arg(directory)));
  QVector<QByteArray> uncheckedKeys;
  QVector<QByteArray> checkedKeys;
  for (int x = 1; x <= 130; ++x)
  {
    const QByteArray key = QStringLiteral("key-%1").arg(x).toUtf8();
    if (x == 130)
    {
      checkedKeys.push_back(key);
    }
    else
    {
      uncheckedKeys.push_back(key);
    }
  }
  QString membershipError;
  QVERIFY2(
    dedup::DurableScanState::upsertCandidateMembershipKeys(
      database, session, 1, uncheckedKeys, nullptr, &membershipError, 0, false),
    qPrintable(membershipError));
  QVERIFY2(
    dedup::DurableScanState::upsertCandidateMembershipKeys(
      database, session, 1, checkedKeys, nullptr, &membershipError, 1, false),
    qPrintable(membershipError));
  QVERIFY(exec(database, QStringLiteral(
    "CREATE TEMP TRIGGER prune_abort BEFORE DELETE ON scan_discovery_files "
    "BEGIN SELECT RAISE(ABORT,'prune failpoint'); END")));
  dedup::SuccessfulFilePruneCursor cursor;
  bool sawProtectedProgress = false;
  bool sawAbort = false;
  QString error;
  for (int attempt = 0; attempt < 40 && !sawAbort; ++attempt)
  {
    const auto before = std::tuple{cursor.afterDirectoryId,cursor.directoryId,cursor.afterFileId,cursor.complete};
    const auto page = dedup::DurableScanState::pruneSuccessfulFileWorkPage(database, session, 1, 0, cursor, &error);
    if (!page)
    {
      QVERIFY2(error.contains(QStringLiteral("prune failpoint")), qPrintable(error));
      QVERIFY((std::tuple{cursor.afterDirectoryId,cursor.directoryId,cursor.afterFileId,cursor.complete}) == before);
      sawAbort = true;
      break;
    }
    QVERIFY(page->directoriesExamined <= 32 && page->filesExamined <= 128);
    sawProtectedProgress = sawProtectedProgress || (page->rowsRemoved == 0 && page->moreRemaining
      && (cursor.afterDirectoryId > 0 || cursor.afterFileId > 0));
  }
  QVERIFY(sawProtectedProgress && sawAbort);
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files")), qint64{130});
  QVERIFY(exec(database, QStringLiteral("DROP TRIGGER prune_abort")));
  database.close();
  QVERIFY(database.open());
  QVERIFY(exec(database, QStringLiteral("PRAGMA foreign_keys=ON")));
  cursor = {};
  error.clear();
  qint64 removed = 0;
  for (int attempt = 0; attempt < 40 && !cursor.complete; ++attempt)
  {
    const auto page = dedup::DurableScanState::pruneSuccessfulFileWorkPage(database, session, 1, 0, cursor, &error);
    QVERIFY2(page.has_value(), qPrintable(error));
    QVERIFY(page->directoriesExamined <= 32 && page->filesExamined <= 128);
    removed += page->rowsRemoved;
  }
  QVERIFY(cursor.complete);
  QCOMPARE(removed, qint64{1});
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files")), qint64{129});
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_candidate_membership")), qint64{130});
  QCOMPARE(scalar(database, QStringLiteral("SELECT unique_checked_count FROM scan_discovery_sessions")), qint64{1});
}

void DurableScanStateTests::schemaV7DefinesDurableFrontierWithBinaryKeys()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();

  QCOMPARE(
    scalar(database, QStringLiteral("PRAGMA user_version")),
    qint64{dedup::kCurrentDatabaseSchemaVersion});
  const QStringList expectedTables{
    QStringLiteral("scan_discovery_sessions"),
    QStringLiteral("scan_discovery_scopes"),
    QStringLiteral("scan_discovery_volumes"),
    QStringLiteral("scan_discovery_volume_deferrals"),
    QStringLiteral("scan_discovery_volume_admission"),
    QStringLiteral("scan_discovery_dirs"),
    QStringLiteral("scan_directory_completion_queue"),
    QStringLiteral("scan_directory_issues"),
    QStringLiteral("scan_discovery_files"),
    QStringLiteral("scan_discovery_file_spool"),
    QStringLiteral("scan_discovery_membership_prefixes"),
    QStringLiteral("scan_discovery_candidate_membership"),
    QStringLiteral("scan_change_queue"),
    QStringLiteral("scan_discovery_journal_materialization_witness"),
    QStringLiteral("scan_discovery_journal_materialization_dispositions"),
    QStringLiteral("scan_prepared_stage_run_markers"),
  };
  for (const QString& table : expectedTables)
  {
    QSqlQuery query(database);
    query.prepare(
      QStringLiteral("SELECT COUNT(*) FROM sqlite_schema WHERE type = 'table' AND name = ?"));
    query.addBindValue(table);
    QVERIFY2(query.exec() && query.next(), qPrintable(query.lastError().text()));
    QCOMPARE(query.value(0).toInt(), 1);
  }

  for (const QString& table :
       {QStringLiteral("files"),
        QStringLiteral("scan_stage_files"),
        QStringLiteral("scan_publish_files")})
  {
    QSqlQuery columns(database);
    QVERIFY(columns.exec(QStringLiteral("PRAGMA table_info(%1)").arg(table)));
    bool foundDiscoverySession = false;
    while (columns.next())
    {
      if (columns.value(1).toString() == QStringLiteral("discovery_session_id"))
      {
        foundDiscoverySession = true;
        QCOMPARE(columns.value(2).toString().toUpper(), QStringLiteral("INTEGER"));
        QCOMPARE(columns.value(4).toString(), QStringLiteral("0"));
      }
    }
    QVERIFY2(foundDiscoverySession, qPrintable(table));
  }

  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QSqlQuery invalidKey(database);
  invalidKey.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_volumes("
    "session_id, volume_key, volume_serial, journal_supported, state) "
    "VALUES(?, CAST('text-key' AS TEXT), ?, 0, 0)"));
  invalidKey.addBindValue(sessionId);
  invalidKey.addBindValue(bytes(8, '\x01'));
  QVERIFY(!invalidKey.exec());

  QSqlQuery indexes(database);
  QVERIFY(indexes.exec(QStringLiteral(
    "SELECT name FROM sqlite_schema WHERE type='index' AND name IN("
    "'idx_scan_discovery_dirs_parent_state',"
    "'idx_scan_discovery_dirs_ready_completion',"
    "'idx_scan_discovery_dirs_volume_pending_files_active') ORDER BY name")));
  QStringList indexNames;
  while (indexes.next())
  {
    indexNames.push_back(indexes.value(0).toString());
  }
  QCOMPARE(indexNames.size(), 3);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM sqlite_schema WHERE type='index' "
        "AND name='idx_scan_discovery_dirs_volume_pending_files'")),
    qint64{0});

  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const qint64 otherSessionId = seedSession(database);
  QVERIFY(otherSessionId > sessionId);
  QSqlQuery mismatchedQueue(database);
  mismatchedQueue.prepare(QStringLiteral(
    "INSERT INTO scan_directory_completion_queue(session_id,directory_id,queued_ms) "
    "SELECT ?,id,100 FROM scan_discovery_dirs WHERE session_id=?"));
  mismatchedQueue.bindValue(0, otherSessionId);
  mismatchedQueue.bindValue(1, sessionId);
  QVERIFY(!mismatchedQueue.exec());
}

void DurableScanStateTests::candidatePlanMembershipTracksDeltasAndRejectsPostFenceAdmission()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  const QByteArray firstKey("first");
  const QByteArray secondKey("second");
  const QByteArray activeKey("active");
  const QByteArray spoolKey("spool");
  const QByteArray replacementKey("replacement");
  QString error;
  QVERIFY(database.transaction());
  qint64 inserted = 0;
  QVERIFY2(
    dedup::DurableScanState::registerDiscoveryCandidatePathKeys(
      database, sessionId, {firstKey, firstKey, secondKey}, &inserted, &error),
    qPrintable(error));
  QCOMPARE(inserted, qint64{2});
  qint64 removed = 0;
  QVERIFY2(
    dedup::DurableScanState::removeDiscoveryCandidatePathKeys(
      database, sessionId, {firstKey, firstKey}, &removed, &error),
    qPrintable(error));
  QCOMPARE(removed, qint64{1});
  QVERIFY2(database.commit(), qPrintable(database.lastError().text()));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership WHERE session_id=%1")
        .arg(sessionId)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT discovered_candidates FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{1});

  // The directory frontier is still open, so an add/delete pair before its
  // fence closes cannot claim an exact total yet.
  const auto openPlan = dedup::DurableScanState::closeCandidatePlanIfDiscoverySettled(
    database, sessionId, &error);
  QVERIFY2(openPlan.has_value(), qPrintable(error));
  QVERIFY(!openPlan->discoveredCandidatesExact);
  QCOMPARE(openPlan->discoveredCandidates, qint64{1});

  // Discovery can close while validation still owns active and durable-spool
  // rows. Those rows are already in the session membership ledger and must
  // not keep the user-facing total in the counting state. The completion
  // queue is only a post-enumeration parent-rollup; it must not delay the
  // exact candidate-plan latch while validation drains these rows.
  QVERIFY(database.transaction());
  qint64 lateInserted = 0;
  QVERIFY2(
    dedup::DurableScanState::registerDiscoveryCandidatePathKeys(
      database, sessionId, {activeKey, spoolKey}, &lateInserted, &error),
    qPrintable(error));
  QCOMPARE(lateInserted, qint64{2});
  const qint64 directoryId =
    scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs WHERE session_id=%1")
                     .arg(sessionId));
  QVERIFY(directoryId > 0);
  QSqlQuery active(database);
  QVERIFY(active.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files("
    "session_id,directory_id,relative_path,path_key,volume_serial,file_id,"
    "parent_volume_serial,parent_file_id,media_type,state,created_ms,updated_ms) "
    "VALUES(?,?,?,?,?,?,?, ?,1,0,100,100)")));
  active.addBindValue(sessionId);
  active.addBindValue(directoryId);
  active.addBindValue(QStringLiteral("active.jpg"));
  active.addBindValue(activeKey);
  active.addBindValue(bytes(8, '\x33'));
  active.addBindValue(bytes(16, '\x61'));
  active.addBindValue(bytes(8, '\x33'));
  active.addBindValue(bytes(16, '\x55'));
  QVERIFY2(active.exec(), qPrintable(active.lastError().text()));
  QSqlQuery spool(database);
  QVERIFY(spool.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_file_spool("
    "session_id,directory_id,entry_kind,entry_key,relative_path,volume_serial,file_id,"
    "parent_volume_serial,parent_file_id,media_type,created_ms,updated_ms) "
    "VALUES(?,?,1,?,?,?,?,?,?,1,100,100)")));
  spool.addBindValue(sessionId);
  spool.addBindValue(directoryId);
  spool.addBindValue(spoolKey);
  spool.addBindValue(QStringLiteral("spool.jpg"));
  spool.addBindValue(bytes(8, '\x33'));
  spool.addBindValue(bytes(16, '\x62'));
  spool.addBindValue(bytes(8, '\x33'));
  spool.addBindValue(bytes(16, '\x55'));
  QVERIFY2(spool.exec(), qPrintable(spool.lastError().text()));
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_dirs SET state=2,pending_file_jobs=2"),
    &error));
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_volumes SET state=2,fence_usn=cursor_usn"),
    &error));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "INSERT INTO scan_directory_completion_queue(session_id,directory_id,queued_ms) "
      "VALUES(%1,%2,100)")
      .arg(sessionId)
      .arg(directoryId),
    &error));
  QVERIFY2(database.commit(), qPrintable(database.lastError().text()));
  const auto closedPlan = dedup::DurableScanState::closeCandidatePlanIfDiscoverySettled(
    database, sessionId, &error);
  QVERIFY2(closedPlan.has_value(), qPrintable(error));
  QVERIFY(closedPlan->discoveredCandidatesExact);
  QCOMPARE(closedPlan->discoveredCandidates, qint64{3});

  // Replaying an already-known key after the fence is a no-op and must not
  // reopen the exact plan.
  QVERIFY(database.transaction());
  inserted = -1;
  QVERIFY2(
    dedup::DurableScanState::registerDiscoveryCandidatePathKeys(
      database, sessionId, {secondKey}, &inserted, &error),
    qPrintable(error));
  QCOMPARE(inserted, qint64{0});
  QVERIFY2(database.commit(), qPrintable(database.lastError().text()));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT candidate_plan_state FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{1});

  // A genuinely new key belongs to a new discovery generation.  Reject it
  // instead of silently reopening an exact, already-fenced snapshot.
  QVERIFY(database.transaction());
  inserted = 0;
  QVERIFY(!dedup::DurableScanState::registerDiscoveryCandidatePathKeys(
    database, sessionId, {replacementKey}, &inserted, &error));
  QVERIFY(!error.isEmpty());
  QVERIFY(database.rollback());
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership WHERE session_id=%1")
        .arg(sessionId)),
    qint64{3});

  // A tombstone for a key in the closed generation must not mutate the
  // frozen snapshot.  The caller owns the surrounding journal transaction,
  // so verify that a rejected removal can roll back sibling writes too.
  const qint64 updatedBeforeRejectedRemoval =
    scalar(
      database,
      QStringLiteral("SELECT updated_ms FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId));
  QVERIFY(database.transaction());
  QVERIFY2(
    exec(
      database,
      QStringLiteral("UPDATE scan_discovery_sessions SET updated_ms=updated_ms+1 WHERE id=%1")
        .arg(sessionId),
      &error),
    qPrintable(error));
  removed = -1;
  error.clear();
  QVERIFY(!dedup::DurableScanState::removeDiscoveryCandidatePathKeys(
    database, sessionId, {secondKey}, &removed, &error));
  QCOMPARE(removed, qint64{0});
  QVERIFY(error.contains(QStringLiteral("closed"), Qt::CaseInsensitive));
  QVERIFY(database.rollback());
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT updated_ms FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    updatedBeforeRejectedRemoval);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership WHERE session_id=%1")
        .arg(sessionId)),
    qint64{3});

  // Replaying a tombstone for a key that is not in the current generation is
  // an idempotent no-op, including after the exact-plan fence.
  QVERIFY(database.transaction());
  removed = -1;
  error.clear();
  QVERIFY2(
    dedup::DurableScanState::removeDiscoveryCandidatePathKeys(
      database, sessionId, {QByteArrayLiteral("unknown-after-fence")}, &removed, &error),
    qPrintable(error));
  QCOMPARE(removed, qint64{0});
  QVERIFY2(database.commit(), qPrintable(database.lastError().text()));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT candidate_plan_state FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT candidate_count_valid FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT discovered_candidates FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{3});
}

void DurableScanStateTests::journalSuccessorCopiesOnlyContractAndPreservesClosedSnapshot()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const QByteArray digest(32, '\x41');
  const qint64 completedSessionId = seedSession(database, digest, 5, 7, 700);
  QVERIFY(completedSessionId > 0);
  QVERIFY(seedIncludedScope(database, completedSessionId, QStringLiteral("C:/journal-root")));

  QSqlQuery excluded(database);
  QVERIFY(excluded.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_scopes("
    "session_id,scope_kind,ordinal,locator,path_key,root_volume_serial,root_file_id,"
    "volume_key,enabled) VALUES(?,1,0,?,?,?,?,?,1)")));
  excluded.addBindValue(completedSessionId);
  excluded.addBindValue(QStringLiteral("C:/journal-excluded"));
  excluded.addBindValue(bytes(8, '\x31'));
  excluded.addBindValue(bytes(8, '\x32'));
  excluded.addBindValue(bytes(16, '\x52'));
  excluded.addBindValue(bytes(8, '\x23'));
  QVERIFY2(excluded.exec(), qPrintable(excluded.lastError().text()));

  QSqlQuery volume(database);
  QVERIFY(volume.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_volumes("
    "session_id,volume_key,volume_serial,journal_supported,journal_id,baseline_usn,"
    "cursor_usn,fence_usn,state,error) VALUES(?,?,?,1,?,?,?, ?,3,'')")));
  volume.addBindValue(completedSessionId);
  volume.addBindValue(bytes(8, '\x22'));
  volume.addBindValue(bytes(8, '\x33'));
  volume.addBindValue(bytes(8, '\x44'));
  volume.addBindValue(10);
  volume.addBindValue(20);
  volume.addBindValue(20);
  QVERIFY2(volume.exec(), qPrintable(volume.lastError().text()));

  QString error;
  QVERIFY2(
    exec(
      database,
      QStringLiteral(
        "UPDATE scan_discovery_sessions SET discovered_candidates=123,"
        "candidate_plan_state=1,candidate_count_valid=1 WHERE id=%1")
        .arg(completedSessionId),
      &error),
    qPrintable(error));

  const auto successor = dedup::DurableScanState::createJournalSuccessorSession(
    database, completedSessionId, digest, &error);
  QVERIFY2(successor.has_value(), qPrintable(error));
  QVERIFY(successor->id > completedSessionId);
  QCOMPARE(successor->generation, 8);
  QCOMPARE(successor->state, dedup::DiscoverySessionState::JournalReconciliation);
  QCOMPARE(successor->coverage, dedup::DiscoveryCoverageState::Partial);
  QCOMPARE(successor->candidatePlanState, dedup::DiscoveryCandidatePlanState::Open);
  QVERIFY(successor->candidateCountValid);
  QCOMPARE(successor->discoveredCandidates, qint64{0});

  // The completed snapshot is immutable and remains the newest session until
  // the caller deliberately promotes the returned successor in its operation
  // descriptor.  No old membership/frontier/cache rows are copied or changed.
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT generation FROM scan_discovery_sessions WHERE id=%1")
        .arg(completedSessionId)),
    qint64{7});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT candidate_plan_state FROM scan_discovery_sessions WHERE id=%1")
        .arg(completedSessionId)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT discovered_candidates FROM scan_discovery_sessions WHERE id=%1")
        .arg(completedSessionId)),
    qint64{123});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_scopes WHERE session_id=%1")
        .arg(successor->id)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_volumes WHERE session_id=%1")
        .arg(successor->id)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership WHERE session_id=%1")
        .arg(successor->id)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1")
        .arg(successor->id)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1")
        .arg(successor->id)),
    qint64{0});

  QSqlQuery copiedVolume(database);
  QVERIFY(copiedVolume.prepare(QStringLiteral(
    "SELECT volume_serial,journal_id,baseline_usn,cursor_usn,fence_usn,state "
    "FROM scan_discovery_volumes WHERE session_id=?")));
  copiedVolume.bindValue(0, successor->id);
  QVERIFY2(copiedVolume.exec(), qPrintable(copiedVolume.lastError().text()));
  QVERIFY(copiedVolume.next());
  QCOMPARE(copiedVolume.value(0).toByteArray(), bytes(8, '\x33'));
  QCOMPARE(copiedVolume.value(1).toByteArray(), bytes(8, '\x44'));
  QCOMPARE(copiedVolume.value(2).toLongLong(), qint64{10});
  QCOMPARE(copiedVolume.value(3).toLongLong(), qint64{20});
  QCOMPARE(copiedVolume.value(4).toLongLong(), qint64{20});
  QCOMPARE(copiedVolume.value(5).toInt(), 3);

  // A second callback for the old completed session is stale and must not
  // create another compatible successor.
  error.clear();
  QVERIFY(!dedup::DurableScanState::createJournalSuccessorSession(
    database, completedSessionId, digest, &error));
  QVERIFY(error.contains(QStringLiteral("newer"), Qt::CaseInsensitive));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_sessions "
        "WHERE configuration_digest=X'%1'")
        .arg(QString::fromLatin1(digest.toHex()))),
    qint64{2});

  // An unfinished session cannot be forked even when its digest is valid.
  const QByteArray unfinishedDigest(32, '\x42');
  const qint64 unfinishedSessionId = seedSession(database, unfinishedDigest, 0, 3, 300);
  QVERIFY(unfinishedSessionId > 0);
  error.clear();
  QVERIFY(!dedup::DurableScanState::createJournalSuccessorSession(
    database, unfinishedSessionId, unfinishedDigest, &error));
  QVERIFY(error.contains(QStringLiteral("complete"), Qt::CaseInsensitive));
}

void DurableScanStateTests::journalSuccessorInstallsCapturedFencesAtomically()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const QByteArray digest(32, '\x71');
  const QByteArray volumeKey = bytes(8, '\x72');
  const qint64 completedSessionId = seedSession(database, digest, 5, 7, 700);
  QVERIFY(completedSessionId > 0);
  QVERIFY(seedIncludedScope(database, completedSessionId, QStringLiteral("C:/journal-root")));

  QSqlQuery volume(database);
  QVERIFY(volume.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_volumes("
    "session_id,volume_key,volume_serial,journal_supported,journal_id,baseline_usn,"
    "cursor_usn,fence_usn,state,error) VALUES(?,?,?,1,?,?,?, ?,3,'')")));
  volume.addBindValue(completedSessionId);
  volume.addBindValue(volumeKey);
  volume.addBindValue(bytes(8, '\x73'));
  volume.addBindValue(bytes(8, '\x74'));
  volume.addBindValue(100);
  volume.addBindValue(300);
  volume.addBindValue(300);
  QVERIFY2(volume.exec(), qPrintable(volume.lastError().text()));

  QString error;
  QVERIFY2(
    exec(
      database,
      QStringLiteral(
        "UPDATE scan_discovery_sessions SET discovered_candidates=123,"
        "candidate_plan_state=1,candidate_count_valid=1 WHERE id=%1")
        .arg(completedSessionId),
      &error),
    qPrintable(error));

  const auto sessionCount = [&]() {
    return scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_sessions"));
  };
  const auto oldPlanState = [&]() {
    return scalar(
      database,
      QStringLiteral(
        "SELECT candidate_plan_state FROM scan_discovery_sessions WHERE id=%1")
        .arg(completedSessionId));
  };
  QCOMPARE(sessionCount(), qint64{1});
  QCOMPARE(oldPlanState(), qint64{1});

  // A fence behind the copied cursor must fail before commit and leave no
  // partially-created successor or mutation of the completed snapshot.
  QHash<QByteArray, qint64> regressingFence;
  regressingFence.insert(volumeKey, 299);
  error.clear();
  QVERIFY(!dedup::DurableScanState::createJournalSuccessorSession(
    database, completedSessionId, digest, &error, regressingFence));
  QVERIFY(error.contains(QStringLiteral("regress"), Qt::CaseInsensitive));
  QCOMPARE(sessionCount(), qint64{1});
  QCOMPARE(oldPlanState(), qint64{1});

  // A fence for a volume outside the copied contract must also roll back the
  // INSERT and scope copy rather than leaving an unusable newer generation.
  QHash<QByteArray, qint64> unknownFence;
  unknownFence.insert(bytes(8, '\x75'), 400);
  error.clear();
  QVERIFY(!dedup::DurableScanState::createJournalSuccessorSession(
    database, completedSessionId, digest, &error, unknownFence));
  QVERIFY(error.contains(QStringLiteral("copied"), Qt::CaseInsensitive));
  QCOMPARE(sessionCount(), qint64{1});
  QCOMPARE(oldPlanState(), qint64{1});

  // A valid captured J1 is installed with the copied cursor in the same
  // transaction.  The successor therefore opens a real 300->400 interval
  // without ever exposing a cursor/fence mismatch.
  QHash<QByteArray, qint64> capturedFence;
  capturedFence.insert(volumeKey, 400);
  error.clear();
  const auto successor = dedup::DurableScanState::createJournalSuccessorSession(
    database, completedSessionId, digest, &error, capturedFence);
  QVERIFY2(successor.has_value(), qPrintable(error));
  QCOMPARE(sessionCount(), qint64{2});
  QCOMPARE(oldPlanState(), qint64{1});

  QSqlQuery copiedVolume(database);
  QVERIFY(copiedVolume.prepare(QStringLiteral(
    "SELECT cursor_usn,fence_usn,state FROM scan_discovery_volumes "
    "WHERE session_id=? AND volume_key=?")));
  copiedVolume.bindValue(0, successor->id);
  copiedVolume.bindValue(1, volumeKey);
  QVERIFY2(copiedVolume.exec(), qPrintable(copiedVolume.lastError().text()));
  QVERIFY(copiedVolume.next());
  QCOMPARE(copiedVolume.value(0).toLongLong(), qint64{300});
  QCOMPARE(copiedVolume.value(1).toLongLong(), qint64{400});
  QCOMPARE(copiedVolume.value(2).toInt(), 2);
  QVERIFY(!copiedVolume.next());
}

void DurableScanStateTests::candidatePlanMembershipPublishesFullEnvelopeInBatches()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);

  QVector<QByteArray> keys;
  keys.reserve(4'098);
  for (int index = 4'095; index >= 0; --index)
  {
    keys.push_back(QByteArrayLiteral("candidate-")
                   + QByteArray::number(index).rightJustified(5, '0'));
  }
  keys.push_back(keys.at(17));
  keys.push_back(keys.at(2'048));

  QString error;
  QVERIFY(database.transaction());
  qint64 inserted = 0;
  QVERIFY2(
    dedup::DurableScanState::registerDiscoveryCandidatePathKeys(
      database, sessionId, keys, &inserted, &error),
    qPrintable(error));
  QCOMPARE(inserted, qint64{4'096});
  QVERIFY2(database.commit(), qPrintable(database.lastError().text()));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership WHERE session_id=%1")
        .arg(sessionId)),
    qint64{4'096});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT discovered_candidates FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{4'096});

  // Replaying the same full envelope in a different order is a true no-op;
  // the batched conflict path must not inflate the durable exact-total ledger.
  std::reverse(keys.begin(), keys.end());
  QVERIFY(database.transaction());
  inserted = -1;
  QVERIFY2(
    dedup::DurableScanState::registerDiscoveryCandidatePathKeys(
      database, sessionId, keys, &inserted, &error),
    qPrintable(error));
  QCOMPARE(inserted, qint64{0});
  QVERIFY2(database.commit(), qPrintable(database.lastError().text()));
}

void DurableScanStateTests::journalSuccessorAcceptsCompletedLegacyInvalidPlanWithoutMutatingOldSnapshot()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const QByteArray digest(32, '\x61');
  const qint64 completedSessionId = seedSession(database, digest, 5, 11, 1'100);
  QVERIFY(completedSessionId > 0);
  QVERIFY(seedIncludedScope(database, completedSessionId, QStringLiteral("C:/legacy-root")));
  QVERIFY(seedVolumeAndDirectory(database, completedSessionId));

  QString error;
  QVERIFY2(
    exec(
      database,
      QStringLiteral(
        "UPDATE scan_discovery_volumes SET state=3,cursor_usn=20,fence_usn=20 "
        "WHERE session_id=%1")
        .arg(completedSessionId),
      &error),
    qPrintable(error));

  const QByteArray legacyKey("legacy-generation-zero");
  QVERIFY2(
    insertMembershipRow(database, completedSessionId, legacyKey, 0, std::nullopt, &error),
    qPrintable(error));
  QVERIFY2(
    exec(
      database,
      QStringLiteral(
        "UPDATE scan_discovery_sessions SET discovered_candidates=77,"
        "candidate_plan_state=2,candidate_count_valid=0 WHERE id=%1")
        .arg(completedSessionId),
      &error),
    qPrintable(error));

  const auto successor = dedup::DurableScanState::createJournalSuccessorSession(
    database, completedSessionId, digest, &error);
  QVERIFY2(successor.has_value(), qPrintable(error));
  QVERIFY(successor->id > completedSessionId);
  QCOMPARE(successor->generation, 12);
  QCOMPARE(successor->state, dedup::DiscoverySessionState::JournalReconciliation);
  QCOMPARE(successor->coverage, dedup::DiscoveryCoverageState::Partial);
  QCOMPARE(successor->candidatePlanState, dedup::DiscoveryCandidatePlanState::Open);
  QVERIFY(successor->candidateCountValid);
  QCOMPARE(successor->discoveredCandidates, qint64{0});

  // The legacy lower bound and unknown-generation membership are immutable;
  // only the bounded scope/volume contract is copied into the new journal
  // generation.
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT generation FROM scan_discovery_sessions WHERE id=%1")
        .arg(completedSessionId)),
    qint64{11});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT discovered_candidates FROM scan_discovery_sessions WHERE id=%1")
        .arg(completedSessionId)),
    qint64{77});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT candidate_plan_state FROM scan_discovery_sessions WHERE id=%1")
        .arg(completedSessionId)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT candidate_count_valid FROM scan_discovery_sessions WHERE id=%1")
        .arg(completedSessionId)),
    qint64{0});
  const auto legacyMemberGen = dedup::DurableScanState::lookupCandidateMembershipPlanGeneration(
    database, completedSessionId, legacyKey, &error);
  QVERIFY2(legacyMemberGen.has_value(), qPrintable(error));
  QCOMPARE(*legacyMemberGen, 0);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership WHERE session_id=%1")
        .arg(successor->id)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_scopes WHERE session_id=%1")
        .arg(successor->id)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_volumes WHERE session_id=%1")
        .arg(successor->id)),
    qint64{1});

  struct InvalidCombination final
  {
    char digestByte;
    int planState;
    int countValid;
  };
  const std::array<InvalidCombination, 3> invalidCombinations{
    InvalidCombination{'b', 0, 1}, // Open + valid
    InvalidCombination{'c', 1, 0}, // Closed + invalid
    InvalidCombination{'d', 2, 1}, // Partial + valid
  };
  int generation = 20;
  for (const InvalidCombination combination : invalidCombinations)
  {
    const QByteArray invalidDigest(32, combination.digestByte);
    const qint64 invalidSessionId =
      seedSession(database, invalidDigest, 5, generation, 2'000 + generation);
    ++generation;
    QVERIFY(invalidSessionId > 0);
    QVERIFY(seedIncludedScope(database, invalidSessionId));
    QVERIFY(seedVolumeAndDirectory(database, invalidSessionId));
    QVERIFY2(
      exec(
        database,
        QStringLiteral(
          "UPDATE scan_discovery_sessions SET candidate_plan_state=%1,"
          "candidate_count_valid=%2 WHERE id=%3")
          .arg(combination.planState)
          .arg(combination.countValid)
          .arg(invalidSessionId),
        &error),
      qPrintable(error));
    error.clear();
    QVERIFY(!dedup::DurableScanState::createJournalSuccessorSession(
      database, invalidSessionId, invalidDigest, &error));
    QVERIFY2(
      error.contains(QStringLiteral("closed or invalidated"), Qt::CaseInsensitive),
      qPrintable(error));
  }
}

void DurableScanStateTests::candidatePlanClosureDoesNotTouchCompletedFilesBeforeFence()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  // The closure poll runs while the included directory producer is still
  // active.  Make the completed-file table unavailable so this regression
  // fails if the poll performs the old lower-bound COUNT(*) before checking
  // the discovery fence.  The fence itself only needs the directory,
  // volume, scope, change, and deferral tables.
  QString error;
  QVERIFY2(
    exec(database, QStringLiteral("DROP TABLE scan_discovery_files"), &error),
    qPrintable(error));

  const auto openPlan = dedup::DurableScanState::closeCandidatePlanIfDiscoverySettled(
    database, sessionId, &error);
  QVERIFY2(openPlan.has_value(), qPrintable(error));
  QVERIFY(!openPlan->discoveredCandidatesExact);
  QCOMPARE(openPlan->candidatePlanState, dedup::DiscoveryCandidatePlanState::Open);
}

void DurableScanStateTests::fallbackTraversalBarrierClosesPlanWithPendingValidationRows()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  const QByteArray firstKey("fallback-first");
  const QByteArray secondKey("fallback-second");
  QString error;
  QVERIFY(database.transaction());
  qint64 inserted = 0;
  QVERIFY2(
    dedup::DurableScanState::registerDiscoveryCandidatePathKeys(
      database, sessionId, {firstKey, secondKey}, &inserted, &error),
    qPrintable(error));
  QCOMPARE(inserted, qint64{2});

  const qint64 directoryId =
    scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs WHERE session_id=%1")
                     .arg(sessionId));
  QVERIFY(directoryId > 0);
  QSqlQuery pending(database);
  QVERIFY(pending.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files("
    "session_id,directory_id,relative_path,path_key,volume_serial,file_id,"
    "parent_volume_serial,parent_file_id,media_type,state,created_ms,updated_ms) "
    "VALUES(?,?,?,?,?,?,?, ?,1,0,100,100)")));
  pending.addBindValue(sessionId);
  pending.addBindValue(directoryId);
  pending.addBindValue(QStringLiteral("fallback-first.jpg"));
  pending.addBindValue(firstKey);
  pending.addBindValue(bytes(8, '\x33'));
  pending.addBindValue(bytes(16, '\x61'));
  pending.addBindValue(bytes(8, '\x33'));
  pending.addBindValue(bytes(16, '\x55'));
  QVERIFY2(pending.exec(), qPrintable(pending.lastError().text()));
  pending.finish();
  pending.bindValue(2, QStringLiteral("fallback-second.jpg"));
  pending.bindValue(3, secondKey);
  pending.bindValue(5, bytes(16, '\x62'));
  QVERIFY2(pending.exec(), qPrintable(pending.lastError().text()));
  pending.finish();

  // The non-journal fallback traversal has joined all directory enumeration,
  // while validation still owns pending file rows.  The traversal barrier is
  // sufficient to close the session-wide plan and must not wait for those
  // already-counted rows to be validated.
  QVERIFY2(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_sessions SET state=4, candidate_count_valid=1 "
      "WHERE id=%1")
      .arg(sessionId),
    &error), qPrintable(error));
  QVERIFY2(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_volumes SET journal_supported=0, state=1, "
      "journal_id=NULL, fence_usn=cursor_usn WHERE session_id=%1")
      .arg(sessionId),
    &error), qPrintable(error));
  QVERIFY2(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET state=2, pending_file_jobs=2, error='' "
      "WHERE session_id=%1")
      .arg(sessionId),
    &error), qPrintable(error));
  QVERIFY2(database.commit(), qPrintable(database.lastError().text()));

  const auto untrustedPlan = dedup::DurableScanState::closeCandidatePlanIfDiscoverySettled(
    database, sessionId, &error);
  QVERIFY2(untrustedPlan.has_value(), qPrintable(error));
  QVERIFY(!untrustedPlan->discoveredCandidatesExact);

  const auto plan = dedup::DurableScanState::closeCandidatePlanIfDiscoverySettled(
    database, sessionId, &error, true);
  QVERIFY2(plan.has_value(), qPrintable(error));
  QVERIFY(plan->discoveredCandidatesExact);
  QVERIFY(plan->candidateCountValid);
  QCOMPARE(plan->discoveredCandidates, qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT candidate_plan_state FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{1});
}

void DurableScanStateTests::baselinePlanClosesAfterEnumerationWithPendingValidationRows()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  const QByteArray firstKey("baseline-first");
  const QByteArray secondKey("baseline-second");
  QString error;
  QVERIFY(database.transaction());
  qint64 inserted = 0;
  QVERIFY2(
    dedup::DurableScanState::registerDiscoveryCandidatePathKeys(
      database, sessionId, {firstKey, secondKey}, &inserted, &error),
    qPrintable(error));
  QCOMPARE(inserted, qint64{2});

  // Model the point immediately after the enabled root directory has been
  // durably enumerated. The non-journal volume still needs its later
  // consistency proof, but the two candidate rows are already immutable
  // members of this plan and remain pending validation.
  QVERIFY2(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_volumes SET journal_supported=0, journal_id=NULL, state=0, "
      "cursor_usn=10, fence_usn=10 WHERE session_id=%1")
      .arg(sessionId),
    &error), qPrintable(error));
  const qint64 directoryId =
    scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs WHERE session_id=%1")
                     .arg(sessionId));
  QVERIFY(directoryId > 0);
  QSqlQuery pending(database);
  QVERIFY(pending.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files("
    "session_id,directory_id,relative_path,path_key,volume_serial,file_id,"
    "parent_volume_serial,parent_file_id,media_type,state,created_ms,updated_ms) "
    "VALUES(?,?,?,?,?,?,?, ?,1,0,100,100)")));
  pending.addBindValue(sessionId);
  pending.addBindValue(directoryId);
  pending.addBindValue(QStringLiteral("baseline-first.jpg"));
  pending.addBindValue(firstKey);
  pending.addBindValue(bytes(8, '\x33'));
  pending.addBindValue(bytes(16, '\x61'));
  pending.addBindValue(bytes(8, '\x33'));
  pending.addBindValue(bytes(16, '\x55'));
  QVERIFY2(pending.exec(), qPrintable(pending.lastError().text()));
  pending.finish();
  pending.bindValue(2, QStringLiteral("baseline-second.jpg"));
  pending.bindValue(3, secondKey);
  pending.bindValue(5, bytes(16, '\x62'));
  QVERIFY2(pending.exec(), qPrintable(pending.lastError().text()));
  pending.finish();
  QVERIFY2(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET state=2, pending_file_jobs=2, error='' "
      "WHERE id=%1")
      .arg(directoryId),
    &error), qPrintable(error));
  QVERIFY2(database.commit(), qPrintable(database.lastError().text()));

  const auto untrustedPlan = dedup::DurableScanState::closeCandidatePlanIfDiscoverySettled(
    database, sessionId, &error);
  QVERIFY2(untrustedPlan.has_value(), qPrintable(error));
  QVERIFY(!untrustedPlan->discoveredCandidatesExact);

  // The explicit post-enumeration barrier permits the initial baseline to
  // publish its exact membership count without waiting for validation rows to
  // finish. Those rows remain pending and are not changed by the fence.
  const auto plan = dedup::DurableScanState::closeCandidatePlanIfDiscoverySettled(
    database, sessionId, &error, true);
  QVERIFY2(plan.has_value(), qPrintable(error));
  QVERIFY(plan->discoveredCandidatesExact);
  QVERIFY(plan->candidateCountValid);
  QCOMPARE(plan->discoveredCandidates, qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1 AND state=0")
        .arg(sessionId)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT candidate_plan_state FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{1});
}

void DurableScanStateTests::candidatePlanClosureHonorsExpectedIdentityBeforeClosedFastPath()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QString error;
  QVERIFY2(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_volumes SET state=3,cursor_usn=10,fence_usn=10 "
      "WHERE session_id=%1 AND volume_key=X'2222222222222222'")
      .arg(sessionId),
    &error), qPrintable(error));
  QVERIFY2(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET state=3,error='' WHERE session_id=%1 "
      "AND scope_ordinal=0")
      .arg(sessionId),
    &error), qPrintable(error));

  QSqlQuery identityQuery(database);
  QVERIFY2(identityQuery.prepare(QStringLiteral(
    "SELECT generation,authorization_epoch,configuration_digest "
    "FROM scan_discovery_sessions WHERE id=?")),
           qPrintable(identityQuery.lastError().text()));
  identityQuery.bindValue(0, sessionId);
  QVERIFY2(identityQuery.exec(), qPrintable(identityQuery.lastError().text()));
  QVERIFY(identityQuery.next());
  const dedup::DiscoveryCandidatePlanIdentity currentIdentity{
    .generation = identityQuery.value(0).toInt(),
    .authorizationEpoch = identityQuery.value(1).toULongLong(),
    .configurationDigest = identityQuery.value(2).toByteArray(),
  };
  identityQuery.finish();
  QCOMPARE(currentIdentity.generation, 1);
  QCOMPARE(currentIdentity.authorizationEpoch, quint64{1});
  QCOMPARE(currentIdentity.configurationDigest, bytes(32, '\x11'));

  const auto closed = dedup::DurableScanState::closeCandidatePlanIfDiscoverySettled(
    database, sessionId, &error, false, &currentIdentity);
  QVERIFY2(closed.has_value(), qPrintable(error));
  QVERIFY(!closed->candidatePlanIdentityStale);
  QVERIFY(closed->discoveredCandidatesExact);
  QCOMPARE(closed->candidatePlanState, dedup::DiscoveryCandidatePlanState::Closed);
  QCOMPARE(closed->discoveredCandidates, qint64{0});

  const qint64 storedPlanState = scalar(
    database,
    QStringLiteral(
      "SELECT candidate_plan_state FROM scan_discovery_sessions WHERE id=%1")
      .arg(sessionId));
  const qint64 storedCountValid = scalar(
    database,
    QStringLiteral(
      "SELECT candidate_count_valid FROM scan_discovery_sessions WHERE id=%1")
      .arg(sessionId));
  const qint64 storedDiscoveredCandidates = scalar(
    database,
    QStringLiteral(
      "SELECT discovered_candidates FROM scan_discovery_sessions WHERE id=%1")
      .arg(sessionId));
  QVERIFY(storedPlanState >= 0);
  QVERIFY(storedCountValid >= 0);
  QVERIFY(storedDiscoveredCandidates >= 0);

  auto verifyStaleIdentityIsRejected = [&](const dedup::DiscoveryCandidatePlanIdentity& stale) {
    error.clear();
    const auto rejected = dedup::DurableScanState::closeCandidatePlanIfDiscoverySettled(
      database, sessionId, &error, false, &stale);
    QVERIFY2(rejected.has_value(), qPrintable(error));
    QVERIFY(rejected->candidatePlanIdentityStale);
    QVERIFY(!rejected->discoveredCandidatesExact);
    QCOMPARE(rejected->candidatePlanState, dedup::DiscoveryCandidatePlanState::Open);
    QVERIFY(!rejected->candidateCountValid);
    QCOMPARE(rejected->discoveredCandidates, qint64{0});
    QVERIFY(error.isEmpty());
    QCOMPARE(
      scalar(
        database,
        QStringLiteral(
          "SELECT candidate_plan_state FROM scan_discovery_sessions WHERE id=%1")
          .arg(sessionId)),
      storedPlanState);
    QCOMPARE(
      scalar(
        database,
        QStringLiteral(
          "SELECT candidate_count_valid FROM scan_discovery_sessions WHERE id=%1")
          .arg(sessionId)),
      storedCountValid);
    QCOMPARE(
      scalar(
        database,
        QStringLiteral(
          "SELECT discovered_candidates FROM scan_discovery_sessions WHERE id=%1")
          .arg(sessionId)),
      storedDiscoveredCandidates);
  };

  auto staleGeneration = currentIdentity;
  ++staleGeneration.generation;
  verifyStaleIdentityIsRejected(staleGeneration);

  auto staleEpoch = currentIdentity;
  ++staleEpoch.authorizationEpoch;
  verifyStaleIdentityIsRejected(staleEpoch);

  auto staleDigest = currentIdentity;
  staleDigest.configurationDigest[0] =
    static_cast<char>(staleDigest.configurationDigest.at(0) ^ static_cast<char>(0x7f));
  verifyStaleIdentityIsRejected(staleDigest);

  // A matching identity remains idempotent after the mismatch attempts. This
  // also proves the optimistic fence did not mutate or strand the closed plan.
  error.clear();
  const auto idempotent = dedup::DurableScanState::closeCandidatePlanIfDiscoverySettled(
    database, sessionId, &error, false, &currentIdentity);
  QVERIFY2(idempotent.has_value(), qPrintable(error));
  QVERIFY(!idempotent->candidatePlanIdentityStale);
  QVERIFY(idempotent->discoveredCandidatesExact);
  QCOMPARE(idempotent->candidatePlanState, dedup::DiscoveryCandidatePlanState::Closed);
  QVERIFY(error.isEmpty());
}

void DurableScanStateTests::compatibleSessionAuthorizationRebindPreservesPlanAndFencesOldOwners()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  QVERIFY(exec(database, QStringLiteral(
    "UPDATE scan_discovery_volumes SET fence_usn=20 WHERE session_id=%1").arg(sessionId)));
  QString error;
  const auto original = dedup::DurableScanState::sessionById(database, sessionId, &error);
  QVERIFY2(original.has_value(), qPrintable(error));
  const QByteArray volumeKey = bytes(8, '\x22');
  const auto witness = dedup::DurableScanState::reserveJournalMaterializationWitness(
    database, sessionId, volumeKey, original->generation, original->authorizationEpoch,
    original->configurationDigest, bytes(8, '\x33'), bytes(8, '\x44'), 20, &error);
  QVERIFY2(witness.has_value(), qPrintable(error));
  QVERIFY(exec(database, QStringLiteral(
    "UPDATE scan_discovery_journal_materialization_witness "
    "SET materialized_cursor_usn=12,all_obligations_owned=0 WHERE session_id=%1").arg(sessionId)));
  QVERIFY(exec(database, QStringLiteral(
    "UPDATE scan_discovery_sessions SET candidate_plan_state=1,discovered_candidates=7,"
    "unique_checked_count=3,unique_checked_count_valid=1 WHERE id=%1").arg(sessionId)));

  // A witness write failure must not leave the session under a new owner.
  QVERIFY(exec(database, QStringLiteral(
    "CREATE TEMP TRIGGER reject_authorization_rebind "
    "BEFORE UPDATE OF authorization_epoch ON scan_discovery_journal_materialization_witness "
    "BEGIN SELECT RAISE(ABORT,'rebind witness failure'); END")));
  QVERIFY(!dedup::DurableScanState::rebindCompatibleSessionAuthorization(
    database, *original, 2, &error));
  QVERIFY(error.contains(QStringLiteral("rebind witness failure")));
  QCOMPARE(scalar(database, QStringLiteral(
    "SELECT authorization_epoch FROM scan_discovery_sessions WHERE id=%1").arg(sessionId)), qint64{1});
  QVERIFY(exec(database, QStringLiteral("DROP TRIGGER reject_authorization_rebind")));
  error.clear();

  QVERIFY2(dedup::DurableScanState::rebindCompatibleSessionAuthorization(
    database, *original, 2, &error), qPrintable(error));
  auto rebound = dedup::DurableScanState::sessionById(database, sessionId, &error);
  QVERIFY2(rebound.has_value(), qPrintable(error));
  QCOMPARE(rebound->authorizationEpoch, quint64{2});
  QCOMPARE(rebound->generation, original->generation);
  QCOMPARE(rebound->configurationDigest, original->configurationDigest);
  QCOMPARE(rebound->candidatePlanState, dedup::DiscoveryCandidatePlanState::Closed);
  QCOMPARE(rebound->discoveredCandidates, qint64{7});
  QCOMPARE(rebound->uniqueCheckedCount, qint64{3});
  auto transferred = dedup::DurableScanState::loadJournalMaterializationWitness(
    database, sessionId, volumeKey, &error);
  QVERIFY2(transferred.has_value(), qPrintable(error));
  QCOMPARE(transferred->authorizationEpoch, quint64{2});
  QCOMPARE(transferred->generation, witness->generation);
  QCOMPARE(transferred->configurationDigest, witness->configurationDigest);
  QCOMPARE(transferred->fixedFenceUsn, witness->fixedFenceUsn);
  QCOMPARE(transferred->initialCursorUsn, witness->initialCursorUsn);
  QCOMPARE(transferred->materializedCursorUsn, qint64{12});
  QVERIFY(!transferred->allObligationsOwned);

  const dedup::DiscoveryCandidatePlanIdentity oldIdentity{
    .generation = original->generation,
    .authorizationEpoch = original->authorizationEpoch,
    .configurationDigest = original->configurationDigest,
  };
  const auto stalePlan = dedup::DurableScanState::closeCandidatePlanIfDiscoverySettled(
    database, sessionId, &error, true, &oldIdentity);
  QVERIFY2(stalePlan.has_value(), qPrintable(error));
  QVERIFY(stalePlan->candidatePlanIdentityStale);
  auto currentIdentity = oldIdentity;
  currentIdentity.authorizationEpoch = 2;
  const auto currentPlan = dedup::DurableScanState::closeCandidatePlanIfDiscoverySettled(
    database, sessionId, &error, true, &currentIdentity);
  QVERIFY2(currentPlan.has_value(), qPrintable(error));
  QVERIFY(!currentPlan->candidatePlanIdentityStale);
  QCOMPARE(currentPlan->discoveredCandidates, qint64{7});
  QVERIFY(!dedup::DurableScanState::recordJournalMaterializationPage(
    database, *witness, 12, 13, {}, {}, &error).has_value());
  QVERIFY(error.contains(QStringLiteral("stale"), Qt::CaseInsensitive));
  error.clear();
  const auto page = dedup::DurableScanState::recordJournalMaterializationPage(
    database, *transferred, 12, 13, {}, {}, &error);
  QVERIFY2(page.has_value(), qPrintable(error));
  QCOMPARE(page->witness.materializedCursorUsn, qint64{13});
  QVERIFY(!page->witness.allObligationsOwned);

  for (int mismatch = 0; mismatch < 4; ++mismatch)
  {
    auto stale = *rebound;
    if (mismatch == 0) { ++stale.id; }
    if (mismatch == 1) { ++stale.generation; }
    if (mismatch == 2) { ++stale.authorizationEpoch; }
    if (mismatch == 3) { stale.configurationDigest = bytes(32, '\x12'); }
    error.clear();
    QVERIFY(!dedup::DurableScanState::rebindCompatibleSessionAuthorization(
      database, stale, 4, &error));
    QVERIFY(error.contains(QStringLiteral("stale"), Qt::CaseInsensitive));
    QCOMPARE(scalar(database, QStringLiteral(
      "SELECT authorization_epoch FROM scan_discovery_sessions WHERE id=%1").arg(sessionId)), qint64{2});
    QCOMPARE(scalar(database, QStringLiteral(
      "SELECT authorization_epoch FROM scan_discovery_journal_materialization_witness "
      "WHERE session_id=%1").arg(sessionId)), qint64{2});
  }
  error.clear();
  // Process-local epochs may restart at a lower value. Identity, not numeric
  // monotonicity, determines whether the new operation may take ownership.
  QVERIFY2(dedup::DurableScanState::rebindCompatibleSessionAuthorization(
    database, *rebound, 0, &error), qPrintable(error));
  rebound = dedup::DurableScanState::sessionById(database, sessionId, &error);
  QVERIFY2(rebound.has_value(), qPrintable(error));
  QCOMPARE(rebound->authorizationEpoch, quint64{0});
  QVERIFY2(dedup::DurableScanState::rebindCompatibleSessionAuthorization(
    database, *rebound, 0, &error), qPrintable(error));
  QVERIFY(seedSession(database, original->configurationDigest, 0, original->generation + 1) > 0);
  QVERIFY(!dedup::DurableScanState::rebindCompatibleSessionAuthorization(
    database, *rebound, 4, &error));
  QVERIFY(error.contains(QStringLiteral("stale"), Qt::CaseInsensitive));
  QCOMPARE(scalar(database, QStringLiteral(
    "SELECT authorization_epoch FROM scan_discovery_sessions WHERE id=%1").arg(sessionId)), qint64{0});
}

void DurableScanStateTests::candidatePlanClosureFenceUsesSessionBoundIndexes()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QString error;
  QVERIFY2(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_volumes SET state=3,cursor_usn=10,fence_usn=10 "
      "WHERE session_id=%1 AND volume_key=X'2222222222222222'")
      .arg(sessionId),
    &error), qPrintable(error));
  QVERIFY2(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET state=3,error='' WHERE session_id=%1 "
      "AND scope_ordinal=0")
      .arg(sessionId),
    &error), qPrintable(error));

  // Keep pending frontier, journal, and deferral rows on scopes that are not
  // producers for this plan. The fence must still be driven by the enabled
  // included scope, rather than scanning or treating stale rows as work.
  QSqlQuery extraScope(database);
  QVERIFY(extraScope.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_scopes("
    "session_id,scope_kind,ordinal,locator,path_key,root_volume_serial,"
    "root_file_id,volume_key,enabled) VALUES(?,?,?,?,?,?,?,?,?)")));
  for (const auto& scope : {
         std::tuple<int, int, QByteArray>{1, 1, bytes(8, '\x23')},
         std::tuple<int, int, QByteArray>{0, 2, bytes(8, '\x24')}})
  {
    extraScope.bindValue(0, sessionId);
    extraScope.bindValue(1, std::get<0>(scope));
    extraScope.bindValue(2, std::get<1>(scope));
    extraScope.bindValue(
      3,
      std::get<0>(scope) == 1 ? QStringLiteral("C:/excluded-only")
                              : QStringLiteral("C:/disabled"));
    extraScope.bindValue(4, QByteArray("scope-") + QByteArray::number(std::get<1>(scope)));
    extraScope.bindValue(5, bytes(8, '\x33'));
    extraScope.bindValue(6, bytes(16, static_cast<char>(0x60 + std::get<1>(scope))));
    extraScope.bindValue(7, std::get<2>(scope));
    extraScope.bindValue(8, std::get<0>(scope) == 1 ? 1 : 0);
    QVERIFY2(extraScope.exec(), qPrintable(extraScope.lastError().text()));
    extraScope.finish();
  }

  QSqlQuery noiseScope(database);
  QVERIFY(noiseScope.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_scopes("
    "session_id,scope_kind,ordinal,locator,path_key,root_volume_serial,"
    "root_file_id,volume_key,enabled) VALUES(?,0,?,?,?, ?,?,?,0)")));
  for (int ordinal = 10; ordinal < 74; ++ordinal)
  {
    noiseScope.bindValue(0, sessionId);
    noiseScope.bindValue(1, ordinal);
    noiseScope.bindValue(2, QStringLiteral("C:/disabled-%1").arg(ordinal));
    noiseScope.bindValue(3, QByteArray("disabled-scope-") + QByteArray::number(ordinal));
    noiseScope.bindValue(4, bytes(8, '\x33'));
    noiseScope.bindValue(5, bytes(16, static_cast<char>(ordinal)));
    noiseScope.bindValue(6, bytes(8, static_cast<char>(ordinal)));
    QVERIFY2(noiseScope.exec(), qPrintable(noiseScope.lastError().text()));
    noiseScope.finish();
  }

  QSqlQuery extraVolume(database);
  QVERIFY(extraVolume.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_volumes("
    "session_id,volume_key,volume_serial,journal_supported,journal_id,"
    "baseline_usn,cursor_usn,fence_usn,state) VALUES(?,?,?,1,?,10,10,0,0)")));
  for (const QByteArray& volumeKey : {bytes(8, '\x23'), bytes(8, '\x24')})
  {
    extraVolume.bindValue(0, sessionId);
    extraVolume.bindValue(1, volumeKey);
    extraVolume.bindValue(2, bytes(8, '\x33'));
    extraVolume.bindValue(3, bytes(8, volumeKey.at(0)));
    QVERIFY2(extraVolume.exec(), qPrintable(extraVolume.lastError().text()));
    extraVolume.finish();
  }

  QSqlQuery staleDirectory(database);
  QVERIFY(staleDirectory.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id,scope_ordinal,generation,relative_path,relative_path_key,"
    "volume_key,directory_file_id,state) VALUES(?,?,1,?,?,?, ?,0)")));
  int staleIndex = 0;
  for (const auto& directory : {
         std::tuple<int, QByteArray>{1, bytes(8, '\x23')},
         std::tuple<int, QByteArray>{2, bytes(8, '\x24')}})
  {
    staleDirectory.bindValue(0, sessionId);
    staleDirectory.bindValue(1, std::get<0>(directory));
    staleDirectory.bindValue(2, QStringLiteral("stale-%1").arg(staleIndex));
    staleDirectory.bindValue(3, QByteArray("stale-key-") + QByteArray::number(staleIndex));
    staleDirectory.bindValue(4, std::get<1>(directory));
    staleDirectory.bindValue(5, bytes(16, static_cast<char>(0x70 + staleIndex)));
    QVERIFY2(staleDirectory.exec(), qPrintable(staleDirectory.lastError().text()));
    staleDirectory.finish();
    ++staleIndex;
  }

  QSqlQuery pendingChange(database);
  QVERIFY(pendingChange.prepare(QStringLiteral(
    "INSERT INTO scan_change_queue("
    "session_id,volume_key,usn,reason_mask,file_id,parent_file_id,change_kind,state) "
    "VALUES(?,?,1,1,?,?,0,0)")));
  staleIndex = 0;
  for (const QByteArray& volumeKey : {bytes(8, '\x23'), bytes(8, '\x24')})
  {
    pendingChange.bindValue(0, sessionId);
    pendingChange.bindValue(1, volumeKey);
    pendingChange.bindValue(2, bytes(16, static_cast<char>(0x80 + staleIndex)));
    pendingChange.bindValue(3, bytes(16, static_cast<char>(0x90 + staleIndex)));
    QVERIFY2(pendingChange.exec(), qPrintable(pendingChange.lastError().text()));
    pendingChange.finish();
    ++staleIndex;
  }

  QSqlQuery deferred(database);
  QVERIFY(deferred.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_volume_deferrals("
    "session_id,volume_key,reason,is_deferred,deferred_ms,updated_ms) "
    "VALUES(?,?, 'test',1,100,100)")));
  for (const QByteArray& volumeKey : {bytes(8, '\x23'), bytes(8, '\x24')})
  {
    deferred.bindValue(0, sessionId);
    deferred.bindValue(1, volumeKey);
    QVERIFY2(deferred.exec(), qPrintable(deferred.lastError().text()));
    deferred.finish();
  }

  const QString fenceSql = QStringLiteral(
    "SELECT "
    "EXISTS(SELECT 1 FROM scan_discovery_dirs AS directory "
    "JOIN scan_discovery_scopes AS scope "
    "ON scope.session_id=directory.session_id "
    "AND scope.ordinal=directory.scope_ordinal "
    "AND scope.volume_key=directory.volume_key "
    "AND scope.scope_kind=0 AND scope.enabled=1 "
    "WHERE directory.session_id=? "
    "AND (directory.state IN (0,1) OR directory.error<>'')),"
    "EXISTS(SELECT 1 FROM scan_change_queue AS change "
    "JOIN scan_discovery_volumes AS volume "
    "ON volume.session_id=change.session_id AND volume.volume_key=change.volume_key "
    "WHERE change.session_id=? AND change.state=0 AND EXISTS("
    "SELECT 1 FROM scan_discovery_scopes AS scope "
    "WHERE scope.session_id=volume.session_id AND scope.volume_key=volume.volume_key "
    "AND scope.scope_kind=0 AND scope.enabled=1)),"
    "EXISTS(SELECT 1 FROM scan_discovery_volumes AS volume "
    "WHERE volume.session_id=? AND volume.error<>'' AND EXISTS("
    "SELECT 1 FROM scan_discovery_scopes AS scope "
    "WHERE scope.session_id=volume.session_id AND scope.volume_key=volume.volume_key "
    "AND scope.scope_kind=0 AND scope.enabled=1)),"
    "EXISTS(SELECT 1 FROM scan_discovery_volumes AS volume WHERE volume.session_id=? "
    "AND volume.journal_supported=1 AND EXISTS(SELECT 1 FROM scan_discovery_scopes AS scope "
    "WHERE scope.session_id=volume.session_id AND scope.volume_key=volume.volume_key "
    "AND scope.scope_kind=0 AND scope.enabled=1) "
    "AND (volume.state IN (0,1) OR volume.fence_usn=0 OR volume.cursor_usn<>volume.fence_usn)),"
    "EXISTS(SELECT 1 FROM scan_discovery_volumes AS volume WHERE volume.session_id=? "
    "AND volume.journal_supported=0 AND volume.state IN (0,1) AND EXISTS("
    "SELECT 1 FROM scan_discovery_scopes AS scope "
    "WHERE scope.session_id=volume.session_id AND scope.volume_key=volume.volume_key "
    "AND scope.scope_kind=0 AND scope.enabled=1)),"
    "EXISTS(SELECT 1 FROM scan_discovery_volume_deferrals AS deferred "
    "WHERE deferred.session_id=? AND deferred.is_deferred=1 AND EXISTS("
    "SELECT 1 FROM scan_discovery_scopes AS scope "
    "WHERE scope.session_id=deferred.session_id AND scope.volume_key=deferred.volume_key "
    "AND scope.scope_kind=0 AND scope.enabled=1))");

  QSqlQuery explain(database);
  QVERIFY2(
    explain.prepare(QStringLiteral("EXPLAIN QUERY PLAN ") + fenceSql),
    qPrintable(explain.lastError().text()));
  for (int index = 0; index < 6; ++index)
  {
    explain.bindValue(index, sessionId);
  }
  QVERIFY2(explain.exec(), qPrintable(explain.lastError().text()));
  QStringList planDetails;
  while (explain.next())
  {
    planDetails.push_back(explain.value(3).toString());
  }
  const QString plan = planDetails.join(QStringLiteral(" | "));
  QVERIFY2(!plan.isEmpty(), qPrintable(plan));
  for (const QString& table : {
         QStringLiteral("scan_discovery_dirs"),
         QStringLiteral("scan_discovery_scopes"),
         QStringLiteral("scan_discovery_volumes"),
         QStringLiteral("scan_change_queue"),
         QStringLiteral("scan_discovery_volume_deferrals")})
  {
    QVERIFY2(
      !plan.contains(QStringLiteral("SCAN ") + table, Qt::CaseInsensitive),
      qPrintable(plan));
  }
  QVERIFY2(plan.contains(QStringLiteral("SEARCH directory")), qPrintable(plan));
  QVERIFY2(plan.contains(QStringLiteral("SEARCH scope")), qPrintable(plan));
  QVERIFY2(plan.contains(QStringLiteral("SEARCH volume")), qPrintable(plan));
  QVERIFY2(plan.contains(QStringLiteral("SEARCH change")), qPrintable(plan));
  QVERIFY2(plan.contains(QStringLiteral("SEARCH deferred")), qPrintable(plan));
  QVERIFY2(!plan.contains(QStringLiteral("TEMP B-TREE"), Qt::CaseInsensitive), qPrintable(plan));

  const auto closed = dedup::DurableScanState::closeCandidatePlanIfDiscoverySettled(
    database, sessionId, &error);
  QVERIFY2(closed.has_value(), qPrintable(error));
  QVERIFY(closed->discoveredCandidatesExact);
  QCOMPARE(closed->candidatePlanState, dedup::DiscoveryCandidatePlanState::Closed);
}

void DurableScanStateTests::candidatePlanFenceIgnoresDisabledAndExcludedFrontier()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QString error;
  QVERIFY(database.transaction());
  QVERIFY2(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_sessions SET candidate_count_valid=1, discovered_candidates=0 "
      "WHERE id=%1")
      .arg(sessionId),
    &error), qPrintable(error));
  QVERIFY2(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET state=3, error='' WHERE session_id=%1 AND scope_ordinal=0")
      .arg(sessionId),
    &error), qPrintable(error));
  QVERIFY2(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_volumes SET state=3, fence_usn=cursor_usn "
      "WHERE session_id=%1 AND volume_key=X'2222222222222222'")
      .arg(sessionId),
    &error), qPrintable(error));

  // These rows model a v8 session left behind by an older configuration
  // reconciliation. Neither scope is an active discovery producer, so their
  // pending frontier must not prevent the included scope from closing its
  // exact candidate plan.
  const auto insertStaleScopeWork = [&](
    const int scopeKind,
    const int ordinal,
    const QByteArray& volumeKey,
    const QByteArray& volumeSerial,
    const QString& locator,
    const bool enabled) {
    QSqlQuery scope(database);
    scope.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_scopes("
      "session_id,scope_kind,ordinal,locator,path_key,root_volume_serial,root_file_id,"
      "volume_key,enabled) VALUES(?,?,?,?,?,?,?,?,?)"));
    scope.addBindValue(sessionId);
    scope.addBindValue(scopeKind);
    scope.addBindValue(ordinal);
    scope.addBindValue(locator);
    scope.addBindValue(QByteArrayLiteral("stale-scope-key")
                       + QByteArray::number(scopeKind) + QByteArray::number(ordinal));
    scope.addBindValue(volumeSerial);
    scope.addBindValue(QByteArray(16, static_cast<char>(0x60 + ordinal + scopeKind)));
    scope.addBindValue(volumeKey);
    scope.addBindValue(enabled ? 1 : 0);
    if (!scope.exec())
    {
      error = scope.lastError().text();
      return false;
    }

    QSqlQuery volume(database);
    volume.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_volumes("
      "session_id,volume_key,volume_serial,journal_supported,journal_id,baseline_usn,"
      "cursor_usn,fence_usn,state) VALUES(?,?,?,1,?,10,10,0,0)"));
    volume.addBindValue(sessionId);
    volume.addBindValue(volumeKey);
    volume.addBindValue(volumeSerial);
    volume.addBindValue(QByteArray(8, static_cast<char>(0x70 + ordinal + scopeKind)));
    if (!volume.exec())
    {
      error = volume.lastError().text();
      return false;
    }

    QSqlQuery directory(database);
    directory.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_dirs("
      "session_id,scope_ordinal,generation,relative_path,relative_path_key,volume_key,"
      "directory_file_id,state) VALUES(?,?,1,'',?,?,?,0)"));
    directory.addBindValue(sessionId);
    directory.addBindValue(ordinal);
    directory.addBindValue(QByteArray(1, '\x00'));
    directory.addBindValue(volumeKey);
    directory.addBindValue(QByteArray(16, static_cast<char>(0x60 + ordinal + scopeKind)));
    if (!directory.exec())
    {
      error = directory.lastError().text();
      return false;
    }

    QSqlQuery change(database);
    change.prepare(QStringLiteral(
      "INSERT INTO scan_change_queue("
      "session_id,volume_key,usn,reason_mask,file_id,parent_file_id,change_kind,state) "
      "VALUES(?,?,1,1,?,?,0,0)"));
    change.addBindValue(sessionId);
    change.addBindValue(volumeKey);
    change.addBindValue(QByteArray(16, static_cast<char>(0x40 + ordinal + scopeKind)));
    change.addBindValue(QByteArray(16, static_cast<char>(0x50 + ordinal + scopeKind)));
    if (!change.exec())
    {
      error = change.lastError().text();
      return false;
    }
    return true;
  };

  // Disabled included scope: it has a stale frontier and a journal queue but
  // must not be mistaken for an enabled producer.
  QVERIFY2(
    insertStaleScopeWork(
      0,
      1,
      QByteArrayLiteral("disabled-volume"),
      QByteArray(8, '\x31'),
      QStringLiteral("D:/disabled"),
      false),
    qPrintable(error));
  // Exclusion-only scope: it may retain historical rows, but it is never a
  // discovery producer and therefore cannot keep the plan in counting mode.
  QVERIFY2(
    insertStaleScopeWork(
      1,
      2,
      QByteArrayLiteral("excluded-volume"),
      QByteArray(8, '\x41'),
      QStringLiteral("E:/excluded"),
      true),
    qPrintable(error));
  QVERIFY2(database.commit(), qPrintable(database.lastError().text()));

  const auto plan = dedup::DurableScanState::closeCandidatePlanIfDiscoverySettled(
    database, sessionId, &error);
  QVERIFY2(plan.has_value(), qPrintable(error));
  QVERIFY(plan->discoveredCandidatesExact);
  QVERIFY(plan->candidateCountValid);
  QCOMPARE(plan->discoveredCandidates, qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT candidate_plan_state FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{1});
}

void DurableScanStateTests::candidatePlanClosureIgnoresCompletedRowsOutsideIncludedScopes()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QString error;
  QVERIFY(database.transaction());
  QVERIFY2(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_sessions SET generation=2, candidate_count_valid=1, "
      "discovered_candidates=0 "
      "WHERE id=%1")
      .arg(sessionId),
    &error), qPrintable(error));
  QVERIFY2(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET state=3, error='' "
      "WHERE session_id=%1 AND scope_ordinal=0")
      .arg(sessionId),
    &error), qPrintable(error));
  const qint64 includedDirectoryId = scalar(
    database,
    QStringLiteral(
      "SELECT id FROM scan_discovery_dirs "
      "WHERE session_id=%1 AND scope_ordinal=0 AND generation=1")
      .arg(sessionId));
  QVERIFY(includedDirectoryId > 0);
  QVERIFY2(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_volumes SET state=3, fence_usn=cursor_usn "
      "WHERE session_id=%1 AND volume_key=X'2222222222222222'")
      .arg(sessionId),
    &error), qPrintable(error));

  // This completed row belongs to an enabled included scope whose directory
  // was retained from the previous generation. It remains a valid lower
  // bound after an unaffected-scope recovery and must still be counted.
  QSqlQuery includedFile(database);
  QVERIFY(includedFile.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files("
    "session_id,directory_id,relative_path,path_key,volume_serial,file_id,"
    "parent_volume_serial,parent_file_id,media_type,state,created_ms,updated_ms) "
    "VALUES(?,?,?,?,?,?,?, ?,1,3,100,100)")));
  includedFile.addBindValue(sessionId);
  includedFile.addBindValue(includedDirectoryId);
  includedFile.addBindValue(QStringLiteral("retained-old-generation.jpg"));
  includedFile.addBindValue(QByteArrayLiteral("retained-old-generation-key"));
  includedFile.addBindValue(bytes(8, '\x33'));
  includedFile.addBindValue(QByteArray(16, '\x56'));
  includedFile.addBindValue(bytes(8, '\x33'));
  includedFile.addBindValue(QByteArray(16, '\x55'));
  QVERIFY2(includedFile.exec(), qPrintable(includedFile.lastError().text()));

  // A stale exclusion-only scope can retain a completed discovery row after
  // configuration reconciliation. It is not an eligible producer and its
  // file row must not inflate the current generation's exact candidate plan.
  const QByteArray excludedVolumeKey = QByteArrayLiteral("excluded-volume");
  const QByteArray excludedVolumeSerial(8, '\x41');
  QSqlQuery scope(database);
  QVERIFY(scope.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_scopes("
    "session_id,scope_kind,ordinal,locator,path_key,root_volume_serial,root_file_id,"
    "volume_key,enabled) VALUES(?,?,?,?,?,?,?,?,1)")));
  scope.addBindValue(sessionId);
  scope.addBindValue(1);
  scope.addBindValue(1);
  scope.addBindValue(QStringLiteral("E:/excluded"));
  scope.addBindValue(QByteArrayLiteral("excluded-scope-key"));
  scope.addBindValue(excludedVolumeSerial);
  scope.addBindValue(QByteArray(16, '\x61'));
  scope.addBindValue(excludedVolumeKey);
  QVERIFY2(scope.exec(), qPrintable(scope.lastError().text()));

  QSqlQuery volume(database);
  QVERIFY(volume.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_volumes("
    "session_id,volume_key,volume_serial,journal_supported,journal_id,"
    "baseline_usn,cursor_usn,fence_usn,state) VALUES(?,?,?,1,?,10,10,10,3)")));
  volume.addBindValue(sessionId);
  volume.addBindValue(excludedVolumeKey);
  volume.addBindValue(excludedVolumeSerial);
  volume.addBindValue(QByteArray(8, '\x71'));
  QVERIFY2(volume.exec(), qPrintable(volume.lastError().text()));

  QSqlQuery directory(database);
  QVERIFY(directory.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id,scope_ordinal,generation,relative_path,relative_path_key,volume_key,"
    "directory_file_id,state,pending_file_jobs) VALUES(?,1,1,'',?,?,?,3,0)")));
  directory.addBindValue(sessionId);
  directory.addBindValue(QByteArray(1, '\x01'));
  directory.addBindValue(excludedVolumeKey);
  directory.addBindValue(QByteArray(16, '\x62'));
  QVERIFY2(directory.exec(), qPrintable(directory.lastError().text()));
  const qint64 excludedDirectoryId = directory.lastInsertId().toLongLong();
  QVERIFY(excludedDirectoryId > 0);

  QSqlQuery completedFile(database);
  QVERIFY(completedFile.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files("
    "session_id,directory_id,relative_path,path_key,volume_serial,file_id,"
    "parent_volume_serial,parent_file_id,media_type,state,created_ms,updated_ms) "
    "VALUES(?,?,?,?,?,?,?, ?,1,3,100,100)")));
  completedFile.addBindValue(sessionId);
  completedFile.addBindValue(excludedDirectoryId);
  completedFile.addBindValue(QStringLiteral("outside-plan.jpg"));
  completedFile.addBindValue(QByteArrayLiteral("outside-plan-key"));
  completedFile.addBindValue(excludedVolumeSerial);
  completedFile.addBindValue(QByteArray(16, '\x63'));
  completedFile.addBindValue(excludedVolumeSerial);
  completedFile.addBindValue(QByteArray(16, '\x62'));
  QVERIFY2(completedFile.exec(), qPrintable(completedFile.lastError().text()));

  // A disabled included scope is likewise historical data, not a producer
  // for this exact plan. Keep a completed row under it to guard the disabled
  // branch independently from the exclusion-only branch above.
  const QByteArray disabledVolumeKey = QByteArrayLiteral("disabled-volume");
  const QByteArray disabledVolumeSerial(8, '\x51');
  QSqlQuery disabledScope(database);
  QVERIFY(disabledScope.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_scopes("
    "session_id,scope_kind,ordinal,locator,path_key,root_volume_serial,root_file_id,"
    "volume_key,enabled) VALUES(?,?,?,?,?,?,?,?,0)")));
  disabledScope.addBindValue(sessionId);
  disabledScope.addBindValue(0);
  disabledScope.addBindValue(1);
  disabledScope.addBindValue(QStringLiteral("D:/disabled"));
  disabledScope.addBindValue(QByteArrayLiteral("disabled-scope-key"));
  disabledScope.addBindValue(disabledVolumeSerial);
  disabledScope.addBindValue(QByteArray(16, '\x71'));
  disabledScope.addBindValue(disabledVolumeKey);
  QVERIFY2(disabledScope.exec(), qPrintable(disabledScope.lastError().text()));

  QSqlQuery disabledVolume(database);
  QVERIFY(disabledVolume.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_volumes("
    "session_id,volume_key,volume_serial,journal_supported,journal_id,"
    "baseline_usn,cursor_usn,fence_usn,state) VALUES(?,?,?,1,?,10,10,10,3)")));
  disabledVolume.addBindValue(sessionId);
  disabledVolume.addBindValue(disabledVolumeKey);
  disabledVolume.addBindValue(disabledVolumeSerial);
  disabledVolume.addBindValue(QByteArray(8, '\x91'));
  QVERIFY2(disabledVolume.exec(), qPrintable(disabledVolume.lastError().text()));

  QSqlQuery disabledDirectory(database);
  QVERIFY(disabledDirectory.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id,scope_ordinal,generation,relative_path,relative_path_key,volume_key,"
    "directory_file_id,state,pending_file_jobs) VALUES(?,1,1,'',?,?,?,3,0)")));
  disabledDirectory.addBindValue(sessionId);
  disabledDirectory.addBindValue(QByteArray(1, '\x02'));
  disabledDirectory.addBindValue(disabledVolumeKey);
  disabledDirectory.addBindValue(QByteArray(16, '\x72'));
  QVERIFY2(disabledDirectory.exec(), qPrintable(disabledDirectory.lastError().text()));
  const qint64 disabledDirectoryId = disabledDirectory.lastInsertId().toLongLong();
  QVERIFY(disabledDirectoryId > 0);

  QSqlQuery disabledFile(database);
  QVERIFY(disabledFile.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files("
    "session_id,directory_id,relative_path,path_key,volume_serial,file_id,"
    "parent_volume_serial,parent_file_id,media_type,state,created_ms,updated_ms) "
    "VALUES(?,?,?,?,?,?,?, ?,1,3,100,100)")));
  disabledFile.addBindValue(sessionId);
  disabledFile.addBindValue(disabledDirectoryId);
  disabledFile.addBindValue(QStringLiteral("disabled-row.jpg"));
  disabledFile.addBindValue(QByteArrayLiteral("disabled-row-key"));
  disabledFile.addBindValue(disabledVolumeSerial);
  disabledFile.addBindValue(QByteArray(16, '\x73'));
  disabledFile.addBindValue(disabledVolumeSerial);
  disabledFile.addBindValue(QByteArray(16, '\x72'));
  QVERIFY2(disabledFile.exec(), qPrintable(disabledFile.lastError().text()));
  QVERIFY2(database.commit(), qPrintable(database.lastError().text()));

  const auto plan = dedup::DurableScanState::closeCandidatePlanIfDiscoverySettled(
    database, sessionId, &error);
  QVERIFY2(plan.has_value(), qPrintable(error));
  QVERIFY(plan->discoveredCandidatesExact);
  QVERIFY(plan->candidateCountValid);
  QCOMPARE(plan->discoveredCandidates, qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT discovered_candidates FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{1});
}

void DurableScanStateTests::candidatePlanMembershipReopensForNewGenerationWithoutRewritingHistory()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  const QByteArray firstKey("generation-one-first");
  const QByteArray secondKey("generation-one-second");
  const QByteArray replacementKey("generation-two-replacement");
  QString error;

  QVERIFY(database.transaction());
  qint64 inserted = 0;
  QVERIFY2(
    dedup::DurableScanState::registerDiscoveryCandidatePathKeys(
      database, sessionId, {firstKey, secondKey}, &inserted, &error),
    qPrintable(error));
  QCOMPARE(inserted, qint64{2});
  QVERIFY2(database.commit(), qPrintable(database.lastError().text()));

  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership "
        "WHERE session_id=%1 AND plan_generation=1")
        .arg(sessionId)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT discovered_candidates FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{2});

  // A scope restart starts a fresh candidate plan generation without deleting
  // the prior ledger.  The old rows are retained as history, while the
  // current generation is reset to a valid empty count before enumeration
  // repopulates it.
  QVERIFY2(
    dedup::DurableScanState::restartScope(
      database, sessionId, 0, 2, bytes(16, '\x71'), bytes(8, '\x22'), &error),
    qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT generation FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT candidate_count_valid FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT candidate_plan_state FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT discovered_candidates FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership "
        "WHERE session_id=%1 AND plan_generation=1")
        .arg(sessionId)),
    qint64{2});

  // Re-observing one old path in generation 2 moves only that key into the
  // current plan.  A new path is added once; replaying the same batch is a
  // no-op and cannot inflate the current discovered count.
  QVERIFY(database.transaction());
  inserted = 0;
  QVERIFY2(
    dedup::DurableScanState::registerDiscoveryCandidatePathKeys(
      database, sessionId, {firstKey, replacementKey}, &inserted, &error),
    qPrintable(error));
  QCOMPARE(inserted, qint64{2});
  QVERIFY2(database.commit(), qPrintable(database.lastError().text()));

  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership "
        "WHERE session_id=%1 AND plan_generation=2")
        .arg(sessionId)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership WHERE session_id=%1")
        .arg(sessionId)),
    qint64{3});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT discovered_candidates FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{2});

  QVERIFY(database.transaction());
  inserted = -1;
  QVERIFY2(
    dedup::DurableScanState::registerDiscoveryCandidatePathKeys(
      database, sessionId, {firstKey, replacementKey}, &inserted, &error),
    qPrintable(error));
  QCOMPARE(inserted, qint64{0});
  QVERIFY2(database.commit(), qPrintable(database.lastError().text()));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT discovered_candidates FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{2});
}

void DurableScanStateTests::v9AdditivePreflightDoesNotRepairMalformedPeers()
{
  {
    TemporaryDatabase fixture;
    QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
    QSqlDatabase& database = fixture.database();
    QString error;
    QVERIFY2(
      exec(database, QStringLiteral("DROP TABLE scan_directory_completion_queue"), &error),
      qPrintable(error));
    QVERIFY2(
      exec(database, QStringLiteral("DROP TABLE scan_discovery_gc_cursor"), &error),
      qPrintable(error));
    QVERIFY2(
      exec(
        database,
        QStringLiteral(
          "CREATE TABLE scan_discovery_gc_cursor("
          "session_id INTEGER PRIMARY KEY)"),
        &error),
      qPrintable(error));

    dedup::SchemaMaintenanceStatus maintenanceStatus;
    QVERIFY2(
      dedup::ensureDatabaseSchema(database, &error, &maintenanceStatus), qPrintable(error));
    QVERIFY(maintenanceStatus.cleanResetRequired);
    QCOMPARE(
      scalar(
        database,
        QStringLiteral(
          "SELECT COUNT(*) FROM sqlite_schema "
          "WHERE type='table' AND name='scan_directory_completion_queue'")),
      qint64{0});
    QCOMPARE(
      scalar(
        database,
        QStringLiteral(
          "SELECT COUNT(*) FROM pragma_table_info('scan_discovery_gc_cursor') "
          "WHERE name='updated_ms'")),
      qint64{0});
  }

  {
    TemporaryDatabase fixture;
    QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
    QSqlDatabase& database = fixture.database();
    QString error;
    QVERIFY2(
      exec(
        database,
        QStringLiteral(
          "DROP TRIGGER trg_scan_completion_queue_session_insert"),
        &error),
      qPrintable(error));
    QVERIFY2(
      exec(
        database,
        QStringLiteral(
          "DROP TRIGGER trg_scan_completion_queue_session_update"),
        &error),
      qPrintable(error));
    QVERIFY2(
      exec(
        database,
        QStringLiteral(
          "CREATE TRIGGER trg_scan_completion_queue_session_update "
          "BEFORE UPDATE OF session_id,directory_id ON scan_directory_completion_queue "
          "BEGIN SELECT RAISE(ABORT,'malformed completion trigger'); END"),
        &error),
      qPrintable(error));

    dedup::SchemaMaintenanceStatus maintenanceStatus;
    QVERIFY2(
      dedup::ensureDatabaseSchema(database, &error, &maintenanceStatus), qPrintable(error));
    QVERIFY(maintenanceStatus.cleanResetRequired);
    QCOMPARE(
      scalar(
        database,
        QStringLiteral(
          "SELECT COUNT(*) FROM sqlite_schema "
          "WHERE type='trigger' "
          "AND name='trg_scan_completion_queue_session_insert'")),
      qint64{0});
    QSqlQuery trigger(database);
    QVERIFY(trigger.exec(QStringLiteral(
      "SELECT sql FROM sqlite_schema "
      "WHERE type='trigger' "
      "AND name='trg_scan_completion_queue_session_update'")));
    QVERIFY(trigger.next());
    QVERIFY(trigger.value(0).toString().contains(QStringLiteral("malformed completion trigger")));
  }
}

void DurableScanStateTests::frontierRowsCascadeWithTheirSession()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  QSqlQuery directoryId(database);
  QVERIFY(directoryId.exec(QStringLiteral("SELECT id FROM scan_discovery_dirs")));
  QVERIFY(directoryId.next());
  const qint64 id = directoryId.value(0).toLongLong();

  QSqlQuery fileJob(database);
  fileJob.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files("
    "session_id, directory_id, relative_path, path_key, volume_serial, file_id, "
    "media_type, state, created_ms, updated_ms) "
    "VALUES(?, ?, 'a.jpg', ?, ?, ?, 1, 0, 100, 100)"));
  fileJob.addBindValue(sessionId);
  fileJob.addBindValue(id);
  fileJob.addBindValue(bytes(5, '\x66'));
  fileJob.addBindValue(bytes(8, '\x33'));
  fileJob.addBindValue(bytes(16, '\x77'));
  QVERIFY2(fileJob.exec(), qPrintable(fileJob.lastError().text()));

  QSqlQuery change(database);
  change.prepare(QStringLiteral(
    "INSERT INTO scan_change_queue("
    "session_id, volume_key, usn, reason_mask, file_id, parent_file_id, "
    "change_kind, state) VALUES(?, ?, 11, 1, ?, ?, 1, 0)"));
  change.addBindValue(sessionId);
  change.addBindValue(bytes(8, '\x22'));
  change.addBindValue(bytes(16, '\x77'));
  change.addBindValue(bytes(16, '\x55'));
  QVERIFY2(change.exec(), qPrintable(change.lastError().text()));

  QVERIFY(exec(
    database,
    QStringLiteral(
      "INSERT INTO scan_directory_completion_queue(session_id,directory_id,queued_ms) "
      "VALUES(%1,%2,100)")
      .arg(sessionId)
      .arg(id)));

  QVERIFY(exec(
    database,
    QStringLiteral(
      "INSERT INTO scan_directory_issues("
      "session_id,scope_ordinal,scope_path_key,directory_path_key,scope_locator,"
      "directory_locator,reason_category,reason_text,first_seen_ms,last_seen_ms) "
      "VALUES(%1,0,X'01',X'02','C:/scope','C:/scope/failed',3,'failure',1,1)")
      .arg(sessionId)));
  QVERIFY(exec(
    database, QStringLiteral("DELETE FROM scan_discovery_sessions WHERE id = %1").arg(sessionId)));
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs")), qint64{0});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_directory_completion_queue")),
    qint64{0});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files")), qint64{0});
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_change_queue")), qint64{0});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_volumes")), qint64{0});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues")), qint64{1});
}

void DurableScanStateTests::leaseAndJournalCheckpointRollbackTogether()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QVERIFY(database.transaction());
  QSqlQuery lease(database);
  lease.prepare(QStringLiteral(
    "UPDATE scan_discovery_dirs SET state = 1, lease_token = ? "
    "WHERE session_id = ? AND state = 0"));
  lease.addBindValue(bytes(16, '\x7f'));
  lease.addBindValue(sessionId);
  QVERIFY2(lease.exec(), qPrintable(lease.lastError().text()));

  QSqlQuery checkpoint(database);
  checkpoint.prepare(QStringLiteral(
    "UPDATE scan_discovery_volumes SET cursor_usn = 11 "
    "WHERE session_id = ? AND volume_key = ? AND cursor_usn = 10"));
  checkpoint.addBindValue(sessionId);
  checkpoint.addBindValue(bytes(8, '\x22'));
  QVERIFY2(checkpoint.exec(), qPrintable(checkpoint.lastError().text()));

  QVERIFY(database.rollback());
  QCOMPARE(scalar(database, QStringLiteral("SELECT state FROM scan_discovery_dirs")), qint64{0});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT cursor_usn FROM scan_discovery_volumes")), qint64{10});
}

void DurableScanStateTests::interruptedLeasesRecoverToPending()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QSqlQuery directoryId(database);
  QVERIFY(directoryId.exec(QStringLiteral("SELECT id FROM scan_discovery_dirs")));
  QVERIFY(directoryId.next());
  const qint64 id = directoryId.value(0).toLongLong();

  QSqlQuery leaseDirectory(database);
  leaseDirectory.prepare(
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET state = 1, lease_token = ?, pending_file_jobs = 7 "
      "WHERE id = ?"));
  leaseDirectory.addBindValue(bytes(16, '\x7f'));
  leaseDirectory.addBindValue(id);
  QVERIFY(leaseDirectory.exec());

  QSqlQuery enumeratedDirectory(database);
  enumeratedDirectory.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id, scope_ordinal, generation, relative_path, relative_path_key, volume_key, "
    "directory_file_id, state, pending_file_jobs) "
    "VALUES(?, 0, 1, 'enumerated', ?, ?, ?, 2, 1)"));
  enumeratedDirectory.addBindValue(sessionId);
  enumeratedDirectory.addBindValue(bytes(7, '\x58'));
  enumeratedDirectory.addBindValue(bytes(8, '\x22'));
  enumeratedDirectory.addBindValue(bytes(16, '\x59'));
  QVERIFY2(enumeratedDirectory.exec(), qPrintable(enumeratedDirectory.lastError().text()));
  const qint64 enumeratedId = enumeratedDirectory.lastInsertId().toLongLong();
  QVERIFY(enumeratedId > 0);

  QSqlQuery fileJob(database);
  fileJob.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files("
    "session_id, directory_id, relative_path, path_key, volume_serial, file_id, "
    "media_type, state, created_ms, updated_ms) "
    "VALUES(?, ?, 'leased.jpg', ?, ?, ?, 1, 1, 100, 100)"));
  fileJob.addBindValue(sessionId);
  fileJob.addBindValue(enumeratedId);
  fileJob.addBindValue(bytes(6, '\x61'));
  fileJob.addBindValue(bytes(8, '\x33'));
  fileJob.addBindValue(bytes(16, '\x62'));
  QVERIFY2(fileJob.exec(), qPrintable(fileJob.lastError().text()));

  QString error;
  QVERIFY2(dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id = 1")),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT pending_file_jobs FROM scan_discovery_dirs WHERE id = 1")),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE lease_token IS NOT NULL")),
    qint64{0});
  QCOMPARE(scalar(database, QStringLiteral("SELECT state FROM scan_discovery_files")), qint64{0});

  // Startup recovery is deliberately idempotent.
  QVERIFY2(dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  QCOMPARE(scalar(database, QStringLiteral("SELECT state FROM scan_discovery_dirs")), qint64{0});
}

void DurableScanStateTests::interruptedRecoveryUsesSessionScopedLeaseIndexesAndPreservesPeerFrontiers()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();

  const QByteArray interruptedVolumeKey = bytes(8, '\x22');
  const QByteArray interruptedVolumeSerial = bytes(8, '\x33');
  QString fixtureError;

  // Keep the fixture's child/file/spool rows explicit.  The rows below are
  // intentionally spread across many sessions so a recovery query that
  // drops the leading session_id predicate is both visible in EXPLAIN and
  // observable as corruption of a live peer frontier.
  const auto insertDirectory = [&](
    const qint64 sessionId,
    const QByteArray& volumeKey,
    const qint64 parentDirectoryId,
    const QString& relativePath,
    const QByteArray& relativePathKey,
    const QByteArray& directoryFileId,
    const int state,
    const qint64 pendingFileJobs,
    const QByteArray& leaseToken) {
    QSqlQuery row(database);
    if (!row.prepare(QStringLiteral(
          "INSERT INTO scan_discovery_dirs(session_id,scope_ordinal,generation,relative_path,"
          "relative_path_key,volume_key,directory_file_id,parent_directory_id,state,lease_token,"
          "pending_file_jobs) VALUES(?,0,1,?,?,?,?,?,?,?,?)")))
    {
      fixtureError = row.lastError().text();
      return qint64{0};
    }
    row.addBindValue(sessionId);
    row.addBindValue(relativePath);
    row.addBindValue(relativePathKey);
    row.addBindValue(volumeKey);
    row.addBindValue(directoryFileId);
    row.addBindValue(parentDirectoryId);
    row.addBindValue(state);
    row.addBindValue(state == 1 ? QVariant(leaseToken) : QVariant());
    row.addBindValue(pendingFileJobs);
    if (!row.exec())
    {
      fixtureError = row.lastError().text();
      return qint64{0};
    }
    return row.lastInsertId().toLongLong();
  };
  const auto insertFile = [&](
    const qint64 sessionId,
    const qint64 directoryId,
    const QString& relativePath,
    const QByteArray& pathKey,
    const QByteArray& volumeSerial,
    const QByteArray& fileId,
    const QByteArray& parentFileId,
    const int state) {
    QSqlQuery row(database);
    if (!row.prepare(QStringLiteral(
          "INSERT INTO scan_discovery_files(session_id,directory_id,relative_path,path_key,"
          "volume_serial,file_id,parent_volume_serial,parent_file_id,media_type,state,"
          "created_ms,updated_ms) VALUES(?,?,?,?,?,?,?, ?,1,?,100,100)")))
    {
      fixtureError = row.lastError().text();
      return false;
    }
    row.addBindValue(sessionId);
    row.addBindValue(directoryId);
    row.addBindValue(relativePath);
    row.addBindValue(pathKey);
    row.addBindValue(volumeSerial);
    row.addBindValue(fileId);
    row.addBindValue(volumeSerial);
    row.addBindValue(parentFileId);
    row.addBindValue(state);
    if (!row.exec())
    {
      fixtureError = row.lastError().text();
      return false;
    }
    return true;
  };
  const auto insertSpool = [&](
    const qint64 sessionId,
    const qint64 directoryId,
    const QString& relativePath,
    const QByteArray& pathKey,
    const QByteArray& volumeSerial,
    const QByteArray& fileId,
    const QByteArray& parentFileId) {
    QSqlQuery row(database);
    if (!row.prepare(QStringLiteral(
          "INSERT INTO scan_discovery_file_spool(session_id,directory_id,entry_kind,entry_key,relative_path,"
          "volume_serial,file_id,parent_volume_serial,parent_file_id,media_type,size_bytes,"
          "file_created_ms,file_modified_ms,file_accessed_ms,attributes,created_ms,updated_ms) "
          "VALUES(?,?,1,?,?,?,?,?,?,1,0,0,0,0,0,100,100)")))
    {
      fixtureError = row.lastError().text();
      return false;
    }
    row.addBindValue(sessionId);
    row.addBindValue(directoryId);
    row.addBindValue(pathKey);
    row.addBindValue(relativePath);
    row.addBindValue(volumeSerial);
    row.addBindValue(fileId);
    row.addBindValue(volumeSerial);
    row.addBindValue(parentFileId);
    if (!row.exec())
    {
      fixtureError = row.lastError().text();
      return false;
    }
    return true;
  };

  const qint64 interruptedSessionId = seedSession(database, bytes(32, '\x31'));
  QVERIFY(interruptedSessionId > 0);
  QVERIFY(seedIncludedScope(database, interruptedSessionId, QStringLiteral("C:/interrupted")));
  QSqlQuery interruptedVolume(database);
  QVERIFY(interruptedVolume.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_volumes(session_id,volume_key,volume_serial,journal_supported,"
    "journal_id,baseline_usn,cursor_usn,fence_usn,state) VALUES(?,?,?,0,?,10,10,0,1)")));
  interruptedVolume.addBindValue(interruptedSessionId);
  interruptedVolume.addBindValue(interruptedVolumeKey);
  interruptedVolume.addBindValue(interruptedVolumeSerial);
  interruptedVolume.bindValue(3, QVariant());
  QVERIFY2(interruptedVolume.exec(), qPrintable(interruptedVolume.lastError().text()));

  QSqlQuery interruptedRoot(database);
  QVERIFY(interruptedRoot.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs(session_id,scope_ordinal,generation,relative_path,"
    "relative_path_key,volume_key,directory_file_id,state,lease_token,pending_file_jobs) "
    "VALUES(?,0,1,'',?,?,?,?,?,?)")));
  interruptedRoot.addBindValue(interruptedSessionId);
  interruptedRoot.addBindValue(QByteArray(1, '\x00'));
  interruptedRoot.addBindValue(interruptedVolumeKey);
  interruptedRoot.addBindValue(bytes(16, '\x55'));
  interruptedRoot.addBindValue(1);
  interruptedRoot.addBindValue(bytes(16, '\x7f'));
  interruptedRoot.addBindValue(7);
  QVERIFY2(interruptedRoot.exec(), qPrintable(interruptedRoot.lastError().text()));
  const qint64 interruptedRootId = interruptedRoot.lastInsertId().toLongLong();
  QVERIFY(interruptedRootId > 0);

  const qint64 interruptedChildId = insertDirectory(
    interruptedSessionId,
    interruptedVolumeKey,
    interruptedRootId,
    QStringLiteral("child"),
    QByteArrayLiteral("interrupted-child"),
    bytes(16, '\x56'),
    2,
    1,
    {});
  QVERIFY2(interruptedChildId > 0, qPrintable(fixtureError));
  const qint64 interruptedGrandchildId = insertDirectory(
    interruptedSessionId,
    interruptedVolumeKey,
    interruptedChildId,
    QStringLiteral("grandchild"),
    QByteArrayLiteral("interrupted-grandchild"),
    bytes(16, '\x57'),
    2,
    0,
    {});
  QVERIFY2(interruptedGrandchildId > 0, qPrintable(fixtureError));
  QVERIFY2(insertFile(
    interruptedSessionId,
    interruptedRootId,
    QStringLiteral("root-leased.jpg"),
    QByteArrayLiteral("interrupted-root-file"),
    interruptedVolumeSerial,
    bytes(16, '\x58'),
    bytes(16, '\x55'),
    1), qPrintable(fixtureError));
  QVERIFY2(insertFile(
    interruptedSessionId,
    interruptedGrandchildId,
    QStringLiteral("grandchild-file.jpg"),
    QByteArrayLiteral("interrupted-grandchild-file"),
    interruptedVolumeSerial,
    bytes(16, '\x59'),
    bytes(16, '\x57'),
    0), qPrintable(fixtureError));
  QVERIFY2(insertSpool(
    interruptedSessionId,
    interruptedRootId,
    QStringLiteral("root-spool.jpg"),
    QByteArrayLiteral("interrupted-root-spool"),
    interruptedVolumeSerial,
    bytes(16, '\x5a'),
    bytes(16, '\x55')), qPrintable(fixtureError));
  QVERIFY2(insertSpool(
    interruptedSessionId,
    interruptedGrandchildId,
    QStringLiteral("grandchild-spool.jpg"),
    QByteArrayLiteral("interrupted-grandchild-spool"),
    interruptedVolumeSerial,
    bytes(16, '\x5b'),
    bytes(16, '\x57')), qPrintable(fixtureError));

  // A second, journal-backed volume in the interrupted session remains a
  // valid completion candidate.  Its leased file must be returned, and its
  // completion must be drained while peer sessions are handled independently.
  const qint64 readyDirectoryId = seedSuccessorVolumeAndDirectory(
    database,
    interruptedSessionId,
    1,
    bytes(8, '\x44'),
    bytes(8, '\x45'),
    bytes(8, '\x46'),
    bytes(16, '\x66'));
  QVERIFY2(readyDirectoryId > 0, qPrintable(fixtureError));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET pending_file_jobs=0 WHERE id=%1").arg(readyDirectoryId)));
  QVERIFY2(insertFile(
    interruptedSessionId,
    readyDirectoryId,
    QStringLiteral("ready-leased.jpg"),
    QByteArrayLiteral("ready-leased-file"),
    bytes(8, '\x45'),
    bytes(16, '\x67'),
    bytes(16, '\x66'),
    1), qPrintable(fixtureError));

  // This peer has an active journal-backed lease.  Its child, file, and spool
  // rows are deliberately shaped like the interrupted rows; startup recovery
  // must return this abandoned lease too, even though it is not the fallback
  // session that triggered the recovery pass.
  const qint64 peerSessionId = seedSession(database, bytes(32, '\x32'));
  QVERIFY(peerSessionId > 0);
  QVERIFY(seedIncludedScope(database, peerSessionId, QStringLiteral("C:/peer")));
  QVERIFY(seedVolumeAndDirectory(database, peerSessionId));
  const qint64 peerRootId = scalar(
    database,
    QStringLiteral("SELECT id FROM scan_discovery_dirs WHERE session_id=%1").arg(peerSessionId));
  QVERIFY(peerRootId > 0);
  const qint64 peerLeasedDirectoryId = insertDirectory(
    peerSessionId,
    interruptedVolumeKey,
    peerRootId,
    QStringLiteral("peer-leased"),
    QByteArrayLiteral("peer-leased-directory"),
    bytes(16, '\x68'),
    1,
    4,
    bytes(16, '\x79'));
  QVERIFY2(peerLeasedDirectoryId > 0, qPrintable(fixtureError));
  const qint64 peerGrandchildId = insertDirectory(
    peerSessionId,
    interruptedVolumeKey,
    peerLeasedDirectoryId,
    QStringLiteral("peer-grandchild"),
    QByteArrayLiteral("peer-grandchild-directory"),
    bytes(16, '\x69'),
    2,
    0,
    {});
  QVERIFY2(peerGrandchildId > 0, qPrintable(fixtureError));
  QVERIFY2(insertFile(
    peerSessionId,
    peerLeasedDirectoryId,
    QStringLiteral("peer-leased.jpg"),
    QByteArrayLiteral("peer-leased-file"),
    interruptedVolumeSerial,
    bytes(16, '\x6a'),
    bytes(16, '\x68'),
    1), qPrintable(fixtureError));
  QVERIFY2(insertSpool(
    peerSessionId,
    peerLeasedDirectoryId,
    QStringLiteral("peer-spool.jpg"),
    QByteArrayLiteral("peer-spool-file"),
    interruptedVolumeSerial,
    bytes(16, '\x6b'),
    bytes(16, '\x68')), qPrintable(fixtureError));
  const qint64 peerReadyDirectoryId = insertDirectory(
    peerSessionId,
    interruptedVolumeKey,
    peerRootId,
    QStringLiteral("peer-ready"),
    QByteArrayLiteral("peer-ready-directory"),
    bytes(16, '\x6d'),
    2,
    0,
    {});
  QVERIFY2(peerReadyDirectoryId > 0, qPrintable(fixtureError));

  // A zero-lease session with no ready work is a control: its root and empty
  // completion queue must remain unchanged while other sessions are repaired.
  const qint64 zeroLeaseSessionId = seedSession(database, bytes(32, '\x33'));
  QVERIFY(zeroLeaseSessionId > 0);
  QVERIFY(seedIncludedScope(database, zeroLeaseSessionId, QStringLiteral("C:/zero-lease")));
  QVERIFY(seedVolumeAndDirectory(database, zeroLeaseSessionId));
  const qint64 zeroLeaseRootId = scalar(
    database,
    QStringLiteral("SELECT id FROM scan_discovery_dirs WHERE session_id=%1")
      .arg(zeroLeaseSessionId));
  QVERIFY(zeroLeaseRootId > 0);

  // Keep a realistic amount of unrelated durable data behind the zero-lease
  // control.  A global state=1 scan still walks this table even though none of
  // these 60k rows can be recovered; the scoped primary-key probe should skip
  // them without changing their state.
  constexpr int kUnrelatedFileRows = 60'000;
  QSqlQuery unrelatedFiles(database);
  QVERIFY(unrelatedFiles.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files(session_id,directory_id,relative_path,path_key,"
    "volume_serial,file_id,parent_volume_serial,parent_file_id,media_type,state,created_ms,"
    "updated_ms) VALUES(?,?,?,?,?,?,?, ?,1,0,100,100)")));
  QVERIFY(database.transaction());
  bool unrelatedRowsSeeded = true;
  for (int rowIndex = 0; rowIndex < kUnrelatedFileRows; ++rowIndex)
  {
    const QByteArray pathKey = QByteArrayLiteral("zero-file-") + QByteArray::number(rowIndex);
    unrelatedFiles.bindValue(0, zeroLeaseSessionId);
    unrelatedFiles.bindValue(1, zeroLeaseRootId);
    unrelatedFiles.bindValue(2, QStringLiteral("zero-file-%1.bin").arg(rowIndex));
    unrelatedFiles.bindValue(3, pathKey);
    unrelatedFiles.bindValue(4, interruptedVolumeSerial);
    unrelatedFiles.bindValue(5, bytes(16, static_cast<char>(rowIndex & 0x7f)));
    unrelatedFiles.bindValue(6, interruptedVolumeSerial);
    unrelatedFiles.bindValue(7, bytes(16, '\x55'));
    if (!unrelatedFiles.exec())
    {
      fixtureError = unrelatedFiles.lastError().text();
      unrelatedRowsSeeded = false;
      break;
    }
    unrelatedFiles.finish();
  }
  if (unrelatedRowsSeeded)
  {
    QVERIFY2(database.commit(), qPrintable(database.lastError().text()));
  }
  else
  {
    static_cast<void>(database.rollback());
    QVERIFY2(unrelatedRowsSeeded, qPrintable(fixtureError));
  }
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1")
        .arg(zeroLeaseSessionId)),
    qint64{kUnrelatedFileRows});

  QVector<qint64> noisySessionIds;
  noisySessionIds.reserve(8);
  for (int sessionIndex = 0; sessionIndex < 8; ++sessionIndex)
  {
    const qint64 noisySessionId = seedSession(
      database,
      bytes(32, static_cast<char>(0x40 + sessionIndex)));
    QVERIFY(noisySessionId > 0);
    noisySessionIds.push_back(noisySessionId);
    QVERIFY(seedIncludedScope(
      database,
      noisySessionId,
      QStringLiteral("C:/noise-%1").arg(sessionIndex)));
    QVERIFY(seedVolumeAndDirectory(database, noisySessionId));
    const qint64 noisyRootId = scalar(
      database,
      QStringLiteral("SELECT id FROM scan_discovery_dirs WHERE session_id=%1")
        .arg(noisySessionId));
    QVERIFY(noisyRootId > 0);
    for (int rowIndex = 0; rowIndex < 8; ++rowIndex)
    {
      const QByteArray prefix = QByteArray("noise-")
                                + QByteArray::number(sessionIndex)
                                + QByteArrayLiteral("-") + QByteArray::number(rowIndex);
      const qint64 noisyDirectoryId = insertDirectory(
        noisySessionId,
        interruptedVolumeKey,
        noisyRootId,
        QString::fromLatin1(prefix),
        prefix + QByteArrayLiteral("-directory"),
        bytes(16, static_cast<char>(0x70 + rowIndex)),
        1,
        1,
        bytes(16, static_cast<char>(0x90 + rowIndex)));
      QVERIFY2(noisyDirectoryId > 0, qPrintable(fixtureError));
      const qint64 noisyGrandchildId = insertDirectory(
        noisySessionId,
        interruptedVolumeKey,
        noisyDirectoryId,
        QString::fromLatin1(prefix + QByteArrayLiteral("-child")),
        prefix + QByteArrayLiteral("-child-directory"),
        bytes(16, static_cast<char>(0xa0 + rowIndex)),
        2,
        0,
        {});
      QVERIFY2(noisyGrandchildId > 0, qPrintable(fixtureError));
      QVERIFY2(insertFile(
        noisySessionId,
        noisyDirectoryId,
        QString::fromLatin1(prefix + QByteArrayLiteral(".jpg")),
        prefix + QByteArrayLiteral("-file"),
        interruptedVolumeSerial,
        bytes(16, static_cast<char>(0xb0 + rowIndex)),
        bytes(16, static_cast<char>(0x70 + rowIndex)),
        1), qPrintable(fixtureError));
      QVERIFY2(insertSpool(
        noisySessionId,
        noisyDirectoryId,
        QString::fromLatin1(prefix + QByteArrayLiteral("-spool.jpg")),
        prefix + QByteArrayLiteral("-spool"),
        interruptedVolumeSerial,
        bytes(16, static_cast<char>(0xc0 + rowIndex)),
        bytes(16, static_cast<char>(0x70 + rowIndex))), qPrintable(fixtureError));
    }
  }

  QStringList noisySessionIdText;
  for (const qint64 noisySessionId : noisySessionIds)
  {
    noisySessionIdText.push_back(QString::number(noisySessionId));
  }
  const QString noisySessionList = noisySessionIdText.join(QLatin1Char(','));
  const qint64 noisyLeasedDirectoriesBefore = scalar(
    database,
    QStringLiteral(
      "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id IN (%1) AND state=1")
      .arg(noisySessionList));
  const qint64 noisyLeasedFilesBefore = scalar(
    database,
    QStringLiteral(
      "SELECT COUNT(*) FROM scan_discovery_files WHERE session_id IN (%1) AND state=1")
      .arg(noisySessionList));
  const qint64 noisySpoolRowsBefore = scalar(
    database,
    QStringLiteral(
      "SELECT COUNT(*) FROM scan_discovery_file_spool WHERE session_id IN (%1)")
      .arg(noisySessionList));
  QCOMPARE(noisyLeasedDirectoriesBefore, qint64{64});
  QCOMPARE(noisyLeasedFilesBefore, qint64{64});
  QCOMPARE(noisySpoolRowsBefore, qint64{64});

  // Compile the actual UPDATE/INSERT shapes against a many-session frontier.
  // The leading session_id equality must keep every recovery mutation on the
  // existing primary scoped indexes instead of scanning a global state=1 or
  // ready-directory lane.
  const auto explainPlan = [&](const QString& statement, const QVariantList& values) {
    QSqlQuery plan(database);
    if (!plan.prepare(QStringLiteral("EXPLAIN QUERY PLAN ") + statement))
    {
      return QStringLiteral("ERROR: ") + plan.lastError().text();
    }
    for (int index = 0; index < values.size(); ++index)
    {
      plan.bindValue(index, values.at(index));
    }
    if (!plan.exec())
    {
      return QStringLiteral("ERROR: ") + plan.lastError().text();
    }
    QStringList details;
    while (plan.next())
    {
      details.push_back(plan.value(3).toString());
    }
    return details.join(QStringLiteral(" | "));
  };

  const QString directoryResetPlan = explainPlan(
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET state=0,lease_token=NULL,pending_file_jobs=0,"
      "retry_count=retry_count+1 WHERE session_id=? AND state=1"),
    {interruptedSessionId});
  QVERIFY2(
    directoryResetPlan.contains(QStringLiteral("SEARCH"), Qt::CaseInsensitive),
    qPrintable(directoryResetPlan));
  QVERIFY2(
    directoryResetPlan.contains(QStringLiteral("idx_scan_discovery_dirs_frontier")),
    qPrintable(directoryResetPlan));
  QVERIFY2(
    !directoryResetPlan.contains(QStringLiteral("SCAN scan_discovery_dirs"), Qt::CaseInsensitive),
    qPrintable(directoryResetPlan));

  const QString fileResetPlan = explainPlan(
    QStringLiteral(
      "UPDATE scan_discovery_files SET state=0,retry_count=retry_count+1,"
      "updated_ms=100 WHERE session_id=? AND state=1"),
    {interruptedSessionId});
  QVERIFY2(
    fileResetPlan.contains(QStringLiteral("SEARCH"), Qt::CaseInsensitive),
    qPrintable(fileResetPlan));
  QVERIFY2(
    fileResetPlan.contains(QStringLiteral("idx_scan_discovery_files_pending")),
    qPrintable(fileResetPlan));
  QVERIFY2(
    !fileResetPlan.contains(QStringLiteral("SCAN scan_discovery_files"), Qt::CaseInsensitive),
    qPrintable(fileResetPlan));

  const QString childDeletePlan = explainPlan(
    QStringLiteral(
      "DELETE FROM scan_discovery_dirs INDEXED BY idx_scan_discovery_dirs_parent_state "
      "WHERE session_id=? AND parent_directory_id IN("
      "SELECT id FROM scan_discovery_dirs WHERE session_id=? AND state=1)"),
    {interruptedSessionId, interruptedSessionId});
  QVERIFY2(
    childDeletePlan.contains(QStringLiteral("idx_scan_discovery_dirs_frontier")),
    qPrintable(childDeletePlan));
  QVERIFY2(
    childDeletePlan.contains(QStringLiteral("idx_scan_discovery_dirs_parent_state")),
    qPrintable(childDeletePlan));
  QVERIFY2(
    !childDeletePlan.contains(QStringLiteral("SCAN scan_discovery_dirs"), Qt::CaseInsensitive),
    qPrintable(childDeletePlan));

  const QString fileDeletePlan = explainPlan(
    QStringLiteral(
      "DELETE FROM scan_discovery_files INDEXED BY idx_scan_discovery_files_directory "
      "WHERE session_id=? AND directory_id IN("
      "SELECT id FROM scan_discovery_dirs WHERE session_id=? AND state=1)"),
    {interruptedSessionId, interruptedSessionId});
  QVERIFY2(
    fileDeletePlan.contains(QStringLiteral("idx_scan_discovery_dirs_frontier")),
    qPrintable(fileDeletePlan));
  QVERIFY2(
    fileDeletePlan.contains(QStringLiteral("idx_scan_discovery_files_directory")),
    qPrintable(fileDeletePlan));
  QVERIFY2(
    !fileDeletePlan.contains(QStringLiteral("SCAN scan_discovery_dirs"), Qt::CaseInsensitive),
    qPrintable(fileDeletePlan));
  QVERIFY2(
    !fileDeletePlan.contains(QStringLiteral("SCAN scan_discovery_files"), Qt::CaseInsensitive),
    qPrintable(fileDeletePlan));

  const QString spoolDeletePlan = explainPlan(
    QStringLiteral(
      "DELETE FROM scan_discovery_file_spool "
      "WHERE session_id=? AND directory_id IN("
      "SELECT id FROM scan_discovery_dirs WHERE session_id=? AND state=1)"),
    {interruptedSessionId, interruptedSessionId});
  QVERIFY2(
    spoolDeletePlan.contains(QStringLiteral("idx_scan_discovery_dirs_frontier")),
    qPrintable(spoolDeletePlan));
  QVERIFY2(
    spoolDeletePlan.contains(QStringLiteral("PRIMARY KEY")),
    qPrintable(spoolDeletePlan));
  QVERIFY2(
    !spoolDeletePlan.contains(QStringLiteral("SCAN scan_discovery_dirs"), Qt::CaseInsensitive),
    qPrintable(spoolDeletePlan));
  QVERIFY2(
    !spoolDeletePlan.contains(QStringLiteral("SCAN scan_discovery_file_spool"), Qt::CaseInsensitive),
    qPrintable(spoolDeletePlan));

  const QString completionPlan = explainPlan(
    QStringLiteral(
      "INSERT OR IGNORE INTO scan_directory_completion_queue(session_id,directory_id,queued_ms) "
      "SELECT session_id,id,100 FROM scan_discovery_dirs "
      "WHERE session_id=? AND state=2 AND pending_file_jobs=0"),
    {interruptedSessionId});
  QVERIFY2(
    completionPlan.contains(QStringLiteral("SEARCH"), Qt::CaseInsensitive),
    qPrintable(completionPlan));
  QVERIFY2(
    completionPlan.contains(QStringLiteral("idx_scan_discovery_dirs_ready_completion")),
    qPrintable(completionPlan));
  QVERIFY2(
    !completionPlan.contains(QStringLiteral("SCAN scan_discovery_dirs"), Qt::CaseInsensitive),
    qPrintable(completionPlan));

  QString error;
  QVERIFY2(dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));

  // The interrupted volume is rebuilt from its root; all descendants and
  // direct file/spool rows from the abandoned frontier are gone, while the
  // unrelated journal volume's file is returned to Pending and completed.
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1 AND volume_key=X'2222222222222222'")
        .arg(interruptedSessionId)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT state FROM scan_discovery_dirs WHERE session_id=%1 AND volume_key=X'2222222222222222'")
        .arg(interruptedSessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE id IN(%1,%2,%3)")
        .arg(interruptedRootId)
        .arg(interruptedChildId)
        .arg(interruptedGrandchildId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1 AND volume_serial=X'3333333333333333'")
        .arg(interruptedSessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool WHERE session_id=%1")
        .arg(interruptedSessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id=%1").arg(readyDirectoryId)),
    qint64{3});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT state FROM scan_discovery_files WHERE session_id=%1 AND relative_path='ready-leased.jpg'")
        .arg(interruptedSessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_directory_completion_queue WHERE session_id=%1")
        .arg(interruptedSessionId)),
    qint64{0});

  // The active peer and all noisy sessions are recovered through the same
  // session-scoped statements.  Their abandoned leased directories are
  // returned, while descendants/files/spool rows beneath those leases are
  // removed exactly as they are for the interrupted fallback frontier.
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id=%1")
        .arg(peerLeasedDirectoryId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE id=%1").arg(peerGrandchildId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1 AND relative_path='peer-leased.jpg'")
        .arg(peerSessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool WHERE session_id=%1")
        .arg(peerSessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id=%1").arg(peerReadyDirectoryId)),
    qint64{3});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id IN (%1) AND state=1")
        .arg(noisySessionList)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_files WHERE session_id IN (%1)")
        .arg(noisySessionList)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool WHERE session_id IN (%1)")
        .arg(noisySessionList)),
    qint64{0});

  // Completion insertion and queue draining still cover every session's
  // existing ready frontier, while the zero-lease control remains unchanged.
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id=%1").arg(zeroLeaseRootId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1")
        .arg(zeroLeaseSessionId)),
    qint64{kUnrelatedFileRows});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_directory_completion_queue WHERE session_id=%1")
        .arg(zeroLeaseSessionId)),
    qint64{0});

  QVERIFY2(dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id=%1").arg(zeroLeaseRootId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id=%1")
        .arg(peerLeasedDirectoryId)),
    qint64{0});
}

void DurableScanStateTests::abandonedDirectoryLeaseRepeatsExactlyOnceAfterRecovery()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QString error;
  const auto firstLease =
    dedup::DurableScanState::leaseNextDirectory(
      database, sessionId, bytes(16, '\x31'), &error);
  QVERIFY2(firstLease.has_value(), qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT retry_count FROM scan_discovery_dirs WHERE id = %1")
        .arg(firstLease->id)),
    qint64{0});

  // A crash immediately after the durable lease may repeat this one directory.
  QVERIFY2(dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id = %1").arg(firstLease->id)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT retry_count FROM scan_discovery_dirs WHERE id = %1")
        .arg(firstLease->id)),
    qint64{1});

  // Re-running startup recovery must not count or create another replay.
  QVERIFY2(dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT retry_count FROM scan_discovery_dirs WHERE id = %1")
        .arg(firstLease->id)),
    qint64{1});
  const auto replayLease =
    dedup::DurableScanState::leaseNextDirectory(
      database, sessionId, bytes(16, '\x32'), &error);
  QVERIFY2(replayLease.has_value(), qPrintable(error));
  QCOMPARE(replayLease->id, firstLease->id);
  QVERIFY2(
    commitEnumeration(
      database, *replayLease, {}, {}, &error),
    qPrintable(error));

  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs")), qint64{1});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE state = 3")),
    qint64{1});
  const auto omittedOrRepeated =
    dedup::DurableScanState::leaseNextDirectory(
      database, sessionId, bytes(16, '\x33'), &error);
  QVERIFY(!omittedOrRepeated.has_value());
  QVERIFY2(error.isEmpty(), qPrintable(error));
}

void DurableScanStateTests::directoryEnumerationRequiresLeaseAndCommitsAtomically()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QString error;
  const QByteArray leaseToken = bytes(16, '\x71');
  const auto leased =
    dedup::DurableScanState::leaseNextDirectory(database, sessionId, leaseToken, &error);
  QVERIFY2(leased.has_value(), qPrintable(error));
  QCOMPARE(leased->leaseToken, leaseToken);

  dedup::DiscoveryChildDirectory child;
  child.relativePath = QStringLiteral("child");
  child.relativePathKey = bytes(5, '\x72');
  child.volumeKey = bytes(8, '\x22');
  child.directoryFileId = bytes(16, '\x73');

  dedup::DiscoveryFileCandidate candidate;
  candidate.relativePath = QStringLiteral("a.jpg");
  candidate.pathKey = bytes(5, '\x74');
  candidate.volumeSerial = bytes(8, '\x33');
  candidate.fileId = bytes(16, '\x75');
  candidate.parentVolumeSerial = bytes(8, '\x33');
  candidate.parentFileId = bytes(16, '\x73');
  candidate.mediaType = dedup::MediaType::Photo;

  dedup::DiscoveryDirectory wrongLease = *leased;
  wrongLease.leaseToken = bytes(16, '\x76');
  QVERIFY(!commitEnumeration(
    database, wrongLease, {child}, {candidate}, &error));
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs")), qint64{1});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files")), qint64{0});
  QCOMPARE(scalar(database, QStringLiteral("SELECT state FROM scan_discovery_dirs")), qint64{1});

  error.clear();
  QVERIFY2(
    commitEnumeration(
      database, *leased, {child}, {candidate}, &error),
    qPrintable(error));
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs")), qint64{2});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files")), qint64{0});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool")), qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id = %1").arg(leased->id)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT pending_file_jobs FROM scan_discovery_dirs WHERE id = %1")
        .arg(leased->id)),
    qint64{1});
  const QVector<dedup::DiscoveryFileCandidate> leasedFiles =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 1, &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(leasedFiles.size(), 1);
  const qint64 leasedFileId = leasedFiles.constFirst().id;
  QVERIFY(!dedup::DurableScanState::finishFileCandidates(
    database, sessionId, {leasedFileId, leasedFileId}, {}, {}, &error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_files WHERE id = %1").arg(leasedFileId)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id = %1").arg(leased->id)),
    qint64{2});

  error.clear();
  QVERIFY2(
    dedup::DurableScanState::finishFileCandidates(
      database, sessionId, {leasedFileId}, {}, {}, &error),
    qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id = %1").arg(leased->id)),
    qint64{2});
}

void DurableScanStateTests::wideDirectoryEnumerationBatchesChildrenWithoutLosingCounts()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QString error;
  const auto leased = dedup::DurableScanState::leaseNextDirectory(
    database, sessionId, bytes(16, '\x61'), &error);
  QVERIFY2(leased.has_value(), qPrintable(error));

  constexpr int childCount = 600;
  QVector<dedup::DiscoveryChildDirectory> children;
  children.reserve(childCount);
  for (int index = 0; index < childCount; ++index)
  {
    QByteArray directoryFileId(16, '\0');
    directoryFileId[0] = static_cast<char>(index & 0xff);
    directoryFileId[1] = static_cast<char>((index >> 8) & 0xff);
    children.push_back(dedup::DiscoveryChildDirectory{
      .relativePath = QStringLiteral("child-%1").arg(index),
      .relativePathKey = QByteArrayLiteral("child-key-") + QByteArray::number(index),
      .volumeKey = bytes(8, '\x22'),
      .directoryFileId = directoryFileId,
    });
  }

  qint64 insertedChildren = -1;
  QVERIFY2(
    dedup::DurableScanState::appendDirectoryEnumerationChunk(
      database, *leased, children, {}, &error, nullptr, &insertedChildren),
    qPrintable(error));
  QCOMPARE(insertedChildren, qint64{childCount});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE parent_directory_id=%1")
        .arg(leased->id)),
    qint64{childCount});

  // Replaying an already committed discovery envelope is idempotent and the
  // inserted-row telemetry must not count rows ignored by the unique key.
  insertedChildren = -1;
  QVERIFY2(
    dedup::DurableScanState::appendDirectoryEnumerationChunk(
      database, *leased, children, {}, &error, nullptr, &insertedChildren),
    qPrintable(error));
  QCOMPARE(insertedChildren, qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE parent_directory_id=%1")
        .arg(leased->id)),
    qint64{childCount});
}

void DurableScanStateTests::compactDiscoveryReconstructsUnicodeAndCaseDistinctLeafPaths()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QString error;
  const auto leased = dedup::DurableScanState::leaseNextDirectory(
    database, sessionId, bytes(16, '\x61'), &error);
  QVERIFY2(leased.has_value(), qPrintable(error));

  const QStringList leafNames{
    QStringLiteral("File.jpg"),
    QStringLiteral("file.jpg"),
    QString::fromUtf8("\xC5\xBB\xC3\xB3\xC5\x82\xC4\x87-\xE6\x9D\xB1\xE4\xBA\xAC.jpg"),
  };
  QVector<dedup::DiscoveryFileCandidate> candidates;
  candidates.reserve(leafNames.size());
  for (qsizetype index = 0; index < leafNames.size(); ++index)
  {
    const QString absolute = QStringLiteral("C:/scope/") + leafNames.at(index);
    const auto pathKey = dedup::binaryPathKeyForDatabase(QStringView(absolute));
    QVERIFY(pathKey.has_value());
    candidates.push_back(dedup::DiscoveryFileCandidate{
      .relativePath = leafNames.at(index),
      .pathKey = *pathKey,
      .volumeSerial = bytes(8, '\x33'),
      .fileId = bytes(16, static_cast<char>(0x70 + index)),
      .parentVolumeSerial = bytes(8, '\x33'),
      .parentFileId = bytes(16, '\x55'),
      .mediaType = dedup::MediaType::Photo,
      .sizeBytes = 100 + index,
    });
  }
  QVERIFY2(
    commitEnumeration(
      database, *leased, {}, candidates, &error),
    qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_file_spool WHERE relative_path IS NULL "
        "AND entry_kind=0 AND leaf_name IS NOT NULL AND entry_key IS NOT NULL")),
    qint64{3});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(DISTINCT entry_key) FROM scan_discovery_file_spool")),
    qint64{3});

  QSqlQuery unicodeKey(database);
  QVERIFY(unicodeKey.prepare(QStringLiteral(
    "SELECT entry_key FROM scan_discovery_file_spool WHERE leaf_name=?")));
  unicodeKey.addBindValue(leafNames.constLast());
  QVERIFY2(unicodeKey.exec() && unicodeKey.next(), qPrintable(unicodeKey.lastError().text()));
  const QByteArray validUnicodeLeafKey = unicodeKey.value(0).toByteArray();
  QVERIFY(!validUnicodeLeafKey.isEmpty());

  QSqlQuery corrupt(database);
  QVERIFY(corrupt.prepare(QStringLiteral(
    "UPDATE scan_discovery_file_spool SET entry_key=X'00' WHERE leaf_name=?")));
  corrupt.addBindValue(leafNames.constLast());
  QVERIFY2(corrupt.exec(), qPrintable(corrupt.lastError().text()));
  QVector<dedup::DiscoveryFileCandidate> rejected =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 3, &error);
  QVERIFY(rejected.isEmpty());
  QVERIFY2(error.contains(QStringLiteral("invalid leaf"), Qt::CaseInsensitive), qPrintable(error));

  QSqlQuery repair(database);
  QVERIFY(repair.prepare(QStringLiteral(
    "UPDATE scan_discovery_file_spool SET entry_key=? WHERE leaf_name=?")));
  repair.addBindValue(validUnicodeLeafKey);
  repair.addBindValue(leafNames.constLast());
  QVERIFY2(repair.exec(), qPrintable(repair.lastError().text()));
  error.clear();
  const QVector<dedup::DiscoveryFileCandidate> reconstructed =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 3, &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(reconstructed.size(), 3);
  QSet<QString> reconstructedNames;
  for (const dedup::DiscoveryFileCandidate& candidate : reconstructed)
  {
    reconstructedNames.insert(candidate.relativePath);
    const auto expectedPathKey = dedup::binaryPathKeyForDatabase(
      QStringView(QStringLiteral("C:/scope/") + candidate.relativePath));
    QVERIFY(expectedPathKey.has_value());
    QCOMPARE(candidate.pathKey, *expectedPathKey);
  }
  QCOMPARE(reconstructedNames, QSet<QString>(leafNames.cbegin(), leafNames.cend()));
}

void DurableScanStateTests::compactJournalOwnerLookupUsesIndexedLeafAndLegacyPredicates()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QString error;
  const auto rootLease = dedup::DurableScanState::leaseNextDirectory(
    database, sessionId, bytes(16, '\x61'), &error);
  QVERIFY2(rootLease.has_value(), qPrintable(error));
  const qint64 rootDirectoryId = rootLease->id;

  const QString rootPath = QStringLiteral("C:/scope/root-live.jpg");
  const QString nestedDirectoryPath = QStringLiteral("C:/scope/nested");
  const QString nestedPath = QStringLiteral("C:/scope/nested/nested-live.jpg");
  const auto rootPathKey = dedup::binaryPathKeyForDatabase(QStringView(rootPath));
  const auto nestedDirectoryKey =
    dedup::binaryPathKeyForDatabase(QStringView(nestedDirectoryPath));
  const auto nestedPathKey = dedup::binaryPathKeyForDatabase(QStringView(nestedPath));
  QVERIFY(rootPathKey.has_value());
  QVERIFY(nestedDirectoryKey.has_value());
  QVERIFY(nestedPathKey.has_value());

  const dedup::DiscoveryChildDirectory nestedDirectory{
    .relativePath = QStringLiteral("nested"),
    .relativePathKey = *nestedDirectoryKey,
    .volumeKey = bytes(8, '\x22'),
    .directoryFileId = bytes(16, '\x66'),
  };
  const dedup::DiscoveryFileCandidate rootFile{
    .relativePath = QStringLiteral("root-live.jpg"),
    .pathKey = *rootPathKey,
    .volumeSerial = bytes(8, '\x33'),
    .fileId = bytes(16, '\x67'),
    .parentVolumeSerial = bytes(8, '\x33'),
    .parentFileId = bytes(16, '\x55'),
    .mediaType = dedup::MediaType::Photo,
    .sizeBytes = 10,
  };
  qint64 insertedFiles = 0;
  qint64 insertedChildren = 0;
  QVERIFY2(
    dedup::DurableScanState::appendDirectoryEnumerationChunk(
      database,
      *rootLease,
      {nestedDirectory},
      {rootFile},
      &error,
      &insertedFiles,
      &insertedChildren),
    qPrintable(error));
  QCOMPARE(insertedFiles, qint64{1});
  QCOMPARE(insertedChildren, qint64{1});

  const qint64 nestedDirectoryId = scalar(
    database,
    QStringLiteral(
      "SELECT id FROM scan_discovery_dirs WHERE session_id=%1 AND relative_path='nested'")
      .arg(sessionId));
  QVERIFY(nestedDirectoryId > rootDirectoryId);
  const QByteArray nestedLeaseToken = QByteArrayLiteral("compact-nested-lease");
  QSqlQuery leaseNested(database);
  leaseNested.prepare(QStringLiteral(
    "UPDATE scan_discovery_dirs SET state=1,lease_token=? "
    "WHERE id=? AND session_id=? AND state=0"));
  leaseNested.addBindValue(nestedLeaseToken);
  leaseNested.addBindValue(nestedDirectoryId);
  leaseNested.addBindValue(sessionId);
  QVERIFY2(leaseNested.exec() && leaseNested.numRowsAffected() == 1, qPrintable(leaseNested.lastError().text()));
  const dedup::DiscoveryDirectory leasedNested{
    .id = nestedDirectoryId,
    .sessionId = sessionId,
    .scopeOrdinal = 0,
    .generation = 1,
    .relativePath = QStringLiteral("nested"),
    .relativePathKey = *nestedDirectoryKey,
    .volumeKey = bytes(8, '\x22'),
    .directoryFileId = bytes(16, '\x66'),
    .leaseToken = nestedLeaseToken,
  };
  const dedup::DiscoveryFileCandidate nestedFile{
    .relativePath = QStringLiteral("nested/nested-live.jpg"),
    .pathKey = *nestedPathKey,
    .volumeSerial = bytes(8, '\x33'),
    .fileId = bytes(16, '\x68'),
    .parentVolumeSerial = bytes(8, '\x33'),
    .parentFileId = bytes(16, '\x66'),
    .mediaType = dedup::MediaType::Photo,
    .sizeBytes = 11,
  };
  insertedFiles = 0;
  QVERIFY2(
    dedup::DurableScanState::appendDirectoryEnumerationChunk(
      database, leasedNested, {}, {nestedFile}, &error, &insertedFiles),
    qPrintable(error));
  QCOMPARE(insertedFiles, qint64{1});

  auto rootCandidate = journalCandidateForTest(31);
  rootCandidate.path = rootPath;
  rootCandidate.pathKey = *rootPathKey;
  rootCandidate.relativePath = QStringLiteral("root-live.jpg");
  auto nestedCandidate = journalCandidateForTest(32);
  nestedCandidate.path = nestedPath;
  nestedCandidate.pathKey = *nestedPathKey;
  nestedCandidate.relativePath = QStringLiteral("nested/nested-live.jpg");

  // Compact rows have NULL full-path columns. The indexed leaf lookup must
  // still find both a root child (the X'00' root-directory fallback) and a
  // nested child whose parent locator is reconstructed from the absolute
  // journal path.
  error.clear();
  const auto rootSpoolOwner = dedup::DurableScanState::hasActiveNormalJournalPathOwner(
    database, sessionId, journalCandidateIdentityForTest(), rootCandidate, &error);
  QVERIFY2(rootSpoolOwner.has_value(), qPrintable(error));
  QCOMPARE(*rootSpoolOwner, true);
  error.clear();
  const auto nestedSpoolOwner = dedup::DurableScanState::hasActiveNormalJournalPathOwner(
    database, sessionId, journalCandidateIdentityForTest(), nestedCandidate, &error);
  QVERIFY2(nestedSpoolOwner.has_value(), qPrintable(error));
  QCOMPARE(*nestedSpoolOwner, true);

  // Promote only the root row, then exercise both active states explicitly:
  // state=1 is a leased owner and returnLeasedFileJobs restores state=0 for a
  // pending owner. The compact lookup must reject neither state.
  const QVector<dedup::DiscoveryFileCandidate> firstLease =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 1, &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(firstLease.size(), 1);
  QCOMPARE(firstLease.constFirst().relativePath, QStringLiteral("root-live.jpg"));
  const qint64 rootFileId = firstLease.constFirst().id;
  error.clear();
  const auto rootLeasedOwner = dedup::DurableScanState::hasActiveNormalJournalPathOwner(
    database, sessionId, journalCandidateIdentityForTest(), rootCandidate, &error);
  QVERIFY2(rootLeasedOwner.has_value(), qPrintable(error));
  QCOMPARE(*rootLeasedOwner, true);
  QVERIFY2(
    dedup::DurableScanState::returnLeasedFileJobs(database, sessionId, {rootFileId}, &error),
    qPrintable(error));
  error.clear();
  const auto rootPendingOwner = dedup::DurableScanState::hasActiveNormalJournalPathOwner(
    database, sessionId, journalCandidateIdentityForTest(), rootCandidate, &error);
  QVERIFY2(rootPendingOwner.has_value(), qPrintable(error));
  QCOMPARE(*rootPendingOwner, true);

  const QVector<dedup::DiscoveryFileCandidate> terminalLease =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 1, &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(terminalLease.size(), 1);
  QCOMPARE(terminalLease.constFirst().id, rootFileId);
  QVERIFY2(
    dedup::DurableScanState::finishFileCandidates(
      database, sessionId, {rootFileId}, {}, {}, &error),
    qPrintable(error));
  error.clear();
  const auto rootTerminalOwner = dedup::DurableScanState::hasActiveNormalJournalPathOwner(
    database, sessionId, journalCandidateIdentityForTest(), rootCandidate, &error);
  QVERIFY2(rootTerminalOwner.has_value(), qPrintable(error));
  QCOMPARE(*rootTerminalOwner, false);

  // A terminal normal row leaves the unique plan membership intact but no
  // longer owns validation. A later event for that same path is therefore a
  // fresh journal obligation.
  auto terminalEvent = rootCandidate;
  terminalEvent.sourceUsn = 431;
  terminalEvent.fileId = bytes(16, '\x69');
  dedup::JournalCandidateAdmissionResult admission;
  error.clear();
  QVERIFY2(
    dedup::DurableScanState::admitJournalCandidates(
      database,
      sessionId,
      journalCandidateIdentityForTest(),
      431,
      QStringLiteral("compact-terminal-event"),
      {terminalEvent},
      &admission,
      &error),
    qPrintable(error));
  QCOMPARE(admission.insertedCount, qint64{1});
  QCOMPARE(admission.admittedIds.size(), 1);

  auto explain = [&](const QString& sql) {
    QStringList details;
    QSqlQuery query(database);
    if (!query.exec(sql))
    {
      error = query.lastError().text();
      return QString{};
    }
    while (query.next())
    {
      details.push_back(query.value(3).toString());
    }
    if (query.lastError().isValid())
    {
      error = query.lastError().text();
      return QString{};
    }
    return details.join(QStringLiteral(" | "));
  };

  // Keep the production partial-index predicates in these plans. Without
  // them SQLite is allowed to fall back to a session-wide scan of compact
  // rows whose full-path columns are NULL.
  error.clear();
  const QString legacyPlan = explain(
    QStringLiteral(
      "EXPLAIN QUERY PLAN SELECT 1 FROM scan_discovery_files "
      "WHERE session_id=%1 AND path_key=X'0102' AND state IN (0,1) "
      "AND leaf_key IS NULL AND path_key IS NOT NULL AND length(path_key)>0 "
      "UNION ALL SELECT 1 FROM scan_discovery_file_spool "
      "WHERE session_id=%1 AND entry_kind=1 AND entry_key=X'0102' LIMIT 1")
      .arg(sessionId));
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QVERIFY2(
    legacyPlan.contains(QStringLiteral("idx_scan_discovery_files_full_path_unique")),
    qPrintable(legacyPlan));
  QVERIFY2(
    legacyPlan.contains(QStringLiteral("idx_scan_discovery_file_spool_full_path_unique")),
    qPrintable(legacyPlan));
  QVERIFY2(
    !legacyPlan.contains(QStringLiteral("SCAN scan_discovery_files"), Qt::CaseInsensitive),
    qPrintable(legacyPlan));
  QVERIFY2(
    !legacyPlan.contains(QStringLiteral("SCAN scan_discovery_file_spool"), Qt::CaseInsensitive),
    qPrintable(legacyPlan));

  error.clear();
  const QString leafPlan = explain(
    QStringLiteral(
      "EXPLAIN QUERY PLAN SELECT 1 FROM scan_discovery_files "
      "WHERE session_id=%1 AND directory_id=%2 AND leaf_key=X'4C4B016100' "
      "AND leaf_key IS NOT NULL AND length(leaf_key)>0 AND state IN (0,1) "
      "UNION ALL SELECT 1 FROM scan_discovery_file_spool "
      "WHERE session_id=%1 AND directory_id=%2 AND entry_kind=0 AND entry_key=X'4C4B016100' LIMIT 1")
      .arg(sessionId)
      .arg(rootDirectoryId));
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QVERIFY2(
    leafPlan.contains(QStringLiteral("idx_scan_discovery_files_leaf_unique")),
    qPrintable(leafPlan));
  QVERIFY2(
    leafPlan.contains(QStringLiteral("PRIMARY KEY")),
    qPrintable(leafPlan));
  QVERIFY2(
    !leafPlan.contains(QStringLiteral("SCAN scan_discovery_files"), Qt::CaseInsensitive),
    qPrintable(leafPlan));
  QVERIFY2(
    !leafPlan.contains(QStringLiteral("SCAN scan_discovery_file_spool"), Qt::CaseInsensitive),
    qPrintable(leafPlan));

  error.clear();
  const QString parentPlan = explain(
    QStringLiteral(
      "EXPLAIN QUERY PLAN SELECT id FROM scan_discovery_dirs "
      "WHERE session_id=%1 AND scope_ordinal=0 AND generation=1 "
      "AND relative_path_key IN (X'00',X'00')")
      .arg(sessionId));
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QVERIFY2(
    parentPlan.contains(QStringLiteral("sqlite_autoindex_scan_discovery_dirs_1")),
    qPrintable(parentPlan));
  QVERIFY2(
    !parentPlan.contains(QStringLiteral("SCAN scan_discovery_dirs"), Qt::CaseInsensitive),
    qPrintable(parentPlan));
}

void DurableScanStateTests::compactPromotionDeduplicatesByDirectoryAndLeafKey()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const qint64 rootDirectoryId =
    scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
  QVERIFY(rootDirectoryId > 0);
  QSqlQuery childDirectory(database);
  QVERIFY(childDirectory.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs(" \
    "session_id,scope_ordinal,generation,relative_path,relative_path_key,volume_key," \
    "directory_file_id,state) VALUES(?,0,1,'child',?,?,?,2)")));
  childDirectory.addBindValue(sessionId);
  childDirectory.addBindValue(bytes(5, '\x23'));
  childDirectory.addBindValue(bytes(8, '\x22'));
  childDirectory.addBindValue(bytes(16, '\x56'));
  QVERIFY2(childDirectory.exec(), qPrintable(childDirectory.lastError().text()));
  const qint64 childDirectoryId =
    scalar(database, QStringLiteral("SELECT MAX(id) FROM scan_discovery_dirs"));
  QVERIFY(childDirectoryId > rootDirectoryId);

  const QString leafName = QStringLiteral("same.jpg");
  QByteArray leafKey("LK\1", 3);
  leafKey.append(reinterpret_cast<const char*>(leafName.utf16()), leafName.size() * 2);

  QSqlQuery active(database);
  QVERIFY(active.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files(" \
    "session_id,directory_id,leaf_name,leaf_key,volume_serial,file_id," \
    "parent_volume_serial,parent_file_id,media_type,size_bytes,file_created_ms," \
    "file_modified_ms,file_accessed_ms,attributes,state,created_ms,updated_ms) " \
    "VALUES(?,?,?,?,?,?,?, ?,1,100,100,100,0,0,0,100,100)")));
  active.addBindValue(sessionId);
  active.addBindValue(rootDirectoryId);
  active.addBindValue(leafName);
  active.addBindValue(leafKey);
  active.addBindValue(bytes(8, '\x33'));
  active.addBindValue(bytes(16, '\x70'));
  active.addBindValue(bytes(8, '\x33'));
  active.addBindValue(bytes(16, '\x55'));
  QVERIFY2(active.exec(), qPrintable(active.lastError().text()));

  QSqlQuery spool(database);
  QVERIFY(spool.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_file_spool(" \
    "session_id,directory_id,entry_kind,entry_key,leaf_name,volume_serial,file_id," \
    "parent_volume_serial,parent_file_id,media_type,size_bytes,file_created_ms," \
    "file_modified_ms,file_accessed_ms,attributes,created_ms,updated_ms) " \
    "VALUES(?,?,0,?,?,?,?,?,?,1,100,100,100,100,0,100,100)")));
  const auto addSpoolRow = [&](const qint64 directoryId, const char fileIdByte) {
    spool.bindValue(0, sessionId);
    spool.bindValue(1, directoryId);
    spool.bindValue(2, leafKey);
    spool.bindValue(3, leafName);
    spool.bindValue(4, bytes(8, '\x33'));
    spool.bindValue(5, bytes(16, fileIdByte));
    spool.bindValue(6, bytes(8, '\x33'));
    spool.bindValue(7, bytes(16, directoryId == rootDirectoryId ? '\x55' : '\x56'));
    return spool.exec();
  };
  QVERIFY2(addSpoolRow(rootDirectoryId, '\x71'), qPrintable(spool.lastError().text()));
  // The same leaf key is valid in a different directory.  Full path keys are
  // NULL in the compact layout, so the directory id must remain part of the
  // promotion identity.
  QVERIFY2(addSpoolRow(childDirectoryId, '\x72'), qPrintable(spool.lastError().text()));
  // Discovery increments the owning directory counter for every durable
  // active or deferred row.  Mirror that production invariant: the root has
  // one active row plus its deferred duplicate, while the child has one
  // deferred row.  Promotion must consume the duplicate's counter without
  // disturbing the distinct child candidate.
  QSqlQuery counters(database);
  QVERIFY(counters.prepare(QStringLiteral(
    "UPDATE scan_discovery_dirs SET pending_file_jobs=CASE "
    "WHEN id=? THEN 2 WHEN id=? THEN 1 ELSE pending_file_jobs END "
    "WHERE session_id=?")));
  counters.addBindValue(rootDirectoryId);
  counters.addBindValue(childDirectoryId);
  counters.addBindValue(sessionId);
  QVERIFY2(counters.exec(), qPrintable(counters.lastError().text()));
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool")),
    qint64{2});

  QString error;
  const QVector<dedup::DiscoveryFileCandidate> leased =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 2, &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(leased.size(), 2);
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files")), qint64{2});
  // The root spool row was a duplicate of the pre-existing compact active row;
  // the child row was promoted as a distinct (directory_id, leaf_key) identity.
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool")),
    qint64{0});
  QSet<QString> paths;
  for (const dedup::DiscoveryFileCandidate& file : leased)
  {
    paths.insert(file.relativePath);
    QVERIFY(!file.pathKey.isEmpty());
  }
  const QSet<QString> expectedPaths =
    QSet<QString>() << QStringLiteral("same.jpg") << QStringLiteral("child/same.jpg");
  QCOMPARE(paths, expectedPaths);
}

void DurableScanStateTests::retiredSessionCannotChangeState()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database, bytes(32, '\x29'), 6);
  QVERIFY(sessionId > 0);

  QString error;
  QVERIFY(!dedup::DurableScanState::setSessionState(
    database, sessionId, dedup::DiscoverySessionState::BaselineDiscovery, &error));
  QVERIFY2(!error.isEmpty(), qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_sessions WHERE id=%1").arg(sessionId)),
    qint64{6});
}

void DurableScanStateTests::streamedDirectoryChunksStayHiddenAndRecoverWithoutResidue()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QString error;
  const auto leased =
    dedup::DurableScanState::leaseNextDirectory(
      database, sessionId, bytes(16, '\x73'), &error);
  QVERIFY2(leased.has_value(), qPrintable(error));
  const dedup::DiscoveryChildDirectory child{
    .relativePath = QStringLiteral("child"),
    .relativePathKey = bytes(5, '\x41'),
    .volumeKey = bytes(8, '\x22'),
    .directoryFileId = bytes(16, '\x42'),
  };
  const dedup::DiscoveryFileCandidate file{
    .relativePath = QStringLiteral("one.jpg"),
    .pathKey = bytes(7, '\x51'),
    .volumeSerial = bytes(8, '\x52'),
    .fileId = bytes(16, '\x53'),
    .parentVolumeSerial = bytes(8, '\x52'),
    .parentFileId = bytes(16, '\x54'),
    .mediaType = dedup::MediaType::Photo,
    .sizeBytes = 10,
  };
  QVERIFY2(
    dedup::DurableScanState::appendDirectoryEnumerationChunk(
      database, *leased, {child}, {file}, &error),
    qPrintable(error));
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files")), qint64{0});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool")), qint64{1});
  // The directory lease is still active, so its child directory remains
  // hidden, but the already-published file prefix must be available to the
  // validator.  Otherwise a large directory that yields during enumeration
  // can leave active work counted but impossible to lease.
  const QVector<dedup::DiscoveryFileCandidate> leasedPrefix =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 1, &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(leasedPrefix.size(), 1);
  QCOMPARE(leasedPrefix.constFirst().relativePath, QStringLiteral("one.jpg"));
  const auto hiddenChildLease =
    dedup::DurableScanState::leaseNextDirectory(
      database, sessionId, bytes(16, '\x74'), &error);
  QVERIFY(!hiddenChildLease.has_value());

  QVERIFY2(
    dedup::DurableScanState::returnOutstandingLeases(database, sessionId, &error),
    qPrintable(error));
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files")), qint64{0});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs")), qint64{1});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT pending_file_jobs FROM scan_discovery_dirs")),
    qint64{0});

  const auto repeated =
    dedup::DurableScanState::leaseNextDirectory(
      database, sessionId, bytes(16, '\x75'), &error);
  QVERIFY2(repeated.has_value(), qPrintable(error));
  QVERIFY2(
    dedup::DurableScanState::appendDirectoryEnumerationChunk(
      database, *repeated, {child}, {file}, &error),
    qPrintable(error));
  QVERIFY2(
    dedup::DurableScanState::finishDirectoryEnumeration(database, *repeated, &error),
    qPrintable(error));
  const auto publishedChild =
    dedup::DurableScanState::leaseNextDirectory(
      database, sessionId, bytes(16, '\x76'), &error);
  QVERIFY2(publishedChild.has_value(), qPrintable(error));
  QCOMPARE(publishedChild->relativePath, QStringLiteral("child"));
}

void DurableScanStateTests::streamedFilePrefixCanBeCompletedBeforeDirectoryEnumerationFinishes()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QString error;
  const auto leased = dedup::DurableScanState::leaseNextDirectory(
    database, sessionId, bytes(16, '\x81'), &error);
  QVERIFY2(leased.has_value(), qPrintable(error));

  const auto makeCandidates = [](const int first, const int count) {
    QVector<dedup::DiscoveryFileCandidate> candidates;
    candidates.reserve(count);
    for (int index = first; index < first + count; ++index)
    {
      candidates.push_back(dedup::DiscoveryFileCandidate{
        .relativePath = QStringLiteral("file-%1.jpg").arg(index),
        .pathKey = QByteArrayLiteral("path-") + QByteArray::number(index),
        .volumeSerial = bytes(8, '\x33'),
        .fileId = bytes(16, '\x52'),
        .parentVolumeSerial = bytes(8, '\x33'),
        .parentFileId = bytes(16, '\x55'),
        .mediaType = dedup::MediaType::Photo,
        .sizeBytes = 10,
      });
    }
    return candidates;
  };

  // Leave more spool rows than the first bounded promotion can admit.  The
  // first prefix is nevertheless allowed to enter validation while the
  // directory's native walker still owns its lease.
  qint64 discoveredAfterCommit = -1;
  QVERIFY2(
    dedup::DurableScanState::appendDirectoryEnumerationChunk(
      database, *leased, {}, makeCandidates(0, 4'096), &error, nullptr, nullptr,
      &discoveredAfterCommit),
    qPrintable(error));
  QCOMPARE(discoveredAfterCommit, qint64{4'096});
  QVERIFY2(
    dedup::DurableScanState::appendDirectoryEnumerationChunk(
      database, *leased, {}, makeCandidates(4'096, 1'024), &error, nullptr, nullptr,
      &discoveredAfterCommit),
    qPrintable(error));
  QCOMPARE(discoveredAfterCommit, qint64{5'120});

  const QVector<dedup::DiscoveryFileCandidate> leasedPrefix =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 1, &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(leasedPrefix.size(), 1);
  QVERIFY2(
    dedup::DurableScanState::finishFileCandidates(
      database, sessionId, {leasedPrefix.constFirst().id}, {}, {}, &error),
    qPrintable(error));
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE state=2")),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT pending_file_jobs FROM scan_discovery_dirs WHERE id=%1")
        .arg(leased->id)),
    qint64{4'095});
}

void DurableScanStateTests::streamedEnumerationCrashReplaysWithoutDirectoryOrFileOmission()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  const QVector<dedup::DiscoveryChildDirectory> children{
    {
      .relativePath = QStringLiteral("alpha"),
      .relativePathKey = bytes(5, '\x41'),
      .volumeKey = bytes(8, '\x22'),
      .directoryFileId = bytes(16, '\x51'),
    },
    {
      .relativePath = QStringLiteral("beta"),
      .relativePathKey = bytes(5, '\x42'),
      .volumeKey = bytes(8, '\x22'),
      .directoryFileId = bytes(16, '\x52'),
    },
  };
  const QVector<dedup::DiscoveryFileCandidate> files{
    {
      .relativePath = QStringLiteral("one.jpg"),
      .pathKey = bytes(7, '\x61'),
      .volumeSerial = bytes(8, '\x33'),
      .fileId = bytes(16, '\x71'),
      .parentVolumeSerial = bytes(8, '\x33'),
      .parentFileId = bytes(16, '\x55'),
      .mediaType = dedup::MediaType::Photo,
      .sizeBytes = 10,
    },
    {
      .relativePath = QStringLiteral("two.jpg"),
      .pathKey = bytes(7, '\x62'),
      .volumeSerial = bytes(8, '\x33'),
      .fileId = bytes(16, '\x72'),
      .parentVolumeSerial = bytes(8, '\x33'),
      .parentFileId = bytes(16, '\x55'),
      .mediaType = dedup::MediaType::Photo,
      .sizeBytes = 20,
    },
    {
      .relativePath = QStringLiteral("three.jpg"),
      .pathKey = bytes(9, '\x63'),
      .volumeSerial = bytes(8, '\x33'),
      .fileId = bytes(16, '\x73'),
      .parentVolumeSerial = bytes(8, '\x33'),
      .parentFileId = bytes(16, '\x55'),
      .mediaType = dedup::MediaType::Photo,
      .sizeBytes = 30,
    },
  };

  QString error;
  const auto interrupted =
    dedup::DurableScanState::leaseNextDirectory(
      database, sessionId, bytes(16, '\x34'), &error);
  QVERIFY2(interrupted.has_value(), qPrintable(error));

  // Fill the active validator queue from an unrelated already-published
  // directory. The interrupted directory must therefore retain its streamed
  // candidates in the private spool until it is published.
  QSqlQuery capacityDirectory(database);
  capacityDirectory.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id, scope_ordinal, generation, relative_path, relative_path_key, volume_key, "
    "directory_file_id, state, pending_file_jobs) VALUES(?, 0, 1, 'capacity-holder', ?, ?, ?, "
    "2, ?)"));
  capacityDirectory.addBindValue(sessionId);
  capacityDirectory.addBindValue(bytes(15, '\x43'));
  capacityDirectory.addBindValue(bytes(8, '\x22'));
  capacityDirectory.addBindValue(bytes(16, '\x53'));
  capacityDirectory.addBindValue(dedup::kMaximumPendingDiscoveryFiles);
  QVERIFY2(capacityDirectory.exec(), qPrintable(capacityDirectory.lastError().text()));
  const qint64 capacityDirectoryId = capacityDirectory.lastInsertId().toLongLong();
  QVERIFY(capacityDirectoryId > 0);

  QSqlQuery fillCapacity(database);
  QVERIFY2(
    fillCapacity.prepare(QStringLiteral(
      "WITH digit(value) AS ("
      "VALUES(0),(1),(2),(3),(4),(5),(6),(7),(8),(9),(10),(11),(12),(13),(14),(15)"
      "), numbers(value) AS ("
      "SELECT a.value + 16*b.value + 256*c.value + 4096*d.value "
      "FROM digit a CROSS JOIN digit b CROSS JOIN digit c CROSS JOIN digit d"
      ") INSERT INTO scan_discovery_files("
      "session_id,directory_id,relative_path,path_key,volume_serial,file_id,"
      "media_type,state,created_ms,updated_ms) "
      "SELECT ?, ?, printf('capacity-%05x.jpg',value),"
      "CAST(printf('capacity-%05x',value) AS BLOB), ?, zeroblob(16), 1, 0, 100, 100 "
      "FROM numbers")),
    qPrintable(fillCapacity.lastError().text()));
  fillCapacity.addBindValue(sessionId);
  fillCapacity.addBindValue(capacityDirectoryId);
  fillCapacity.addBindValue(bytes(8, '\x33'));
  QVERIFY2(fillCapacity.exec(), qPrintable(fillCapacity.lastError().text()));
  QVERIFY2(
    dedup::DurableScanState::appendDirectoryEnumerationChunk(
      database, *interrupted, {children.at(0)}, {files.at(0)}, &error),
    qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool WHERE directory_id = %1")
        .arg(interrupted->id)),
    qint64{1});

  // A failed later chunk is atomic: neither its child nor any of its files leak
  // into the private frontier.
  dedup::DiscoveryFileCandidate invalidFile = files.at(1);
  invalidFile.fileId.clear();
  QVERIFY(!dedup::DurableScanState::appendDirectoryEnumerationChunk(
    database, *interrupted, {children.at(1)}, {invalidFile}, &error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE parent_directory_id = %1")
        .arg(interrupted->id)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE directory_id = %1")
        .arg(interrupted->id)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool WHERE directory_id = %1")
        .arg(interrupted->id)),
    qint64{1});

  error.clear();
  QVERIFY2(
    dedup::DurableScanState::appendDirectoryEnumerationChunk(
      database, *interrupted, {children.at(1)}, {files.at(1), files.at(2)}, &error),
    qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE parent_directory_id = %1")
        .arg(interrupted->id)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE directory_id = %1")
        .arg(interrupted->id)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool WHERE directory_id = %1")
        .arg(interrupted->id)),
    qint64{3});

  // A crash before publication discards the whole private enumeration and
  // returns only its parent to Pending. No partially-enqueued child is visible.
  QVERIFY2(dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE id = %1 OR "
                     "parent_directory_id = %1")
        .arg(interrupted->id)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE directory_id = %1")
        .arg(interrupted->id)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool WHERE directory_id = %1")
        .arg(interrupted->id)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT retry_count FROM scan_discovery_dirs WHERE id = %1")
        .arg(interrupted->id)),
    qint64{1});

  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_files SET state = 2 WHERE directory_id = %1")
      .arg(capacityDirectoryId)));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET state = 3, pending_file_jobs = 0 WHERE id = %1")
      .arg(capacityDirectoryId)));

  const auto replay =
    dedup::DurableScanState::leaseNextDirectory(
      database, sessionId, bytes(16, '\x35'), &error);
  QVERIFY2(replay.has_value(), qPrintable(error));
  QCOMPARE(replay->id, interrupted->id);
  QVERIFY2(
    dedup::DurableScanState::appendDirectoryEnumerationChunk(
      database, *replay, {children.at(0)}, {files.at(0)}, &error),
    qPrintable(error));
  QVERIFY2(
    dedup::DurableScanState::appendDirectoryEnumerationChunk(
      database, *replay, {children.at(1)}, {files.at(1), files.at(2)}, &error),
    qPrintable(error));
  QVERIFY2(
    dedup::DurableScanState::finishDirectoryEnumeration(database, *replay, &error),
    qPrintable(error));

  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE id = %1 OR "
                     "parent_directory_id = %1")
        .arg(interrupted->id)),
    qint64{3});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(DISTINCT relative_path_key) FROM scan_discovery_dirs "
                     "WHERE id = %1 OR parent_directory_id = %1")
        .arg(interrupted->id)),
    qint64{3});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool WHERE directory_id = %1")
        .arg(interrupted->id)),
    qint64{3});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(DISTINCT entry_key) FROM scan_discovery_file_spool "
                     "WHERE directory_id = %1")
        .arg(interrupted->id)),
    qint64{3});
}

void DurableScanStateTests::candidateCompletionCrashRollsBackFileAndDirectoryStateTogether()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  const QVector<dedup::DiscoveryFileCandidate> files{
    {
      .relativePath = QStringLiteral("accepted.jpg"),
      .pathKey = bytes(12, '\x21'),
      .volumeSerial = bytes(8, '\x33'),
      .fileId = bytes(16, '\x31'),
      .parentVolumeSerial = bytes(8, '\x33'),
      .parentFileId = bytes(16, '\x55'),
      .mediaType = dedup::MediaType::Photo,
      .sizeBytes = 100,
    },
    {
      .relativePath = QStringLiteral("rejected.jpg"),
      .pathKey = bytes(12, '\x22'),
      .volumeSerial = bytes(8, '\x33'),
      .fileId = bytes(16, '\x32'),
      .parentVolumeSerial = bytes(8, '\x33'),
      .parentFileId = bytes(16, '\x55'),
      .mediaType = dedup::MediaType::Photo,
      .sizeBytes = 200,
    },
  };

  QString error;
  const auto directory =
    dedup::DurableScanState::leaseNextDirectory(
      database, sessionId, bytes(16, '\x36'), &error);
  QVERIFY2(directory.has_value(), qPrintable(error));
  QVERIFY2(
    commitEnumeration(
      database, *directory, {}, files, &error),
    qPrintable(error));

  QVector<dedup::DiscoveryFileCandidate> leased =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 2, &error);
  QCOMPARE(leased.size(), 2);
  const qint64 acceptedId = leased.at(0).id;
  const qint64 rejectedId = leased.at(1).id;

  // A crash during validation returns both candidates to Pending once.
  QVERIFY2(dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE state = 0")),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE retry_count = 1")),
    qint64{2});
  QVERIFY2(dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE retry_count = 1")),
    qint64{2});

  leased = dedup::DurableScanState::leaseFileCandidates(database, sessionId, 2, &error);
  QCOMPARE(leased.size(), 2);
  QCOMPARE(leased.at(0).id, acceptedId);
  QCOMPARE(leased.at(1).id, rejectedId);

  // The file terminal states, pending counter, and derived directory
  // completion share the caller's publication transaction.
  dedup::CandidateMembershipCheckDelta provisionalMembership;
  QVERIFY(database.transaction());
  QVERIFY2(
    dedup::DurableScanState::finishFileCandidates(
      database,
      sessionId,
      {acceptedId},
      {rejectedId},
      QStringLiteral("validation rejected"),
      &error,
      false,
      nullptr,
      &provisionalMembership),
    qPrintable(error));
  QCOMPARE(provisionalMembership.newlyChecked, qint64{2});
  QCOMPARE(provisionalMembership.uniqueCheckedCount, qint64{2});
  QVERIFY(!provisionalMembership.uniqueCheckedCountValid);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE state IN (2, 3)")),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id = %1").arg(directory->id)),
    qint64{3});
  QVERIFY(database.rollback());

  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE state = 1")),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id = %1").arg(directory->id)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT pending_file_jobs FROM scan_discovery_dirs WHERE id = %1")
        .arg(directory->id)),
    qint64{2});
  // The outer rollback makes the provisional receipt unusable; the caller
  // owns discarding it because this API cannot observe that later decision.
  provisionalMembership = {};

  dedup::CandidateMembershipCheckDelta durableMembership;
  QVERIFY2(
    dedup::DurableScanState::finishFileCandidates(
      database,
      sessionId,
      {acceptedId},
      {rejectedId},
      QStringLiteral("validation rejected"),
      &error,
      true,
      nullptr,
      &durableMembership),
    qPrintable(error));
  QCOMPARE(durableMembership.newlyChecked, qint64{2});
  QCOMPARE(durableMembership.uniqueCheckedCount, qint64{2});
  QVERIFY(!durableMembership.uniqueCheckedCountValid);
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files")), qint64{2});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE state = 2")),
    qint64{1});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE state = 3")),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id = %1").arg(directory->id)),
    qint64{3});
}

void DurableScanStateTests::boundedCompletionQueuePropagatesDeepAncestors()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const qint64 rootId = scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_dirs SET state=2")));

  QSqlQuery child(database);
  QVERIFY(child.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id,scope_ordinal,generation,relative_path,relative_path_key,volume_key,"
    "directory_file_id,parent_directory_id,state,pending_file_jobs) "
    "VALUES(?,0,1,?,?,?,?,?,2,0)")));
  qint64 parentId = rootId;
  for (int depth = 0; depth < 300; ++depth)
  {
    child.bindValue(0, sessionId);
    child.bindValue(1, QStringLiteral("d/%1").arg(depth));
    child.bindValue(2, QByteArray::number(depth + 1));
    child.bindValue(3, bytes(8, '\x22'));
    child.bindValue(4, bytes(16, static_cast<char>(depth % 100 + 1)));
    child.bindValue(5, parentId);
    QVERIFY2(child.exec(), qPrintable(child.lastError().text()));
    parentId = child.lastInsertId().toLongLong();
  }
  QVERIFY(exec(
    database,
    QStringLiteral(
      "INSERT INTO scan_directory_completion_queue(session_id,directory_id,queued_ms) "
      "VALUES(%1,%2,100)")
      .arg(sessionId)
      .arg(parentId)));

  QString error;
  const auto first = dedup::DurableScanState::drainDirectoryCompletionQueue(
    database, sessionId, dedup::kDirectoryCompletionBatchSize, &error);
  QVERIFY2(first.has_value(), qPrintable(error));
  QCOMPARE(first->queueRowsProcessed, qint64{dedup::kDirectoryCompletionBatchSize});
  QCOMPARE(first->directoriesCompleted, qint64{dedup::kDirectoryCompletionBatchSize});
  QVERIFY(first->moreRemaining);
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE state=3")),
    qint64{dedup::kDirectoryCompletionBatchSize});

  const auto second = dedup::DurableScanState::drainDirectoryCompletionQueue(
    database, sessionId, dedup::kDirectoryCompletionBatchSize, &error);
  QVERIFY2(second.has_value(), qPrintable(error));
  QCOMPARE(second->directoriesCompleted, qint64{45});
  QVERIFY(!second->moreRemaining);
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE state=3")),
    qint64{301});

  QSqlQuery plan(database);
  QVERIFY(plan.exec(QStringLiteral(
    "EXPLAIN QUERY PLAN SELECT 1 FROM scan_discovery_dirs AS child "
    "WHERE child.parent_directory_id=1 AND child.state<3")));
  QString planText;
  while (plan.next())
  {
    planText += plan.value(3).toString();
  }
  QVERIFY2(
    planText.contains(QStringLiteral("idx_scan_discovery_dirs_parent_state")),
    qPrintable(planText));
  QVERIFY2(
    planText.contains(QStringLiteral("parent_directory_id=?")),
    qPrintable(planText));
  QVERIFY2(
    planText.contains(QStringLiteral("state<?")),
    qPrintable(planText));

  QSqlQuery readyPlan(database);
  QVERIFY(readyPlan.exec(QStringLiteral(
    "EXPLAIN QUERY PLAN SELECT id FROM scan_discovery_dirs "
    "WHERE session_id=1 AND state=2 AND pending_file_jobs=0 ORDER BY id")));
  QString readyPlanText;
  while (readyPlan.next())
  {
    readyPlanText += readyPlan.value(3).toString();
  }
  QVERIFY2(
    readyPlanText.contains(QStringLiteral("idx_scan_discovery_dirs_ready_completion")),
    qPrintable(readyPlanText));
}

void DurableScanStateTests::boundedCompletionQueueUsesChildStateRangeForWideCompletedParent()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const qint64 rootId = scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
  QVERIFY(rootId > 0);
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_dirs SET state=2,pending_file_jobs=0 WHERE id=%1")
      .arg(rootId)));

  QSqlQuery child(database);
  QVERIFY(child.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id,scope_ordinal,generation,relative_path,relative_path_key,volume_key,"
    "directory_file_id,parent_directory_id,state,pending_file_jobs) "
    "VALUES(?,0,1,?,?,?,?,?,3,0)")));
  QVERIFY(database.transaction());
  constexpr int kCompletedChildren = 60'000;
  for (int index = 0; index < kCompletedChildren; ++index)
  {
    child.bindValue(0, sessionId);
    child.bindValue(1, QStringLiteral("completed/%1").arg(index));
    child.bindValue(2, QByteArrayLiteral("wide-child-") + QByteArray::number(index));
    child.bindValue(3, bytes(8, '\x22'));
    child.bindValue(4, bytes(16, static_cast<char>((index % 100) + 1)));
    child.bindValue(5, rootId);
    QVERIFY2(child.exec(), qPrintable(child.lastError().text()));
    child.finish();
  }
  QVERIFY(database.commit());
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE parent_directory_id=%1 AND state=3")
        .arg(rootId)),
    qint64{kCompletedChildren});
  QVERIFY(exec(
    database,
    QStringLiteral(
      "INSERT INTO scan_directory_completion_queue(session_id,directory_id,queued_ms) "
      "VALUES(%1,%2,100)")
      .arg(sessionId)
      .arg(rootId)));

  QString error;
  QElapsedTimer timer;
  timer.start();
  const auto drained = dedup::DurableScanState::drainDirectoryCompletionQueue(
    database, sessionId, dedup::kDirectoryCompletionBatchSize, &error);
  QVERIFY2(drained.has_value(), qPrintable(error));
  QVERIFY2(
    timer.elapsed() < 5'000,
    qPrintable(QStringLiteral(
      "Wide completed-parent closure took %1 ms for %2 children.")
        .arg(timer.elapsed())
        .arg(kCompletedChildren)));
  QCOMPARE(drained->directoriesCompleted, qint64{1});
  QVERIFY(!drained->moreRemaining);
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id=%1").arg(rootId)),
    qint64{3});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE parent_directory_id=%1 AND state<3")
        .arg(rootId)),
    qint64{0});
}

void DurableScanStateTests::candidateCompletionTouchesOnlyAffectedDirectoriesAndRepairsCounters()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_dirs SET state=2")));
  const qint64 firstDirectory =
    scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "INSERT INTO scan_discovery_dirs("
      "session_id,scope_ordinal,generation,relative_path,relative_path_key,volume_key,"
      "directory_file_id,state,pending_file_jobs) "
      "VALUES(%1,0,1,'other',X'44',X'2222222222222222',"
      "X'56565656565656565656565656565656',2,1)")
      .arg(sessionId)));
  const qint64 secondDirectory = scalar(
    database, QStringLiteral("SELECT MAX(id) FROM scan_discovery_dirs"));

  QSqlQuery file(database);
  QVERIFY(file.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files("
    "session_id,directory_id,relative_path,path_key,volume_serial,file_id,"
    "media_type,state,created_ms,updated_ms) VALUES(?,?,?,?,?,?,1,1,100,100)")));
  for (int index = 0; index < 2; ++index)
  {
    file.bindValue(0, sessionId);
    file.bindValue(1, index == 0 ? firstDirectory : secondDirectory);
    file.bindValue(2, QStringLiteral("%1.jpg").arg(index));
    file.bindValue(3, QByteArray::number(index + 10));
    file.bindValue(4, bytes(8, '\x33'));
    file.bindValue(5, bytes(16, static_cast<char>('\x60' + index)));
    QVERIFY2(file.exec(), qPrintable(file.lastError().text()));
  }
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_dirs SET pending_file_jobs=1 WHERE id=%1")
      .arg(firstDirectory)));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "CREATE TEMP TRIGGER reject_unrelated_directory_update "
      "BEFORE UPDATE OF pending_file_jobs ON scan_discovery_dirs "
      "WHEN OLD.id=%1 BEGIN SELECT RAISE(ABORT,'unrelated directory touched'); END")
      .arg(secondDirectory)));

  QString error;
  QVERIFY2(
    dedup::DurableScanState::finishFileCandidates(
      database, sessionId, {scalar(database, QStringLiteral("SELECT MIN(id) FROM scan_discovery_files"))}, {}, {}, &error),
    qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT pending_file_jobs FROM scan_discovery_dirs WHERE id=%1")
        .arg(secondDirectory)),
    qint64{1});
  QVERIFY(exec(database, QStringLiteral("DROP TRIGGER reject_unrelated_directory_update")));

  const qint64 secondFile =
    scalar(database, QStringLiteral("SELECT MAX(id) FROM scan_discovery_files"));
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_dirs SET pending_file_jobs=0 WHERE id=%1")
      .arg(secondDirectory)));
  error.clear();
  QVERIFY(!dedup::DurableScanState::finishFileCandidates(
    database, sessionId, {secondFile}, {}, {}, &error));
  QVERIFY(error.contains(QStringLiteral("counter is inconsistent")));
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT state FROM scan_discovery_files WHERE id=%1").arg(secondFile)),
    qint64{1});

  const auto repair = dedup::DurableScanState::repairDirectoryCompletionState(
    database, sessionId, dedup::kDirectoryCompletionBatchSize, &error);
  QVERIFY2(repair.has_value(), qPrintable(error));
  QCOMPARE(repair->directoriesRepaired, qint64{1});
  QVERIFY2(
    dedup::DurableScanState::finishFileCandidates(
      database, sessionId, {secondFile}, {}, {}, &error),
    qPrintable(error));
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id=%1").arg(secondDirectory)),
    qint64{3});

  // A crash between setting the last pending count to zero and inserting the
  // completion-queue row leaves a state-2 directory with no actionable file
  // work. The bounded repair path must recreate that missing queue edge so a
  // resumable scan cannot repeat an empty frontier token forever.
  QVERIFY(exec(
    database,
    QStringLiteral(
      "INSERT INTO scan_discovery_dirs("
      "session_id,scope_ordinal,generation,relative_path,relative_path_key,volume_key,"
      "directory_file_id,state,pending_file_jobs) "
      "VALUES(%1,0,1,'orphan-completion',X'45',X'2222222222222222',"
      "X'57575757575757575757575757575757',2,0)")
      .arg(sessionId)));
  const qint64 orphanDirectory =
    scalar(database, QStringLiteral("SELECT MAX(id) FROM scan_discovery_dirs"));
  error.clear();
  const auto orphanRepair = dedup::DurableScanState::repairDirectoryCompletionState(
    database, sessionId, dedup::kDirectoryCompletionBatchSize, &error);
  QVERIFY2(orphanRepair.has_value(), qPrintable(error));
  QCOMPARE(orphanRepair->directoriesRepaired, qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id=%1").arg(orphanDirectory)),
    qint64{3});
}

void DurableScanStateTests::candidateCompletionReportsBoundedPerScopeDeltas()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  const QByteArray volumeKey = bytes(8, '\x22');
  QSqlQuery secondScope(database);
  QVERIFY(secondScope.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_scopes("
    "session_id,scope_kind,ordinal,locator,path_key,root_volume_serial,"
    "root_file_id,volume_key,enabled) VALUES(?,0,1,?,?,?,?,?,1)")));
  secondScope.addBindValue(sessionId);
  secondScope.addBindValue(QStringLiteral("C:/second-scope"));
  secondScope.addBindValue(QByteArrayLiteral("second-scope-key"));
  secondScope.addBindValue(bytes(8, '\x33'));
  secondScope.addBindValue(bytes(16, '\x66'));
  secondScope.addBindValue(volumeKey);
  QVERIFY2(secondScope.exec(), qPrintable(secondScope.lastError().text()));

  const qint64 cleanDirectory =
    scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
  QVERIFY(cleanDirectory > 0);
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET state=2,pending_file_jobs=1 WHERE id=%1")
      .arg(cleanDirectory)));

  QSqlQuery partialDirectory(database);
  QVERIFY(partialDirectory.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id,scope_ordinal,generation,relative_path,relative_path_key,volume_key,"
    "directory_file_id,state,pending_file_jobs,error) "
    "VALUES(?,1,1,?,?,?,?,2,1,?)")));
  partialDirectory.addBindValue(sessionId);
  partialDirectory.addBindValue(QStringLiteral("partial"));
  partialDirectory.addBindValue(QByteArrayLiteral("partial-key"));
  partialDirectory.addBindValue(volumeKey);
  partialDirectory.addBindValue(bytes(16, '\x67'));
  partialDirectory.addBindValue(QStringLiteral("Partial traversal"));
  QVERIFY2(
    partialDirectory.exec(), qPrintable(partialDirectory.lastError().text()));
  const qint64 rejectedDirectory = partialDirectory.lastInsertId().toLongLong();
  QVERIFY(rejectedDirectory > cleanDirectory);

  QSqlQuery files(database);
  QVERIFY(files.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files("
    "session_id,directory_id,relative_path,path_key,volume_serial,file_id,"
    "media_type,state,created_ms,updated_ms) VALUES(?,?,?,?,?,?,1,1,100,100)")));
  files.addBindValue(sessionId);
  files.addBindValue(cleanDirectory);
  files.addBindValue(QStringLiteral("clean.jpg"));
  files.addBindValue(QByteArrayLiteral("clean-file"));
  files.addBindValue(bytes(8, '\x33'));
  files.addBindValue(bytes(16, '\x71'));
  QVERIFY2(files.exec(), qPrintable(files.lastError().text()));
  const qint64 acceptedFile = files.lastInsertId().toLongLong();
  QVERIFY(acceptedFile > 0);
  files.finish();

  QVERIFY(files.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files("
    "session_id,directory_id,relative_path,path_key,volume_serial,file_id,"
    "media_type,state,created_ms,updated_ms) VALUES(?,?,?,?,?,?,1,1,100,100)")));
  files.addBindValue(sessionId);
  files.addBindValue(rejectedDirectory);
  files.addBindValue(QStringLiteral("partial.jpg"));
  files.addBindValue(QByteArrayLiteral("partial-file"));
  files.addBindValue(bytes(8, '\x33'));
  files.addBindValue(bytes(16, '\x72'));
  QVERIFY2(files.exec(), qPrintable(files.lastError().text()));
  const qint64 rejectedFile = files.lastInsertId().toLongLong();
  QVERIFY(rejectedFile > acceptedFile);

  QString error;
  // The caller-owned transaction receives a provisional bounded receipt.  If
  // that outer writer boundary rolls back, the caller must discard it before
  // retrying; the database remains at the leased/pending frontier.
  dedup::DirectoryCompletionDrainResult provisional;
  QVERIFY(database.transaction());
  QVERIFY2(
    dedup::DurableScanState::finishFileCandidates(
      database,
      sessionId,
      {acceptedFile},
      {rejectedFile},
      QStringLiteral("validation rejected"),
      &error,
      false,
      &provisional),
    qPrintable(error));
  QCOMPARE(provisional.directoriesCompletedByScope.value(0), qint64{1});
  QCOMPARE(provisional.directoriesRejectedByScope.value(1), qint64{1});
  QVERIFY(database.rollback());
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_files WHERE id=%1")
        .arg(acceptedFile)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT pending_file_jobs FROM scan_discovery_dirs WHERE id=%1")
        .arg(cleanDirectory)),
    qint64{1});
  // This is the explicit caller-side discard required for manageTransaction=
  // false; DurableScanState cannot observe a later outer rollback.
  provisional = {};
  QVERIFY(provisional.directoriesCompletedByScope.isEmpty());
  QVERIFY(provisional.directoriesRejectedByScope.isEmpty());

  dedup::DirectoryCompletionDrainResult delta;
  QVERIFY2(
    dedup::DurableScanState::finishFileCandidates(
      database,
      sessionId,
      {acceptedFile},
      {rejectedFile},
      QStringLiteral("validation rejected"),
      &error,
      true,
      &delta),
    qPrintable(error));

  // The receipt is a bounded page delta.  The clean directory is a completed
  // scope row; the partial-attention directory is terminal but rejected.
  QCOMPARE(delta.directoriesCompleted, qint64{2});
  QCOMPARE(delta.directoriesCompletedByScope.value(0), qint64{1});
  QCOMPARE(delta.directoriesCompletedByScope.value(1), qint64{0});
  QCOMPARE(delta.directoriesRejectedByScope.value(0), qint64{0});
  QCOMPARE(delta.directoriesRejectedByScope.value(1), qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id=%1")
        .arg(cleanDirectory)),
    qint64{3});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id=%1")
        .arg(rejectedDirectory)),
    qint64{3});

  // A failed call must not leave a stale receipt for the next operation.
  delta.directoriesCompletedByScope.insert(99, 1);
  delta.directoriesRejectedByScope.insert(99, 1);
  error.clear();
  QVERIFY(!dedup::DurableScanState::finishFileCandidates(
    database, sessionId, {acceptedFile, acceptedFile}, {}, {}, &error, true, &delta));
  QVERIFY(delta.directoriesCompletedByScope.isEmpty());
  QVERIFY(delta.directoriesRejectedByScope.isEmpty());
}

void DurableScanStateTests::repairSkipsWaitingParentsAndWakesAfterChildCompletion()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const qint64 rootId = scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
  QVERIFY(rootId > 0);

  // Reproduce a recovery frontier where the first page contains only
  // enumerated parents waiting for a still-active child.  A ready leaf is
  // inserted after that page.  Repair must skip the blocked parents and find
  // the leaf instead of repeatedly rebuilding the same first page.
  constexpr int kWaitingParents = 257;
  QVector<qint64> parentIds;
  QVector<qint64> childIds;
  parentIds.reserve(kWaitingParents);
  childIds.reserve(kWaitingParents);
  const QByteArray volumeKey = bytes(8, '\x22');
  QSqlQuery parent(database);
  QVERIFY(parent.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id,scope_ordinal,generation,relative_path,relative_path_key,volume_key,"
    "directory_file_id,parent_directory_id,state,pending_file_jobs) "
    "VALUES(?,0,1,?,?,?,?,?,2,0)")));
  QSqlQuery child(database);
  QVERIFY(child.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id,scope_ordinal,generation,relative_path,relative_path_key,volume_key,"
    "directory_file_id,parent_directory_id,state,lease_token,pending_file_jobs) "
    "VALUES(?,0,1,?,?,?,?,?,1,?,0)")));
  QVERIFY(database.transaction());
  for (int index = 0; index < kWaitingParents; ++index)
  {
    parent.bindValue(0, sessionId);
    parent.bindValue(1, QStringLiteral("waiting-parent/%1").arg(index));
    parent.bindValue(2, QByteArrayLiteral("waiting-parent-") + QByteArray::number(index));
    parent.bindValue(3, volumeKey);
    parent.bindValue(4, bytes(16, static_cast<char>((index % 100) + 1)));
    parent.bindValue(5, rootId);
    QVERIFY2(parent.exec(), qPrintable(parent.lastError().text()));
    const qint64 parentId = parent.lastInsertId().toLongLong();
    QVERIFY(parentId > 0);
    parentIds.push_back(parentId);
    parent.finish();

    child.bindValue(0, sessionId);
    child.bindValue(1, QStringLiteral("waiting-child/%1").arg(index));
    child.bindValue(2, QByteArrayLiteral("waiting-child-") + QByteArray::number(index));
    child.bindValue(3, volumeKey);
    child.bindValue(4, bytes(16, static_cast<char>((index % 100) + 101)));
    child.bindValue(5, parentId);
    child.bindValue(6, QByteArrayLiteral("active-child-lease"));
    QVERIFY2(child.exec(), qPrintable(child.lastError().text()));
    const qint64 childId = child.lastInsertId().toLongLong();
    QVERIFY(childId > 0);
    childIds.push_back(childId);
    child.finish();
  }

  QSqlQuery readyLeaf(database);
  QVERIFY(readyLeaf.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id,scope_ordinal,generation,relative_path,relative_path_key,volume_key,"
    "directory_file_id,state,pending_file_jobs) "
    "VALUES(?,0,1,?,?,?,?,2,0)")));
  readyLeaf.bindValue(0, sessionId);
  readyLeaf.bindValue(1, QStringLiteral("ready-leaf"));
  readyLeaf.bindValue(2, QByteArrayLiteral("ready-leaf"));
  readyLeaf.bindValue(3, volumeKey);
  readyLeaf.bindValue(4, bytes(16, '\x77'));
  QVERIFY2(readyLeaf.exec(), qPrintable(readyLeaf.lastError().text()));
  const qint64 readyLeafId = readyLeaf.lastInsertId().toLongLong();
  QVERIFY(readyLeafId > parentIds.constLast());
  readyLeaf.finish();
  QVERIFY(database.commit());

  QString error;
  const auto repaired = dedup::DurableScanState::repairDirectoryCompletionState(
    database, sessionId, dedup::kDirectoryCompletionBatchSize, &error);
  QVERIFY2(repaired.has_value(), qPrintable(error));
  QCOMPARE(repaired->directoriesRepaired, qint64{1});
  QCOMPARE(repaired->queueRowsProcessed, qint64{1});
  QCOMPARE(repaired->directoriesCompleted, qint64{1});
  QVERIFY(!repaired->moreRemaining);
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id=%1")
                             .arg(readyLeafId)),
    qint64{3});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id=%1")
                             .arg(parentIds.constFirst())),
    qint64{2});
  const auto repeatedRepair = dedup::DurableScanState::repairDirectoryCompletionState(
    database, sessionId, dedup::kDirectoryCompletionBatchSize, &error);
  QVERIFY2(repeatedRepair.has_value(), qPrintable(error));
  QCOMPARE(repeatedRepair->directoriesRepaired, qint64{0});
  QCOMPARE(repeatedRepair->queueRowsProcessed, qint64{0});
  QVERIFY(!repeatedRepair->moreRemaining);

  // Finish the child through the production transition, not a synthetic
  // parent-queue insert. It must wake and complete the parent through the
  // ordinary bounded drain without another full repair scan.
  dedup::DiscoveryDirectory finishedChild;
  finishedChild.id = childIds.constFirst();
  finishedChild.sessionId = sessionId;
  finishedChild.leaseToken = QByteArrayLiteral("active-child-lease");
  error.clear();
  QVERIFY2(dedup::DurableScanState::finishDirectoryEnumeration(
             database, finishedChild, &error),
           qPrintable(error));
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id=%1")
                             .arg(childIds.constFirst())),
    qint64{3});
  const auto drained = dedup::DurableScanState::drainDirectoryCompletionQueue(
    database, sessionId, 1, &error);
  QVERIFY2(drained.has_value(), qPrintable(error));
  QCOMPARE(drained->directoriesCompleted, qint64{0});
  QVERIFY(!drained->moreRemaining);
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id=%1")
                             .arg(parentIds.constFirst())),
    qint64{3});
}

void DurableScanStateTests::candidateCompletionDoesNotCompleteLeasedDirectoryWithRemainingSpool()
{
  // A leased directory may still have its native enumeration in flight.  A
  // completed active-file prefix must not turn that directory into a terminal
  // row merely because a durable spool row is waiting behind the prefix.
  {
    TemporaryDatabase fixture;
    QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
    QSqlDatabase& database = fixture.database();
    const qint64 sessionId = seedSession(database);
    QVERIFY(sessionId > 0);
    QVERIFY(seedIncludedScope(database, sessionId));
    QVERIFY(seedVolumeAndDirectory(database, sessionId));

    const qint64 directoryId =
      scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
    QVERIFY(directoryId > 0);

    QSqlQuery active(database);
    QVERIFY(active.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_files("
      "session_id,directory_id,relative_path,path_key,volume_serial,file_id,"
      "media_type,state,created_ms,updated_ms) VALUES(?,?,?,?,?,?,1,1,100,100)")));
    active.addBindValue(sessionId);
    active.addBindValue(directoryId);
    active.addBindValue(QStringLiteral("leased-active.jpg"));
    active.addBindValue(QByteArrayLiteral("leased-active"));
    active.addBindValue(bytes(8, '\x33'));
    active.addBindValue(bytes(16, '\x61'));
    QVERIFY2(active.exec(), qPrintable(active.lastError().text()));
    const qint64 activeFileId = active.lastInsertId().toLongLong();
    QVERIFY(activeFileId > 0);

    QSqlQuery spool(database);
    QVERIFY(spool.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_file_spool("
      "session_id,directory_id,entry_kind,entry_key,relative_path,volume_serial,file_id,"
      "parent_volume_serial,parent_file_id,media_type,created_ms,updated_ms) "
      "VALUES(?,?,1,?,?,?,?,?,?,1,100,100)")));
    spool.addBindValue(sessionId);
    spool.addBindValue(directoryId);
    spool.addBindValue(QByteArrayLiteral("leased-remaining"));
    spool.addBindValue(QStringLiteral("leased-remaining.jpg"));
    spool.addBindValue(bytes(8, '\x33'));
    spool.addBindValue(bytes(16, '\x62'));
    spool.addBindValue(bytes(8, '\x33'));
    spool.addBindValue(bytes(16, '\x55'));
    QVERIFY2(spool.exec(), qPrintable(spool.lastError().text()));

    // pending_file_jobs accounts for the active row only.  The directory is
    // still leased, so the spool row belongs to the enumeration frontier and
    // must not cause this prefix to be considered complete.
    QVERIFY(exec(
      database,
      QStringLiteral(
        "UPDATE scan_discovery_dirs SET state=1,lease_token=X'6C65617365642D31',"
        "pending_file_jobs=1 WHERE id=%1")
        .arg(directoryId)));

    QString error;
    QVERIFY2(
      dedup::DurableScanState::finishFileCandidates(
        database, sessionId, {activeFileId}, {}, {}, &error),
      qPrintable(error));
    QCOMPARE(
      scalar(
        database,
        QStringLiteral("SELECT state FROM scan_discovery_files WHERE id=%1")
          .arg(activeFileId)),
      qint64{2});
    QCOMPARE(
      scalar(
        database,
        QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id=%1")
          .arg(directoryId)),
      qint64{1});
    QCOMPARE(
      scalar(
        database,
        QStringLiteral("SELECT pending_file_jobs FROM scan_discovery_dirs WHERE id=%1")
          .arg(directoryId)),
      qint64{0});
    QCOMPARE(
      scalar(
        database,
        QStringLiteral("SELECT lease_token IS NOT NULL FROM scan_discovery_dirs WHERE id=%1")
          .arg(directoryId)),
      qint64{1});
    QCOMPARE(
      scalar(
        database,
        QStringLiteral(
          "SELECT COUNT(*) FROM scan_discovery_file_spool WHERE directory_id=%1")
          .arg(directoryId)),
      qint64{1});
    QCOMPARE(
      scalar(
        database,
        QStringLiteral(
          "SELECT COUNT(*) FROM scan_directory_completion_queue WHERE session_id=%1")
          .arg(sessionId)),
      qint64{0});
  }

  // A yielded (state=2) directory has no enumeration lease.  If its counter
  // reaches zero while a spool row remains, completion must fail closed and
  // roll back the file prefix instead of marking the directory complete.
  {
    TemporaryDatabase fixture;
    QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
    QSqlDatabase& database = fixture.database();
    const qint64 sessionId = seedSession(database);
    QVERIFY(sessionId > 0);
    QVERIFY(seedIncludedScope(database, sessionId));
    QVERIFY(seedVolumeAndDirectory(database, sessionId));

    const qint64 directoryId =
      scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
    QVERIFY(directoryId > 0);

    QSqlQuery active(database);
    QVERIFY(active.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_files("
      "session_id,directory_id,relative_path,path_key,volume_serial,file_id,"
      "media_type,state,created_ms,updated_ms) VALUES(?,?,?,?,?,?,1,1,100,100)")));
    active.addBindValue(sessionId);
    active.addBindValue(directoryId);
    active.addBindValue(QStringLiteral("yielded-active.jpg"));
    active.addBindValue(QByteArrayLiteral("yielded-active"));
    active.addBindValue(bytes(8, '\x33'));
    active.addBindValue(bytes(16, '\x71'));
    QVERIFY2(active.exec(), qPrintable(active.lastError().text()));
    const qint64 activeFileId = active.lastInsertId().toLongLong();
    QVERIFY(activeFileId > 0);

    QSqlQuery spool(database);
    QVERIFY(spool.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_file_spool("
      "session_id,directory_id,entry_kind,entry_key,relative_path,volume_serial,file_id,"
      "parent_volume_serial,parent_file_id,media_type,created_ms,updated_ms) "
      "VALUES(?,?,1,?,?,?,?,?,?,1,100,100)")));
    spool.addBindValue(sessionId);
    spool.addBindValue(directoryId);
    spool.addBindValue(QByteArrayLiteral("yielded-remaining"));
    spool.addBindValue(QStringLiteral("yielded-remaining.jpg"));
    spool.addBindValue(bytes(8, '\x33'));
    spool.addBindValue(bytes(16, '\x72'));
    spool.addBindValue(bytes(8, '\x33'));
    spool.addBindValue(bytes(16, '\x55'));
    QVERIFY2(spool.exec(), qPrintable(spool.lastError().text()));

    QVERIFY(exec(
      database,
      QStringLiteral(
        "UPDATE scan_discovery_dirs SET state=2,lease_token=NULL,pending_file_jobs=1 "
        "WHERE id=%1")
        .arg(directoryId)));

    QString error;
    QVERIFY(!dedup::DurableScanState::finishFileCandidates(
      database, sessionId, {activeFileId}, {}, {}, &error));
    QVERIFY2(error.contains(QStringLiteral("counter is inconsistent")), qPrintable(error));
    QCOMPARE(
      scalar(
        database,
        QStringLiteral("SELECT state FROM scan_discovery_files WHERE id=%1")
          .arg(activeFileId)),
      qint64{1});
    QCOMPARE(
      scalar(
        database,
        QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id=%1")
          .arg(directoryId)),
      qint64{2});
    QCOMPARE(
      scalar(
        database,
        QStringLiteral("SELECT pending_file_jobs FROM scan_discovery_dirs WHERE id=%1")
          .arg(directoryId)),
      qint64{1});
    QCOMPARE(
      scalar(
        database,
        QStringLiteral(
          "SELECT COUNT(*) FROM scan_discovery_file_spool WHERE directory_id=%1")
          .arg(directoryId)),
      qint64{1});
    QCOMPARE(
      scalar(
        database,
        QStringLiteral(
          "SELECT COUNT(*) FROM scan_directory_completion_queue WHERE session_id=%1")
          .arg(sessionId)),
      qint64{0});
  }
}

void DurableScanStateTests::candidateCompletionUsesBoundedAffectedDirectoryPlans()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  const qint64 affectedDirectoryId =
    scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
  QVERIFY(affectedDirectoryId > 0);
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET state=2,pending_file_jobs=1 WHERE id=%1")
      .arg(affectedDirectoryId)));

  // A real scan can have tens of thousands of enumerated directories while a
  // completion batch normally affects only a few.  Keep the fixture large
  // enough to reproduce the production regression: a one-directory batch
  // must remain bounded even when the durable frontier exceeds 60,000 rows.
  QSqlQuery directories(database);
  QVERIFY(directories.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id,scope_ordinal,generation,relative_path,relative_path_key,volume_key,"
    "directory_file_id,state,pending_file_jobs) VALUES(?,0,1,?,?,?,?,2,0)")));
  QVERIFY(database.transaction());
  constexpr int kUnrelatedDirectoryCount = 60'000;
  for (int index = 0; index < kUnrelatedDirectoryCount; ++index)
  {
    directories.bindValue(0, sessionId);
    directories.bindValue(1, QStringLiteral("unrelated/%1").arg(index));
    directories.bindValue(2, QByteArrayLiteral("unrelated-") + QByteArray::number(index));
    directories.bindValue(3, bytes(8, '\x22'));
    directories.bindValue(
      4, bytes(16, static_cast<char>(0x20 + (index % 90))));
    QVERIFY2(directories.exec(), qPrintable(directories.lastError().text()));
    directories.finish();
  }
  QVERIFY(database.commit());
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1")
        .arg(sessionId)),
    qint64{kUnrelatedDirectoryCount + 1});

  QSqlQuery file(database);
  QVERIFY(file.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files("
    "session_id,directory_id,relative_path,path_key,volume_serial,file_id,"
    "media_type,state,created_ms,updated_ms) VALUES(?,?,?,?,?,?,1,1,100,100)")));
  file.addBindValue(sessionId);
  file.addBindValue(affectedDirectoryId);
  file.addBindValue(QStringLiteral("affected.jpg"));
  file.addBindValue(QByteArrayLiteral("affected-path"));
  file.addBindValue(bytes(8, '\x33'));
  file.addBindValue(bytes(16, '\x61'));
  QVERIFY2(file.exec(), qPrintable(file.lastError().text()));
  const qint64 fileId = file.lastInsertId().toLongLong();
  QVERIFY(fileId > 0);

  QVERIFY(exec(
    database,
    QStringLiteral(
      "CREATE TEMP TABLE IF NOT EXISTS dedup_affected_file_directories("
      "directory_id INTEGER PRIMARY KEY,completed_count INTEGER NOT NULL) WITHOUT ROWID")));
  QVERIFY(exec(database, QStringLiteral("DELETE FROM temp.dedup_affected_file_directories")));
  QSqlQuery affected(database);
  QVERIFY(affected.prepare(QStringLiteral(
    "INSERT INTO temp.dedup_affected_file_directories(directory_id,completed_count) "
    "VALUES(?,1)")));
  affected.addBindValue(affectedDirectoryId);
  QVERIFY2(affected.exec(), qPrintable(affected.lastError().text()));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "CREATE TEMP TABLE IF NOT EXISTS dedup_completed_file_jobs("
      "id INTEGER PRIMARY KEY,final_state INTEGER NOT NULL) WITHOUT ROWID")));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "INSERT INTO temp.dedup_completed_file_jobs(id,final_state) VALUES(%1,2)")
      .arg(fileId)));

  const QString counterValidationSql = QStringLiteral(
    "SELECT directory.id FROM temp.dedup_affected_file_directories AS affected "
    "CROSS JOIN scan_discovery_dirs AS directory "
    "WHERE directory.id=affected.directory_id AND directory.session_id=? "
    "AND (directory.pending_file_jobs<affected.completed_count OR ("
    "directory.pending_file_jobs=affected.completed_count AND ("
    "EXISTS(SELECT 1 FROM scan_discovery_files AS file "
    "WHERE file.directory_id=directory.id AND file.state IN(0,1) "
    "AND NOT EXISTS(SELECT 1 FROM temp.dedup_completed_file_jobs AS completed "
    "WHERE completed.id=file.id) LIMIT 1) OR "
    "EXISTS(SELECT 1 FROM scan_discovery_file_spool AS spool "
    "WHERE spool.session_id=directory.session_id AND spool.directory_id=directory.id LIMIT 1))) OR ("
    "directory.pending_file_jobs>affected.completed_count AND "
    "NOT EXISTS(SELECT 1 FROM scan_discovery_files AS file "
    "WHERE file.directory_id=directory.id AND file.state IN(0,1) "
    "AND NOT EXISTS(SELECT 1 FROM temp.dedup_completed_file_jobs AS completed "
    "WHERE completed.id=file.id) LIMIT 1) AND "
    "NOT EXISTS(SELECT 1 FROM scan_discovery_file_spool AS spool "
    "WHERE spool.session_id=directory.session_id AND spool.directory_id=directory.id LIMIT 1))) LIMIT 1");
  QSqlQuery plan(database);
  QVERIFY(plan.prepare(QStringLiteral("EXPLAIN QUERY PLAN ") + counterValidationSql));
  plan.addBindValue(sessionId);
  QVERIFY2(plan.exec(), qPrintable(plan.lastError().text()));
  QString planText;
  while (plan.next())
  {
    planText += plan.value(3).toString() + QLatin1Char('\n');
  }
  QVERIFY2(planText.contains(QStringLiteral("SCAN affected")), qPrintable(planText));
  QVERIFY2(planText.contains(QStringLiteral("SEARCH directory")), qPrintable(planText));
  QVERIFY2(!planText.contains(QStringLiteral("SCAN directory")), qPrintable(planText));
  QVERIFY2(!planText.contains(QStringLiteral("SCAN file")), qPrintable(planText));
  QVERIFY2(!planText.contains(QStringLiteral("SCAN spool")), qPrintable(planText));
  QVERIFY2(planText.contains(QStringLiteral("SEARCH file")), qPrintable(planText));
  QVERIFY2(planText.contains(QStringLiteral("SEARCH spool")), qPrintable(planText));

  QSqlQuery bytecode(database);
  QVERIFY(bytecode.prepare(QStringLiteral("EXPLAIN ") + counterValidationSql));
  bytecode.addBindValue(sessionId);
  QVERIFY2(bytecode.exec(), qPrintable(bytecode.lastError().text()));
  QStringList opcodes;
  while (bytecode.next())
  {
    opcodes.push_back(bytecode.value(1).toString());
  }
  QVERIFY2(!opcodes.contains(QStringLiteral("AggStep")), qPrintable(opcodes.join(',')));
  QVERIFY2(!opcodes.contains(QStringLiteral("AggFinal")), qPrintable(opcodes.join(',')));

  // The affected-directory temp set also drives the UPDATE/INSERT statements
  // below.  Keep those statements on their primary-key paths as well: a plan
  // that scans the durable frontier here would recreate the production stall
  // even though the counter-validation query above remains bounded.
  const auto explainPlan = [&](const QString& statement) {
    QSqlQuery explained(database);
    QString result;
    if (!explained.exec(QStringLiteral("EXPLAIN QUERY PLAN ") + statement))
    {
      return QStringLiteral("ERROR: ") + explained.lastError().text();
    }
    while (explained.next())
    {
      result += explained.value(3).toString() + QLatin1Char('\n');
    }
    return result;
  };
  const QString exactPlan = explainPlan(
    QStringLiteral(
      "SELECT COUNT(*) FROM temp.dedup_completed_file_jobs AS completed "
      "CROSS JOIN scan_discovery_files AS file "
      "CROSS JOIN scan_discovery_dirs AS directory "
      "WHERE file.id=completed.id AND file.session_id=%1 AND file.state=1 "
      "AND directory.id=file.directory_id AND directory.session_id=file.session_id "
      "AND directory.state IN (1,2)")
      .arg(sessionId));
  QVERIFY2(exactPlan.contains(QStringLiteral("SCAN completed")), qPrintable(exactPlan));
  QVERIFY2(
    exactPlan.contains(QStringLiteral("SEARCH file USING INTEGER PRIMARY KEY")),
    qPrintable(exactPlan));
  QVERIFY2(
    exactPlan.contains(QStringLiteral("SEARCH directory USING INTEGER PRIMARY KEY")),
    qPrintable(exactPlan));
  QVERIFY2(!exactPlan.contains(QStringLiteral("SCAN file")), qPrintable(exactPlan));
  QVERIFY2(!exactPlan.contains(QStringLiteral("SCAN directory")), qPrintable(exactPlan));

  const QString affectedPlan = explainPlan(
    QStringLiteral(
      "INSERT INTO temp.dedup_affected_file_directories(directory_id,completed_count) "
      "SELECT file.directory_id,COUNT(*) "
      "FROM temp.dedup_completed_file_jobs AS completed "
      "CROSS JOIN scan_discovery_files AS file "
      "WHERE file.id=completed.id AND file.session_id=%1 AND file.state=1 "
      "GROUP BY file.directory_id")
      .arg(sessionId));
  QVERIFY2(affectedPlan.contains(QStringLiteral("SCAN completed")), qPrintable(affectedPlan));
  QVERIFY2(
    affectedPlan.contains(QStringLiteral("SEARCH file USING INTEGER PRIMARY KEY")),
    qPrintable(affectedPlan));
  QVERIFY2(!affectedPlan.contains(QStringLiteral("SCAN file")), qPrintable(affectedPlan));

  const QString completionPagePlan = explainPlan(
    QStringLiteral(
      "SELECT queue.directory_id,directory.parent_directory_id "
      "FROM scan_directory_completion_queue AS queue "
      "CROSS JOIN scan_discovery_dirs AS directory "
      "WHERE queue.session_id=%1 AND directory.id=queue.directory_id "
      "AND directory.session_id=queue.session_id "
      "ORDER BY queue.directory_id LIMIT 1")
      .arg(sessionId));
  QVERIFY2(
    completionPagePlan.contains(QStringLiteral("SEARCH queue")),
    qPrintable(completionPagePlan));
  QVERIFY2(
    completionPagePlan.contains(QStringLiteral("SEARCH directory USING INTEGER PRIMARY KEY")),
    qPrintable(completionPagePlan));
  QVERIFY2(!completionPagePlan.contains(QStringLiteral("SCAN queue")), qPrintable(completionPagePlan));
  QVERIFY2(!completionPagePlan.contains(QStringLiteral("SCAN directory")), qPrintable(completionPagePlan));

  QVERIFY(exec(
    database,
    QStringLiteral(
      "CREATE TEMP TABLE IF NOT EXISTS dedup_completed_directories("
      "directory_id INTEGER PRIMARY KEY,parent_directory_id INTEGER) WITHOUT ROWID")));
  const QString scopeDeltaPlan = explainPlan(
    QStringLiteral(
      "SELECT directory.scope_ordinal,"
      "SUM(CASE WHEN directory.error='' THEN 1 ELSE 0 END),"
      "SUM(CASE WHEN directory.error<>'' THEN 1 ELSE 0 END) "
      "FROM temp.dedup_completed_directories AS completed "
      "CROSS JOIN scan_discovery_dirs AS directory "
      "WHERE directory.id=completed.directory_id AND directory.session_id=%1 "
      "GROUP BY directory.scope_ordinal")
      .arg(sessionId));
  QVERIFY2(scopeDeltaPlan.contains(QStringLiteral("SCAN completed")), qPrintable(scopeDeltaPlan));
  QVERIFY2(
    scopeDeltaPlan.contains(QStringLiteral("SEARCH directory USING INTEGER PRIMARY KEY")),
    qPrintable(scopeDeltaPlan));
  QVERIFY2(!scopeDeltaPlan.contains(QStringLiteral("SCAN directory")), qPrintable(scopeDeltaPlan));

  const QString updateFilesPlan = explainPlan(
    QStringLiteral(
      "UPDATE scan_discovery_files SET "
      "state=(SELECT completed.final_state FROM temp.dedup_completed_file_jobs AS completed "
      "WHERE completed.id=scan_discovery_files.id),"
      "error=CASE WHEN (SELECT completed.final_state "
      "FROM temp.dedup_completed_file_jobs AS completed "
      "WHERE completed.id=scan_discovery_files.id)=3 THEN 'rejected' ELSE '' END "
      "WHERE session_id=%1 AND state=1 AND id IN("
      "SELECT id FROM temp.dedup_completed_file_jobs)")
      .arg(sessionId));
  const auto hasBoundedPointLookup = [](const QString& plan, const QString& table) {
    const QString searchPrefix = QStringLiteral("SEARCH ") + table;
    const QStringList lines = plan.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    const auto hasKeyEquality = [](const QString& line, const QString& key) {
      const QString expression = key + QStringLiteral("=?");
      return line.startsWith(expression, Qt::CaseInsensitive)
        || line.contains(QStringLiteral(" ") + expression, Qt::CaseInsensitive)
        || line.contains(QStringLiteral("(") + expression, Qt::CaseInsensitive)
        || line.contains(QStringLiteral(",") + expression, Qt::CaseInsensitive);
    };
    return std::any_of(
      lines.cbegin(),
      lines.cend(),
      [&](const QString& line) {
        if (!line.contains(searchPrefix, Qt::CaseInsensitive))
        {
          return false;
        }
        return line.contains(QStringLiteral("USING INTEGER PRIMARY KEY"), Qt::CaseInsensitive)
          || hasKeyEquality(line, QStringLiteral("id"))
          || hasKeyEquality(line, QStringLiteral("rowid"));
      });
  };
  QVERIFY(!hasBoundedPointLookup(
    QStringLiteral(
      "SEARCH scan_discovery_files USING INDEX idx_scan_discovery_files_pending "
      "(session_id=? AND state=?)"),
    QStringLiteral("scan_discovery_files")));
  QVERIFY2(!updateFilesPlan.startsWith(QStringLiteral("ERROR:")), qPrintable(updateFilesPlan));
  QVERIFY2(
    hasBoundedPointLookup(updateFilesPlan, QStringLiteral("scan_discovery_files")),
    qPrintable(updateFilesPlan));
  QVERIFY2(
    !updateFilesPlan.contains(QStringLiteral("SCAN scan_discovery_files")),
    qPrintable(updateFilesPlan));
  QVERIFY2(
    !updateFilesPlan.contains(QStringLiteral("USE TEMP B-TREE"), Qt::CaseInsensitive),
    qPrintable(updateFilesPlan));

  const QString updateDirectoriesPlan = explainPlan(
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET pending_file_jobs=pending_file_jobs-("
      "SELECT affected.completed_count FROM temp.dedup_affected_file_directories AS affected "
      "WHERE affected.directory_id=scan_discovery_dirs.id) "
      "WHERE session_id=%1 AND state=2 AND id IN("
      "SELECT directory_id FROM temp.dedup_affected_file_directories)")
      .arg(sessionId));
  QVERIFY2(
    !updateDirectoriesPlan.startsWith(QStringLiteral("ERROR:")),
    qPrintable(updateDirectoriesPlan));
  QVERIFY2(
    hasBoundedPointLookup(updateDirectoriesPlan, QStringLiteral("scan_discovery_dirs")),
    qPrintable(updateDirectoriesPlan));
  QVERIFY2(
    !updateDirectoriesPlan.contains(QStringLiteral("SCAN scan_discovery_dirs")),
    qPrintable(updateDirectoriesPlan));
  QVERIFY2(
    !updateDirectoriesPlan.contains(QStringLiteral("USE TEMP B-TREE"), Qt::CaseInsensitive),
    qPrintable(updateDirectoriesPlan));

  const QString enqueuePlan = explainPlan(
    QStringLiteral(
      "INSERT OR IGNORE INTO scan_directory_completion_queue(session_id,directory_id,queued_ms) "
      "SELECT directory.session_id,directory.id,100 "
      "FROM temp.dedup_affected_file_directories AS affected "
      "CROSS JOIN scan_discovery_dirs AS directory "
      "WHERE directory.id=affected.directory_id AND directory.session_id=%1 "
      "AND directory.state=2 AND directory.pending_file_jobs=0")
      .arg(sessionId));
  QVERIFY2(!enqueuePlan.startsWith(QStringLiteral("ERROR:")), qPrintable(enqueuePlan));
  QVERIFY2(
    enqueuePlan.contains(QStringLiteral("SEARCH directory")),
    qPrintable(enqueuePlan));
  QVERIFY2(!enqueuePlan.contains(QStringLiteral("SCAN directory")), qPrintable(enqueuePlan));

  QString error;
  QElapsedTimer completionTimer;
  completionTimer.start();
  QVERIFY2(
    dedup::DurableScanState::finishFileCandidates(
      database, sessionId, {fileId}, {}, {}, &error),
    qPrintable(error));
  QVERIFY2(
    completionTimer.elapsed() < 5'000,
    qPrintable(QStringLiteral(
      "One affected directory took %1 ms with %2 unrelated durable directories.")
      .arg(completionTimer.elapsed())
      .arg(kUnrelatedDirectoryCount)));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT state FROM scan_discovery_files WHERE id=%1").arg(fileId)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT state FROM scan_discovery_dirs WHERE id=%1").arg(affectedDirectoryId)),
    qint64{3});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs "
        "WHERE session_id=%1 AND id<>%2 AND state=2")
        .arg(sessionId)
        .arg(affectedDirectoryId)),
    qint64{kUnrelatedDirectoryCount});
}

void DurableScanStateTests::candidateCompletionRemainsBoundedInsideLargeDirectory()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  const qint64 directoryId =
    scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
  QVERIFY(directoryId > 0);
  constexpr qint64 kCandidateCount = 60'000;
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET state=2,pending_file_jobs=%1 WHERE id=%2")
      .arg(kCandidateCount)
      .arg(directoryId)));

  QSqlQuery candidates(database);
  QVERIFY(candidates.prepare(QStringLiteral(
    "WITH RECURSIVE sequence(value) AS ("
    "SELECT 1 UNION ALL SELECT value+1 FROM sequence WHERE value<?) "
    "INSERT INTO scan_discovery_files("
    "session_id,directory_id,relative_path,path_key,volume_serial,file_id,"
    "media_type,state,created_ms,updated_ms) "
    "SELECT ?,?,printf('large-%06d.jpg',value),"
    "CAST(printf('large-key-%06d',value) AS BLOB),X'3333333333333333',randomblob(16),"
    "1,1,100,100 FROM sequence")));
  candidates.addBindValue(kCandidateCount);
  candidates.addBindValue(sessionId);
  candidates.addBindValue(directoryId);
  QVERIFY2(candidates.exec(), qPrintable(candidates.lastError().text()));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE directory_id=%1")
        .arg(directoryId)),
    kCandidateCount);

  constexpr int kBatchSize = 197;
  constexpr int kBatchCount = 8;
  QElapsedTimer completionTimer;
  completionTimer.start();
  QString error;
  for (int batchIndex = 0; batchIndex < kBatchCount; ++batchIndex)
  {
    QSqlQuery page(database);
    QVERIFY(page.prepare(QStringLiteral(
      "SELECT id FROM scan_discovery_files "
      "WHERE directory_id=? AND state=1 ORDER BY id LIMIT ?")));
    page.addBindValue(directoryId);
    page.addBindValue(kBatchSize);
    QVERIFY2(page.exec(), qPrintable(page.lastError().text()));
    QVector<qint64> accepted;
    accepted.reserve(kBatchSize);
    while (page.next())
    {
      accepted.push_back(page.value(0).toLongLong());
    }
    QCOMPARE(accepted.size(), kBatchSize);
    QVERIFY2(
      dedup::DurableScanState::finishFileCandidates(
        database, sessionId, accepted, {}, {}, &error),
      qPrintable(error));
  }
  QVERIFY2(
    completionTimer.elapsed() < 5'000,
    qPrintable(QStringLiteral(
      "Eight bounded completion batches took %1 ms inside a 60,000-candidate directory.")
      .arg(completionTimer.elapsed())));

  constexpr qint64 kCompletedCount = kBatchSize * kBatchCount;
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_files WHERE directory_id=%1 AND state=2")
        .arg(directoryId)),
    kCompletedCount);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_files WHERE directory_id=%1 AND state=1")
        .arg(directoryId)),
    kCandidateCount - kCompletedCount);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT pending_file_jobs FROM scan_discovery_dirs WHERE id=%1")
        .arg(directoryId)),
    kCandidateCount - kCompletedCount);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id=%1").arg(directoryId)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_directory_completion_queue WHERE directory_id=%1")
        .arg(directoryId)),
    qint64{0});
}

void DurableScanStateTests::completionQueueBlocksFinalizationAndPruning()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const qint64 directoryId = scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_dirs SET state=3")));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_volumes SET cursor_usn=10,fence_usn=10,state=3 "
      "WHERE session_id=%1")
      .arg(sessionId)));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "INSERT INTO scan_directory_completion_queue(session_id,directory_id,queued_ms) "
      "VALUES(%1,%2,100)")
      .arg(sessionId)
      .arg(directoryId)));

  QString error;
  QVERIFY(!dedup::DurableScanState::completeSession(database, sessionId, &error));
  QVERIFY(error.contains(QStringLiteral("completion_queue=1")));
  bool moreRemaining = false;
  QVERIFY2(
    dedup::DurableScanState::pruneCompletedFrontier(
      database, sessionId, 64, &moreRemaining, &error),
    qPrintable(error));
  QVERIFY(moreRemaining);
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs")), qint64{1});

  const auto drained = dedup::DurableScanState::drainDirectoryCompletionQueue(
    database, sessionId, 64, &error);
  QVERIFY2(drained.has_value(), qPrintable(error));
  QVERIFY(!drained->moreRemaining);
  QVERIFY2(dedup::DurableScanState::completeSession(database, sessionId, &error), qPrintable(error));
}

void DurableScanStateTests::directoryIssueRecoveryRequeuesBoundedAndResolvesOnEnumeration()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QTemporaryDir source;
  QVERIFY(source.isValid());
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScopeFromDisk(database, sessionId, source.path()));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QString error;
  const auto leased =
    dedup::DurableScanState::leaseNextDirectory(database, sessionId, bytes(16, '\x71'), &error);
  QVERIFY2(leased.has_value(), qPrintable(error));
  const dedup::DirectoryIssueFailureDetails details{
    .failureCode = static_cast<int>(dedup::FileIdentityErrorCode::OpenFailed),
    .failureOperation = static_cast<int>(dedup::FileIdentityOperation::OpenRelative),
    .nativeErrorDomain = static_cast<int>(dedup::NativeErrorDomain::Win32),
    .nativeError = 5,
    .detail = QStringLiteral("native traversal detail")};
  QVERIFY2(
    dedup::DurableScanState::rejectLeasedDirectory(
      database, *leased, QStringLiteral("Directory traversal proof failed."), details, &error),
    qPrintable(error));
  const qint64 issueId = scalar(database, QStringLiteral("SELECT id FROM scan_directory_issues"));

  const auto recovered = dedup::DurableScanState::recoverSafeReopenIssues(
    database, sessionId, 1, &error);
  QVERIFY2(recovered.has_value(), qPrintable(error));
  QCOMPARE(recovered->retried, qint64{1});
  QCOMPARE(recovered->skipped, qint64{0});
  QCOMPARE(scalar(database, QStringLiteral("SELECT state FROM scan_discovery_dirs")), qint64{0});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT resolution FROM scan_directory_issues")), qint64{0});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT failure_code FROM scan_directory_issues")),
    qint64{static_cast<int>(dedup::FileIdentityErrorCode::OpenFailed)});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT native_error FROM scan_directory_issues")), qint64{5});

  const auto secondRecovery = dedup::DurableScanState::recoverSafeReopenIssues(
    database, sessionId, 1, &error);
  QVERIFY2(secondRecovery.has_value(), qPrintable(error));
  QCOMPARE(secondRecovery->retried, qint64{0});

  const auto retryLease =
    dedup::DurableScanState::leaseNextDirectory(database, sessionId, bytes(16, '\x72'), &error);
  QVERIFY2(retryLease.has_value(), qPrintable(error));
  QVERIFY2(
    dedup::DurableScanState::finishDirectoryEnumeration(database, *retryLease, &error),
    qPrintable(error));
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT resolution FROM scan_directory_issues")), qint64{1});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues WHERE resolution=0")),
    qint64{0});
  QVERIFY(issueId > 0);
}

void DurableScanStateTests::directoryIssueRecoveryKeepsUnsafeReasonAndTripsScopeCircuit()
{
  // An unreachable scope root proves nothing about the directories below it:
  // every issue stays active and the scope is reported unavailable instead of
  // being read as deleted folders or as a run of identical failures.
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const QString missingScope =
    QDir::temp().filePath(QStringLiteral("fs-dedup-missing-%1").arg(QUuid::createUuid().toString(QUuid::Id128)));
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId, missingScope));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QString error;
  const auto leased =
    dedup::DurableScanState::leaseNextDirectory(database, sessionId, bytes(16, '\x73'), &error);
  QVERIFY2(leased.has_value(), qPrintable(error));
  const dedup::DirectoryIssueFailureDetails details{
    .failureCode = static_cast<int>(dedup::FileIdentityErrorCode::OpenFailed),
    .failureOperation = static_cast<int>(dedup::FileIdentityOperation::OpenRelative),
    .nativeErrorDomain = static_cast<int>(dedup::NativeErrorDomain::Win32),
    .nativeError = 5,
    .detail = QStringLiteral("access denied from the native probe")};
  QVERIFY2(
    dedup::DurableScanState::rejectLeasedDirectory(
      database, *leased, QStringLiteral("The directory could not be safely reopened for traversal."), details, &error),
    qPrintable(error));
  {
    QSqlQuery detail(database);
    QVERIFY(detail.exec(QStringLiteral("SELECT failure_detail FROM scan_directory_issues")));
    QVERIFY(detail.next());
    QCOMPARE(detail.value(0).toString(), details.detail);
  }
  const auto failed = dedup::DurableScanState::recoverSafeReopenIssues(
    database, sessionId, 1, &error);
  QVERIFY2(failed.has_value(), qPrintable(error));
  QCOMPARE(failed->retried, qint64{0});
  QCOMPARE(failed->skipped, qint64{1});
  QCOMPARE(failed->missing, qint64{0});
  QVERIFY(failed->unavailableScopes.contains(missingScope));
  QCOMPARE(scalar(database, QStringLiteral("SELECT state FROM scan_discovery_dirs")), qint64{3});

  const QByteArray scopePathKey = bytes(8, '\x21');
  for (int index = 0; index < 16; ++index)
  {
    const QString relative = QStringLiteral("missing-%1").arg(index);
    const QByteArray pathKey = QByteArray("missing-") + QByteArray::number(index);
    QVERIFY(insertFrontierDirectory(
      database, sessionId, relative, pathKey, 3, QStringLiteral("legacy failure"),
      bytes(16, static_cast<char>(index + 1))) > 0);
    QVERIFY(insertDirectoryIssue(
      database,
      sessionId,
      scopePathKey,
      pathKey,
      missingScope,
      QDir(missingScope).filePath(relative),
      QStringLiteral("The directory could not be safely reopened for traversal."),
      details.failureCode,
      details.failureOperation,
      details.nativeErrorDomain,
      details.nativeError,
      details.detail));
  }
  const auto unavailable = dedup::DurableScanState::recoverSafeReopenIssues(
    database, sessionId, 64, &error);
  QVERIFY2(unavailable.has_value(), qPrintable(error));
  QVERIFY(unavailable->unavailableScopes.contains(missingScope));
  QVERIFY(unavailable->circuitBrokenScopes.isEmpty());
  QCOMPARE(unavailable->retried, qint64{0});
  QCOMPARE(unavailable->missing, qint64{0});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues WHERE resolution=0")),
    qint64{17});

  // A reachable root whose children keep failing the same way trips the
  // per-scope breaker after 16 identical failures.  Every issue stays active;
  // the unprobed remainder is left for a later pass.
  TemporaryDatabase circuitFixture;
  QVERIFY2(circuitFixture.isValid(), qPrintable(circuitFixture.error()));
  QSqlDatabase& circuitDatabase = circuitFixture.database();
  QTemporaryDir source;
  QVERIFY(source.isValid());
  const qint64 circuitSessionId = seedSession(circuitDatabase);
  QVERIFY(circuitSessionId > 0);
  QVERIFY(seedIncludedScopeFromDisk(circuitDatabase, circuitSessionId, source.path()));
  QVERIFY(seedVolumeAndDirectory(circuitDatabase, circuitSessionId));
  QVERIFY(exec(circuitDatabase, QStringLiteral("UPDATE scan_discovery_dirs SET state=3")));
  for (int index = 0; index < 17; ++index)
  {
    // A regular file where a directory was recorded is a failure, not a miss.
    const QString relative = QStringLiteral("blocked-%1").arg(index);
    QFile blocker(QDir(source.path()).filePath(relative));
    QVERIFY(blocker.open(QIODevice::WriteOnly));
    blocker.close();
    const QByteArray pathKey = QByteArray("blocked-") + QByteArray::number(index);
    QVERIFY(insertFrontierDirectory(
      circuitDatabase, circuitSessionId, relative, pathKey, 3, QStringLiteral("legacy failure"),
      bytes(16, static_cast<char>(index + 1))) > 0);
    QVERIFY(insertDirectoryIssue(
      circuitDatabase,
      circuitSessionId,
      scopePathKey,
      pathKey,
      source.path(),
      QDir(source.path()).filePath(relative),
      QStringLiteral("The directory could not be safely reopened for traversal.")));
  }
  const auto circuit = dedup::DurableScanState::recoverSafeReopenIssues(
    circuitDatabase, circuitSessionId, 64, &error);
  QVERIFY2(circuit.has_value(), qPrintable(error));
  QVERIFY(circuit->circuitBrokenScopes.contains(source.path()));
  QCOMPARE(circuit->failed, qint64{16});
  QCOMPARE(circuit->retried, qint64{0});
  QCOMPARE(circuit->missing, qint64{0});
  QCOMPARE(
    scalar(
      circuitDatabase,
      QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues WHERE resolution=0")),
    qint64{17});
  QCOMPARE(
    scalar(
      circuitDatabase,
      QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues WHERE last_retry_ms > 0")),
    qint64{16});
}

void DurableScanStateTests::directoryIssueRecoverySkipsProtectedRowsBeforeLimit()
{
  // Protected legacy rows are retained for the bounded intrinsic-policy
  // cleanup, but they must not consume the retry page.  Otherwise a LIMIT-1
  // recovery pass would select the same protected row forever and never reach
  // an actionable issue behind it.
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScopeFromDisk(database, sessionId, QStringLiteral("C:/")));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  const QByteArray scopePathKey = bytes(8, '\x21');
  auto addTerminalIssue = [&](
                            QSqlDatabase& target,
                            const qint64 targetSessionId,
                            const QByteArray& pathKey,
                            const QString& relative,
                            const QString& locator) {
    return insertFrontierDirectory(
             target, targetSessionId, relative, pathKey, 3, QStringLiteral("legacy failure"),
             bytes(16, '\x33'))
             > 0
           && insertDirectoryIssue(
             target,
             targetSessionId,
             scopePathKey,
             pathKey,
             QStringLiteral("C:/"),
             locator,
             QStringLiteral("The directory could not be safely reopened for traversal."),
             static_cast<int>(dedup::FileIdentityErrorCode::OpenFailed),
             static_cast<int>(dedup::FileIdentityOperation::OpenRelative),
             static_cast<int>(dedup::NativeErrorDomain::Win32),
             5,
             QStringLiteral("legacy failure"));
  };

  // C:/Users exists on every Windows volume and is not an intrinsic root.
  const QByteArray protectedPathKey("protected");
  const QByteArray ordinaryPathKey("ordinary");
  QVERIFY(addTerminalIssue(
    database, sessionId, protectedPathKey, QStringLiteral("Windows"), QStringLiteral("C:/Windows")));
  QVERIFY(addTerminalIssue(
    database, sessionId, ordinaryPathKey, QStringLiteral("Users"), QStringLiteral("C:/Users")));

  QString error;
  const auto firstPage = dedup::DurableScanState::retryDirectoryIssuesForScope(
    database, sessionId, QStringLiteral("C:/"), true, 1, &error);
  QVERIFY2(firstPage.has_value(), qPrintable(error));
  QCOMPARE(firstPage->retried, qint64{1});
  QCOMPARE(firstPage->skipped, qint64{0});
  QVERIFY(firstPage->moreRemaining);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT state FROM scan_discovery_dirs WHERE relative_path_key = X'6F7264696E617279'")),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT state FROM scan_discovery_dirs WHERE relative_path_key = X'70726F746563746564'")),
    qint64{3});

  // The second bounded page sees no retryable directory: the protected row
  // was filtered before LIMIT and the ordinary row was durably requeued.
  const auto secondPage = dedup::DurableScanState::retryDirectoryIssuesForScope(
    database, sessionId, QStringLiteral("C:/"), true, 1, &error);
  QVERIFY2(secondPage.has_value(), qPrintable(error));
  QCOMPARE(secondPage->retried, qint64{0});

  // Exercise the same pre-LIMIT filtering on the automatic recovery path in a
  // fresh fixture.  The ordinary candidate is the real volume root so the
  // strict no-follow probe remains read-only and deterministic on Windows.
  TemporaryDatabase recoveryFixture;
  QVERIFY2(recoveryFixture.isValid(), qPrintable(recoveryFixture.error()));
  QSqlDatabase& recoveryDatabase = recoveryFixture.database();
  const qint64 recoverySessionId = seedSession(recoveryDatabase);
  QVERIFY(recoverySessionId > 0);
  QVERIFY(seedIncludedScopeFromDisk(recoveryDatabase, recoverySessionId, QStringLiteral("C:/")));
  QVERIFY(seedVolumeAndDirectory(recoveryDatabase, recoverySessionId));
  QVERIFY(addTerminalIssue(
    recoveryDatabase, recoverySessionId, QByteArray("protected"), QStringLiteral("Windows"),
    QStringLiteral("C:/Windows")));
  QVERIFY(addTerminalIssue(
    recoveryDatabase, recoverySessionId, QByteArray("root"), QString(), QStringLiteral("C:/")));

  const auto recovered = dedup::DurableScanState::recoverSafeReopenIssues(
    recoveryDatabase, recoverySessionId, 1, &error);
  QVERIFY2(recovered.has_value(), qPrintable(error));
  QCOMPARE(recovered->retried, qint64{1});
  QCOMPARE(recovered->skipped, qint64{0});
  QVERIFY(recovered->moreRemaining);
  QCOMPARE(
    scalar(
      recoveryDatabase,
      QStringLiteral(
        "SELECT state FROM scan_discovery_dirs WHERE relative_path_key = X'726F6F74'")),
    qint64{0});
  QCOMPARE(
    scalar(
      recoveryDatabase,
      QStringLiteral(
        "SELECT state FROM scan_discovery_dirs WHERE relative_path_key = X'70726F746563746564'")),
    qint64{3});
}

void DurableScanStateTests::directoryIssueManualRetrySupportsSingleAndScopeActions()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QTemporaryDir source;
  QVERIFY(source.isValid());
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScopeFromDisk(database, sessionId, source.path()));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  QString error;
  const auto leased =
    dedup::DurableScanState::leaseNextDirectory(database, sessionId, bytes(16, '\x74'), &error);
  QVERIFY2(leased.has_value(), qPrintable(error));
  QVERIFY2(
    dedup::DurableScanState::rejectLeasedDirectory(
      database, *leased, QStringLiteral("Access denied."), &error),
    qPrintable(error));
  const qint64 issueId = scalar(database, QStringLiteral("SELECT id FROM scan_directory_issues"));
  QVERIFY2(dedup::DurableScanState::retryDirectoryIssue(database, issueId, true, &error), qPrintable(error));
  QCOMPARE(scalar(database, QStringLiteral("SELECT state FROM scan_discovery_dirs")), qint64{0});
  // The issue stays active until the requeued root lists successfully, but it
  // has no terminal row left to requeue.
  QTest::qSleep(2);
  const auto scopeRetry = dedup::DurableScanState::retryDirectoryIssuesForScope(
    database, sessionId, source.path(), true, 64, &error);
  QVERIFY2(scopeRetry.has_value(), qPrintable(error));
  QCOMPARE(scopeRetry->retried, qint64{0});
  QCOMPARE(scopeRetry->pending, qint64{1});

  const auto secondLease =
    dedup::DurableScanState::leaseNextDirectory(database, sessionId, bytes(16, '\x75'), &error);
  QVERIFY2(secondLease.has_value(), qPrintable(error));
  QVERIFY2(
    dedup::DurableScanState::rejectLeasedDirectory(
      database, *secondLease, QStringLiteral("Access denied."), &error),
    qPrintable(error));
  QTest::qSleep(2);
  const auto scopeRetryAfterReject = dedup::DurableScanState::retryDirectoryIssuesForScope(
    database, sessionId, source.path(), true, 64, &error);
  QVERIFY2(scopeRetryAfterReject.has_value(), qPrintable(error));
  QCOMPARE(scopeRetryAfterReject->retried, qint64{1});
  QCOMPARE(scalar(database, QStringLiteral("SELECT state FROM scan_discovery_dirs")), qint64{0});

  // A single-issue retry of a folder that no longer exists closes the issue.
  const QByteArray gonePathKey("gone");
  QVERIFY(insertFrontierDirectory(
    database, sessionId, QStringLiteral("gone"), gonePathKey, 3, QStringLiteral("Access denied."))
          > 0);
  QVERIFY(insertDirectoryIssue(
    database, sessionId, bytes(8, '\x21'), gonePathKey, source.path(),
    QDir(source.path()).filePath(QStringLiteral("gone")), QStringLiteral("Access denied.")));
  const qint64 goneIssueId = scalar(
    database, QStringLiteral("SELECT id FROM scan_directory_issues WHERE directory_path_key=CAST('gone' AS BLOB)"));
  dedup::DirectoryIssueRetryResult outcome;
  QVERIFY2(
    dedup::DurableScanState::retryDirectoryIssue(database, goneIssueId, true, &error, &outcome),
    qPrintable(error));
  QCOMPARE(outcome.missing, qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues WHERE id=%1").arg(goneIssueId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE relative_path='gone'")),
    qint64{0});
}

void DurableScanStateTests::directoryIssueIdentityReplacementRetiresDescendants()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QTemporaryDir source;
  QVERIFY(source.isValid());
  QDir(source.path()).mkdir(QStringLiteral("child"));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScopeFromDisk(database, sessionId, source.path()));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const qint64 rootId = scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
  QSqlQuery child(database);
  child.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs(session_id, scope_ordinal, generation, relative_path, "
    "relative_path_key, volume_key, directory_file_id, parent_directory_id, state) "
    "VALUES(?, 0, 1, 'child', ?, ?, ?, ?, 3)"));
  child.addBindValue(sessionId);
  child.addBindValue(QByteArray("child"));
  child.addBindValue(bytes(8, '\x22'));
  child.addBindValue(bytes(16, '\x66'));
  child.addBindValue(rootId);
  QVERIFY(child.exec());

  QString error;
  const auto leased =
    dedup::DurableScanState::leaseNextDirectory(database, sessionId, bytes(16, '\x76'), &error);
  QVERIFY2(leased.has_value(), qPrintable(error));
  QVERIFY2(
    dedup::DurableScanState::rejectLeasedDirectory(
      database,
      *leased,
      QStringLiteral("The directory could not be safely reopened for traversal."),
      &error),
    qPrintable(error));
  const auto recovered = dedup::DurableScanState::recoverSafeReopenIssues(
    database, sessionId, 1, &error);
  QVERIFY2(recovered.has_value(), qPrintable(error));
  QCOMPARE(recovered->retried, qint64{1});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs")), qint64{1});
  QCOMPARE(scalar(database, QStringLiteral("SELECT state FROM scan_discovery_dirs")), qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE parent_directory_id IS NOT NULL")),
    qint64{0});
  QVERIFY(
    scalar(
      database,
      QStringLiteral("SELECT length(directory_file_id) FROM scan_discovery_dirs"))
    == 16);
}

void DurableScanStateTests::vanishedLeasedDirectoryRetiresWithoutIssueAndSessionCompletes()
{
  // A directory deleted or moved away after its parent was listed is an
  // ordinary filesystem change: it leaves the frontier without an issue, the
  // parent completes, and the session can still reach complete coverage.
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const qint64 rootId = scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_dirs SET state=2")));
  const QByteArray gonePathKey("gone");
  QVERIFY(insertFrontierDirectory(
    database, sessionId, QStringLiteral("gone"), gonePathKey, 0, {}, bytes(16, '\x66'), rootId)
          > 0);
  // An earlier take archived a failure for the same path and published files
  // beneath it; a sibling sharing the name prefix must be left alone.
  QVERIFY(insertDirectoryIssue(
    database, sessionId, bytes(8, '\x21'), gonePathKey, QStringLiteral("C:/scope"),
    QStringLiteral("C:/scope/gone"), QStringLiteral("Access denied.")));
  for (const QString& path :
       {QStringLiteral("C:/scope/gone/a.jpg"), QStringLiteral("C:/scope/gone/nested/b.jpg"),
        QStringLiteral("C:/scope/gone-sibling/c.jpg"), QStringLiteral("C:/scope/keep.jpg")})
  {
    QVERIFY(insertCachedFile(database, path));
  }
  const QString planStateSql =
    QStringLiteral("SELECT candidate_plan_state FROM scan_discovery_sessions WHERE id=%1")
      .arg(sessionId);
  const qint64 planStateBefore = scalar(database, planStateSql);

  QString error;
  const auto leased =
    dedup::DurableScanState::leaseNextDirectory(database, sessionId, bytes(16, '\x77'), &error);
  QVERIFY2(leased.has_value(), qPrintable(error));
  QCOMPARE(leased->relativePathKey, gonePathKey);
  QVERIFY2(
    dedup::DurableScanState::retireVanishedDirectory(
      database, *leased, missingComponentDetails(), &error),
    qPrintable(error));

  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE relative_path='gone'")),
    qint64{0});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id=%1").arg(rootId)),
    qint64{3});
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues")), qint64{0});
  QCOMPARE(cachedFileCount(database, QStringLiteral("C:/scope/gone/a.jpg")), qint64{0});
  QCOMPARE(cachedFileCount(database, QStringLiteral("C:/scope/gone/nested/b.jpg")), qint64{0});
  QCOMPARE(cachedFileCount(database, QStringLiteral("C:/scope/gone-sibling/c.jpg")), qint64{1});
  QCOMPARE(cachedFileCount(database, QStringLiteral("C:/scope/keep.jpg")), qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_sessions WHERE id=%1").arg(sessionId)),
    qint64{0});
  QCOMPARE(scalar(database, planStateSql), planStateBefore);

  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_volumes SET fence_usn=cursor_usn")));
  QVERIFY2(dedup::DurableScanState::completeSession(database, sessionId, &error), qPrintable(error));
}

void DurableScanStateTests::replacedLeasedDirectoryRequeuesUnderNewIdentityWithoutIssue()
{
  // A different folder took the leased path after its parent was listed.
  // The lease returns to the frontier under the observed identity, the old
  // folder's issues and cached files are dropped, and no issue is recorded.
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const qint64 rootId = scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_dirs SET state=2")));
  const QByteArray swappedPathKey("swapped");
  QVERIFY(insertFrontierDirectory(
    database, sessionId, QStringLiteral("swapped"), swappedPathKey, 0, {}, bytes(16, '\x66'),
    rootId) > 0);
  QVERIFY(insertDirectoryIssue(
    database, sessionId, bytes(8, '\x21'), swappedPathKey, QStringLiteral("C:/scope"),
    QStringLiteral("C:/scope/swapped"), QStringLiteral("Access denied.")));
  QVERIFY(insertCachedFile(database, QStringLiteral("C:/scope/swapped/old.jpg")));
  const QString sessionStateSql =
    QStringLiteral("SELECT state FROM scan_discovery_sessions WHERE id=%1").arg(sessionId);
  const qint64 sessionStateBefore = scalar(database, sessionStateSql);

  QString error;
  const auto leased =
    dedup::DurableScanState::leaseNextDirectory(database, sessionId, bytes(16, '\x7a'), &error);
  QVERIFY2(leased.has_value(), qPrintable(error));
  QCOMPARE(leased->relativePathKey, swappedPathKey);
  QCOMPARE(leased->retryCount, 0);
  QVERIFY(!dedup::DurableScanState::requeueReplacedDirectory(
    database, *leased, bytes(15, '\x77'), &error));
  error.clear();
  QVERIFY2(
    dedup::DurableScanState::requeueReplacedDirectory(database, *leased, bytes(16, '\x77'), &error),
    qPrintable(error));

  QSqlQuery row(database);
  QVERIFY(row.exec(QStringLiteral(
    "SELECT state, directory_file_id, retry_count, error, lease_token IS NULL "
    "FROM scan_discovery_dirs WHERE relative_path='swapped'")));
  QVERIFY(row.next());
  QCOMPARE(row.value(0).toInt(), 0);
  QCOMPARE(row.value(1).toByteArray(), bytes(16, '\x77'));
  QCOMPARE(row.value(2).toInt(), 1);
  QCOMPARE(row.value(3).toString(), QString());
  QVERIFY(row.value(4).toBool());
  row.finish();
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues")), qint64{0});
  QCOMPARE(cachedFileCount(database, QStringLiteral("C:/scope/swapped/old.jpg")), qint64{0});
  QCOMPARE(scalar(database, sessionStateSql), sessionStateBefore);

  // The next lease carries the new identity and the bounded retry count.
  const auto relisted =
    dedup::DurableScanState::leaseNextDirectory(database, sessionId, bytes(16, '\x7b'), &error);
  QVERIFY2(relisted.has_value(), qPrintable(error));
  QCOMPARE(relisted->relativePathKey, swappedPathKey);
  QCOMPARE(relisted->directoryFileId, bytes(16, '\x77'));
  QCOMPARE(relisted->retryCount, 1);
}

void DurableScanStateTests::vanishedRetirementRejectsNonAuthoritativeDetails()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const qint64 rootId = scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_dirs SET state=2")));
  QVERIFY(insertFrontierDirectory(
    database, sessionId, QStringLiteral("gone"), QByteArray("gone"), 0, {}, bytes(16, '\x66'),
    rootId) > 0);
  QString error;
  const auto leased =
    dedup::DurableScanState::leaseNextDirectory(database, sessionId, bytes(16, '\x78'), &error);
  QVERIFY2(leased.has_value(), qPrintable(error));

  // Network, name-syntax, unmounted-root and NT-status failures never prove
  // that a directory was deleted.
  const QVector<dedup::DirectoryIssueFailureDetails> rejected{
    missingComponentDetails(53),
    missingComponentDetails(67),
    missingComponentDetails(123),
    dedup::DirectoryIssueFailureDetails{
      .failureCode = static_cast<int>(dedup::FileIdentityErrorCode::PathNotFound),
      .failureOperation = static_cast<int>(dedup::FileIdentityOperation::OpenRoot),
      .nativeErrorDomain = static_cast<int>(dedup::NativeErrorDomain::Win32),
      .nativeError = 3},
    dedup::DirectoryIssueFailureDetails{
      .failureCode = static_cast<int>(dedup::FileIdentityErrorCode::PathNotFound),
      .failureOperation = static_cast<int>(dedup::FileIdentityOperation::OpenComponent),
      .nativeErrorDomain = static_cast<int>(dedup::NativeErrorDomain::NtStatus),
      .nativeError = 0xC0000034U},
    dedup::DirectoryIssueFailureDetails{
      .failureCode = static_cast<int>(dedup::FileIdentityErrorCode::OpenFailed),
      .failureOperation = static_cast<int>(dedup::FileIdentityOperation::OpenComponent),
      .nativeErrorDomain = static_cast<int>(dedup::NativeErrorDomain::Win32),
      .nativeError = 2},
    dedup::DirectoryIssueFailureDetails{},
  };
  for (const dedup::DirectoryIssueFailureDetails& details : rejected)
  {
    error.clear();
    QVERIFY(!dedup::isAuthoritativeMissingDirectoryFailure(details));
    QVERIFY(!dedup::DurableScanState::retireVanishedDirectory(database, *leased, details, &error));
    QVERIFY(!error.isEmpty());
  }
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE relative_path='gone'")),
    qint64{1});
  QVERIFY(dedup::isAuthoritativeMissingDirectoryFailure(missingComponentDetails(2)));
  QVERIFY(dedup::isAuthoritativeMissingDirectoryFailure(missingComponentDetails(3)));
}

void DurableScanStateTests::recoveryDropsMissingIssueFilesAndRejectedFrontier()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QTemporaryDir source;
  QVERIFY(source.isValid());
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScopeFromDisk(database, sessionId, source.path()));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const qint64 rootId = scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_dirs SET state=2")));
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_volumes SET fence_usn=cursor_usn")));
  const QByteArray gonePathKey("gone");
  QVERIFY(insertFrontierDirectory(
    database, sessionId, QStringLiteral("gone"), gonePathKey, 3,
    QStringLiteral("Directory traversal proof failed: code=path-not-found"), bytes(16, '\x66'),
    rootId) > 0);
  QVERIFY(insertDirectoryIssue(
    database, sessionId, bytes(8, '\x21'), gonePathKey, source.path(),
    QDir(source.path()).filePath(QStringLiteral("gone")),
    QStringLiteral("Directory traversal proof failed: code=path-not-found")));

  const QString goneFile = QDir(source.path()).filePath(QStringLiteral("gone/old.jpg"));
  const QString keptFile = QDir(source.path()).filePath(QStringLiteral("kept.jpg"));
  QVERIFY(insertCachedFile(database, goneFile));
  QVERIFY(insertCachedFile(database, keptFile));

  QString error;
  QVERIFY(!dedup::DurableScanState::completeSession(database, sessionId, &error));
  QVERIFY(error.contains(QStringLiteral("unresolved_directory_issues=1")));

  error.clear();
  const auto recovered =
    dedup::DurableScanState::recoverSafeReopenIssues(database, sessionId, 64, &error);
  QVERIFY2(recovered.has_value(), qPrintable(error));
  QCOMPARE(recovered->missing, qint64{1});
  QCOMPARE(recovered->retried, qint64{0});
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues")), qint64{0});
  QCOMPARE(cachedFileCount(database, goneFile), qint64{0});
  QCOMPARE(cachedFileCount(database, keptFile), qint64{1});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE relative_path='gone'")),
    qint64{0});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id=%1").arg(rootId)),
    qint64{3});
  QVERIFY2(dedup::DurableScanState::completeSession(database, sessionId, &error), qPrintable(error));
}

void DurableScanStateTests::recoveryClearsPartialEnumerationRowForMissingIssue()
{
  // A partially enumerated directory keeps its children; once it is gone its
  // own row must stop blocking completion without cascading them away.
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QTemporaryDir source;
  QVERIFY(source.isValid());
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScopeFromDisk(database, sessionId, source.path()));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const qint64 rootId = scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_dirs SET state=3")));
  const QByteArray partialPathKey("partial");
  const qint64 partialId = insertFrontierDirectory(
    database, sessionId, QStringLiteral("partial"), partialPathKey, 3,
    QStringLiteral("partial enumeration"), bytes(16, '\x66'), rootId);
  QVERIFY(partialId > 0);
  QVERIFY(insertFrontierDirectory(
    database, sessionId, QStringLiteral("partial/child"), QByteArray("partial-child"), 3, {},
    bytes(16, '\x67'), partialId) > 0);
  QVERIFY(insertDirectoryIssue(
    database, sessionId, bytes(8, '\x21'), partialPathKey, source.path(),
    QDir(source.path()).filePath(QStringLiteral("partial")),
    QStringLiteral("At least one child entry lacked a canonical path key.")));
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_directory_issues SET reason_category=2")));

  QString error;
  const auto recovered =
    dedup::DurableScanState::recoverSafeReopenIssues(database, sessionId, 64, &error);
  QVERIFY2(recovered.has_value(), qPrintable(error));
  QCOMPARE(recovered->missing, qint64{1});
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues")), qint64{0});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs")), qint64{3});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE error<>''")),
    qint64{0});
}

void DurableScanStateTests::recoveryDoesNotMarkMissingWhenScopeRootReplaced()
{
  // The recorded root identity no longer matches the folder at the scope
  // path, so absence below it proves nothing about the recorded directories.
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QTemporaryDir source;
  QVERIFY(source.isValid());
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId, source.path()));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_dirs SET state=3")));
  const QByteArray gonePathKey("gone");
  QVERIFY(insertFrontierDirectory(
    database, sessionId, QStringLiteral("gone"), gonePathKey, 3, QStringLiteral("legacy failure"))
          > 0);
  QVERIFY(insertDirectoryIssue(
    database, sessionId, bytes(8, '\x21'), gonePathKey, source.path(),
    QDir(source.path()).filePath(QStringLiteral("gone")), QStringLiteral("legacy failure")));

  QString error;
  const auto recovered =
    dedup::DurableScanState::recoverSafeReopenIssues(database, sessionId, 64, &error);
  QVERIFY2(recovered.has_value(), qPrintable(error));
  QCOMPARE(recovered->missing, qint64{0});
  QVERIFY(recovered->unavailableScopes.contains(source.path()));
  QCOMPARE(scalar(database, QStringLiteral("SELECT resolution FROM scan_directory_issues")), qint64{0});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE relative_path='gone'")),
    qint64{1});
}

void DurableScanStateTests::recoveryRotatesBatchesWithoutStarvation()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QTemporaryDir source;
  QVERIFY(source.isValid());
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScopeFromDisk(database, sessionId, source.path()));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_dirs SET state=3")));
  const QByteArray scopePathKey = bytes(8, '\x21');
  auto addIssue = [&](const QString& relative, const qint64 lastSeenMs) {
    const QByteArray pathKey = relative.toUtf8();
    if (
      insertFrontierDirectory(
        database, sessionId, relative, pathKey, 3, QStringLiteral("legacy failure"))
        <= 0
      || !insertDirectoryIssue(
        database, sessionId, scopePathKey, pathKey, source.path(),
        QDir(source.path()).filePath(relative), QStringLiteral("legacy failure")))
    {
      return false;
    }
    return exec(
      database,
      QStringLiteral("UPDATE scan_directory_issues SET last_seen_ms=%1 WHERE directory_path_key=X'%2'")
        .arg(lastSeenMs)
        .arg(QString::fromLatin1(pathKey.toHex())));
  };
  // Three still-failing rows are older than the missing one.  The previous
  // ordering (oldest first, failures untouched) re-picked them forever.
  for (int index = 0; index < 3; ++index)
  {
    const QString relative = QStringLiteral("blocked-%1").arg(index);
    QFile blocker(QDir(source.path()).filePath(relative));
    QVERIFY(blocker.open(QIODevice::WriteOnly));
    blocker.close();
    QVERIFY(addIssue(relative, 100 + index));
  }
  QVERIFY(addIssue(QStringLiteral("gone"), 500));

  QString error;
  dedup::DirectoryIssueRecoveryPass pass;
  const auto passResult = dedup::DurableScanState::recoverDirectoryIssues(
    [&database](const std::function<void(QSqlDatabase&)>& work) { work(database); },
    sessionId,
    pass,
    {},
    dedup::DirectoryIssueRecoveryBudget{.batchRows = 1},
    {},
    &error);
  QVERIFY2(passResult.has_value(), qPrintable(error));
  QCOMPARE(passResult->failed, qint64{3});
  QCOMPARE(passResult->missing, qint64{1});
  QVERIFY(!passResult->moreRemaining);
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues WHERE directory_path_key=CAST('gone' AS BLOB)")),
    qint64{0});

  // A newly archived missing row is probed before the rows a previous pass
  // already stamped, even with single-row batches and a newer last-seen time.
  QVERIFY(addIssue(QStringLiteral("gone-later"), 900));
  QTest::qSleep(2);
  const auto next = dedup::DurableScanState::recoverSafeReopenIssues(database, sessionId, 1, &error);
  QVERIFY2(next.has_value(), qPrintable(error));
  QCOMPARE(next->missing, qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues WHERE directory_path_key=CAST('gone-later' AS BLOB)")),
    qint64{0});
}

void DurableScanStateTests::recoveryDropsAndRequeuesReplacedDirectory()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QTemporaryDir source;
  QVERIFY(source.isValid());
  QVERIFY(QDir(source.path()).mkdir(QStringLiteral("replaced")));
  const auto replacement = dedup::inspectPhysicalDirectoryForTraversal(
    dedup::nativePath(QDir(source.path()).filePath(QStringLiteral("replaced"))));
  QVERIFY(replacement.has_value());
  const QByteArray replacementId = dedup::fileIdBytes(replacement->identity.fileId);
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScopeFromDisk(database, sessionId, source.path()));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const qint64 rootId = scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_dirs SET state=3")));
  const QByteArray replacedPathKey("replaced");
  const QString reason = QStringLiteral("The directory identity changed before enumeration.");
  QVERIFY(insertFrontierDirectory(
    database, sessionId, QStringLiteral("replaced"), replacedPathKey, 3, reason, bytes(16, '\x66'),
    rootId) > 0);
  QVERIFY(insertDirectoryIssue(
    database, sessionId, bytes(8, '\x21'), replacedPathKey, source.path(),
    QDir(source.path()).filePath(QStringLiteral("replaced")), reason));
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_directory_issues SET reason_category=1")));

  const QString staleFile = QDir(source.path()).filePath(QStringLiteral("replaced/old.jpg"));
  QVERIFY(insertCachedFile(database, staleFile));

  QString error;
  const auto recovered =
    dedup::DurableScanState::recoverSafeReopenIssues(database, sessionId, 64, &error);
  QVERIFY2(recovered.has_value(), qPrintable(error));
  QCOMPARE(recovered->retried, qint64{1});
  QCOMPARE(recovered->replaced, qint64{1});
  QSqlQuery row(database);
  QVERIFY(row.exec(QStringLiteral(
    "SELECT state, directory_file_id, error FROM scan_discovery_dirs WHERE relative_path='replaced'")));
  QVERIFY(row.next());
  QCOMPARE(row.value(0).toInt(), 0);
  QCOMPARE(row.value(1).toByteArray(), replacementId);
  QCOMPARE(row.value(2).toString(), QString());
  row.finish();
  // A replaced folder is dropped and retried, not reported: its archived
  // issue and the old folder's cached files are gone.
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues")), qint64{0});
  QCOMPARE(cachedFileCount(database, staleFile), qint64{0});

  const auto lease =
    dedup::DurableScanState::leaseNextDirectory(database, sessionId, bytes(16, '\x79'), &error);
  QVERIFY2(lease.has_value(), qPrintable(error));
  QCOMPARE(lease->relativePathKey, replacedPathKey);
  QCOMPARE(lease->directoryFileId, replacementId);
  QVERIFY2(dedup::DurableScanState::finishDirectoryEnumeration(database, *lease, &error), qPrintable(error));
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues")), qint64{0});
}

void DurableScanStateTests::recoveryResolvesOrphanOnlyAfterScopeWalkSettles()
{
  // An orphaned issue (its frontier row was rebuilt or pruned) waits while
  // the scope walk can still reach it, and closes once the walk has settled.
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QTemporaryDir source;
  QVERIFY(source.isValid());
  QVERIFY(QDir(source.path()).mkdir(QStringLiteral("orphan")));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScopeFromDisk(database, sessionId, source.path()));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  QVERIFY(insertDirectoryIssue(
    database, sessionId, bytes(8, '\x21'), QByteArray("orphan"), source.path(),
    QDir(source.path()).filePath(QStringLiteral("orphan")), QStringLiteral("Access denied.")));

  QString error;
  const auto waiting =
    dedup::DurableScanState::recoverSafeReopenIssues(database, sessionId, 64, &error);
  QVERIFY2(waiting.has_value(), qPrintable(error));
  QCOMPARE(waiting->pending, qint64{1});
  QCOMPARE(waiting->superseded, qint64{0});
  QCOMPARE(scalar(database, QStringLiteral("SELECT resolution FROM scan_directory_issues")), qint64{0});

  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_dirs SET state=3")));
  QTest::qSleep(2);
  const auto settled =
    dedup::DurableScanState::recoverSafeReopenIssues(database, sessionId, 64, &error);
  QVERIFY2(settled.has_value(), qPrintable(error));
  QCOMPARE(settled->superseded, qint64{1});
  QCOMPARE(scalar(database, QStringLiteral("SELECT resolution FROM scan_directory_issues")), qint64{1});
}

void DurableScanStateTests::recoveryPreservesHistoricalIssuesAfterRetirement_data()
{
  QTest::addColumn<int>("sessionState");
  QTest::addColumn<int>("gcPhase");
  QTest::newRow("retired-partial") << 6 << -1;
  QTest::newRow("retired-completed") << 5 << 0;
  QTest::newRow("collected-completed") << 5 << 10;
}

void DurableScanStateTests::recoveryPreservesHistoricalIssuesAfterRetirement()
{
  QFETCH(int, sessionState);
  QFETCH(int, gcPhase);
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  QVERIFY(insertDirectoryIssue(
    database, sessionId, bytes(8, '\x21'), QByteArray("orphan"),
    QStringLiteral("C:/scope"), QStringLiteral("C:/scope/orphan"),
    QStringLiteral("Access denied.")));

  QString error;
  dedup::DirectoryIssueRecoveryPass pass;
  pass.passStartMs = 200;
  const auto candidates = dedup::DurableScanState::loadDirectoryIssueRecoveryBatch(
    database, sessionId, pass, {}, 1, &error);
  QVERIFY2(candidates.has_value(), qPrintable(error));
  QCOMPARE(candidates->size(), 1);
  const QVector<dedup::DirectoryIssueProbeOutcome> outcomes{{
    .candidate = candidates->front(),
    .verdict = dedup::DirectoryIssueProbeVerdict::Exists,
  }};

  // Model retirement between the separate load and apply writer turns. The
  // probe's result must not reinterpret reclaimed frontier as a settled walk.
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_sessions SET state=%1 WHERE id=%2")
                           .arg(sessionState).arg(sessionId)));
  if (gcPhase >= 0)
  {
    QVERIFY(exec(database, QStringLiteral(
      "INSERT INTO scan_discovery_gc_cursor("
      "session_id,phase,table_name,cursor_kind,last_numeric_key,last_blob_key,updated_ms) "
      "VALUES(%1,%2,'%3',0,0,X'',200)")
      .arg(sessionId).arg(gcPhase)
      .arg(gcPhase == 10 ? QStringLiteral("finished")
                         : QStringLiteral("scan_directory_completion_queue"))));
  }
  QVERIFY(exec(database, QStringLiteral("DELETE FROM scan_discovery_dirs WHERE session_id=%1")
                           .arg(sessionId)));
  if (gcPhase == 10)
  {
    QVERIFY(exec(database, QStringLiteral("DELETE FROM scan_discovery_scopes WHERE session_id=%1")
                             .arg(sessionId)));
  }
  const qint64 changesBefore = scalar(database, QStringLiteral("SELECT total_changes()"));
  QVERIFY(!dedup::DurableScanState::applyDirectoryIssueRecoveryOutcomes(
    database, sessionId, outcomes, pass, &error).has_value());
  QVERIFY2(error.contains(QStringLiteral("historical")), qPrintable(error));
  error.clear();
  QVERIFY(!dedup::DurableScanState::loadDirectoryIssueRecoveryBatch(
    database, sessionId, pass, {}, 1, &error).has_value());
  QVERIFY2(error.contains(QStringLiteral("historical")), qPrintable(error));
  error.clear();
  QVERIFY(!dedup::DurableScanState::recoverSafeReopenIssues(
    database, sessionId, 1, &error).has_value());
  QVERIFY2(error.contains(QStringLiteral("historical")), qPrintable(error));
  QCOMPARE(scalar(database, QStringLiteral("SELECT total_changes()")), changesBefore);
  QCOMPARE(scalar(database, QStringLiteral(
    "SELECT COUNT(*) FROM scan_directory_issues WHERE resolution=0 AND retry_count=0 "
    "AND last_retry_ms=0 AND reason_text='Access denied.'")), qint64{1});
}

void DurableScanStateTests::recoveryNormalizesDriftedOrdinalsAndRemovedScopes()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QTemporaryDir source;
  QVERIFY(source.isValid());
  QVERIFY(QDir(source.path()).mkdir(QStringLiteral("kept")));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScopeFromDisk(database, sessionId, source.path()));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  QVERIFY(insertDirectoryIssue(
    database, sessionId, bytes(8, '\x21'), QByteArray("kept"), source.path(),
    QDir(source.path()).filePath(QStringLiteral("kept")), QStringLiteral("Access denied.")));
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_directory_issues SET scope_ordinal=7 WHERE directory_path_key=CAST('kept' AS BLOB)")));
  QVERIFY(insertDirectoryIssue(
    database, sessionId, bytes(8, '\x2F'), QByteArray("removed"), QStringLiteral("C:/removed"),
    QStringLiteral("C:/removed/child"), QStringLiteral("Access denied.")));

  QString error;
  const auto recovered =
    dedup::DurableScanState::recoverSafeReopenIssues(database, sessionId, 64, &error);
  QVERIFY2(recovered.has_value(), qPrintable(error));
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT scope_ordinal FROM scan_directory_issues WHERE directory_path_key=CAST('kept' AS BLOB)")),
    qint64{0});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT resolution FROM scan_directory_issues WHERE directory_path_key=CAST('kept' AS BLOB)")),
    qint64{0});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT resolution FROM scan_directory_issues WHERE directory_path_key=CAST('removed' AS BLOB)")),
    qint64{1});
}

void DurableScanStateTests::directoryIssueWriteFailureRollsBackTerminalDirectoryState()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QString error;
  const auto leased =
    dedup::DurableScanState::leaseNextDirectory(database, sessionId, bytes(16, '\x71'), &error);
  QVERIFY2(leased.has_value(), qPrintable(error));
  QVERIFY(exec(database, QStringLiteral("DROP TABLE scan_directory_issues")));
  QVERIFY(!dedup::DurableScanState::rejectLeasedDirectory(
    database, *leased, QStringLiteral("Access denied."), &error));
  QVERIFY(!error.isEmpty());
  QCOMPARE(scalar(database, QStringLiteral("SELECT state FROM scan_discovery_dirs")), qint64{1});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT retry_count FROM scan_discovery_dirs")), qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE lease_token IS NOT NULL")),
    qint64{1});
}

void DurableScanStateTests::rejectedDirectoryKeepsCoveragePartialAndRemainsTerminal()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QString error;
  const auto leased =
    dedup::DurableScanState::leaseNextDirectory(database, sessionId, bytes(16, '\x42'), &error);
  QVERIFY2(leased.has_value(), qPrintable(error));
  QVERIFY2(
    dedup::DurableScanState::rejectLeasedDirectory(
      database, *leased, QStringLiteral("Access denied."), &error),
    qPrintable(error));
  QCOMPARE(scalar(database, QStringLiteral("SELECT state FROM scan_discovery_dirs")), qint64{3});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT retry_count FROM scan_discovery_dirs")), qint64{1});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues")), qint64{1});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT reason_category FROM scan_directory_issues")),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_directory_issues "
        "WHERE directory_locator = 'C:/scope' AND reason_text = 'Access denied.'")),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT coverage_state FROM scan_discovery_sessions WHERE id = %1")
        .arg(sessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_sessions WHERE id = %1").arg(sessionId)),
    qint64{4});
  QVERIFY(!dedup::DurableScanState::completeSession(database, sessionId, &error));
  QVERIFY(error.contains(QStringLiteral("directories=1")));

  error.clear();
  QVERIFY2(dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  QCOMPARE(scalar(database, QStringLiteral("SELECT state FROM scan_discovery_dirs")), qint64{3});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE error <> ''")),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT coverage_state FROM scan_discovery_sessions WHERE id = %1")
        .arg(sessionId)),
    qint64{0});

  const auto retried =
    dedup::DurableScanState::leaseNextDirectory(database, sessionId, bytes(16, '\x43'), &error);
  QVERIFY(!retried.has_value());
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT retry_count FROM scan_discovery_dirs")), qint64{1});

  // Frontier pruning must not turn an archived unresolved issue into proof of
  // complete coverage.  The issue row outlives its terminal frontier row and
  // remains the authoritative partial-coverage blocker until it is resolved.
  bool morePruning = false;
  error.clear();
  QVERIFY2(
    dedup::DurableScanState::pruneCompletedFrontier(
      database, sessionId, 64, &morePruning, &error),
    qPrintable(error));
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs")), qint64{0});
  error.clear();
  QVERIFY(!dedup::DurableScanState::completeSession(database, sessionId, &error));
  QVERIFY(error.contains(QStringLiteral("unresolved_directory_issues=1")));
}

void DurableScanStateTests::partialEnumerationWarningPreservesSiblingWorkWithoutRetry()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QString error;
  const auto root =
    dedup::DurableScanState::leaseNextDirectory(database, sessionId, bytes(16, '\x61'), &error);
  QVERIFY2(root.has_value(), qPrintable(error));

  const dedup::DiscoveryChildDirectory child{
    .relativePath = QStringLiteral("valid-child"),
    .relativePathKey = bytes(11, '\x62'),
    .volumeKey = bytes(8, '\x22'),
    .directoryFileId = bytes(16, '\x63'),
  };
  const dedup::DiscoveryFileCandidate file{
    .relativePath = QStringLiteral("valid.jpg"),
    .pathKey = bytes(9, '\x64'),
    .volumeSerial = bytes(8, '\x33'),
    .fileId = bytes(16, '\x65'),
    .parentVolumeSerial = bytes(8, '\x33'),
    .parentFileId = bytes(16, '\x55'),
    .mediaType = dedup::MediaType::Photo,
    .sizeBytes = 12,
  };
  qint64 insertedFiles = 0;
  qint64 insertedChildDirectories = 0;
  QVERIFY2(
    dedup::DurableScanState::appendDirectoryEnumerationChunk(
      database,
      *root,
      {child},
      {file},
      &error,
      &insertedFiles,
      &insertedChildDirectories),
    qPrintable(error));
  QCOMPARE(insertedFiles, qint64{1});
  QCOMPARE(insertedChildDirectories, qint64{1});
  dedup::DirectoryEnumerationFinishResult finished;
  QVERIFY2(
    dedup::DurableScanState::finishDirectoryEnumeration(
      database, *root, dedup::DirectoryEnumerationOutcome::InvalidEntries, &error, &finished),
    qPrintable(error));
  // Invalid child entries are deterministic: archived at once, never retried.
  QVERIFY(finished.issueRecorded);
  QVERIFY(!finished.traversalRetryScheduled);

  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id = %1").arg(root->id)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs "
                     "WHERE parent_directory_id = %1 AND state = 0")
        .arg(root->id)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool "
                     "WHERE directory_id = %1")
        .arg(root->id)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs "
                     "WHERE id = %1 AND error LIKE 'Terminal partial enumeration: %%'")
        .arg(root->id)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT coverage_state FROM scan_discovery_sessions WHERE id = %1")
        .arg(sessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_directory_issues "
        "WHERE reason_category = 2 "
        "AND reason_text = 'At least one child entry lacked a canonical path key or durable "
        "physical identity.'")),
    qint64{1});

  const auto childLease =
    dedup::DurableScanState::leaseNextDirectory(database, sessionId, bytes(16, '\x66'), &error);
  QVERIFY2(childLease.has_value(), qPrintable(error));
  QCOMPARE(childLease->relativePath, QStringLiteral("valid-child"));
  QVERIFY2(
    commitEnumeration(
      database, *childLease, {}, {}, &error),
    qPrintable(error));

  const QVector<dedup::DiscoveryFileCandidate> files =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 1, &error);
  QCOMPARE(files.size(), 1);
  QVERIFY2(
    dedup::DurableScanState::finishFileCandidates(
      database, sessionId, {files.constFirst().id}, {}, {}, &error),
    qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id = %1").arg(root->id)),
    qint64{3});

  QVERIFY2(dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id = %1").arg(root->id)),
    qint64{3});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs "
                     "WHERE id = %1 AND error <> ''")
        .arg(root->id)),
    qint64{1});
  const auto retry =
    dedup::DurableScanState::leaseNextDirectory(database, sessionId, bytes(16, '\x67'), &error);
  QVERIFY(!retry.has_value());
  QVERIFY(!dedup::DurableScanState::completeSession(database, sessionId, &error));
  QVERIFY(error.contains(QStringLiteral("directories=1")));
}

void DurableScanStateTests::traversalFailureRetriesWithoutIssueThenArchivesAfterBudget()
{
  // A failed native walk is not an issue while it has retries left.  With no
  // dependent work the directory goes straight back to Pending and the
  // session is untouched; only the failure after the last retry is archived.
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const QString sessionSql =
    QStringLiteral(
      "SELECT state || '|' || coverage_state || '|' || error "
      "FROM scan_discovery_sessions WHERE id=%1")
      .arg(sessionId);
  const QString sessionBefore = textValue(database, sessionSql);
  const QString rowSql = QStringLiteral(
    "SELECT state || '|' || error || '|' || traversal_retry_count || '|' || "
    "(lease_token IS NULL) FROM scan_discovery_dirs");

  QString error;
  for (int attempt = 1; attempt <= dedup::kMaximumDirectoryTraversalRetries; ++attempt)
  {
    const auto leased = dedup::DurableScanState::leaseNextDirectory(
      database, sessionId, bytes(16, static_cast<char>(0x40 + attempt)), &error);
    QVERIFY2(leased.has_value(), qPrintable(error));
    QCOMPARE(leased->traversalRetryCount, attempt - 1);
    dedup::DirectoryEnumerationFinishResult result;
    QVERIFY2(
      dedup::DurableScanState::finishDirectoryEnumeration(
        database, *leased, dedup::DirectoryEnumerationOutcome::TraversalFailed, &error, &result),
      qPrintable(error));
    QVERIFY(result.traversalRetryScheduled);
    QVERIFY(result.requeuedImmediately);
    QCOMPARE(result.traversalRetryAttempt, attempt);
    QVERIFY(!result.issueRecorded);
    QCOMPARE(textValue(database, rowSql), QStringLiteral("0||%1|1").arg(attempt));
    QCOMPARE(
      scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues")), qint64{0});
    QCOMPARE(textValue(database, sessionSql), sessionBefore);
  }

  // The last retry fails as well: only now is the directory terminal and
  // archived, with a reason that says it kept failing.
  const auto last =
    dedup::DurableScanState::leaseNextDirectory(database, sessionId, bytes(16, '\x4f'), &error);
  QVERIFY2(last.has_value(), qPrintable(error));
  QCOMPARE(last->traversalRetryCount, dedup::kMaximumDirectoryTraversalRetries);
  dedup::DirectoryEnumerationFinishResult exhausted;
  QVERIFY2(
    dedup::DurableScanState::finishDirectoryEnumeration(
      database, *last, dedup::DirectoryEnumerationOutcome::TraversalFailed, &error, &exhausted),
    qPrintable(error));
  QVERIFY(!exhausted.traversalRetryScheduled);
  QVERIFY(exhausted.issueRecorded);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE state=3 AND traversal_retry_count=%1 "
        "AND error LIKE 'Terminal partial enumeration: The native directory walk failed again%%'")
        .arg(dedup::kMaximumDirectoryTraversalRetries)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_directory_issues WHERE reason_category=2 "
        "AND reason_text LIKE 'The native directory walk failed again after %1 automatic "
        "retries;%%'")
        .arg(dedup::kMaximumDirectoryTraversalRetries)),
    qint64{1});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues")), qint64{1});
  QCOMPARE(
    textValue(
      database,
      QStringLiteral("SELECT state || '|' || coverage_state FROM scan_discovery_sessions "
                     "WHERE id=%1")
        .arg(sessionId)),
    QStringLiteral("4|0"));
  QVERIFY(!dedup::DurableScanState::leaseNextDirectory(
             database, sessionId, bytes(16, '\x50'), &error)
             .has_value());
  QVERIFY(!dedup::DurableScanState::completeSession(database, sessionId, &error));
}

void DurableScanStateTests::traversalRetryWaitsForDependentsThenRewalksWithoutDuplicates()
{
  // A walk that failed after publishing part of the directory cannot return
  // to Pending while that prefix is in flight: file completion only accounts
  // directories in state 1 or 2.  The row waits with the pending marker, which
  // keeps the session incomplete, and is requeued once its child and file
  // settle.  The re-walk then republishes nothing that already exists.
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const dedup::DiscoveryChildDirectory child{
    .relativePath = QStringLiteral("valid-child"),
    .relativePathKey = bytes(11, '\x62'),
    .volumeKey = bytes(8, '\x22'),
    .directoryFileId = bytes(16, '\x63'),
  };
  const dedup::DiscoveryFileCandidate file{
    .relativePath = QStringLiteral("valid.jpg"),
    .pathKey = bytes(9, '\x64'),
    .volumeSerial = bytes(8, '\x33'),
    .fileId = bytes(16, '\x65'),
    .parentVolumeSerial = bytes(8, '\x33'),
    .parentFileId = bytes(16, '\x55'),
    .mediaType = dedup::MediaType::Photo,
    .sizeBytes = 12,
  };

  QString error;
  const auto root =
    dedup::DurableScanState::leaseNextDirectory(database, sessionId, bytes(16, '\x61'), &error);
  QVERIFY2(root.has_value(), qPrintable(error));
  QVERIFY2(
    dedup::DurableScanState::appendDirectoryEnumerationChunk(
      database, *root, {child}, {file}, &error),
    qPrintable(error));
  dedup::DirectoryEnumerationFinishResult failed;
  QVERIFY2(
    dedup::DurableScanState::finishDirectoryEnumeration(
      database, *root, dedup::DirectoryEnumerationOutcome::TraversalFailed, &error, &failed),
    qPrintable(error));
  QVERIFY(failed.traversalRetryScheduled);
  QVERIFY(!failed.requeuedImmediately);
  const QString rootSql =
    QStringLiteral("SELECT state || '|' || error FROM scan_discovery_dirs WHERE id=%1")
      .arg(root->id);
  QCOMPARE(
    textValue(database, rootSql),
    QStringLiteral("2|%1").arg(dedup::directoryTraversalRetryPendingMarker()));
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues")), qint64{0});
  QVERIFY(!dedup::DurableScanState::completeSession(database, sessionId, &error));
  error.clear();
  // The published child has not been walked, so the plan is not even
  // approximately known yet.
  const auto withPendingChild =
    dedup::DurableScanState::closeCandidatePlanIfDiscoverySettled(
      database, sessionId, &error, true);
  QVERIFY2(withPendingChild.has_value(), qPrintable(error));
  QVERIFY(!withPendingChild->discoveredCandidatesExact);
  QVERIFY(!withPendingChild->candidatePlanProvisional);

  // The published child proceeds normally under its waiting parent.
  const auto childLease =
    dedup::DurableScanState::leaseNextDirectory(database, sessionId, bytes(16, '\x66'), &error);
  QVERIFY2(childLease.has_value(), qPrintable(error));
  QCOMPARE(childLease->relativePath, child.relativePath);
  QVERIFY2(
    commitEnumeration(database, *childLease, {}, {}, &error),
    qPrintable(error));
  QCOMPARE(
    textValue(database, rootSql),
    QStringLiteral("2|%1").arg(dedup::directoryTraversalRetryPendingMarker()));
  // While the journal volume is still being walked, the retry alone does not
  // make the total trustworthy.
  const auto volumeActive =
    dedup::DurableScanState::closeCandidatePlanIfDiscoverySettled(
      database, sessionId, &error, true);
  QVERIFY2(volumeActive.has_value(), qPrintable(error));
  QVERIFY(!volumeActive->candidatePlanProvisional);
  // Once the volume has reached its fence, only the retry-waiting directory
  // holds the plan open: it stays non-exact, but its total is reported as a
  // provisional estimate.
  QSqlQuery settleVolume(database);
  QVERIFY(settleVolume.exec(QStringLiteral(
    "UPDATE scan_discovery_volumes SET state=2,fence_usn=10,cursor_usn=10")));
  const auto retryOnly =
    dedup::DurableScanState::closeCandidatePlanIfDiscoverySettled(
      database, sessionId, &error, true);
  QVERIFY2(retryOnly.has_value(), qPrintable(error));
  QVERIFY(!retryOnly->discoveredCandidatesExact);
  QCOMPARE(retryOnly->candidatePlanState, dedup::DiscoveryCandidatePlanState::Open);
  QVERIFY(retryOnly->candidatePlanProvisional);
  QCOMPARE(retryOnly->discoveredCandidates, qint64{1});
  QSqlQuery restoreVolume(database);
  QVERIFY(restoreVolume.exec(QStringLiteral(
    "UPDATE scan_discovery_volumes SET state=0,fence_usn=0,cursor_usn=10")));

  // Its last file job settles in a file-completion transaction, which is
  // where the waiting directory is returned to Pending.
  const QVector<dedup::DiscoveryFileCandidate> files =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 1, &error);
  QCOMPARE(files.size(), 1);
  dedup::DirectoryCompletionDrainResult completion;
  QVERIFY2(
    dedup::DurableScanState::finishFileCandidates(
      database, sessionId, {files.constFirst().id}, {}, {}, &error, true, &completion),
    qPrintable(error));
  QCOMPARE(completion.directoriesRequeuedForTraversalRetry, qint64{1});
  QCOMPARE(textValue(database, rootSql), QStringLiteral("0|"));

  const auto retried =
    dedup::DurableScanState::leaseNextDirectory(database, sessionId, bytes(16, '\x67'), &error);
  QVERIFY2(retried.has_value(), qPrintable(error));
  QCOMPARE(retried->id, root->id);
  QCOMPARE(retried->traversalRetryCount, 1);
  qint64 insertedChildDirectories = -1;
  QVERIFY2(
    dedup::DurableScanState::appendDirectoryEnumerationChunk(
      database, *retried, {child}, {file}, &error, nullptr, &insertedChildDirectories),
    qPrintable(error));
  QCOMPARE(insertedChildDirectories, qint64{0});
  dedup::DirectoryEnumerationFinishResult completed;
  QVERIFY2(
    dedup::DurableScanState::finishDirectoryEnumeration(
      database, *retried, dedup::DirectoryEnumerationOutcome::Complete, &error, &completed),
    qPrintable(error));
  QVERIFY(!completed.traversalRetryScheduled);

  // Promoting the re-listed file recognizes the already validated job.
  QVERIFY(dedup::DurableScanState::leaseFileCandidates(database, sessionId, 1, &error).isEmpty());
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QVERIFY2(
    dedup::DurableScanState::drainDirectoryCompletionQueue(database, sessionId, 64, &error)
      .has_value(),
    qPrintable(error));
  QCOMPARE(textValue(database, rootSql), QStringLiteral("3|"));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE directory_id=%1")
        .arg(root->id)),
    qint64{1});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs")), qint64{2});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues")), qint64{0});
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_volumes SET fence_usn=cursor_usn")));
  QVERIFY2(dedup::DurableScanState::completeSession(database, sessionId, &error), qPrintable(error));
}

void DurableScanStateTests::traversalRetryOfVanishedDirectoryDropsItWithoutIssue()
{
  // The retry's lease re-proves the path.  A directory deleted after its walk
  // failed is retired like any vanished directory, together with the prefix
  // its failed walk had published, and nothing is archived.
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const qint64 rootId = scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_dirs SET state=2")));
  QVERIFY(insertFrontierDirectory(
    database, sessionId, QStringLiteral("partial"), QByteArray("partial"), 0, {},
    bytes(16, '\x66'), rootId) > 0);

  QString error;
  const auto partial =
    dedup::DurableScanState::leaseNextDirectory(database, sessionId, bytes(16, '\x71'), &error);
  QVERIFY2(partial.has_value(), qPrintable(error));
  QCOMPARE(partial->relativePath, QStringLiteral("partial"));
  const dedup::DiscoveryChildDirectory inner{
    .relativePath = QStringLiteral("partial/inner"),
    .relativePathKey = QByteArray("partial-inner"),
    .volumeKey = bytes(8, '\x22'),
    .directoryFileId = bytes(16, '\x67'),
  };
  const dedup::DiscoveryFileCandidate file{
    .relativePath = QStringLiteral("partial/a.jpg"),
    .pathKey = QByteArray("partial-a"),
    .volumeSerial = bytes(8, '\x33'),
    .fileId = bytes(16, '\x68'),
    .parentVolumeSerial = bytes(8, '\x33'),
    .parentFileId = bytes(16, '\x66'),
    .mediaType = dedup::MediaType::Photo,
    .sizeBytes = 12,
  };
  QVERIFY2(
    dedup::DurableScanState::appendDirectoryEnumerationChunk(
      database, *partial, {inner}, {file}, &error),
    qPrintable(error));
  QVERIFY2(
    dedup::DurableScanState::finishDirectoryEnumeration(
      database, *partial, dedup::DirectoryEnumerationOutcome::TraversalFailed, &error),
    qPrintable(error));

  // Settle the published prefix so the failed directory is requeued.
  const auto innerLease =
    dedup::DurableScanState::leaseNextDirectory(database, sessionId, bytes(16, '\x72'), &error);
  QVERIFY2(innerLease.has_value(), qPrintable(error));
  QCOMPARE(innerLease->relativePath, inner.relativePath);
  QVERIFY2(
    commitEnumeration(database, *innerLease, {}, {}, &error),
    qPrintable(error));
  const QVector<dedup::DiscoveryFileCandidate> files =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 1, &error);
  QCOMPARE(files.size(), 1);
  QVERIFY2(
    dedup::DurableScanState::finishFileCandidates(
      database, sessionId, {files.constFirst().id}, {}, {}, &error),
    qPrintable(error));

  const auto relisted =
    dedup::DurableScanState::leaseNextDirectory(database, sessionId, bytes(16, '\x73'), &error);
  QVERIFY2(relisted.has_value(), qPrintable(error));
  QCOMPARE(relisted->relativePath, QStringLiteral("partial"));
  QCOMPARE(relisted->traversalRetryCount, 1);
  QVERIFY2(
    dedup::DurableScanState::retireVanishedDirectory(
      database, *relisted, missingComponentDetails(), &error),
    qPrintable(error));

  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE relative_path LIKE 'partial%'")),
    qint64{0});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id=%1").arg(rootId)),
    qint64{3});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues")), qint64{0});
}

void DurableScanStateTests::traversalRetryMarkerIsRequeuedByInterruptedWorkRecovery()
{
  // A waiting retry whose last dependent settled without a queued completion
  // edge (for example across a crash) is still requeued on the next start.
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  QSqlQuery waiting(database);
  QVERIFY(waiting.prepare(QStringLiteral(
    "UPDATE scan_discovery_dirs SET state=2, error=?, pending_file_jobs=0, "
    "traversal_retry_count=1")));
  waiting.addBindValue(dedup::directoryTraversalRetryPendingMarker());
  QVERIFY(waiting.exec());
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_directory_completion_queue")),
    qint64{0});

  QString error;
  QVERIFY2(dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  QCOMPARE(
    textValue(
      database,
      QStringLiteral("SELECT state || '|' || error || '|' || traversal_retry_count "
                     "FROM scan_discovery_dirs")),
    QStringLiteral("0||1"));
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues")), qint64{0});
}

void DurableScanStateTests::incompleteTraversalLocationRestartPreservesUnrelatedScopeAndResolves()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  QString error;
  const auto seeded = seedIncompleteTraversalRestartTarget(database, &error);
  QVERIFY2(seeded.has_value(), qPrintable(error));
  const IncompleteTraversalRestartSeed target = *seeded;
  QVERIFY2(
    seedDistinctIncludedRestartScope(database, target.sessionId),
    "Could not seed the unrelated included scope.");
  const QByteArray siblingKey =
    dedup::binaryPathKeyForDatabase(QStringView(QStringLiteral("D:/other/other.jpg"))).value();
  QVERIFY2(seedRestartMembership(database, target, siblingKey, &error), qPrintable(error));
  QVERIFY2(seedCanonicalFile(database, target.sessionId), qPrintable(error));

  QSqlQuery targetVolumeState(database);
  targetVolumeState.prepare(QStringLiteral(
    "UPDATE scan_discovery_volumes SET state=1 WHERE session_id=? AND volume_key=?"));
  targetVolumeState.addBindValue(target.sessionId);
  targetVolumeState.addBindValue(target.volumeKey);
  QVERIFY2(targetVolumeState.exec(), qPrintable(targetVolumeState.lastError().text()));

  const auto canonicalSplit = dedup::splitCanonicalFilePath(u"C:/canonical.jpg");
  QVERIFY(canonicalSplit.has_value());
  QSqlQuery canonicalBefore(database);
  canonicalBefore.prepare(QStringLiteral(
    "SELECT files.hash FROM files "
    "JOIN file_directories AS dir ON dir.dir_id = files.dir_id "
    "WHERE dir.dir_key = ? AND files.leaf_name = ?"));
  canonicalBefore.addBindValue(canonicalSplit->dirKey);
  canonicalBefore.addBindValue(canonicalSplit->leafName);
  QVERIFY2(canonicalBefore.exec() && canonicalBefore.next(), qPrintable(canonicalBefore.lastError().text()));
  const QByteArray canonicalHash = canonicalBefore.value(0).toByteArray();

  QVERIFY2(
    dedup::DurableScanState::restartIncompleteTraversalScope(
      database,
      target.sessionId,
      target.issueId,
      0,
      target.scopePathKey,
      target.rootFileId,
      target.volumeKey,
      &error),
    qPrintable(error));

  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT generation FROM scan_discovery_sessions WHERE id=%1")
        .arg(target.sessionId)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT discovered_candidates FROM scan_discovery_sessions WHERE id=%1")
        .arg(target.sessionId)),
    qint64{1});
  const QByteArray targetChildKey =
    dedup::binaryPathKeyForDatabase(QStringView(QStringLiteral("C:/scope/old-child"))).value();
  QCOMPARE(membershipCountForKey(database, target.sessionId, targetChildKey), qint64{0});
  QCOMPARE(membershipCountForKey(database, target.sessionId, siblingKey), qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1 AND scope_ordinal=0")
        .arg(target.sessionId)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1 AND scope_ordinal=1 "
        "AND state=3")
        .arg(target.sessionId)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT retry_count FROM scan_directory_issues WHERE id=%1").arg(target.issueId)),
    qint64{1});
  QVERIFY(
    scalar(
      database,
      QStringLiteral("SELECT last_retry_ms FROM scan_directory_issues WHERE id=%1")
        .arg(target.issueId))
    > 0);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT resolution FROM scan_directory_issues WHERE id=%1")
        .arg(target.issueId)),
    qint64{0});

  QSqlQuery canonicalAfter(database);
  canonicalAfter.prepare(QStringLiteral(
    "SELECT files.hash FROM files "
    "JOIN file_directories AS dir ON dir.dir_id = files.dir_id "
    "WHERE dir.dir_key = ? AND files.leaf_name = ?"));
  canonicalAfter.addBindValue(canonicalSplit->dirKey);
  canonicalAfter.addBindValue(canonicalSplit->leafName);
  QVERIFY2(canonicalAfter.exec() && canonicalAfter.next(), qPrintable(canonicalAfter.lastError().text()));
  QCOMPARE(canonicalAfter.value(0).toByteArray(), canonicalHash);

  const auto leased =
    dedup::DurableScanState::leaseNextDirectory(database, target.sessionId, bytes(16, '\x77'), &error);
  QVERIFY2(leased.has_value(), qPrintable(error));
  QCOMPARE(leased->scopeOrdinal, 0);
  QVERIFY2(
    dedup::DurableScanState::finishDirectoryEnumeration(database, *leased, &error),
    qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT resolution FROM scan_directory_issues WHERE id=%1")
        .arg(target.issueId)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT retry_count FROM scan_directory_issues WHERE id=%1")
        .arg(target.issueId)),
    qint64{1});
  QVERIFY(
    scalar(
      database,
      QStringLiteral("SELECT resolved_ms FROM scan_directory_issues WHERE id=%1")
        .arg(target.issueId))
    > 0);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership "
        "WHERE session_id=%1")
        .arg(target.sessionId)),
    qint64{1});
}

void DurableScanStateTests::incompleteTraversalLocationRestartRejectsLeasesSharedVolumeAndOverlap()
{
  {
    TemporaryDatabase fixture;
    QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
    QSqlDatabase& database = fixture.database();
    QString error;
    const auto seeded = seedIncompleteTraversalRestartTarget(database, &error);
    QVERIFY2(seeded.has_value(), qPrintable(error));
    const IncompleteTraversalRestartSeed target = *seeded;
    QVERIFY2(
      seedRestartMembership(database, target, QByteArrayLiteral("unrelated-key"), &error),
      qPrintable(error));
    const auto leased = dedup::DurableScanState::leaseNextDirectory(
      database, target.sessionId, bytes(16, '\x78'), &error);
    QVERIFY2(leased.has_value(), qPrintable(error));
    QVERIFY(!leased->leaseToken.isEmpty());
    error.clear();
    QVERIFY(!dedup::DurableScanState::restartIncompleteTraversalScope(
      database,
      target.sessionId,
      target.issueId,
      0,
      target.scopePathKey,
      target.rootFileId,
      target.volumeKey,
      &error));
    QVERIFY(error.contains(QStringLiteral("active"), Qt::CaseInsensitive));
    QCOMPARE(
      scalar(
        database,
        QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id=%1")
          .arg(target.rootDirectoryId)),
      qint64{1});
    QCOMPARE(
      scalar(
        database,
        QStringLiteral("SELECT retry_count FROM scan_directory_issues WHERE id=%1")
          .arg(target.issueId)),
      qint64{0});
    QCOMPARE(
      scalar(
        database,
        QStringLiteral(
          "SELECT COUNT(*) FROM scan_discovery_candidate_membership WHERE session_id=%1")
          .arg(target.sessionId)),
      qint64{2});
  }

  {
    TemporaryDatabase fixture;
    QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
    QSqlDatabase& database = fixture.database();
    QString error;
    const auto seeded = seedIncompleteTraversalRestartTarget(database, &error);
    QVERIFY2(seeded.has_value(), qPrintable(error));
    const IncompleteTraversalRestartSeed target = *seeded;
    QVERIFY2(
      seedRestartMembership(database, target, QByteArrayLiteral("unrelated-key"), &error),
      qPrintable(error));

    // Admission counters are cumulative fairness history, not durable lease
    // ownership. A legacy database may retain a positive history value after
    // the corresponding frontier row has been returned; restart must not
    // mistake that history for a live lease.
    QSqlQuery admission(database);
    admission.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_volume_admission("
      "session_id,volume_key,directory_lease_count,file_lease_count,updated_ms) "
      "VALUES(?,?,1,0,100)"));
    admission.addBindValue(target.sessionId);
    admission.addBindValue(target.volumeKey);
    QVERIFY2(admission.exec(), qPrintable(admission.lastError().text()));

    error.clear();
    QVERIFY2(dedup::DurableScanState::restartIncompleteTraversalScope(
               database,
               target.sessionId,
               target.issueId,
               0,
               target.scopePathKey,
               target.rootFileId,
               target.volumeKey,
               &error),
             qPrintable(error));
    QCOMPARE(
      scalar(
        database,
        QStringLiteral("SELECT retry_count FROM scan_directory_issues WHERE id=%1")
          .arg(target.issueId)),
      qint64{1});
    QCOMPARE(
      scalar(
        database,
        QStringLiteral(
          "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1 "
          "AND scope_ordinal=0 AND generation=1 AND relative_path='' AND state=0")
          .arg(target.sessionId)),
      qint64{1});
    QCOMPARE(
      scalar(
        database,
        QStringLiteral(
          "SELECT directory_lease_count+file_lease_count "
          "FROM scan_discovery_volume_admission WHERE session_id=%1 AND volume_key=X'%2'")
          .arg(target.sessionId)
          .arg(QString::fromLatin1(target.volumeKey.toHex()))),
      qint64{1});
  }

  {
    TemporaryDatabase fixture;
    QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
    QSqlDatabase& database = fixture.database();
    QString error;
    const auto seeded = seedIncompleteTraversalRestartTarget(database, &error);
    QVERIFY2(seeded.has_value(), qPrintable(error));
    const IncompleteTraversalRestartSeed target = *seeded;
    QVERIFY2(
      seedRestartMembership(database, target, QByteArrayLiteral("unrelated-key"), &error),
      qPrintable(error));
    QSqlQuery sharedScope(database);
    sharedScope.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_scopes("
      "session_id,scope_kind,ordinal,locator,path_key,root_volume_serial,root_file_id,"
      "volume_key,enabled) VALUES(?,0,1,'D:/other',?,?,?,?,1)"));
    sharedScope.addBindValue(target.sessionId);
    sharedScope.addBindValue(QByteArrayLiteral("other-scope"));
    sharedScope.addBindValue(target.volumeSerial);
    sharedScope.addBindValue(bytes(16, '\x66'));
    sharedScope.addBindValue(target.volumeKey);
    QVERIFY2(sharedScope.exec(), qPrintable(sharedScope.lastError().text()));
    error.clear();
    QVERIFY(!dedup::DurableScanState::restartIncompleteTraversalScope(
      database,
      target.sessionId,
      target.issueId,
      0,
      target.scopePathKey,
      target.rootFileId,
      target.volumeKey,
      &error));
    QVERIFY(error.contains(QStringLiteral("physical volume"), Qt::CaseInsensitive));
    QCOMPARE(
      scalar(
        database,
        QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id=%1")
          .arg(target.rootDirectoryId)),
      qint64{0});
    QCOMPARE(
      scalar(
        database,
        QStringLiteral("SELECT retry_count FROM scan_directory_issues WHERE id=%1")
          .arg(target.issueId)),
      qint64{0});
    QCOMPARE(
      scalar(
        database,
        QStringLiteral(
          "SELECT COUNT(*) FROM scan_discovery_candidate_membership WHERE session_id=%1")
          .arg(target.sessionId)),
      qint64{2});
  }

  {
    TemporaryDatabase fixture;
    QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
    QSqlDatabase& database = fixture.database();
    QString error;
    const auto seeded = seedIncompleteTraversalRestartTarget(database, &error);
    QVERIFY2(seeded.has_value(), qPrintable(error));
    const IncompleteTraversalRestartSeed target = *seeded;
    QVERIFY2(
      seedRestartMembership(database, target, QByteArrayLiteral("unrelated-key"), &error),
      qPrintable(error));

    // A corrupt/legacy scope may carry a different volume_key while retaining
    // the physical serial.  Treat the serial as authoritative for overlap
    // protection; retiring the target journal frontier must not race this
    // independently included root.
    QSqlQuery aliasedScope(database);
    aliasedScope.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_scopes("
      "session_id,scope_kind,ordinal,locator,path_key,root_volume_serial,root_file_id,"
      "volume_key,enabled) VALUES(?,0,1,'D:/serial-alias',?,?,?,?,1)"));
    aliasedScope.addBindValue(target.sessionId);
    aliasedScope.addBindValue(QByteArrayLiteral("serial-alias-scope"));
    aliasedScope.addBindValue(target.volumeSerial);
    aliasedScope.addBindValue(bytes(16, '\x66'));
    aliasedScope.addBindValue(bytes(8, '\x23'));
    QVERIFY2(aliasedScope.exec(), qPrintable(aliasedScope.lastError().text()));

    error.clear();
    QVERIFY(!dedup::DurableScanState::restartIncompleteTraversalScope(
      database,
      target.sessionId,
      target.issueId,
      0,
      target.scopePathKey,
      target.rootFileId,
      target.volumeKey,
      &error));
    QVERIFY(error.contains(QStringLiteral("physical volume"), Qt::CaseInsensitive));
    QCOMPARE(
      scalar(
        database,
        QStringLiteral("SELECT retry_count FROM scan_directory_issues WHERE id=%1")
          .arg(target.issueId)),
      qint64{0});
  }

  {
    TemporaryDatabase fixture;
    QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
    QSqlDatabase& database = fixture.database();
    QString error;
    const auto seeded = seedIncompleteTraversalRestartTarget(database, &error);
    QVERIFY2(seeded.has_value(), qPrintable(error));
    const IncompleteTraversalRestartSeed target = *seeded;
    QVERIFY2(
      seedRestartMembership(database, target, QByteArrayLiteral("unrelated-key"), &error),
      qPrintable(error));
    QVERIFY2(seedDistinctIncludedRestartScope(database, target.sessionId), "Could not seed scope.");
    const auto driveRootKey =
      dedup::binaryPathKeyForDatabase(QStringView(QStringLiteral("C:/")));
    QVERIFY(driveRootKey.has_value());
    QSqlQuery rootScope(database);
    rootScope.prepare(QStringLiteral(
      "UPDATE scan_discovery_scopes SET path_key=? "
      "WHERE session_id=? AND scope_kind=0 AND ordinal=0"));
    rootScope.addBindValue(*driveRootKey);
    rootScope.addBindValue(target.sessionId);
    QVERIFY2(rootScope.exec() && rootScope.numRowsAffected() == 1, qPrintable(rootScope.lastError().text()));
    QSqlQuery rootIssue(database);
    rootIssue.prepare(QStringLiteral(
      "UPDATE scan_directory_issues SET scope_path_key=? WHERE id=?"));
    rootIssue.addBindValue(*driveRootKey);
    rootIssue.addBindValue(target.issueId);
    QVERIFY2(rootIssue.exec() && rootIssue.numRowsAffected() == 1, qPrintable(rootIssue.lastError().text()));
    QSqlQuery nestedScope(database);
    nestedScope.prepare(QStringLiteral(
      "UPDATE scan_discovery_scopes SET path_key=? "
      "WHERE session_id=? AND scope_kind=0 AND ordinal=1"));
    nestedScope.addBindValue(
      dedup::binaryPathKeyForDatabase(QStringView(QStringLiteral("C:/nested"))).value());
    nestedScope.addBindValue(target.sessionId);
    QVERIFY2(nestedScope.exec(), qPrintable(nestedScope.lastError().text()));
    error.clear();
    QVERIFY(!dedup::DurableScanState::restartIncompleteTraversalScope(
      database,
      target.sessionId,
      target.issueId,
      0,
      *driveRootKey,
      target.rootFileId,
      target.volumeKey,
      &error));
    QVERIFY(error.contains(QStringLiteral("overlaps"), Qt::CaseInsensitive));
    QCOMPARE(
      scalar(
        database,
        QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id=%1")
          .arg(target.rootDirectoryId)),
      qint64{0});
    QCOMPARE(
      scalar(
        database,
        QStringLiteral("SELECT retry_count FROM scan_directory_issues WHERE id=%1")
          .arg(target.issueId)),
      qint64{0});
    QCOMPARE(
      scalar(
        database,
        QStringLiteral(
          "SELECT COUNT(*) FROM scan_discovery_candidate_membership WHERE session_id=%1")
          .arg(target.sessionId)),
      qint64{2});
  }
}

void DurableScanStateTests::incompleteTraversalLocationRestartRejectsStaleIdentityAndMissingVolume()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  QString error;
  const auto seeded = seedIncompleteTraversalRestartTarget(database, &error);
  QVERIFY2(seeded.has_value(), qPrintable(error));
  const IncompleteTraversalRestartSeed target = *seeded;
  QVERIFY2(
    seedRestartMembership(database, target, QByteArrayLiteral("unrelated-key"), &error),
    qPrintable(error));

  // The scope's persisted root-volume identity is part of the authorization
  // contract.  A volume row that still has the expected key is insufficient
  // when the scope's recorded serial was changed or truncated independently.
  QVERIFY2(
    exec(
      database,
      QStringLiteral(
        "UPDATE scan_discovery_scopes SET root_volume_serial=X'3333333333333333' "
        "WHERE session_id=%1 AND scope_kind=0 AND ordinal=0")
        .arg(target.sessionId),
      &error),
    qPrintable(error));
  error.clear();
  QVERIFY(!dedup::DurableScanState::restartIncompleteTraversalScope(
    database,
    target.sessionId,
    target.issueId,
    0,
    target.scopePathKey,
    target.rootFileId,
    target.volumeKey,
    &error));
  QVERIFY(error.contains(QStringLiteral("volume"), Qt::CaseInsensitive));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT retry_count FROM scan_directory_issues WHERE id=%1")
        .arg(target.issueId)),
    qint64{0});
  QVERIFY2(
    exec(
      database,
      QStringLiteral(
        "UPDATE scan_discovery_scopes SET root_volume_serial=X'2222222222222222' "
        "WHERE session_id=%1 AND scope_kind=0 AND ordinal=0")
        .arg(target.sessionId),
      &error),
    qPrintable(error));

  error.clear();
  QVERIFY(!dedup::DurableScanState::restartIncompleteTraversalScope(
    database,
    target.sessionId,
    target.issueId,
    0,
    target.scopePathKey,
    bytes(16, '\x66'),
    target.volumeKey,
    &error));
  QVERIFY(error.contains(QStringLiteral("stale"), Qt::CaseInsensitive));
  QSqlQuery unchangedScope(database);
  unchangedScope.prepare(QStringLiteral(
    "SELECT root_file_id FROM scan_discovery_scopes WHERE session_id=? AND scope_kind=0 "
    "AND ordinal=0"));
  unchangedScope.addBindValue(target.sessionId);
  QVERIFY2(
    unchangedScope.exec() && unchangedScope.next(),
    qPrintable(unchangedScope.lastError().text()));
  QCOMPARE(unchangedScope.value(0).toByteArray(), target.rootFileId);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id=%1")
        .arg(target.rootDirectoryId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT retry_count FROM scan_directory_issues WHERE id=%1")
        .arg(target.issueId)),
    qint64{0});

  QSqlQuery removeVolume(database);
  removeVolume.prepare(QStringLiteral(
    "DELETE FROM scan_discovery_volumes WHERE session_id=? AND volume_key=?"));
  removeVolume.addBindValue(target.sessionId);
  removeVolume.addBindValue(target.volumeKey);
  QVERIFY2(removeVolume.exec(), qPrintable(removeVolume.lastError().text()));
  error.clear();
  QVERIFY(!dedup::DurableScanState::restartIncompleteTraversalScope(
    database,
    target.sessionId,
    target.issueId,
    0,
    target.scopePathKey,
    target.rootFileId,
    target.volumeKey,
    &error));
  QVERIFY(error.contains(QStringLiteral("volume"), Qt::CaseInsensitive));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id=%1")
        .arg(target.rootDirectoryId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT retry_count FROM scan_directory_issues WHERE id=%1")
        .arg(target.issueId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership WHERE session_id=%1")
        .arg(target.sessionId)),
    qint64{2});
}

void DurableScanStateTests::journalPageAdvancesCheckpointOnlyWithHandledRows()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  dedup::DiscoveryChange first;
  first.volumeKey = bytes(8, '\x22');
  first.usn = 11;
  first.reasonMask = 1;
  first.fileId = bytes(16, '\x41');
  first.parentFileId = bytes(16, '\x51');
  first.changeKind = 1;
  dedup::DiscoveryChange second = first;
  second.usn = 12;
  second.fileId = bytes(16, '\x42');

  QString error;
  QVERIFY2(
    dedup::DurableScanState::enqueueJournalChanges(database, sessionId, {first, second}, &error),
    qPrintable(error));
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_volumes SET fence_usn = 13 WHERE session_id = %1")
      .arg(sessionId)));

  QSqlQuery ids(database);
  QVERIFY(ids.exec(QStringLiteral("SELECT id FROM scan_change_queue ORDER BY usn")));
  QVector<qint64> queueIds;
  while (ids.next())
  {
    queueIds.push_back(ids.value(0).toLongLong());
  }
  QCOMPARE(queueIds.size(), 2);

  // A page cannot move the cursor beyond a still-pending queued change.
  QVERIFY(!dedup::DurableScanState::commitJournalPage(
    database, sessionId, bytes(8, '\x22'), {queueIds.constFirst()}, {}, 13, &error));
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT cursor_usn FROM scan_discovery_volumes")), qint64{10});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_change_queue WHERE state = 0")),
    qint64{2});

  error.clear();
  QVERIFY2(
    dedup::DurableScanState::commitJournalPage(
      database, sessionId, bytes(8, '\x22'), queueIds, {}, 13, &error),
    qPrintable(error));
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT cursor_usn FROM scan_discovery_volumes")), qint64{13});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_change_queue WHERE state = 1")),
    qint64{2});
}

void DurableScanStateTests::journalDuplicateOrEmptyEnqueuePreservesCompletedSnapshot()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);

  dedup::DiscoveryChange change;
  change.volumeKey = bytes(8, '\x22');
  change.usn = 11;
  change.reasonMask = 1;
  change.fileId = bytes(16, '\x41');
  change.parentFileId = bytes(16, '\x51');
  change.changeKind = 1;

  QString error;
  QVERIFY2(
    dedup::DurableScanState::enqueueJournalChanges(database, sessionId, {change}, &error),
    qPrintable(error));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_sessions SET state=5,coverage_state=1,completed_ms=200,"
      "updated_ms=201,error='completed-snapshot',discovered_candidates=7,"
      "candidate_plan_state=1,candidate_count_valid=1,unique_checked_count=7,"
      "unique_checked_count_valid=1 WHERE id=%1")
      .arg(sessionId),
    &error));

  const auto assertSnapshot = [&]() {
    QSqlQuery snapshot(database);
    QVERIFY2(
      snapshot.prepare(QStringLiteral(
        "SELECT state,coverage_state,completed_ms,updated_ms,error,discovered_candidates,"
        "candidate_plan_state,candidate_count_valid,unique_checked_count,"
        "unique_checked_count_valid FROM scan_discovery_sessions WHERE id=?")),
      qPrintable(snapshot.lastError().text()));
    snapshot.bindValue(0, sessionId);
    QVERIFY2(snapshot.exec() && snapshot.next(), qPrintable(snapshot.lastError().text()));
    QCOMPARE(snapshot.value(0).toInt(), 5);
    QCOMPARE(snapshot.value(1).toInt(), 1);
    QCOMPARE(snapshot.value(2).toLongLong(), qint64{200});
    QCOMPARE(snapshot.value(3).toLongLong(), qint64{201});
    QCOMPARE(snapshot.value(4).toString(), QStringLiteral("completed-snapshot"));
    QCOMPARE(snapshot.value(5).toLongLong(), qint64{7});
    QCOMPARE(snapshot.value(6).toInt(), 1);
    QCOMPARE(snapshot.value(7).toInt(), 1);
    QCOMPARE(snapshot.value(8).toLongLong(), qint64{7});
    QCOMPARE(snapshot.value(9).toInt(), 1);
  };

  error.clear();
  QVERIFY2(
    dedup::DurableScanState::enqueueJournalChanges(database, sessionId, {change}, &error),
    qPrintable(error));
  assertSnapshot();

  error.clear();
  QVERIFY2(
    dedup::DurableScanState::enqueueJournalChanges(database, sessionId, {}, &error),
    qPrintable(error));
  assertSnapshot();
}

void DurableScanStateTests::journalQueuePageSelectionIsBoundedAndUsnScoped()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QVector<dedup::DiscoveryChange> changes;
  changes.reserve(6);
  for (qint64 usn = 10; usn < 16; ++usn)
  {
    dedup::DiscoveryChange change;
    change.volumeKey = bytes(8, '\x22');
    change.usn = usn;
    change.reasonMask = 1;
    change.fileId = bytes(16, static_cast<char>('A' + usn - 10));
    change.parentFileId = bytes(16, '\x51');
    change.changeKind = 1;
    changes.push_back(std::move(change));
  }

  QString error;
  QVERIFY2(
    dedup::DurableScanState::enqueueJournalChanges(database, sessionId, changes, &error),
    qPrintable(error));

  QHash<qint64, qint64> queueIdsByUsn;
  QSqlQuery ids(database);
  QVERIFY2(
    ids.exec(QStringLiteral(
      "SELECT usn,id FROM scan_change_queue WHERE session_id=%1 AND volume_key=X'2222222222222222' "
      "ORDER BY usn,id")
                .arg(sessionId)),
    qPrintable(ids.lastError().text()));
  while (ids.next())
  {
    queueIdsByUsn.insert(ids.value(0).toLongLong(), ids.value(1).toLongLong());
  }
  QCOMPARE(queueIdsByUsn.size(), 6);

  QSqlQuery plan(database);
  QVERIFY2(
    plan.prepare(QStringLiteral(
      "EXPLAIN QUERY PLAN SELECT id FROM scan_change_queue "
      "INDEXED BY idx_scan_change_queue_pending "
      "WHERE session_id=? AND volume_key=? AND state=0 "
      "AND usn>=? AND usn<? ORDER BY usn,id LIMIT ?")),
    qPrintable(plan.lastError().text()));
  plan.bindValue(0, sessionId);
  plan.bindValue(1, bytes(8, '\x22'));
  plan.bindValue(2, 10);
  plan.bindValue(3, 16);
  plan.bindValue(4, dedup::kMaximumJournalPageRecords + 1);
  QVERIFY2(plan.exec(), qPrintable(plan.lastError().text()));
  QStringList planDetails;
  while (plan.next())
  {
    planDetails.push_back(plan.value(3).toString());
  }
  const QString planText = planDetails.join(QStringLiteral(" | "));
  QVERIFY2(planText.contains(QStringLiteral("idx_scan_change_queue_pending")), qPrintable(planText));
  QVERIFY2(!planText.contains(QStringLiteral("SCAN scan_change_queue"), Qt::CaseInsensitive), qPrintable(planText));
  QVERIFY2(!planText.contains(QStringLiteral("TEMP B-TREE"), Qt::CaseInsensitive), qPrintable(planText));

  // readSince starts at the checkpoint itself and returns a checkpoint just
  // after the last record.  The first bounded page therefore owns [10,13),
  // while the next page owns [13,16); neither query may borrow rows from the
  // other page.
  const auto firstPage = dedup::DurableScanState::loadPendingJournalChangeIdsForPage(
    database, sessionId, bytes(8, '\x22'), 10, 13, &error);
  QVERIFY2(firstPage.has_value(), qPrintable(error));
  QVector<qint64> expectedFirstPage{
    queueIdsByUsn.value(10), queueIdsByUsn.value(11), queueIdsByUsn.value(12)};
  QCOMPARE(*firstPage, expectedFirstPage);

  const auto secondPage = dedup::DurableScanState::loadPendingJournalChangeIdsForPage(
    database, sessionId, bytes(8, '\x22'), 13, 16, &error);
  QVERIFY2(secondPage.has_value(), qPrintable(error));
  QVector<qint64> expectedSecondPage{
    queueIdsByUsn.value(13), queueIdsByUsn.value(14), queueIdsByUsn.value(15)};
  QCOMPARE(*secondPage, expectedSecondPage);

  // A terminal/stale row is not part of pending page ownership, even when it
  // remains inside the same USN interval.
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_change_queue SET state=1 WHERE id=%1")
      .arg(queueIdsByUsn.value(11))));
  const auto afterStaleRow = dedup::DurableScanState::loadPendingJournalChangeIdsForPage(
    database, sessionId, bytes(8, '\x22'), 10, 13, &error);
  QVERIFY2(afterStaleRow.has_value(), qPrintable(error));
  QVector<qint64> expectedAfterStaleRow{queueIdsByUsn.value(10), queueIdsByUsn.value(12)};
  QCOMPARE(*afterStaleRow, expectedAfterStaleRow);

  const auto emptyPage = dedup::DurableScanState::loadPendingJournalChangeIdsForPage(
    database, sessionId, bytes(8, '\x22'), 16, 16, &error);
  QVERIFY2(emptyPage.has_value(), qPrintable(error));
  QVERIFY(emptyPage->isEmpty());

  error.clear();
  const auto invalidRange = dedup::DurableScanState::loadPendingJournalChangeIdsForPage(
    database, sessionId, bytes(8, '\x22'), 20, 19, &error);
  QVERIFY(!invalidRange.has_value());
  QVERIFY(error.contains(QStringLiteral("invalid"), Qt::CaseInsensitive));
}

void DurableScanStateTests::journalQueuePageSelectionRejectsOversizedIntervals()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QVector<dedup::DiscoveryChange> firstBatch;
  firstBatch.reserve(dedup::kMaximumJournalPageRecords);
  for (int index = 0; index < dedup::kMaximumJournalPageRecords; ++index)
  {
    dedup::DiscoveryChange change;
    change.volumeKey = bytes(8, '\x22');
    change.usn = 100 + index;
    change.reasonMask = 1;
    change.fileId = bytes(16, static_cast<char>(index & 0x7f));
    change.parentFileId = bytes(16, '\x51');
    change.changeKind = 1;
    firstBatch.push_back(std::move(change));
  }
  dedup::DiscoveryChange finalChange = firstBatch.constLast();
  finalChange.usn = 100 + dedup::kMaximumJournalPageRecords;

  QString error;
  QVERIFY2(
    dedup::DurableScanState::enqueueJournalChanges(database, sessionId, firstBatch, &error),
    qPrintable(error));
  QVERIFY2(
    dedup::DurableScanState::enqueueJournalChanges(database, sessionId, {finalChange}, &error),
    qPrintable(error));

  error.clear();
  const auto oversized = dedup::DurableScanState::loadPendingJournalChangeIdsForPage(
    database,
    sessionId,
    bytes(8, '\x22'),
    100,
    100 + dedup::kMaximumJournalPageRecords + 1,
    &error);
  QVERIFY(!oversized.has_value());
  QVERIFY(error.contains(QStringLiteral("page limit"), Qt::CaseInsensitive));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_change_queue WHERE session_id=%1 AND state=0")
        .arg(sessionId)),
    qint64{dedup::kMaximumJournalPageRecords + 1});
}

void DurableScanStateTests::journalQueueDescriptorLoaderIsBoundedAndStateExplicit()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_volumes SET fence_usn=30 WHERE session_id=%1")
      .arg(sessionId)));
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_dirs SET state=3 WHERE session_id=%1")
      .arg(sessionId)));

  QVector<dedup::DiscoveryChange> changes;
  for (qint64 usn = 10; usn < 13; ++usn)
  {
    dedup::DiscoveryChange change;
    change.volumeKey = bytes(8, '\x22');
    change.usn = usn;
    change.reasonMask = usn * 3;
    change.fileId = bytes(16, static_cast<char>('A' + usn - 10));
    change.parentFileId = bytes(16, '\x51');
    change.oldPathKey = usn == 10 ? QByteArrayLiteral("old-key") : QByteArray();
    change.newPathKey = QByteArrayLiteral("new-key-") + QByteArray::number(usn);
    change.changeKind = static_cast<int>(usn - 10);
    changes.push_back(std::move(change));
  }
  // Keep two records at the same USN so replay must merge the three
  // state-partitioned queries back into deterministic (usn,id) order.
  for (int duplicate = 0; duplicate < 3; ++duplicate)
  {
    dedup::DiscoveryChange change;
    change.volumeKey = bytes(8, '\x22');
    change.usn = 20;
    change.reasonMask = 40 + duplicate;
    change.fileId = bytes(16, static_cast<char>('D' + duplicate));
    change.parentFileId = bytes(16, '\x51');
    change.newPathKey = QByteArrayLiteral("same-usn-") + QByteArray::number(duplicate);
    change.changeKind = 1;
    changes.push_back(std::move(change));
  }
  QString error;
  QVERIFY2(
    dedup::DurableScanState::enqueueJournalChanges(database, sessionId, changes, &error),
    qPrintable(error));
  const auto witness = dedup::DurableScanState::reserveJournalMaterializationWitness(
    database,
    sessionId,
    bytes(8, '\x22'),
    1,
    1,
    bytes(32, '\x11'),
    bytes(8, '\x33'),
    bytes(8, '\x44'),
    30,
    &error);
  QVERIFY2(witness.has_value(), qPrintable(error));

  const auto pending = dedup::DurableScanState::loadJournalChangeDescriptorsForPage(
    database, *witness, 10, 21, 8, false, &error);
  QVERIFY2(pending.has_value(), qPrintable(error));
  QCOMPARE(pending->size(), 6);
  QCOMPARE(pending->at(0).change.usn, qint64{10});
  QCOMPARE(pending->at(1).change.usn, qint64{11});
  QCOMPARE(pending->at(2).change.usn, qint64{12});
  QCOMPARE(pending->at(0).change.reasonMask, qint64{30});
  QCOMPARE(pending->at(0).change.oldPathKey, QByteArrayLiteral("old-key"));
  QCOMPARE(pending->at(1).change.oldPathKey, QByteArray());
  QCOMPARE(pending->at(2).change.newPathKey, QByteArrayLiteral("new-key-12"));
  QCOMPARE(pending->at(0).state, dedup::DiscoveryChangeState::Pending);
  for (const auto& descriptor : *pending)
  {
    QVERIFY(descriptor.id > 0);
    QCOMPARE(descriptor.change.volumeKey, bytes(8, '\x22'));
    QCOMPARE(descriptor.change.fileId.size(), 16);
    QCOMPARE(descriptor.change.parentFileId, bytes(16, '\x51'));
    QVERIFY(descriptor.change.changeKind >= 0 && descriptor.change.changeKind <= 4);
  }

  // Descriptor loading is read-only and does not alter queue state.
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_change_queue WHERE session_id=%1 AND state=0")
        .arg(sessionId)),
    qint64{6});

  QSqlQuery terminalize(database);
  terminalize.prepare(QStringLiteral(
    "UPDATE scan_change_queue SET state=? WHERE session_id=? AND usn=?"));
  terminalize.bindValue(0, static_cast<int>(dedup::DiscoveryChangeState::Applied));
  terminalize.bindValue(1, sessionId);
  terminalize.bindValue(2, 11);
  QVERIFY2(terminalize.exec(), qPrintable(terminalize.lastError().text()));
  terminalize.bindValue(0, static_cast<int>(dedup::DiscoveryChangeState::Rejected));
  terminalize.bindValue(2, 12);
  QVERIFY2(terminalize.exec(), qPrintable(terminalize.lastError().text()));

  const auto pendingOnly = dedup::DurableScanState::loadJournalChangeDescriptorsForPage(
    database, *witness, 10, 13, 4, false, &error);
  QVERIFY2(pendingOnly.has_value(), qPrintable(error));
  QCOMPARE(pendingOnly->size(), 1);
  QCOMPARE(pendingOnly->constFirst().change.usn, qint64{10});
  QCOMPARE(pendingOnly->constFirst().state, dedup::DiscoveryChangeState::Pending);

  const auto replay = dedup::DurableScanState::loadJournalChangeDescriptorsForPage(
    database, *witness, 10, 21, 8, true, &error);
  QVERIFY2(replay.has_value(), qPrintable(error));
  QCOMPARE(replay->size(), 6);
  QCOMPARE(replay->at(0).state, dedup::DiscoveryChangeState::Pending);
  QCOMPARE(replay->at(1).state, dedup::DiscoveryChangeState::Applied);
  QCOMPARE(replay->at(2).state, dedup::DiscoveryChangeState::Rejected);
  QCOMPARE(replay->at(3).change.usn, qint64{20});
  QCOMPARE(replay->at(4).change.usn, qint64{20});
  QCOMPARE(replay->at(5).change.usn, qint64{20});
  QVERIFY(replay->at(3).id < replay->at(4).id);
  QVERIFY(replay->at(4).id < replay->at(5).id);

  const auto empty = dedup::DurableScanState::loadJournalChangeDescriptorsForPage(
    database, *witness, 13, 13, 4, false, &error);
  QVERIFY2(empty.has_value(), qPrintable(error));
  QVERIFY(empty->isEmpty());

  error.clear();
  const auto bounded = dedup::DurableScanState::loadJournalChangeDescriptorsForPage(
    database, *witness, 10, 13, 2, true, &error);
  QVERIFY(!bounded.has_value());
  QVERIFY(error.contains(QStringLiteral("limit"), Qt::CaseInsensitive));

  // The overflow probe is per state partition as well as aggregate: one of
  // the same-USN rows remains Pending while two are moved to Applied, so the
  // Applied query must reject its second row when only one slot remains.
  QSqlQuery terminalizeSameUsn(database);
  terminalizeSameUsn.prepare(QStringLiteral(
    "UPDATE scan_change_queue SET state=? WHERE id=?"));
  for (const qint64 id : {replay->at(3).id, replay->at(4).id})
  {
    terminalizeSameUsn.bindValue(0, static_cast<int>(dedup::DiscoveryChangeState::Applied));
    terminalizeSameUsn.bindValue(1, id);
    QVERIFY2(terminalizeSameUsn.exec(), qPrintable(terminalizeSameUsn.lastError().text()));
  }
  error.clear();
  const auto oversizedState = dedup::DurableScanState::loadJournalChangeDescriptorsForPage(
    database, *witness, 20, 21, 2, true, &error);
  QVERIFY(!oversizedState.has_value());
  QVERIFY(error.contains(QStringLiteral("limit"), Qt::CaseInsensitive));

  auto staleWitness = *witness;
  staleWitness.configurationDigest = bytes(32, '\x12');
  error.clear();
  QVERIFY(!dedup::DurableScanState::loadJournalChangeDescriptorsForPage(
             database, staleWitness, 10, 13, 4, false, &error)
             .has_value());
  QVERIFY(error.contains(QStringLiteral("stale"), Qt::CaseInsensitive));

  error.clear();
  QVERIFY(!dedup::DurableScanState::loadJournalChangeDescriptorsForPage(
             database, *witness, 10, 31, 4, false, &error)
             .has_value());
  QVERIFY(error.contains(QStringLiteral("invalid"), Qt::CaseInsensitive));

  for (const int state : {0, 1, 2})
  {
    QSqlQuery plan(database);
    QVERIFY2(
      plan.prepare(QStringLiteral(
        "EXPLAIN QUERY PLAN SELECT id,usn,reason_mask,file_id,parent_file_id,old_path_key,"
        "new_path_key,change_kind,state FROM scan_change_queue INDEXED BY "
        "idx_scan_change_queue_pending WHERE session_id=? AND volume_key=? AND state=? "
        "AND usn>=? AND usn<? ORDER BY usn,id LIMIT ?")),
      qPrintable(plan.lastError().text()));
    plan.bindValue(0, sessionId);
    plan.bindValue(1, bytes(8, '\x22'));
    plan.bindValue(2, state);
    plan.bindValue(3, 10);
    plan.bindValue(4, 21);
    plan.bindValue(5, 4);
    QVERIFY2(plan.exec(), qPrintable(plan.lastError().text()));
    QStringList details;
    while (plan.next())
    {
      details.push_back(plan.value(3).toString());
    }
    const QString planText = details.join(QStringLiteral(" | "));
    QVERIFY2(
      planText.contains(QStringLiteral("idx_scan_change_queue_pending")), qPrintable(planText));
    QVERIFY2(
      !planText.contains(QStringLiteral("SCAN scan_change_queue"), Qt::CaseInsensitive),
      qPrintable(planText));
    QVERIFY2(!planText.contains(QStringLiteral("TEMP B-TREE"), Qt::CaseInsensitive), qPrintable(planText));
  }
}

void DurableScanStateTests::journalPageUsesHalfOpenUsnBoundary()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QVector<dedup::DiscoveryChange> changes;
  for (qint64 usn = 10; usn < 15; ++usn)
  {
    dedup::DiscoveryChange change;
    change.volumeKey = bytes(8, '\x22');
    change.usn = usn;
    change.reasonMask = 1;
    change.fileId = bytes(16, static_cast<char>('A' + usn - 10));
    change.parentFileId = bytes(16, '\x51');
    change.changeKind = 1;
    changes.push_back(std::move(change));
  }

  QString error;
  QVERIFY2(
    dedup::DurableScanState::enqueueJournalChanges(database, sessionId, changes, &error),
    qPrintable(error));
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_volumes SET fence_usn=15 WHERE session_id=%1")
      .arg(sessionId)));

  const auto firstPage = dedup::DurableScanState::loadPendingJournalChangeIdsForPage(
    database, sessionId, bytes(8, '\x22'), 10, 13, &error);
  QVERIFY2(firstPage.has_value(), qPrintable(error));
  QCOMPARE(firstPage->size(), 3);
  const auto nextPage = dedup::DurableScanState::loadPendingJournalChangeIdsForPage(
    database, sessionId, bytes(8, '\x22'), 13, 15, &error);
  QVERIFY2(nextPage.has_value(), qPrintable(error));
  QCOMPARE(nextPage->size(), 2);

  // The row at the returned checkpoint (USN 13) belongs to the next page.
  // The first page can therefore commit through cursor 13 while leaving it
  // pending for the successor page.
  QVERIFY2(
    dedup::DurableScanState::commitJournalPage(
      database, sessionId, bytes(8, '\x22'), *firstPage, {}, 13, &error),
    qPrintable(error));
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT cursor_usn FROM scan_discovery_volumes")),
    qint64{13});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_change_queue WHERE state=0")),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_change_queue WHERE usn=13 AND session_id=%1")
        .arg(sessionId)),
    qint64{0});

  // Passing the boundary row to the old cursor is rejected atomically.  The
  // failed update cannot mark USN 13 terminal or move the cursor backward.
  error.clear();
  QVERIFY(!dedup::DurableScanState::commitJournalPage(
    database, sessionId, bytes(8, '\x22'), {nextPage->constFirst()}, {}, 13, &error));
  QVERIFY(!error.isEmpty());
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT cursor_usn FROM scan_discovery_volumes")),
    qint64{13});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_change_queue WHERE usn=13 AND session_id=%1")
        .arg(sessionId)),
    qint64{0});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_change_queue WHERE state=0")),
    qint64{2});
}

void DurableScanStateTests::journalMaterializationWitnessSchemaDefaultsAndFreshReservation()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET state=3 WHERE session_id=%1")
      .arg(sessionId)));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_volumes SET fence_usn=20 WHERE session_id=%1")
      .arg(sessionId)));

  // A row written by an older additive schema omits both new proof columns.
  // SQLite must supply the conservative defaults: its initial cursor is
  // unknown and it is not eligible to close an exact candidate plan.
  QSqlQuery legacy(database);
  QVERIFY(legacy.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_journal_materialization_witness("
    "session_id,volume_key,generation,authorization_epoch,configuration_digest,"
    "volume_serial,journal_id,fixed_fence_usn,materialized_cursor_usn,created_ms,updated_ms) "
    "VALUES(?,?,?,?,?,?,?,?,?,?,?)")));
  legacy.addBindValue(sessionId);
  legacy.addBindValue(bytes(8, '\x22'));
  legacy.addBindValue(1);
  legacy.addBindValue(1);
  legacy.addBindValue(bytes(32, '\x11'));
  legacy.addBindValue(bytes(8, '\x33'));
  legacy.addBindValue(bytes(8, '\x44'));
  legacy.addBindValue(20);
  legacy.addBindValue(10);
  legacy.addBindValue(100);
  legacy.addBindValue(100);
  QVERIFY2(legacy.exec(), qPrintable(legacy.lastError().text()));

  QString error;
  const auto legacyWitness = dedup::DurableScanState::loadJournalMaterializationWitness(
    database, sessionId, bytes(8, '\x22'), &error);
  QVERIFY2(legacyWitness.has_value(), qPrintable(error));
  QCOMPARE(legacyWitness->initialCursorUsn, qint64{-1});
  QVERIFY(!legacyWitness->allObligationsOwned);
  QCOMPARE(legacyWitness->materializedCursorUsn, qint64{10});

  QVERIFY(exec(
    database,
    QStringLiteral(
      "DELETE FROM scan_discovery_journal_materialization_witness "
      "WHERE session_id=%1 AND volume_key=X'2222222222222222'")
      .arg(sessionId)));
  const auto freshWitness = dedup::DurableScanState::reserveJournalMaterializationWitness(
    database,
    sessionId,
    bytes(8, '\x22'),
    1,
    1,
    bytes(32, '\x11'),
    bytes(8, '\x33'),
    bytes(8, '\x44'),
    20,
    &error);
  QVERIFY2(freshWitness.has_value(), qPrintable(error));
  QCOMPARE(freshWitness->initialCursorUsn, qint64{10});
  QCOMPARE(freshWitness->materializedCursorUsn, qint64{10});
  QVERIFY(freshWitness->allObligationsOwned);
}

void DurableScanStateTests::journalMaterializationAdmissionInvalidatesProofAndRejectsClosedPlan()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET state=3 WHERE session_id=%1")
      .arg(sessionId)));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_volumes SET fence_usn=20 WHERE session_id=%1")
      .arg(sessionId)));

  QString error;
  const auto witness = dedup::DurableScanState::reserveJournalMaterializationWitness(
    database,
    sessionId,
    bytes(8, '\x22'),
    1,
    1,
    bytes(32, '\x11'),
    bytes(8, '\x33'),
    bytes(8, '\x44'),
    20,
    &error);
  QVERIFY2(witness.has_value(), qPrintable(error));
  const auto emptyPage = dedup::DurableScanState::recordJournalMaterializationPage(
    database, *witness, 10, 20, {}, {}, &error);
  QVERIFY2(emptyPage.has_value(), qPrintable(error));
  QVERIFY(emptyPage->witness.allObligationsOwned);
  QCOMPARE(emptyPage->witness.materializedCursorUsn, qint64{20});

  dedup::DiscoveryChange change;
  change.volumeKey = bytes(8, '\x22');
  change.usn = 15; // Inside the already materialized [10,20) interval.
  change.reasonMask = 1;
  change.fileId = bytes(16, '\x61');
  change.parentFileId = bytes(16, '\x55');
  change.changeKind = 1;
  QVERIFY2(
    dedup::DurableScanState::enqueueJournalChanges(database, sessionId, {change}, &error),
    qPrintable(error));
  const auto invalidated = dedup::DurableScanState::loadJournalMaterializationWitness(
    database, sessionId, bytes(8, '\x22'), &error);
  QVERIFY2(invalidated.has_value(), qPrintable(error));
  QCOMPARE(invalidated->materializedCursorUsn, qint64{20});
  QVERIFY(!invalidated->allObligationsOwned);

  // Close the plan after the proof was invalidated.  A duplicate replay of
  // the same queue row is an idempotent no-op and is allowed, but a newly
  // admitted row must roll back rather than reopen the exact snapshot.
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_sessions SET state=3,candidate_plan_state=1 "
      "WHERE id=%1")
      .arg(sessionId)));
  error.clear();
  QVERIFY2(
    dedup::DurableScanState::enqueueJournalChanges(database, sessionId, {change}, &error),
    qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_change_queue WHERE session_id=%1 AND state=0")
        .arg(sessionId)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT candidate_plan_state FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{1});

  auto newChange = change;
  newChange.usn = 16;
  newChange.fileId = bytes(16, '\x62');
  error.clear();
  QVERIFY(!dedup::DurableScanState::enqueueJournalChanges(
    database, sessionId, {newChange}, &error));
  QVERIFY(error.contains(QStringLiteral("successor"), Qt::CaseInsensitive));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_change_queue WHERE session_id=%1 AND state=0")
        .arg(sessionId)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT candidate_plan_state FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{1});
  const auto afterRejectedAdmission = dedup::DurableScanState::loadJournalMaterializationWitness(
    database, sessionId, bytes(8, '\x22'), &error);
  QVERIFY2(afterRejectedAdmission.has_value(), qPrintable(error));
  QVERIFY(!afterRejectedAdmission->allObligationsOwned);
}

void DurableScanStateTests::journalMaterializationWitnessFreezesIdentityAndCursor()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_volumes SET fence_usn=20 WHERE session_id=%1")
      .arg(sessionId)));
  dedup::JournalMaterializationReservationFence reservationSnapshot;
  reservationSnapshot.state = 0;
  reservationSnapshot.cursorUsn = 10;
  reservationSnapshot.fenceUsn = 20;
  reservationSnapshot.requireTraversalDrained = true;
  QString error;
  const auto blockedReservation =
    dedup::DurableScanState::reserveJournalMaterializationWitness(
      database,
      sessionId,
      bytes(8, '\x22'),
      1,
      1,
      bytes(32, '\x11'),
      bytes(8, '\x33'),
      bytes(8, '\x44'),
      20,
      &error,
      &reservationSnapshot);
  QVERIFY(!blockedReservation.has_value());
  QVERIFY(error.contains(QStringLiteral("traversal"), Qt::CaseInsensitive));
  auto changedSnapshot = reservationSnapshot;
  changedSnapshot.fenceUsn = 21;
  error.clear();
  const auto staleReservation =
    dedup::DurableScanState::reserveJournalMaterializationWitness(
      database,
      sessionId,
      bytes(8, '\x22'),
      1,
      1,
      bytes(32, '\x11'),
      bytes(8, '\x33'),
      bytes(8, '\x44'),
      20,
      &error,
      &changedSnapshot);
  QVERIFY(!staleReservation.has_value());
  QVERIFY(error.contains(QStringLiteral("snapshot"), Qt::CaseInsensitive));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET state=3 WHERE session_id=%1")
      .arg(sessionId)));

  QSqlQuery directory(database);
  QVERIFY(directory.exec(QStringLiteral(
    "SELECT id FROM scan_discovery_dirs WHERE session_id=%1")
                              .arg(sessionId)));
  QVERIFY(directory.next());
  const qint64 directoryId = directory.value(0).toLongLong();

  QSqlQuery candidate(database);
  candidate.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files(session_id,directory_id,relative_path,path_key,"
    "volume_serial,file_id,media_type,state,created_ms,updated_ms) "
    "VALUES(?,?,?, ?,?,?,1,1,100,100)"));
  candidate.addBindValue(sessionId);
  candidate.addBindValue(directoryId);
  candidate.addBindValue(QStringLiteral("journal-added.jpg"));
  candidate.addBindValue(QByteArrayLiteral("journal-added-key"));
  candidate.addBindValue(bytes(8, '\x33'));
  candidate.addBindValue(bytes(16, '\x61'));
  QVERIFY2(candidate.exec(), qPrintable(candidate.lastError().text()));
  const qint64 candidateId = candidate.lastInsertId().toLongLong();
  QVERIFY(candidateId > 0);
  QVERIFY2(
    insertMembershipRow(
      database, sessionId, QByteArrayLiteral("journal-added-key"), 1, std::nullopt, &error),
    qPrintable(error));

  QVector<dedup::DiscoveryChange> changes;
  for (qint64 usn = 10; usn < 13; ++usn)
  {
    dedup::DiscoveryChange change;
    change.volumeKey = bytes(8, '\x22');
    change.usn = usn;
    change.reasonMask = 1;
    change.fileId = bytes(16, static_cast<char>('A' + usn - 10));
    change.parentFileId = bytes(16, '\x55');
    change.oldPathKey = usn == 10 ? QByteArrayLiteral("old-key") : QByteArray();
    change.newPathKey = QByteArrayLiteral("new-key-") + QByteArray::number(usn);
    change.changeKind = 1;
    changes.push_back(std::move(change));
  }
  QVERIFY2(
    dedup::DurableScanState::enqueueJournalChanges(database, sessionId, changes, &error),
    qPrintable(error));

  QSqlQuery queue(database);
  QVERIFY(queue.exec(QStringLiteral(
    "SELECT id,usn FROM scan_change_queue WHERE session_id=%1 ORDER BY usn")
                              .arg(sessionId)));
  QVector<qint64> queueIds;
  QVector<qint64> queueUsns;
  while (queue.next())
  {
    queueIds.push_back(queue.value(0).toLongLong());
    queueUsns.push_back(queue.value(1).toLongLong());
  }
  QCOMPARE(queueIds.size(), 3);

  const QByteArray digest = bytes(32, '\x11');
  const auto witness = dedup::DurableScanState::reserveJournalMaterializationWitness(
    database,
    sessionId,
    bytes(8, '\x22'),
    1,
    1,
    digest,
    bytes(8, '\x33'),
    bytes(8, '\x44'),
    20,
    &error,
    &reservationSnapshot);
  QVERIFY2(witness.has_value(), qPrintable(error));
  QCOMPARE(witness->materializedCursorUsn, qint64{10});
  QCOMPARE(witness->fixedFenceUsn, qint64{20});

  dedup::JournalMaterializationDispositionRecord owned;
  owned.queueId = queueIds.at(0);
  owned.usn = queueUsns.at(0);
  owned.pathKey = QByteArrayLiteral("journal-added-key");
  owned.oldPathKey = QByteArrayLiteral("old-key");
  owned.newPathKey = QByteArrayLiteral("new-key-10");
  owned.operation = dedup::JournalMaterializationOperation::Add;
  owned.disposition = dedup::JournalMaterializationDisposition::OwnedValidation;
  owned.candidateId = candidateId;

  dedup::JournalMaterializationDispositionRecord deferred;
  deferred.queueId = queueIds.at(1);
  deferred.usn = queueUsns.at(1);
  deferred.pathKey = QByteArrayLiteral("journal-deferred-key");
  deferred.newPathKey = QByteArrayLiteral("new-key-11");
  deferred.operation = dedup::JournalMaterializationOperation::Remove;
  deferred.disposition = dedup::JournalMaterializationDisposition::DeferredNextGeneration;
  deferred.obligation = QStringLiteral("leased candidate retained for next generation");

  dedup::JournalMaterializationDispositionRecord ignored;
  ignored.queueId = queueIds.at(2);
  ignored.usn = queueUsns.at(2);
  ignored.newPathKey = QByteArrayLiteral("new-key-12");
  ignored.operation = dedup::JournalMaterializationOperation::Irrelevant;
  ignored.disposition = dedup::JournalMaterializationDisposition::Ignored;

  const auto page = dedup::DurableScanState::recordJournalMaterializationPage(
    database, *witness, 10, 13, queueIds, {owned, deferred, ignored}, &error);
  QVERIFY2(page.has_value(), qPrintable(error));
  QCOMPARE(page->queueRowsOwned, qint64{3});
  QCOMPARE(page->dispositionsInserted, qint64{3});
  QVERIFY(page->cursorAdvanced);
  QVERIFY(!page->idempotentReplay);
  QCOMPARE(page->witness.materializedCursorUsn, qint64{13});
  QVERIFY(!page->witness.allObligationsOwned);

  // Completing the remaining interval cannot restore the proof after a
  // deferred obligation.  The sticky bit keeps this session resumable until
  // a successor generation resolves the ambiguity.
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_sessions SET candidate_plan_state=0,"
      "candidate_count_valid=1 WHERE id=%1")
      .arg(sessionId)));
  const auto deferredTail = dedup::DurableScanState::recordJournalMaterializationPage(
    database, *witness, 13, 20, {}, {}, &error);
  QVERIFY2(deferredTail.has_value(), qPrintable(error));
  QVERIFY(!deferredTail->witness.allObligationsOwned);
  const auto deferredPlan = dedup::DurableScanState::closeCandidatePlanIfDiscoverySettled(
    database, sessionId, &error);
  QVERIFY2(deferredPlan.has_value(), qPrintable(error));
  QVERIFY(!deferredPlan->discoveredCandidatesExact);

  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT cursor_usn FROM scan_discovery_volumes WHERE session_id=%1")
        .arg(sessionId)),
    qint64{10});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_change_queue WHERE session_id=%1 AND state=0")
        .arg(sessionId)),
    qint64{3});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_journal_materialization_dispositions "
        "WHERE session_id=%1")
        .arg(sessionId)),
    qint64{3});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_files WHERE id=%1").arg(candidateId)),
    qint64{1});

  auto wrongPath = owned;
  wrongPath.pathKey = QByteArrayLiteral("unrelated-candidate-key");
  error.clear();
  QVERIFY(!dedup::DurableScanState::recordJournalMaterializationPage(
             database, *witness, 10, 13, queueIds, {wrongPath, deferred, ignored}, &error)
             .has_value());
  QVERIFY(error.contains(QStringLiteral("candidate"), Qt::CaseInsensitive));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_journal_materialization_dispositions "
        "WHERE session_id=%1")
        .arg(sessionId)),
    qint64{3});

  const auto replay = dedup::DurableScanState::recordJournalMaterializationPage(
    database, *witness, 10, 13, queueIds, {owned, deferred, ignored}, &error);
  QVERIFY2(replay.has_value(), qPrintable(error));
  QVERIFY(!replay->cursorAdvanced);
  QVERIFY(replay->idempotentReplay);
  QCOMPARE(replay->dispositionsInserted, qint64{0});
  // The replay is idempotent, so it reports the current durable cursor after
  // the deferred tail advanced it to the fence; it must not rewind to the
  // older page boundary.
  QCOMPARE(replay->witness.materializedCursorUsn, qint64{20});

  const auto loaded = dedup::DurableScanState::loadJournalMaterializationWitness(
    database, sessionId, bytes(8, '\x22'), &error);
  QVERIFY2(loaded.has_value(), qPrintable(error));
  QVERIFY(sameWitnessIdentityForTest(*loaded, *witness));
  QCOMPARE(loaded->materializedCursorUsn, qint64{20});

  error.clear();
  const auto changedFence = dedup::DurableScanState::reserveJournalMaterializationWitness(
    database,
    sessionId,
    bytes(8, '\x22'),
    1,
    1,
    digest,
    bytes(8, '\x33'),
    bytes(8, '\x44'),
    21,
    &error);
  QVERIFY(!changedFence.has_value());
  QVERIFY(error.contains(QStringLiteral("immutable"), Qt::CaseInsensitive));
}

void DurableScanStateTests::journalMaterializationWitnessClosesPlanBeforeAppliedCursor()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET state=3 WHERE session_id=%1")
      .arg(sessionId)));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_volumes SET fence_usn=20 WHERE session_id=%1")
      .arg(sessionId)));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_sessions SET candidate_plan_state=0,"
      "candidate_count_valid=1,discovered_candidates=0 WHERE id=%1")
      .arg(sessionId)));

  QString error;
  auto pendingCandidate = journalCandidateForTest(15);
  pendingCandidate.sourceUsn = 15;
  pendingCandidate.pathKey = QByteArrayLiteral("journal-pending-key");
  pendingCandidate.relativePath = QStringLiteral("journal-pending.jpg");
  pendingCandidate.path = QStringLiteral("C:/scope/journal-pending.jpg");
  auto leasedCandidate = journalCandidateForTest(16);
  leasedCandidate.sourceUsn = 16;
  leasedCandidate.pathKey = QByteArrayLiteral("journal-leased-key");
  leasedCandidate.relativePath = QStringLiteral("journal-leased.jpg");
  leasedCandidate.path = QStringLiteral("C:/scope/journal-leased.jpg");
  dedup::JournalCandidateAdmissionResult admission;
  QVERIFY2(
    dedup::DurableScanState::admitJournalCandidates(
      database,
      sessionId,
      journalCandidateIdentityForTest(),
      900,
      QStringLiteral("materialization-closure-test"),
      {pendingCandidate, leasedCandidate},
      &admission,
      &error),
    qPrintable(error));
  QCOMPARE(admission.admittedIds.size(), 2);
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_journal_candidates SET state=1,lease_run_id=901,"
      "lease_token=X'01' WHERE id=%1")
      .arg(admission.admittedIds.at(1))));

  QVector<dedup::DiscoveryChange> changes;
  for (const auto& candidate : {pendingCandidate, leasedCandidate})
  {
    dedup::DiscoveryChange change;
    change.volumeKey = bytes(8, '\x22');
    change.usn = candidate.sourceUsn;
    change.reasonMask = 1;
    change.fileId = candidate.fileId;
    change.parentFileId = candidate.parentFileId;
    change.newPathKey = candidate.pathKey;
    change.changeKind = 1;
    changes.push_back(std::move(change));
  }
  QVERIFY2(
    dedup::DurableScanState::enqueueJournalChanges(database, sessionId, changes, &error),
    qPrintable(error));

  QVector<qint64> queueIds;
  QSqlQuery queue(database);
  QVERIFY(queue.exec(QStringLiteral(
    "SELECT id FROM scan_change_queue WHERE session_id=%1 ORDER BY usn")
                       .arg(sessionId)));
  while (queue.next())
  {
    queueIds.push_back(queue.value(0).toLongLong());
  }
  QCOMPARE(queueIds.size(), 2);

  const auto witness = dedup::DurableScanState::reserveJournalMaterializationWitness(
    database,
    sessionId,
    bytes(8, '\x22'),
    1,
    1,
    bytes(32, '\x11'),
    bytes(8, '\x33'),
    bytes(8, '\x44'),
    20,
    &error);
  QVERIFY2(witness.has_value(), qPrintable(error));
  QCOMPARE(witness->initialCursorUsn, qint64{10});
  QVERIFY(witness->allObligationsOwned);

  dedup::JournalMaterializationDispositionRecord pending;
  pending.queueId = queueIds.at(0);
  pending.usn = 15;
  pending.pathKey = pendingCandidate.pathKey;
  pending.newPathKey = pendingCandidate.pathKey;
  pending.operation = dedup::JournalMaterializationOperation::Add;
  pending.disposition = dedup::JournalMaterializationDisposition::OwnedValidation;
  pending.candidateKind = dedup::JournalMaterializationCandidateKind::JournalCandidateLane;
  pending.candidateId = admission.admittedIds.at(0);
  dedup::JournalMaterializationDispositionRecord leased = pending;
  leased.queueId = queueIds.at(1);
  leased.usn = 16;
  leased.pathKey = leasedCandidate.pathKey;
  leased.newPathKey = leasedCandidate.pathKey;
  leased.candidateId = admission.admittedIds.at(1);
  const auto page = dedup::DurableScanState::recordJournalMaterializationPage(
    database, *witness, 10, 20, queueIds, {pending, leased}, &error);
  QVERIFY2(page.has_value(), qPrintable(error));
  QCOMPARE(page->witness.materializedCursorUsn, qint64{20});
  QVERIFY(page->witness.allObligationsOwned);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_journal_candidates "
        "WHERE session_id=%1 AND state=0")
        .arg(sessionId)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_journal_candidates "
        "WHERE session_id=%1 AND state=1")
        .arg(sessionId)),
    qint64{1});

  // The queue row and volume applied cursor remain pending at the durable
  // validation boundary.  The witness nevertheless closes discovery because
  // every obligation in the fixed [initial,fence) interval is owned.
  const auto closed = dedup::DurableScanState::closeCandidatePlanIfDiscoverySettled(
    database, sessionId, &error);
  QVERIFY2(closed.has_value(), qPrintable(error));
  QVERIFY(closed->discoveredCandidatesExact);
  QCOMPARE(closed->candidatePlanState, dedup::DiscoveryCandidatePlanState::Closed);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT cursor_usn FROM scan_discovery_volumes WHERE session_id=%1")
        .arg(sessionId)),
    qint64{10});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT state FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{3});
}

void DurableScanStateTests::journalMaterializationWitnessRejectsPendingOutsideCapturedInterval()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET state=3 WHERE session_id=%1")
      .arg(sessionId)));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_volumes SET fence_usn=20 WHERE session_id=%1")
      .arg(sessionId)));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_sessions SET candidate_plan_state=0,"
      "candidate_count_valid=1,discovered_candidates=0 WHERE id=%1")
      .arg(sessionId)));

  QVector<dedup::DiscoveryChange> changes;
  for (const qint64 usn : {qint64{15}, qint64{20}})
  {
    dedup::DiscoveryChange change;
    change.volumeKey = bytes(8, '\x22');
    change.usn = usn;
    change.reasonMask = 1;
    change.fileId = bytes(16, static_cast<char>('a' + usn - 15));
    change.parentFileId = bytes(16, '\x73');
    change.changeKind = 1;
    changes.push_back(std::move(change));
  }
  QString error;
  QVERIFY2(
    dedup::DurableScanState::enqueueJournalChanges(database, sessionId, changes, &error),
    qPrintable(error));

  QVector<qint64> queueIds;
  QSqlQuery queue(database);
  QVERIFY(queue.exec(QStringLiteral(
    "SELECT id,usn FROM scan_change_queue WHERE session_id=%1 ORDER BY usn")
                       .arg(sessionId)));
  while (queue.next())
  {
    if (queue.value(1).toLongLong() == 15)
    {
      queueIds.push_back(queue.value(0).toLongLong());
    }
  }
  QCOMPARE(queueIds.size(), 1);

  const auto witness = dedup::DurableScanState::reserveJournalMaterializationWitness(
    database,
    sessionId,
    bytes(8, '\x22'),
    1,
    1,
    bytes(32, '\x11'),
    bytes(8, '\x33'),
    bytes(8, '\x44'),
    20,
    &error);
  QVERIFY2(witness.has_value(), qPrintable(error));

  dedup::JournalMaterializationDispositionRecord ignored;
  ignored.queueId = queueIds.constFirst();
  ignored.usn = 15;
  ignored.operation = dedup::JournalMaterializationOperation::Irrelevant;
  ignored.disposition = dedup::JournalMaterializationDisposition::Ignored;
  const auto page = dedup::DurableScanState::recordJournalMaterializationPage(
    database, *witness, 10, 20, queueIds, {ignored}, &error);
  QVERIFY2(page.has_value(), qPrintable(error));
  QVERIFY(page->witness.allObligationsOwned);

  // The second queue row is at the fixed fence and is outside [10,20).  It
  // must keep the plan resumable even though validation owns the captured
  // prefix and the volume's applied cursor has not moved yet.
  const auto open = dedup::DurableScanState::closeCandidatePlanIfDiscoverySettled(
    database, sessionId, &error);
  QVERIFY2(open.has_value(), qPrintable(error));
  QVERIFY(!open->discoveredCandidatesExact);
  QCOMPARE(open->candidatePlanState, dedup::DiscoveryCandidatePlanState::Open);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT candidate_count_valid FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{1});
}

void DurableScanStateTests::journalMaterializationOwnedValidationDistinguishesCandidateKinds()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_volumes SET fence_usn=20 WHERE session_id=%1")
      .arg(sessionId)));
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_dirs SET state=3 WHERE session_id=%1")
      .arg(sessionId)));

  // The additive column is present on fresh databases and defaults old rows
  // to the normal discovery-file namespace.
  QSqlQuery column(database);
  QVERIFY(column.exec(QStringLiteral(
    "PRAGMA table_info(scan_discovery_journal_materialization_dispositions)")));
  bool foundCandidateKind = false;
  while (column.next())
  {
    if (column.value(1).toString() == QStringLiteral("candidate_kind"))
    {
      foundCandidateKind = true;
      QCOMPARE(column.value(3).toInt(), 1);
      QCOMPARE(column.value(4).toString(), QStringLiteral("0"));
    }
  }
  QVERIFY(foundCandidateKind);

  QSqlQuery directory(database);
  QVERIFY(directory.exec(QStringLiteral(
    "SELECT id FROM scan_discovery_dirs WHERE session_id=%1")
                              .arg(sessionId)));
  QVERIFY(directory.next());
  const qint64 directoryId = directory.value(0).toLongLong();

  QSqlQuery normalCandidate(database);
  normalCandidate.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files(session_id,directory_id,relative_path,path_key,"
    "volume_serial,file_id,media_type,state,created_ms,updated_ms) "
    "VALUES(?,?,?,?,?,?,1,0,100,100)"));
  normalCandidate.addBindValue(sessionId);
  normalCandidate.addBindValue(directoryId);
  normalCandidate.addBindValue(QStringLiteral("normal-kind.jpg"));
  normalCandidate.addBindValue(QByteArrayLiteral("normal-kind-key"));
  normalCandidate.addBindValue(bytes(8, '\x33'));
  normalCandidate.addBindValue(bytes(16, '\x61'));
  QVERIFY2(normalCandidate.exec(), qPrintable(normalCandidate.lastError().text()));
  const qint64 normalCandidateId = normalCandidate.lastInsertId().toLongLong();
  QVERIFY(normalCandidateId > 0);

  QString membershipError;
  QVERIFY2(
    insertMembershipRow(
      database, sessionId, QByteArrayLiteral("normal-kind-key"), 1, std::nullopt, &membershipError),
    qPrintable(membershipError));

  auto laneCandidate = journalCandidateForTest(77);
  laneCandidate.path = QStringLiteral("C:/scope/lane-kind.jpg");
  laneCandidate.pathKey = QByteArrayLiteral("lane-kind-key");
  laneCandidate.relativePath = QStringLiteral("lane-kind.jpg");
  laneCandidate.sourceUsn = 11;
  QString error;
  const auto identity = journalCandidateIdentityForTest();
  dedup::JournalCandidateAdmissionResult admission;
  QVERIFY2(
    dedup::DurableScanState::admitJournalCandidates(
      database,
      sessionId,
      identity,
      701,
      QStringLiteral("candidate-kind-test"),
      {laneCandidate},
      &admission,
      &error),
    qPrintable(error));
  QCOMPARE(admission.admittedIds.size(), 1);
  const qint64 laneCandidateId = admission.admittedIds.constFirst();
  // Each table owns its own AUTOINCREMENT namespace.  This is the collision
  // the discriminator must prevent from being interpreted cross-table.
  QCOMPARE(laneCandidateId, normalCandidateId);

  QVector<dedup::DiscoveryChange> changes;
  for (qint64 usn = 10; usn < 12; ++usn)
  {
    dedup::DiscoveryChange change;
    change.volumeKey = bytes(8, '\x22');
    change.usn = usn;
    change.reasonMask = 1;
    change.fileId = bytes(16, static_cast<char>('A' + usn - 10));
    change.parentFileId = bytes(16, '\x55');
    change.changeKind = 1;
    changes.push_back(std::move(change));
  }
  QVERIFY2(
    dedup::DurableScanState::enqueueJournalChanges(database, sessionId, changes, &error),
    qPrintable(error));

  QVector<qint64> queueIds;
  QVector<qint64> queueUsns;
  QSqlQuery queue(database);
  QVERIFY(queue.exec(QStringLiteral(
    "SELECT id,usn FROM scan_change_queue WHERE session_id=%1 ORDER BY usn")
                       .arg(sessionId)));
  while (queue.next())
  {
    queueIds.push_back(queue.value(0).toLongLong());
    queueUsns.push_back(queue.value(1).toLongLong());
  }
  QCOMPARE(queueIds.size(), 2);

  const auto witness = dedup::DurableScanState::reserveJournalMaterializationWitness(
    database,
    sessionId,
    bytes(8, '\x22'),
    1,
    1,
    bytes(32, '\x11'),
    bytes(8, '\x33'),
    bytes(8, '\x44'),
    20,
    &error);
  QVERIFY2(witness.has_value(), qPrintable(error));

  dedup::JournalMaterializationDispositionRecord normal;
  normal.queueId = queueIds.at(0);
  normal.usn = queueUsns.at(0);
  normal.pathKey = QByteArrayLiteral("normal-kind-key");
  normal.operation = dedup::JournalMaterializationOperation::Add;
  normal.disposition = dedup::JournalMaterializationDisposition::OwnedValidation;
  normal.candidateId = normalCandidateId;

  dedup::JournalMaterializationDispositionRecord lane;
  lane.queueId = queueIds.at(1);
  lane.usn = queueUsns.at(1);
  lane.pathKey = QByteArrayLiteral("lane-kind-key");
  lane.operation = dedup::JournalMaterializationOperation::Add;
  lane.disposition = dedup::JournalMaterializationDisposition::OwnedValidation;
  lane.candidateKind = dedup::JournalMaterializationCandidateKind::JournalCandidateLane;
  lane.candidateId = laneCandidateId;

  const auto page = dedup::DurableScanState::recordJournalMaterializationPage(
    database, *witness, 10, 12, queueIds, {normal, lane}, &error);
  QVERIFY2(page.has_value(), qPrintable(error));
  QVERIFY(page->cursorAdvanced);
  QCOMPARE(page->dispositionsInserted, qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_journal_materialization_dispositions "
        "WHERE session_id=%1 AND candidate_kind=0")
        .arg(sessionId)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_journal_materialization_dispositions "
        "WHERE session_id=%1 AND candidate_kind=1")
        .arg(sessionId)),
    qint64{1});

  // Replaying with the same kind is idempotent, while treating the lane ID as
  // a normal-file ID must fail closed even though the numeric IDs collide.
  error.clear();
  const auto replay = dedup::DurableScanState::recordJournalMaterializationPage(
    database, *witness, 10, 12, queueIds, {normal, lane}, &error);
  QVERIFY2(replay.has_value(), qPrintable(error));
  QVERIFY(replay->idempotentReplay);
  QCOMPARE(replay->dispositionsInserted, qint64{0});

  auto wrongKind = lane;
  wrongKind.candidateKind = dedup::JournalMaterializationCandidateKind::NormalDiscoveryFile;
  error.clear();
  QVERIFY(!dedup::DurableScanState::recordJournalMaterializationPage(
             database, *witness, 10, 12, queueIds, {normal, wrongKind}, &error)
             .has_value());
  QVERIFY(error.contains(QStringLiteral("candidate"), Qt::CaseInsensitive));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_journal_materialization_dispositions "
        "WHERE session_id=%1")
        .arg(sessionId)),
    qint64{2});

  // Removing the lane membership invalidates the journal-table proof.  Replay
  // the already committed page so the failure is isolated to that proof; it
  // must not move the cursor or delete the earlier dispositions.
  QCOMPARE(
    deleteMembershipForKey(database, sessionId, QByteArrayLiteral("lane-kind-key")),
    qint64{1});
  error.clear();
  QVERIFY(!dedup::DurableScanState::recordJournalMaterializationPage(
             database,
             page->witness,
             10,
             12,
             queueIds,
             {normal, lane},
             &error)
             .has_value());
  QVERIFY(error.contains(QStringLiteral("candidate"), Qt::CaseInsensitive));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT materialized_cursor_usn FROM "
        "scan_discovery_journal_materialization_witness "
        "WHERE session_id=%1 AND volume_key=X'2222222222222222'")
        .arg(sessionId)),
    qint64{12});
  QVERIFY2(
    insertMembershipRow(
      database, sessionId, QByteArrayLiteral("lane-kind-key"), 1, std::nullopt, &error),
    qPrintable(error));
  error.clear();
  const auto restoredReplay = dedup::DurableScanState::recordJournalMaterializationPage(
    database,
    page->witness,
    10,
    12,
    queueIds,
    {normal, lane},
    &error);
  QVERIFY2(restoredReplay.has_value(), qPrintable(error));
  QVERIFY(restoredReplay->idempotentReplay);

  const auto explain = [&](const QString& sql) {
    QSqlQuery plan(database);
    QString text;
    if (!plan.exec(QStringLiteral("EXPLAIN QUERY PLAN ") + sql))
    {
      return QStringLiteral("ERROR: ") + plan.lastError().text();
    }
    while (plan.next())
    {
      text += plan.value(3).toString() + QLatin1Char('\n');
    }
    return text;
  };
  const QString normalPlan = explain(QStringLiteral(
    "SELECT COUNT(*) FROM scan_discovery_files AS candidate "
    "JOIN scan_discovery_dirs AS directory ON directory.id=candidate.directory_id "
    "AND directory.session_id=candidate.session_id "
    "WHERE candidate.id=1 AND candidate.session_id=%1 AND candidate.path_key=X'6E6F726D616C2D6B696E642D6B6579' "
    "AND candidate.volume_serial=X'3333333333333333' AND directory.volume_key=X'2222222222222222' "
    "AND directory.generation=1 AND candidate.state IN(0,1)")
    .arg(sessionId));
  QVERIFY2(normalPlan.contains(QStringLiteral("USING INTEGER PRIMARY KEY")), qPrintable(normalPlan));
  QVERIFY2(!normalPlan.contains(QStringLiteral("SCAN scan_discovery_files"), Qt::CaseInsensitive), qPrintable(normalPlan));
  QVERIFY2(!normalPlan.contains(QStringLiteral("USE TEMP B-TREE"), Qt::CaseInsensitive), qPrintable(normalPlan));

  const QString lanePlan = explain(QStringLiteral(
    "SELECT COUNT(*) FROM scan_discovery_journal_candidates AS candidate "
    "WHERE candidate.id=1 AND candidate.session_id=%1 AND candidate.generation=1 "
    "AND candidate.volume_key=X'2222222222222222' AND candidate.volume_serial=X'3333333333333333' "
    "AND candidate.path_key=X'6C616E652D6B696E642D6B6579' AND candidate.source_usn=11 "
    "AND candidate.operation=1 AND candidate.state IN(0,1)")
    .arg(sessionId));
  QVERIFY2(lanePlan.contains(QStringLiteral("USING INTEGER PRIMARY KEY")), qPrintable(lanePlan));
  QVERIFY2(!lanePlan.contains(QStringLiteral("SCAN scan_discovery_journal_candidates"), Qt::CaseInsensitive), qPrintable(lanePlan));
  QVERIFY2(!lanePlan.contains(QStringLiteral("USE TEMP B-TREE"), Qt::CaseInsensitive), qPrintable(lanePlan));

  const QString membershipLookupPlan = explain(QStringLiteral(
    "SELECT membership.plan_generation "
    "FROM scan_discovery_membership_prefixes AS prefix "
    "JOIN scan_discovery_candidate_membership AS membership "
    "ON membership.session_id=prefix.session_id AND membership.prefix_id=prefix.id "
    "WHERE prefix.session_id=%1 AND prefix.dir_key='' AND membership.leaf_hash=zeroblob(16) "
    "LIMIT 1")
    .arg(sessionId));
  QVERIFY2(
    membershipLookupPlan.contains(QStringLiteral("PRIMARY KEY"), Qt::CaseInsensitive),
    qPrintable(membershipLookupPlan));
  QVERIFY2(
    !membershipLookupPlan.contains(
      QStringLiteral("SCAN scan_discovery_candidate_membership"), Qt::CaseInsensitive),
    qPrintable(membershipLookupPlan));
}

void DurableScanStateTests::returnLeasedFileJobsCanComposeInCallerTransaction()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  const qint64 directoryId = scalar(
    database,
    QStringLiteral("SELECT id FROM scan_discovery_dirs WHERE session_id=%1 LIMIT 1")
      .arg(sessionId));
  QVERIFY(directoryId > 0);
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET pending_file_jobs=1 WHERE id=%1")
      .arg(directoryId)));

  QSqlQuery insert(database);
  insert.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files("
    "session_id,directory_id,relative_path,path_key,volume_serial,file_id,"
    "parent_volume_serial,parent_file_id,media_type,state,created_ms,updated_ms) "
    "VALUES(?,?,?,?,?,?,?, ?,1,1,100,100)"));
  insert.addBindValue(sessionId);
  insert.addBindValue(directoryId);
  insert.addBindValue(QStringLiteral("caller-transaction-file"));
  insert.addBindValue(QByteArrayLiteral("caller-transaction-file"));
  insert.addBindValue(bytes(8, '\x33'));
  insert.addBindValue(bytes(16, '\x61'));
  insert.addBindValue(bytes(8, '\x33'));
  insert.addBindValue(bytes(16, '\x55'));
  QVERIFY2(insert.exec(), qPrintable(insert.lastError().text()));
  const qint64 fileId = insert.lastInsertId().toLongLong();
  QVERIFY(fileId > 0);

  QString error;
  QVERIFY(database.transaction());
  QVERIFY2(
    dedup::DurableScanState::returnLeasedFileJobs(
      database, sessionId, {fileId}, &error, false),
    qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_files WHERE id=%1").arg(fileId)),
    qint64{0});
  QVERIFY(database.rollback());
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_files WHERE id=%1").arg(fileId)),
    qint64{1});

  // A composed caller transaction remains the caller's responsibility even
  // when the bounded return rejects its input before issuing SQL.
  error.clear();
  QVERIFY(database.transaction());
  QVERIFY(!dedup::DurableScanState::returnLeasedFileJobs(
    database, sessionId, {fileId, fileId}, &error, false));
  QVERIFY2(!error.isEmpty(), qPrintable(error));
  QVERIFY2(
    exec(
      database,
      QStringLiteral(
        "UPDATE scan_discovery_files SET retry_count=retry_count+1 WHERE id=%1")
        .arg(fileId)),
    qPrintable(database.lastError().text()));
  QVERIFY(database.rollback());

  error.clear();
  QVERIFY(database.transaction());
  QVERIFY2(
    dedup::DurableScanState::returnLeasedFileJobs(
      database, sessionId, {fileId}, &error, false),
    qPrintable(error));
  QVERIFY(database.commit());
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_files WHERE id=%1").arg(fileId)),
    qint64{0});
}

void DurableScanStateTests::preparedStageRunMarkerIsAtomicWithExactFileLease()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET pending_file_jobs=2 WHERE session_id=%1")
      .arg(sessionId)));

  QSqlQuery files(database);
  files.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files(session_id,directory_id,relative_path,path_key,"
    "volume_serial,file_id,parent_volume_serial,parent_file_id,media_type,state,created_ms,updated_ms) "
    "SELECT ?,id,?,?,?, ?,?,?,1,0,100,100 FROM scan_discovery_dirs WHERE session_id=?"));
  files.addBindValue(sessionId);
  files.addBindValue(QStringLiteral("prepared-marker-a.jpg"));
  files.addBindValue(QByteArrayLiteral("prepared-marker-a"));
  files.addBindValue(bytes(8, '\x33'));
  files.addBindValue(bytes(16, '\x61'));
  files.addBindValue(bytes(8, '\x33'));
  files.addBindValue(bytes(16, '\x55'));
  files.addBindValue(sessionId);
  QVERIFY2(files.exec(), qPrintable(files.lastError().text()));
  const qint64 firstId = files.lastInsertId().toLongLong();
  QVERIFY(firstId > 0);

  files.finish();
  files.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files(session_id,directory_id,relative_path,path_key,"
    "volume_serial,file_id,parent_volume_serial,parent_file_id,media_type,state,created_ms,updated_ms) "
    "SELECT ?,id,?,?,?, ?,?,?,1,0,100,100 FROM scan_discovery_dirs WHERE session_id=?"));
  files.addBindValue(sessionId);
  files.addBindValue(QStringLiteral("prepared-marker-b.jpg"));
  files.addBindValue(QByteArrayLiteral("prepared-marker-b"));
  files.addBindValue(bytes(8, '\x33'));
  files.addBindValue(bytes(16, '\x62'));
  files.addBindValue(bytes(8, '\x33'));
  files.addBindValue(bytes(16, '\x55'));
  files.addBindValue(sessionId);
  QVERIFY2(files.exec(), qPrintable(files.lastError().text()));
  const qint64 secondId = files.lastInsertId().toLongLong();
  QVERIFY(secondId > firstId);

  QString error;
  const dedup::PreparedStageRunMarkerOwner owner{
    .scanRunId = 9101,
    .sessionId = sessionId,
    .generation = 1,
    .leaseRunId = 9102,
    .leaseToken = QByteArrayLiteral("prepared-marker-token"),
  };
  const auto leased = dedup::DurableScanState::leaseFileCandidates(
    database, sessionId, 1, &error, 0, &owner);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(leased.size(), 1);
  const qint64 leasedId = leased.constFirst().id;
  QVERIFY(leasedId == firstId || leasedId == secondId);

  const auto marker =
    dedup::DurableScanState::loadPreparedStageRunMarker(database, owner.scanRunId, &error);
  QVERIFY2(marker.has_value(), qPrintable(error));
  QCOMPARE(marker->sessionId, sessionId);
  QCOMPARE(marker->generation, 1);
  QCOMPARE(marker->leaseRunId, owner.leaseRunId);
  QCOMPARE(marker->leaseToken, owner.leaseToken);
  QCOMPARE(marker->leasedFileIds, QVector<qint64>{leasedId});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1 AND state=1")
        .arg(sessionId)),
    qint64{1});

  error.clear();
  const auto secondLease = dedup::DurableScanState::leaseFileCandidates(
    database, sessionId, 1, &error, 0, &owner);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(secondLease.size(), 1);
  const qint64 secondLeasedId = secondLease.constFirst().id;
  QVERIFY(secondLeasedId != leasedId);
  error.clear();
  const auto mergedMarker =
    dedup::DurableScanState::loadPreparedStageRunMarker(database, owner.scanRunId, &error);
  QVERIFY2(mergedMarker.has_value(), qPrintable(error));
  const QVector<qint64> expectedMergedIds{
    qMin(leasedId, secondLeasedId), qMax(leasedId, secondLeasedId)};
  QCOMPARE(mergedMarker->leasedFileIds, expectedMergedIds);

  const dedup::PreparedStageRunMarkerOwner wrongOwner{
    .scanRunId = owner.scanRunId,
    .sessionId = owner.sessionId,
    .generation = owner.generation,
    .leaseRunId = owner.leaseRunId + 1,
    .leaseToken = owner.leaseToken,
  };
  error.clear();
  QVERIFY(!dedup::DurableScanState::clearPreparedStageRunMarker(
    database,
    wrongOwner.scanRunId,
    wrongOwner.sessionId,
    wrongOwner.generation,
    wrongOwner.leaseRunId,
    wrongOwner.leaseToken,
    &error));
  QVERIFY2(error.contains(QStringLiteral("owner"), Qt::CaseInsensitive), qPrintable(error));
  QVERIFY(
    dedup::DurableScanState::loadPreparedStageRunMarker(database, owner.scanRunId, &error)
      .has_value());

  error.clear();
  QVERIFY(!dedup::DurableScanState::clearPreparedStageRunMarker(
    database,
    owner.scanRunId,
    owner.sessionId,
    owner.generation,
    owner.leaseRunId,
    owner.leaseToken,
    &error));
  QVERIFY2(error.contains(QStringLiteral("leased"), Qt::CaseInsensitive), qPrintable(error));

  error.clear();
  QVERIFY2(
    dedup::DurableScanState::returnLeasedFileJobs(
      database, sessionId, {leasedId, secondLeasedId}, &error),
    qPrintable(error));
  error.clear();
  QVERIFY2(
    dedup::DurableScanState::clearPreparedStageRunMarker(
      database,
      owner.scanRunId,
      owner.sessionId,
      owner.generation,
      owner.leaseRunId,
      owner.leaseToken,
      &error),
    qPrintable(error));
  QVERIFY(!dedup::DurableScanState::loadPreparedStageRunMarker(database, owner.scanRunId, &error));

  // A marker owner from a different session must fail the same transaction
  // that selected the candidate.  In particular, the temporary state=1 lease
  // and its admission counters must not survive the owner-identity check.
  const dedup::PreparedStageRunMarkerOwner wrongSessionOwner{
    .scanRunId = 9301,
    .sessionId = sessionId + 1,
    .generation = owner.generation,
    .leaseRunId = 9302,
    .leaseToken = QByteArrayLiteral("wrong-session-token"),
  };
  error.clear();
  const auto wrongSessionLease = dedup::DurableScanState::leaseFileCandidates(
    database, sessionId, 1, &error, 0, &wrongSessionOwner);
  QVERIFY(wrongSessionLease.isEmpty());
  QVERIFY2(error.contains(QStringLiteral("identity"), Qt::CaseInsensitive), qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1 AND state=1")
        .arg(sessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_prepared_stage_run_markers WHERE scan_run_id=%1")
        .arg(wrongSessionOwner.scanRunId)),
    qint64{0});

  // An invalid owner is rejected after candidate selection but before the
  // lease transaction commits, so the exact file row remains pending and no
  // marker is left behind for the rolled-back lease.
  const dedup::PreparedStageRunMarkerOwner invalidOwner{
    .scanRunId = 9201,
    .sessionId = sessionId,
    .generation = 1,
    .leaseRunId = 9202,
    .leaseToken = {},
  };
  error.clear();
  const auto rejectedLease = dedup::DurableScanState::leaseFileCandidates(
    database, sessionId, 1, &error, 0, &invalidOwner);
  QVERIFY(rejectedLease.isEmpty());
  QVERIFY2(!error.isEmpty(), qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1 AND state=1")
        .arg(sessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_prepared_stage_run_markers WHERE scan_run_id=%1")
        .arg(invalidOwner.scanRunId)),
    qint64{0});

  // Exercise the persisted decoder's size guard in an isolated fixture.  The
  // production table CHECK remains enabled; this test-only PRAGMA lets us
  // emulate a corrupt/legacy database row without weakening that schema.
  TemporaryDatabase oversizedFixture;
  QVERIFY2(oversizedFixture.isValid(), qPrintable(oversizedFixture.error()));
  QSqlDatabase& oversizedDatabase = oversizedFixture.database();
  QVERIFY(exec(oversizedDatabase, QStringLiteral("PRAGMA ignore_check_constraints=ON")));
  QSqlQuery oversizedInsert(oversizedDatabase);
  oversizedInsert.prepare(QStringLiteral(
    "INSERT INTO scan_prepared_stage_run_markers("
    "scan_run_id,session_id,generation,lease_run_id,lease_token,leased_file_ids,created_ms,updated_ms) "
    "VALUES(?,?,?,?,?,zeroblob(1376257),?,?)"));
  oversizedInsert.bindValue(0, 9401);
  oversizedInsert.bindValue(1, 1);
  oversizedInsert.bindValue(2, 1);
  oversizedInsert.bindValue(3, 9402);
  oversizedInsert.bindValue(4, QByteArrayLiteral("oversized-token"));
  oversizedInsert.bindValue(5, 100);
  oversizedInsert.bindValue(6, 100);
  QVERIFY2(oversizedInsert.exec(), qPrintable(oversizedInsert.lastError().text()));
  QVERIFY(exec(oversizedDatabase, QStringLiteral("PRAGMA ignore_check_constraints=OFF")));
  error.clear();
  const auto oversizedMarker = dedup::DurableScanState::loadPreparedStageRunMarker(
    oversizedDatabase, 9401, &error);
  QVERIFY(!oversizedMarker.has_value());
  QVERIFY2(error.contains(QStringLiteral("oversized"), Qt::CaseInsensitive), qPrintable(error));
}

void DurableScanStateTests::journalMaterializationAllowsProvisionalZeroFenceSnapshot()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_volumes SET state=1,cursor_usn=10,fence_usn=0 "
      "WHERE session_id=%1")
      .arg(sessionId)));
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_dirs SET state=3 WHERE session_id=%1")
      .arg(sessionId)));

  dedup::JournalMaterializationReservationFence reservationSnapshot;
  reservationSnapshot.state = 1;
  reservationSnapshot.cursorUsn = 10;
  reservationSnapshot.fenceUsn = 0;
  reservationSnapshot.requireTraversalDrained = true;
  QString error;
  bool deferred = false;
  const auto witness = dedup::DurableScanState::reserveJournalMaterializationWitness(
    database,
    sessionId,
    bytes(8, '\x22'),
    1,
    1,
    bytes(32, '\x11'),
    bytes(8, '\x33'),
    bytes(8, '\x44'),
    20,
    &error,
    &reservationSnapshot,
    &deferred);
  QVERIFY2(witness.has_value(), qPrintable(error));
  QVERIFY(!deferred);
  QCOMPARE(witness->materializedCursorUsn, qint64{10});
  QCOMPARE(witness->fixedFenceUsn, qint64{20});
}

void DurableScanStateTests::journalMaterializationRejectsUnownedPageAndRollsBack()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_volumes SET fence_usn=20 WHERE session_id=%1")
      .arg(sessionId)));

  QVector<dedup::DiscoveryChange> changes;
  for (qint64 usn = 10; usn < 12; ++usn)
  {
    dedup::DiscoveryChange change;
    change.volumeKey = bytes(8, '\x22');
    change.usn = usn;
    change.reasonMask = 1;
    change.fileId = bytes(16, static_cast<char>('K' + usn - 10));
    change.parentFileId = bytes(16, '\x55');
    change.changeKind = 1;
    changes.push_back(std::move(change));
  }
  QString error;
  QVERIFY2(
    dedup::DurableScanState::enqueueJournalChanges(database, sessionId, changes, &error),
    qPrintable(error));

  QSqlQuery queue(database);
  QVERIFY(queue.exec(QStringLiteral(
    "SELECT id,usn FROM scan_change_queue WHERE session_id=%1 ORDER BY usn")
                              .arg(sessionId)));
  QVector<qint64> queueIds;
  QVector<qint64> queueUsns;
  while (queue.next())
  {
    queueIds.push_back(queue.value(0).toLongLong());
    queueUsns.push_back(queue.value(1).toLongLong());
  }
  QCOMPARE(queueIds.size(), 2);

  const auto witness = dedup::DurableScanState::reserveJournalMaterializationWitness(
    database,
    sessionId,
    bytes(8, '\x22'),
    1,
    1,
    bytes(32, '\x11'),
    bytes(8, '\x33'),
    bytes(8, '\x44'),
    20,
    &error);
  QVERIFY2(witness.has_value(), qPrintable(error));

  dedup::JournalMaterializationDispositionRecord onlyFirst;
  onlyFirst.queueId = queueIds.constFirst();
  onlyFirst.usn = queueUsns.constFirst();
  onlyFirst.operation = dedup::JournalMaterializationOperation::Irrelevant;
  onlyFirst.disposition = dedup::JournalMaterializationDisposition::Ignored;
  error.clear();
  QVERIFY(!dedup::DurableScanState::recordJournalMaterializationPage(
             database, *witness, 10, 12, queueIds, {onlyFirst}, &error)
             .has_value());
  QVERIFY(error.contains(QStringLiteral("every queue"), Qt::CaseInsensitive));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT materialized_cursor_usn FROM "
        "scan_discovery_journal_materialization_witness WHERE session_id=%1")
        .arg(sessionId)),
    qint64{10});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_journal_materialization_dispositions "
        "WHERE session_id=%1")
        .arg(sessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_change_queue WHERE session_id=%1 AND state=0")
        .arg(sessionId)),
    qint64{2});

  auto wrongUsn = onlyFirst;
  wrongUsn.usn = queueUsns.at(1);
  auto secondIgnored = onlyFirst;
  secondIgnored.queueId = queueIds.at(1);
  secondIgnored.usn = queueUsns.at(1);
  error.clear();
  QVERIFY(!dedup::DurableScanState::recordJournalMaterializationPage(
             database,
             *witness,
             10,
             12,
             queueIds,
             {wrongUsn, secondIgnored},
             &error)
             .has_value());
  QVERIFY(error.contains(QStringLiteral("does not match"), Qt::CaseInsensitive));

  auto staleWitness = *witness;
  staleWitness.authorizationEpoch = 99;
  error.clear();
  QVERIFY(!dedup::DurableScanState::recordJournalMaterializationPage(
             database, staleWitness, 10, 12, queueIds, {onlyFirst, secondIgnored}, &error)
             .has_value());
  QVERIFY(error.contains(QStringLiteral("stale"), Qt::CaseInsensitive));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT materialized_cursor_usn FROM "
        "scan_discovery_journal_materialization_witness WHERE session_id=%1")
        .arg(sessionId)),
    qint64{10});

  dedup::JournalMaterializationDispositionRecord second = onlyFirst;
  second.queueId = queueIds.at(1);
  second.usn = queueUsns.at(1);
  const auto committed = dedup::DurableScanState::recordJournalMaterializationPage(
    database, *witness, 10, 12, queueIds, {onlyFirst, second}, &error);
  QVERIFY2(committed.has_value(), qPrintable(error));
  QCOMPARE(committed->witness.materializedCursorUsn, qint64{12});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_journal_materialization_dispositions "
        "WHERE session_id=%1")
        .arg(sessionId)),
    qint64{2});
}

void DurableScanStateTests::journalMaterializationWitnessRetiresAcrossRestarts()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const QByteArray digest = bytes(32, '\x11');
  const qint64 sessionId = seedSession(database, digest);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  const QByteArray secondVolume = bytes(8, '\x62');
  const QByteArray secondSerial = bytes(8, '\x63');
  const QByteArray secondJournal = bytes(8, '\x64');
  QVERIFY(seedSuccessorVolumeAndDirectory(
            database,
            sessionId,
            1,
            secondVolume,
            secondSerial,
            secondJournal,
            bytes(16, '\x65'))
          > 0);
  QSqlQuery secondScope(database);
  secondScope.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_scopes("
    "session_id,scope_kind,ordinal,locator,path_key,root_volume_serial,root_file_id,"
    "volume_key,enabled) VALUES(?,0,1,?,?,?,?,?,1)"));
  secondScope.addBindValue(sessionId);
  secondScope.addBindValue(QStringLiteral("C:/scope-b"));
  secondScope.addBindValue(bytes(8, '\x72'));
  secondScope.addBindValue(secondSerial);
  secondScope.addBindValue(bytes(16, '\x65'));
  secondScope.addBindValue(secondVolume);
  QVERIFY2(secondScope.exec(), qPrintable(secondScope.lastError().text()));

  const QByteArray firstVolume = bytes(8, '\x22');
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_volumes SET fence_usn=20 WHERE session_id=%1")
      .arg(sessionId)));
  QString error;
  const auto firstWitness = dedup::DurableScanState::reserveJournalMaterializationWitness(
    database,
    sessionId,
    firstVolume,
    1,
    1,
    digest,
    bytes(8, '\x33'),
    bytes(8, '\x44'),
    20,
    &error);
  QVERIFY2(firstWitness.has_value(), qPrintable(error));
  const auto secondWitness = dedup::DurableScanState::reserveJournalMaterializationWitness(
    database,
    sessionId,
    secondVolume,
    1,
    1,
    digest,
    secondSerial,
    secondJournal,
    20,
    &error);
  QVERIFY2(secondWitness.has_value(), qPrintable(error));

  QVERIFY2(
    dedup::DurableScanState::restartSubtree(
      database,
      sessionId,
      0,
      2,
      QStringLiteral("child"),
      QByteArrayLiteral("child-key"),
      bytes(16, '\x88'),
      firstVolume,
      &error),
    qPrintable(error));
  QVERIFY(!dedup::DurableScanState::loadJournalMaterializationWitness(
             database, sessionId, firstVolume, &error)
             .has_value());
  error.clear();
  const auto rebound = dedup::DurableScanState::loadJournalMaterializationWitness(
    database, sessionId, secondVolume, &error);
  QVERIFY2(rebound.has_value(), qPrintable(error));
  QCOMPARE(rebound->generation, 2);
  QCOMPARE(rebound->fixedFenceUsn, qint64{20});

  const auto replacement = dedup::DurableScanState::reserveJournalMaterializationWitness(
    database,
    sessionId,
    firstVolume,
    2,
    1,
    digest,
    bytes(8, '\x33'),
    bytes(8, '\x44'),
    10,
    &error);
  QVERIFY2(replacement.has_value(), qPrintable(error));
  QVERIFY2(
    dedup::DurableScanState::restartScope(
      database,
      sessionId,
      0,
      2,
      bytes(16, '\x99'),
      firstVolume,
      &error),
    qPrintable(error));
  error.clear();
  QVERIFY(!dedup::DurableScanState::loadJournalMaterializationWitness(
             database, sessionId, firstVolume, &error)
             .has_value());
  error.clear();
  const auto stillRebound = dedup::DurableScanState::loadJournalMaterializationWitness(
    database, sessionId, secondVolume, &error);
  QVERIFY2(stillRebound.has_value(), qPrintable(error));
  QCOMPARE(stillRebound->generation, 2);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT generation FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{2});
}

void DurableScanStateTests::journalMaterializationRejectsMalformedPersistedWitness()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  QString error;
  const auto witness = dedup::DurableScanState::reserveJournalMaterializationWitness(
    database,
    sessionId,
    bytes(8, '\x22'),
    1,
    1,
    bytes(32, '\x11'),
    bytes(8, '\x33'),
    bytes(8, '\x44'),
    20,
    &error);
  QVERIFY2(witness.has_value(), qPrintable(error));
  QVERIFY(exec(database, QStringLiteral("PRAGMA ignore_check_constraints=ON")));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_journal_materialization_witness "
      "SET volume_serial=X'33' WHERE session_id=%1")
      .arg(sessionId)));
  QVERIFY(exec(database, QStringLiteral("PRAGMA ignore_check_constraints=OFF")));
  error.clear();
  QVERIFY(!dedup::DurableScanState::loadJournalMaterializationWitness(
             database, sessionId, bytes(8, '\x22'), &error)
             .has_value());
  QVERIFY(error.contains(QStringLiteral("malformed"), Qt::CaseInsensitive));
}

void DurableScanStateTests::journalMaterializationPruningIsBoundedAndPendingSafe()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_volumes SET fence_usn=20 WHERE session_id=%1")
      .arg(sessionId)));
  QVector<dedup::DiscoveryChange> changes;
  for (qint64 usn = 10; usn < 13; ++usn)
  {
    dedup::DiscoveryChange change;
    change.volumeKey = bytes(8, '\x22');
    change.usn = usn;
    change.reasonMask = 1;
    change.fileId = bytes(16, static_cast<char>('P' + usn - 10));
    change.parentFileId = bytes(16, '\x55');
    change.changeKind = 1;
    changes.push_back(change);
  }
  QString error;
  QVERIFY2(
    dedup::DurableScanState::enqueueJournalChanges(database, sessionId, changes, &error),
    qPrintable(error));
  const auto witness = dedup::DurableScanState::reserveJournalMaterializationWitness(
    database,
    sessionId,
    bytes(8, '\x22'),
    1,
    1,
    bytes(32, '\x11'),
    bytes(8, '\x33'),
    bytes(8, '\x44'),
    20,
    &error);
  QVERIFY2(witness.has_value(), qPrintable(error));
  QSqlQuery queue(database);
  QVERIFY(queue.exec(QStringLiteral(
    "SELECT id,usn FROM scan_change_queue WHERE session_id=%1 ORDER BY usn")
                              .arg(sessionId)));
  QVector<qint64> queueIds;
  QVector<qint64> queueUsns;
  while (queue.next())
  {
    queueIds.push_back(queue.value(0).toLongLong());
    queueUsns.push_back(queue.value(1).toLongLong());
  }
  QCOMPARE(queueIds.size(), 3);
  QVector<dedup::JournalMaterializationDispositionRecord> dispositions;
  for (int index = 0; index < queueIds.size(); ++index)
  {
    dedup::JournalMaterializationDispositionRecord record;
    record.queueId = queueIds.at(index);
    record.usn = queueUsns.at(index);
    record.operation = dedup::JournalMaterializationOperation::Irrelevant;
    record.disposition = dedup::JournalMaterializationDisposition::Ignored;
    dispositions.push_back(record);
  }
  const auto page = dedup::DurableScanState::recordJournalMaterializationPage(
    database, *witness, 10, 13, queueIds, dispositions, &error);
  QVERIFY2(page.has_value(), qPrintable(error));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_change_queue SET state=1 WHERE session_id=%1 AND usn<12")
      .arg(sessionId)));
  const auto firstPrune = dedup::DurableScanState::pruneJournalMaterializationDispositions(
    database, sessionId, bytes(8, '\x22'), 13, 1, &error);
  QVERIFY2(firstPrune.has_value(), qPrintable(error));
  QCOMPARE(firstPrune->rowsPruned, qint64{1});
  QVERIFY(firstPrune->moreRemaining);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_journal_materialization_dispositions "
        "WHERE session_id=%1")
        .arg(sessionId)),
    qint64{2});
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_change_queue SET state=1 WHERE session_id=%1 AND usn=12")
      .arg(sessionId)));
  const auto secondPrune = dedup::DurableScanState::pruneJournalMaterializationDispositions(
    database, sessionId, bytes(8, '\x22'), 13, 1, &error);
  QVERIFY2(secondPrune.has_value(), qPrintable(error));
  QCOMPARE(secondPrune->rowsPruned, qint64{1});
  QVERIFY(secondPrune->moreRemaining);
  const auto finalPrune = dedup::DurableScanState::pruneJournalMaterializationDispositions(
    database, sessionId, bytes(8, '\x22'), 13, 4'096, &error);
  QVERIFY2(finalPrune.has_value(), qPrintable(error));
  QCOMPARE(finalPrune->rowsPruned, qint64{1});
  QVERIFY(!finalPrune->moreRemaining);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_journal_materialization_dispositions "
        "WHERE session_id=%1")
        .arg(sessionId)),
    qint64{0});
}

void DurableScanStateTests::journalCandidateLaneAdmitsIdempotentlyAndFindsPersistedEvent()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  const auto identity = journalCandidateIdentityForTest();
  const auto original = journalCandidateForTest();
  QString error;
  dedup::JournalCandidateAdmissionResult firstReceipt;
  QVERIFY2(
    dedup::DurableScanState::admitJournalCandidates(
      database,
      sessionId,
      identity,
      41,
      QStringLiteral("journal-attempt-41"),
      {original},
      &firstReceipt,
      &error),
    qPrintable(error));
  QCOMPARE(firstReceipt.insertedCount, qint64{1});
  QCOMPARE(firstReceipt.admittedIds.size(), 1);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership WHERE session_id=%1")
        .arg(sessionId)),
    qint64{1});

  const auto persisted = dedup::DurableScanState::findJournalCandidateByEvent(
    database,
    sessionId,
    identity,
    original.volumeKey,
    original.sourceUsn,
    original.operation,
    original.pathKey,
    &error);
  QVERIFY2(persisted.has_value(), qPrintable(error));
  QCOMPARE(persisted->id, firstReceipt.admittedIds.constFirst());
  QCOMPARE(persisted->fileAccessedMs, original.fileAccessedMs);
  QCOMPARE(persisted->admissionScanRunId, qint64{41});
  QCOMPARE(persisted->operationId, QStringLiteral("journal-attempt-41"));

  dedup::JournalCandidateAdmissionResult replayReceipt;
  error.clear();
  QVERIFY2(
    dedup::DurableScanState::admitJournalCandidates(
      database,
      sessionId,
      identity,
      99,
      QStringLiteral("journal-retry-99"),
      {original},
      &replayReceipt,
      &error),
    qPrintable(error));
  QCOMPARE(
    replayReceipt.outcome,
    dedup::JournalCandidateAdmissionOutcome::IdempotentReplay);
  QVERIFY(replayReceipt.idempotentReplay);
  QCOMPARE(replayReceipt.insertedCount, qint64{0});
  QCOMPARE(replayReceipt.admittedIds, firstReceipt.admittedIds);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership WHERE session_id=%1")
        .arg(sessionId)),
    qint64{1});

  // A later path inspection must not overwrite the immutable journal event
  // descriptor.  The read API still returns the original access timestamp.
  auto changedInspection = original;
  changedInspection.fileAccessedMs += 9000;
  const auto historical = dedup::DurableScanState::findJournalCandidateByEvent(
    database,
    sessionId,
    identity,
    changedInspection.volumeKey,
    changedInspection.sourceUsn,
    changedInspection.operation,
    changedInspection.pathKey,
    &error);
  QVERIFY2(historical.has_value(), qPrintable(error));
  QCOMPARE(historical->fileAccessedMs, original.fileAccessedMs);
  error.clear();
  dedup::JournalCandidateAdmissionResult conflictReceipt;
  QVERIFY(!dedup::DurableScanState::admitJournalCandidates(
    database,
    sessionId,
    identity,
    100,
    QStringLiteral("journal-conflict"),
    {changedInspection},
    &conflictReceipt,
    &error));
  QVERIFY(error.contains(QStringLiteral("immutable"), Qt::CaseInsensitive));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT file_accessed_ms FROM scan_discovery_journal_candidates WHERE id=%1")
        .arg(firstReceipt.admittedIds.constFirst())),
    original.fileAccessedMs);
}

void DurableScanStateTests::journalCandidateLaneLeasesReturnsAndFinishesExactOwner()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const auto identity = journalCandidateIdentityForTest();
  QVector<dedup::JournalCandidateRecord> source;
  for (int index = 0; index < 3; ++index)
  {
    source.push_back(journalCandidateForTest(index));
  }
  QString error;
  dedup::JournalCandidateAdmissionResult admission;
  QVERIFY2(
    dedup::DurableScanState::admitJournalCandidates(
      database,
      sessionId,
      identity,
      7,
      QStringLiteral("journal-source"),
      source,
      &admission,
      &error),
    qPrintable(error));
  QCOMPARE(admission.admittedIds.size(), 3);

  const QByteArray firstToken = QByteArrayLiteral("journal-lease-a");
  const auto exact = dedup::DurableScanState::leaseJournalCandidates(
    database,
    sessionId,
    identity,
    501,
    firstToken,
    4'096,
    {admission.admittedIds.at(1)},
    &error);
  QVERIFY2(exact.has_value(), qPrintable(error));
  QCOMPARE(exact->candidates.size(), 1);
  QCOMPARE(exact->candidates.constFirst().id, admission.admittedIds.at(1));
  QVERIFY(exact->morePending);
  const auto firstMarker = dedup::DurableScanState::loadJournalStageRunMarker(
    database, 501, &error);
  QVERIFY2(firstMarker.has_value(), qPrintable(error));
  QCOMPARE(firstMarker->sessionId, sessionId);
  QCOMPARE(firstMarker->generation, 1);
  QCOMPARE(firstMarker->leaseRunId, qint64{501});
  QCOMPARE(firstMarker->leaseToken, firstToken);

  error.clear();
  QVERIFY(!dedup::DurableScanState::clearJournalStageRunMarker(
    database,
    501,
    sessionId,
    1,
    501,
    QByteArrayLiteral("wrong-token"),
    &error));
  QVERIFY(error.contains(QStringLiteral("owner"), Qt::CaseInsensitive));
  QVERIFY(dedup::DurableScanState::loadJournalStageRunMarker(database, 501, &error).has_value());

  dedup::JournalCandidateFinishResult wrongFinish;
  error.clear();
  QVERIFY(!dedup::DurableScanState::finishJournalCandidates(
    database,
    sessionId,
    identity,
    501,
    QByteArrayLiteral("wrong-token"),
    {admission.admittedIds.at(1)},
    {},
    {},
    &wrongFinish,
    &error));
  QVERIFY(error.contains(QStringLiteral("owner"), Qt::CaseInsensitive));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT state FROM scan_discovery_journal_candidates WHERE id=%1")
        .arg(admission.admittedIds.at(1))),
    static_cast<qint64>(dedup::JournalCandidateState::Leased));

  const auto returned = dedup::DurableScanState::returnJournalCandidates(
    database,
    sessionId,
    1,
    501,
    firstToken,
    {admission.admittedIds.at(1)},
    &error);
  QVERIFY2(returned.has_value(), qPrintable(error));
  QCOMPARE(returned->returnedCount, qint64{1});
  // Returning the lease does not implicitly erase the stage marker; the
  // caller clears it only after discarding the associated stage rows.
  QVERIFY2(
    dedup::DurableScanState::clearJournalStageRunMarker(
      database, 501, sessionId, 1, 501, firstToken, &error),
    qPrintable(error));
  QVERIFY(!dedup::DurableScanState::loadJournalStageRunMarker(database, 501, &error).has_value());

  const QByteArray secondToken = QByteArrayLiteral("journal-lease-b");
  const auto fifo = dedup::DurableScanState::leaseJournalCandidates(
    database,
    sessionId,
    identity,
    502,
    secondToken,
    4'096,
    {},
    &error);
  QVERIFY2(fifo.has_value(), qPrintable(error));
  QCOMPARE(fifo->candidates.size(), 3);
  QCOMPARE(fifo->candidates.at(0).sourceUsn, qint64{100});
  QCOMPARE(fifo->candidates.at(1).sourceUsn, qint64{101});
  QCOMPARE(fifo->candidates.at(2).sourceUsn, qint64{102});
  QVERIFY(!fifo->morePending);
  const auto secondMarker = dedup::DurableScanState::loadJournalStageRunMarker(
    database, 502, &error);
  QVERIFY2(secondMarker.has_value(), qPrintable(error));
  QCOMPARE(secondMarker->leaseToken, secondToken);

  QVERIFY(exec(
    database,
    QStringLiteral(
      "INSERT INTO scan_runs(id,started_ms,media_mode,is_partial) VALUES(502,1,0,0)")));
  qint64 stageDirId = 0;
  QString stageLeafName;
  QVERIFY2(
    dedup::ensureFileDirectoryForPath(
      database, u"C:/journal-stage.jpg", &stageDirId, &stageLeafName, &error),
    qPrintable(error));
  QSqlQuery stageInsert(database);
  QVERIFY(stageInsert.prepare(QStringLiteral(
    "INSERT INTO scan_stage_files(dir_id,leaf_name,hash,size_bytes,media_type,last_seen_run) "
    "VALUES(?,?,X'',0,0,502)")));
  stageInsert.addBindValue(stageDirId);
  stageInsert.addBindValue(stageLeafName);
  QVERIFY2(stageInsert.exec(), qPrintable(stageInsert.lastError().text()));

  dedup::JournalCandidateFinishResult finish;
  QVERIFY(database.transaction());
  QVERIFY2(
    dedup::DurableScanState::finishJournalCandidates(
      database,
      sessionId,
      identity,
      502,
      secondToken,
      {fifo->candidates.at(0).id, fifo->candidates.at(1).id},
      {fifo->candidates.at(2).id},
      QStringLiteral("The current path no longer exists."),
      &finish,
      &error,
      false),
    qPrintable(error));
  QVERIFY(
    dedup::DurableScanState::loadJournalStageRunMarker(database, 502, &error).has_value());
  QVERIFY(exec(
    database,
    QStringLiteral("DELETE FROM scan_stage_files WHERE last_seen_run=502")));
  QVERIFY2(
    dedup::DurableScanState::clearJournalStageRunMarker(
      database, 502, sessionId, 1, 502, secondToken, &error, false),
    qPrintable(error));
  QVERIFY2(database.commit(), qPrintable(database.lastError().text()));
  QCOMPARE(finish.acceptedCount, qint64{2});
  QCOMPARE(finish.rejectedCount, qint64{1});
  QCOMPARE(finish.membershipCheck.newlyChecked, qint64{3});
  QCOMPARE(finish.membershipCheck.uniqueCheckedCount, qint64{3});
  // This fixture models a legacy session: the membership rows are current,
  // but the aggregate unique-total proof is intentionally still unknown.
  QVERIFY(!finish.membershipCheck.uniqueCheckedCountValid);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_journal_candidates "
        "WHERE session_id=%1 AND state IN (0,1)")
        .arg(sessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_journal_candidates "
        "WHERE session_id=%1 AND state=2")
        .arg(sessionId)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_journal_candidates "
        "WHERE session_id=%1 AND state=3")
        .arg(sessionId)),
    qint64{1});
  QVERIFY(!dedup::DurableScanState::loadJournalStageRunMarker(database, 502, &error).has_value());
}

void DurableScanStateTests::leaseHydratesCheckedGenerationHintsForCompactAndJournalCandidates()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  const qint64 directoryId =
    scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs WHERE session_id=%1")
                         .arg(sessionId));
  QVERIFY(directoryId > 0);
  QString error;
  const auto directory = dedup::DurableScanState::leaseNextDirectory(
    database, sessionId, QByteArrayLiteral("compact-hint-directory-lease"), &error);
  QVERIFY2(directory.has_value(), qPrintable(error));
  QCOMPARE(directory->id, directoryId);

  const QString firstPath = QStringLiteral("C:/scope/hint-a.jpg");
  const QString secondPath = QStringLiteral("C:/scope/hint-b.jpg");
  const auto firstPathKey = dedup::binaryPathKeyForDatabase(QStringView(firstPath));
  const auto secondPathKey = dedup::binaryPathKeyForDatabase(QStringView(secondPath));
  QVERIFY(firstPathKey.has_value());
  QVERIFY(secondPathKey.has_value());

  dedup::DiscoveryFileCandidate first;
  first.relativePath = QStringLiteral("hint-a.jpg");
  first.pathKey = *firstPathKey;
  first.volumeSerial = bytes(8, '\x33');
  first.fileId = bytes(16, '\x71');
  first.parentVolumeSerial = bytes(8, '\x33');
  first.parentFileId = bytes(16, '\x55');
  first.mediaType = dedup::MediaType::Photo;
  first.sizeBytes = 11;

  dedup::DiscoveryFileCandidate second = first;
  second.relativePath = QStringLiteral("hint-b.jpg");
  second.pathKey = *secondPathKey;
  second.fileId = bytes(16, '\x72');
  second.sizeBytes = 22;
  QVERIFY2(
    dedup::DurableScanState::appendDirectoryEnumerationChunk(
      database, *directory, {}, {first, second}, &error),
    qPrintable(error));

  // Both rows are compact (the full path columns are NULL), and the
  // membership ledger was written by the same discovery envelope.  Make one
  // marker non-zero and remove the other row to cover both valid-zero/known
  // and missing-membership lease hints without weakening writer authority.
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_file_spool "
        "WHERE session_id=%1 AND entry_kind=0 AND entry_key IS NOT NULL "
        "AND leaf_name IS NOT NULL AND relative_path IS NULL")
        .arg(sessionId)),
    qint64{2});
  QCOMPARE(
    setMembershipCheckedGeneration(database, sessionId, 1, *firstPathKey, 7), qint64{1});
  QCOMPARE(
    deleteMembershipForKey(database, sessionId, *secondPathKey, 1), qint64{1});

  error.clear();
  const QVector<dedup::DiscoveryFileCandidate> leasedFiles =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 2, &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(leasedFiles.size(), 2);
  const dedup::DiscoveryFileCandidate* firstLeased = nullptr;
  const dedup::DiscoveryFileCandidate* secondLeased = nullptr;
  for (const dedup::DiscoveryFileCandidate& candidate : leasedFiles)
  {
    if (candidate.relativePath == QStringLiteral("hint-a.jpg"))
    {
      firstLeased = &candidate;
    }
    else if (candidate.relativePath == QStringLiteral("hint-b.jpg"))
    {
      secondLeased = &candidate;
    }
  }
  QVERIFY(firstLeased != nullptr);
  QVERIFY(secondLeased != nullptr);
  QCOMPARE(firstLeased->pathKey, *firstPathKey);
  QVERIFY(firstLeased->membershipPresentAtLease);
  QVERIFY(firstLeased->checkedGenerationAtLeaseKnown);
  QCOMPARE(firstLeased->checkedGenerationAtLease, 7);
  QVERIFY(!secondLeased->membershipPresentAtLease);
  QVERIFY(!secondLeased->checkedGenerationAtLeaseKnown);
  QCOMPARE(secondLeased->checkedGenerationAtLease, 0);

  // The hint read is a bounded seek over the WITHOUT ROWID primary key.  Keep
  // this plan assertion next to the lease assertions so a future rewrite does
  // not accidentally turn it into a session-wide membership scan.
  QSqlQuery hintPlan(database);
  QVERIFY(hintPlan.prepare(QStringLiteral(
    "EXPLAIN QUERY PLAN SELECT requested.path_key,membership.checked_generation "
    "FROM temp.dedup_lease_membership_keys AS requested "
    "CROSS JOIN scan_discovery_candidate_membership AS membership "
    "WHERE membership.session_id=? AND membership.prefix_id=requested.prefix_id "
    "AND membership.leaf_hash=requested.leaf_hash "
    "AND membership.plan_generation=(SELECT generation "
    "FROM scan_discovery_sessions WHERE id=?)")));
  hintPlan.addBindValue(sessionId);
  hintPlan.addBindValue(sessionId);
  QVERIFY2(hintPlan.exec(), qPrintable(hintPlan.lastError().text()));
  QStringList hintPlanDetails;
  while (hintPlan.next())
  {
    hintPlanDetails.push_back(hintPlan.value(3).toString());
  }
  const QString hintPlanText = hintPlanDetails.join(QStringLiteral(" | "));
  QVERIFY2(
    hintPlanText.contains(QStringLiteral("PRIMARY KEY"), Qt::CaseInsensitive),
    qPrintable(hintPlanText));
  QVERIFY2(
    !hintPlanText.contains(QStringLiteral("SCAN scan_discovery_candidate_membership"),
                           Qt::CaseInsensitive),
    qPrintable(hintPlanText));

  // Journal leases carry the plan generation explicitly.  The same bounded
  // probe must hydrate the hint before the row is handed to the worker.
  auto journal = journalCandidateForTest(31);
  journal.path = QStringLiteral("C:/scope/journal-hint.jpg");
  journal.relativePath = QStringLiteral("journal-hint.jpg");
  journal.pathKey = *dedup::binaryPathKeyForDatabase(QStringView(journal.path));
  const auto identity = journalCandidateIdentityForTest();
  dedup::JournalCandidateAdmissionResult admission;
  error.clear();
  QVERIFY2(
    dedup::DurableScanState::admitJournalCandidates(
      database,
      sessionId,
      identity,
      731,
      QStringLiteral("lease-hint-journal"),
      {journal},
      &admission,
      &error),
    qPrintable(error));
  QCOMPARE(admission.admittedIds.size(), 1);
  QCOMPARE(
    setMembershipCheckedGeneration(
      database, sessionId, identity.generation, journal.pathKey, 9),
    qint64{1});

  const auto leasedJournal = dedup::DurableScanState::leaseJournalCandidates(
    database,
    sessionId,
    identity,
    732,
    QByteArrayLiteral("lease-hint-journal-token"),
    4'096,
    admission.admittedIds,
    &error);
  QVERIFY2(leasedJournal.has_value(), qPrintable(error));
  QCOMPARE(leasedJournal->candidates.size(), 1);
  const dedup::JournalCandidateRecord& journalLease = leasedJournal->candidates.constFirst();
  QCOMPARE(journalLease.pathKey, journal.pathKey);
  QVERIFY(journalLease.membershipPresentAtLease);
  QVERIFY(journalLease.checkedGenerationAtLeaseKnown);
  QCOMPARE(journalLease.checkedGenerationAtLease, 9);
}

void DurableScanStateTests::journalCandidateLaneRejectsActiveNormalOwnerOnPendingReplay()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const auto identity = journalCandidateIdentityForTest();
  QString error;

  QSqlQuery directory(database);
  QVERIFY(directory.exec(QStringLiteral(
    "SELECT id FROM scan_discovery_dirs WHERE session_id=%1").arg(sessionId)));
  QVERIFY(directory.next());
  const qint64 directoryId = directory.value(0).toLongLong();
  QSqlQuery normalOwner(database);
  QVERIFY(normalOwner.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files(session_id,directory_id,relative_path,path_key,"
    "volume_serial,file_id,media_type,state,created_ms,updated_ms) "
    "VALUES(?,?,?,?,?,?,0,2,100,100)")));
  normalOwner.addBindValue(sessionId);
  normalOwner.addBindValue(directoryId);
  normalOwner.addBindValue(QStringLiteral("normal-owner.jpg"));
  normalOwner.addBindValue(QByteArrayLiteral("normal-owner-key"));
  normalOwner.addBindValue(bytes(8, '\x33'));
  normalOwner.addBindValue(bytes(16, '\x73'));
  QVERIFY2(normalOwner.exec(), qPrintable(normalOwner.lastError().text()));
  const qint64 normalOwnerId = normalOwner.lastInsertId().toLongLong();
  QVERIFY(normalOwnerId > 0);
  const auto setNormalOwnerState = [&](const int state) {
    QSqlQuery update(database);
    if (!update.prepare(QStringLiteral(
          "UPDATE scan_discovery_files SET state=? WHERE id=?")))
    {
      error = update.lastError().text();
      return false;
    }
    update.addBindValue(state);
    update.addBindValue(normalOwnerId);
    if (!update.exec() || update.numRowsAffected() != 1)
    {
      error = update.lastError().text().isEmpty()
        ? QStringLiteral("The normal-owner state update did not affect one row.")
        : update.lastError().text();
      return false;
    }
    return true;
  };

  auto candidate = journalCandidateForTest(17);
  candidate.pathKey = QByteArrayLiteral("normal-owner-key");
  candidate.relativePath = QStringLiteral("normal-owner.jpg");
  dedup::JournalCandidateAdmissionResult firstAdmission;
  QVERIFY2(
    dedup::DurableScanState::admitJournalCandidates(
      database,
      sessionId,
      identity,
      17,
      QStringLiteral("journal-active-owner-replay"),
      {candidate},
      &firstAdmission,
      &error),
    qPrintable(error));
  QCOMPARE(firstAdmission.admittedIds.size(), 1);
  const qint64 candidateId = firstAdmission.admittedIds.constFirst();

  error.clear();
  QVERIFY2(setNormalOwnerState(0), qPrintable(error));
  error.clear();
  dedup::JournalCandidateAdmissionResult pendingReplay;
  QVERIFY(!dedup::DurableScanState::admitJournalCandidates(
    database,
    sessionId,
    identity,
    18,
    QStringLiteral("journal-active-owner-replay-retry"),
    {candidate},
    &pendingReplay,
    &error));
  QVERIFY(error.contains(QStringLiteral("normal discovery"), Qt::CaseInsensitive));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_journal_candidates WHERE session_id=%1")
        .arg(sessionId)),
    qint64{1});

  // Once the journal event is terminal, replay is only a historical receipt;
  // it does not need to reacquire the path owner even if normal discovery has
  // since re-admitted the same canonical path.
  error.clear();
  QVERIFY2(setNormalOwnerState(2), qPrintable(error));
  const auto lease = dedup::DurableScanState::leaseJournalCandidates(
    database,
    sessionId,
    identity,
    170,
    QByteArrayLiteral("journal-active-owner-terminal"),
    4'096,
    {candidateId},
    &error);
  QVERIFY2(lease.has_value(), qPrintable(error));
  QVERIFY2(
    dedup::DurableScanState::finishJournalCandidates(
      database,
      sessionId,
      identity,
      170,
      QByteArrayLiteral("journal-active-owner-terminal"),
      {candidateId},
      {},
      {},
      nullptr,
      &error),
    qPrintable(error));
  QVERIFY2(
    dedup::DurableScanState::clearJournalStageRunMarker(
      database,
      170,
      sessionId,
      identity.generation,
      170,
      QByteArrayLiteral("journal-active-owner-terminal"),
      &error),
    qPrintable(error));
  error.clear();
  QVERIFY2(setNormalOwnerState(0), qPrintable(error));

  error.clear();
  dedup::JournalCandidateAdmissionResult terminalReplay;
  QVERIFY2(
    dedup::DurableScanState::admitJournalCandidates(
      database,
      sessionId,
      identity,
      19,
      QStringLiteral("journal-active-owner-terminal-replay"),
      {candidate},
      &terminalReplay,
      &error),
    qPrintable(error));
  QVERIFY(terminalReplay.idempotentReplay);
  QCOMPARE(terminalReplay.admittedIds.size(), 1);
  QCOMPARE(terminalReplay.admittedIds.constFirst(), candidateId);
}

void DurableScanStateTests::journalCandidateLaneRecoversLeasesAndRejectsConflicts()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const auto identity = journalCandidateIdentityForTest();
  const auto original = journalCandidateForTest();
  QString error;

  QSqlQuery directory(database);
  QVERIFY(directory.exec(QStringLiteral(
    "SELECT id FROM scan_discovery_dirs WHERE session_id=%1")
                              .arg(sessionId)));
  QVERIFY(directory.next());
  const qint64 directoryId = directory.value(0).toLongLong();
  QSqlQuery normalOwner(database);
  normalOwner.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files(session_id,directory_id,relative_path,path_key,"
    "volume_serial,file_id,media_type,state,created_ms,updated_ms) VALUES(?,?,?,?,?,?,0,0,100,100)"));
  normalOwner.addBindValue(sessionId);
  normalOwner.addBindValue(directoryId);
  normalOwner.addBindValue(QStringLiteral("normal-owner.jpg"));
  normalOwner.addBindValue(QByteArrayLiteral("normal-owner-key"));
  normalOwner.addBindValue(bytes(8, '\x33'));
  normalOwner.addBindValue(bytes(16, '\x73'));
  QVERIFY2(normalOwner.exec(), qPrintable(normalOwner.lastError().text()));
  auto normalConflict = journalCandidateForTest(9);
  normalConflict.pathKey = QByteArrayLiteral("normal-owner-key");
  error.clear();
  dedup::JournalCandidateAdmissionResult normalConflictReceipt;
  QVERIFY(!dedup::DurableScanState::admitJournalCandidates(
    database,
    sessionId,
    identity,
    10,
    QStringLiteral("journal-normal-conflict"),
    {normalConflict},
    &normalConflictReceipt,
    &error));
  QVERIFY(error.contains(QStringLiteral("normal discovery"), Qt::CaseInsensitive));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_journal_candidates WHERE session_id=%1")
        .arg(sessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership WHERE session_id=%1")
        .arg(sessionId)),
    qint64{0});

  // A durable overflow/spool row is still live validation ownership and must
  // reject a journal event for the same path, even though it has no active
  // row in scan_discovery_files.
  QVERIFY(insertSuccessorSpoolRow(
    database,
    sessionId,
    directoryId,
    QStringLiteral("spool-owner.jpg"),
    QByteArrayLiteral("spool-owner-key")));
  auto spoolConflict = journalCandidateForTest(8);
  spoolConflict.pathKey = QByteArrayLiteral("spool-owner-key");
  error.clear();
  dedup::JournalCandidateAdmissionResult spoolConflictReceipt;
  QVERIFY(!dedup::DurableScanState::admitJournalCandidates(
    database,
    sessionId,
    identity,
    12,
    QStringLiteral("journal-spool-conflict"),
    {spoolConflict},
    &spoolConflictReceipt,
    &error));
  QVERIFY(error.contains(QStringLiteral("normal discovery"), Qt::CaseInsensitive));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_journal_candidates WHERE session_id=%1")
        .arg(sessionId)),
    qint64{0});
  QSqlQuery removeSpoolOwner(database);
  QVERIFY(removeSpoolOwner.prepare(QStringLiteral(
    "DELETE FROM scan_discovery_file_spool WHERE session_id=? AND entry_kind=1 AND entry_key=?")));
  removeSpoolOwner.addBindValue(sessionId);
  removeSpoolOwner.addBindValue(QByteArrayLiteral("spool-owner-key"));
  QVERIFY2(removeSpoolOwner.exec(), qPrintable(removeSpoolOwner.lastError().text()));
  QCOMPARE(static_cast<qint64>(removeSpoolOwner.numRowsAffected()), qint64{1});

  // Terminal normal rows remain an ownership record for the current plan;
  // they are not active validation ownership.  A later journal event must be
  // admitted as a fresh validation obligation while retaining the membership
  // key and its unique discovered count.
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_files SET state=2 WHERE session_id=%1")
      .arg(sessionId)));
  auto terminalConflict = journalCandidateForTest(10);
  terminalConflict.pathKey = QByteArrayLiteral("normal-owner-key");
  error.clear();
  dedup::JournalCandidateAdmissionResult terminalConflictReceipt;
  QVERIFY2(dedup::DurableScanState::admitJournalCandidates(
    database,
    sessionId,
    identity,
    13,
    QStringLiteral("journal-terminal-conflict"),
    {terminalConflict},
    &terminalConflictReceipt,
    &error), qPrintable(error));
  QCOMPARE(terminalConflictReceipt.insertedCount, qint64{1});
  QCOMPARE(terminalConflictReceipt.admittedIds.size(), 1);
  const qint64 terminalCandidateId = terminalConflictReceipt.admittedIds.constFirst();

  // A hardlink with a distinct canonical path is a separate discovery
  // membership and must not be rejected merely because its physical file ID
  // matches another path.
  auto hardlinkCandidate = journalCandidateForTest(12);
  hardlinkCandidate.pathKey = QByteArrayLiteral("hardlink-owner-key");
  hardlinkCandidate.fileId = bytes(16, '\x73');
  dedup::JournalCandidateAdmissionResult hardlinkAdmission;
  error.clear();
  QVERIFY2(
    dedup::DurableScanState::admitJournalCandidates(
      database,
      sessionId,
      identity,
      15,
      QStringLiteral("journal-hardlink"),
      {hardlinkCandidate},
      &hardlinkAdmission,
      &error),
    qPrintable(error));
  QCOMPARE(hardlinkAdmission.insertedCount, qint64{1});
  const QByteArray hardlinkToken = QByteArrayLiteral("journal-hardlink-token");
  const auto hardlinkLease = dedup::DurableScanState::leaseJournalCandidates(
    database,
    sessionId,
    identity,
    150,
    hardlinkToken,
    4'096,
    hardlinkAdmission.admittedIds,
    &error);
  QVERIFY2(hardlinkLease.has_value(), qPrintable(error));
  QVERIFY2(
    dedup::DurableScanState::finishJournalCandidates(
      database,
      sessionId,
      identity,
      150,
      hardlinkToken,
      hardlinkAdmission.admittedIds,
      {},
      {},
      nullptr,
      &error),
    qPrintable(error));
  QVERIFY2(
    dedup::DurableScanState::clearJournalStageRunMarker(
      database, 150, sessionId, 1, 150, hardlinkToken, &error),
    qPrintable(error));

  // Settle the terminal-normal replacement explicitly.  This keeps later
  // lease tests keyed to their intended event instead of accidentally
  // adopting every unrelated Pending lane row now allowed by the new
  // terminal-row admission rule.
  const QByteArray terminalToken = QByteArrayLiteral("journal-terminal-token");
  const auto terminalLease = dedup::DurableScanState::leaseJournalCandidates(
    database,
    sessionId,
    identity,
    160,
    terminalToken,
    4'096,
    {terminalCandidateId},
    &error);
  QVERIFY2(terminalLease.has_value(), qPrintable(error));
  QCOMPARE(terminalLease->candidates.size(), 1);
  QVERIFY2(
    dedup::DurableScanState::finishJournalCandidates(
      database,
      sessionId,
      identity,
      160,
      terminalToken,
      {terminalCandidateId},
      {},
      {},
      nullptr,
      &error),
    qPrintable(error));
  QVERIFY2(
    dedup::DurableScanState::clearJournalStageRunMarker(
      database, 160, sessionId, 1, 160, terminalToken, &error),
    qPrintable(error));

  dedup::JournalCandidateRecord ledgerConflict = journalCandidateForTest(11);
  ledgerConflict.pathKey = QByteArrayLiteral("ledger-only-key");
  QVERIFY2(
    insertMembershipRow(
      database, sessionId, ledgerConflict.pathKey, 1, std::nullopt, &error),
    qPrintable(error));
  error.clear();
  dedup::JournalCandidateAdmissionResult ledgerConflictReceipt;
  QVERIFY2(dedup::DurableScanState::admitJournalCandidates(
    database,
    sessionId,
    identity,
    14,
    QStringLiteral("journal-ledger-conflict"),
    {ledgerConflict},
    &ledgerConflictReceipt,
    &error), qPrintable(error));
  QCOMPARE(ledgerConflictReceipt.insertedCount, qint64{1});
  QCOMPARE(ledgerConflictReceipt.admittedIds.size(), 1);
  const qint64 ledgerCandidateId = ledgerConflictReceipt.admittedIds.constFirst();

  const QByteArray ledgerToken = QByteArrayLiteral("journal-ledger-token");
  const auto ledgerLease = dedup::DurableScanState::leaseJournalCandidates(
    database,
    sessionId,
    identity,
    170,
    ledgerToken,
    4'096,
    {ledgerCandidateId},
    &error);
  QVERIFY2(ledgerLease.has_value(), qPrintable(error));
  QCOMPARE(ledgerLease->candidates.size(), 1);
  QVERIFY2(
    dedup::DurableScanState::finishJournalCandidates(
      database,
      sessionId,
      identity,
      170,
      ledgerToken,
      {ledgerCandidateId},
      {},
      {},
      nullptr,
      &error),
    qPrintable(error));
  QVERIFY2(
    dedup::DurableScanState::clearJournalStageRunMarker(
      database, 170, sessionId, 1, 170, ledgerToken, &error),
    qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_journal_candidates WHERE session_id=%1")
        .arg(sessionId)),
    // Terminal-normal and ledger-only paths are retained as unique
    // membership keys while their fresh journal events remain independently
    // auditable in the lane.
    qint64{3});

  dedup::JournalCandidateAdmissionResult admission;
  QVERIFY2(
    dedup::DurableScanState::admitJournalCandidates(
      database,
      sessionId,
      identity,
      11,
      QStringLiteral("journal-original"),
      {original},
      &admission,
      &error),
    qPrintable(error));

  auto pathConflict = journalCandidateForTest(1);
  pathConflict.pathKey = original.pathKey;
  error.clear();
  dedup::JournalCandidateAdmissionResult conflict;
  QVERIFY(!dedup::DurableScanState::admitJournalCandidates(
    database,
    sessionId,
    identity,
    12,
    QStringLiteral("journal-path-conflict"),
    {pathConflict},
    &conflict,
    &error));
  // Membership is the unique plan ledger, not a live validation owner.  A
  // different event for the same path is rejected here because the original
  // journal candidate is still Pending; terminal lane rows would be allowed
  // to admit a fresh event.
  QVERIFY(error.contains(QStringLiteral("active event"), Qt::CaseInsensitive));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_journal_candidates WHERE session_id=%1")
        .arg(sessionId)),
    qint64{4});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership WHERE session_id=%1")
        .arg(sessionId)),
    qint64{4});

  const QByteArray crashedToken = QByteArrayLiteral("journal-crashed");
  const auto crashedLease = dedup::DurableScanState::leaseJournalCandidates(
    database,
    sessionId,
    identity,
    601,
    crashedToken,
    4'096,
    admission.admittedIds,
    &error);
  QVERIFY2(crashedLease.has_value(), qPrintable(error));
  QCOMPARE(crashedLease->candidates.size(), 1);
  QVERIFY(
    dedup::DurableScanState::loadJournalStageRunMarker(database, 601, &error).has_value());

  // Recovery returns a leased lane row to Pending; a new operation can adopt
  // it with a new run/token without using the crashed admission run.
  QVERIFY2(dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT state FROM scan_discovery_journal_candidates WHERE id=%1")
        .arg(admission.admittedIds.constFirst())),
    static_cast<qint64>(dedup::JournalCandidateState::Pending));
  const QByteArray recoveredToken = QByteArrayLiteral("journal-recovered");
  const auto recoveredLease = dedup::DurableScanState::leaseJournalCandidates(
    database,
    sessionId,
    identity,
    602,
    recoveredToken,
    4'096,
    {admission.admittedIds.constFirst()},
    &error);
  QVERIFY2(recoveredLease.has_value(), qPrintable(error));
  QCOMPARE(recoveredLease->candidates.size(), 1);
  QCOMPARE(recoveredLease->candidates.constFirst().leaseRunId, qint64{602});
  const auto recoveredMarker = dedup::DurableScanState::loadJournalStageRunMarker(
    database, 602, &error);
  QVERIFY2(recoveredMarker.has_value(), qPrintable(error));

  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_dirs SET state=3 WHERE session_id=%1")
      .arg(sessionId)));
  QString volumeStateError;
  QVERIFY2(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_volumes SET state=3,fence_usn=cursor_usn "
      "WHERE session_id=%1")
      .arg(sessionId),
    &volumeStateError),
    qPrintable(volumeStateError));
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_files SET state=2 WHERE session_id=%1")
      .arg(sessionId)));
  error.clear();
  QVERIFY(!dedup::DurableScanState::completeSession(database, sessionId, &error));
  QVERIFY(error.contains(QStringLiteral("journal_candidates"), Qt::CaseInsensitive));

  // A stale generation cannot settle the new lease and must leave it owned.
  auto staleIdentity = identity;
  staleIdentity.generation = 2;
  error.clear();
  QVERIFY(!dedup::DurableScanState::finishJournalCandidates(
    database,
    sessionId,
    staleIdentity,
    602,
    recoveredToken,
    {admission.admittedIds.constFirst()},
    {},
    {},
    nullptr,
    &error));
  QVERIFY(error.contains(QStringLiteral("stale"), Qt::CaseInsensitive));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT state FROM scan_discovery_journal_candidates WHERE id=%1")
        .arg(admission.admittedIds.constFirst())),
    static_cast<qint64>(dedup::JournalCandidateState::Leased));

  QVERIFY2(
    dedup::DurableScanState::finishJournalCandidates(
      database,
      sessionId,
      identity,
      602,
      recoveredToken,
      {admission.admittedIds.constFirst()},
      {},
      {},
      nullptr,
      &error),
    qPrintable(error));
  QVERIFY2(
    dedup::DurableScanState::completeSession(database, sessionId, &error),
    qPrintable(error));
  QVERIFY2(
    dedup::DurableScanState::clearJournalStageRunMarker(
      database, 602, sessionId, 1, 602, recoveredToken, &error),
    qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_sessions WHERE id=%1").arg(sessionId)),
    qint64{5});
}

void DurableScanStateTests::journalQueuePruningIsBoundedAndNeverTouchesPendingRows()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QVector<dedup::DiscoveryChange> changes;
  for (qint64 usn = 10; usn < 14; ++usn)
  {
    dedup::DiscoveryChange change;
    change.volumeKey = bytes(8, '\x22');
    change.usn = usn;
    change.reasonMask = 1;
    change.fileId = bytes(16, static_cast<char>('A' + usn - 10));
    change.parentFileId = bytes(16, '\x51');
    change.changeKind = 1;
    changes.push_back(change);
  }
  QString error;
  QVERIFY2(
    dedup::DurableScanState::enqueueJournalChanges(database, sessionId, changes, &error),
    qPrintable(error));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_volumes SET fence_usn = 14 WHERE session_id = %1")
      .arg(sessionId)));

  QVector<qint64> queueIds;
  QSqlQuery ids(database);
  QVERIFY(ids.exec(QStringLiteral("SELECT id FROM scan_change_queue ORDER BY usn")));
  while (ids.next())
  {
    queueIds.push_back(ids.value(0).toLongLong());
  }
  QCOMPARE(queueIds.size(), 4);
  QVERIFY2(
    dedup::DurableScanState::commitJournalPage(
      database, sessionId, bytes(8, '\x22'), queueIds, {}, 14, &error),
    qPrintable(error));

  const auto first = dedup::DurableScanState::pruneJournalQueue(
    database, sessionId, bytes(8, '\x22'), 14, 2, &error);
  QVERIFY2(first.has_value(), qPrintable(error));
  QCOMPARE(first->rowsPruned, qint64{2});
  QVERIFY(first->moreRemaining);
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_change_queue")), qint64{2});

  const auto second = dedup::DurableScanState::pruneJournalQueue(
    database, sessionId, bytes(8, '\x22'), 14, 8, &error);
  QVERIFY2(second.has_value(), qPrintable(error));
  QCOMPARE(second->rowsPruned, qint64{2});
  QVERIFY(!second->moreRemaining);
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_change_queue")), qint64{0});

  // A pending tombstone is never eligible for queue cleanup and still fences
  // a checkpoint, even when terminal history has already been removed.
  dedup::DiscoveryChange pending;
  pending.volumeKey = bytes(8, '\x22');
  pending.usn = 15;
  pending.reasonMask = 1;
  pending.fileId = bytes(16, '\x7f');
  pending.parentFileId = bytes(16, '\x51');
  pending.changeKind = 1;
  QVERIFY2(
    dedup::DurableScanState::enqueueJournalChanges(database, sessionId, {pending}, &error),
    qPrintable(error));
  const auto pendingPrune = dedup::DurableScanState::pruneJournalQueue(
    database, sessionId, bytes(8, '\x22'), 15, 8, &error);
  QVERIFY2(pendingPrune.has_value(), qPrintable(error));
  QCOMPARE(pendingPrune->rowsPruned, qint64{0});
  QVERIFY(!pendingPrune->moreRemaining);
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_change_queue WHERE state = 0")),
    qint64{1});
}

void DurableScanStateTests::cacheValidationRequeueLeasesSettleAndRetryAcrossOperations()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const QByteArray firstKey =
    dedup::binaryPathKeyForDatabase(QStringView(u"C:/cache/first.jpg")).value();
  const QByteArray secondKey =
    dedup::binaryPathKeyForDatabase(QStringView(u"C:/cache/second.jpg")).value();
  const QByteArray thirdKey =
    dedup::binaryPathKeyForDatabase(QStringView(u"C:/cache/third.jpg")).value();
  QSqlQuery seed(database);
  QVERIFY(seed.prepare(QStringLiteral(
    "INSERT INTO cache_validation_requeue(path_key,path,reason,queued_ms,state) "
    "VALUES(?,?,?,?,0)")));
  const auto insertRequeue = [&](const QByteArray& key, const QString& path, const qint64 queued) {
    seed.bindValue(0, key);
    seed.bindValue(1, path);
    seed.bindValue(2, 2);
    seed.bindValue(3, queued);
    const bool ok = seed.exec();
    seed.finish();
    return ok;
  };
  QVERIFY(insertRequeue(firstKey, QStringLiteral("C:/cache/first.jpg"), 1));
  QVERIFY(insertRequeue(secondKey, QStringLiteral("C:/cache/second.jpg"), 2));
  QVERIFY(insertRequeue(thirdKey, QStringLiteral("C:/cache/third.jpg"), 3));
  QSqlQuery finding(database);
  QVERIFY(finding.prepare(QStringLiteral(
    "INSERT INTO cache_validation_findings(path_key,path,scope_path_key,scope_locator,"
    "reason,detail,first_seen_ms,last_seen_ms,occurrence_count) "
    "VALUES(?,?,?,?,?,?,?,?,1)")));
  finding.bindValue(0, firstKey);
  finding.bindValue(1, QStringLiteral("C:/cache/first.jpg"));
  finding.bindValue(2, dedup::binaryPathKeyForDatabase(QStringView(u"C:/cache")).value());
  finding.bindValue(3, QStringLiteral("C:/cache"));
  finding.bindValue(4, 2);
  finding.bindValue(5, QStringLiteral("changed"));
  finding.bindValue(6, 1);
  finding.bindValue(7, 1);
  QVERIFY(finding.exec());

  QString error;
  const auto leased =
    dedup::DurableScanState::leaseCacheValidationRequeue(database, 2, &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(leased.size(), 2);
  QCOMPARE(leased.at(0).pathKey, firstKey);
  QCOMPARE(leased.at(1).pathKey, secondKey);
  QCOMPARE(
    scalar(database, QStringLiteral(
      "SELECT COUNT(*) FROM cache_validation_requeue WHERE state=1")),
    qint64{2});

  QVERIFY2(
    dedup::DurableScanState::finishCacheValidationRequeue(
      database,
      {firstKey},
      {secondKey},
      QStringLiteral("denied"),
      &error),
    qPrintable(error));
  QCOMPARE(
    scalar(database, QStringLiteral(
      "SELECT COUNT(*) FROM cache_validation_requeue WHERE path_key=X'%1'")
      .arg(QString::fromLatin1(firstKey.toHex()))),
    qint64{0});
  QCOMPARE(
    scalar(database, QStringLiteral(
      "SELECT COUNT(*) FROM cache_validation_findings WHERE path_key=X'%1'")
      .arg(QString::fromLatin1(firstKey.toHex()))),
    qint64{0});
  QCOMPARE(
    scalar(database, QStringLiteral(
      "SELECT state FROM cache_validation_requeue WHERE path_key=X'%1'")
      .arg(QString::fromLatin1(secondKey.toHex()))),
    qint64{2});

  // A rejection does not loop within the same operation, but the next scan
  // operation makes it retryable while preserving its diagnostic error.
  const auto sameOperation =
    dedup::DurableScanState::leaseCacheValidationRequeue(database, 8, &error);
  QCOMPARE(sameOperation.size(), 1);
  QCOMPARE(sameOperation.front().pathKey, thirdKey);
  QVERIFY2(
    dedup::DurableScanState::returnCacheValidationRequeue(
      database, {thirdKey}, &error),
    qPrintable(error));
  QVERIFY2(
    dedup::DurableScanState::beginCacheValidationRequeueOperation(database, &error),
    qPrintable(error));
  const auto nextOperation =
    dedup::DurableScanState::leaseCacheValidationRequeue(database, 8, &error);
  QCOMPARE(nextOperation.size(), 2);
  QVERIFY(std::ranges::any_of(nextOperation, [&](const auto& row) {
    return row.pathKey == secondKey && row.attemptCount == 1;
  }));
  QVERIFY2(
    dedup::DurableScanState::returnCacheValidationRequeue(
      database, {secondKey, thirdKey}, &error),
    qPrintable(error));

  QVERIFY2(
    dedup::DurableScanState::clearCacheValidationArtifacts(
      database, {secondKey}, &error),
    qPrintable(error));
  QCOMPARE(
    scalar(database, QStringLiteral(
      "SELECT COUNT(*) FROM cache_validation_requeue WHERE path_key=X'%1'")
      .arg(QString::fromLatin1(secondKey.toHex()))),
    qint64{0});
}

void DurableScanStateTests::supersededSessionLifecycleRetiresFrontierAndKeepsCanonicalState()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 superseded = seedSession(database, bytes(32, '\x31'));
  QVERIFY(superseded > 0);
  QVERIFY(seedSupersededFrontier(database, superseded, 3));
  QVERIFY(seedCanonicalFile(database, superseded));
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_sessions SET error='original partial provenance' WHERE id=%1")
      .arg(superseded)));
  QVERIFY(insertDirectoryIssue(
    database,
    superseded,
    bytes(8, '\x21'),
    bytes(1, '\x00'),
    QStringLiteral("C:/scope"),
    QStringLiteral("C:/scope/missing"),
    QStringLiteral("safe reopen failed")));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_directory_issues SET resolution=1,resolved_ms=150 "
      "WHERE session_id=%1")
      .arg(superseded)));

  const auto currentSeed = supersededGcSeed(1);
  QString error;
  const auto current =
    dedup::DurableScanState::createBaselineSession(database, currentSeed, &error);
  QVERIFY2(current.has_value(), qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_sessions WHERE state BETWEEN 0 AND 4")),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_sessions WHERE id=%1 AND state=6 "
        "AND error='original partial provenance'")
        .arg(superseded)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_gc_cursor WHERE session_id=%1 AND phase=0 "
        "AND table_name='scan_directory_completion_queue' AND cursor_kind=0 "
        "AND last_numeric_key=0 AND length(last_blob_key)=0")
        .arg(superseded)),
    qint64{1});

  QVERIFY(!dedup::DurableScanState::leaseNextDirectory(
             database, superseded, bytes(16, '\x61'), &error)
             .has_value());
  QVERIFY(
    dedup::DurableScanState::leaseFileCandidates(database, superseded, 1, &error).isEmpty());

  const qint64 canonicalBefore = scalar(database, QStringLiteral("SELECT COUNT(*) FROM files"));
  const qint64 issuesBefore = scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues"));
  int iterations = 0;
  bool moreRemaining = true;
  while (moreRemaining && iterations++ < 100)
  {
    const auto result = dedup::DurableScanState::retireSupersededSessions(
      database, current->id, 2, &error);
    QVERIFY2(result.has_value(), qPrintable(error));
    QVERIFY(result->rowsRemoved <= 2);
    moreRemaining = result->moreRemaining;
  }
  QVERIFY(!moreRemaining);
  QVERIFY(iterations < 100);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_file_spool WHERE session_id=%1")
        .arg(superseded)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1").arg(superseded)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_membership_prefixes WHERE session_id=%1")
        .arg(superseded)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership WHERE session_id=%1")
        .arg(superseded)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1").arg(superseded)),
    qint64{0});
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM files")), canonicalBefore);
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues")), issuesBefore);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_sessions WHERE id=%1 AND state=6 "
        "AND error='original partial provenance'")
        .arg(superseded)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_gc_cursor WHERE session_id=%1 AND phase=10 "
        "AND table_name='finished' AND cursor_kind=0 AND last_numeric_key=0 "
        "AND length(last_blob_key)=0")
        .arg(superseded)),
    qint64{1});
}

void DurableScanStateTests::supersededSessionGcExaminesDirectoryPagesAndSkipsBlockedSession()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  auto& database = fixture.database();
  const qint64 old = seedSession(database, bytes(32, '\x41'));
  QVERIFY(seedIncludedScope(database, old));
  QVERIFY(seedVolumeAndDirectory(database, old));
  const qint64 root = scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
  // A parent before its leaf must advance the examined cursor without deleting
  // the child via cascade. A self-dependent row models a corrupt/held frontier.
  QVERIFY(exec(database, QStringLiteral(
    "INSERT INTO scan_discovery_dirs(session_id,scope_ordinal,generation,relative_path,"
    "relative_path_key,volume_key,directory_file_id,parent_directory_id,state) "
    "SELECT session_id,scope_ordinal,generation,'child',X'01',volume_key,X'61616161616161616161616161616161',id,2 "
    "FROM scan_discovery_dirs WHERE id=%1").arg(root)));
  const qint64 child = scalar(database, QStringLiteral("SELECT MAX(id) FROM scan_discovery_dirs"));
  const qint64 other = seedSession(database, bytes(32, '\x42'));
  QVERIFY(seedSupersededFrontier(database, other, 1));
  const qint64 current = seedSession(database, bytes(32, '\x43'));
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_sessions SET state=6 WHERE id=%1").arg(old)));
  QVERIFY(exec(database, QStringLiteral(
    "INSERT INTO scan_discovery_gc_cursor(session_id,phase,table_name,cursor_kind,last_numeric_key,last_blob_key,updated_ms) "
    "VALUES(%1,5,'scan_discovery_dirs',0,0,X'',100)").arg(old)));
  dedup::SupersededSessionGcContinuation continuation;
  QString error;
  auto page = dedup::DurableScanState::retireSupersededSessions(database, current, 1, &error, 0, &continuation);
  QVERIFY2(page.has_value(), qPrintable(error));
  QCOMPARE(page->rowsRemoved, qint64{0});
  QCOMPARE(page->rowsExamined, qint64{1});
  QCOMPARE(page->cursor, root);
  QVERIFY(!page->blockedByDependencies);
  database.close();
  QVERIFY(database.open());
  QVERIFY(exec(database, QStringLiteral("PRAGMA foreign_keys=ON")));
  continuation = {};
  page = dedup::DurableScanState::retireSupersededSessions(database, current, 1, &error, 0, &continuation);
  QVERIFY2(page.has_value(), qPrintable(error));
  QCOMPARE(page->rowsRemoved, qint64{1});
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE id=%1").arg(child)), qint64{0});
  // Turn the remaining parent into a dependency blocker, then require a whole
  // no-progress sweep (not merely a nonempty suffix) before reporting it.
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_dirs SET parent_directory_id=id WHERE id=%1").arg(root)));
  bool blocked = false;
  for (int index = 0; index < 6 && !blocked; ++index)
  {
    page = dedup::DurableScanState::retireSupersededSessions(database, current, 1, &error, 0, &continuation);
    QVERIFY2(page.has_value(), qPrintable(error));
    QVERIFY(page->rowsExamined <= 1);
    blocked = page->blockedByDependencies;
  }
  QVERIFY(blocked);
  QVERIFY(page->auditMoreRemaining);
  QCOMPARE(scalar(database, QStringLiteral("SELECT phase FROM scan_discovery_gc_cursor WHERE session_id=%1").arg(old)), qint64{5});
  page = dedup::DurableScanState::retireSupersededSessions(database, current, 1, &error, 0, &continuation);
  QVERIFY2(page.has_value(), qPrintable(error));
  QCOMPARE(page->sessionId, other);
  QVERIFY(page->rowsRemoved > 0);
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE id=%1").arg(root)), qint64{1});
  QCOMPARE(scalar(database, QStringLiteral("SELECT state FROM scan_discovery_sessions WHERE id=%1").arg(current)), qint64{0});
}

void DurableScanStateTests::supersededSessionGcDrainsJournalChildrenAndRepairsLatePhases()
{
  for (const int initialPhase : {8, 9, 10})
  {
    TemporaryDatabase fixture;
    QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
    auto& database = fixture.database();
    const qint64 old = seedSession(database, bytes(32, '\x51'));
    QVERIFY(seedIncludedScope(database, old));
    QVERIFY(seedVolumeAndDirectory(database, old));
    QString error;
    auto identity = journalCandidateIdentityForTest();
    identity.configurationDigest = bytes(32, '\x51');
    QVector<dedup::JournalCandidateRecord> journalRows;
    for (int index = 0; index < 3; ++index)
    {
      auto candidate = journalCandidateForTest(index);
      candidate.path += QString(32 * 1024, QLatin1Char('x'));
      candidate.pathKey += QByteArray(32 * 1024, 'x');
      journalRows.push_back(candidate);
    }
    QVERIFY2(dedup::DurableScanState::admitJournalCandidates(
      database, old, identity, 41, QStringLiteral("gc-journal-test"), journalRows,
      nullptr, &error), qPrintable(error));
    const qint64 current = seedSession(database, bytes(32, '\x52'));
    QVERIFY(exec(database, QStringLiteral("DELETE FROM scan_discovery_dirs WHERE session_id=%1").arg(old)));
    QVERIFY(exec(database, QStringLiteral(
      "INSERT INTO scan_discovery_journal_materialization_witness(session_id,volume_key,generation,authorization_epoch,"
      "configuration_digest,volume_serial,journal_id,fixed_fence_usn,materialized_cursor_usn,created_ms,updated_ms) "
      "SELECT volume.session_id,volume.volume_key,1,1,session.configuration_digest,volume.volume_serial,volume.journal_id,"
      "100,10,100,100 FROM scan_discovery_volumes AS volume JOIN scan_discovery_sessions AS session "
      "ON session.id=volume.session_id WHERE session.id=%1").arg(old)));
    for (int index = 1; index <= 9; ++index)
    {
      QVERIFY(exec(database, QStringLiteral(
        "INSERT INTO scan_discovery_journal_materialization_dispositions(session_id,volume_key,queue_id,usn,path_key,"
        "operation,disposition,obligation,created_ms,updated_ms) "
        "SELECT session_id,volume_key,%2,%2,zeroblob(65536),0,0,printf('%.*c',65536,'x'),100,100 "
        "FROM scan_discovery_volumes WHERE session_id=%1").arg(old).arg(index)));
    }
    QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_sessions SET state=6 WHERE id=%1").arg(old)));
    const QString tableName = initialPhase == 8 ? QStringLiteral("scan_discovery_volumes")
                            : initialPhase == 9 ? QStringLiteral("scan_discovery_scopes")
                                                : QStringLiteral("finished");
    QVERIFY(exec(database, QStringLiteral(
      "INSERT INTO scan_discovery_gc_cursor(session_id,phase,table_name,cursor_kind,last_numeric_key,last_blob_key,updated_ms) "
      "VALUES(%1,%2,'%3',0,0,X'',100)").arg(old).arg(initialPhase).arg(tableName)));
    if (initialPhase == 10)
    {
      const auto walBlockedRepair = dedup::DurableScanState::retireSupersededSessions(
        database, current, 4096, &error, 1);
      QVERIFY2(walBlockedRepair.has_value(), qPrintable(error));
      QVERIFY(walBlockedRepair->moreRemaining);
      QVERIFY(walBlockedRepair->blockedByWal);
      QVERIFY(walBlockedRepair->auditMoreRemaining);
      QCOMPARE(walBlockedRepair->rowsRemoved, qint64{0});
    }
    dedup::SupersededSessionGcContinuation continuation;
    const auto charged = dedup::DurableScanState::retireSupersededSessions(
      database, current, 4096, &error, 1024 * 1024, &continuation);
    QVERIFY2(charged.has_value(), qPrintable(error));
    QVERIFY(charged->rowsRemoved <= 1);
    if (initialPhase == 8)
      QCOMPARE(charged->rowsRemoved, qint64{1});
    QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_volumes WHERE session_id=%1").arg(old)), qint64{1});
    qint64 cleared = 0;
    bool more = true;
    int passes = 0;
    while (more && ++passes < 30)
    {
      const qint64 childrenBefore = scalar(database, QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_journal_materialization_dispositions WHERE session_id=%1").arg(old));
      const auto page = dedup::DurableScanState::retireSupersededSessions(database, current, 2, &error, 0, &continuation);
      QVERIFY2(page.has_value(), qPrintable(error));
      QVERIFY(page->rowsRemoved <= 2);
      const qint64 childrenAfter = scalar(database, QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_journal_materialization_dispositions WHERE session_id=%1").arg(old));
      QVERIFY(childrenBefore - childrenAfter <= 2);
      if (childrenAfter > 0)
      {
        QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_volumes WHERE session_id=%1").arg(old)), qint64{1});
        QCOMPARE(page->phase, 8);
      }
      more = page->moreRemaining;
      cleared += page->sessionsCleared;
      if (passes == 2)
      {
        database.close();
        QVERIFY(database.open());
        QVERIFY(exec(database, QStringLiteral("PRAGMA foreign_keys=ON")));
        continuation = {};
      }
    }
    QVERIFY(!more);
    QCOMPARE(cleared, qint64{1});
    QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_journal_materialization_witness")), qint64{0});
    QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_journal_materialization_dispositions")), qint64{0});
    QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_journal_candidates")), qint64{0});
    const auto noop = dedup::DurableScanState::retireSupersededSessions(database, current, 2, &error, 0, &continuation);
    QVERIFY2(noop.has_value(), qPrintable(error));
    QCOMPARE(noop->sessionsCleared, qint64{0});
    QVERIFY(!noop->moreRemaining);
  }
}

void DurableScanStateTests::supersededSessionGcRepairsCompletionQueueAfterRestart_data()
{
  QTest::addColumn<int>("phase");
  QTest::newRow("legacy-queue-cursor") << 0;
  QTest::newRow("directory-phase") << 5;
  QTest::newRow("finished-phase") << 10;
}

void DurableScanStateTests::supersededSessionGcRepairsCompletionQueueAfterRestart()
{
  QFETCH(int, phase);
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  auto& database = fixture.database();
  const qint64 old = seedSession(database, bytes(32, '\x64'), 6);
  QVERIFY(seedIncludedScope(database, old));
  QVERIFY(seedVolumeAndDirectory(database, old));
  const qint64 root = scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
  QVERIFY(exec(database, QStringLiteral(
    "UPDATE scan_discovery_dirs SET state=2 WHERE session_id=%1").arg(old)));
  QVERIFY(exec(database, QStringLiteral(
    "INSERT INTO scan_discovery_dirs(session_id,scope_ordinal,generation,relative_path,"
    "relative_path_key,volume_key,directory_file_id,parent_directory_id,state) "
    "SELECT session_id,scope_ordinal,generation,'child',X'01',volume_key,"
    "X'61616161616161616161616161616161',id,2 FROM scan_discovery_dirs WHERE id=%1").arg(root)));
  const qint64 child = scalar(database, QStringLiteral("SELECT MAX(id) FROM scan_discovery_dirs"));
  const QString table = phase == 0 ? QStringLiteral("scan_directory_completion_queue")
                        : phase == 5 ? QStringLiteral("scan_discovery_dirs") : QStringLiteral("finished");
  QVERIFY(exec(database, QStringLiteral(
    "INSERT INTO scan_discovery_gc_cursor(session_id,phase,table_name,cursor_kind,"
    "last_numeric_key,last_blob_key,updated_ms) VALUES(%1,%2,'%3',0,%4,X'',100)")
    .arg(old).arg(phase).arg(table).arg(phase == 0 ? child : 0)));
  const qint64 current = seedSession(database, bytes(32, '\x65'));
  QVERIFY(seedSupersededFrontier(database, current, 1, false));
  QVERIFY(seedCanonicalFile(database, current));

  // Reproduce an actual app reopen (schema repair, then interrupted-work
  // recovery), not merely closing/reopening the SQLite handle as older GC
  // tests did. Neither startup producer may repopulate a retired frontier.
  database.close();
  QVERIFY(database.open());
  QVERIFY(exec(database, QStringLiteral("PRAGMA foreign_keys=ON")));
  QString error;
  QVERIFY2(dedup::ensureDatabaseSchema(database, &error), qPrintable(error));
  QCOMPARE(scalar(database, QStringLiteral(
    "SELECT COUNT(*) FROM scan_directory_completion_queue WHERE session_id=%1").arg(old)), qint64{0});
  QVERIFY2(dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  QCOMPARE(scalar(database, QStringLiteral(
    "SELECT COUNT(*) FROM scan_directory_completion_queue WHERE session_id=%1").arg(old)), qint64{0});
  QCOMPARE(scalar(database, QStringLiteral(
    "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1 AND state=2").arg(old)), qint64{2});

  // Keep the compatibility case created by the old executable: queue rows
  // appeared after GC had already advanced, including below a phase-0 key.
  QVERIFY(exec(database, QStringLiteral(
    "INSERT INTO scan_directory_completion_queue(session_id,directory_id,queued_ms) "
    "SELECT session_id,id,100 FROM scan_discovery_dirs WHERE session_id=%1").arg(old)));
  QVERIFY2(dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  QCOMPARE(scalar(database, QStringLiteral(
    "SELECT COUNT(*) FROM scan_directory_completion_queue WHERE session_id=%1").arg(old)), qint64{2});
  dedup::SupersededSessionGcContinuation continuation;
  const auto held = dedup::DurableScanState::retireSupersededSessions(
    database, current, 1, &error, 1, &continuation);
  QVERIFY2(held.has_value(), qPrintable(error));
  QVERIFY(held->blockedByWal);
  QCOMPARE(held->rowsRemoved, qint64{0});
  QCOMPARE(scalar(database, QStringLiteral(
    "SELECT phase FROM scan_discovery_gc_cursor WHERE session_id=%1").arg(old)), qint64{phase});
  bool more = true;
  for (int index = 0; index < 30 && more; ++index)
  {
    const auto page = dedup::DurableScanState::retireSupersededSessions(
      database, current, 1, &error, 0, &continuation);
    QVERIFY2(page.has_value(), qPrintable(error));
    QVERIFY(!page->blockedByDependencies);
    QVERIFY(page->rowsRemoved <= 1);
    QVERIFY(page->rowsExamined <= 1);
    more = page->moreRemaining;
    if (index == 0)
    {
      QCOMPARE(page->rowsRemoved, qint64{1});
      QCOMPARE(scalar(database, QStringLiteral(
        "SELECT COUNT(*) FROM scan_directory_completion_queue WHERE session_id=%1").arg(old)), qint64{1});
      QCOMPARE(scalar(database, QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1").arg(old)), qint64{2});
      // Cancel/resume once more while the queue itself is partially drained.
      database.close();
      QVERIFY(database.open());
      QVERIFY(exec(database, QStringLiteral("PRAGMA foreign_keys=ON")));
      QVERIFY2(dedup::ensureDatabaseSchema(database, &error), qPrintable(error));
      QVERIFY2(dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
      continuation = {};
    }
  }
  QVERIFY(!more);
  QCOMPARE(scalar(database, QStringLiteral(
    "SELECT phase FROM scan_discovery_gc_cursor WHERE session_id=%1").arg(old)), qint64{10});
  for (const QString& name : {QStringLiteral("scan_directory_completion_queue"),
         QStringLiteral("scan_discovery_dirs"), QStringLiteral("scan_discovery_scopes"),
         QStringLiteral("scan_discovery_volumes")})
    QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM %1 WHERE session_id=%2")
      .arg(name).arg(old)), qint64{0});
  QCOMPARE(scalar(database, QStringLiteral(
    "SELECT state FROM scan_discovery_sessions WHERE id=%1").arg(current)), qint64{4});
  QCOMPARE(scalar(database, QStringLiteral(
    "SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1 AND state=0").arg(current)), qint64{1});
  QCOMPARE(scalar(database, QStringLiteral(
    "SELECT COUNT(*) FROM scan_discovery_candidate_membership WHERE session_id=%1").arg(current)), qint64{1});
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM files WHERE hash=X'%1'").arg(
    QString::fromLatin1(QCryptographicHash::hash(QByteArrayLiteral("durable-canonical"),
      QCryptographicHash::Sha256).toHex()))), qint64{1});
}

void DurableScanStateTests::supersededSessionGcAuditsMetadataBeyondFirstPage()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  auto& database = fixture.database();
  qint64 last = 0;
  for (int index = 0; index < 70; ++index)
  {
    last = seedSession(database, bytes(32, static_cast<char>(index + 1)), 6);
    QVERIFY(last > 0);
    QVERIFY(exec(database, QStringLiteral(
      "INSERT INTO scan_discovery_gc_cursor(session_id,phase,table_name,cursor_kind,last_numeric_key,last_blob_key,updated_ms) "
      "VALUES(%1,10,'finished',0,0,X'',100)").arg(last)));
  }
  QVERIFY(seedSuccessorCounterState(database, last));
  QVERIFY(seedSuccessorCounterRow(database, last, bytes(8, '\x22'), 0));
  const qint64 current = seedSession(database, bytes(32, '\x7f'));
  dedup::SupersededSessionGcContinuation continuation;
  QString error;
  auto page = dedup::DurableScanState::retireSupersededSessions(database, current, 4, &error, 0, &continuation);
  QVERIFY2(page.has_value(), qPrintable(error));
  QVERIFY(page->auditMoreRemaining);
  QVERIFY(page->moreRemaining);
  QCOMPARE(page->rowsRemoved, qint64{0});
  qint64 cleared = 0;
  for (int index = 0; index < 25 && page->moreRemaining; ++index)
  {
    page = dedup::DurableScanState::retireSupersededSessions(database, current, 4, &error, 0, &continuation);
    QVERIFY2(page.has_value(), qPrintable(error));
    cleared += page->sessionsCleared;
  }
  QVERIFY(!page->moreRemaining);
  QCOMPARE(cleared, qint64{1});
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_active_volume_counts WHERE session_id=%1").arg(last)), qint64{0});
}

void DurableScanStateTests::supersededSessionGcSkipsLeasedOldestAndRollsBackContinuation()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  auto& database = fixture.database();
  const qint64 leased = seedSession(database, bytes(32, '\x61'));
  const qint64 ready = seedSession(database, bytes(32, '\x62'));
  QVERIFY(seedSupersededFrontier(database, leased, 2));
  QVERIFY(seedSupersededFrontier(database, ready, 2));
  const qint64 current = seedSession(database, bytes(32, '\x63'));
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_files SET state=1 WHERE session_id=%1").arg(leased)));
  dedup::SupersededSessionGcContinuation continuation;
  QString error;
  QVERIFY(exec(database, QStringLiteral(
    "CREATE TEMP TRIGGER gc_test_abort BEFORE DELETE ON scan_directory_completion_queue "
    "BEGIN SELECT RAISE(ABORT,'gc test rollback'); END")));
  const auto failed = dedup::DurableScanState::retireSupersededSessions(database, current, 2, &error, 0, &continuation);
  QVERIFY(!failed.has_value());
  QCOMPARE(continuation.currentSessionId, qint64{0});
  QCOMPARE(continuation.afterSessionId, qint64{0});
  QVERIFY(!continuation.auditComplete);
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_gc_cursor")), qint64{0});
  QVERIFY(exec(database, QStringLiteral("DROP TRIGGER gc_test_abort")));
  const auto page = dedup::DurableScanState::retireSupersededSessions(database, current, 2, &error, 0, &continuation);
  QVERIFY2(page.has_value(), qPrintable(error));
  QCOMPARE(page->sessionId, ready);
  QVERIFY(page->rowsRemoved > 0);
  QVERIFY(!page->blockedByLease);
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1").arg(leased)), qint64{2});
  QCOMPARE(scalar(database, QStringLiteral("SELECT state FROM scan_discovery_sessions WHERE id=%1").arg(leased)), qint64{4});
  QCOMPARE(scalar(database, QStringLiteral("SELECT state FROM scan_discovery_sessions WHERE id=%1").arg(current)), qint64{0});
}

void DurableScanStateTests::supersededSessionGcAtomicBoundaryResumesRemainingPhases_data()
{
  QTest::addColumn<int>("phase");
  QTest::newRow("change-queue") << 2;
  QTest::newRow("file-spool") << 3;
  QTest::newRow("discovery-files") << 4;
  QTest::newRow("volume-deferrals") << 6;
  QTest::newRow("volume-admission") << 7;
}

void DurableScanStateTests::supersededSessionGcAtomicBoundaryResumesRemainingPhases()
{
  QFETCH(int, phase);
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  auto& database = fixture.database();
  QVERIFY(exec(database, QStringLiteral("PRAGMA journal_mode=WAL")));
  const qint64 old = seedSession(database, bytes(32, '\x65'));
  QVERIFY(old > 0);
  QVERIFY(seedSupersededFrontier(database, old, 3));
  const qint64 current = seedSession(database, bytes(32, '\x66'));
  QVERIFY(current > old);
  QVERIFY(seedSupersededFrontier(database, current, 2, false));
  QVERIFY(seedCanonicalFile(database, current));
  QVERIFY(seedSuccessorCounterState(database, old));
  QVERIFY(seedSuccessorCounterRow(database, old, bytes(8, '\x22'), 3));
  QVERIFY(seedSuccessorCounterState(database, current));
  QVERIFY(seedSuccessorCounterRow(database, current, bytes(8, '\x22'), 2));
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_sessions SET state=6 WHERE id=%1").arg(old)));
  QVERIFY(exec(database, QStringLiteral(
    "INSERT INTO scan_discovery_volume_deferrals(session_id,volume_key,reason,is_deferred,deferred_ms,updated_ms) "
    "SELECT session_id,volume_key,'phase fixture',0,100,100 FROM scan_discovery_volumes")));
  QVERIFY(exec(database, QStringLiteral(
    "INSERT OR IGNORE INTO scan_discovery_volume_admission(session_id,volume_key,updated_ms) "
    "SELECT session_id,volume_key,100 FROM scan_discovery_volumes")));

  const QStringList phases{
    QStringLiteral("scan_directory_completion_queue"),
    QStringLiteral("scan_discovery_candidate_membership"),
    QStringLiteral("scan_change_queue"),
    QStringLiteral("scan_discovery_file_spool"),
    QStringLiteral("scan_discovery_files"),
    QStringLiteral("scan_discovery_dirs"),
    QStringLiteral("scan_discovery_volume_deferrals"),
    QStringLiteral("scan_discovery_volume_admission"),
    QStringLiteral("scan_discovery_volumes"),
    QStringLiteral("scan_discovery_scopes")};
  for (int earlier = 0; earlier < phase; ++earlier)
    QVERIFY(exec(database, QStringLiteral("DELETE FROM %1 WHERE session_id=%2").arg(phases.at(earlier)).arg(old)));
  QVERIFY(exec(database, QStringLiteral(
    "INSERT INTO scan_discovery_gc_cursor(session_id,phase,table_name,cursor_kind,last_numeric_key,last_blob_key,updated_ms) "
    "VALUES(%1,%2,'%3',0,0,X'',100)").arg(old).arg(phase).arg(phases.at(phase))));
  const QString targetCount = QStringLiteral("SELECT COUNT(*) FROM %1 WHERE session_id=%2")
                                .arg(phases.at(phase)).arg(old);
  const qint64 targetBefore = scalar(database, targetCount);
  QVERIFY(targetBefore > 0);

  QString error;
  QVERIFY2(dedup::ensureDatabaseSchema(database, &error), qPrintable(error));
  QVERIFY2(dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  const auto snapshot = [&](const bool includeRetired) {
    QByteArray encoded;
    QDataStream snapshotStream(&encoded, QIODevice::WriteOnly);
    QStringList tables = phases;
    tables.append({QStringLiteral("scan_discovery_gc_cursor"),
                   QStringLiteral("scan_discovery_active_volume_count_state"),
                   QStringLiteral("scan_discovery_active_volume_counts"),
                   QStringLiteral("scan_discovery_sessions"), QStringLiteral("file_directories"),
                   QStringLiteral("files"), QStringLiteral("scan_directory_issues")});
    for (const QString& table : tables)
    {
      QString sql = QStringLiteral("SELECT * FROM %1").arg(table);
      if (!includeRetired && table != QStringLiteral("files")
          && table != QStringLiteral("file_directories"))
        sql += QStringLiteral(" WHERE %1=%2")
                 .arg(table == QStringLiteral("scan_discovery_sessions") ? QStringLiteral("id")
                                                                          : QStringLiteral("session_id"))
                 .arg(current);
      QSqlQuery query(database);
      if (!query.exec(sql))
      {
        error = query.lastError().text();
        return QByteArray{};
      }
      QList<QByteArray> rows;
      while (query.next())
      {
        QByteArray row;
        QDataStream rowStream(&row, QIODevice::WriteOnly);
        for (int column = 0; column < query.record().count(); ++column)
          rowStream << query.value(column);
        rows.append(row);
      }
      if (query.lastError().isValid())
      {
        error = query.lastError().text();
        return QByteArray{};
      }
      std::sort(rows.begin(), rows.end());
      snapshotStream << table << rows;
    }
    return QCryptographicHash::hash(encoded, QCryptographicHash::Sha256);
  };
  const QByteArray protectedBefore = snapshot(false);
  const QByteArray allBefore = snapshot(true);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QVERIFY(!protectedBefore.isEmpty());
  dedup::SupersededSessionGcContinuation continuation;
  const auto continuationSnapshot = [&]() {
    return std::tuple{continuation.currentSessionId, continuation.afterSessionId,
      continuation.auditAfterSessionId, continuation.retirementAfterSessionId,
      continuation.auditComplete, continuation.retirementComplete, continuation.sawBlockedByLease,
      continuation.sawBlockedByUnresolvedIssues, continuation.sawBlockedByDependencies,
      continuation.completedSessionId, continuation.completedDirectoryCursor,
      continuation.completedPhase, continuation.completedDirectorySweepProgress,
      continuation.completedChangeVolumeCursor, continuation.completedChangeAuditComplete};
  };
  const auto continuationBefore = continuationSnapshot();

  // Abort after deletion but before its durable cursor update. The whole
  // transaction, including the caller's operation-local cursor, must roll back.
  QVERIFY(exec(database, QStringLiteral(
    "CREATE TEMP TRIGGER gc_phase_boundary_abort BEFORE UPDATE ON scan_discovery_gc_cursor "
    "WHEN OLD.session_id=%1 AND (%2)=%3 "
    "BEGIN SELECT RAISE(ABORT,'cancelled before GC checkpoint'); END")
    .arg(old).arg(targetCount).arg(targetBefore - 1)));
  const auto aborted = dedup::DurableScanState::retireSupersededSessions(
    database, current, 1, &error, 0, &continuation);
  QVERIFY(!aborted.has_value());
  QVERIFY2(error.contains(QStringLiteral("cancelled before GC checkpoint")), qPrintable(error));
  error.clear();
  QCOMPARE(snapshot(true), allBefore);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QVERIFY(continuationSnapshot() == continuationBefore);
  QVERIFY(exec(database, QStringLiteral("DROP TRIGGER gc_phase_boundary_abort")));

  const auto committed = dedup::DurableScanState::retireSupersededSessions(
    database, current, 1, &error, 0, &continuation);
  QVERIFY2(committed.has_value(), qPrintable(error));
  QCOMPARE(committed->rowsRemoved, qint64{1});
  QCOMPARE(committed->phase, phase);
  QCOMPARE(scalar(database, targetCount), targetBefore - 1);
  QCOMPARE(snapshot(false), protectedBefore);
  const QByteArray committedBoundary = snapshot(true);
  QVERIFY2(error.isEmpty(), qPrintable(error));

  // Cooperative cancellation stops admission between atomic pages. Discard
  // all operation-local state and reopen without replaying the committed row.
  database.close();
  QVERIFY2(database.open(), qPrintable(database.lastError().text()));
  QVERIFY(exec(database, QStringLiteral("PRAGMA foreign_keys=ON")));
  continuation = {};
  QCOMPARE(snapshot(true), committedBoundary);
  QCOMPARE(snapshot(false), protectedBefore);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QVERIFY2(dedup::ensureDatabaseSchema(database, &error), qPrintable(error));
  QVERIFY2(dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  QCOMPARE(snapshot(true), committedBoundary);
  QCOMPARE(snapshot(false), protectedBefore);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  bool more = true;
  int pages = 0;
  while (more && ++pages < 100)
  {
    const auto page = dedup::DurableScanState::retireSupersededSessions(
      database, current, 1, &error, 0, &continuation);
    QVERIFY2(page.has_value(), qPrintable(error));
    QVERIFY(page->rowsRemoved <= 1);
    QVERIFY(!page->blockedByLease && !page->blockedByUnresolvedIssues
            && !page->blockedByDependencies && !page->blockedByWal);
    more = page->moreRemaining || page->auditMoreRemaining;
    QCOMPARE(snapshot(false), protectedBefore);
    QVERIFY2(error.isEmpty(), qPrintable(error));
  }
  QVERIFY(!more);
  for (const QString& table : phases)
    QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM %1 WHERE session_id=%2").arg(table).arg(old)), qint64{0});
  QCOMPARE(scalar(database, QStringLiteral("SELECT phase FROM scan_discovery_gc_cursor WHERE session_id=%1").arg(old)), qint64{10});
  QCOMPARE(snapshot(false), protectedBefore);
  QVERIFY2(error.isEmpty(), qPrintable(error));
}

void DurableScanStateTests::completedSessionGcIsBoundedAndPreservesActiveOwnership()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  auto& database = fixture.database();
  const qint64 current = seedSession(database);
  QVERIFY(seedSupersededFrontier(database, current, 7));
  QString error;
  dedup::SupersededSessionGcContinuation continuation;
  const auto active = dedup::DurableScanState::pruneCompletedSessionPage(
    database, current, 2, &error, 0, &continuation);
  QVERIFY2(active.has_value(), qPrintable(error));
  QCOMPARE(active->rowsRemoved, qint64{0});
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files")), qint64{7});
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_candidate_membership")), qint64{7});
  QVERIFY(exec(database, QStringLiteral(
    "UPDATE scan_discovery_sessions SET state=5,candidate_plan_state=1,candidate_count_valid=1 WHERE id=%1").arg(current)));
  const auto falselyComplete = dedup::DurableScanState::pruneCompletedSessionPage(
    database, current, 2, &error, 0, &continuation);
  QVERIFY2(falselyComplete.has_value(), qPrintable(error));
  QVERIFY(falselyComplete->blockedByDependencies);
  QVERIFY(falselyComplete->moreRemaining);
  QCOMPARE(falselyComplete->rowsRemoved, qint64{0});
  QVERIFY(exec(database, QStringLiteral("DELETE FROM scan_directory_completion_queue")));
  QVERIFY(exec(database, QStringLiteral("DELETE FROM scan_discovery_file_spool")));
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_files SET state=2")));
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_dirs SET state=3")));
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_volumes SET fence_usn=cursor_usn,state=3")));
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_volumes SET state=1")));
  const auto matchingFenceLease = dedup::DurableScanState::pruneCompletedSessionPage(
    database, current, 2, &error, 0, &continuation);
  QVERIFY2(matchingFenceLease.has_value(), qPrintable(error));
  QVERIFY(matchingFenceLease->blockedByDependencies);
  QCOMPARE(matchingFenceLease->rowsRemoved, qint64{0});
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_volumes SET state=3")));
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_change_queue SET state=0")));
  const auto pendingChanges = dedup::DurableScanState::pruneCompletedSessionPage(
    database, current, 2, &error, 0, &continuation);
  QVERIFY2(pendingChanges.has_value(), qPrintable(error));
  QVERIFY(pendingChanges->blockedByDependencies);
  QCOMPARE(pendingChanges->rowsRemoved, qint64{0});
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_change_queue SET state=1")));
  QVERIFY(exec(database, QStringLiteral(
    "UPDATE scan_change_queue SET volume_key=X'ffffffffffffffff',state=0 "
    "WHERE id=(SELECT MIN(id) FROM scan_change_queue)")));
  const auto orphanChange = dedup::DurableScanState::pruneCompletedSessionPage(
    database, current, 2, &error, 0, &continuation);
  QVERIFY2(orphanChange.has_value(), qPrintable(error));
  QVERIFY(orphanChange->blockedByDependencies);
  QCOMPARE(orphanChange->rowsRemoved, qint64{0});
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_change_queue SET state=1")));
  const qint64 scopes = scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_scopes"));
  const qint64 volumes = scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_volumes"));
  const qint64 cursor = scalar(database, QStringLiteral("SELECT cursor_usn FROM scan_discovery_volumes"));
  const qint64 changes = scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_change_queue"));
  bool more = true;
  for (int index = 0; index < 30 && more; ++index)
  {
    const auto page = dedup::DurableScanState::pruneCompletedSessionPage(
      database, current, 2, &error, 0, &continuation);
    QVERIFY2(page.has_value(), qPrintable(error));
    QVERIFY(page->rowsRemoved <= 2);
    QVERIFY(page->rowsExamined <= 2);
    QCOMPARE(page->sessionsCleared, qint64{0});
    more = page->moreRemaining;
    if (index == 2)
      continuation = {}; // Simulate an interrupted maintenance operation.
  }
  QVERIFY(!more);
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files")), qint64{0});
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs")), qint64{0});
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_candidate_membership")), qint64{0});
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_membership_prefixes")), qint64{0});
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_scopes")), scopes);
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_volumes")), volumes);
  QCOMPARE(scalar(database, QStringLiteral("SELECT cursor_usn FROM scan_discovery_volumes")), cursor);
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_change_queue")), changes);
  QCOMPARE(scalar(database, QStringLiteral("SELECT state FROM scan_discovery_sessions WHERE id=%1").arg(current)), qint64{5});
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_gc_cursor")), qint64{0});
}

void DurableScanStateTests::supersededSessionGarbageCollectionResumesAfterReopen()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 superseded = seedSession(database, bytes(32, '\x41'));
  const qint64 current = seedSession(database, bytes(32, '\x42'));
  QVERIFY(superseded > 0);
  QVERIFY(current > superseded);
  QVERIFY(seedSupersededFrontier(database, superseded, 5));
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_sessions SET error='reopen provenance' WHERE id=%1")
      .arg(superseded)));

  QString error;
  const auto first =
    dedup::DurableScanState::retireSupersededSessions(database, current, 2, &error);
  QVERIFY2(first.has_value(), qPrintable(error));
  QVERIFY(first->rowsRemoved <= 2);
  QVERIFY(first->moreRemaining);
  QSqlQuery marker(database);
  QVERIFY(marker.prepare(QStringLiteral(
    "SELECT phase,table_name,cursor_kind,last_numeric_key,last_blob_key "
    "FROM scan_discovery_gc_cursor WHERE session_id=?")));
  marker.addBindValue(superseded);
  QVERIFY2(marker.exec() && marker.next(), qPrintable(marker.lastError().text()));
  QCOMPARE(marker.value(0).toInt(), 1);
  QCOMPARE(marker.value(1).toString(), QStringLiteral("scan_discovery_candidate_membership"));
  QCOMPARE(marker.value(2).toInt(), 1);
  const qint64 initialMarkerPrefixId = marker.value(3).toLongLong();
  const QByteArray initialMarkerLeafHash = marker.value(4).toByteArray();
  QVERIFY(initialMarkerPrefixId > 0);
  QCOMPARE(initialMarkerLeafHash.size(), 16);
  marker.finish();
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_sessions WHERE id=%1 AND state=6 "
        "AND error='reopen provenance'")
        .arg(superseded)),
    qint64{1});

  // A close/reopen boundary must preserve both the retired marker and the
  // already-deleted prefix; no in-memory cursor is allowed to be authoritative.
  database.close();
  QVERIFY2(database.open(), qPrintable(database.lastError().text()));
  QVERIFY2(exec(database, QStringLiteral("PRAGMA foreign_keys=ON")), qPrintable(database.lastError().text()));
  QSqlQuery reopenedMarker(database);
  QVERIFY(reopenedMarker.exec(QStringLiteral(
    "SELECT phase,table_name,cursor_kind,last_numeric_key,last_blob_key "
    "FROM scan_discovery_gc_cursor WHERE session_id=%1").arg(superseded)));
  QVERIFY(reopenedMarker.next());
  QCOMPARE(reopenedMarker.value(0).toInt(), 1);
  QCOMPARE(
    reopenedMarker.value(1).toString(), QStringLiteral("scan_discovery_candidate_membership"));
  QCOMPARE(reopenedMarker.value(2).toInt(), 1);
  QCOMPARE(reopenedMarker.value(3).toLongLong(), initialMarkerPrefixId);
  QCOMPARE(reopenedMarker.value(4).toByteArray(), initialMarkerLeafHash);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_sessions WHERE id=%1 AND state=6 "
        "AND error='reopen provenance'")
        .arg(superseded)),
    qint64{1});

  int iterations = 0;
  bool moreRemaining = true;
  while (moreRemaining && iterations++ < 100)
  {
    const auto result = dedup::DurableScanState::retireSupersededSessions(
      database, current, 2, &error);
    QVERIFY2(result.has_value(), qPrintable(error));
    QVERIFY(result->rowsRemoved <= 2);
    moreRemaining = result->moreRemaining;
  }
  QVERIFY(!moreRemaining);
  QVERIFY(iterations < 100);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool WHERE session_id=%1").arg(superseded)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1").arg(superseded)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_candidate_membership WHERE session_id=%1")
        .arg(superseded)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_membership_prefixes WHERE session_id=%1")
        .arg(superseded)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_sessions WHERE id=%1 AND state=6 "
        "AND error='reopen provenance'")
        .arg(superseded)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_gc_cursor WHERE session_id=%1 AND phase=10 "
        "AND table_name='finished' AND cursor_kind=0 AND last_numeric_key=0 "
        "AND length(last_blob_key)=0")
        .arg(superseded)),
    qint64{1});
}

void DurableScanStateTests::completedSupersededSessionRetainsCoverageWhileFrontierIsCollected()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 superseded = seedSession(database, bytes(32, '\x45'));
  QVERIFY(superseded > 0);
  QVERIFY(seedSupersededFrontier(database, superseded, 4));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_sessions SET state=5,coverage_state=1,completed_ms=200,"
      "error='original completed provenance' "
      "WHERE id=%1")
      .arg(superseded)));

  QString error;
  const auto current = dedup::DurableScanState::createBaselineSession(
    database, supersededGcSeed(3), &error);
  QVERIFY2(current.has_value(), qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT state FROM scan_discovery_sessions WHERE id=%1").arg(superseded)),
    qint64{5});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT coverage_state FROM scan_discovery_sessions WHERE id=%1").arg(superseded)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT completed_ms FROM scan_discovery_sessions WHERE id=%1").arg(superseded)),
    qint64{200});
  QVERIFY(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_sessions WHERE id=%1 AND state=5 "
        "AND error='original completed provenance'").arg(superseded))
    == 1);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_gc_cursor WHERE session_id=%1 AND phase=0 "
        "AND table_name='scan_directory_completion_queue' AND cursor_kind=0 "
        "AND last_numeric_key=0 AND length(last_blob_key)=0")
        .arg(superseded)),
    qint64{1});

  bool moreRemaining = true;
  int iterations = 0;
  while (moreRemaining && iterations++ < 100)
  {
    const auto result = dedup::DurableScanState::retireSupersededSessions(
      database, current->id, 2, &error);
    QVERIFY2(result.has_value(), qPrintable(error));
    QVERIFY(result->rowsRemoved <= 2);
    moreRemaining = result->moreRemaining;
  }
  QVERIFY(!moreRemaining);
  QVERIFY(iterations < 100);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_file_spool WHERE session_id=%1").arg(superseded)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1").arg(superseded)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT state,coverage_state,completed_ms FROM scan_discovery_sessions WHERE id=%1")
        .arg(superseded)),
    qint64{5});
  QVERIFY(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_sessions WHERE id=%1 AND state=5 "
        "AND coverage_state=1 AND completed_ms=200 AND error='original completed provenance'")
        .arg(superseded))
    == 1);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_gc_cursor WHERE session_id=%1 AND phase=10 "
        "AND table_name='finished' AND cursor_kind=0 AND last_numeric_key=0 "
        "AND length(last_blob_key)=0")
        .arg(superseded)),
    qint64{1});
}

void DurableScanStateTests::supersededSessionGarbageCollectionRemovesActiveCandidateCounters()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 superseded = seedSession(database, bytes(32, '\x47'));
  const qint64 current = seedSession(database, bytes(32, '\x48'));
  QVERIFY(superseded > 0);
  QVERIFY(current > superseded);
  QVERIFY(seedSupersededFrontier(database, superseded, 1, false));

  QString error;
  const auto initialized =
    dedup::DurableScanState::activeCandidateCounts(database, superseded, &error);
  QVERIFY2(initialized.has_value(), qPrintable(error));
  QCOMPARE(initialized->total(), qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_active_volume_counts WHERE session_id=%1")
        .arg(superseded)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_active_volume_count_state WHERE session_id=%1")
        .arg(superseded)),
    qint64{1});

  bool moreRemaining = true;
  int iterations = 0;
  while (moreRemaining && iterations++ < 100)
  {
    const auto result = dedup::DurableScanState::retireSupersededSessions(
      database, current, 2, &error);
    QVERIFY2(result.has_value(), qPrintable(error));
    QVERIFY(result->rowsRemoved <= 2);
    moreRemaining = result->moreRemaining;
  }
  QVERIFY(!moreRemaining);
  QVERIFY(iterations < 100);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_active_volume_counts WHERE session_id=%1")
        .arg(superseded)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_active_volume_count_state WHERE session_id=%1")
        .arg(superseded)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT phase FROM scan_discovery_gc_cursor WHERE session_id=%1")
        .arg(superseded)),
    qint64{10});

  // A database upgraded from the pre-counter GC implementation may already
  // have a finished cursor. Reinsert a marker/counter pair to model that
  // state and ensure the compatibility repair reopens only this session.
  QVERIFY(exec(
    database,
    QStringLiteral(
      "INSERT INTO scan_discovery_active_volume_counts(" \
      "session_id,volume_key,pending_count,leased_count) VALUES(%1,X'9999999999999999',0,0)")
      .arg(superseded)));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "INSERT INTO scan_discovery_active_volume_count_state(session_id,initialized) "
      "VALUES(%1,1)")
      .arg(superseded)));

  moreRemaining = true;
  iterations = 0;
  while (moreRemaining && iterations++ < 20)
  {
    const auto result = dedup::DurableScanState::retireSupersededSessions(
      database, current, 2, &error);
    QVERIFY2(result.has_value(), qPrintable(error));
    QVERIFY(result->rowsRemoved <= 2);
    moreRemaining = result->moreRemaining;
  }
  QVERIFY(!moreRemaining);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_active_volume_counts WHERE session_id=%1")
        .arg(superseded)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_active_volume_count_state WHERE session_id=%1")
        .arg(superseded)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT phase FROM scan_discovery_gc_cursor WHERE session_id=%1")
        .arg(superseded)),
    qint64{10});
}

void DurableScanStateTests::supersededSessionGarbageCollectionHonorsLeasesAndWalCap()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 superseded = seedSession(database, bytes(32, '\x51'));
  const qint64 current = seedSession(database, bytes(32, '\x52'));
  QVERIFY(superseded > 0);
  QVERIFY(current > superseded);
  QVERIFY(seedSupersededFrontier(database, superseded, 2));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_files SET state=1 WHERE id IN ("
      "SELECT id FROM scan_discovery_files WHERE session_id=%1 LIMIT 1)").arg(superseded)));

  QString error;
  const auto leased =
    dedup::DurableScanState::retireSupersededSessions(database, current, 4096, &error, 1);
  QVERIFY2(leased.has_value(), qPrintable(error));
  QVERIFY(leased->blockedByLease);
  QVERIFY(!leased->blockedByWal);
  const qint64 changesBeforeInspection = scalar(database, QStringLiteral("SELECT total_changes()"));
  const auto retained = dedup::DurableScanState::inspectStorageRetention(database, current, 1, &error);
  QVERIFY2(retained.has_value(), qPrintable(error));
  QVERIFY(retained->available);
  QCOMPARE(retained->sessions.size(), 1);
  QCOMPARE(retained->sessions.first().sessionId, superseded);
  QCOMPARE(retained->sessions.first().reason, dedup::StorageRetentionReason::ActiveLease);
  QCOMPARE(scalar(database, QStringLiteral("SELECT total_changes()")), changesBeforeInspection);
  QVERIFY(!dedup::DurableScanState::inspectStorageRetention(database, 0, 17, &error));
  error.clear();
  QCOMPARE(leased->rowsRemoved, qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_sessions WHERE id=%1").arg(superseded)),
    qint64{4});
  QVERIFY(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_file_spool WHERE session_id=%1").arg(superseded))
    > 0);

  QVERIFY2(
    dedup::DurableScanState::returnOutstandingLeases(database, superseded, &error), qPrintable(error));
  const auto walBlocked =
    dedup::DurableScanState::retireSupersededSessions(database, current, 4096, &error, 1);
  QVERIFY2(walBlocked.has_value(), qPrintable(error));
  QVERIFY(walBlocked->blockedByWal);
  QCOMPARE(walBlocked->sessionsRetired, qint64{0});
  QCOMPARE(walBlocked->rowsRemoved, qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_sessions WHERE id=%1").arg(superseded)),
    qint64{4});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_gc_cursor WHERE session_id=%1")
        .arg(superseded)),
    qint64{0});

  int iterations = 0;
  bool moreRemaining = true;
  while (moreRemaining && iterations++ < 100)
  {
    const auto result = dedup::DurableScanState::retireSupersededSessions(
      database, current, 3, &error);
    QVERIFY2(result.has_value(), qPrintable(error));
    QVERIFY(result->rowsRemoved <= 3);
    moreRemaining = result->moreRemaining;
  }
  QVERIFY(!moreRemaining);
  QVERIFY(iterations < 100);
}

void DurableScanStateTests::supersededSessionGarbageCollectionPreservesUnresolvedIssueHistory()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 superseded = seedSession(database, bytes(32, '\x57'));
  const qint64 current = seedSession(database, bytes(32, '\x58'));
  QVERIFY(superseded > 0);
  QVERIFY(current > superseded);
  QVERIFY(seedSupersededFrontier(database, superseded, 2));
  QVERIFY(insertDirectoryIssue(
    database,
    superseded,
    bytes(8, '\x21'),
    bytes(1, '\x00'),
    QStringLiteral("C:/scope"),
    QStringLiteral("C:/scope/unresolved"),
    QStringLiteral("identity could not be revalidated")));

  QString error;
  const auto retained = dedup::DurableScanState::inspectStorageRetention(database, current, 1, &error);
  QVERIFY2(retained.has_value(), qPrintable(error));
  QCOMPARE(retained->sessions.size(), 1);
  QCOMPARE(retained->sessions.first().reason, dedup::StorageRetentionReason::CleanupPending);
  QCOMPARE(retained->sessions.first().scopes.first(), QStringLiteral("C:/scope"));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_sessions WHERE id=%1").arg(superseded)),
    qint64{4});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_gc_cursor WHERE session_id=%1")
        .arg(superseded)),
    qint64{0});

  const qint64 supersededDirectoryCount = scalar(
    database,
    QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1").arg(superseded));
  const qint64 supersededFileCount = scalar(
    database,
    QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1").arg(superseded));
  const qint64 supersededSpoolCount = scalar(
    database,
    QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool WHERE session_id=%1")
      .arg(superseded));
  const qint64 supersededMembershipCount = scalar(
    database,
    QStringLiteral(
      "SELECT COUNT(*) FROM scan_discovery_candidate_membership WHERE session_id=%1")
      .arg(superseded));
  const qint64 supersededChangeCount = scalar(
    database,
    QStringLiteral("SELECT COUNT(*) FROM scan_change_queue WHERE session_id=%1").arg(superseded));

  // A fresh baseline is allowed to replace an issue-bearing session once all
  // old leases are gone.  The old frontier is logically retired, but its
  // issue archive remains independently while GC can reclaim the old frontier.
  dedup::DiscoverySessionSeed baselineSeed = supersededGcSeed(9);
  baselineSeed.scopes[0].locator = QStringLiteral("C:/scope");
  baselineSeed.scopes[0].pathKey = dedup::binaryPathKeyForDatabase(
                                      QStringView(baselineSeed.scopes[0].locator))
                                      .value_or(QByteArray{});

  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET state=1,lease_token=X'6c656173652d746f6b656e' "
      "WHERE session_id=%1")
      .arg(superseded)));
  const qint64 sessionCountBeforeLeaseFailure =
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_sessions"));
  error.clear();
  const auto leaseBlockedBaseline = dedup::DurableScanState::createBaselineSession(
    database, baselineSeed, &error);
  QVERIFY(!leaseBlockedBaseline.has_value());
  QVERIFY2(error.contains(QStringLiteral("active leases")), qPrintable(error));
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_sessions")),
    sessionCountBeforeLeaseFailure);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_sessions WHERE id=%1").arg(superseded)),
    qint64{4});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_gc_cursor WHERE session_id=%1")
        .arg(superseded)),
    qint64{0});
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_dirs SET state=2,lease_token=NULL WHERE session_id=%1")
      .arg(superseded)));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1 AND state=1")
        .arg(superseded)),
    qint64{0});

  error.clear();
  const auto baseline = dedup::DurableScanState::createBaselineSession(
    database, baselineSeed, &error);
  QVERIFY2(baseline.has_value(), qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_sessions WHERE state BETWEEN 0 AND 4")),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_sessions WHERE id=%1").arg(baseline->id)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_sessions WHERE id=%1").arg(superseded)),
    qint64{6});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_gc_cursor WHERE session_id=%1 AND phase=0 "
        "AND table_name='scan_directory_completion_queue' AND last_numeric_key=0 "
        "AND length(last_blob_key)=0")
        .arg(superseded)),
    qint64{1});
  QVERIFY(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool WHERE session_id=%1")
        .arg(superseded))
    > 0);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT phase FROM scan_discovery_gc_cursor WHERE session_id=%1")
        .arg(superseded)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_directory_issues WHERE session_id=%1 AND resolution=0")
        .arg(superseded)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1").arg(superseded)),
    supersededDirectoryCount);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1").arg(superseded)),
    supersededFileCount);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool WHERE session_id=%1")
        .arg(superseded)),
    supersededSpoolCount);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership WHERE session_id=%1")
        .arg(superseded)),
    supersededMembershipCount);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_change_queue WHERE session_id=%1").arg(superseded)),
    supersededChangeCount);

  // Repeating baseline creation must not revisit the logically retired
  // issue-bearing session.  Its cursor/frontier remain a single retained
  // history, while the previous baseline is retired and the new baseline is
  // the only resumable session.
  error.clear();
  const auto repeatedBaseline = dedup::DurableScanState::createBaselineSession(
    database, baselineSeed, &error);
  QVERIFY2(repeatedBaseline.has_value(), qPrintable(error));
  QVERIFY(repeatedBaseline->id > baseline->id);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_sessions WHERE state BETWEEN 0 AND 4")),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_sessions WHERE id=%1")
        .arg(repeatedBaseline->id)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_sessions WHERE id=%1").arg(baseline->id)),
    qint64{6});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_sessions WHERE id=%1").arg(superseded)),
    qint64{6});
  // The old logical-retirement cursor is neither duplicated nor advanced by
  // the repeated baseline transaction.
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_gc_cursor WHERE session_id=%1")
        .arg(superseded)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_gc_cursor WHERE session_id=%1 AND phase=0 "
        "AND table_name='scan_directory_completion_queue' AND cursor_kind=0 "
        "AND last_numeric_key=0 AND length(last_blob_key)=0")
        .arg(superseded)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_directory_issues WHERE session_id=%1 AND resolution=0")
        .arg(superseded)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1").arg(superseded)),
    supersededDirectoryCount);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1").arg(superseded)),
    supersededFileCount);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool WHERE session_id=%1")
        .arg(superseded)),
    supersededSpoolCount);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership WHERE session_id=%1")
        .arg(superseded)),
    supersededMembershipCount);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_change_queue WHERE session_id=%1").arg(superseded)),
    supersededChangeCount);

  // Historical issue evidence survives even though every old work queue is
  // reclaimed. It no longer prevents bounded maintenance from finishing.
  error.clear();
  int iterations = 0;
  bool moreRemaining = true;
  while (moreRemaining && iterations++ < 100)
  {
    const auto result = dedup::DurableScanState::retireSupersededSessions(
      database, repeatedBaseline->id, 3, &error);
    QVERIFY2(result.has_value(), qPrintable(error));
    QVERIFY(!result->blockedByUnresolvedIssues);
    moreRemaining = result->moreRemaining;
  }
  QVERIFY(!moreRemaining);
  QVERIFY(iterations < 100);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool WHERE session_id=%1")
        .arg(superseded)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1").arg(superseded)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1").arg(superseded)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_membership_prefixes WHERE session_id=%1")
        .arg(superseded)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership WHERE session_id=%1")
        .arg(superseded)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_change_queue WHERE session_id=%1").arg(superseded)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues WHERE session_id=%1")
        .arg(superseded)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT resolution FROM scan_directory_issues WHERE session_id=%1 LIMIT 1")
        .arg(superseded)),
    qint64{0});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_scopes WHERE session_id=%1")
                       .arg(superseded)),
    qint64{0});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT state FROM scan_discovery_sessions WHERE id=%1")
                       .arg(repeatedBaseline->id)),
    qint64{0});
}

void DurableScanStateTests::baselineIgnoresSupersededIssuesOutsideIncludedContract()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 superseded = seedSession(database, bytes(32, '\x61'));
  QVERIFY(superseded > 0);
  QVERIFY(seedSupersededFrontier(database, superseded, 1, false));

  // This is the path shape produced by the application-directory build/junction
  // layout. It is an intrinsic policy skip even when a legacy session retained
  // an issue row from before the policy was installed.
  const QString applicationDirectory = QCoreApplication::applicationDirPath();
  const QString protectedDirectory =
    QDir(applicationDirectory).filePath(QStringLiteral("pkgRedirects"));
  QVERIFY(dedup::isIntrinsicProtectedRootPath(protectedDirectory.toStdWString()));
  QVERIFY(insertDirectoryIssue(
    database,
    superseded,
    bytes(8, '\x61'),
    bytes(1, '\x01'),
    QStringLiteral("C:/legacy-build-root"),
    protectedDirectory,
    QStringLiteral("legacy policy predated intrinsic protection")));

  // An issue from a disabled/different volume is historical evidence too. It
  // must not make a new scan fail or keep the old discovery work alive.
  QVERIFY(insertDirectoryIssue(
    database,
    superseded,
    bytes(8, '\x62'),
    bytes(1, '\x02'),
    QStringLiteral("C:/disabled-root"),
    QStringLiteral("C:/disabled-root/blocked"),
    QStringLiteral("legacy disabled root issue")));

  dedup::DiscoverySessionSeed currentSeed = supersededGcSeed(11);
  // Keep the excluded issue inside the included root as well.  This catches
  // the distinction between a genuinely covered unresolved issue and one
  // that is safely suppressed by an enabled physical exclusion.
  currentSeed.scopes[0].locator = QStringLiteral("C:/");
  currentSeed.scopes[0].pathKey = dedup::binaryPathKeyForDatabase(
                                    QStringView(currentSeed.scopes[0].locator))
                                    .value_or(QByteArray{});
  dedup::DiscoveryScopeSeed excluded = currentSeed.scopes[0];
  excluded.scopeKind = 1;
  excluded.ordinal = 1;
  excluded.locator = QStringLiteral("C:/disabled-root");
  excluded.pathKey = dedup::binaryPathKeyForDatabase(QStringView(excluded.locator))
                       .value_or(QByteArray{});
  excluded.rootFileId = bytes(16, '\x71');
  currentSeed.scopes.push_back(excluded);
  currentSeed.configurationDigest = bytes(32, '\x63');

  QString error;
  const auto current = dedup::DurableScanState::createBaselineSession(
    database, currentSeed, &error);
  QVERIFY2(current.has_value(), qPrintable(error));
  QVERIFY(current->id > superseded);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_sessions WHERE id=%1").arg(superseded)),
    qint64{6});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_directory_issues WHERE session_id=%1 AND resolution=0")
        .arg(superseded)),
    qint64{2});
}

void DurableScanStateTests::rollingStoragePressureReliefCheckpointsThenRunsOneBoundedGcPage()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  QVERIFY(exec(database, QStringLiteral("PRAGMA journal_mode=WAL")));
  const qint64 superseded = seedSession(database, bytes(32, '\x59'));
  const qint64 current = seedSession(database, bytes(32, '\x5A'));
  QVERIFY(superseded > 0);
  QVERIFY(current > superseded);
  QVERIFY(seedSupersededFrontier(database, superseded, 3));

  const dedup::RollingStoragePressureReliefResult relief =
    dedup::DurableScanState::relieveRollingSlotStoragePressure(
      database, database.databaseName(), current, 2);
  QVERIFY2(relief.ready(), qPrintable(relief.errorMessage));
  QVERIFY(relief.checkpointCompleted);
  QVERIFY(relief.incrementalVacuumAttempted);
  QVERIFY(relief.incrementalVacuumPagesRequested <= 4'096);
  QVERIFY(relief.incrementalVacuumPagesReclaimed <= relief.incrementalVacuumPagesRequested);
  QVERIFY(relief.incrementalVacuumBytesReclaimed <= 16LL * 1024LL * 1024LL);
  QCOMPARE(relief.sessionGc.currentSessionId, current);
  QVERIFY(relief.sessionGc.rowsRemoved <= 2);
  QVERIFY(relief.sessionGc.moreRemaining);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_sessions WHERE id=%1").arg(current)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_gc_cursor WHERE session_id=%1")
        .arg(current)),
    qint64{0});
}

void DurableScanStateTests::supersededSessionMetadataRetirementSharesWalBudget()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  QString error;
  qint64 current = 0;
  for (int index = 0; index < 10; ++index)
  {
    current = seedSession(database, bytes(32, static_cast<char>(0x61 + index)));
    QVERIFY(current > 0);
  }

  const QFileInfo wal(database.databaseName() + QStringLiteral("-wal"));
  const qint64 walBytesBefore = wal.exists() ? wal.size() : 0;
  constexpr qint64 kProjectedRows = 3;
  constexpr qint64 kProjectedWalBytesPerRow = 64LL * 1024LL;
  const auto result = dedup::DurableScanState::retireSupersededSessions(
    database,
    current,
    dedup::kMaximumSupersededSessionGcRows,
    &error,
    walBytesBefore + kProjectedRows * kProjectedWalBytesPerRow);
  QVERIFY2(result.has_value(), qPrintable(error));
  QCOMPARE(result->sessionsRetired, kProjectedRows);
  QCOMPARE(result->rowsRemoved, qint64{0});
  QVERIFY(result->blockedByWal);
  QVERIFY(result->moreRemaining);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_gc_cursor WHERE phase=0")),
    kProjectedRows);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_sessions WHERE state=6 AND error=''")),
    kProjectedRows);
}

void DurableScanStateTests::supersededSessionGcLongPathIndexFanoutStaysWithinWalBudget()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  QVERIFY(exec(database, QStringLiteral("PRAGMA journal_mode=WAL")));
  QVERIFY(exec(database, QStringLiteral("PRAGMA wal_autocheckpoint=0")));

  const qint64 superseded = seedSession(database, bytes(32, '\x71'));
  const qint64 current = seedSession(database, bytes(32, '\x72'));
  QVERIFY(superseded > 0);
  QVERIFY(current > superseded);
  QVERIFY(seedIncludedScope(database, superseded));
  QVERIFY(seedVolumeAndDirectory(database, superseded));
  const qint64 directoryId = scalar(
    database,
    QStringLiteral(
      "SELECT id FROM scan_discovery_dirs WHERE session_id=%1 ORDER BY id LIMIT 1")
      .arg(superseded));
  QVERIFY(directoryId > 0);

  QSqlQuery spool(database);
  QVERIFY2(
    spool.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_file_spool("
      "session_id,directory_id,entry_kind,entry_key,relative_path,volume_serial,file_id,parent_volume_serial,"
      "parent_file_id,media_type,size_bytes,file_created_ms,file_modified_ms,file_accessed_ms,"
      "attributes,created_ms,updated_ms) VALUES(?,?,1,?,?,?,?,?,?,1,0,0,0,0,0,100,100)")),
    qPrintable(spool.lastError().text()));
  QSqlQuery files(database);
  QVERIFY2(
    files.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_files("
      "session_id,directory_id,relative_path,path_key,volume_serial,file_id,"
      "media_type,size_bytes,created_ms,updated_ms) VALUES(?,?,?,?,?,?,1,0,100,100)")),
    qPrintable(files.lastError().text()));

  // Keep a common 64 KiB prefix in both path columns.  This is close to the
  // Windows maximum path-key payload while also forcing very low b-tree
  // fan-out in the legacy-compatible uniqueness indexes.
  constexpr int kRows = 256;
  constexpr int kLongPathBytes = 64 * 1024;
  for (int index = 0; index < kRows; ++index)
  {
    const QString relativePath =
      QString(kLongPathBytes, QChar('x')) + QStringLiteral("/leaf-%1.bin").arg(index);
    QByteArray pathKey(kLongPathBytes, static_cast<char>(0x5A));
    pathKey.append(QByteArray::number(index));
    const QByteArray fileId(16, static_cast<char>(0x40 + (index % 32)));

    spool.bindValue(0, superseded);
    spool.bindValue(1, directoryId);
    spool.bindValue(2, pathKey);
    spool.bindValue(3, relativePath);
    spool.bindValue(4, bytes(8, '\x33'));
    spool.bindValue(5, fileId);
    spool.bindValue(6, bytes(8, '\x33'));
    spool.bindValue(7, bytes(16, '\x55'));
    QVERIFY2(spool.exec(), qPrintable(spool.lastError().text()));
    spool.finish();

    files.bindValue(0, superseded);
    files.bindValue(1, directoryId);
    files.bindValue(2, relativePath);
    files.bindValue(3, pathKey);
    files.bindValue(4, bytes(8, '\x33'));
    files.bindValue(5, fileId);
    QVERIFY2(files.exec(), qPrintable(files.lastError().text()));
    files.finish();
  }
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_sessions SET state=4 WHERE id=%1").arg(superseded)));

  QSqlQuery checkpoint(database);
  QVERIFY2(
    checkpoint.exec(QStringLiteral("PRAGMA wal_checkpoint(TRUNCATE)")),
    qPrintable(checkpoint.lastError().text()));
  QVERIFY(checkpoint.next());
  QCOMPARE(checkpoint.value(0).toInt(), 0);
  QCOMPARE(checkpoint.value(1).toLongLong(), qint64{0});
  checkpoint.finish();

  const auto walBytes = [&]() -> qint64 {
    const QFileInfo wal(database.databaseName() + QStringLiteral("-wal"));
    return wal.exists() && wal.isFile() ? wal.size() : 0;
  };
  constexpr qint64 kTransactionWalBudget = 16LL * 1024LL * 1024LL;
  constexpr qint64 kWalHardCeiling = 512LL * 1024LL * 1024LL;
  QString error;
  bool moreRemaining = true;
  int transactions = 0;
  while (moreRemaining && transactions < 128)
  {
    const qint64 walBefore = walBytes();
    const auto result = dedup::DurableScanState::retireSupersededSessions(
      database, current, dedup::kMaximumSupersededSessionGcRows, &error);
    QVERIFY2(result.has_value(), qPrintable(error));
    const qint64 walAfter = walBytes();
    const qint64 walGrowth = walAfter > walBefore ? walAfter - walBefore : 0;
    QVERIFY2(
      walGrowth <= kTransactionWalBudget,
      qPrintable(
        QStringLiteral("GC transaction %1 grew WAL by %2 bytes (before=%3, after=%4).")
          .arg(transactions + 1)
          .arg(walGrowth)
          .arg(walBefore)
          .arg(walAfter)));
    QVERIFY2(
      walAfter <= kWalHardCeiling,
      qPrintable(
        QStringLiteral("GC WAL reached %1 bytes, above the %2-byte hard ceiling.")
          .arg(walAfter)
          .arg(kWalHardCeiling)));
    QVERIFY(result->rowsRemoved >= 0);
    moreRemaining = result->moreRemaining;
    ++transactions;
  }

  QVERIFY2(!moreRemaining, qPrintable(error));
  QVERIFY(transactions > 1);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool WHERE session_id=%1")
        .arg(superseded)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1")
        .arg(superseded)),
    qint64{0});
}

void DurableScanStateTests::compactSessionGcAdmission_data()
{
  QTest::addColumn<bool>("completed");
  QTest::addColumn<bool>("spool");
  QTest::addColumn<bool>("mixed");
  QTest::newRow("retired-compact-files") << false << false << false;
  QTest::newRow("completed-compact-files") << true << false << false;
  QTest::newRow("retired-compact-spool") << false << true << false;
  QTest::newRow("retired-mixed-legacy-oversized-cloud") << false << false << true;
}

void DurableScanStateTests::compactSessionGcAdmission()
{
  QFETCH(bool, completed);
  QFETCH(bool, spool);
  QFETCH(bool, mixed);
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  auto& database = fixture.database();
  QVERIFY(exec(database, QStringLiteral("PRAGMA journal_mode=WAL")));
  QVERIFY(exec(database, QStringLiteral("PRAGMA wal_autocheckpoint=0")));
  const qint64 target = seedSession(database, bytes(32, '\x71'), completed ? 5 : 6);
  const qint64 current = completed ? target : seedSession(database, bytes(32, '\x72'));
  QVERIFY(target > 0 && current > 0);
  QVERIFY(seedIncludedScope(database, target));
  QVERIFY(seedVolumeAndDirectory(database, target));
  const qint64 directoryId = scalar(database, QStringLiteral(
    "SELECT id FROM scan_discovery_dirs WHERE session_id=%1").arg(target));
  QVERIFY(exec(database, QStringLiteral(
    "UPDATE scan_discovery_dirs SET state=3 WHERE session_id=%1").arg(target)));
  QVERIFY(exec(database, QStringLiteral(
    "UPDATE scan_discovery_volumes SET state=3,fence_usn=cursor_usn WHERE session_id=%1").arg(target)));
  QVERIFY(exec(database, QStringLiteral(
    "UPDATE scan_discovery_sessions SET candidate_plan_state=1,candidate_count_valid=1 WHERE id=%1")
    .arg(target)));
  if (!completed)
    QVERIFY(exec(database, QStringLiteral(
      "INSERT INTO scan_discovery_gc_cursor(session_id,phase,table_name,cursor_kind,"
      "last_numeric_key,last_blob_key,updated_ms) VALUES(%1,%2,'%3',0,0,X'',100)")
      .arg(target).arg(spool ? 3 : 4)
      .arg(spool ? QStringLiteral("scan_discovery_file_spool") : QStringLiteral("scan_discovery_files"))));

  const QString table = spool ? QStringLiteral("scan_discovery_file_spool")
                             : QStringLiteral("scan_discovery_files");
  QSqlQuery insert(database);
  if (spool)
  {
    QVERIFY(insert.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_file_spool("
      "session_id,directory_id,entry_kind,entry_key,relative_path,leaf_name,"
      "volume_serial,file_id,parent_volume_serial,parent_file_id,created_ms,updated_ms) "
      "VALUES(?,?,?,?,?,?,zeroblob(8),zeroblob(16),zeroblob(8),zeroblob(16),100,100)")));
  }
  else
  {
    QVERIFY(insert.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_files("
      "session_id,directory_id,relative_path,path_key,leaf_name,leaf_key,"
      "volume_serial,file_id,parent_volume_serial,parent_file_id,created_ms,updated_ms,state,error) "
      "VALUES(?,?,?,?,?,?,zeroblob(8),zeroblob(16),zeroblob(8),zeroblob(16),100,100,2,?)")));
  }
  constexpr int kRows = 64;
  for (int index = 0; index < kRows; ++index)
  {
    const int kind = mixed ? index % 4 : 0;
    const QString leaf = QStringLiteral("leaf-%1.jpg").arg(index);
    QByteArray leafKey("LK\1", 3);
    leafKey.append(reinterpret_cast<const char*>(leaf.utf16()), leaf.size() * 2);
    insert.bindValue(0, target);
    insert.bindValue(1, directoryId);
    if (spool)
    {
      insert.bindValue(2, kind == 1 ? 1 : 0);
      insert.bindValue(3, kind == 1 ? leaf.toUtf8() : leafKey);
      insert.bindValue(4, kind == 1 ? QVariant(leaf) : QVariant{});
      insert.bindValue(5, kind == 1 ? QVariant{} : QVariant(leaf));
    }
    else
    {
      insert.bindValue(2, kind == 1 ? QVariant(leaf) : QVariant{});
      insert.bindValue(3, kind == 1 ? QVariant(leaf.toUtf8()) : QVariant{});
      insert.bindValue(4, kind == 1 ? QVariant{} : QVariant(leaf));
      insert.bindValue(5, kind == 1 ? QVariant{} : QVariant(leafKey));
      insert.bindValue(6, kind == 2 ? QString(4096, QChar('e')) : QStringLiteral(""));
    }
    QVERIFY2(insert.exec(), qPrintable(insert.lastError().text()));
    const qint64 id = spool ? 0 : insert.lastInsertId().toLongLong();
    insert.finish();
    if (!spool && kind == 3)
      QVERIFY(exec(database, QStringLiteral(
        "INSERT INTO scan_discovery_cloud_work(session_id,work_kind,work_id,file_id,"
        "scope_ordinal,directory_path_key,file_leaf_key,generation,physical_file_id,attempt_token) "
        "VALUES(%1,0,%2,%2,0,X'00',X'01',1,zeroblob(16),X'01')").arg(target).arg(id)));
  }
  const qint64 currentStateBefore = scalar(database, QStringLiteral(
    "SELECT state FROM scan_discovery_sessions WHERE id=%1").arg(current));
  QVERIFY(exec(database, QStringLiteral("PRAGMA wal_checkpoint(TRUNCATE)")));
  const auto walBytes = [&]() {
    return std::max<qint64>(0, QFileInfo(database.databaseName() + QStringLiteral("-wal")).size());
  };
  QString error;
  dedup::SupersededSessionGcContinuation continuation;
  qint64 compactRows = 0;
  qint64 conservativeRows = 0;
  bool sawLargerPage = false;
  for (int iteration = 0; iteration < 32; ++iteration)
  {
    const qint64 before = walBytes();
    const auto page = completed
      ? dedup::DurableScanState::pruneCompletedSessionPage(
          database, target, 32, &error, 0, &continuation)
      : dedup::DurableScanState::retireSupersededSessions(
          database, current, 32, &error, 0, &continuation);
    QVERIFY2(page.has_value(), qPrintable(error));
    QVERIFY(page->rowsRemoved <= 32);
    QVERIFY(page->projectedWalGrowthBytes <= dedup::kSupersededSessionGcWalBudgetBytes);
    QVERIFY(walBytes() - before <= dedup::kSupersededSessionGcWalBudgetBytes);
    QVERIFY(walBytes() <= dedup::kMaximumWalBytesBeforePassiveCheckpoint);
    compactRows += page->compactRowsRemoved;
    conservativeRows += page->conservativeRowsRemoved;
    sawLargerPage = sawLargerPage || page->compactRowsRemoved > 16;
    if (iteration == 0)
    {
      database.close();
      QVERIFY(database.open());
      QVERIFY(exec(database, QStringLiteral("PRAGMA foreign_keys=ON")));
      QVERIFY(exec(database, QStringLiteral("PRAGMA wal_autocheckpoint=0")));
      continuation = {};
    }
    if (scalar(database, QStringLiteral("SELECT COUNT(*) FROM %1 WHERE session_id=%2")
                         .arg(table).arg(target)) == 0)
      break;
  }
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM %1 WHERE session_id=%2")
                            .arg(table).arg(target)), qint64{0});
  QCOMPARE(compactRows, qint64{mixed ? kRows / 4 : kRows});
  QCOMPARE(conservativeRows, qint64{mixed ? kRows * 3 / 4 : 0});
  if (!mixed)
    QVERIFY(sawLargerPage);
  if (mixed)
    QCOMPARE(scalar(database, QStringLiteral(
      "SELECT COUNT(*) FROM scan_discovery_cloud_work WHERE session_id=%1 AND file_id IS NULL")
      .arg(target)), qint64{kRows / 4});
  QCOMPARE(scalar(database, QStringLiteral("SELECT state FROM scan_discovery_sessions WHERE id=%1")
                            .arg(current)), currentStateBefore);
}

void DurableScanStateTests::tenSupersededConfigurationsKeepOneResumableSession()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  QString error;
  qint64 currentSessionId = 0;
  for (int index = 0; index < 10; ++index)
  {
    const auto created =
      dedup::DurableScanState::createBaselineSession(database, supersededGcSeed(index), &error);
    QVERIFY2(created.has_value(), qPrintable(error));
    currentSessionId = created->id;
    if (index < 9)
    {
      QVERIFY(seedSupersededFrontier(database, currentSessionId, 1, false));
    }
  }
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_sessions WHERE state BETWEEN 0 AND 4")),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(DISTINCT configuration_digest) FROM scan_discovery_sessions "
        "WHERE state BETWEEN 0 AND 4")),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_gc_cursor WHERE phase=0")),
    qint64{9});

  int iterations = 0;
  bool moreRemaining = true;
  while (moreRemaining && iterations++ < 500)
  {
    const auto result = dedup::DurableScanState::retireSupersededSessions(
      database, currentSessionId, 2, &error);
    QVERIFY2(result.has_value(), qPrintable(error));
    QVERIFY(result->rowsRemoved <= 2);
    moreRemaining = result->moreRemaining;
  }
  QVERIFY(!moreRemaining);
  QVERIFY(iterations < 500);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_gc_cursor WHERE phase=10")),
    qint64{9});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_sessions WHERE state=6 AND error=''")),
    qint64{9});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool")),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files")),
    qint64{0});
}

void DurableScanStateTests::transactionAwareJournalPageRollsBackWithSiblingMutations()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  dedup::DiscoveryChange change;
  change.volumeKey = bytes(8, '\x22');
  // The checkpoint is the exclusive end of the page, so USN 10 is the
  // inclusive first record for a commit through cursor 11.
  change.usn = 10;
  change.reasonMask = 1;
  change.fileId = bytes(16, '\x61');
  change.parentFileId = bytes(16, '\x62');
  change.changeKind = 1;
  QString error;
  QVERIFY2(
    dedup::DurableScanState::enqueueJournalChanges(database, sessionId, {change}, &error),
    qPrintable(error));
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_volumes SET fence_usn = 11 WHERE session_id = %1")
      .arg(sessionId)));
  const qint64 queueId =
    scalar(database, QStringLiteral("SELECT id FROM scan_change_queue WHERE state = 0"));
  QVERIFY(queueId > 0);

  QVERIFY(database.transaction());
  QSqlQuery siblingMutation(database);
  siblingMutation.prepare(
    QStringLiteral("UPDATE scan_discovery_sessions SET error = 'uncommitted' WHERE id = ?"));
  siblingMutation.addBindValue(sessionId);
  QVERIFY2(siblingMutation.exec(), qPrintable(siblingMutation.lastError().text()));
  QVERIFY2(
    dedup::DurableScanState::commitJournalPage(
      database, sessionId, bytes(8, '\x22'), {queueId}, {}, 11, &error, false),
    qPrintable(error));
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT cursor_usn FROM scan_discovery_volumes")), qint64{11});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_change_queue WHERE state = 1")),
    qint64{1});

  QVERIFY(database.rollback());
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT cursor_usn FROM scan_discovery_volumes")), qint64{10});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_change_queue WHERE state = 0")),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_sessions WHERE error = 'uncommitted'")),
    qint64{0});
}

void DurableScanStateTests::fallbackRestartRetiresQueueWithoutAdvancingCursor()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QSqlQuery scope(database);
  scope.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_scopes("
    "session_id, scope_kind, ordinal, locator, path_key, root_volume_serial, "
    "root_file_id, volume_key, enabled) VALUES(?, 0, 0, 'C:/scope', ?, ?, ?, ?, 1)"));
  scope.addBindValue(sessionId);
  scope.addBindValue(bytes(4, '\x31'));
  scope.addBindValue(bytes(8, '\x33'));
  scope.addBindValue(bytes(16, '\x55'));
  scope.addBindValue(bytes(8, '\x22'));
  QVERIFY2(scope.exec(), qPrintable(scope.lastError().text()));

  dedup::DiscoveryChange change;
  change.volumeKey = bytes(8, '\x22');
  change.usn = 11;
  change.reasonMask = 1;
  change.fileId = bytes(16, '\x71');
  change.parentFileId = bytes(16, '\x72');
  change.changeKind = 4;
  QString error;
  QVERIFY2(
    dedup::DurableScanState::enqueueJournalChanges(database, sessionId, {change}, &error),
    qPrintable(error));
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_volumes SET fence_usn = 20 WHERE session_id = %1")
      .arg(sessionId)));

  QVERIFY2(
    dedup::DurableScanState::restartScope(
      database, sessionId, 0, 2, bytes(16, '\x75'), bytes(8, '\x22'), &error),
    qPrintable(error));
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_change_queue WHERE state = 0")),
    qint64{0});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_change_queue WHERE state = 2")),
    qint64{1});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT cursor_usn FROM scan_discovery_volumes")), qint64{10});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT fence_usn FROM scan_discovery_volumes")), qint64{10});
}

void DurableScanStateTests::subtreeRestartPreservesUnrelatedFrontierAndCursor()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET state = 3 WHERE session_id = %1 AND relative_path = ''")
      .arg(sessionId)));

  QSqlQuery scope(database);
  scope.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_scopes("
    "session_id, scope_kind, ordinal, locator, path_key, root_volume_serial, "
    "root_file_id, volume_key, enabled) VALUES(?, 0, 0, 'C:/scope', ?, ?, ?, ?, 1)"));
  scope.addBindValue(sessionId);
  scope.addBindValue(bytes(4, '\x31'));
  scope.addBindValue(bytes(8, '\x33'));
  scope.addBindValue(bytes(16, '\x55'));
  scope.addBindValue(bytes(8, '\x22'));
  QVERIFY2(scope.exec(), qPrintable(scope.lastError().text()));

  dedup::DiscoveryChange change;
  change.volumeKey = bytes(8, '\x22');
  change.usn = 11;
  change.fileId = bytes(16, '\x71');
  change.parentFileId = bytes(16, '\x72');
  change.changeKind = 4;
  QString error;
  QVERIFY2(
    dedup::DurableScanState::enqueueJournalChanges(database, sessionId, {change}, &error),
    qPrintable(error));
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_volumes SET fence_usn = 20 WHERE session_id = %1")
      .arg(sessionId)));

  QVERIFY2(
    dedup::DurableScanState::restartSubtree(
      database,
      sessionId,
      0,
      2,
      QStringLiteral("album/renamed"),
      bytes(8, '\x41'),
      bytes(16, '\x75'),
      bytes(8, '\x22'),
      &error),
    qPrintable(error));
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs")), qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs "
        "WHERE relative_path = 'album/renamed' AND state = 0")),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs "
        "WHERE relative_path = '' AND state = 3")),
    qint64{1});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT cursor_usn FROM scan_discovery_volumes")), qint64{10});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT fence_usn FROM scan_discovery_volumes")), qint64{10});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_change_queue WHERE state = 2")),
    qint64{1});
}

void DurableScanStateTests::completedJournalFrontierPrunesWithoutDroppingCheckpoint()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_dirs SET state = 3 WHERE session_id = %1")
      .arg(sessionId)));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_volumes SET journal_supported = 1, "
      "journal_id = X'0100000000000000', cursor_usn = 10, fence_usn = 10, state = 3 "
      "WHERE session_id = %1")
      .arg(sessionId)));
  QString error;
  QVERIFY2(
    dedup::DurableScanState::completeSession(database, sessionId, &error), qPrintable(error));

  bool more = true;
  QVERIFY2(
    dedup::DurableScanState::pruneCompletedFrontier(
      database, sessionId, 512, &more, &error),
    qPrintable(error));
  QVERIFY(!more);
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs")), qint64{0});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT cursor_usn FROM scan_discovery_volumes")), qint64{10});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT fence_usn FROM scan_discovery_volumes")), qint64{10});
}

void DurableScanStateTests::pendingFileCapStopsNewDirectoryLeases()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const qint64 directoryId = scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
  QVERIFY(directoryId > 0);

  QSqlQuery fill(database);
  const QString sql = QStringLiteral(
    "WITH digit(value) AS ("
    "VALUES(0),(1),(2),(3),(4),(5),(6),(7),(8),(9),(10),(11),(12),(13),(14),(15)"
    "), numbers(value) AS ("
    "SELECT a.value + 16*b.value + 256*c.value + 4096*d.value "
    "FROM digit a CROSS JOIN digit b CROSS JOIN digit c CROSS JOIN digit d"
    ") "
    "INSERT INTO scan_discovery_files("
    "session_id,directory_id,relative_path,path_key,volume_serial,file_id,"
    "media_type,state,created_ms,updated_ms) "
    "SELECT ?, ?, printf('f-%05x.jpg',value), CAST(printf('%05x',value) AS BLOB),"
    "?, zeroblob(16),1,0,100,100 FROM numbers");
  QVERIFY2(fill.prepare(sql), qPrintable(fill.lastError().text()));
  fill.addBindValue(sessionId);
  fill.addBindValue(directoryId);
  fill.addBindValue(bytes(8, '\x33'));
  QVERIFY2(fill.exec(), qPrintable(fill.lastError().text()));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE session_id = %1")
        .arg(sessionId)),
    dedup::kMaximumPendingDiscoveryFiles);

  // Keep a durable prefetch lead well beyond the old 131,072-row guard.  The
  // spool is deliberately outside the active cap; storage/WAL admission, not
  // an arbitrary row-count ceiling, is what must provide backpressure.
  QSqlQuery fillSpool(database);
  const QString spoolSql = QStringLiteral(
    "WITH digit(value) AS ("
    "VALUES(0),(1),(2),(3),(4),(5),(6),(7),(8),(9),(10),(11),(12),(13),(14),(15)"
    "), numbers(value) AS ("
    "SELECT a.value + 16*b.value + 256*c.value + 4096*d.value "
    "FROM digit a CROSS JOIN digit b CROSS JOIN digit c CROSS JOIN digit d"
    "), doubled(value) AS (SELECT value FROM numbers UNION ALL SELECT value + 65536 FROM numbers) "
    "INSERT INTO scan_discovery_file_spool("
    "session_id,directory_id,entry_kind,entry_key,relative_path,volume_serial,file_id,parent_volume_serial,"
    "parent_file_id,media_type,size_bytes,file_created_ms,file_modified_ms,file_accessed_ms,"
    "attributes,created_ms,updated_ms) "
    "SELECT ?, ?, 1, CAST(printf('spool-%06x',value) AS BLOB), printf('spool-%06x.jpg',value),"
    "?, zeroblob(16), zeroblob(8), zeroblob(16), 1, 0, 0, 0, 0, 0, 100, 100 FROM doubled");
  QVERIFY2(fillSpool.prepare(spoolSql), qPrintable(fillSpool.lastError().text()));
  fillSpool.addBindValue(sessionId);
  fillSpool.addBindValue(directoryId);
  fillSpool.addBindValue(bytes(8, '\x33'));
  QVERIFY2(fillSpool.exec(), qPrintable(fillSpool.lastError().text()));
  QSqlQuery extraSpool(database);
  QVERIFY(extraSpool.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_file_spool("
    "session_id,directory_id,entry_kind,entry_key,relative_path,volume_serial,file_id,parent_volume_serial,"
    "parent_file_id,media_type,created_ms,updated_ms) VALUES(?,?,1,?,?,?,?,?,?,1,100,100)")));
  extraSpool.addBindValue(sessionId);
  extraSpool.addBindValue(directoryId);
  extraSpool.addBindValue(QByteArrayLiteral("spool-020000"));
  extraSpool.addBindValue(QStringLiteral("spool-020000.jpg"));
  extraSpool.addBindValue(bytes(8, '\x33'));
  extraSpool.addBindValue(bytes(16, '\x63'));
  extraSpool.addBindValue(bytes(8, '\x33'));
  extraSpool.addBindValue(bytes(16, '\x55'));
  QVERIFY2(extraSpool.exec(), qPrintable(extraSpool.lastError().text()));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool WHERE session_id=%1")
        .arg(sessionId)),
    qint64{131073});

  QString error;
  const auto counts = dedup::DurableScanState::activeCandidateCounts(database, sessionId, &error);
  QVERIFY2(counts.has_value(), qPrintable(error));
  QCOMPARE(counts->pending, dedup::kMaximumPendingDiscoveryFiles);
  QCOMPARE(counts->leased, qint64{0});
  QCOMPARE(counts->total(), dedup::kMaximumPendingDiscoveryFiles);
  bool activeCapacityReached = false;
  const auto lease =
    dedup::DurableScanState::leaseNextDirectory(
      database, sessionId, bytes(16, '\x7a'), &error, &activeCapacityReached);
  QVERIFY(!lease.has_value());
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QVERIFY(activeCapacityReached);
  QCOMPARE(scalar(database, QStringLiteral("SELECT state FROM scan_discovery_dirs")), qint64{0});

  // Prefetch discovery is allowed to continue into the durable spool while
  // the in-memory validation queue is full. Storage/WAL admission remains at
  // the writer boundary; a fixed candidate-count lead would keep the plan in
  // "counting" until validation drained the active queue.
  activeCapacityReached = false;
  const auto prefetched = dedup::DurableScanState::leaseNextDirectory(
    database,
    sessionId,
    bytes(16, '\x7b'),
    &error,
    &activeCapacityReached,
    true);
  QVERIFY2(prefetched.has_value(), qPrintable(error));
  QVERIFY(!activeCapacityReached);
  QCOMPARE(prefetched->id, directoryId);
  QCOMPARE(scalar(database, QStringLiteral("SELECT state FROM scan_discovery_dirs")), qint64{1});
}

void DurableScanStateTests::activeCandidateCountsExcludeSpoolAndDeferredVolumes()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const qint64 directoryId = scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
  QVERIFY(directoryId > 0);
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_dirs SET state=2,pending_file_jobs=2")));

  QSqlQuery files(database);
  QVERIFY(files.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files("
    "session_id,directory_id,relative_path,path_key,volume_serial,file_id,media_type,state,"
    "created_ms,updated_ms) VALUES(?,?,?,?,?,?,1,?,100,100)")));
  const std::array<int, 3> activeStates{0, 0, 1};
  for (std::size_t index = 0; index < activeStates.size(); ++index)
  {
    const int state = activeStates.at(index);
    files.bindValue(0, sessionId);
    files.bindValue(1, directoryId);
    files.bindValue(2, QStringLiteral("active-%1.jpg").arg(index));
    files.bindValue(3, QByteArrayLiteral("active-") + QByteArray::number(index));
    files.bindValue(4, bytes(8, '\x33'));
    files.bindValue(5, bytes(16, static_cast<char>('\x60' + index)));
    files.bindValue(6, state);
    QVERIFY2(files.exec(), qPrintable(files.lastError().text()));
  }
  QSqlQuery spool(database);
  QVERIFY(spool.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_file_spool("
    "session_id,directory_id,entry_kind,entry_key,relative_path,volume_serial,file_id,parent_volume_serial,"
    "parent_file_id,media_type,created_ms,updated_ms) "
    "VALUES(?,?,1,?,?,?,?,?,?,1,100,100)")));
  for (int index = 0; index < 2; ++index)
  {
    spool.bindValue(0, sessionId);
    spool.bindValue(1, directoryId);
    spool.bindValue(2, QByteArrayLiteral("spool-") + QByteArray::number(index));
    spool.bindValue(3, QStringLiteral("spool-%1.jpg").arg(index));
    spool.bindValue(4, bytes(8, '\x33'));
    spool.bindValue(5, bytes(16, static_cast<char>('\x70' + index)));
    spool.bindValue(6, bytes(8, '\x33'));
    spool.bindValue(7, bytes(16, '\x55'));
    QVERIFY2(spool.exec(), qPrintable(spool.lastError().text()));
  }

  QString error;
  const auto active = dedup::DurableScanState::activeCandidateCounts(database, sessionId, &error);
  QVERIFY2(active.has_value(), qPrintable(error));
  QCOMPARE(active->pending, qint64{2});
  QCOMPARE(active->leased, qint64{1});
  QCOMPARE(active->total(), qint64{3});

  // A rolling Head may own all three active rows while discovery has already
  // published additional overflow rows. First preserve the separate
  // 2-pending/1-leased counter assertion above, then model the real Head lease
  // before asking the successor proof to find spool work.
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_files SET state=1 WHERE session_id=%1 AND state=0")
      .arg(sessionId)));
  const auto successor = dedup::DurableScanState::successorWork(
    database, sessionId, &error);
  QVERIFY2(successor.has_value(), qPrintable(error));
  QCOMPARE(successor->activePending, qint64{0});
  QCOMPARE(successor->activeLeased, qint64{3});
  QVERIFY(successor->privateSpool);
  QVERIFY(successor->hasWorkBeyondSealedHead(3));

  QSqlQuery successorPlan(database);
  QVERIFY(successorPlan.prepare(QStringLiteral(
    "EXPLAIN QUERY PLAN SELECT EXISTS(SELECT 1 FROM scan_discovery_file_spool "
    "WHERE session_id=? LIMIT 1)")));
  successorPlan.addBindValue(sessionId);
  QVERIFY2(successorPlan.exec(), qPrintable(successorPlan.lastError().text()));
  QStringList successorPlanDetails;
  while (successorPlan.next())
  {
    successorPlanDetails.push_back(successorPlan.value(3).toString());
  }
  const QString successorPlanText = successorPlanDetails.join(QStringLiteral(" | "));
  QVERIFY2(
    successorPlanText.contains(QStringLiteral("PRIMARY KEY")),
    qPrintable(successorPlanText));
  QVERIFY2(
    !successorPlanText.contains(QStringLiteral("SCAN scan_discovery_file_spool"), Qt::CaseInsensitive),
    qPrintable(successorPlanText));

  // Once the overflow is drained, the same three active rows are exactly the
  // sealed Head prefix and must not admit a successor. A later durable
  // publication changes the maintained counter and immediately reopens the
  // proof without relying on the stale progress snapshot.
  QVERIFY(exec(
    database,
    QStringLiteral("DELETE FROM scan_discovery_file_spool WHERE session_id=%1")
      .arg(sessionId)));
  const auto sealedOnly = dedup::DurableScanState::successorWork(
    database, sessionId, &error);
  QVERIFY2(sealedOnly.has_value(), qPrintable(error));
  QVERIFY(!sealedOnly->privateSpool);
  QVERIFY(!sealedOnly->hasWorkBeyondSealedHead(3));

  QSqlQuery lateFile(database);
  QVERIFY(lateFile.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files("
    "session_id,directory_id,relative_path,path_key,volume_serial,file_id,media_type,state,"
    "created_ms,updated_ms) VALUES(?,?,?,?,?,?,1,0,100,100)")));
  lateFile.addBindValue(sessionId);
  lateFile.addBindValue(directoryId);
  lateFile.addBindValue(QStringLiteral("published-after-snapshot.jpg"));
  lateFile.addBindValue(QByteArrayLiteral("published-after-snapshot"));
  lateFile.addBindValue(bytes(8, '\x33'));
  lateFile.addBindValue(bytes(16, '\x80'));
  QVERIFY2(lateFile.exec(), qPrintable(lateFile.lastError().text()));
  const auto reopened = dedup::DurableScanState::successorWork(
    database, sessionId, &error);
  QVERIFY2(reopened.has_value(), qPrintable(error));
  QVERIFY(reopened->hasWorkBeyondSealedHead(3));

  QVERIFY(exec(
    database,
    QStringLiteral(
      "INSERT INTO scan_discovery_volume_deferrals("
      "session_id,volume_key,reason,is_deferred,deferred_ms,updated_ms) "
      "VALUES(%1,X'2222222222222222','fixture',1,100,100)")
      .arg(sessionId)));
  const auto deferred = dedup::DurableScanState::activeCandidateCounts(database, sessionId, &error);
  QVERIFY2(deferred.has_value(), qPrintable(error));
  QCOMPARE(deferred->pending, qint64{0});
  QCOMPARE(deferred->leased, qint64{0});
  QCOMPARE(deferred->total(), qint64{0});
}

void DurableScanStateTests::successorWorkReturnsUnavailableForMissingOrStaleCounterMarker()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QString error;
  const auto missing = dedup::DurableScanState::successorWork(database, sessionId, &error);
  QVERIFY(!missing.has_value());
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM sqlite_schema WHERE name IN "
        "('scan_discovery_active_volume_counts',"
        "'scan_discovery_active_volume_count_state')")),
    qint64{0});

  // A stale marker must remain an unavailable proof.  In particular it must
  // not lazily seed counters from the complete frontier while a rolling Head
  // is deciding whether it may admit its next slot.
  QVERIFY(seedSuccessorCounterState(database, sessionId, 1));
  error.clear();
  const auto stale = dedup::DurableScanState::successorWork(database, sessionId, &error);
  QVERIFY(!stale.has_value());
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_active_volume_counts WHERE session_id=%1")
        .arg(sessionId)),
    qint64{0});
}

void DurableScanStateTests::successorWorkIgnoresSpoolOnDeferredVolume()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const qint64 directoryId = scalar(
    database, QStringLiteral("SELECT id FROM scan_discovery_dirs WHERE session_id=%1").arg(sessionId));
  QVERIFY(directoryId > 0);
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET state=2,pending_file_jobs=1 WHERE id=%1")
      .arg(directoryId)));
  QVERIFY(seedSuccessorCounterState(database, sessionId));

  QSqlQuery deferred(database);
  QVERIFY(deferred.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_volume_deferrals("
    "session_id,volume_key,reason,is_deferred,deferred_ms,updated_ms) "
    "VALUES(?,?,?,1,100,100)")));
  deferred.addBindValue(sessionId);
  deferred.addBindValue(bytes(8, '\x22'));
  deferred.addBindValue(QStringLiteral("slow volume"));
  QVERIFY2(deferred.exec(), qPrintable(deferred.lastError().text()));
  QVERIFY(insertSuccessorSpoolRow(
    database,
    sessionId,
    directoryId,
    QStringLiteral("deferred-only.jpg"),
    QByteArrayLiteral("deferred-only")));

  QString error;
  const auto successor = dedup::DurableScanState::successorWork(database, sessionId, &error);
  QVERIFY2(successor.has_value(), qPrintable(error));
  QCOMPARE(successor->activePending, qint64{0});
  QCOMPARE(successor->activeLeased, qint64{0});
  QVERIFY(!successor->privateSpool);
  QVERIFY(!successor->hasWorkBeyondSealedHead(0));
  QVERIFY2(error.isEmpty(), qPrintable(error));
}

void DurableScanStateTests::successorWorkReturnsUnknownAfterDeferredSpoolPrefix()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const qint64 deferredDirectoryId = scalar(
    database, QStringLiteral("SELECT id FROM scan_discovery_dirs WHERE session_id=%1").arg(sessionId));
  QVERIFY(deferredDirectoryId > 0);
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET state=2,pending_file_jobs=1 WHERE id=%1")
      .arg(deferredDirectoryId)));
  const qint64 eligibleDirectoryId = seedSuccessorVolumeAndDirectory(
    database,
    sessionId,
    1,
    bytes(8, '\x23'),
    bytes(8, '\x34'),
    bytes(8, '\x45'),
    bytes(16, '\x56'));
  QVERIFY(eligibleDirectoryId > 0);
  QVERIFY(seedSuccessorCounterState(database, sessionId));

  QSqlQuery deferred(database);
  QVERIFY(deferred.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_volume_deferrals("
    "session_id,volume_key,reason,is_deferred,deferred_ms,updated_ms) "
    "VALUES(?,?,?,1,100,100)")));
  deferred.addBindValue(sessionId);
  deferred.addBindValue(bytes(8, '\x22'));
  deferred.addBindValue(QStringLiteral("slow volume"));
  QVERIFY2(deferred.exec(), qPrintable(deferred.lastError().text()));

  // The bounded successor probe examines 257 rows.  Keep every row in that
  // prefix on the deferred volume and place an eligible row immediately after
  // it; the result must be unknown rather than a false negative/positive.
  for (int index = 0; index < 257; ++index)
  {
    QVERIFY(insertSuccessorSpoolRow(
      database,
      sessionId,
      deferredDirectoryId,
      QStringLiteral("deferred-%1.jpg").arg(index),
      QByteArrayLiteral("deferred-") + QByteArray::number(index)));
  }
  QVERIFY(insertSuccessorSpoolRow(
    database,
    sessionId,
    eligibleDirectoryId,
    QStringLiteral("eligible-after-prefix.jpg"),
    QByteArrayLiteral("eligible-after-prefix")));

  QString error;
  const auto successor = dedup::DurableScanState::successorWork(database, sessionId, &error);
  QVERIFY(!successor.has_value());
  QVERIFY2(error.isEmpty(), qPrintable(error));
}

void DurableScanStateTests::successorWorkShortCircuitsSpoolWhenEligiblePendingExists()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const qint64 deferredDirectoryId = scalar(
    database, QStringLiteral("SELECT id FROM scan_discovery_dirs WHERE session_id=%1").arg(sessionId));
  QVERIFY(deferredDirectoryId > 0);
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET state=2,pending_file_jobs=1 WHERE id=%1")
      .arg(deferredDirectoryId)));
  const QByteArray eligibleVolumeKey = bytes(8, '\x23');
  const qint64 eligibleDirectoryId = seedSuccessorVolumeAndDirectory(
    database,
    sessionId,
    1,
    eligibleVolumeKey,
    bytes(8, '\x34'),
    bytes(8, '\x45'),
    bytes(16, '\x56'));
  QVERIFY(eligibleDirectoryId > 0);
  QVERIFY(seedSuccessorCounterState(database, sessionId));
  QVERIFY(seedSuccessorCounterRow(database, sessionId, eligibleVolumeKey, 1));

  QSqlQuery deferred(database);
  QVERIFY(deferred.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_volume_deferrals("
    "session_id,volume_key,reason,is_deferred,deferred_ms,updated_ms) "
    "VALUES(?,?,?,1,100,100)")));
  deferred.addBindValue(sessionId);
  deferred.addBindValue(bytes(8, '\x22'));
  deferred.addBindValue(QStringLiteral("slow volume"));
  QVERIFY2(deferred.exec(), qPrintable(deferred.lastError().text()));
  for (int index = 0; index < 257; ++index)
  {
    QVERIFY(insertSuccessorSpoolRow(
      database,
      sessionId,
      deferredDirectoryId,
      QStringLiteral("deferred-%1.jpg").arg(index),
      QByteArrayLiteral("deferred-") + QByteArray::number(index)));
  }
  QVERIFY(insertSuccessorSpoolRow(
    database,
    sessionId,
    eligibleDirectoryId,
    QStringLiteral("eligible-after-prefix.jpg"),
    QByteArrayLiteral("eligible-after-prefix")));

  QString error;
  const auto successor = dedup::DurableScanState::successorWork(database, sessionId, &error);
  QVERIFY2(successor.has_value(), qPrintable(error));
  QCOMPARE(successor->activePending, qint64{1});
  QCOMPARE(successor->activeLeased, qint64{0});
  QVERIFY(!successor->privateSpool);
  QVERIFY(successor->hasWorkBeyondSealedHead(1));
  QVERIFY2(error.isEmpty(), qPrintable(error));
}

void DurableScanStateTests::candidateMembershipCheckIsIdempotentAndTransactional()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  // Model a freshly created session whose membership ledger is authoritative
  // for the current generation.  Legacy sessions deliberately retain the
  // unknown validity bit until a new baseline establishes that proof.
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_sessions SET unique_checked_count=0,"
      "unique_checked_count_valid=1 WHERE id=%1")
      .arg(sessionId)));
  const QVector<QByteArray> keys{
    QByteArrayLiteral("membership-check-a"),
    QByteArrayLiteral("membership-check-b"),
    QByteArrayLiteral("membership-check-c"),
  };
  QString error;
  qint64 inserted = 0;
  QVERIFY2(
    dedup::DurableScanState::registerDiscoveryCandidatePathKeys(
      database, sessionId, keys, &inserted, &error),
    qPrintable(error));
  QCOMPARE(inserted, qint64{3});
  const auto identity = journalCandidateIdentityForTest();

  qint64 delta = -1;
  QVERIFY2(
    dedup::DurableScanState::markCandidateMembershipsCheckedInTransaction(
      database,
      sessionId,
      identity,
      {keys.at(0), keys.at(1)},
      &delta,
      &error),
    qPrintable(error));
  QCOMPARE(delta, qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership "
        "WHERE session_id=%1 AND checked_generation=1")
        .arg(sessionId)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT unique_checked_count FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{2});

  // Replaying a completed validation boundary is a no-op.
  delta = -1;
  QVERIFY2(
    dedup::DurableScanState::markCandidateMembershipsCheckedInTransaction(
      database, sessionId, identity, {keys.at(0), keys.at(1)}, &delta, &error),
    qPrintable(error));
  QCOMPARE(delta, qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT unique_checked_count FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{2});

  // An outer transaction can compose the marker with a larger publication;
  // rolling that boundary back must roll back both marker and counter.
  QVERIFY(database.transaction());
  delta = -1;
  QVERIFY2(
    dedup::DurableScanState::markCandidateMembershipsCheckedInTransaction(
      database, sessionId, identity, {keys.at(2)}, &delta, &error, false),
    qPrintable(error));
  QCOMPARE(delta, qint64{1});
  QVERIFY(database.rollback());
  QCOMPARE(checkedGenerationForKey(database, sessionId, keys.at(2)), qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT unique_checked_count FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{2});

  delta = -1;
  QVERIFY2(
    dedup::DurableScanState::markCandidateMembershipsCheckedInTransaction(
      database, sessionId, identity, {keys.at(2)}, &delta, &error),
    qPrintable(error));
  QCOMPARE(delta, qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT unique_checked_count FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{3});

  auto staleIdentity = identity;
  staleIdentity.generation = 2;
  error.clear();
  QVERIFY(!dedup::DurableScanState::markCandidateMembershipsCheckedInTransaction(
    database, sessionId, staleIdentity, {keys.at(0)}, &delta, &error));
  QVERIFY(!error.isEmpty());
}

void DurableScanStateTests::
  finishFileCandidatesSinglePassMembershipEnforcesOwnershipIdempotencyAndStaleIdentity()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  const qint64 dirId = scalar(
    database,
    QStringLiteral("SELECT id FROM scan_discovery_dirs WHERE session_id=%1 ORDER BY id LIMIT 1")
      .arg(sessionId));
  QVERIFY(dirId > 0);
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_dirs SET state=2,pending_file_jobs=4 WHERE id=%1")
      .arg(dirId)));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_sessions SET unique_checked_count=0,"
      "unique_checked_count_valid=1 WHERE id=%1")
      .arg(sessionId)));

  const QByteArray zKey1 =
    dedup::binaryPathKeyForDatabase(QStringView(QStringLiteral("C:/scope/z_dir/f1.jpg"))).value();
  const QByteArray aKey1 =
    dedup::binaryPathKeyForDatabase(QStringView(QStringLiteral("C:/scope/a_dir/f2.jpg"))).value();
  const QByteArray zKey2 =
    dedup::binaryPathKeyForDatabase(QStringView(QStringLiteral("C:/scope/z_dir/f3.jpg"))).value();
  const QByteArray aKey2 =
    dedup::binaryPathKeyForDatabase(QStringView(QStringLiteral("C:/scope/a_dir/f4.jpg"))).value();
  QVERIFY(aKey1 < zKey1);

  // Register z_dir first so prefix_id(z_dir) < prefix_id(a_dir), inverting
  // B-tree PK order relative to pathKey lexicographical order.
  QString error;
  qint64 inserted = 0;
  QVERIFY2(
    dedup::DurableScanState::registerDiscoveryCandidatePathKeys(
      database, sessionId, {zKey1}, &inserted, &error),
    qPrintable(error));
  QCOMPARE(inserted, qint64{1});
  QVERIFY2(
    dedup::DurableScanState::registerDiscoveryCandidatePathKeys(
      database, sessionId, {aKey1, zKey2, aKey2}, &inserted, &error),
    qPrintable(error));
  QCOMPARE(inserted, qint64{3});

  const auto zParts = dedup::DurableScanState::compactMembershipKeyParts(zKey1);
  const auto aParts = dedup::DurableScanState::compactMembershipKeyParts(aKey1);
  QSqlQuery prefixLookup(database);
  QVERIFY(prefixLookup.prepare(QStringLiteral(
    "SELECT id FROM scan_discovery_membership_prefixes WHERE session_id=? AND dir_key=?")));
  prefixLookup.bindValue(0, sessionId);
  prefixLookup.bindValue(1, zParts.dirKey);
  QVERIFY(prefixLookup.exec() && prefixLookup.next());
  const qint64 zPrefixId = prefixLookup.value(0).toLongLong();
  prefixLookup.bindValue(1, aParts.dirKey);
  QVERIFY(prefixLookup.exec() && prefixLookup.next());
  const qint64 aPrefixId = prefixLookup.value(0).toLongLong();
  prefixLookup.finish();
  QVERIFY(zPrefixId > 0 && aPrefixId > zPrefixId);

  const auto insertFile = [&](const QByteArray& pathKey, const QString& relPath, const char idByte) -> qint64 {
    QSqlQuery ins(database);
    if (!ins.prepare(QStringLiteral(
          "INSERT INTO scan_discovery_files("
          "session_id,directory_id,relative_path,path_key,volume_serial,file_id,"
          "parent_volume_serial,parent_file_id,media_type,state,created_ms,updated_ms) "
          "VALUES(?,?,?,?,?,?,?,?,1,0,100,100)")))
    {
      return -1;
    }
    ins.addBindValue(sessionId);
    ins.addBindValue(dirId);
    ins.addBindValue(relPath);
    ins.addBindValue(pathKey);
    ins.addBindValue(bytes(8, '\x33'));
    ins.addBindValue(bytes(16, idByte));
    ins.addBindValue(bytes(8, '\x33'));
    ins.addBindValue(bytes(16, '\x55'));
    if (!ins.exec())
    {
      return -1;
    }
    return ins.lastInsertId().toLongLong();
  };
  // Insert aKey1 before zKey1 so leasing 2 picks both in reverse PK order.
  const qint64 idA1 = insertFile(aKey1, QStringLiteral("a_dir/f2.jpg"), '\x41');
  const qint64 idZ1 = insertFile(zKey1, QStringLiteral("z_dir/f1.jpg"), '\x42');
  const qint64 idZ2 = insertFile(zKey2, QStringLiteral("z_dir/f3.jpg"), '\x43');
  const qint64 idA2 = insertFile(aKey2, QStringLiteral("a_dir/f4.jpg"), '\x44');
  QVERIFY(idA1 > 0 && idZ1 > 0 && idZ2 > 0 && idA2 > 0);

  QVERIFY(exec(
    database,
    QStringLiteral(
      "CREATE TEMP TABLE test_membership_update_log("
      "seq INTEGER PRIMARY KEY AUTOINCREMENT, prefix_id INTEGER NOT NULL, leaf_hash BLOB NOT NULL)")));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "CREATE TEMP TRIGGER test_log_membership_updates "
      "AFTER UPDATE ON scan_discovery_candidate_membership "
      "BEGIN INSERT INTO test_membership_update_log(prefix_id,leaf_hash) "
      "VALUES(NEW.prefix_id,NEW.leaf_hash); END")));

  const auto leasedFirst =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 2, &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(leasedFirst.size(), 2);

  dedup::CandidateMembershipCheckDelta receipt;
  QVERIFY2(
    dedup::DurableScanState::finishFileCandidates(
      database, sessionId, {idA1, idZ1}, {}, {}, &error, true, nullptr, &receipt),
    qPrintable(error));
  QCOMPARE(receipt.newlyChecked, qint64{2});
  QCOMPARE(receipt.uniqueCheckedCount, qint64{2});
  QCOMPARE(checkedGenerationForKey(database, sessionId, zKey1), qint64{1});
  QCOMPARE(checkedGenerationForKey(database, sessionId, aKey1), qint64{1});

  QVector<std::pair<qint64, QByteArray>> updateOrder;
  {
    QSqlQuery logQuery(database);
    QVERIFY(logQuery.exec(QStringLiteral(
      "SELECT prefix_id,leaf_hash FROM temp.test_membership_update_log ORDER BY seq")));
    while (logQuery.next())
    {
      updateOrder.push_back({logQuery.value(0).toLongLong(), logQuery.value(1).toByteArray()});
    }
  }
  QCOMPARE(updateOrder.size(), 2);
  QCOMPARE(updateOrder.at(0).first, zPrefixId);
  QCOMPARE(updateOrder.at(1).first, aPrefixId);

  // Idempotent completion when membership row is already checked.
  const auto z2Parts = dedup::DurableScanState::compactMembershipKeyParts(zKey2);
  {
    QSqlQuery premark(database);
    QVERIFY(premark.prepare(QStringLiteral(
      "UPDATE scan_discovery_candidate_membership SET checked_generation=1 "
      "WHERE session_id=? AND prefix_id=? AND leaf_hash=?")));
    premark.addBindValue(sessionId);
    premark.addBindValue(zPrefixId);
    premark.addBindValue(z2Parts.leafHash);
    QVERIFY(premark.exec());
  }
  const auto leasedThird =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 1, &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(leasedThird.size(), 1);
  QCOMPARE(leasedThird.constFirst().id, idZ2);

  receipt = {};
  QVERIFY2(
    dedup::DurableScanState::finishFileCandidates(
      database, sessionId, {idZ2}, {}, {}, &error, true, nullptr, &receipt),
    qPrintable(error));
  QCOMPARE(receipt.newlyChecked, qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT unique_checked_count FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{2});

  // Stale plan identity must still fail closed even when every key is already checked.
  auto staleIdentity = journalCandidateIdentityForTest();
  staleIdentity.authorizationEpoch += 1;
  qint64 staleDelta = -1;
  error.clear();
  QVERIFY(!dedup::DurableScanState::markCandidateMembershipsCheckedInTransaction(
    database, sessionId, staleIdentity, {zKey1}, &staleDelta, &error));
  QVERIFY(!error.isEmpty());

  // Missing ownership under unique_checked_count_valid=1 must fail closed with exact error.
  const auto a2Parts = dedup::DurableScanState::compactMembershipKeyParts(aKey2);
  {
    QSqlQuery dropRow(database);
    QVERIFY(dropRow.prepare(QStringLiteral(
      "DELETE FROM scan_discovery_candidate_membership "
      "WHERE session_id=? AND prefix_id=? AND leaf_hash=?")));
    dropRow.addBindValue(sessionId);
    dropRow.addBindValue(aPrefixId);
    dropRow.addBindValue(a2Parts.leafHash);
    QVERIFY(dropRow.exec());
  }
  error.clear();
  const auto leasedFourth =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 1, &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(leasedFourth.size(), 1);
  QCOMPARE(leasedFourth.constFirst().id, idA2);

  error.clear();
  QVERIFY(!dedup::DurableScanState::finishFileCandidates(
    database, sessionId, {idA2}, {}, {}, &error));
  QCOMPARE(error, QStringLiteral("A completed file job is missing current membership ownership."));
}

void DurableScanStateTests::
  promoteDeferredFileCandidatesSeedsUninitializedSpoolCountersAndRebindsCloudWork()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QSqlQuery dirInfo(database);
  QVERIFY(dirInfo.prepare(QStringLiteral(
    "SELECT id,scope_ordinal,relative_path_key FROM scan_discovery_dirs "
    "WHERE session_id=? ORDER BY id LIMIT 1")));
  dirInfo.addBindValue(sessionId);
  QVERIFY(dirInfo.exec() && dirInfo.next());
  const qint64 dirId = dirInfo.value(0).toLongLong();
  const int scopeOrdinal = dirInfo.value(1).toInt();
  const QByteArray dirPathKey = dirInfo.value(2).toByteArray();
  dirInfo.finish();
  QVERIFY(dirId > 0);

  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_dirs SET state=2,pending_file_jobs=3 WHERE id=%1")
      .arg(dirId)));

  // Add a second volume with zero spool rows to exercise NULL -> 0 LEFT JOIN.
  {
    QSqlQuery addVol(database);
    QVERIFY(addVol.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_volumes("
      "session_id,volume_key,volume_serial,journal_supported,journal_id,"
      "baseline_usn,cursor_usn,fence_usn,state) VALUES(?,?,?,1,?,10,10,0,0)")));
    addVol.addBindValue(sessionId);
    addVol.addBindValue(bytes(8, '\x99'));
    addVol.addBindValue(bytes(8, '\x98'));
    addVol.addBindValue(bytes(8, '\x97'));
    QVERIFY2(addVol.exec(), qPrintable(addVol.lastError().text()));
  }

  // Initialize spool counter tables first, then deliberately reset initialized=0
  // and clear counts to model a pre-initialization / legacy session entering promotion.
  QString error;
  const auto initialSpool = dedup::DurableScanState::spooledCandidateCount(database, sessionId, &error);
  QVERIFY2(initialSpool.has_value(), qPrintable(error));
  QCOMPARE(*initialSpool, qint64{0});
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_spool_volume_count_state SET initialized=0 WHERE session_id=%1")
      .arg(sessionId)));
  QVERIFY(exec(
    database,
    QStringLiteral("DELETE FROM scan_discovery_spool_volume_counts WHERE session_id=%1")
      .arg(sessionId)));

  const QByteArray cloudSpoolKey =
    dedup::binaryPathKeyForDatabase(QStringView(QStringLiteral("C:/scope/cloud-spooled.jpg"))).value();
  const QByteArray normalSpoolKey1 =
    dedup::binaryPathKeyForDatabase(QStringView(QStringLiteral("C:/scope/normal-spooled-1.jpg"))).value();
  const QByteArray normalSpoolKey2 =
    dedup::binaryPathKeyForDatabase(QStringView(QStringLiteral("C:/scope/normal-spooled-2.jpg"))).value();
  const QByteArray cloudPhysicalId = bytes(16, '\x61');

  const auto insertSpool = [&](const QByteArray& key, const QString& relPath, const QByteArray& physId) {
    QSqlQuery ins(database);
    QVERIFY2(
      ins.prepare(QStringLiteral(
        "INSERT INTO scan_discovery_file_spool("
        "session_id,directory_id,entry_kind,entry_key,relative_path,volume_serial,file_id,"
        "parent_volume_serial,parent_file_id,media_type,created_ms,updated_ms) "
        "VALUES(?,?,1,?,?,?,?,?,?,1,100,100)")),
      qPrintable(ins.lastError().text()));
    ins.addBindValue(sessionId);
    ins.addBindValue(dirId);
    ins.addBindValue(key);
    ins.addBindValue(relPath);
    ins.addBindValue(bytes(8, '\x33'));
    ins.addBindValue(physId);
    ins.addBindValue(bytes(8, '\x33'));
    ins.addBindValue(bytes(16, '\x55'));
    QVERIFY2(ins.exec(), qPrintable(ins.lastError().text()));
  };
  insertSpool(cloudSpoolKey, QStringLiteral("cloud-spooled.jpg"), cloudPhysicalId);
  insertSpool(normalSpoolKey1, QStringLiteral("normal-spooled-1.jpg"), bytes(16, '\x62'));
  insertSpool(normalSpoolKey2, QStringLiteral("normal-spooled-2.jpg"), bytes(16, '\x63'));

  // Insert an orphaned cloud-work row targeting the spooled cloud file.
  {
    QSqlQuery insCloud(database);
    QVERIFY2(
      insCloud.prepare(QStringLiteral(
        "INSERT INTO scan_discovery_cloud_work("
        "session_id,work_kind,work_id,file_id,directory_id,scope_ordinal,directory_path_key,"
        "file_path_key,file_leaf_key,generation,physical_file_id,attempt_token,retry_count,"
        "next_retry_ms,rediscovery_required,reason) "
        "VALUES(?,0,999999,NULL,NULL,?,?,?,NULL,1,?,?,0,0,0,'cloud')")),
      qPrintable(insCloud.lastError().text()));
    insCloud.addBindValue(sessionId);
    insCloud.addBindValue(scopeOrdinal);
    insCloud.addBindValue(dirPathKey);
    insCloud.addBindValue(cloudSpoolKey);
    insCloud.addBindValue(cloudPhysicalId);
    insCloud.addBindValue(bytes(16, '\x77'));
    QVERIFY2(insCloud.exec(), qPrintable(insCloud.lastError().text()));
  }

  // Lease with desiredActiveCount=4 (> 0 active): triggers promotion -> seeds
  // scan_discovery_spool_volume_counts (initialized=1), promotes all 3 rows,
  // and post-promotion rebindCloudWorkInTransaction rebinds the cloud work row.
  error.clear();
  const auto leasedFirst =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 1, &error, 4);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(leasedFirst.size(), 1);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT initialized FROM scan_discovery_spool_volume_count_state WHERE session_id=%1")
        .arg(sessionId)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool WHERE session_id=%1")
        .arg(sessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COALESCE(SUM(spooled_count),0) FROM scan_discovery_spool_volume_counts "
        "WHERE session_id=%1")
        .arg(sessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_cloud_work "
        "WHERE session_id=%1 AND work_kind=0 AND file_id IS NOT NULL")
        .arg(sessionId)),
    qint64{1});

  // Subsequent lease when active count >= desiredActiveCount (belowPromotionTarget == false)
  // must skip promotion and second rebind cleanly and still lease remaining active work.
  error.clear();
  const auto leasedSecond =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 1, &error, 1);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(leasedSecond.size(), 1);
}

void DurableScanStateTests::activeCandidateCountersTrackPostInitializationTransitions()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const qint64 directoryId = scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
  QVERIFY(directoryId > 0);
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_dirs SET state=2")));

  const auto insertFile = [&](const int state, const char idByte, const QString& name) {
    QSqlQuery file(database);
    file.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_files("
      "session_id,directory_id,relative_path,path_key,volume_serial,file_id,media_type,state,"
      "created_ms,updated_ms) VALUES(?,?,?,?,?,?,1,?,100,100)"));
    file.addBindValue(sessionId);
    file.addBindValue(directoryId);
    file.addBindValue(name);
    file.addBindValue(name.toUtf8());
    file.addBindValue(bytes(8, '\x33'));
    file.addBindValue(bytes(16, idByte));
    file.addBindValue(state);
    return file.exec() ? file.lastInsertId().toLongLong() : qint64{0};
  };

  const qint64 firstId = insertFile(0, '\x61', QStringLiteral("first.jpg"));
  QVERIFY(firstId > 0);
  QString error;
  auto counts = dedup::DurableScanState::activeCandidateCounts(database, sessionId, &error);
  QVERIFY2(counts.has_value(), qPrintable(error));
  QCOMPARE(counts->pending, qint64{1});
  QCOMPARE(counts->leased, qint64{0});

  const qint64 secondId = insertFile(0, '\x62', QStringLiteral("second.jpg"));
  QVERIFY(secondId > 0);
  counts = dedup::DurableScanState::activeCandidateCounts(database, sessionId, &error);
  QVERIFY2(counts.has_value(), qPrintable(error));
  QCOMPARE(counts->pending, qint64{2});
  QCOMPARE(counts->leased, qint64{0});

  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_files SET state=1 WHERE id=%1").arg(firstId)));
  counts = dedup::DurableScanState::activeCandidateCounts(database, sessionId, &error);
  QVERIFY2(counts.has_value(), qPrintable(error));
  QCOMPARE(counts->pending, qint64{1});
  QCOMPARE(counts->leased, qint64{1});

  QVERIFY(exec(
    database,
    QStringLiteral("DELETE FROM scan_discovery_files WHERE id=%1").arg(secondId)));
  counts = dedup::DurableScanState::activeCandidateCounts(database, sessionId, &error);
  QVERIFY2(counts.has_value(), qPrintable(error));
  QCOMPARE(counts->pending, qint64{0});
  QCOMPARE(counts->leased, qint64{1});

  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_files SET state=2 WHERE id=%1").arg(firstId)));
  counts = dedup::DurableScanState::activeCandidateCounts(database, sessionId, &error);
  QVERIFY2(counts.has_value(), qPrintable(error));
  QCOMPARE(counts->total(), qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT pending_count+leased_count FROM scan_discovery_active_volume_counts "
        "WHERE session_id=%1").arg(sessionId)),
    qint64{0});
}

void DurableScanStateTests::activeCandidateCountersSurviveDirectoryCascadeOnSharedVolume()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const qint64 firstDirectoryId = scalar(
    database,
    QStringLiteral(
      "SELECT id FROM scan_discovery_dirs WHERE session_id=%1 ORDER BY id LIMIT 1").arg(sessionId));
  QVERIFY(firstDirectoryId > 0);
  const QByteArray sharedVolume = bytes(8, '\x22');

  QSqlQuery secondDirectory(database);
  QVERIFY(secondDirectory.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs(session_id,scope_ordinal,generation,relative_path,"
    "relative_path_key,volume_key,directory_file_id,state) VALUES(?,0,1,?, ?, ?, ?, 0)")));
  secondDirectory.addBindValue(sessionId);
  secondDirectory.addBindValue(QStringLiteral("second"));
  secondDirectory.addBindValue(bytes(6, '\x02'));
  secondDirectory.addBindValue(sharedVolume);
  secondDirectory.addBindValue(bytes(16, '\x56'));
  QVERIFY2(secondDirectory.exec(), qPrintable(secondDirectory.lastError().text()));
  const qint64 secondDirectoryId = secondDirectory.lastInsertId().toLongLong();
  QVERIFY(secondDirectoryId > firstDirectoryId);
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET state=2 WHERE id IN(%1,%2)")
      .arg(firstDirectoryId)
      .arg(secondDirectoryId)));

  const auto insertFile = [&](const qint64 directoryId, const int state, const char idByte) {
    QSqlQuery file(database);
    QVERIFY(file.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_files(session_id,directory_id,relative_path,path_key,"
      "volume_serial,file_id,media_type,state,created_ms,updated_ms) "
      "VALUES(?,?,?,?,?,?,1,?,100,100)")));
    file.addBindValue(sessionId);
    file.addBindValue(directoryId);
    file.addBindValue(QStringLiteral("shared-%1.jpg").arg(static_cast<int>(idByte)));
    file.addBindValue(QByteArrayLiteral("shared-") + QByteArray(1, idByte));
    file.addBindValue(sharedVolume);
    file.addBindValue(bytes(16, idByte));
    file.addBindValue(state);
    QVERIFY2(file.exec(), qPrintable(file.lastError().text()));
  };
  insertFile(firstDirectoryId, 0, '\x61');
  insertFile(firstDirectoryId, 1, '\x62');
  insertFile(secondDirectoryId, 0, '\x63');

  QString error;
  const auto beforeDelete = dedup::DurableScanState::activeCandidateCounts(
    database, sessionId, &error);
  QVERIFY2(beforeDelete.has_value(), qPrintable(error));
  QCOMPARE(beforeDelete->pending, qint64{2});
  QCOMPARE(beforeDelete->leased, qint64{1});

  // Deleting directories directly exercises the FK cascade path used by
  // fallback recovery.  Both rows share one volume, so the counter must lose
  // exactly the files owned by each directory, not stop after the first one.
  QVERIFY(exec(
    database,
    QStringLiteral(
      "DELETE FROM scan_discovery_dirs WHERE id IN(%1,%2)")
      .arg(firstDirectoryId)
      .arg(secondDirectoryId)));
  const auto afterDelete = dedup::DurableScanState::activeCandidateCounts(
    database, sessionId, &error);
  QVERIFY2(afterDelete.has_value(), qPrintable(error));
  QCOMPARE(afterDelete->total(), qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT trigger_revision FROM scan_discovery_active_volume_count_state "
        "WHERE session_id=%1")
        .arg(sessionId)),
    qint64{2});
}

void DurableScanStateTests::preparedLeaseTargetAccountsForHeadAndSpool()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const qint64 directoryId =
    scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
  QVERIFY(directoryId > 0);

  // A rolling Head slot already owns its full 4,096-row prefix.  The
  // successor target must account for that prefix as well as the durable
  // spool; using only the Head-sized target would otherwise decide that no
  // promotion is necessary and return an empty Prepared slot.
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET state=2,pending_file_jobs=8192 WHERE id=%1")
      .arg(directoryId)));
  QVERIFY2(
    exec(
      database,
      QStringLiteral(
        "WITH digit(value) AS ("
        "VALUES(0),(1),(2),(3),(4),(5),(6),(7),(8),(9),(10),(11),(12),(13),(14),(15)"
        "), numbers(value) AS ("
        "SELECT a.value+16*b.value+256*c.value+4096*d.value "
        "FROM digit AS a CROSS JOIN digit AS b CROSS JOIN digit AS c CROSS JOIN digit AS d"
        ") INSERT INTO scan_discovery_files("
        "session_id,directory_id,relative_path,path_key,volume_serial,file_id,"
        "media_type,state,created_ms,updated_ms) "
        "SELECT %1,%2,printf('head-%04x.jpg',value),"
        "CAST(printf('head-%04x',value) AS BLOB),"
        "X'3333333333333333',CAST(printf('%08x%08x',value,0) AS BLOB),1,1,100,100 "
        "FROM numbers WHERE value<4096")
        .arg(sessionId)
        .arg(directoryId)),
    "Failed to seed the Head lease prefix.");
  QVERIFY2(
    exec(
      database,
      QStringLiteral(
        "WITH digit(value) AS ("
        "VALUES(0),(1),(2),(3),(4),(5),(6),(7),(8),(9),(10),(11),(12),(13),(14),(15)"
        "), numbers(value) AS ("
        "SELECT a.value+16*b.value+256*c.value+4096*d.value "
        "FROM digit AS a CROSS JOIN digit AS b CROSS JOIN digit AS c CROSS JOIN digit AS d"
        ") INSERT INTO scan_discovery_file_spool("
        "session_id,directory_id,entry_kind,entry_key,relative_path,volume_serial,file_id,"
        "parent_volume_serial,parent_file_id,media_type,created_ms,updated_ms) "
        "SELECT %1,%2,1,CAST(printf('prepared-%04x',value) AS BLOB),"
        "printf('prepared-%04x.jpg',value),"
        "X'3333333333333333',CAST(printf('%08x%08x',value+4096,0) AS BLOB),"
        "X'3333333333333333',zeroblob(16),1,100,100 FROM numbers WHERE value<4096")
        .arg(sessionId)
        .arg(directoryId)),
    "Failed to seed the Prepared successor spool.");

  QString error;
  const auto initialCounts = dedup::DurableScanState::activeCandidateCounts(
    database, sessionId, &error);
  QVERIFY2(initialCounts.has_value(), qPrintable(error));
  QCOMPARE(initialCounts->pending, qint64{0});
  QCOMPARE(initialCounts->leased, qint64{4096});
  QCOMPARE(initialCounts->total(), qint64{4096});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool WHERE session_id=%1")
        .arg(sessionId)),
    qint64{4096});

  // The old Head-only target must not consume or promote successor rows.
  QVector<dedup::DiscoveryFileCandidate> emptySuccessor =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 256, &error, 4096);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QVERIFY(emptySuccessor.isEmpty());
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool WHERE session_id=%1")
        .arg(sessionId)),
    qint64{4096});

  // The combined two-slot target promotes the bounded spool page and returns
  // a real Prepared prefix without disturbing Head's leases.
  error.clear();
  const QVector<dedup::DiscoveryFileCandidate> prepared =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 256, &error, 8192);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(prepared.size(), 256);
  const qint64 headMaxId = scalar(
    database,
    QStringLiteral(
      "SELECT MAX(id) FROM scan_discovery_files WHERE session_id=%1 "
      "AND relative_path LIKE 'head-%%' ")
      .arg(sessionId));
  QVERIFY(headMaxId > 0);
  qint64 previousId = headMaxId;
  for (const dedup::DiscoveryFileCandidate& candidate : prepared)
  {
    QVERIFY(candidate.id > previousId);
    QVERIFY(candidate.relativePath.startsWith(QStringLiteral("prepared-")));
    previousId = candidate.id;
  }
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool WHERE session_id=%1")
        .arg(sessionId)),
    qint64{0});
  const auto promotedCounts = dedup::DurableScanState::activeCandidateCounts(
    database, sessionId, &error);
  QVERIFY2(promotedCounts.has_value(), qPrintable(error));
  QCOMPARE(promotedCounts->pending, qint64{3840});
  QCOMPARE(promotedCounts->leased, qint64{4352});
  QCOMPARE(promotedCounts->total(), qint64{8192});
  QVERIFY(promotedCounts->total() <= dedup::kMaximumPendingDiscoveryFiles);

  // Returning exactly the Prepared IDs is the cancellation/restart boundary:
  // Head remains leased, while the returned prefix becomes resumable pending
  // work and can be leased again without duplication.
  QVector<qint64> preparedIds;
  preparedIds.reserve(prepared.size());
  for (const dedup::DiscoveryFileCandidate& candidate : prepared)
  {
    QVERIFY(!preparedIds.contains(candidate.id));
    preparedIds.push_back(candidate.id);
  }
  error.clear();
  QVERIFY2(
    dedup::DurableScanState::returnLeasedFileJobs(
      database, sessionId, preparedIds, &error),
    qPrintable(error));
  const auto returnedCounts = dedup::DurableScanState::activeCandidateCounts(
    database, sessionId, &error);
  QVERIFY2(returnedCounts.has_value(), qPrintable(error));
  QCOMPARE(returnedCounts->pending, qint64{4096});
  QCOMPARE(returnedCounts->leased, qint64{4096});
  QCOMPARE(returnedCounts->total(), qint64{8192});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1 AND state=1")
        .arg(sessionId)),
    qint64{4096});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1 AND state=0")
        .arg(sessionId)),
    qint64{4096});
}

void DurableScanStateTests::leaseMaterializesOnlySelectedCandidatesAcrossVolumes()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  constexpr int kCandidatesPerVolume = 40;
  constexpr int kLeaseLimit = 10;
  const std::array<QByteArray, 3> volumeKeys = {
    bytes(8, '\x22'), bytes(8, '\x23'), bytes(8, '\x24')};
  const std::array<QByteArray, 3> volumeSerials = {
    bytes(8, '\x33'), bytes(8, '\x34'), bytes(8, '\x35')};
  constexpr int kVolumeCount = 3;
  std::array<qint64, 3> directoryIds = {
    scalar(
      database,
      QStringLiteral("SELECT id FROM scan_discovery_dirs WHERE session_id=%1")
        .arg(sessionId)),
    qint64{0},
    qint64{0}};
  QVERIFY(directoryIds.at(0) > 0);
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_dirs SET state=2,pending_file_jobs=%1 WHERE id=%2")
      .arg(kCandidatesPerVolume)
      .arg(directoryIds.at(0))));

  QSqlQuery volume(database);
  QVERIFY(volume.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_volumes(session_id,volume_key,volume_serial,"
    "journal_supported,journal_id,baseline_usn,cursor_usn,fence_usn,state) "
    "VALUES(?,?,?,1,?,10,10,0,0)")));
  QSqlQuery scope(database);
  QVERIFY(scope.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_scopes(session_id,scope_kind,ordinal,locator,path_key,"
    "root_volume_serial,root_file_id,volume_key,enabled) VALUES(?,0,?,?,?,?,?,?,1)")));
  QSqlQuery directory(database);
  QVERIFY(directory.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs(session_id,scope_ordinal,generation,relative_path,"
    "relative_path_key,volume_key,directory_file_id,state,pending_file_jobs) "
    "VALUES(?,?,1,'',?,?,?,2,?)")));
  for (int volumeIndex = 1; volumeIndex < kVolumeCount; ++volumeIndex)
  {
    volume.bindValue(0, sessionId);
    volume.bindValue(1, volumeKeys.at(volumeIndex));
    volume.bindValue(2, volumeSerials.at(volumeIndex));
    volume.bindValue(3, QByteArray(8, static_cast<char>(0x44 + volumeIndex)));
    QVERIFY2(volume.exec(), qPrintable(volume.lastError().text()));
    volume.finish();

    scope.bindValue(0, sessionId);
    scope.bindValue(1, volumeIndex);
    scope.bindValue(
      2,
      QStringLiteral("%1:/lease-materialization")
        .arg(QChar(static_cast<ushort>('D' + volumeIndex))));
    scope.bindValue(3, QByteArray("lease-scope-") + QByteArray::number(volumeIndex));
    scope.bindValue(4, volumeSerials.at(volumeIndex));
    scope.bindValue(5, bytes(16, static_cast<char>(0x55 + volumeIndex)));
    scope.bindValue(6, volumeKeys.at(volumeIndex));
    QVERIFY2(scope.exec(), qPrintable(scope.lastError().text()));
    scope.finish();

    directory.bindValue(0, sessionId);
    directory.bindValue(1, volumeIndex);
    directory.bindValue(2, QByteArray(1, static_cast<char>(volumeIndex)));
    directory.bindValue(3, volumeKeys.at(volumeIndex));
    directory.bindValue(4, bytes(16, static_cast<char>(0x55 + volumeIndex)));
    directory.bindValue(5, kCandidatesPerVolume);
    QVERIFY2(directory.exec(), qPrintable(directory.lastError().text()));
    directoryIds[volumeIndex] = directory.lastInsertId().toLongLong();
    QVERIFY(directoryIds.at(volumeIndex) > 0);
    directory.finish();
  }

  QSqlQuery file(database);
  QVERIFY(file.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files(session_id,directory_id,relative_path,path_key,"
    "volume_serial,file_id,media_type,state,created_ms,updated_ms) "
    "VALUES(?,?,?,?,?,?,1,0,100,100)")));
  for (int volumeIndex = 0; volumeIndex < kVolumeCount; ++volumeIndex)
  {
    for (int fileIndex = 0; fileIndex < kCandidatesPerVolume; ++fileIndex)
    {
      file.bindValue(0, sessionId);
      file.bindValue(1, directoryIds.at(volumeIndex));
      file.bindValue(
        2,
        QStringLiteral("lane-%1-%2.dat").arg(volumeIndex).arg(fileIndex, 2, 10, QChar('0')));
      file.bindValue(
        3,
        QStringLiteral("lease-volume-%1-file-%2")
          .arg(volumeIndex)
          .arg(fileIndex)
          .toUtf8());
      file.bindValue(4, volumeSerials.at(volumeIndex));
      file.bindValue(
        5,
        bytes(16, static_cast<char>(0x60 + volumeIndex * 16 + fileIndex)));
      QVERIFY2(file.exec(), qPrintable(file.lastError().text()));
      file.finish();
    }
  }

  // This row is inside volume 2's bounded source page but outside the first
  // globally fair lease.  Its compact identity is intentionally malformed:
  // the optimized path must not hydrate or reject it until that row is
  // actually selected, while the later selection must still fail closed.
  QSqlQuery malformed(database);
  QVERIFY(malformed.prepare(QStringLiteral(
    "UPDATE scan_discovery_files SET leaf_name=?,leaf_key=? "
    "WHERE session_id=? AND relative_path=?")));
  malformed.addBindValue(QStringLiteral("malformed-unselected.jpg"));
  malformed.addBindValue(QByteArrayLiteral("not-the-leaf-key"));
  malformed.addBindValue(sessionId);
  malformed.addBindValue(QStringLiteral("lane-2-07.dat"));
  QVERIFY2(malformed.exec(), qPrintable(malformed.lastError().text()));
  QCOMPARE(malformed.numRowsAffected(), 1);

  QString error;
  const auto initialCounts = dedup::DurableScanState::activeCandidateCounts(
    database, sessionId, &error);
  QVERIFY2(initialCounts.has_value(), qPrintable(error));
  QCOMPARE(initialCounts->pending, qint64{3 * kCandidatesPerVolume});
  QCOMPARE(initialCounts->leased, qint64{0});

  error.clear();
  const QVector<dedup::DiscoveryFileCandidate> leased =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, kLeaseLimit, &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(leased.size(), kLeaseLimit);

  // Each source lane has more candidates than the requested lease.  The
  // result must still be a deterministic round-robin prefix, while only the
  // selected ten rows can be hydrated and transitioned to state=1.
  QHash<QByteArray, int> laneOffsets;
  QSet<qint64> leasedIds;
  for (int index = 0; index < leased.size(); ++index)
  {
    const int expectedLane = index % kVolumeCount;
    const QByteArray expectedVolume = volumeKeys.at(expectedLane);
    QCOMPARE(leased.at(index).volumeKey, expectedVolume);
    const int laneOffset = laneOffsets.value(expectedVolume);
    QCOMPARE(
      leased.at(index).relativePath,
      QStringLiteral("lane-%1-%2.dat")
        .arg(expectedLane)
        .arg(laneOffset, 2, 10, QChar('0')));
    QVERIFY(leased.at(index).id > 0);
    QVERIFY(!leasedIds.contains(leased.at(index).id));
    leasedIds.insert(leased.at(index).id);
    laneOffsets[expectedVolume] = laneOffset + 1;
  }
  QCOMPARE(laneOffsets.value(volumeKeys.at(0)), 4);
  QCOMPARE(laneOffsets.value(volumeKeys.at(1)), 3);
  QCOMPARE(laneOffsets.value(volumeKeys.at(2)), 3);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT state FROM scan_discovery_files WHERE session_id=%1 "
        "AND relative_path='lane-2-07.dat'")
        .arg(sessionId)),
    qint64{0});

  // The hydration shape must seek the selected integer primary keys first;
  // it must not turn the bounded selected-ID set back into a frontier scan.
  QSqlQuery hydrationPlan(database);
  QVERIFY(hydrationPlan.prepare(QStringLiteral(
    "EXPLAIN QUERY PLAN SELECT file.id,file.directory_id,file.relative_path,file.path_key,"
    "file.leaf_name,file.leaf_key,file.volume_serial,file.file_id,file.parent_volume_serial,"
    "file.parent_file_id,file.media_type,file.size_bytes,file.file_created_ms,"
    "file.file_modified_ms,file.file_accessed_ms,file.attributes,directory.scope_ordinal,"
    "directory.volume_key,directory.relative_path,scope.locator "
    "FROM scan_discovery_files AS file NOT INDEXED "
    "CROSS JOIN scan_discovery_dirs AS directory "
    "LEFT JOIN scan_discovery_scopes AS scope "
    "ON scope.session_id=file.session_id AND scope.scope_kind=0 "
    "AND scope.ordinal=directory.scope_ordinal "
    "WHERE file.session_id=? AND file.state=0 AND directory.session_id=file.session_id "
    "AND directory.id=file.directory_id AND file.id IN (?,?,?,?,?,?,?,?,?,?)")));
  hydrationPlan.bindValue(0, sessionId);
  for (int index = 0; index < kLeaseLimit; ++index)
  {
    hydrationPlan.bindValue(index + 1, leased.at(index).id);
  }
  QVERIFY2(hydrationPlan.exec(), qPrintable(hydrationPlan.lastError().text()));
  QStringList hydrationPlanDetails;
  while (hydrationPlan.next())
  {
    hydrationPlanDetails.push_back(hydrationPlan.value(3).toString());
  }
  const QString hydrationExplain = hydrationPlanDetails.join(QStringLiteral(" | "));
  QVERIFY2(
    hydrationExplain.contains(QStringLiteral("SEARCH file USING INTEGER PRIMARY KEY"),
                              Qt::CaseInsensitive),
    qPrintable(hydrationExplain));
  QVERIFY2(
    !hydrationExplain.contains(QStringLiteral("SCAN scan_discovery_files"), Qt::CaseInsensitive),
    qPrintable(hydrationExplain));
  QVERIFY2(
    !hydrationExplain.contains(QStringLiteral("TEMP B-TREE"), Qt::CaseInsensitive),
    qPrintable(hydrationExplain));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1 AND state=1")
        .arg(sessionId)),
    qint64{kLeaseLimit});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1 AND state=0")
        .arg(sessionId)),
    qint64{3 * kCandidatesPerVolume - kLeaseLimit});

  const auto beforeRetry = dedup::DurableScanState::activeCandidateCounts(
    database, sessionId, &error);
  QVERIFY2(beforeRetry.has_value(), qPrintable(error));
  const std::array<qint64, 3> admissionBeforeRetry = {4, 3, 3};
  for (int volumeIndex = 0; volumeIndex < kVolumeCount; ++volumeIndex)
  {
    const QString volumeHex = QString::fromLatin1(volumeKeys.at(volumeIndex).toHex());
    QCOMPARE(
      scalar(
        database,
        QStringLiteral(
          "SELECT file_lease_count FROM scan_discovery_volume_admission "
          "WHERE session_id=%1 AND volume_key=X'%2'")
          .arg(sessionId)
          .arg(volumeHex)),
      admissionBeforeRetry.at(volumeIndex));
  }

  // Selecting the malformed row is still a hard failure.  The transaction
  // must roll back the whole attempted batch, preserving the already leased
  // prefix and all per-volume admission counters.
  error.clear();
  const QVector<dedup::DiscoveryFileCandidate> rejected =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 256, &error);
  QVERIFY(rejected.isEmpty());
  QVERIFY2(error.contains(QStringLiteral("invalid leaf"), Qt::CaseInsensitive), qPrintable(error));
  const auto afterRetry = dedup::DurableScanState::activeCandidateCounts(
    database, sessionId, &error);
  QVERIFY2(afterRetry.has_value(), qPrintable(error));
  QCOMPARE(afterRetry->pending, beforeRetry->pending);
  QCOMPARE(afterRetry->leased, beforeRetry->leased);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT state FROM scan_discovery_files WHERE session_id=%1 "
        "AND relative_path='lane-2-07.dat'")
        .arg(sessionId)),
    qint64{0});
  for (int volumeIndex = 0; volumeIndex < kVolumeCount; ++volumeIndex)
  {
    const QString volumeHex = QString::fromLatin1(volumeKeys.at(volumeIndex).toHex());
    QCOMPARE(
      scalar(
        database,
        QStringLiteral(
          "SELECT file_lease_count FROM scan_discovery_volume_admission "
          "WHERE session_id=%1 AND volume_key=X'%2'")
          .arg(sessionId)
          .arg(volumeHex)),
      admissionBeforeRetry.at(volumeIndex));
  }
}

void DurableScanStateTests::deferredFilesPromoteWithoutExceedingPendingCap()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const qint64 directoryId = scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
  QVERIFY(directoryId > 0);
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_dirs SET state = 2 WHERE id = %1").arg(directoryId)));

  QSqlQuery fill(database);
  const QString sql = QStringLiteral(
    "WITH digit(value) AS ("
    "VALUES(0),(1),(2),(3),(4),(5),(6),(7),(8),(9),(10),(11),(12),(13),(14),(15)"
    "), numbers(value) AS ("
    "SELECT a.value + 16*b.value + 256*c.value + 4096*d.value "
    "FROM digit a CROSS JOIN digit b CROSS JOIN digit c CROSS JOIN digit d"
    ") "
    "INSERT INTO scan_discovery_file_spool("
    "session_id,directory_id,entry_kind,entry_key,relative_path,volume_serial,file_id,"
    "parent_volume_serial,parent_file_id,media_type,created_ms,updated_ms) "
    "SELECT ?, ?, 1, CAST(printf('deferred-%05x',value) AS BLOB), "
    "printf('deferred-%05x.jpg',value), ?, zeroblob(16), ?, ?, 1, 100, 100 "
    "FROM numbers "
    "UNION ALL SELECT ?, ?, 1, CAST('deferred-extra' AS BLOB), 'deferred-extra.jpg', "
    "?, zeroblob(16), ?, ?, 1, 100, 100");
  QVERIFY2(fill.prepare(sql), qPrintable(fill.lastError().text()));
  for (const bool extra : {false, true})
  {
    Q_UNUSED(extra);
    fill.addBindValue(sessionId);
    fill.addBindValue(directoryId);
    fill.addBindValue(bytes(8, '\x33'));
    fill.addBindValue(bytes(8, '\x33'));
    fill.addBindValue(bytes(16, '\x73'));
  }
  QVERIFY2(fill.exec(), qPrintable(fill.lastError().text()));
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_dirs SET pending_file_jobs=%1 WHERE id=%2")
      .arg(dedup::kMaximumPendingDiscoveryFiles + 1)
      .arg(directoryId)));
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool")),
    dedup::kMaximumPendingDiscoveryFiles + 1);

  QString error;
  const QVector<dedup::DiscoveryFileCandidate> leased =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 256, &error);
  QCOMPARE(leased.size(), 256);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_files WHERE state IN (0, 1)")),
    dedup::kDiscoverySpoolPromotionBatchSize);
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool")),
    dedup::kMaximumPendingDiscoveryFiles + 1 - dedup::kDiscoverySpoolPromotionBatchSize);

  QVector<qint64> accepted;
  accepted.reserve(leased.size());
  for (const dedup::DiscoveryFileCandidate& file : leased)
  {
    accepted.push_back(file.id);
  }
  QVERIFY2(
    dedup::DurableScanState::finishFileCandidates(
      database, sessionId, accepted, {}, {}, &error),
    qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_files WHERE state IN (0, 1)")),
    dedup::kDiscoverySpoolPromotionBatchSize - 256);
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool")),
    dedup::kMaximumPendingDiscoveryFiles + 1 - dedup::kDiscoverySpoolPromotionBatchSize);
}

void DurableScanStateTests::deferredPromotionUsesVolumeIndexedDirectorySeekPlan()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  const qint64 denseDirectoryId =
    scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
  QVERIFY(denseDirectoryId > 0);

  // The sparse target is deliberately inserted after the large volume's
  // spool.  A plan that starts with spool(session_id,id) must walk all of the
  // dense rows before it can discover this one-row volume.
  QVERIFY(exec(
    database,
    QStringLiteral(
      "INSERT INTO scan_discovery_volumes(session_id,volume_key,volume_serial,"
      "journal_supported,journal_id,baseline_usn,cursor_usn,fence_usn,state) "
      "VALUES(%1,X'9999999999999999',X'AAAAAAAAAAAAAAAA',1,X'BBBBBBBBBBBBBBBB',"
      "10,10,0,0)")
      .arg(sessionId)));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "INSERT INTO scan_discovery_scopes(session_id,scope_kind,ordinal,locator,path_key,"
      "root_volume_serial,root_file_id,volume_key,enabled) VALUES(%1,0,1,'D:/sparse',"
      "X'31',X'AAAAAAAAAAAAAAAA',X'56565656565656565656565656565656',"
      "X'9999999999999999',1)")
      .arg(sessionId)));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "INSERT INTO scan_discovery_dirs(session_id,scope_ordinal,generation,relative_path,"
      "relative_path_key,volume_key,directory_file_id,state) VALUES(%1,1,1,'',X'32',"
      "X'9999999999999999',X'57575757575757575757575757575757',0)")
      .arg(sessionId)));
  const qint64 sparseDirectoryId = scalar(
    database,
    QStringLiteral(
      "SELECT id FROM scan_discovery_dirs WHERE session_id=%1 AND scope_ordinal=1")
      .arg(sessionId));
  QVERIFY(sparseDirectoryId > denseDirectoryId);

  QSqlQuery dense(database);
  QVERIFY(dense.prepare(QStringLiteral(
    "WITH digit(value) AS ("
    "VALUES(0),(1),(2),(3),(4),(5),(6),(7),(8),(9),(10),(11),(12),(13),(14),(15)"
    "), numbers(value) AS ("
    "SELECT a.value+16*b.value+256*c.value+4096*d.value "
    "FROM digit AS a CROSS JOIN digit AS b CROSS JOIN digit AS c CROSS JOIN digit AS d"
    ") INSERT INTO scan_discovery_file_spool("
    "session_id,directory_id,entry_kind,entry_key,relative_path,volume_serial,file_id,"
    "parent_volume_serial,parent_file_id,media_type,created_ms,updated_ms) "
    "SELECT ?,?,1,CAST(printf('dense-path-%05x',value) AS BLOB),"
    "printf('dense-%05x.jpg',value),?,zeroblob(16),?,?,1,100,100 "
    "FROM numbers WHERE value<60000")));
  dense.addBindValue(sessionId);
  dense.addBindValue(denseDirectoryId);
  dense.addBindValue(bytes(8, '\x33'));
  dense.addBindValue(bytes(8, '\x33'));
  dense.addBindValue(bytes(16, '\x55'));
  QVERIFY2(dense.exec(), qPrintable(dense.lastError().text()));

  QSqlQuery sparse(database);
  QVERIFY(sparse.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_file_spool("
    "session_id,directory_id,entry_kind,entry_key,relative_path,volume_serial,file_id,"
    "parent_volume_serial,parent_file_id,media_type,created_ms,updated_ms) "
    "VALUES(?,?,1,?,?,?,?,?,?,1,100,100)")));
  sparse.addBindValue(sessionId);
  sparse.addBindValue(sparseDirectoryId);
  sparse.addBindValue(QByteArrayLiteral("sparse-path"));
  sparse.addBindValue(QStringLiteral("sparse.jpg"));
  sparse.addBindValue(bytes(8, '\xAA'));
  sparse.addBindValue(bytes(16, '\x66'));
  sparse.addBindValue(bytes(8, '\xAA'));
  sparse.addBindValue(bytes(16, '\x57'));
  QVERIFY2(sparse.exec(), qPrintable(sparse.lastError().text()));
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool")),
    qint64{60001});
  // Production enumeration maintains this counter when the directory boundary
  // is published.  Keep the hand-seeded recovery rows faithful to that
  // invariant so the lease query can use its sparse pending-directory index.
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET pending_file_jobs=CASE id "
      "WHEN %1 THEN 60000 WHEN %2 THEN 1 ELSE pending_file_jobs END")
      .arg(denseDirectoryId)
      .arg(sparseDirectoryId)));

  const auto explain = [&](const QString& sql) {
    QSqlQuery query(database);
    QStringList details;
    if (!query.exec(QStringLiteral("EXPLAIN QUERY PLAN ") + sql))
    {
      return QStringLiteral("ERROR: ") + query.lastError().text();
    }
    while (query.next())
    {
      details.push_back(query.value(3).toString());
    }
    return details.join(QStringLiteral(" | "));
  };
  const QString targetVolume = QStringLiteral("X'9999999999999999'");
  QString counterError;
  QVERIFY2(
    dedup::DurableScanState::activeCandidateCounts(database, sessionId, &counterError)
      .has_value(),
    qPrintable(counterError));
  const QString volumeStatePlan = explain(
    QStringLiteral(
      "SELECT volume.volume_key,"
      "COALESCE(counts.pending_count,0),COALESCE(counts.leased_count,0),"
      "EXISTS(SELECT 1 FROM scan_discovery_dirs AS spool_directory "
      "CROSS JOIN scan_discovery_file_spool AS spool "
      "WHERE spool_directory.session_id=volume.session_id "
      "AND spool_directory.volume_key=volume.volume_key "
      "AND spool.session_id=spool_directory.session_id "
      "AND spool.directory_id=spool_directory.id LIMIT 1) "
      "FROM scan_discovery_volumes AS volume "
      "LEFT JOIN scan_discovery_active_volume_counts AS counts "
      "ON counts.session_id=volume.session_id AND counts.volume_key=volume.volume_key "
      "WHERE volume.session_id=%1 ORDER BY volume.volume_key")
      .arg(sessionId));
  QVERIFY2(!volumeStatePlan.startsWith(QStringLiteral("ERROR:")), qPrintable(volumeStatePlan));
  QVERIFY2(
    volumeStatePlan.contains(QStringLiteral("PRIMARY KEY")),
    qPrintable(volumeStatePlan));
  QVERIFY2(
    !volumeStatePlan.contains(QStringLiteral("SCAN scan_discovery_file_spool"), Qt::CaseInsensitive),
    qPrintable(volumeStatePlan));
  QVERIFY2(
    !volumeStatePlan.contains(QStringLiteral("TEMP B-TREE"), Qt::CaseInsensitive),
    qPrintable(volumeStatePlan));

  const QString promotionPlan = explain(
    QStringLiteral(
      "SELECT spool.session_id,spool.directory_id,spool.entry_kind,spool.entry_key "
      "FROM scan_discovery_dirs AS directory "
      "INDEXED BY idx_scan_discovery_dirs_volume_spool_promotable "
      "CROSS JOIN scan_discovery_file_spool AS spool "
      "WHERE directory.session_id=%1 AND directory.volume_key=%2 "
      "AND (directory.state=1 OR (directory.state IN (0,2) "
      "AND directory.pending_file_jobs>0)) "
      "AND spool.session_id=directory.session_id AND spool.directory_id=directory.id "
      "ORDER BY directory.state,directory.id,spool.entry_kind,spool.entry_key LIMIT 2048")
      .arg(sessionId)
      .arg(targetVolume));
  QVERIFY2(!promotionPlan.startsWith(QStringLiteral("ERROR:")), qPrintable(promotionPlan));
  QVERIFY2(
    promotionPlan.contains(QStringLiteral("idx_scan_discovery_dirs_volume_spool_promotable")),
    qPrintable(promotionPlan));
  QVERIFY2(
    promotionPlan.contains(QStringLiteral("PRIMARY KEY")),
    qPrintable(promotionPlan));
  QVERIFY2(
    !promotionPlan.contains(QStringLiteral("SCAN scan_discovery_file_spool"), Qt::CaseInsensitive),
    qPrintable(promotionPlan));
  QVERIFY2(
    !promotionPlan.contains(QStringLiteral("SCAN scan_discovery_dirs"), Qt::CaseInsensitive),
    qPrintable(promotionPlan));
  QVERIFY2(
    !promotionPlan.contains(QStringLiteral("TEMP B-TREE"), Qt::CaseInsensitive),
    qPrintable(promotionPlan));

  QString error;
  const QVector<dedup::DiscoveryFileCandidate> leased =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 1, &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QVERIFY(!leased.isEmpty());
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_files AS file "
        "JOIN scan_discovery_dirs AS directory ON directory.id=file.directory_id "
        "WHERE file.session_id=%1 AND directory.volume_key=X'9999999999999999'")
        .arg(sessionId)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_file_spool AS spool "
        "JOIN scan_discovery_dirs AS directory ON directory.id=spool.directory_id "
        "WHERE spool.session_id=%1 AND directory.volume_key=X'9999999999999999'")
        .arg(sessionId)),
    qint64{0});
}

void DurableScanStateTests::deferredPromotionSkipsCompletedDirectoriesBeforeLimit()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const qint64 readyDirectoryId =
    scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
  QVERIFY(readyDirectoryId > 0);

  // A volume can retain a very large completed directory frontier.  The
  // promotion page must seek directly to promotable directories instead of
  // visiting every completed row before reaching the one directory with
  // deferred work.
  QString completedDirectoryError;
  QVERIFY2(
    exec(
      database,
      QStringLiteral(
        "WITH digit(value) AS ("
        "VALUES(0),(1),(2),(3),(4),(5),(6),(7),(8),(9),(10),(11),(12),(13),(14),(15)"
        "), numbers(value) AS ("
        "SELECT a.value+16*b.value+256*c.value+4096*d.value "
        "FROM digit AS a CROSS JOIN digit AS b CROSS JOIN digit AS c CROSS JOIN digit AS d"
        ") INSERT INTO scan_discovery_dirs("
        "session_id,scope_ordinal,generation,relative_path,relative_path_key,volume_key,"
        "directory_file_id,state) "
        "SELECT %1,0,1,printf('completed-%05x',value),"
        "CAST(printf('completed-key-%05x',value) AS BLOB),"
        "X'2222222222222222',CAST(printf('%08x%08x',value+100000,0) AS BLOB),3 "
        "FROM numbers WHERE value<60000")
        .arg(sessionId),
      &completedDirectoryError),
    qPrintable(completedDirectoryError));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1 AND state=3")
        .arg(sessionId)),
    qint64{60000});
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET state=2,pending_file_jobs=1 WHERE id=%1")
      .arg(readyDirectoryId)));

  // Chunked enumeration can publish spool rows while the directory lease is
  // still in flight.  Its pending counter is intentionally zero until the
  // terminal boundary, so this row proves the promotion predicate retains
  // that state=1 lane as well as the enumerated state=2 lane below.
  QSqlQuery inFlightDirectory(database);
  QVERIFY(inFlightDirectory.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id,scope_ordinal,generation,relative_path,relative_path_key,volume_key,"
    "directory_file_id,state,lease_token,pending_file_jobs) "
    "VALUES(?,0,1,?,?,?, ?,1,?,0)")));
  inFlightDirectory.addBindValue(sessionId);
  inFlightDirectory.addBindValue(QStringLiteral("inflight"));
  inFlightDirectory.addBindValue(QByteArrayLiteral("inflight-directory-key"));
  inFlightDirectory.addBindValue(bytes(8, '\x22'));
  inFlightDirectory.addBindValue(bytes(16, '\x62'));
  inFlightDirectory.addBindValue(bytes(16, '\x63'));
  QVERIFY2(
    inFlightDirectory.exec(), qPrintable(inFlightDirectory.lastError().text()));
  const qint64 inFlightDirectoryId = inFlightDirectory.lastInsertId().toLongLong();
  QVERIFY(inFlightDirectoryId > readyDirectoryId);

  QSqlQuery spool(database);
  QVERIFY(spool.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_file_spool("
    "session_id,directory_id,entry_kind,entry_key,relative_path,volume_serial,file_id,"
    "parent_volume_serial,parent_file_id,media_type,created_ms,updated_ms) "
    "VALUES(?,?,1,?,?,?,?,?,?,1,100,100)")));
  spool.addBindValue(sessionId);
  spool.addBindValue(readyDirectoryId);
  spool.addBindValue(QByteArrayLiteral("ready-path"));
  spool.addBindValue(QStringLiteral("ready.jpg"));
  spool.addBindValue(bytes(8, '\x33'));
  spool.addBindValue(bytes(16, '\x61'));
  spool.addBindValue(bytes(8, '\x33'));
  spool.addBindValue(bytes(16, '\x55'));
  QVERIFY2(spool.exec(), qPrintable(spool.lastError().text()));

  QSqlQuery inFlightSpool(database);
  QVERIFY(inFlightSpool.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_file_spool("
    "session_id,directory_id,entry_kind,entry_key,relative_path,volume_serial,file_id,"
    "parent_volume_serial,parent_file_id,media_type,created_ms,updated_ms) "
    "VALUES(?,?,1,?,?,?,?,?,?,1,100,100)")));
  inFlightSpool.addBindValue(sessionId);
  inFlightSpool.addBindValue(inFlightDirectoryId);
  inFlightSpool.addBindValue(QByteArrayLiteral("inflight-path"));
  inFlightSpool.addBindValue(QStringLiteral("inflight.jpg"));
  inFlightSpool.addBindValue(bytes(8, '\x33'));
  inFlightSpool.addBindValue(bytes(16, '\x62'));
  inFlightSpool.addBindValue(bytes(8, '\x33'));
  inFlightSpool.addBindValue(bytes(16, '\x55'));
  QVERIFY2(
    inFlightSpool.exec(), qPrintable(inFlightSpool.lastError().text()));

  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool WHERE session_id=%1")
        .arg(sessionId)),
    qint64{2});

  QSqlQuery plan(database);
  QVERIFY2(plan.prepare(QStringLiteral(
    "EXPLAIN QUERY PLAN SELECT spool.session_id,spool.directory_id,spool.entry_kind,spool.entry_key "
    "FROM scan_discovery_dirs AS directory "
    "INDEXED BY idx_scan_discovery_dirs_volume_spool_promotable "
    "CROSS JOIN scan_discovery_file_spool AS spool "
    "WHERE directory.session_id=? AND directory.volume_key=? "
    "AND (directory.state=1 OR (directory.state IN (0,2) "
    "AND directory.pending_file_jobs>0)) "
    "AND spool.session_id=directory.session_id AND spool.directory_id=directory.id "
    "ORDER BY directory.state,directory.id,spool.entry_kind,spool.entry_key LIMIT ?")),
    qPrintable(plan.lastError().text()));
  plan.addBindValue(sessionId);
  plan.addBindValue(bytes(8, '\x22'));
  plan.addBindValue(1);
  QVERIFY2(plan.exec(), qPrintable(plan.lastError().text()));
  QStringList details;
  while (plan.next())
  {
    details.push_back(plan.value(3).toString());
  }
  const QString explain = details.join(QStringLiteral(" | "));
  QVERIFY2(!details.isEmpty(), "The bounded promotion plan returned no steps.");
  QVERIFY2(
    explain.contains(QStringLiteral("idx_scan_discovery_dirs_volume_spool_promotable")),
    qPrintable(explain));
  QVERIFY2(
    explain.contains(QStringLiteral("PRIMARY KEY")),
    qPrintable(explain));
  QVERIFY2(
    !explain.contains(QStringLiteral("SCAN scan_discovery_file_spool"), Qt::CaseInsensitive),
    qPrintable(explain));
  QVERIFY2(
    !explain.contains(QStringLiteral("SCAN scan_discovery_dirs"), Qt::CaseInsensitive),
    qPrintable(explain));
  QVERIFY2(!explain.contains(QStringLiteral("TEMP B-TREE"), Qt::CaseInsensitive), qPrintable(explain));

  QString error;
  const QVector<dedup::DiscoveryFileCandidate> leased =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 1, &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(leased.size(), 1);
  QVERIFY(
    leased.constFirst().relativePath == QStringLiteral("ready.jpg")
    || leased.constFirst().relativePath == QStringLiteral("inflight.jpg"));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1 "
        "AND relative_path IN('ready.jpg','inflight.jpg')")
        .arg(sessionId)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1 AND state=3")
        .arg(sessionId)),
    qint64{60000});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool WHERE session_id=%1")
        .arg(sessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT pending_file_jobs FROM scan_discovery_dirs WHERE id=%1")
        .arg(inFlightDirectoryId)),
    qint64{1});

  QVector<qint64> returnedIds{leased.constFirst().id};
  error.clear();
  QVERIFY2(
    dedup::DurableScanState::returnLeasedFileJobs(
      database, sessionId, returnedIds, &error),
    qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1 AND state=0 "
        "AND relative_path IN('ready.jpg','inflight.jpg')")
        .arg(sessionId)),
    qint64{2});
}

void DurableScanStateTests::deferredPromotionReconcilesCrossTableDuplicateCounters()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const qint64 directoryId =
    scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
  QVERIFY(directoryId > 0);
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET state=2,pending_file_jobs=2 WHERE id=%1")
      .arg(directoryId)));

  const QString leafName = QStringLiteral("restart-duplicate.jpg");
  const auto canonicalPathKey = dedup::binaryPathKeyForDatabase(
    QStringView(u"C:/scope/restart-duplicate.jpg"));
  QVERIFY(canonicalPathKey.has_value());
  const QByteArray pathKey = *canonicalPathKey;
  QByteArray leafKey("LK\1", 3);
  leafKey.append(
    reinterpret_cast<const char*>(leafName.utf16()),
    leafName.size() * static_cast<qsizetype>(sizeof(char16_t)));
  QSqlQuery active(database);
  QVERIFY(active.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files("
    "session_id,directory_id,relative_path,path_key,leaf_name,leaf_key,volume_serial,file_id,"
    "parent_volume_serial,parent_file_id,media_type,state,created_ms,updated_ms) "
    "VALUES(?,?,?,?,?,?,?,?,?,?,1,0,100,100)")));
  active.addBindValue(sessionId);
  active.addBindValue(directoryId);
  active.addBindValue(leafName);
  active.addBindValue(pathKey);
  active.addBindValue(leafName);
  active.addBindValue(leafKey);
  active.addBindValue(bytes(8, '\x33'));
  active.addBindValue(bytes(16, '\x61'));
  active.addBindValue(bytes(8, '\x33'));
  active.addBindValue(bytes(16, '\x55'));
  QVERIFY2(active.exec(), qPrintable(active.lastError().text()));

  QSqlQuery spool(database);
  QVERIFY(spool.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_file_spool("
    "session_id,directory_id,entry_kind,entry_key,relative_path,leaf_name,volume_serial,file_id,"
    "parent_volume_serial,parent_file_id,media_type,created_ms,updated_ms) "
    "VALUES(?,?,0,?,?,?,?,?,?,?,1,100,100)")));
  spool.addBindValue(sessionId);
  spool.addBindValue(directoryId);
  spool.addBindValue(leafKey);
  spool.addBindValue(leafName);
  spool.addBindValue(leafName);
  spool.addBindValue(bytes(8, '\x33'));
  spool.addBindValue(bytes(16, '\x62'));
  spool.addBindValue(bytes(8, '\x33'));
  spool.addBindValue(bytes(16, '\x55'));
  QVERIFY2(spool.exec(), qPrintable(spool.lastError().text()));

  QString error;
  QVector<dedup::DiscoveryFileCandidate> leased =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 1, &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(leased.size(), 1);
  QCOMPARE(leased.constFirst().pathKey, pathKey);
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files")), qint64{1});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool")),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT pending_file_jobs FROM scan_discovery_dirs WHERE id=%1")
        .arg(directoryId)),
    qint64{1});

  // Recovery returns the sole active lease without recreating the removed
  // spool duplicate or losing the reconciled job count.  The resumed job can
  // then settle the directory exactly once.
  QVERIFY2(
    dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT pending_file_jobs FROM scan_discovery_dirs WHERE id=%1")
        .arg(directoryId)),
    qint64{1});
  leased = dedup::DurableScanState::leaseFileCandidates(database, sessionId, 1, &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(leased.size(), 1);
  QVERIFY2(
    dedup::DurableScanState::finishFileCandidates(
      database, sessionId, {leased.constFirst().id}, {}, {}, &error),
    qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT pending_file_jobs FROM scan_discovery_dirs WHERE id=%1")
        .arg(directoryId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id=%1").arg(directoryId)),
    qint64{3});
}

void DurableScanStateTests::deferredPromotionUsesIdentityIndexesWithLargeHistory()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const qint64 directoryId =
    scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
  QVERIFY(directoryId > 0);

  // Keep a large terminal history in the same directory.  These rows must
  // not turn the bounded promotion lookup into a scan of all historical
  // identities before it reaches the two selected spool rows.
  QVERIFY2(
    exec(
      database,
      QStringLiteral(
        "WITH digit(value) AS ("
        "VALUES(0),(1),(2),(3),(4),(5),(6),(7),(8),(9),(10),(11),(12),(13),(14),(15)"
        "), numbers(value) AS ("
        "SELECT a.value+16*b.value+256*c.value+4096*d.value "
        "FROM digit AS a CROSS JOIN digit AS b CROSS JOIN digit AS c CROSS JOIN digit AS d"
        ") INSERT INTO scan_discovery_files("
        "session_id,directory_id,relative_path,path_key,leaf_name,leaf_key,volume_serial,file_id,"
        "parent_volume_serial,parent_file_id,media_type,size_bytes,file_created_ms,file_modified_ms,"
        "file_accessed_ms,attributes,state,created_ms,updated_ms) "
        "SELECT %1,%2,printf('history-%05x.jpg',value),NULL,"
        "printf('history-%05x.jpg',value),"
        "CAST(printf('history-leaf-%05x',value) AS BLOB),"
        "X'3333333333333333',zeroblob(16),X'3333333333333333',zeroblob(16),1,0,0,0,0,0,3,100,100 "
        "FROM numbers WHERE value<60000")
        .arg(sessionId)
        .arg(directoryId)),
    "Failed to seed the unrelated terminal discovery history.");
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files")),
    qint64{60000});

  // Seed one compact identity and one legacy full-path identity.  Fresh
  // compact databases support both lanes, and the promotion predicate must
  // use the matching partial index for each without changing either result.
  QVERIFY2(
    exec(
      database,
      QStringLiteral(
        "INSERT INTO scan_discovery_files("
        "session_id,directory_id,relative_path,path_key,leaf_name,leaf_key,volume_serial,file_id,"
        "parent_volume_serial,parent_file_id,media_type,size_bytes,file_created_ms,file_modified_ms,"
        "file_accessed_ms,attributes,state,created_ms,updated_ms) VALUES("
        "%1,%2,'compact.jpg',NULL,'compact.jpg',"
        "X'4C4B0163006F006D0070006100630074002E006A0070006700',"
        "X'3333333333333333',X'61616161616161616161616161616161',"
        "X'3333333333333333',X'55555555555555555555555555555555',1,0,0,0,0,0,0,100,100)")
        .arg(sessionId)
        .arg(directoryId)),
    "Failed to seed the compact active identity.");
  QVERIFY2(
    exec(
      database,
      QStringLiteral(
        "INSERT INTO scan_discovery_files("
        "session_id,directory_id,relative_path,path_key,leaf_name,leaf_key,volume_serial,file_id,"
        "parent_volume_serial,parent_file_id,media_type,size_bytes,file_created_ms,file_modified_ms,"
        "file_accessed_ms,attributes,state,created_ms,updated_ms) VALUES("
        "%1,%2,'legacy.jpg',CAST('legacy-identity' AS BLOB),NULL,NULL,"
        "X'3333333333333333',X'62626262626262626262626262626262',"
        "X'3333333333333333',X'55555555555555555555555555555555',1,0,0,0,0,0,0,100,100)")
        .arg(sessionId)
        .arg(directoryId)),
    "Failed to seed the legacy active identity.");

  QVERIFY2(
    exec(
      database,
      QStringLiteral(
        "INSERT INTO scan_discovery_file_spool("
        "session_id,directory_id,entry_kind,entry_key,relative_path,leaf_name,volume_serial,file_id,"
        "parent_volume_serial,parent_file_id,media_type,size_bytes,file_created_ms,file_modified_ms,"
        "file_accessed_ms,attributes,created_ms,updated_ms) VALUES("
        "%1,%2,0,X'4C4B0163006F006D0070006100630074002E006A0070006700',NULL,'compact.jpg',"
        "X'3333333333333333',X'71717171717171717171717171717171',"
        "X'3333333333333333',X'55555555555555555555555555555555',1,0,0,0,0,0,100,100)")
        .arg(sessionId)
        .arg(directoryId)),
    "Failed to seed the compact deferred identity.");
  QVERIFY2(
    exec(
      database,
      QStringLiteral(
        "INSERT INTO scan_discovery_file_spool("
        "session_id,directory_id,entry_kind,entry_key,relative_path,leaf_name,volume_serial,file_id,"
        "parent_volume_serial,parent_file_id,media_type,size_bytes,file_created_ms,file_modified_ms,"
        "file_accessed_ms,attributes,created_ms,updated_ms) VALUES("
        "%1,%2,1,CAST('legacy-identity' AS BLOB),'legacy.jpg',NULL,"
        "X'3333333333333333',X'72727272727272727272727272727272',"
        "X'3333333333333333',X'55555555555555555555555555555555',1,0,0,0,0,0,100,100)")
        .arg(sessionId)
        .arg(directoryId)),
    "Failed to seed the legacy deferred identity.");
  QVERIFY2(
    exec(
      database,
      QStringLiteral(
        "UPDATE scan_discovery_dirs SET state=2,pending_file_jobs=4 "
        "WHERE id=%1")
        .arg(directoryId)),
    "Failed to seed the pending discovery count.");

  QVERIFY(exec(
    database,
    QStringLiteral(
      "CREATE TEMP TABLE dedup_deferred_file_promotion_keys("
      "session_id INTEGER NOT NULL,"
      "directory_id INTEGER NOT NULL,"
      "entry_kind INTEGER NOT NULL,"
      "entry_key BLOB NOT NULL,"
      "PRIMARY KEY(session_id,directory_id,entry_kind,entry_key)) WITHOUT ROWID")));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "INSERT INTO temp.dedup_deferred_file_promotion_keys("
      "session_id,directory_id,entry_kind,entry_key) "
      "SELECT session_id,directory_id,entry_kind,entry_key "
      "FROM scan_discovery_file_spool WHERE session_id=%1")
      .arg(sessionId)));

  QSqlQuery plan(database);
  QVERIFY2(
    plan.exec(QStringLiteral(
      "EXPLAIN QUERY PLAN SELECT selected.directory_id,COUNT(*) "
      "FROM temp.dedup_deferred_file_promotion_keys AS selected "
      "WHERE EXISTS("
      "SELECT 1 FROM scan_discovery_files AS active "
      "WHERE active.session_id=selected.session_id AND ("
      "(selected.entry_kind=0 AND active.leaf_key IS NOT NULL AND length(active.leaf_key)>0 "
      "AND active.directory_id=selected.directory_id AND active.leaf_key=selected.entry_key) OR "
      "(selected.entry_kind=1 AND active.leaf_key IS NULL "
      "AND active.path_key IS NOT NULL AND length(active.path_key)>0 "
      "AND active.path_key=selected.entry_key))) "
      "GROUP BY selected.directory_id")),
    qPrintable(plan.lastError().text()));
  QStringList planDetails;
  while (plan.next())
  {
    planDetails.push_back(plan.value(3).toString());
  }
  const QString planText = planDetails.join(QStringLiteral(" | "));
  QVERIFY2(
    planText.contains(QStringLiteral("idx_scan_discovery_files_leaf_unique")),
    qPrintable(planText));
  QVERIFY2(
    planText.contains(QStringLiteral("idx_scan_discovery_files_full_path_unique")),
    qPrintable(planText));
  QVERIFY2(
    !planText.contains(QStringLiteral("SCAN scan_discovery_files"), Qt::CaseInsensitive),
    qPrintable(planText));
  QVERIFY2(
    !planText.contains(QStringLiteral("SCAN active"), Qt::CaseInsensitive),
    qPrintable(planText));

  QString error;
  const QVector<dedup::DiscoveryFileCandidate> leased =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 2, &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(leased.size(), 2);
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool")),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE state IN (0,1)")),
    qint64{2});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE state=3")),
    qint64{60000});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT pending_file_jobs FROM scan_discovery_dirs WHERE id=%1")
        .arg(directoryId)),
    qint64{2});
  QSet<QString> leasedNames;
  for (const dedup::DiscoveryFileCandidate& candidate : leased)
  {
    leasedNames.insert(candidate.relativePath);
  }
  QCOMPARE(
    leasedNames,
    QSet<QString>() << QStringLiteral("compact.jpg") << QStringLiteral("legacy.jpg"));
}

void DurableScanStateTests::includedScopeReconciliationPreservesUnaffectedFrontier()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();

  dedup::DiscoverySessionSeed initial;
  initial.configurationDigest = bytes(32, '\x11');
  initial.generation = 1;
  initial.mediaMode = dedup::MediaMode::Both;
  initial.authorizationEpoch = 7;
  initial.scopes = {
    dedup::DiscoveryScopeSeed{
      .scopeKind = 0,
      .ordinal = 0,
      .locator = QStringLiteral("C:/first"),
      .pathKey = bytes(4, '\x21'),
      .rootVolumeSerial = bytes(8, '\x31'),
      .rootFileId = bytes(16, '\x41'),
      .volumeKey = bytes(8, '\x31')},
    dedup::DiscoveryScopeSeed{
      .scopeKind = 0,
      .ordinal = 1,
      .locator = QStringLiteral("C:/retained"),
      .pathKey = bytes(4, '\x22'),
      .rootVolumeSerial = bytes(8, '\x31'),
      .rootFileId = bytes(16, '\x42'),
      .volumeKey = bytes(8, '\x31')},
  };
  initial.volumes = {dedup::DiscoveryVolumeSeed{
    .volumeKey = bytes(8, '\x31'),
    .volumeSerial = bytes(8, '\x31'),
    .journalSupported = false}};
  QString error;
  const auto created =
    dedup::DurableScanState::createBaselineSession(database, initial, &error);
  QVERIFY2(created.has_value(), qPrintable(error));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET state = 3 WHERE session_id = %1 AND scope_ordinal = 1")
      .arg(created->id)));
  // Archived issues are keyed by scope path; the reconciliation must follow
  // the retained location to its new ordinal and close the removed one.
  QVERIFY(insertDirectoryIssue(
    database, created->id, bytes(4, '"'), QByteArray("retained-child"),
    QStringLiteral("C:/retained"), QStringLiteral("C:/retained/child"),
    QStringLiteral("Access denied.")));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_directory_issues SET scope_ordinal=1 WHERE directory_path_key=CAST('retained-child' AS BLOB)")));
  QVERIFY(insertDirectoryIssue(
    database, created->id, bytes(4, '!'), QByteArray("first-child"),
    QStringLiteral("C:/first"), QStringLiteral("C:/first/child"), QStringLiteral("Access denied.")));

  dedup::DiscoverySessionSeed desired = initial;
  desired.configurationDigest = bytes(32, '\x12');
  desired.authorizationEpoch = 8;
  desired.scopes = {
    dedup::DiscoveryScopeSeed{
      .scopeKind = 0,
      .ordinal = 0,
      .locator = QStringLiteral("C:/retained"),
      .pathKey = bytes(4, '\x22'),
      .rootVolumeSerial = bytes(8, '\x31'),
      .rootFileId = bytes(16, '\x42'),
      .volumeKey = bytes(8, '\x31')},
    dedup::DiscoveryScopeSeed{
      .scopeKind = 0,
      .ordinal = 1,
      .locator = QStringLiteral("C:/added"),
      .pathKey = bytes(4, '\x23'),
      .rootVolumeSerial = bytes(8, '\x31'),
      .rootFileId = bytes(16, '\x43'),
      .volumeKey = bytes(8, '\x31')},
  };
  bool handled = false;
  bool changed = false;
  const auto reconciled = dedup::DurableScanState::reconcileIncludedScopes(
    database, desired, &handled, &changed, &error);
  QVERIFY2(reconciled.has_value(), qPrintable(error));
  QVERIFY(handled);
  QVERIFY(changed);
  QCOMPARE(reconciled->id, created->id);
  QCOMPARE(reconciled->coverage, dedup::DiscoveryCoverageState::Partial);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_scopes WHERE session_id = %1 AND scope_kind = 0")
        .arg(created->id)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id = %1 "
        "AND scope_ordinal = 0 AND state = 3")
        .arg(created->id)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id = %1 "
        "AND scope_ordinal = 1 AND state = 0")
        .arg(created->id)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_scopes WHERE session_id = %1 "
        "AND path_key = X'21212121'")
        .arg(created->id)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT scope_ordinal FROM scan_directory_issues WHERE directory_path_key=CAST('retained-child' AS BLOB)")),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT resolution FROM scan_directory_issues WHERE directory_path_key=CAST('retained-child' AS BLOB)")),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT resolution FROM scan_directory_issues WHERE directory_path_key=CAST('first-child' AS BLOB)")),
    qint64{1});
}

void DurableScanStateTests::exclusionAddRetiresPendingSubtreeWork()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  dedup::DiscoverySessionSeed initial;
  initial.configurationDigest = bytes(32, '\x61');
  initial.generation = 1;
  initial.mediaMode = dedup::MediaMode::Both;
  initial.authorizationEpoch = 1;
  initial.scopes = {dedup::DiscoveryScopeSeed{
    .scopeKind = 0,
    .ordinal = 0,
    .locator = QStringLiteral("C:/scope"),
    .pathKey = bytes(4, '\x21'),
    .rootVolumeSerial = bytes(8, '\x31'),
    .rootFileId = bytes(16, '\x41'),
    .volumeKey = bytes(8, '\x31')}};
  initial.volumes = {dedup::DiscoveryVolumeSeed{
    .volumeKey = bytes(8, '\x31'),
    .volumeSerial = bytes(8, '\x31'),
    .journalSupported = false}};
  QString error;
  const auto created =
    dedup::DurableScanState::createBaselineSession(database, initial, &error);
  QVERIFY2(created.has_value(), qPrintable(error));
  QSqlQuery child(database);
  child.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs(session_id,scope_ordinal,generation,relative_path,"
    "relative_path_key,volume_key,directory_file_id,state) "
    "VALUES(?,0,1,'blocked',?,?,?,0)"));
  child.addBindValue(created->id);
  child.addBindValue(bytes(8, '\x62'));
  child.addBindValue(bytes(8, '\x31'));
  child.addBindValue(bytes(16, '\x42'));
  QVERIFY2(child.exec(), qPrintable(child.lastError().text()));
  const qint64 directoryId = child.lastInsertId().toLongLong();
  QSqlQuery file(database);
  file.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files(session_id,directory_id,relative_path,path_key,"
    "volume_serial,file_id,media_type,state,created_ms,updated_ms) "
    "VALUES(?,?,'blocked/a.jpg',?,?,?,1,0,1,1)"));
  file.addBindValue(created->id);
  file.addBindValue(directoryId);
  file.addBindValue(bytes(8, '\x63'));
  file.addBindValue(bytes(8, '\x31'));
  file.addBindValue(bytes(16, '\x43'));
  QVERIFY2(file.exec(), qPrintable(file.lastError().text()));
  QVERIFY(insertDirectoryIssue(
    database, created->id, bytes(4, '!'), QByteArray("blocked-deeper"),
    QStringLiteral("C:/scope"), QStringLiteral("C:/scope/blocked/deeper"),
    QStringLiteral("Access denied.")));
  QVERIFY(insertDirectoryIssue(
    database, created->id, bytes(4, '!'), QByteArray("blocked-sibling"),
    QStringLiteral("C:/scope"), QStringLiteral("C:/scope/blocked-sibling"),
    QStringLiteral("Access denied.")));

  dedup::DiscoverySessionSeed desired = initial;
  desired.configurationDigest = bytes(32, '\x64');
  desired.scopes.push_back(dedup::DiscoveryScopeSeed{
    .scopeKind = 1,
    .ordinal = 0,
    .locator = QStringLiteral("C:/scope/blocked"),
    .pathKey = bytes(8, '\x62'),
    .rootVolumeSerial = bytes(8, '\x31'),
    .rootFileId = bytes(16, '\x42'),
    .volumeKey = bytes(8, '\x31')});
  bool handled = false;
  const auto reconciled = dedup::DurableScanState::reconcileIncludedScopes(
    database, desired, &handled, nullptr, &error);
  QVERIFY2(reconciled.has_value(), qPrintable(error));
  QVERIFY(handled);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE relative_path='blocked'")),
    qint64{0});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files")), qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE state IN (0,1)")),
    qint64{1}); // Only the unaffected original root remains pending.
  // The retired subtree's archived issue can no longer be settled; a sibling
  // that merely shares the name prefix stays active.
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT resolution FROM scan_directory_issues WHERE directory_path_key=CAST('blocked-deeper' AS BLOB)")),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT resolution FROM scan_directory_issues WHERE directory_path_key=CAST('blocked-sibling' AS BLOB)")),
    qint64{0});
}

void DurableScanStateTests::exclusionAddClosesIssuesUnderNonAsciiCapitalFolder()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  // One non-ASCII capital (U+0141) in the excluded folder itself.
  const QString excluded = QStringLiteral("C:/Scope/") + QChar(0x0141) + QStringLiteral("ad");
  const QString deeper = excluded + QStringLiteral("/Deeper");
  const QString sibling = excluded + QStringLiteral("-sibling");
  dedup::DiscoverySessionSeed initial;
  initial.configurationDigest = bytes(32, '\x61');
  initial.generation = 1;
  initial.mediaMode = dedup::MediaMode::Both;
  initial.authorizationEpoch = 1;
  initial.scopes = {dedup::DiscoveryScopeSeed{
    .scopeKind = 0,
    .ordinal = 0,
    .locator = QStringLiteral("C:/Scope"),
    .pathKey = bytes(4, '\x21'),
    .rootVolumeSerial = bytes(8, '\x31'),
    .rootFileId = bytes(16, '\x41'),
    .volumeKey = bytes(8, '\x31')}};
  initial.volumes = {dedup::DiscoveryVolumeSeed{
    .volumeKey = bytes(8, '\x31'),
    .volumeSerial = bytes(8, '\x31'),
    .journalSupported = false}};
  QString error;
  const auto created =
    dedup::DurableScanState::createBaselineSession(database, initial, &error);
  QVERIFY2(created.has_value(), qPrintable(error));
  int issueIndex = 0;
  for (const QString& locator : {excluded, deeper, sibling})
  {
    QVERIFY(insertDirectoryIssue(
      database, created->id, bytes(4, '\x21'),
      QByteArray(1, static_cast<char>('a' + issueIndex++)), QStringLiteral("C:/Scope"),
      locator, QStringLiteral("Access denied.")));
  }

  // An identity-bearing exclusion reaches the shared add branch without the
  // pure-add predicate.
  dedup::DiscoverySessionSeed desired = initial;
  desired.configurationDigest = bytes(32, '\x64');
  desired.scopes.push_back(dedup::DiscoveryScopeSeed{
    .scopeKind = 1,
    .ordinal = 0,
    .locator = excluded,
    .pathKey = bytes(8, '\x62'),
    .rootVolumeSerial = bytes(8, '\x31'),
    .rootFileId = bytes(16, '\x42'),
    .volumeKey = bytes(8, '\x31')});
  bool handled = false;
  const auto reconciled = dedup::DurableScanState::reconcileIncludedScopes(
    database, desired, &handled, nullptr, &error);
  QVERIFY2(reconciled.has_value(), qPrintable(error));
  QVERIFY(handled);
  // A lower-cased bind would miss: SQLite folds ASCII letters only.
  QCOMPARE(directoryIssueResolution(database, excluded), qint64{1});
  QCOMPARE(directoryIssueResolution(database, deeper), qint64{1});
  // A sibling that merely shares the name prefix stays active.
  QCOMPARE(directoryIssueResolution(database, sibling), qint64{0});
}

void DurableScanStateTests::locatorOnlyExclusionAddKeepsResumableSession()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  // Exact production shape (ScanWorker durable seed): canonical binary keys,
  // sentinel identities, a mixed-case path with one non-ASCII capital (U+0141).
  const auto key = [](const QString& locator) {
    return dedup::binaryPathKeyForDatabase(QStringView(locator)).value_or(QByteArray());
  };
  const auto locatorOnly = [&key](const int ordinal, const QString& locator) {
    return dedup::DiscoveryScopeSeed{
      .scopeKind = 1,
      .ordinal = ordinal,
      .locator = locator,
      .pathKey = key(locator),
      .rootVolumeSerial = QByteArray(8, '\0'),
      .rootFileId = QByteArray(16, '\0'),
      .volumeKey = QByteArrayLiteral("locator-only"),
      .enabled = true,
      .locatorOnly = true};
  };
  const auto digested = [](dedup::DiscoverySessionSeed seed) {
    seed.configurationDigest =
      dedup::DurableScanState::configurationDigest(seed.mediaMode, seed.scopes);
    return seed;
  };
  const QString scope = QStringLiteral("C:/Scope");
  const QString capitalName = QString(QChar(0x0141)) + QStringLiteral("ad");
  const QString parentFolder = scope + QLatin1Char('/') + capitalName;
  const QString blocked = parentFolder + QStringLiteral("/Blocked");
  const QString deeper = blocked + QStringLiteral("/Deeper");
  const QString sibling = parentFolder + QStringLiteral("/Blocked-sibling");
  const QString cachedExcluded = blocked + QStringLiteral("/a.jpg");
  const QString cachedSibling = sibling + QStringLiteral("/c.jpg");

  dedup::DiscoverySessionSeed initial;
  initial.generation = 1;
  initial.mediaMode = dedup::MediaMode::Both;
  initial.authorizationEpoch = 1;
  initial.scopes = {
    dedup::DiscoveryScopeSeed{
      .scopeKind = 0,
      .ordinal = 0,
      .locator = scope,
      .pathKey = key(scope),
      .rootVolumeSerial = bytes(8, '\x31'),
      .rootFileId = bytes(16, '\x41'),
      .volumeKey = bytes(8, '\x31')},
    // Every real profile already carries the automatic application-folder exclusion.
    locatorOnly(0, QStringLiteral("C:/Scope/App"))};
  initial.volumes = {dedup::DiscoveryVolumeSeed{
    .volumeKey = bytes(8, '\x31'),
    .volumeSerial = bytes(8, '\x31'),
    .journalSupported = false}};
  initial = digested(initial);
  QString error;
  const auto created =
    dedup::DurableScanState::createBaselineSession(database, initial, &error);
  QVERIFY2(created.has_value(), qPrintable(error));

  // The root and the parent were enumerated; the parent waits only for the
  // folder about to be skipped.
  const qint64 rootId = scalar(
    database,
    QStringLiteral("SELECT id FROM scan_discovery_dirs WHERE session_id=%1").arg(created->id));
  QVERIFY(rootId > 0);
  QVERIFY(exec(
    database, QStringLiteral("UPDATE scan_discovery_dirs SET state=2 WHERE id=%1").arg(rootId)));
  const auto insertDirectory =
    [&](const QString& relativePath, const QString& locator, const qint64 parentDirectoryId,
        const int state, const char fileId) {
      QSqlQuery directory(database);
      directory.prepare(QStringLiteral(
        "INSERT INTO scan_discovery_dirs(session_id,scope_ordinal,generation,relative_path,"
        "relative_path_key,volume_key,directory_file_id,parent_directory_id,state) "
        "VALUES(?,0,1,?,?,?,?,?,?)"));
      directory.addBindValue(created->id);
      directory.addBindValue(relativePath);
      directory.addBindValue(key(locator));
      directory.addBindValue(bytes(8, '\x31'));
      directory.addBindValue(bytes(16, fileId));
      directory.addBindValue(parentDirectoryId);
      directory.addBindValue(state);
      return directory.exec() ? directory.lastInsertId().toLongLong() : qint64{0};
    };
  const qint64 parentId = insertDirectory(capitalName, parentFolder, rootId, 2, '\x42');
  QVERIFY(parentId > 0);
  const qint64 blockedId =
    insertDirectory(capitalName + QStringLiteral("/Blocked"), blocked, parentId, 0, '\x43');
  QVERIFY(blockedId > 0);
  QVERIFY(
    insertDirectory(
      capitalName + QStringLiteral("/Blocked/Deeper"), deeper, blockedId, 0, '\x44')
    > 0);
  QSqlQuery file(database);
  file.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files(session_id,directory_id,relative_path,path_key,"
    "volume_serial,file_id,media_type,state,created_ms,updated_ms) "
    "VALUES(?,?,?,?,?,?,1,0,1,1)"));
  file.addBindValue(created->id);
  file.addBindValue(blockedId);
  file.addBindValue(capitalName + QStringLiteral("/Blocked/a.jpg"));
  file.addBindValue(key(cachedExcluded));
  file.addBindValue(bytes(8, '\x31'));
  file.addBindValue(bytes(16, '\x45'));
  QVERIFY2(file.exec(), qPrintable(file.lastError().text()));
  // One issue on the excluded folder itself, one deeper, one on a sibling.
  for (const QString& locator : {blocked, deeper, sibling})
  {
    QVERIFY(insertDirectoryIssue(
      database, created->id, key(scope), key(locator), scope, locator,
      QStringLiteral("Access denied.")));
  }
  QVERIFY(insertCachedFile(database, cachedExcluded));
  QVERIFY(insertCachedFile(database, cachedSibling));
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_sessions SET discovered_candidates=7 WHERE id=%1")
      .arg(created->id)));

  dedup::DiscoverySessionSeed desired = initial;
  desired.authorizationEpoch = 2;
  desired.scopes.push_back(locatorOnly(1, blocked));
  desired = digested(desired);
  bool handled = false;
  bool changed = false;
  const auto reconciled = dedup::DurableScanState::reconcileIncludedScopes(
    database, desired, &handled, &changed, &error);
  QVERIFY2(reconciled.has_value(), qPrintable(error)); // before the pure-add predicate: no session
  QVERIFY(handled);
  QVERIFY(changed);
  QCOMPARE(reconciled->id, created->id);
  QCOMPARE(reconciled->generation, created->generation);
  QCOMPARE(reconciled->configurationDigest, desired.configurationDigest);

  const QString sessionRow =
    QStringLiteral(" FROM scan_discovery_sessions WHERE id=%1").arg(created->id);
  const auto keptState = [&]() {
    return QList<qint64>{
      scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_sessions")),
      scalar(
        database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_sessions WHERE state=6")),
      // Both exclusions are sentinel rows, exactly as the seed wrote them.
      scalar(
        database,
        QStringLiteral(
          "SELECT COUNT(*) FROM scan_discovery_scopes WHERE session_id=%1 AND scope_kind=1 "
          "AND root_volume_serial=zeroblob(8) AND root_file_id=zeroblob(16) "
          "AND volume_key=CAST('locator-only' AS BLOB)")
          .arg(created->id)),
      // Only the root and the parent remain; the excluded subtree is gone.
      scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs")),
      scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files")),
      directoryIssueResolution(database, blocked),
      directoryIssueResolution(database, deeper),
      directoryIssueResolution(database, sibling),
      cachedFileCount(database, cachedExcluded),
      cachedFileCount(database, cachedSibling),
      // The folder owned a file row, so this add is not plan-neutral: the
      // whole plan is invalidated (shortcut in reconcileIncludedScopes).
      scalar(database, QStringLiteral("SELECT candidate_plan_state") + sessionRow),
      scalar(database, QStringLiteral("SELECT candidate_count_valid") + sessionRow),
      scalar(database, QStringLiteral("SELECT discovered_candidates") + sessionRow),
      scalar(database, QStringLiteral("SELECT unique_checked_count_valid") + sessionRow)};
  };
  const QList<qint64> expectedKeptState{1, 0, 2, 2, 0, 1, 1, 0, 0, 1, 2, 0, 0, 0};
  // Safety must hold before any repairExcludedWork call.
  QCOMPARE(keptState(), expectedKeptState);
  // The parent that waited only for the skipped folder is still enumerated,
  // and the reconcile queued it for the completion drain.
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id=%1").arg(parentId)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_directory_completion_queue WHERE session_id=%1 "
        "AND directory_id=%2")
        .arg(created->id)
        .arg(parentId)),
    qint64{1});

  // Production always runs this next (ScanWorker, kExcludedWorkRepairBatchRows).
  for (int pass = 0;; ++pass)
  {
    QVERIFY2(pass < 8, "repairExcludedWork did not settle.");
    const auto repaired =
      dedup::DurableScanState::repairExcludedWork(database, created->id, 1'024, &error);
    QVERIFY2(repaired.has_value(), qPrintable(error));
    if (!repaired->moreRemaining)
    {
      break;
    }
  }
  QCOMPARE(keptState(), expectedKeptState);
  // Its completion drain finished the woken parent and then the root, so the
  // kept session cannot hang on the folder that was skipped.
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE state<>3")),
    qint64{0});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_directory_completion_queue")),
    qint64{0});

  // Everything that is not a pure add keeps whole-session replacement.
  const auto needsNewBaseline = [&](const dedup::DiscoverySessionSeed& candidate) {
    bool candidateHandled = true;
    QString candidateError;
    return !dedup::DurableScanState::reconcileIncludedScopes(
              database, digested(candidate), &candidateHandled, nullptr, &candidateError)
              .has_value()
           && !candidateHandled && candidateError.isEmpty();
  };
  const dedup::DiscoveryScopeSeed later = locatorOnly(2, QStringLiteral("C:/Scope/Later"));
  dedup::DiscoverySessionSeed pureAdd = desired;
  pureAdd.scopes.push_back(later);

  dedup::DiscoverySessionSeed removal = desired; // "Blocked" swapped for two others
  removal.scopes[2] = locatorOnly(1, QStringLiteral("C:/Scope/Other"));
  removal.scopes.push_back(later);
  QVERIFY(needsNewBaseline(removal));

  dedup::DiscoverySessionSeed kindChange = pureAdd; // sentinel -> physical identity
  kindChange.scopes[2].rootVolumeSerial = bytes(8, '\x31');
  kindChange.scopes[2].rootFileId = bytes(16, '\x43');
  kindChange.scopes[2].volumeKey = bytes(8, '\x31');
  kindChange.scopes[2].locatorOnly = false;
  QVERIFY(needsNewBaseline(kindChange));

  dedup::DiscoverySessionSeed includedChange = pureAdd;
  includedChange.scopes.push_back(dedup::DiscoveryScopeSeed{
    .scopeKind = 0,
    .ordinal = 1,
    .locator = QStringLiteral("C:/Added"),
    .pathKey = key(QStringLiteral("C:/Added")),
    .rootVolumeSerial = bytes(8, '\x31'),
    .rootFileId = bytes(16, '\x46'),
    .volumeKey = bytes(8, '\x31')});
  QVERIFY(needsNewBaseline(includedChange));

  // The retire addresses frontier rows by the DESIRED ordinal, so a root that
  // moved to another ordinal must not be reconciled in place.
  dedup::DiscoverySessionSeed ordinalMoved = pureAdd;
  ordinalMoved.scopes[0].ordinal = 1;
  QVERIFY(needsNewBaseline(ordinalMoved));

  dedup::DiscoverySessionSeed rootReplaced = pureAdd; // same path, another root folder
  rootReplaced.scopes[0].rootFileId = bytes(16, '\x47');
  QVERIFY(needsNewBaseline(rootReplaced));

  dedup::DiscoverySessionSeed equalRoot = desired; // exclusion equal to the included root
  equalRoot.scopes.push_back(locatorOnly(2, scope));
  QVERIFY(needsNewBaseline(equalRoot));

  dedup::DiscoverySessionSeed outsideRoot = desired; // exclusion outside every included root
  outsideRoot.scopes.push_back(locatorOnly(2, QStringLiteral("D:/Elsewhere")));
  QVERIFY(needsNewBaseline(outsideRoot));

  // The same pure add is refused only because the session is journal-backed.
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_volumes SET journal_supported=1,journal_id=X'01' "
      "WHERE session_id=%1")
      .arg(created->id)));
  QVERIFY(needsNewBaseline(pureAdd));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_volumes SET journal_supported=0,journal_id=NULL "
      "WHERE session_id=%1")
      .arg(created->id)));

  // ... only because the drive of the owning scan location already finished:
  // nothing would walk that location again in the kept session.
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_volumes SET state=3 WHERE session_id=%1")
      .arg(created->id)));
  QVERIFY(needsNewBaseline(pureAdd));
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_volumes SET state=0 WHERE session_id=%1")
      .arg(created->id)));

  // ... and only because the session is complete.
  const qint64 unfinishedState =
    scalar(database, QStringLiteral("SELECT state") + sessionRow);
  const qint64 unfinishedCoverage =
    scalar(database, QStringLiteral("SELECT coverage_state") + sessionRow);
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT completed_ms IS NULL") + sessionRow), qint64{1});
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_sessions SET state=5,coverage_state=1,completed_ms=updated_ms "
      "WHERE id=%1")
      .arg(created->id)));
  QVERIFY(needsNewBaseline(pureAdd));

  // None of the refused transitions touched the kept session.
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_sessions")), qint64{1});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_scopes")), qint64{3});

  // Positive control: back on the unfinished session, the same pure add is
  // reconciled in place, so each refusal above came from its one flipped column.
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_sessions SET state=%2,coverage_state=%3,completed_ms=NULL "
      "WHERE id=%1")
      .arg(created->id)
      .arg(unfinishedState)
      .arg(unfinishedCoverage)));
  bool controlHandled = false;
  const auto control = dedup::DurableScanState::reconcileIncludedScopes(
    database, digested(pureAdd), &controlHandled, nullptr, &error);
  QVERIFY2(control.has_value(), qPrintable(error));
  QVERIFY(controlHandled);
  QCOMPARE(control->id, created->id);
}

void DurableScanStateTests::exclusionAddOfIssueFolderKeepsExactCandidatePlan()
{
  enum class Shape
  {
    FailedFolderOnly,   // "Skip folder": a failed row, nothing counted below it
    FrontierRebuilt,    // recovery already wiped the frontier; only stale members remain
    ClosedPlan,         // the plan was already closed and valid
    FileRow,            // an untracked file row hangs below the folder (fail closed)
    SpoolRow,           // an untracked spool row hangs below the folder (fail closed)
    FileRowWithMember,  // a tracked file row with membership hangs below the folder
    SpoolRowWithMember, // a tracked spool row with membership hangs below the folder
    MemberOnly,         // returned lease: file rows gone, the member is debited
    MemberAtKey,        // a counted member sits at the folder's own key
    NoIssue,            // typed exclusion without a directory issue
    TypedCase,          // exclusion typed in another letter case than on disk
    SecondSpelling,     // the frontier and ledger hold the folder under two spellings
    LocationAdded,      // the same reconcile also adds a scan location
  };
  struct Variant
  {
    const char* name;
    Shape shape;
    bool planKept;
  };
  const Variant variants[] = {
    {"failed folder, nothing counted", Shape::FailedFolderOnly, true},
    {"frontier already rebuilt", Shape::FrontierRebuilt, true},
    {"closed plan, nothing counted", Shape::ClosedPlan, true},
    {"untracked file row under the folder", Shape::FileRow, false},
    {"untracked spool row under the folder", Shape::SpoolRow, false},
    {"tracked file row under the folder", Shape::FileRowWithMember, true},
    {"tracked spool row under the folder", Shape::SpoolRowWithMember, true},
    {"member without a file row", Shape::MemberOnly, true},
    {"member at the folder key", Shape::MemberAtKey, true},
    {"no directory issue", Shape::NoIssue, true},
    {"exclusion typed in another case", Shape::TypedCase, true},
    {"second spelling in the frontier", Shape::SecondSpelling, true},
    {"scan location added too", Shape::LocationAdded, false},
  };
  const auto key = [](const QString& locator) {
    return dedup::binaryPathKeyForDatabase(QStringView(locator)).value_or(QByteArray());
  };
  const QString scope = QStringLiteral("C:/Scope");
  const QString blocked = QStringLiteral("C:/Scope/Blocked");

  for (const Variant& variant : variants)
  {
    TemporaryDatabase fixture;
    QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
    QSqlDatabase& database = fixture.database();
    // Production exclusions are locator-only.  A locator-only change is
    // reconciled in place only as a pure add, so the one fixture that also
    // adds a scan location uses an identity-bearing exclusion.
    const bool locatorOnly = variant.shape != Shape::LocationAdded;

    dedup::DiscoverySessionSeed initial;
    initial.generation = 1;
    initial.mediaMode = dedup::MediaMode::Both;
    initial.authorizationEpoch = 1;
    initial.scopes = {dedup::DiscoveryScopeSeed{
      .scopeKind = 0,
      .ordinal = 0,
      .locator = scope,
      .pathKey = key(scope),
      .rootVolumeSerial = bytes(8, '\x31'),
      .rootFileId = bytes(16, '\x41'),
      .volumeKey = bytes(8, '\x31')}};
    initial.volumes = {dedup::DiscoveryVolumeSeed{
      .volumeKey = bytes(8, '\x31'),
      .volumeSerial = bytes(8, '\x31'),
      .journalSupported = false}};
    initial.configurationDigest =
      dedup::DurableScanState::configurationDigest(initial.mediaMode, initial.scopes);
    QString error;
    const auto created =
      dedup::DurableScanState::createBaselineSession(database, initial, &error);
    QVERIFY2(created.has_value(), qPrintable(error));

    // The root was enumerated.  Folder rows carry the walker's canonical key.
    const qint64 rootId = scalar(
      database,
      QStringLiteral("SELECT id FROM scan_discovery_dirs WHERE session_id=%1").arg(created->id));
    QVERIFY(rootId > 0);
    QVERIFY(exec(
      database, QStringLiteral("UPDATE scan_discovery_dirs SET state=2 WHERE id=%1").arg(rootId)));
    const auto insertDirectory =
      [&](const QString& relativePath, const int state, const QString& failure,
          const char fileId) {
        QSqlQuery directory(database);
        directory.prepare(QStringLiteral(
          "INSERT INTO scan_discovery_dirs(session_id,scope_ordinal,generation,relative_path,"
          "relative_path_key,volume_key,directory_file_id,parent_directory_id,state,error) "
          "VALUES(?,0,1,?,?,?,?,?,?,?)"));
        directory.addBindValue(created->id);
        directory.addBindValue(relativePath);
        directory.addBindValue(key(scope + QLatin1Char('/') + relativePath));
        directory.addBindValue(bytes(8, '\x31'));
        directory.addBindValue(bytes(16, fileId));
        directory.addBindValue(rootId);
        directory.addBindValue(state);
        directory.addBindValue(failure);
        return directory.exec() ? directory.lastInsertId().toLongLong() : qint64{0};
      };
    qint64 blockedId = 0;
    if (variant.shape != Shape::FrontierRebuilt)
    {
      // A rejected folder: terminal, with its failure text.
      blockedId = insertDirectory(
        QStringLiteral("Blocked"), 3, QStringLiteral("Access denied."), '\x42');
      QVERIFY(blockedId > 0);
    }
    QVERIFY(insertDirectory(QStringLiteral("Blocked-sibling"), 0, QStringLiteral(""), '\x43') > 0);
    if (variant.shape == Shape::SecondSpelling)
    {
      QVERIFY(insertDirectory(QStringLiteral("BLOCKED"), 0, QStringLiteral(""), '\x44') > 0);
    }
    if (variant.shape == Shape::FileRow || variant.shape == Shape::FileRowWithMember)
    {
      QSqlQuery file(database);
      file.prepare(QStringLiteral(
        "INSERT INTO scan_discovery_files(session_id,directory_id,relative_path,path_key,"
        "volume_serial,file_id,media_type,state,created_ms,updated_ms) "
        "VALUES(?,?,?,?,?,?,1,0,1,1)"));
      file.addBindValue(created->id);
      file.addBindValue(blockedId);
      file.addBindValue(QStringLiteral("Blocked/a.jpg"));
      file.addBindValue(key(blocked + QStringLiteral("/a.jpg")));
      file.addBindValue(bytes(8, '\x31'));
      file.addBindValue(bytes(16, '\x45'));
      QVERIFY2(file.exec(), qPrintable(file.lastError().text()));
    }
    if (variant.shape == Shape::SpoolRow || variant.shape == Shape::SpoolRowWithMember)
    {
      QSqlQuery spool(database);
      spool.prepare(QStringLiteral(
        "INSERT INTO scan_discovery_file_spool(session_id,directory_id,entry_kind,entry_key,relative_path,"
        "volume_serial,file_id,parent_volume_serial,parent_file_id,media_type,created_ms,"
        "updated_ms) VALUES(?,?,1,?,?,?,?,?,?,1,1,1)"));
      spool.addBindValue(created->id);
      spool.addBindValue(blockedId);
      spool.addBindValue(key(blocked + QStringLiteral("/spooled.jpg")));
      spool.addBindValue(QStringLiteral("Blocked/spooled.jpg"));
      spool.addBindValue(bytes(8, '\x31'));
      spool.addBindValue(bytes(16, '\x48'));
      spool.addBindValue(bytes(8, '\x31'));
      spool.addBindValue(bytes(16, '\x42'));
      QVERIFY2(spool.exec(), qPrintable(spool.lastError().text()));
    }
    if (variant.shape != Shape::NoIssue)
    {
      QVERIFY(insertDirectoryIssue(
        database, created->id, key(scope), key(blocked), scope, blocked,
        QStringLiteral("Access denied.")));
    }

    // The ledger.  Two counted members sit next to the folder, one on each
    // side of its key range, so a kept plan is not kept by an empty count.
    const auto insertMember = [&](const QString& path, const int planGeneration) {
      return insertMembershipRow(database, created->id, key(path), planGeneration);
    };
    constexpr qint64 kUnaffectedCount = 2;
    qint64 counted = kUnaffectedCount;
    QVERIFY(insertMember(QStringLiteral("C:/Scope/Blocked-sibling/keep.jpg"), 1));
    QVERIFY(insertMember(QStringLiteral("C:/Scope/Blocked0/keep.jpg"), 1));
    if (variant.shape == Shape::FileRowWithMember)
    {
      QVERIFY(insertMember(blocked + QStringLiteral("/a.jpg"), 1));
      ++counted;
    }
    if (variant.shape == Shape::SpoolRowWithMember)
    {
      QVERIFY(insertMember(blocked + QStringLiteral("/spooled.jpg"), 1));
      ++counted;
    }
    if (variant.shape == Shape::MemberOnly || variant.shape == Shape::TypedCase)
    {
      QVERIFY(insertMember(QStringLiteral("C:/Scope/Blocked/Sub/pruned.jpg"), 1));
      ++counted;
    }
    if (variant.shape == Shape::SecondSpelling)
    {
      QVERIFY(insertMember(QStringLiteral("C:/Scope/Blocked/a.jpg"), 1));
      QVERIFY(insertMember(QStringLiteral("C:/Scope/BLOCKED/b.jpg"), 1));
      counted += 2;
    }
    if (variant.shape == Shape::MemberAtKey)
    {
      // The folder's own key, for example a file that a folder later replaced.
      QVERIFY(insertMember(blocked, 1));
      ++counted;
    }
    if (variant.shape == Shape::FrontierRebuilt)
    {
      // Left behind by an earlier plan generation: never part of the count.
      QVERIFY(insertMember(QStringLiteral("C:/Scope/Blocked/old.jpg"), 0));
    }
    // A baseline starts open (0).  The closed fixture pins that a kept plan
    // keeps the state it had.
    const qint64 startPlanState = variant.shape == Shape::ClosedPlan ? 1 : 0;
    QVERIFY(exec(
      database,
      QStringLiteral(
        "UPDATE scan_discovery_sessions SET discovered_candidates=%1,candidate_plan_state=%2 "
        "WHERE id=%3")
        .arg(counted)
        .arg(startPlanState)
        .arg(created->id)));

    dedup::DiscoverySessionSeed desired = initial;
    desired.authorizationEpoch = 2;
    const QString excluded =
      variant.shape == Shape::TypedCase ? QStringLiteral("C:/Scope/blocked") : blocked;
    desired.scopes.push_back(dedup::DiscoveryScopeSeed{
      .scopeKind = 1,
      .ordinal = 0,
      .locator = excluded,
      .pathKey = key(excluded),
      .rootVolumeSerial = locatorOnly ? QByteArray(8, '\0') : bytes(8, '\x31'),
      .rootFileId = locatorOnly ? QByteArray(16, '\0') : bytes(16, '\x46'),
      .volumeKey = locatorOnly ? QByteArray("locator-only") : bytes(8, '\x31'),
      .enabled = true,
      .locatorOnly = locatorOnly});
    if (variant.shape == Shape::LocationAdded)
    {
      desired.scopes.push_back(dedup::DiscoveryScopeSeed{
        .scopeKind = 0,
        .ordinal = 1,
        .locator = QStringLiteral("C:/Added"),
        .pathKey = key(QStringLiteral("C:/Added")),
        .rootVolumeSerial = bytes(8, '\x31'),
        .rootFileId = bytes(16, '\x47'),
        .volumeKey = bytes(8, '\x31')});
    }
    desired.configurationDigest =
      dedup::DurableScanState::configurationDigest(desired.mediaMode, desired.scopes);

    bool handled = false;
    bool changed = false;
    const auto reconciled = dedup::DurableScanState::reconcileIncludedScopes(
      database, desired, &handled, &changed, &error);
    QVERIFY2(
      reconciled.has_value(),
      qPrintable(QStringLiteral("%1: %2").arg(QLatin1String(variant.name), error)));
    QVERIFY2(handled, variant.name);
    // A kept plan still reports the configuration change.
    QVERIFY2(changed, variant.name);
    QCOMPARE(reconciled->id, created->id);

    // The exclusion took effect in every fixture, whatever happened to the plan.
    QVERIFY2(
      scalar(
        database,
        QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE relative_path LIKE 'Blocked'"))
        == 0,
      variant.name);
    QVERIFY2(
      scalar(
        database,
        QStringLiteral(
          "SELECT COUNT(*) FROM scan_discovery_dirs WHERE relative_path='Blocked-sibling'"))
        == 1,
      variant.name);
    QVERIFY2(
      scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files")) == 0,
      variant.name);
    QVERIFY2(
      scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool")) == 0,
      variant.name);
    QVERIFY2(
      scalar(
        database,
        QStringLiteral(
          "SELECT COUNT(*) FROM scan_discovery_scopes WHERE session_id=%1 AND scope_kind=1")
          .arg(created->id))
        == 1,
      variant.name);
    // Only the two unaffected sibling members remain in the ledger after the
    // excluded membership range is debited and removed.
    QVERIFY2(
      scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_candidate_membership"))
        == kUnaffectedCount,
      variant.name);

    const QString sessionRow =
      QStringLiteral(" FROM scan_discovery_sessions WHERE id=%1").arg(created->id);
    const auto planState = [&]() {
      return QList<qint64>{
        scalar(database, QStringLiteral("SELECT candidate_plan_state") + sessionRow),
        scalar(database, QStringLiteral("SELECT candidate_count_valid") + sessionRow),
        scalar(database, QStringLiteral("SELECT discovered_candidates") + sessionRow),
        scalar(database, QStringLiteral("SELECT unique_checked_count_valid") + sessionRow)};
    };
    // Kept: the state it started with, valid, and debited down to the
    // unaffected sibling count.  Otherwise the invalidated plan.
    const QList<qint64> expectedPlan = variant.planKept
      ? QList<qint64>{startPlanState, 1, kUnaffectedCount, 1}
      : QList<qint64>{2, 0, 0, 0};
    QVERIFY2(planState() == expectedPlan, variant.name);

    if (variant.planKept)
    {
      // Production always runs this next (ScanWorker); a repair that retires
      // a row would invalidate the plan after all.
      for (int pass = 0;; ++pass)
      {
        QVERIFY2(pass < 8, "repairExcludedWork did not settle.");
        const auto repaired =
          dedup::DurableScanState::repairExcludedWork(database, created->id, 1'024, &error);
        QVERIFY2(repaired.has_value(), qPrintable(error));
        if (!repaired->moreRemaining)
        {
          break;
        }
      }
      QVERIFY2(planState() == expectedPlan, variant.name);
    }
  }
}

void DurableScanStateTests::exclusionInsertionRemapsRetainedOrdinalWithoutBlockingResume()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();

  dedup::DiscoverySessionSeed initial;
  initial.generation = 1;
  initial.mediaMode = dedup::MediaMode::Both;
  initial.authorizationEpoch = 1;
  initial.scopes = {
    dedup::DiscoveryScopeSeed{
      .scopeKind = 0,
      .ordinal = 0,
      .locator = QStringLiteral("C:/"),
      .pathKey = bytes(4, '\x21'),
      .rootVolumeSerial = bytes(8, '\x31'),
      .rootFileId = bytes(16, '\x41'),
      .volumeKey = bytes(8, '\x31')},
    dedup::DiscoveryScopeSeed{
      .scopeKind = 1,
      .ordinal = 0,
      .locator = QStringLiteral("C:/Windows"),
      .pathKey = bytes(4, '\x22'),
      .rootVolumeSerial = bytes(8, '\x31'),
      .rootFileId = bytes(16, '\x42'),
      .volumeKey = bytes(8, '\x31')},
  };
  initial.volumes = {dedup::DiscoveryVolumeSeed{
    .volumeKey = bytes(8, '\x31'),
    .volumeSerial = bytes(8, '\x31'),
    .journalSupported = false}};
  initial.configurationDigest =
    dedup::DurableScanState::configurationDigest(initial.mediaMode, initial.scopes);

  QString error;
  const auto created =
    dedup::DurableScanState::createBaselineSession(database, initial, &error);
  QVERIFY2(created.has_value(), qPrintable(error));

  dedup::DiscoverySessionSeed desired = initial;
  desired.authorizationEpoch = 2;
  desired.scopes = {
    initial.scopes.constFirst(),
    dedup::DiscoveryScopeSeed{
      .scopeKind = 1,
      .ordinal = 0,
      .locator = QStringLiteral("C:/ComfyUI"),
      .pathKey = bytes(4, '\x23'),
      .rootVolumeSerial = bytes(8, '\x31'),
      .rootFileId = bytes(16, '\x43'),
      .volumeKey = bytes(8, '\x31')},
    dedup::DiscoveryScopeSeed{
      .scopeKind = 1,
      .ordinal = 1,
      .locator = QStringLiteral("C:/Windows"),
      .pathKey = bytes(4, '\x22'),
      .rootVolumeSerial = bytes(8, '\x31'),
      .rootFileId = bytes(16, '\x42'),
      .volumeKey = bytes(8, '\x31')},
  };
  desired.configurationDigest =
    dedup::DurableScanState::configurationDigest(desired.mediaMode, desired.scopes);

  bool handled = false;
  bool changed = false;
  const auto reconciled = dedup::DurableScanState::reconcileIncludedScopes(
    database, desired, &handled, &changed, &error);
  QVERIFY2(reconciled.has_value(), qPrintable(error));
  QVERIFY(handled);
  QVERIFY(changed);
  QCOMPARE(reconciled->id, created->id);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_scopes WHERE session_id=%1 "
        "AND scope_kind=1 AND ordinal=0 AND locator='C:/ComfyUI'")
        .arg(created->id)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_scopes WHERE session_id=%1 "
        "AND scope_kind=1 AND ordinal=1 AND locator='C:/Windows'")
        .arg(created->id)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1 "
        "AND scope_ordinal=0 AND state=0")
        .arg(created->id)),
    qint64{1});

  handled = false;
  changed = true;
  const auto stable = dedup::DurableScanState::reconcileIncludedScopes(
    database, desired, &handled, &changed, &error);
  QVERIFY2(stable.has_value(), qPrintable(error));
  QVERIFY(handled);
  QVERIFY(!changed);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_scopes WHERE session_id=%1 "
        "AND scope_kind=1 AND ordinal IN (0,1)")
        .arg(created->id)),
    qint64{2});
}

void DurableScanStateTests::invalidatedPartialCandidatePlanClosureSkipsFenceProbesAndRewrite()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QString error;
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_sessions SET candidate_plan_state=2, candidate_count_valid=0, "
      "discovered_candidates=11, unique_checked_count=0, unique_checked_count_valid=0, "
      "updated_ms=12345 WHERE id=%1")
      .arg(sessionId),
    &error));
  // Abort if closeCandidatePlanIfDiscoverySettled attempts any write on an
  // already-normalized invalid Partial plan.
  QVERIFY(exec(
    database,
    QStringLiteral(
      "CREATE TEMP TRIGGER trg_forbid_session_update "
      "BEFORE UPDATE ON scan_discovery_sessions "
      "BEGIN SELECT RAISE(ABORT, 'unexpected session rewrite'); END"),
    &error));

  const auto fast = dedup::DurableScanState::closeCandidatePlanIfDiscoverySettled(
    database, sessionId, &error);
  QVERIFY2(fast.has_value(), qPrintable(error));
  QCOMPARE(fast->candidatePlanState, dedup::DiscoveryCandidatePlanState::Partial);
  QVERIFY(!fast->candidateCountValid);
  QVERIFY(!fast->discoveredCandidatesExact);
  QCOMPARE(fast->discoveredCandidates, qint64{11});
  QCOMPARE(fast->uniqueCheckedCount, qint64{0});
  QVERIFY(!fast->uniqueCheckedCountValid);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT updated_ms FROM scan_discovery_sessions WHERE id=%1").arg(sessionId)),
    qint64{12345});

  // An un-normalized invalid row (Open with non-zero checked count) must still
  // normalize once when discovery settles, then hit the zero-write fast path.
  QVERIFY(exec(database, QStringLiteral("DROP TRIGGER temp.trg_forbid_session_update"), &error));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET state=3 WHERE session_id=%1").arg(sessionId),
    &error));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_volumes SET state=3, journal_supported=0, journal_id=NULL "
      "WHERE session_id=%1")
      .arg(sessionId),
    &error));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_sessions SET candidate_plan_state=0, candidate_count_valid=0, "
      "unique_checked_count=4, unique_checked_count_valid=1 WHERE id=%1")
      .arg(sessionId),
    &error));

  const auto normalized = dedup::DurableScanState::closeCandidatePlanIfDiscoverySettled(
    database, sessionId, &error, true);
  QVERIFY2(normalized.has_value(), qPrintable(error));
  QCOMPARE(normalized->candidatePlanState, dedup::DiscoveryCandidatePlanState::Partial);
  QVERIFY(!normalized->candidateCountValid);
  QCOMPARE(normalized->uniqueCheckedCount, qint64{0});
  QVERIFY(!normalized->uniqueCheckedCountValid);

  QVERIFY(exec(
    database,
    QStringLiteral(
      "CREATE TEMP TRIGGER trg_forbid_session_update "
      "BEFORE UPDATE ON scan_discovery_sessions "
      "BEGIN SELECT RAISE(ABORT, 'unexpected second rewrite'); END"),
    &error));
  const auto repeat = dedup::DurableScanState::closeCandidatePlanIfDiscoverySettled(
    database, sessionId, &error, true);
  QVERIFY2(repeat.has_value(), qPrintable(error));
  QCOMPARE(repeat->candidatePlanState, dedup::DiscoveryCandidatePlanState::Partial);
  QVERIFY(!repeat->candidateCountValid);
  QCOMPARE(repeat->uniqueCheckedCount, qint64{0});
  QVERIFY(!repeat->uniqueCheckedCountValid);
}

void DurableScanStateTests::swallowedChildExclusionMergesInPlaceWithoutReseedOrBaselineReset()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const auto key = [](const QString& locator) {
    return dedup::binaryPathKeyForDatabase(QStringView(locator)).value_or(QByteArray());
  };
  const auto locatorOnly = [&key](const int ordinal, const QString& locator) {
    return dedup::DiscoveryScopeSeed{
      .scopeKind = 1,
      .ordinal = ordinal,
      .locator = locator,
      .pathKey = key(locator),
      .rootVolumeSerial = QByteArray(8, '\0'),
      .rootFileId = QByteArray(16, '\0'),
      .volumeKey = QByteArrayLiteral("locator-only"),
      .enabled = true,
      .locatorOnly = true};
  };
  const QString scope = QStringLiteral("C:/Scope");
  dedup::DiscoverySessionSeed initial;
  initial.generation = 1;
  initial.mediaMode = dedup::MediaMode::Both;
  initial.authorizationEpoch = 1;
  initial.scopes = {
    dedup::DiscoveryScopeSeed{
      .scopeKind = 0,
      .ordinal = 0,
      .locator = scope,
      .pathKey = key(scope),
      .rootVolumeSerial = bytes(8, '\x31'),
      .rootFileId = bytes(16, '\x41'),
      .volumeKey = bytes(8, '\x31')},
    locatorOnly(0, QStringLiteral("C:/Scope/App")),
    locatorOnly(1, QStringLiteral("C:/Scope/Blocked/SubA")),
    locatorOnly(2, QStringLiteral("C:/Scope/Blocked/SubB"))};
  initial.volumes = {dedup::DiscoveryVolumeSeed{
    .volumeKey = bytes(8, '\x31'),
    .volumeSerial = bytes(8, '\x31'),
    .journalSupported = false}};
  initial.configurationDigest =
    dedup::DurableScanState::configurationDigest(initial.mediaMode, initial.scopes);

  QString error;
  const auto created =
    dedup::DurableScanState::createBaselineSession(database, initial, &error);
  QVERIFY2(created.has_value(), qPrintable(error));
  QVERIFY(insertMembershipRow(database, created->id, key(QStringLiteral("C:/Scope/Keep/a.jpg")), 1));
  QVERIFY(insertMembershipRow(database, created->id, key(QStringLiteral("C:/Scope/Blocked/b.jpg")), 1));
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_sessions SET discovered_candidates=2 WHERE id=%1")
      .arg(created->id)));

  // Replacing two child exclusions with their wider parent shrinks the
  // exclusion count from 3 to 2, yet uncovers nothing beneath them.
  dedup::DiscoverySessionSeed desired = initial;
  desired.authorizationEpoch = 2;
  desired.scopes = {
    initial.scopes.constFirst(),
    locatorOnly(0, QStringLiteral("C:/Scope/App")),
    locatorOnly(1, QStringLiteral("C:/Scope/Blocked"))};
  desired.configurationDigest =
    dedup::DurableScanState::configurationDigest(desired.mediaMode, desired.scopes);

  bool handled = false;
  bool changed = false;
  const auto reconciled = dedup::DurableScanState::reconcileIncludedScopes(
    database, desired, &handled, &changed, &error);
  QVERIFY2(reconciled.has_value(), qPrintable(error));
  QVERIFY(handled);
  QVERIFY(changed);
  QCOMPARE(reconciled->id, created->id);
  QCOMPARE(reconciled->generation, created->generation);
  QCOMPARE(reconciled->discoveredCandidates, qint64{1});
  QVERIFY(reconciled->candidateCountValid);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_scopes WHERE session_id=%1 AND scope_kind=1")
        .arg(created->id)),
    qint64{2});
  // Neither swallowed child exclusion was re-seeded into the frontier.
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1")
        .arg(created->id)),
    qint64{1});
}

void DurableScanStateTests::exclusionAddSkipsFrontierOrdinalRewriteAndPagesCancellably()
{
  const auto key = [](const QString& locator) {
    return dedup::binaryPathKeyForDatabase(QStringView(locator)).value_or(QByteArray());
  };
  const auto locatorOnly = [&key](const int ordinal, const QString& locator) {
    return dedup::DiscoveryScopeSeed{
      .scopeKind = 1,
      .ordinal = ordinal,
      .locator = locator,
      .pathKey = key(locator),
      .rootVolumeSerial = QByteArray(8, '\0'),
      .rootFileId = QByteArray(16, '\0'),
      .volumeKey = QByteArrayLiteral("locator-only"),
      .enabled = true,
      .locatorOnly = true};
  };
  const QString scope = QStringLiteral("C:/Scope");
  const QString blocked = QStringLiteral("C:/Scope/Blocked");

  // Part 1: Paged retirement with small page size preserves exact debited plan
  // and performs zero UPDATEs against scan_discovery_dirs.
  {
    TemporaryDatabase fixture;
    QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
    QSqlDatabase& database = fixture.database();

    dedup::DiscoverySessionSeed initial;
    initial.generation = 1;
    initial.mediaMode = dedup::MediaMode::Both;
    initial.authorizationEpoch = 1;
    initial.scopes = {
      dedup::DiscoveryScopeSeed{
        .scopeKind = 0,
        .ordinal = 0,
        .locator = scope,
        .pathKey = key(scope),
        .rootVolumeSerial = bytes(8, '\x31'),
        .rootFileId = bytes(16, '\x41'),
        .volumeKey = bytes(8, '\x31')},
      locatorOnly(0, QStringLiteral("C:/Scope/App"))};
    initial.volumes = {dedup::DiscoveryVolumeSeed{
      .volumeKey = bytes(8, '\x31'),
      .volumeSerial = bytes(8, '\x31'),
      .journalSupported = false}};
    initial.configurationDigest =
      dedup::DurableScanState::configurationDigest(initial.mediaMode, initial.scopes);
    QString error;
    const auto created =
      dedup::DurableScanState::createBaselineSession(database, initial, &error);
    QVERIFY2(created.has_value(), qPrintable(error));

    const qint64 rootId = scalar(
      database,
      QStringLiteral("SELECT id FROM scan_discovery_dirs WHERE session_id=%1").arg(created->id));
    QVERIFY(exec(
      database, QStringLiteral("UPDATE scan_discovery_dirs SET state=2 WHERE id=%1").arg(rootId)));
    const auto insertDir =
      [&](const QString& rel, const qint64 parentId, const char idByte) {
        QSqlQuery q(database);
        q.prepare(QStringLiteral(
          "INSERT INTO scan_discovery_dirs(session_id,scope_ordinal,generation,relative_path,"
          "relative_path_key,volume_key,directory_file_id,parent_directory_id,state) "
          "VALUES(?,0,1,?,?,?,?,?,0)"));
        q.addBindValue(created->id);
        q.addBindValue(rel);
        q.addBindValue(key(scope + QLatin1Char('/') + rel));
        q.addBindValue(bytes(8, '\x31'));
        q.addBindValue(bytes(16, idByte));
        q.addBindValue(parentId);
        return q.exec() ? q.lastInsertId().toLongLong() : qint64{0};
      };
    QVERIFY(insertDir(QStringLiteral("Keep1"), rootId, '\x51') > 0);
    QVERIFY(insertDir(QStringLiteral("Keep2"), rootId, '\x52') > 0);
    const qint64 blockedId = insertDir(QStringLiteral("Blocked"), rootId, '\x53');
    QVERIFY(blockedId > 0);
    const qint64 sub1 = insertDir(QStringLiteral("Blocked/Sub1"), blockedId, '\x54');
    const qint64 sub2 = insertDir(QStringLiteral("Blocked/Sub1/Deep"), sub1, '\x55');
    QVERIFY(sub1 > 0 && sub2 > 0);

    QVERIFY(insertMembershipRow(database, created->id, key(QStringLiteral("C:/Scope/Keep1/k.jpg")), 1, 1));
    for (int i = 0; i < 4; ++i)
    {
      const QString rel = QStringLiteral("Blocked/Sub1/Deep/f%1.jpg").arg(i);
      const QString abs = scope + QLatin1Char('/') + rel;
      QSqlQuery file(database);
      file.prepare(QStringLiteral(
        "INSERT INTO scan_discovery_files(session_id,directory_id,relative_path,path_key,"
        "volume_serial,file_id,media_type,state,created_ms,updated_ms) "
        "VALUES(?,?,?,?,?,?,1,0,1,1)"));
      file.addBindValue(created->id);
      file.addBindValue(sub2);
      file.addBindValue(rel);
      file.addBindValue(key(abs));
      file.addBindValue(bytes(8, '\x31'));
      file.addBindValue(bytes(16, static_cast<char>('\x60' + i)));
      QVERIFY2(file.exec(), qPrintable(file.lastError().text()));
      QVERIFY(insertMembershipRow(database, created->id, key(abs), 1, i < 2 ? std::optional<int>(1) : std::nullopt));
    }
    QVERIFY(exec(
      database,
      QStringLiteral(
        "UPDATE scan_discovery_sessions SET discovered_candidates=5, unique_checked_count=3, "
        "unique_checked_count_valid=1 WHERE id=%1")
        .arg(created->id)));

    QVERIFY(exec(
      database, QStringLiteral("CREATE TEMP TABLE dir_update_counter(n INTEGER NOT NULL)")));
    QVERIFY(exec(database, QStringLiteral("INSERT INTO temp.dir_update_counter VALUES(0)")));
    QVERIFY(exec(
      database,
      QStringLiteral(
        "CREATE TEMP TRIGGER trg_count_dir_updates AFTER UPDATE ON scan_discovery_dirs "
        "BEGIN UPDATE dir_update_counter SET n = n + 1; END")));

    dedup::DiscoverySessionSeed desired = initial;
    desired.authorizationEpoch = 2;
    desired.scopes.push_back(locatorOnly(1, blocked));
    desired.configurationDigest =
      dedup::DurableScanState::configurationDigest(desired.mediaMode, desired.scopes);

    bool handled = false;
    bool changed = false;
    const auto reconciled = dedup::DurableScanState::reconcileIncludedScopes(
      database, desired, &handled, &changed, &error, {}, 2);
    QVERIFY2(reconciled.has_value(), qPrintable(error));
    QVERIFY(handled);
    QVERIFY(changed);
    QCOMPARE(scalar(database, QStringLiteral("SELECT n FROM temp.dir_update_counter")), qint64{0});
    QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files")), qint64{0});
    QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs")), qint64{3});
    QCOMPARE(
      scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_candidate_membership")),
      qint64{1});
    QVERIFY(reconciled->candidateCountValid);
    QCOMPARE(reconciled->discoveredCandidates, qint64{1});
    QCOMPARE(reconciled->uniqueCheckedCount, qint64{1});
    QVERIFY(reconciled->uniqueCheckedCountValid);
  }

  // Part 2: Cancelling between retirement pages stops promptly, leaves the new
  // exclusion durable and the candidate plan fail-closed, and repairExcludedWork
  // finishes retiring the remaining rows.
  {
    TemporaryDatabase fixture;
    QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
    QSqlDatabase& database = fixture.database();

    dedup::DiscoverySessionSeed initial;
    initial.generation = 1;
    initial.mediaMode = dedup::MediaMode::Both;
    initial.authorizationEpoch = 1;
    initial.scopes = {
      dedup::DiscoveryScopeSeed{
        .scopeKind = 0,
        .ordinal = 0,
        .locator = scope,
        .pathKey = key(scope),
        .rootVolumeSerial = bytes(8, '\x31'),
        .rootFileId = bytes(16, '\x41'),
        .volumeKey = bytes(8, '\x31')},
      locatorOnly(0, QStringLiteral("C:/Scope/App"))};
    initial.volumes = {dedup::DiscoveryVolumeSeed{
      .volumeKey = bytes(8, '\x31'),
      .volumeSerial = bytes(8, '\x31'),
      .journalSupported = false}};
    initial.configurationDigest =
      dedup::DurableScanState::configurationDigest(initial.mediaMode, initial.scopes);
    QString error;
    const auto created =
      dedup::DurableScanState::createBaselineSession(database, initial, &error);
    QVERIFY2(created.has_value(), qPrintable(error));

    const qint64 rootId = scalar(
      database,
      QStringLiteral("SELECT id FROM scan_discovery_dirs WHERE session_id=%1").arg(created->id));
    QSqlQuery blockedDir(database);
    blockedDir.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_dirs(session_id,scope_ordinal,generation,relative_path,"
      "relative_path_key,volume_key,directory_file_id,parent_directory_id,state) "
      "VALUES(?,0,1,'Blocked',?,?,?,?,0)"));
    blockedDir.addBindValue(created->id);
    blockedDir.addBindValue(key(blocked));
    blockedDir.addBindValue(bytes(8, '\x31'));
    blockedDir.addBindValue(bytes(16, '\x53'));
    blockedDir.addBindValue(rootId);
    QVERIFY2(blockedDir.exec(), qPrintable(blockedDir.lastError().text()));
    const qint64 blockedId = blockedDir.lastInsertId().toLongLong();

    for (int i = 0; i < 6; ++i)
    {
      const QString rel = QStringLiteral("Blocked/f%1.jpg").arg(i);
      const QString abs = scope + QLatin1Char('/') + rel;
      QSqlQuery file(database);
      file.prepare(QStringLiteral(
        "INSERT INTO scan_discovery_files(session_id,directory_id,relative_path,path_key,"
        "volume_serial,file_id,media_type,state,created_ms,updated_ms) "
        "VALUES(?,?,?,?,?,?,1,0,1,1)"));
      file.addBindValue(created->id);
      file.addBindValue(blockedId);
      file.addBindValue(rel);
      file.addBindValue(key(abs));
      file.addBindValue(bytes(8, '\x31'));
      file.addBindValue(bytes(16, static_cast<char>('\x70' + i)));
      QVERIFY2(file.exec(), qPrintable(file.lastError().text()));
      QVERIFY(insertMembershipRow(database, created->id, key(abs), 1));
    }
    QVERIFY(exec(
      database,
      QStringLiteral("UPDATE scan_discovery_sessions SET discovered_candidates=6 WHERE id=%1")
        .arg(created->id)));

    dedup::DiscoverySessionSeed desired = initial;
    desired.authorizationEpoch = 2;
    desired.scopes.push_back(locatorOnly(1, blocked));
    desired.configurationDigest =
      dedup::DurableScanState::configurationDigest(desired.mediaMode, desired.scopes);

    int cancelChecks = 0;
    bool handled = false;
    bool changed = false;
    const auto reconciled = dedup::DurableScanState::reconcileIncludedScopes(
      database,
      desired,
      &handled,
      &changed,
      &error,
      [&cancelChecks]() {
        ++cancelChecks;
        return true;
      },
      2);
    QVERIFY(!reconciled.has_value());
    QVERIFY(handled);
    QVERIFY(changed);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(cancelChecks, 1);
    // Page 1 retired 2 of 6 files, left the exclusion durable, and failed the
    // candidate plan closed so a later resume never observes an un-debited count.
    QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files")), qint64{4});
    QCOMPARE(
      scalar(
        database,
        QStringLiteral(
          "SELECT candidate_count_valid FROM scan_discovery_sessions WHERE id=%1")
          .arg(created->id)),
      qint64{0});
    QCOMPARE(
      scalar(
        database,
        QStringLiteral(
          "SELECT COUNT(*) FROM scan_discovery_scopes WHERE session_id=%1 AND scope_kind=1")
          .arg(created->id)),
      qint64{2});

    for (int pass = 0;; ++pass)
    {
      QVERIFY2(pass < 16, "repairExcludedWork did not settle after cancelled reconcile.");
      const auto repaired =
        dedup::DurableScanState::repairExcludedWork(database, created->id, 1'024, &error);
      QVERIFY2(repaired.has_value(), qPrintable(error));
      if (!repaired->moreRemaining)
      {
        break;
      }
    }
    QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files")), qint64{0});
    QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs")), qint64{1});
  }
}

void DurableScanStateTests::exclusionAddClosesNonAsciiIssuesCaseBlind()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const auto key = [](const QString& locator) {
    return dedup::binaryPathKeyForDatabase(QStringView(locator)).value_or(QByteArray());
  };
  const QString scope = QStringLiteral("C:/Scope");
  const QString upperFolder = QStringLiteral("C:/Scope/Skip") + QChar(0x0141);
  const QString lowerFolder = QStringLiteral("C:/Scope/Skip") + QChar(0x0142);
  const QString deeper = upperFolder + QStringLiteral("/Sub");
  const QString sibling = upperFolder + QStringLiteral("-sibling");

  dedup::DiscoverySessionSeed initial;
  initial.generation = 1;
  initial.mediaMode = dedup::MediaMode::Both;
  initial.authorizationEpoch = 1;
  initial.scopes = {dedup::DiscoveryScopeSeed{
    .scopeKind = 0,
    .ordinal = 0,
    .locator = scope,
    .pathKey = key(scope),
    .rootVolumeSerial = bytes(8, '\x31'),
    .rootFileId = bytes(16, '\x41'),
    .volumeKey = bytes(8, '\x31')}};
  initial.volumes = {dedup::DiscoveryVolumeSeed{
    .volumeKey = bytes(8, '\x31'),
    .volumeSerial = bytes(8, '\x31'),
    .journalSupported = false}};
  initial.configurationDigest =
    dedup::DurableScanState::configurationDigest(initial.mediaMode, initial.scopes);
  QString error;
  const auto created =
    dedup::DurableScanState::createBaselineSession(database, initial, &error);
  QVERIFY2(created.has_value(), qPrintable(error));

  for (const QString& locator : {upperFolder, deeper, sibling})
  {
    QVERIFY(insertDirectoryIssue(
      database, created->id, key(scope), key(locator), scope, locator,
      QStringLiteral("Access denied.")));
  }

  dedup::DiscoverySessionSeed desired = initial;
  desired.authorizationEpoch = 2;
  desired.scopes.push_back(dedup::DiscoveryScopeSeed{
    .scopeKind = 1,
    .ordinal = 0,
    .locator = lowerFolder,
    .pathKey = key(lowerFolder),
    .rootVolumeSerial = QByteArray(8, '\0'),
    .rootFileId = QByteArray(16, '\0'),
    .volumeKey = QByteArrayLiteral("locator-only"),
    .enabled = true,
    .locatorOnly = true});
  desired.configurationDigest =
    dedup::DurableScanState::configurationDigest(desired.mediaMode, desired.scopes);

  bool handled = false;
  const auto reconciled = dedup::DurableScanState::reconcileIncludedScopes(
    database, desired, &handled, nullptr, &error);
  QVERIFY2(reconciled.has_value(), qPrintable(error));
  QVERIFY(handled);
  QCOMPARE(directoryIssueResolution(database, upperFolder), qint64{1});
  QCOMPARE(directoryIssueResolution(database, deeper), qint64{1});
  QCOMPARE(directoryIssueResolution(database, sibling), qint64{0});
}

void DurableScanStateTests::exclusionAddPrunesCachedRowsCaseBlindWithoutTouchingStage()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const auto key = [](const QString& locator) {
    return dedup::binaryPathKeyForDatabase(QStringView(locator)).value_or(QByteArray());
  };
  const auto locatorOnly = [&key](const int ordinal, const QString& locator) {
    return dedup::DiscoveryScopeSeed{
      .scopeKind = 1,
      .ordinal = ordinal,
      .locator = locator,
      .pathKey = key(locator),
      .rootVolumeSerial = QByteArray(8, '\0'),
      .rootFileId = QByteArray(16, '\0'),
      .volumeKey = QByteArrayLiteral("locator-only"),
      .enabled = true,
      .locatorOnly = true};
  };
  const QString scope = QStringLiteral("C:/Scope");
  const QString upperNonAscii = QStringLiteral("C:/Scope/Skip") + QChar(0x0141);
  const QString lowerNonAscii = QStringLiteral("C:/Scope/Skip") + QChar(0x0142);

  dedup::DiscoverySessionSeed initial;
  initial.generation = 1;
  initial.mediaMode = dedup::MediaMode::Both;
  initial.authorizationEpoch = 1;
  initial.scopes = {dedup::DiscoveryScopeSeed{
    .scopeKind = 0,
    .ordinal = 0,
    .locator = scope,
    .pathKey = key(scope),
    .rootVolumeSerial = bytes(8, '\x31'),
    .rootFileId = bytes(16, '\x41'),
    .volumeKey = bytes(8, '\x31')}};
  initial.volumes = {dedup::DiscoveryVolumeSeed{
    .volumeKey = bytes(8, '\x31'),
    .volumeSerial = bytes(8, '\x31'),
    .journalSupported = false}};
  initial.configurationDigest =
    dedup::DurableScanState::configurationDigest(initial.mediaMode, initial.scopes);
  QString error;
  const auto created =
    dedup::DurableScanState::createBaselineSession(database, initial, &error);
  QVERIFY2(created.has_value(), qPrintable(error));

  const QString excludedAscii1 = QStringLiteral("C:/Scope/Blocked/a.jpg");
  const QString excludedAscii2 = QStringLiteral("C:/Scope/BLOCKED/Sub/b.jpg");
  const QString excludedNonAscii = upperNonAscii + QStringLiteral("/c.jpg");
  const QString keepAsciiSibling = QStringLiteral("C:/Scope/Blocked-sibling/keep.jpg");
  const QString keepNonAsciiSibling = upperNonAscii + QStringLiteral("-sibling/keep.jpg");
  for (const QString& path :
       {excludedAscii1, excludedAscii2, excludedNonAscii, keepAsciiSibling, keepNonAsciiSibling})
  {
    QVERIFY(insertCachedFile(database, path));
  }

  const auto insertFindingAndRequeue = [&](const QString& path) {
    QSqlQuery finding(database);
    finding.prepare(QStringLiteral(
      "INSERT INTO cache_validation_findings("
      "path_key, path, scope_path_key, scope_locator, reason, detail, "
      "first_seen_ms, last_seen_ms, occurrence_count) VALUES(?, ?, ?, ?, 1, '', 1, 1, 1)"));
    finding.addBindValue(key(path));
    finding.addBindValue(path);
    finding.addBindValue(key(scope));
    finding.addBindValue(scope);
    if (!finding.exec())
    {
      return false;
    }
    QSqlQuery requeue(database);
    requeue.prepare(QStringLiteral(
      "INSERT INTO cache_validation_requeue("
      "path_key, path, reason, queued_ms, attempt_count, state, last_error) "
      "VALUES(?, ?, 2, 1, 0, 0, '')"));
    requeue.addBindValue(key(path));
    requeue.addBindValue(path);
    return requeue.exec();
  };
  QVERIFY(insertFindingAndRequeue(excludedAscii1));
  QVERIFY(insertFindingAndRequeue(excludedNonAscii));
  QVERIFY(insertFindingAndRequeue(keepAsciiSibling));
  QVERIFY(insertFindingAndRequeue(keepNonAsciiSibling));

  // Staged rows must remain untouched by reconcileIncludedScopes.
  QVERIFY(exec(
    database,
    QStringLiteral("INSERT INTO scan_runs(started_ms, finished_ms, media_mode, is_partial) "
                   "VALUES(1, 0, 2, 1)")));
  const qint64 stageRunId =
    scalar(database, QStringLiteral("SELECT MAX(id) FROM scan_runs"));
  qint64 stageDirId = 0;
  QString stageLeaf;
  QVERIFY(dedup::ensureFileDirectoryForPath(
    database, QStringLiteral("C:/Scope/Blocked/staged.jpg"), &stageDirId, &stageLeaf));
  QSqlQuery stageRow(database);
  stageRow.prepare(QStringLiteral(
    "INSERT INTO scan_stage_files(dir_id, leaf_name, hash, size_bytes, media_type, last_seen_run) "
    "VALUES(?, ?, X'', 1, 1, ?)"));
  stageRow.addBindValue(stageDirId);
  stageRow.addBindValue(stageLeaf);
  stageRow.addBindValue(stageRunId);
  QVERIFY2(stageRow.exec(), qPrintable(stageRow.lastError().text()));

  dedup::DiscoverySessionSeed desired = initial;
  desired.authorizationEpoch = 2;
  desired.scopes.push_back(locatorOnly(0, QStringLiteral("C:/Scope/blocked")));
  desired.scopes.push_back(locatorOnly(1, lowerNonAscii));
  desired.configurationDigest =
    dedup::DurableScanState::configurationDigest(desired.mediaMode, desired.scopes);

  bool handled = false;
  const auto reconciled = dedup::DurableScanState::reconcileIncludedScopes(
    database, desired, &handled, nullptr, &error);
  QVERIFY2(reconciled.has_value(), qPrintable(error));
  QVERIFY(handled);

  QCOMPARE(cachedFileCount(database, excludedAscii1), qint64{0});
  QCOMPARE(cachedFileCount(database, excludedAscii2), qint64{0});
  QCOMPARE(cachedFileCount(database, excludedNonAscii), qint64{0});
  QCOMPARE(cachedFileCount(database, keepAsciiSibling), qint64{1});
  QCOMPARE(cachedFileCount(database, keepNonAsciiSibling), qint64{1});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM cache_validation_findings")),
    qint64{2});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM cache_validation_requeue")),
    qint64{2});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_stage_files")), qint64{1});
}

void DurableScanStateTests::
  exclusionAddDebitsCheckedAndMultiSpellingMembershipAndBlocksRecoveryResurrection()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const auto key = [](const QString& locator) {
    return dedup::binaryPathKeyForDatabase(QStringView(locator)).value_or(QByteArray());
  };
  const auto locatorOnly = [&key](const int ordinal, const QString& locator) {
    return dedup::DiscoveryScopeSeed{
      .scopeKind = 1,
      .ordinal = ordinal,
      .locator = locator,
      .pathKey = key(locator),
      .rootVolumeSerial = QByteArray(8, '\0'),
      .rootFileId = QByteArray(16, '\0'),
      .volumeKey = QByteArrayLiteral("locator-only"),
      .enabled = true,
      .locatorOnly = true};
  };
  const QString scope = QStringLiteral("C:/Scope");
  const QString upperNonAscii = QStringLiteral("C:/Scope/Skip") + QChar(0x0141);
  const QString lowerNonAscii = QStringLiteral("C:/Scope/Skip") + QChar(0x0142);

  dedup::DiscoverySessionSeed initial;
  initial.generation = 1;
  initial.mediaMode = dedup::MediaMode::Both;
  initial.authorizationEpoch = 1;
  initial.scopes = {dedup::DiscoveryScopeSeed{
    .scopeKind = 0,
    .ordinal = 0,
    .locator = scope,
    .pathKey = key(scope),
    .rootVolumeSerial = bytes(8, '\x31'),
    .rootFileId = bytes(16, '\x41'),
    .volumeKey = bytes(8, '\x31')}};
  initial.volumes = {dedup::DiscoveryVolumeSeed{
    .volumeKey = bytes(8, '\x31'),
    .volumeSerial = bytes(8, '\x31'),
    .journalSupported = false}};
  initial.configurationDigest =
    dedup::DurableScanState::configurationDigest(initial.mediaMode, initial.scopes);
  QString error;
  const auto created =
    dedup::DurableScanState::createBaselineSession(database, initial, &error);
  QVERIFY2(created.has_value(), qPrintable(error));

  QVERIFY(insertMembershipRow(database, created->id, key(QStringLiteral("C:/Scope/Keep/k1.jpg")), 1, 1));
  QVERIFY(insertMembershipRow(database, created->id, key(QStringLiteral("C:/Scope/Keep/k2.jpg")), 1));
  QVERIFY(insertMembershipRow(database, created->id, key(QStringLiteral("C:/Scope/Blocked/a.jpg")), 1, 1));
  QVERIFY(insertMembershipRow(database, created->id, key(QStringLiteral("C:/Scope/BLOCKED/Sub/b.jpg")), 1, 1));
  QVERIFY(insertMembershipRow(database, created->id, key(upperNonAscii + QStringLiteral("/c.jpg")), 1, 1));
  QVERIFY(insertMembershipRow(database, created->id, key(upperNonAscii + QStringLiteral("/d.jpg")), 1));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_sessions SET candidate_plan_state=1, candidate_count_valid=1, "
      "discovered_candidates=6, unique_checked_count=4, unique_checked_count_valid=1 "
      "WHERE id=%1")
      .arg(created->id)));

  dedup::DiscoverySessionSeed desired = initial;
  desired.authorizationEpoch = 2;
  desired.scopes.push_back(locatorOnly(0, QStringLiteral("C:/Scope/blocked")));
  desired.scopes.push_back(locatorOnly(1, lowerNonAscii));
  desired.configurationDigest =
    dedup::DurableScanState::configurationDigest(desired.mediaMode, desired.scopes);

  bool handled = false;
  bool changed = false;
  const auto reconciled = dedup::DurableScanState::reconcileIncludedScopes(
    database, desired, &handled, &changed, &error);
  QVERIFY2(reconciled.has_value(), qPrintable(error));
  QVERIFY(handled);
  QVERIFY(changed);
  QCOMPARE(reconciled->candidatePlanState, dedup::DiscoveryCandidatePlanState::Closed);
  QVERIFY(reconciled->candidateCountValid);
  QCOMPARE(reconciled->discoveredCandidates, qint64{2});
  QCOMPARE(reconciled->uniqueCheckedCount, qint64{1});
  QVERIFY(reconciled->uniqueCheckedCountValid);
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_candidate_membership")),
    qint64{2});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_membership_prefixes")),
    qint64{1});

  // Interrupting and recovering the session afterwards must not resurrect the
  // removed excluded members into the next generation.
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_dirs SET state=2 WHERE session_id=%1")
      .arg(created->id)));
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_volumes SET state=1 WHERE session_id=%1")
      .arg(created->id)));
  QVERIFY2(
    dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_candidate_membership")),
    qint64{2});
}

void DurableScanStateTests::configurationClassificationDistinguishesResumeAndAffectedRestart()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();

  dedup::DiscoverySessionSeed initial;
  initial.mediaMode = dedup::MediaMode::Both;
  initial.authorizationEpoch = 1;
  initial.scopes = {dedup::DiscoveryScopeSeed{
    .scopeKind = 0,
    .ordinal = 0,
    .locator = QStringLiteral("C:/retained"),
    .pathKey = bytes(4, '\x21'),
    .rootVolumeSerial = bytes(8, '\x31'),
    .rootFileId = bytes(16, '\x41'),
    .volumeKey = bytes(8, '\x31')}};
  initial.volumes = {dedup::DiscoveryVolumeSeed{
    .volumeKey = bytes(8, '\x31'),
    .volumeSerial = bytes(8, '\x31'),
    .journalSupported = false}};
  initial.configurationDigest =
    dedup::DurableScanState::configurationDigest(initial.mediaMode, initial.scopes);

  QString error;
  const auto created =
    dedup::DurableScanState::createBaselineSession(database, initial, &error);
  QVERIFY2(created.has_value(), qPrintable(error));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_sessions SET state=5, coverage_state=1, completed_ms=updated_ms "
      "WHERE id=%1")
      .arg(created->id)));

  auto classification =
    dedup::DurableScanState::classifyConfiguration(database, initial, &error);
  QVERIFY2(classification.has_value(), qPrintable(error));
  QCOMPARE(
    classification->compatibility,
    dedup::DiscoveryConfigurationCompatibility::CompleteCompatible);

  dedup::DiscoverySessionSeed added = initial;
  added.scopes.push_back(dedup::DiscoveryScopeSeed{
    .scopeKind = 0,
    .ordinal = 1,
    .locator = QStringLiteral("C:/added"),
    .pathKey = bytes(4, '\x22'),
    .rootVolumeSerial = bytes(8, '\x31'),
    .rootFileId = bytes(16, '\x42'),
    .volumeKey = bytes(8, '\x31')});
  added.configurationDigest =
    dedup::DurableScanState::configurationDigest(added.mediaMode, added.scopes);
  classification =
    dedup::DurableScanState::classifyConfiguration(database, added, &error);
  QVERIFY2(classification.has_value(), qPrintable(error));
  QCOMPARE(
    classification->compatibility,
    dedup::DiscoveryConfigurationCompatibility::ResumeCompatible);

  dedup::DiscoverySessionSeed replaced = initial;
  replaced.scopes[0].rootFileId = bytes(16, '\x55');
  replaced.configurationDigest =
    dedup::DurableScanState::configurationDigest(replaced.mediaMode, replaced.scopes);
  classification =
    dedup::DurableScanState::classifyConfiguration(database, replaced, &error);
  QVERIFY2(classification.has_value(), qPrintable(error));
  QCOMPARE(
    classification->compatibility,
    dedup::DiscoveryConfigurationCompatibility::RestartAffected);

  dedup::DiscoverySessionSeed mediaChanged = initial;
  mediaChanged.mediaMode = dedup::MediaMode::Photos;
  mediaChanged.configurationDigest =
    dedup::DurableScanState::configurationDigest(mediaChanged.mediaMode, mediaChanged.scopes);
  classification =
    dedup::DurableScanState::classifyConfiguration(database, mediaChanged, &error);
  QVERIFY2(classification.has_value(), qPrintable(error));
  QCOMPARE(
    classification->compatibility,
    dedup::DiscoveryConfigurationCompatibility::RestartAffected);
}

void DurableScanStateTests::configurationDigestIncludesIntrinsicPolicyVersion()
{
  const dedup::DiscoveryScopeSeed scope{
    .scopeKind = 0,
    .ordinal = 0,
    .locator = QStringLiteral("C:/scope"),
    .pathKey = bytes(4, '\x21'),
    .rootVolumeSerial = bytes(8, '\x31'),
    .rootFileId = bytes(16, '\x41'),
    .volumeKey = bytes(8, '\x31'),
    .enabled = true,
    .locatorOnly = false,
  };
  const QVector<dedup::DiscoveryScopeSeed> scopes{scope};

  QCryptographicHash expected(QCryptographicHash::Sha256);
  expected.addData(QByteArray::number(static_cast<int>(dedup::MediaMode::Both)));
  const std::string_view policyTag = dedup::intrinsicPathPolicyVersionTag();
  expected.addData(QByteArrayLiteral("intrinsic-policy="));
  expected.addData(QByteArray(policyTag.data(), static_cast<qsizetype>(policyTag.size())));
  expected.addData(QByteArrayLiteral("\0"));
  expected.addData(dedup::intrinsicPathPolicyCompatibilityIdentity());
  expected.addData(QByteArrayLiteral("\0"));
  expected.addData(QByteArray(1, '\0'));
  expected.addData(scope.pathKey);
  expected.addData(scope.rootVolumeSerial);
  expected.addData(scope.rootFileId);

  QCOMPARE(
    dedup::DurableScanState::configurationDigest(dedup::MediaMode::Both, scopes),
    expected.result());
}

void DurableScanStateTests::storageReserveCalculationCannotOverflow()
{
  QCOMPARE(dedup::kDatabaseFreeSpaceReserveBytes, qint64{5} * 1024 * 1024 * 1024);
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();

  qint64 requiredFreeBytes = 0;
  QString error;
  QVERIFY(!dedup::DurableScanState::maintainStorageBounds(
    database,
    database.databaseName(),
    std::numeric_limits<qint64>::max(),
    &requiredFreeBytes,
    &error));
  QCOMPARE(requiredFreeBytes, std::numeric_limits<qint64>::max());
  QVERIFY(!error.isEmpty());
}

void DurableScanStateTests::configurableStorageReserveClampsAndBoundsOverflow()
{
  const auto resetReserve = qScopeGuard([]() {
    dedup::DurableScanState::setDatabaseFreeSpaceReserveBytes(
      dedup::kDatabaseFreeSpaceReserveBytes);
  });

  constexpr qint64 kGiB = 1024LL * 1024LL * 1024LL;
  QCOMPARE(
    dedup::DurableScanState::databaseFreeSpaceReserveBytes(),
    dedup::kDatabaseFreeSpaceReserveBytes);
  QCOMPARE(
    dedup::kMinDatabaseFreeSpaceReserveBytes,
    dedup::kCleanupFreeSpaceFloorBytes);
  QCOMPARE(dedup::kMaxDatabaseFreeSpaceReserveBytes, qint64{1000} * kGiB);
  QCOMPARE(dedup::kDatabaseFreeSpaceSliderMinGiB, 1.0);
  QCOMPARE(dedup::kDatabaseFreeSpaceSliderMaxGiB, 50.0);

  QCOMPARE(
    dedup::DurableScanState::clampDatabaseFreeSpaceReserveBytes(0),
    dedup::kMinDatabaseFreeSpaceReserveBytes);
  QCOMPARE(
    dedup::DurableScanState::clampDatabaseFreeSpaceReserveBytes(-1),
    dedup::kMinDatabaseFreeSpaceReserveBytes);
  QCOMPARE(
    dedup::DurableScanState::clampDatabaseFreeSpaceReserveBytes(
      std::numeric_limits<qint64>::max()),
    dedup::kMaxDatabaseFreeSpaceReserveBytes);

  dedup::DurableScanState::setDatabaseFreeSpaceReserveBytes(12 * kGiB);
  QCOMPARE(dedup::DurableScanState::databaseFreeSpaceReserveBytes(), 12 * kGiB);

  dedup::DurableScanState::setDatabaseFreeSpaceReserveBytes(
    dedup::kMaxDatabaseFreeSpaceReserveBytes);
  QCOMPARE(
    dedup::DurableScanState::databaseFreeSpaceReserveBytes(),
    dedup::kMaxDatabaseFreeSpaceReserveBytes);

  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();

  qint64 requiredFreeBytes = 0;
  QString error;
  QVERIFY(!dedup::DurableScanState::maintainStorageBounds(
    database,
    database.databaseName(),
    std::numeric_limits<qint64>::max(),
    &requiredFreeBytes,
    &error));
  QCOMPARE(requiredFreeBytes, std::numeric_limits<qint64>::max());
  QVERIFY(!error.isEmpty());
}

void DurableScanStateTests::rollingSlotAdmissionUsesConservativeBoundedPrediction()
{
  constexpr qint64 kMiB = 1024LL * 1024LL;
  const auto fallback = dedup::DurableScanState::evaluateRollingSlotAdmission(0, 4'096);
  QVERIFY(fallback.usedFallbackWalEstimate);
  QVERIFY(fallback.usedFallbackCandidateEstimate);
  QCOMPARE(fallback.effectiveP95WalBytesPerRow, dedup::kRollingWalFallbackBytesPerRow);
  QCOMPARE(
    fallback.effectiveP95PersistedCandidateBytes,
    dedup::kRollingCandidateFallbackBytes
      * dedup::kRollingPersistedCandidateSafetyMultiplier);
  QCOMPARE(fallback.predictedWalGrowthBytes, qint64{96} * kMiB);
  QCOMPARE(fallback.predictedStagingGrowthBytes, qint64{256} * kMiB);
  QCOMPARE(fallback.predictedPublicationGrowthBytes, qint64{128} * kMiB);
  QCOMPARE(fallback.predictedMainDatabaseGrowthBytes, qint64{384} * kMiB);
  QCOMPARE(fallback.twoSlotStorageGrowthBytes, qint64{192} * kMiB);
  QCOMPARE(fallback.projectedStorageGrowthBytes, qint64{576} * kMiB);
  QCOMPARE(fallback.twoSlotMemoryBytes, qint64{64} * kMiB);
  QVERIFY(fallback.fitsWalWithoutCheckpoint);
  QVERIFY(fallback.fitsWalAfterCheckpoint);
  QVERIFY(fallback.fitsMemoryBudget);

  const auto minimum = dedup::DurableScanState::evaluateRollingSlotAdmission(
    qint64{400} * kMiB, 4'096, 1'024, 2'048);
  QVERIFY(minimum.usedFallbackWalEstimate);
  QVERIFY(minimum.usedFallbackCandidateEstimate);
  QCOMPARE(minimum.predictedWalGrowthBytes, qint64{96} * kMiB);
  QCOMPARE(minimum.predictedWalBytes, qint64{496} * kMiB);
  QVERIFY(!minimum.fitsWalWithoutCheckpoint);

  const auto needsCheckpoint = dedup::DurableScanState::evaluateRollingSlotAdmission(
    qint64{420} * kMiB, 4'096, 1'024, 2'048);
  QCOMPARE(needsCheckpoint.predictedWalBytes, qint64{516} * kMiB);
  QVERIFY(!needsCheckpoint.fitsWalWithoutCheckpoint);
  QVERIFY(needsCheckpoint.fitsWalAfterCheckpoint);

  const auto learned = dedup::DurableScanState::evaluateRollingSlotAdmission(
    0, 4'096, 24LL * 1024LL, 12LL * 1024LL);
  QVERIFY(!learned.usedFallbackWalEstimate);
  QVERIFY(!learned.usedFallbackCandidateEstimate);
  QCOMPARE(learned.effectiveP95WalBytesPerRow, qint64{24} * 1024);
  QCOMPARE(learned.effectiveP95CandidateBytes, qint64{12} * 1024);
  QCOMPARE(learned.effectiveP95PersistedCandidateBytes, qint64{48} * 1024);
}

void DurableScanStateTests::rollingSlotAdmissionSaturatesAndEnforcesMemoryBudget()
{
  constexpr qint64 kMiB = 1024LL * 1024LL;
  const auto eightK = dedup::DurableScanState::evaluateRollingSlotAdmission(0, 8'192);
  QCOMPARE(eightK.predictedWalGrowthBytes, qint64{192} * kMiB);
  QCOMPARE(eightK.twoSlotMemoryBytes, qint64{128} * kMiB);
  QVERIFY(eightK.fitsMemoryBudget);

  const auto sixteenK = dedup::DurableScanState::evaluateRollingSlotAdmission(0, 16'384);
  QCOMPARE(sixteenK.predictedWalGrowthBytes, qint64{384} * kMiB);
  QCOMPARE(sixteenK.twoSlotMemoryBytes, qint64{256} * kMiB);
  QVERIFY(!sixteenK.fitsMemoryBudget);

  const auto saturated = dedup::DurableScanState::evaluateRollingSlotAdmission(
    std::numeric_limits<qint64>::max(),
    std::numeric_limits<qint64>::max(),
    std::numeric_limits<qint64>::max(),
    std::numeric_limits<qint64>::max());
  QCOMPARE(saturated.predictedWalGrowthBytes, std::numeric_limits<qint64>::max());
  QCOMPARE(saturated.predictedWalBytes, std::numeric_limits<qint64>::max());
  QCOMPARE(
    saturated.effectiveP95PersistedCandidateBytes,
    std::numeric_limits<qint64>::max());
  QCOMPARE(saturated.predictedStagingGrowthBytes, std::numeric_limits<qint64>::max());
  QCOMPARE(saturated.predictedPublicationGrowthBytes, std::numeric_limits<qint64>::max());
  QCOMPARE(saturated.predictedMainDatabaseGrowthBytes, std::numeric_limits<qint64>::max());
  QCOMPARE(saturated.twoSlotStorageGrowthBytes, std::numeric_limits<qint64>::max());
  QCOMPARE(saturated.projectedStorageGrowthBytes, std::numeric_limits<qint64>::max());
  QCOMPARE(saturated.twoSlotMemoryBytes, std::numeric_limits<qint64>::max());
  QVERIFY(!saturated.fitsWalAfterCheckpoint);
  QVERIFY(!saturated.fitsMemoryBudget);
}

void DurableScanStateTests::walSizeInspectionFailsClosedForInvalidSidecars()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString databasePath =
    QDir(directory.path()).filePath(QStringLiteral("cache.sqlite"));
  QFile databaseFile(databasePath);
  QVERIFY(databaseFile.open(QIODevice::WriteOnly));
  QCOMPARE(databaseFile.write("sqlite", 6), qint64{6});
  databaseFile.close();

  const auto noSidecar = dedup::DurableScanState::inspectWalFileSize(databasePath);
  QVERIFY2(noSidecar.known, qPrintable(noSidecar.errorMessage));
  QCOMPARE(noSidecar.bytes, qint64{0});

  const QString walPath = databasePath + QStringLiteral("-wal");
  QVERIFY(QDir().mkpath(walPath));
  const auto invalidSidecar = dedup::DurableScanState::inspectWalFileSize(databasePath);
  QVERIFY(!invalidSidecar.known);
  QVERIFY2(
    invalidSidecar.errorMessage.contains(QStringLiteral("not a regular sidecar")),
    qPrintable(invalidSidecar.errorMessage));

  const auto missingDatabase = dedup::DurableScanState::inspectWalFileSize(
    QDir(directory.path()).filePath(QStringLiteral("missing.sqlite")));
  QVERIFY(!missingDatabase.known);
  QVERIFY2(
    missingDatabase.errorMessage.contains(QStringLiteral("database file is unavailable")),
    qPrintable(missingDatabase.errorMessage));

  const auto memory = dedup::DurableScanState::inspectWalFileSize(QStringLiteral(":memory:"));
  QVERIFY2(memory.known, qPrintable(memory.errorMessage));
  QCOMPARE(memory.bytes, qint64{0});
}

void DurableScanStateTests::rollingPrecommitCheckpointsBeforePredictedWarning()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  QVERIFY(exec(database, QStringLiteral("PRAGMA journal_mode=WAL")));

  dedup::RollingSlotResourceAdmission admission;
  QString error;
  QVERIFY2(
    dedup::DurableScanState::prepareWalForRollingCommit(
      database,
      database.databaseName(),
      8'192,
      16LL * 1024LL,
      &admission,
      &error),
    qPrintable(error));
  QCOMPARE(admission.predictedWalGrowthBytes, qint64{192} * 1024 * 1024);
  QVERIFY(admission.fitsWalWithoutCheckpoint);

  QVERIFY(exec(
    database,
    QStringLiteral("INSERT INTO scan_runs(started_ms,media_mode,is_partial) VALUES(3,0,1)")));
  error.clear();
  QVERIFY2(
    dedup::DurableScanState::prepareWalForRollingCommit(
      database,
      database.databaseName(),
      4'096,
      76'458,
      &admission,
      &error),
    qPrintable(error));
  QVERIFY(admission.fitsWalWithoutCheckpoint);
  QVERIFY(QFileInfo(database.databaseName() + QStringLiteral("-wal")).size()
          < dedup::kMaximumWalBytesBeforePassiveCheckpoint);

  error.clear();
  QVERIFY(!dedup::DurableScanState::prepareWalForRollingCommit(
    database,
    database.databaseName(),
    8'192,
    40LL * 1024LL,
    &admission,
    &error));
  QVERIFY(error.contains(QStringLiteral("cannot remain below")));
}

void DurableScanStateTests::rollingPrecommitRejectsPinnedWalReader()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& writer = fixture.database();
  QVERIFY(exec(writer, QStringLiteral("PRAGMA journal_mode=WAL")));
  QVERIFY(exec(writer, QStringLiteral("PRAGMA wal_checkpoint(TRUNCATE)")));
  QVERIFY(exec(
    writer,
    QStringLiteral(
      "INSERT INTO scan_runs(started_ms,media_mode,is_partial) VALUES(1,0,1)")));

  const QString readerName =
    QStringLiteral("rolling_wal_reader_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  {
    QSqlDatabase reader = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), readerName);
    reader.setDatabaseName(writer.databaseName());
    QVERIFY2(reader.open(), qPrintable(reader.lastError().text()));
    QVERIFY(exec(reader, QStringLiteral("BEGIN")));
    QSqlQuery pinned(reader);
    QVERIFY(pinned.exec(QStringLiteral("SELECT COUNT(*) FROM scan_runs")));
    QVERIFY(pinned.next());

    QVERIFY(exec(
      writer,
      QStringLiteral(
        "INSERT INTO scan_runs(started_ms,media_mode,is_partial) VALUES(2,0,1)")));

    // 76,458 B/row predicts just under 448 MiB from an empty WAL. The live
    // WAL frames make the next commit cross the warning threshold, forcing the
    // precommit checkpoint while this reader pins an older snapshot.
    dedup::RollingSlotResourceAdmission admission;
    QString error;
    const dedup::RollingWalPreparationResult detailed =
      dedup::DurableScanState::prepareWalForRollingCommitDetailed(
        writer, writer.databaseName(), 4'096, 76'458);
    QCOMPARE(detailed.status, dedup::RollingWalPreparationStatus::PinnedReader);
    QVERIFY2(
      detailed.errorMessage.contains(QStringLiteral("pinned by an active reader")),
      qPrintable(detailed.errorMessage));
    QVERIFY(!detailed.admission.fitsWalWithoutCheckpoint);
    QVERIFY(detailed.admission.fitsWalAfterCheckpoint);

    // The compatibility wrapper exposes the same fail-closed result to older
    // callers while preserving the detailed pinned-reader classification for
    // the rolling worker.
    QVERIFY(!dedup::DurableScanState::prepareWalForRollingCommit(
      writer, writer.databaseName(), 4'096, 76'458, &admission, &error));
    QVERIFY2(error.contains(QStringLiteral("pinned by an active reader")), qPrintable(error));
    QVERIFY(!admission.fitsWalWithoutCheckpoint);
    QVERIFY(admission.fitsWalAfterCheckpoint);

    QVERIFY(exec(reader, QStringLiteral("ROLLBACK")));
    reader.close();
  }
  QSqlDatabase::removeDatabase(readerName);

  dedup::RollingSlotResourceAdmission retryAdmission;
  QString retryError;
  QVERIFY2(
    dedup::DurableScanState::prepareWalForRollingCommit(
      writer, writer.databaseName(), 4'096, 76'458, &retryAdmission, &retryError),
    qPrintable(retryError));
  QVERIFY(retryAdmission.fitsWalWithoutCheckpoint);
}

void DurableScanStateTests::rollingPrecommitTreatsSharedCacheTableLockAsReaderContention()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  QVERIFY(exec(database, QStringLiteral("PRAGMA journal_mode=WAL")));
  QVERIFY(exec(database, QStringLiteral("PRAGMA wal_checkpoint(TRUNCATE)")));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "INSERT INTO scan_runs(started_ms,media_mode,is_partial) VALUES"
      "(1,0,1),(2,0,1)")));

  // An unfinished statement on the checkpoint connection reproduces the
  // QSQLITE shared-cache spelling observed in the real scan.  SQLite returns
  // SQLITE_LOCKED here instead of a busy checkpoint tuple.
  QSqlQuery activeReader(database);
  QVERIFY(activeReader.exec(QStringLiteral("SELECT id FROM scan_runs ORDER BY id")));
  QVERIFY(activeReader.next());

  const dedup::RollingWalPreparationResult blocked =
    dedup::DurableScanState::prepareWalForRollingCommitDetailed(
      database, database.databaseName(), 4'096, 76'458);
  QCOMPARE(blocked.status, dedup::RollingWalPreparationStatus::PinnedReader);
  QVERIFY2(
    blocked.errorMessage.contains(QStringLiteral("locked"), Qt::CaseInsensitive),
    qPrintable(blocked.errorMessage));
  const dedup::RollingStoragePressureReliefResult reliefBlocked =
    dedup::DurableScanState::relieveRollingSlotStoragePressure(
      database, database.databaseName(), 1, 1);
  QCOMPARE(reliefBlocked.status, dedup::RollingWalPreparationStatus::PinnedReader);
  QVERIFY2(
    reliefBlocked.errorMessage.contains(QStringLiteral("locked"), Qt::CaseInsensitive),
    qPrintable(reliefBlocked.errorMessage));

  activeReader.finish();
  const dedup::RollingWalPreparationResult retry =
    dedup::DurableScanState::prepareWalForRollingCommitDetailed(
      database, database.databaseName(), 4'096, 76'458);
  QCOMPARE(retry.status, dedup::RollingWalPreparationStatus::Ready);
  QVERIFY2(retry.errorMessage.isEmpty(), qPrintable(retry.errorMessage));
}

void DurableScanStateTests::completionRequiresJournalFenceCatchup()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();

  dedup::DiscoverySessionSeed seed;
  seed.configurationDigest = bytes(32, '\x11');
  dedup::DiscoveryScopeSeed scope;
  scope.locator = QStringLiteral("C:/scope");
  scope.pathKey = bytes(8, '\x21');
  scope.rootVolumeSerial = bytes(8, '\x31');
  scope.rootFileId = bytes(16, '\x41');
  scope.volumeKey = bytes(8, '\x51');
  seed.scopes.push_back(scope);
  dedup::DiscoveryVolumeSeed volume;
  volume.volumeKey = scope.volumeKey;
  volume.volumeSerial = scope.rootVolumeSerial;
  volume.journalSupported = true;
  volume.journalId = bytes(8, '\x61');
  volume.baselineUsn = 100;
  seed.volumes.push_back(volume);

  QString error;
  const auto session = dedup::DurableScanState::createBaselineSession(database, seed, &error);
  QVERIFY2(session.has_value(), qPrintable(error));
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_dirs SET state=3 WHERE session_id=%1").arg(session->id)));
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_volumes SET fence_usn=110 WHERE session_id=%1")
      .arg(session->id)));

  QVERIFY(!dedup::DurableScanState::completeSession(database, session->id, &error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT coverage_state FROM scan_discovery_sessions WHERE id=%1")
        .arg(session->id)),
    qint64{0});

  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_volumes SET cursor_usn=110 WHERE session_id=%1")
      .arg(session->id)));
  error.clear();
  QVERIFY2(
    dedup::DurableScanState::completeSession(database, session->id, &error), qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT coverage_state FROM scan_discovery_sessions WHERE id=%1")
        .arg(session->id)),
    qint64{1});
}

void DurableScanStateTests::nonJournalCompletionRequiresUninterruptedConsistencyPass()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QSqlQuery volume(database);
  volume.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_volumes("
    "session_id, volume_key, volume_serial, journal_supported, baseline_usn, cursor_usn, "
    "fence_usn, state) VALUES(?, ?, ?, 0, 0, 0, 0, 0)"));
  volume.addBindValue(sessionId);
  volume.addBindValue(bytes(8, '\x21'));
  volume.addBindValue(bytes(8, '\x31'));
  QVERIFY2(volume.exec(), qPrintable(volume.lastError().text()));

  QString error;
  QVERIFY(!dedup::DurableScanState::completeSession(database, sessionId, &error));
  QVERIFY(error.contains(QStringLiteral("volumes=1")));
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_volumes SET state = 3 WHERE session_id = %1")
      .arg(sessionId)));
  error.clear();
  QVERIFY2(
    dedup::DurableScanState::completeSession(database, sessionId, &error), qPrintable(error));
}

void DurableScanStateTests::interruptedNonJournalConsistencyPassRestartsAtRoot()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QSqlQuery volume(database);
  volume.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_volumes("
    "session_id, volume_key, volume_serial, journal_supported, baseline_usn, cursor_usn, "
    "fence_usn, state) VALUES(?, ?, ?, 0, 0, 0, 0, 1)"));
  volume.addBindValue(sessionId);
  volume.addBindValue(bytes(8, '\x21'));
  volume.addBindValue(bytes(8, '\x31'));
  QVERIFY2(volume.exec(), qPrintable(volume.lastError().text()));
  QSqlQuery scope(database);
  scope.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_scopes("
    "session_id, scope_kind, ordinal, locator, path_key, root_volume_serial, "
    "root_file_id, volume_key, enabled) VALUES(?, 0, 0, 'E:/scope', ?, ?, ?, ?, 1)"));
  scope.addBindValue(sessionId);
  scope.addBindValue(bytes(4, '\x41'));
  scope.addBindValue(bytes(8, '\x31'));
  scope.addBindValue(bytes(16, '\x51'));
  scope.addBindValue(bytes(8, '\x21'));
  QVERIFY2(scope.exec(), qPrintable(scope.lastError().text()));
  QSqlQuery staleFrontier(database);
  staleFrontier.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id, scope_ordinal, generation, relative_path, relative_path_key, volume_key, "
    "directory_file_id, state) VALUES(?, 0, 1, 'already-visited', ?, ?, ?, 3)"));
  staleFrontier.addBindValue(sessionId);
  staleFrontier.addBindValue(bytes(4, '\x61'));
  staleFrontier.addBindValue(bytes(8, '\x21'));
  staleFrontier.addBindValue(bytes(16, '\x71'));
  QVERIFY2(staleFrontier.exec(), qPrintable(staleFrontier.lastError().text()));

  QString error;
  QVERIFY2(
    dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs")), qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE relative_path = '' AND state = 0")),
    qint64{1});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT coverage_state FROM scan_discovery_sessions")),
    qint64{0});
}

void DurableScanStateTests::intentionalRestartRecoveryPreservesDistinctMembership()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  QString error;
  const auto seeded = seedIncompleteTraversalRestartTarget(database, &error);
  QVERIFY2(seeded.has_value(), qPrintable(error));
  const IncompleteTraversalRestartSeed target = *seeded;

  // The location restart is a non-journal fallback marker, while the other
  // two enabled locations represent already committed journal and
  // non-journal membership in the same session.
  QVERIFY2(
    exec(
      database,
      QStringLiteral(
        "UPDATE scan_discovery_volumes SET journal_supported=0,journal_id=NULL,state=0 "
        "WHERE session_id=%1 AND volume_key=X'2222222222222222'")
        .arg(target.sessionId),
      &error),
    qPrintable(error));
  QVERIFY2(
    seedDistinctIncludedRestartScope(database, target.sessionId),
    "Could not seed the unrelated journal scope.");
  QVERIFY2(
    seedDistinctIncludedNonJournalRestartScope(database, target.sessionId),
    "Could not seed the unrelated non-journal scope.");
  QVERIFY2(
    exec(
      database,
      QStringLiteral(
        "UPDATE scan_discovery_volumes SET state=3 WHERE session_id=%1 "
        "AND volume_key IN (X'2323232323232323',X'2424242424242424')")
        .arg(target.sessionId),
      &error),
    qPrintable(error));

  const QByteArray journalOtherKey =
    dedup::binaryPathKeyForDatabase(QStringView(QStringLiteral("D:/other/retained.jpg"))).value();
  QVERIFY2(
    seedRestartMembership(database, target, journalOtherKey, &error),
    qPrintable(error));
  const QByteArray nonJournalMembership =
    dedup::binaryPathKeyForDatabase(QStringView(QStringLiteral("E:/other-nonjournal/other.jpg")))
      .value();
  QVERIFY(database.transaction());
  qint64 inserted = 0;
  QVERIFY2(
    dedup::DurableScanState::registerDiscoveryCandidatePathKeys(
      database, target.sessionId, {nonJournalMembership}, &inserted, &error),
    qPrintable(error));
  QCOMPARE(inserted, qint64{1});
  QVERIFY2(database.commit(), qPrintable(database.lastError().text()));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT discovered_candidates FROM scan_discovery_sessions WHERE id=%1")
        .arg(target.sessionId)),
    qint64{3});

  QVERIFY2(
    dedup::DurableScanState::restartIncompleteTraversalScope(
      database,
      target.sessionId,
      target.issueId,
      0,
      target.scopePathKey,
      target.rootFileId,
      target.volumeKey,
      &error),
    qPrintable(error));

  // Restarting one scope removes only the target prefix and keeps the same
  // open generation/count for the unrelated membership rows.
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT generation FROM scan_discovery_sessions WHERE id=%1")
        .arg(target.sessionId)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT discovered_candidates FROM scan_discovery_sessions WHERE id=%1")
        .arg(target.sessionId)),
    qint64{2});

  // Startup recovery must recognize the freshly reseeded root as intentional
  // pending work.  It must not roll the shared generation or discard the
  // unrelated journal/non-journal membership rows.
  QVERIFY2(
    dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT generation FROM scan_discovery_sessions WHERE id=%1")
        .arg(target.sessionId)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT discovered_candidates FROM scan_discovery_sessions WHERE id=%1")
        .arg(target.sessionId)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership "
        "WHERE session_id=%1 AND plan_generation=1")
        .arg(target.sessionId)),
    qint64{2});
  const QByteArray targetChildKey =
    dedup::binaryPathKeyForDatabase(QStringView(QStringLiteral("C:/scope/old-child"))).value();
  for (const QByteArray& pathKey : {targetChildKey, journalOtherKey, nonJournalMembership})
  {
    QCOMPARE(
      membershipCountForKey(database, target.sessionId, pathKey),
      pathKey == targetChildKey ? qint64{0} : qint64{1});
  }
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT state FROM scan_discovery_volumes WHERE session_id=%1 "
        "AND volume_key=X'2222222222222222'")
        .arg(target.sessionId)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1 "
        "AND scope_ordinal=0 AND generation=1 AND relative_path='' AND state=0")
        .arg(target.sessionId)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1 "
        "AND scope_ordinal=1 AND state=3")
        .arg(target.sessionId)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1 "
        "AND scope_ordinal=2 AND state=3")
        .arg(target.sessionId)),
    qint64{1});

  // The next ordinary admission can lease the repaired root without another
  // reset or generation rollover.
  const auto leased = dedup::DurableScanState::leaseNextDirectory(
    database, target.sessionId, bytes(16, '\x91'), &error);
  QVERIFY2(leased.has_value(), qPrintable(error));
  QCOMPARE(leased->scopeOrdinal, 0);
  QCOMPARE(leased->generation, 1);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT discovered_candidates FROM scan_discovery_sessions WHERE id=%1")
        .arg(target.sessionId)),
    qint64{2});
}

void DurableScanStateTests::admittedNonJournalFrontierStillRebasesAfterFreshRootShape()
{
  for (const int shape : {0, 1, 2, 3, 4, 5})
  {
    TemporaryDatabase fixture;
    QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
    QSqlDatabase& database = fixture.database();
    QString error;
    qint64 sessionId = 0;
    QVERIFY2(
      seedAdmittedNonJournalRecoveryShape(database, shape, &sessionId, &error),
      qPrintable(error));

    QVERIFY2(
      dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
    QCOMPARE(
      scalar(
        database,
        QStringLiteral("SELECT generation FROM scan_discovery_sessions WHERE id=%1")
          .arg(sessionId)),
      qint64{2});
    QCOMPARE(
      scalar(
        database,
        QStringLiteral(
          "SELECT discovered_candidates FROM scan_discovery_sessions WHERE id=%1")
          .arg(sessionId)),
      qint64{0});
    QCOMPARE(
      scalar(
        database,
        QStringLiteral(
          "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1 AND generation=2 "
          "AND scope_ordinal=0 AND relative_path='' AND relative_path_key=X'00' AND state=0")
          .arg(sessionId)),
      qint64{1});
    QCOMPARE(
      scalar(
        database,
        QStringLiteral(
          "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1 AND generation=1")
          .arg(sessionId)),
      qint64{0});
    QCOMPARE(
      scalar(
        database,
        QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool WHERE session_id=%1")
          .arg(sessionId)),
      qint64{0});
  }
}

void DurableScanStateTests::mixedFreshRestartAndAdmittedVolumeRebasesTogether()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  QString error;
  const auto seeded = seedIncompleteTraversalRestartTarget(database, &error);
  QVERIFY2(seeded.has_value(), qPrintable(error));
  const IncompleteTraversalRestartSeed target = *seeded;

  QVERIFY2(
    exec(
      database,
      QStringLiteral(
        "UPDATE scan_discovery_volumes SET journal_supported=0,journal_id=NULL,state=0 "
        "WHERE session_id=%1 AND volume_key=X'2222222222222222'")
        .arg(target.sessionId),
      &error),
    qPrintable(error));
  QVERIFY2(
    seedDistinctIncludedNonJournalRestartScope(database, target.sessionId),
    "Could not seed the second non-journal scope.");
  QVERIFY2(
    seedUnaffectedNonJournalRestartScope(database, target.sessionId),
    "Could not seed the unaffected non-journal scope.");
  QVERIFY2(
    seedDistinctIncludedRestartScope(database, target.sessionId),
    "Could not seed the unaffected journal scope.");
  QVERIFY2(
    exec(
      database,
      QStringLiteral(
        "UPDATE scan_discovery_volumes SET state=1 WHERE session_id=%1 "
        "AND volume_key=X'2424242424242424'")
        .arg(target.sessionId),
      &error),
    qPrintable(error));
  const qint64 admittedRootId = scalar(
    database,
    QStringLiteral(
      "SELECT id FROM scan_discovery_dirs WHERE session_id=%1 AND scope_ordinal=2")
      .arg(target.sessionId));
  QVERIFY(admittedRootId > 0);
  QVERIFY2(
    exec(
      database,
      QStringLiteral("UPDATE scan_discovery_dirs SET state=0 WHERE id=%1")
        .arg(admittedRootId),
      &error),
    qPrintable(error));
  QVERIFY2(
    insertSuccessorSpoolRow(
      database,
      target.sessionId,
      admittedRootId,
      QStringLiteral("mixed-admitted-spool.jpg"),
      QByteArrayLiteral("mixed-admitted-spool-key")),
    "Could not seed the admitted spool row.");

  const QByteArray journalMembership =
    dedup::binaryPathKeyForDatabase(QStringView(QStringLiteral("D:/other/retained.jpg"))).value();
  QVERIFY2(
    seedRestartMembership(database, target, journalMembership, &error),
    qPrintable(error));
  const QByteArray admittedMembership =
    dedup::binaryPathKeyForDatabase(QStringView(QStringLiteral("E:/other-nonjournal/admitted.jpg")))
      .value();
  const QByteArray unaffectedMembership =
    dedup::binaryPathKeyForDatabase(
      QStringView(QStringLiteral("F:/unaffected-nonjournal/retained.jpg")))
      .value();
  QVERIFY(database.transaction());
  qint64 inserted = 0;
  QVERIFY2(
    dedup::DurableScanState::registerDiscoveryCandidatePathKeys(
      database, target.sessionId, {admittedMembership, unaffectedMembership}, &inserted, &error),
    qPrintable(error));
  QCOMPARE(inserted, qint64{2});
  QVERIFY2(database.commit(), qPrintable(database.lastError().text()));

  QVERIFY2(
    dedup::DurableScanState::restartIncompleteTraversalScope(
      database,
      target.sessionId,
      target.issueId,
      0,
      target.scopePathKey,
      target.rootFileId,
      target.volumeKey,
      &error),
    qPrintable(error));

  // The target is now a clean intentional root, but the second volume has an
  // actual admitted spool row.  Recovery must select the session from the latter and then
  // rebuild every state=1 non-journal volume together while carrying the
  // unaffected non-journal scope into the new membership generation, never
  // leaving the target root stranded in generation 1 after the session advances.
  QVERIFY2(
    dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT generation FROM scan_discovery_sessions WHERE id=%1")
        .arg(target.sessionId)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1 AND generation=2 "
        "AND state=0 AND relative_path='' AND relative_path_key=X'00'")
        .arg(target.sessionId)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1 AND generation=1 "
        "AND scope_ordinal IN (0,2)")
        .arg(target.sessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT discovered_candidates FROM scan_discovery_sessions WHERE id=%1")
        .arg(target.sessionId)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership "
        "WHERE session_id=%1 AND plan_generation=2")
        .arg(target.sessionId)),
    qint64{2});
  for (const QByteArray& retainedKey : {
         journalMembership, unaffectedMembership})
  {
    QCOMPARE(membershipCountForKey(database, target.sessionId, retainedKey, 2), qint64{1});
  }
  for (const QByteArray& discardedKey : {
         dedup::binaryPathKeyForDatabase(QStringView(QStringLiteral("C:/scope/old-child")))
           .value(),
         admittedMembership})
  {
    QCOMPARE(membershipCountForKey(database, target.sessionId, discardedKey, 2), qint64{0});
  }
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT generation FROM scan_discovery_dirs WHERE session_id=%1 "
        "AND scope_ordinal=3")
        .arg(target.sessionId)),
    qint64{1});
}

void DurableScanStateTests::recoveryReopensCandidatePlanAfterNonJournalFrontierRebuild()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));

  QSqlQuery volume(database);
  volume.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_volumes("
    "session_id, volume_key, volume_serial, journal_supported, baseline_usn, cursor_usn, "
    "fence_usn, state) VALUES(?, ?, ?, 0, 0, 0, 0, 1)"));
  volume.addBindValue(sessionId);
  volume.addBindValue(bytes(8, '\x22'));
  volume.addBindValue(bytes(8, '\x33'));
  QVERIFY2(volume.exec(), qPrintable(volume.lastError().text()));

  QString error;
  QVERIFY(database.transaction());
  qint64 inserted = 0;
  QVERIFY2(
    dedup::DurableScanState::registerDiscoveryCandidatePathKeys(
      database, sessionId, {QByteArrayLiteral("before-recovery")}, &inserted, &error),
    qPrintable(error));
  QCOMPARE(inserted, qint64{1});
  QVERIFY2(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_sessions SET state=4, candidate_plan_state=1, "
      "candidate_count_valid=1, discovered_candidates=1 WHERE id=%1")
      .arg(sessionId),
    &error), qPrintable(error));
  QVERIFY2(database.commit(), qPrintable(database.lastError().text()));

  QVERIFY2(
    dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));

  // Rebuilding an abandoned non-journal frontier creates a new candidate
  // generation.  Its count is an empty but valid open plan until enumeration
  // repopulates the membership ledger; it must not remain permanently
  // invalid after the first process restart.
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT generation FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT candidate_plan_state FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT candidate_count_valid FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT discovered_candidates FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1 AND generation=2 "
        "AND relative_path='' AND state=0")
        .arg(sessionId)),
    qint64{1});
}

void DurableScanStateTests::fallbackMarkerAndAdmissionHistoryDoNotBlockBaseline()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  QString error;

  const dedup::DiscoverySessionSeed oldSeed = supersededGcSeed(1);
  const auto oldSession =
    dedup::DurableScanState::createBaselineSession(database, oldSeed, &error);
  QVERIFY2(oldSession.has_value(), qPrintable(error));
  const QByteArray rebuiltVolumeKey = oldSeed.volumes.constFirst().volumeKey;
  const QByteArray unaffectedVolumeKey = bytes(8, '\x6B');

  QVERIFY2(
    exec(
      database,
      QStringLiteral(
        "UPDATE scan_discovery_sessions SET state=4 WHERE id=%1")
        .arg(oldSession->id),
      &error),
    qPrintable(error));
  QVERIFY2(
    exec(
      database,
      QStringLiteral(
        "UPDATE scan_discovery_volumes SET state=1 "
        "WHERE session_id=%1 AND volume_key=X'%2'")
        .arg(oldSession->id)
        .arg(QString::fromLatin1(rebuiltVolumeKey.toHex())),
      &error),
    qPrintable(error));

  QSqlQuery unaffectedVolume(database);
  QVERIFY2(
    unaffectedVolume.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_volumes("
      "session_id,volume_key,volume_serial,journal_supported,journal_id," \
      "baseline_usn,cursor_usn,fence_usn,state) "
      "VALUES(?,?,?,0,NULL,0,0,0,0)")),
    qPrintable(unaffectedVolume.lastError().text()));
  unaffectedVolume.addBindValue(oldSession->id);
  unaffectedVolume.addBindValue(unaffectedVolumeKey);
  unaffectedVolume.addBindValue(unaffectedVolumeKey);
  QVERIFY2(unaffectedVolume.exec(), qPrintable(unaffectedVolume.lastError().text()));

  QSqlQuery admission(database);
  QVERIFY2(
    admission.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_volume_admission(" \
      "session_id,volume_key,directory_lease_count,file_lease_count,updated_ms) "
      "VALUES(?,?,?, ?,100)")),
    qPrintable(admission.lastError().text()));
  admission.addBindValue(oldSession->id);
  admission.addBindValue(rebuiltVolumeKey);
  admission.addBindValue(17);
  admission.addBindValue(23);
  QVERIFY2(admission.exec(), qPrintable(admission.lastError().text()));
  admission.finish();
  admission.addBindValue(oldSession->id);
  admission.addBindValue(unaffectedVolumeKey);
  admission.addBindValue(5);
  admission.addBindValue(7);
  QVERIFY2(admission.exec(), qPrintable(admission.lastError().text()));

  // The positive admission value forces the recovery classifier to recognize
  // the old fallback generation. Rebase must clear only that volume's
  // fairness history; the sibling volume's ordering history survives.
  QVERIFY2(
    dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT generation FROM scan_discovery_sessions WHERE id=%1")
        .arg(oldSession->id)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT directory_lease_count+file_lease_count "
        "FROM scan_discovery_volume_admission WHERE session_id=%1 AND volume_key=X'%2'")
        .arg(oldSession->id)
        .arg(QString::fromLatin1(rebuiltVolumeKey.toHex()))),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT directory_lease_count+file_lease_count "
        "FROM scan_discovery_volume_admission WHERE session_id=%1 AND volume_key=X'%2'")
        .arg(oldSession->id)
        .arg(QString::fromLatin1(unaffectedVolumeKey.toHex()))),
    qint64{12});

  // The rebuilt fallback marker is not an active lease. A new baseline can
  // retire this old session, while real directory/file/journal leases remain
  // covered by the separate blocker query and its existing regressions.
  // A second startup must recognize the freshly seeded root rather than
  // rebase it again because of historical admission on another volume.
  QVERIFY2(
    dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT generation FROM scan_discovery_sessions WHERE id=%1")
        .arg(oldSession->id)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT directory_lease_count+file_lease_count "
        "FROM scan_discovery_volume_admission WHERE session_id=%1 AND volume_key=X'%2'")
        .arg(oldSession->id)
        .arg(QString::fromLatin1(unaffectedVolumeKey.toHex()))),
    qint64{12});
  const auto newSession =
    dedup::DurableScanState::createBaselineSession(database, supersededGcSeed(2), &error);
  QVERIFY2(newSession.has_value(), qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_sessions WHERE id=%1")
        .arg(oldSession->id)),
    qint64{6});
}

void DurableScanStateTests::mixedJournalRecoveryPreservesJournalPlanAndRestartsOnlyFallbackVolume()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database, bytes(32, '\x6A'), 4);
  QVERIFY(sessionId > 0);

  const auto journalScopeKey =
    dedup::binaryPathKeyForDatabase(QStringView(u"C:/journal-scope"));
  const auto fallbackScopeKey =
    dedup::binaryPathKeyForDatabase(QStringView(u"D:/fallback-scope"));
  const auto journalFirstKey =
    dedup::binaryPathKeyForDatabase(QStringView(u"C:/journal-scope/first.jpg"));
  const auto journalSecondKey =
    dedup::binaryPathKeyForDatabase(QStringView(u"C:/journal-scope/deep/second.mov"));
  const auto fallbackOldKey =
    dedup::binaryPathKeyForDatabase(QStringView(u"D:/fallback-scope/old.jpg"));
  const auto fallbackNewKey =
    dedup::binaryPathKeyForDatabase(QStringView(u"D:/fallback-scope/new.jpg"));
  QVERIFY(journalScopeKey.has_value());
  QVERIFY(fallbackScopeKey.has_value());
  QVERIFY(journalFirstKey.has_value());
  QVERIFY(journalSecondKey.has_value());
  QVERIFY(fallbackOldKey.has_value());
  QVERIFY(fallbackNewKey.has_value());

  const QByteArray journalVolumeKey = bytes(8, '\x31');
  const QByteArray fallbackVolumeKey = bytes(8, '\x32');
  QSqlQuery volume(database);
  QVERIFY(volume.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_volumes("
    "session_id,volume_key,volume_serial,journal_supported,journal_id,"
    "baseline_usn,cursor_usn,fence_usn,state) VALUES(?,?,?,?,?,?,?,?,?)")));
  volume.bindValue(0, sessionId);
  volume.bindValue(1, journalVolumeKey);
  volume.bindValue(2, bytes(8, '\x41'));
  volume.bindValue(3, 1);
  volume.bindValue(4, bytes(8, '\x51'));
  volume.bindValue(5, 100);
  volume.bindValue(6, 120);
  volume.bindValue(7, 120);
  volume.bindValue(8, 3);
  QVERIFY2(volume.exec(), qPrintable(volume.lastError().text()));
  volume.finish();
  volume.bindValue(0, sessionId);
  volume.bindValue(1, fallbackVolumeKey);
  volume.bindValue(2, bytes(8, '\x42'));
  volume.bindValue(3, 0);
  volume.bindValue(4, QVariant());
  volume.bindValue(5, 0);
  volume.bindValue(6, 0);
  volume.bindValue(7, 0);
  volume.bindValue(8, 1);
  QVERIFY2(volume.exec(), qPrintable(volume.lastError().text()));

  QSqlQuery scope(database);
  QVERIFY(scope.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_scopes("
    "session_id,scope_kind,ordinal,locator,path_key,root_volume_serial,root_file_id,"
    "volume_key,enabled) VALUES(?,0,?,?,?,?,?,?,1)")));
  scope.bindValue(0, sessionId);
  scope.bindValue(1, 0);
  scope.bindValue(2, QStringLiteral("C:/journal-scope"));
  scope.bindValue(3, *journalScopeKey);
  scope.bindValue(4, bytes(8, '\x41'));
  scope.bindValue(5, bytes(16, '\x61'));
  scope.bindValue(6, journalVolumeKey);
  QVERIFY2(scope.exec(), qPrintable(scope.lastError().text()));
  scope.finish();
  scope.bindValue(0, sessionId);
  scope.bindValue(1, 1);
  scope.bindValue(2, QStringLiteral("D:/fallback-scope"));
  scope.bindValue(3, *fallbackScopeKey);
  scope.bindValue(4, bytes(8, '\x42'));
  scope.bindValue(5, bytes(16, '\x62'));
  scope.bindValue(6, fallbackVolumeKey);
  QVERIFY2(scope.exec(), qPrintable(scope.lastError().text()));

  QSqlQuery directory(database);
  QVERIFY(directory.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id,scope_ordinal,generation,relative_path,relative_path_key,volume_key,"
    "directory_file_id,state,lease_token,pending_file_jobs) "
    "VALUES(?,?,?,?,?,?,?,?,?,?)")));
  directory.bindValue(0, sessionId);
  directory.bindValue(1, 0);
  directory.bindValue(2, 1);
  directory.bindValue(3, QStringLiteral(""));
  directory.bindValue(4, QByteArray(1, '\0'));
  directory.bindValue(5, journalVolumeKey);
  directory.bindValue(6, bytes(16, '\x61'));
  directory.bindValue(7, 2);
  directory.bindValue(8, QVariant());
  directory.bindValue(9, 1);
  QVERIFY2(directory.exec(), qPrintable(directory.lastError().text()));
  const qint64 journalDirectoryId = directory.lastInsertId().toLongLong();
  QVERIFY(journalDirectoryId > 0);
  directory.finish();
  directory.bindValue(0, sessionId);
  directory.bindValue(1, 1);
  directory.bindValue(2, 1);
  directory.bindValue(3, QStringLiteral("interrupted"));
  directory.bindValue(4, QByteArrayLiteral("interrupted-directory"));
  directory.bindValue(5, fallbackVolumeKey);
  directory.bindValue(6, bytes(16, '\x62'));
  directory.bindValue(7, 1);
  directory.bindValue(8, bytes(16, '\x71'));
  directory.bindValue(9, 0);
  QVERIFY2(directory.exec(), qPrintable(directory.lastError().text()));

  QSqlQuery activeFile(database);
  QVERIFY(activeFile.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files("
    "session_id,directory_id,relative_path,path_key,volume_serial,file_id,"
    "media_type,size_bytes,created_ms,updated_ms) VALUES(?,?,?,?,?,?,1,1,100,100)")));
  activeFile.bindValue(0, sessionId);
  activeFile.bindValue(1, journalDirectoryId);
  activeFile.bindValue(2, QStringLiteral("first.jpg"));
  activeFile.bindValue(3, *journalFirstKey);
  activeFile.bindValue(4, bytes(8, '\x41'));
  activeFile.bindValue(5, bytes(16, '\x72'));
  QVERIFY2(activeFile.exec(), qPrintable(activeFile.lastError().text()));

  QString membershipError;
  QVERIFY2(
    dedup::DurableScanState::upsertCandidateMembershipKeys(
      database,
      sessionId,
      1,
      {*journalFirstKey, *journalSecondKey, *fallbackOldKey},
      nullptr,
      &membershipError,
      std::nullopt,
      false),
    qPrintable(membershipError));
  QVERIFY2(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_sessions SET candidate_plan_state=1,"
      "candidate_count_valid=1,discovered_candidates=3 WHERE id=%1")
      .arg(sessionId)), qPrintable(database.lastError().text()));

  QSqlQuery change(database);
  QVERIFY(change.prepare(QStringLiteral(
    "INSERT INTO scan_change_queue("
    "session_id,volume_key,usn,reason_mask,file_id,parent_file_id,change_kind,state,error) "
    "VALUES(?,?,121,1,?,?,1,0,'')")));
  change.bindValue(0, sessionId);
  change.bindValue(1, journalVolumeKey);
  change.bindValue(2, bytes(16, '\x73'));
  change.bindValue(3, bytes(16, '\x74'));
  QVERIFY2(change.exec(), qPrintable(change.lastError().text()));

  QString error;
  QVERIFY2(
    dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));

  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT generation FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT discovered_candidates FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT candidate_count_valid FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership "
        "WHERE session_id=%1 AND plan_generation=2")
        .arg(sessionId)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership "
        "WHERE session_id=%1 AND plan_generation=1")
        .arg(sessionId)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE directory_id=%1")
        .arg(journalDirectoryId)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_change_queue WHERE session_id=%1 "
        "AND volume_key=X'%2' AND state=0")
        .arg(sessionId)
        .arg(QString::fromLatin1(journalVolumeKey.toHex()))),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1 "
        "AND volume_key=X'%2' AND generation=2 AND relative_path='' AND state=0")
        .arg(sessionId)
        .arg(QString::fromLatin1(fallbackVolumeKey.toHex()))),
    qint64{1});

  QVERIFY(database.transaction());
  qint64 inserted = 0;
  QVERIFY2(
    dedup::DurableScanState::registerDiscoveryCandidatePathKeys(
      database, sessionId, {*fallbackOldKey, *fallbackNewKey}, &inserted, &error),
    qPrintable(error));
  QCOMPARE(inserted, qint64{2});
  QVERIFY2(database.commit(), qPrintable(database.lastError().text()));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT discovered_candidates FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{4});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership "
        "WHERE session_id=%1 AND plan_generation=2")
        .arg(sessionId)),
    qint64{4});
}

void DurableScanStateTests::recoveryPreservesCandidateCountAndSeedsLegacyLowerBound()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  QString error;

  // An ordinary directory lease is replayable and does not remove its
  // current-generation membership rows. Startup recovery must preserve the
  // live plan counter instead of returning the UI to zero/counting.
  const qint64 validSessionId = seedSession(database, bytes(32, '\x71'), 4);
  QVERIFY(validSessionId > 0);
  QVERIFY(seedIncludedScope(database, validSessionId));
  QVERIFY(seedVolumeAndDirectory(database, validSessionId));
  QVERIFY(database.transaction());
  qint64 inserted = 0;
  QVERIFY2(
    dedup::DurableScanState::registerDiscoveryCandidatePathKeys(
      database,
      validSessionId,
      {QByteArrayLiteral("valid-a"), QByteArrayLiteral("valid-b")},
      &inserted,
      &error),
    qPrintable(error));
  QCOMPARE(inserted, qint64{2});
  QVERIFY2(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET state=1,lease_token=zeroblob(16) "
      "WHERE session_id=%1")
      .arg(validSessionId),
    &error), qPrintable(error));
  QVERIFY2(database.commit(), qPrintable(database.lastError().text()));

  QVERIFY2(
    dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT discovered_candidates FROM scan_discovery_sessions WHERE id=%1")
        .arg(validSessionId)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT candidate_count_valid FROM scan_discovery_sessions WHERE id=%1")
        .arg(validSessionId)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE session_id=%1")
        .arg(validSessionId)),
    qint64{0});

  // Older v8 builds could preserve a current-generation membership ledger
  // while losing the incremental counter. Recovery reconstructs only a lower
  // bound and deliberately leaves the validity bit clear until the discovery
  // fence proves an exact total.
  const qint64 legacySessionId = seedSession(database, bytes(32, '\x72'), 4);
  QVERIFY(legacySessionId > 0);
  QVERIFY(seedIncludedScope(database, legacySessionId, QStringLiteral("D:/scope")));
  QString legacyMembershipError;
  QVERIFY2(
    dedup::DurableScanState::upsertCandidateMembershipKeys(
      database,
      legacySessionId,
      1,
      {QByteArrayLiteral("legacy-a"), QByteArrayLiteral("legacy-b"),
       QByteArrayLiteral("legacy-c")},
      nullptr,
      &legacyMembershipError,
      std::nullopt,
      false),
    qPrintable(legacyMembershipError));
  QVERIFY2(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_sessions SET candidate_plan_state=2,"
      "candidate_count_valid=0,discovered_candidates=0 WHERE id=%1")
      .arg(legacySessionId),
    &error), qPrintable(error));

  QVERIFY2(
    dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT discovered_candidates FROM scan_discovery_sessions WHERE id=%1")
        .arg(legacySessionId)),
    qint64{3});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT candidate_count_valid FROM scan_discovery_sessions WHERE id=%1")
        .arg(legacySessionId)),
    qint64{0});

  QVERIFY(database.transaction());
  inserted = 0;
  QVERIFY2(
    dedup::DurableScanState::registerDiscoveryCandidatePathKeys(
      database, legacySessionId, {QByteArrayLiteral("legacy-d")}, &inserted, &error),
    qPrintable(error));
  QCOMPARE(inserted, qint64{1});
  qint64 removed = 0;
  QVERIFY2(
    dedup::DurableScanState::removeDiscoveryCandidatePathKeys(
      database, legacySessionId, {QByteArrayLiteral("legacy-a")}, &removed, &error),
    qPrintable(error));
  QCOMPARE(removed, qint64{1});
  QVERIFY2(database.commit(), qPrintable(database.lastError().text()));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT discovered_candidates FROM scan_discovery_sessions WHERE id=%1")
        .arg(legacySessionId)),
    qint64{3});
}

void DurableScanStateTests::baselineRequiresVolumeStateForEveryEnabledRoot()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();

  dedup::DiscoverySessionSeed seed;
  seed.configurationDigest = bytes(32, '\x12');
  dedup::DiscoveryScopeSeed scope;
  scope.locator = QStringLiteral("C:/unfenced");
  scope.pathKey = bytes(8, '\x22');
  scope.rootVolumeSerial = bytes(8, '\x32');
  scope.rootFileId = bytes(16, '\x42');
  scope.volumeKey = bytes(8, '\x52');
  seed.scopes.push_back(scope);

  QString error;
  const auto session = dedup::DurableScanState::createBaselineSession(database, seed, &error);
  QVERIFY(!session.has_value());
  QVERIFY(!error.isEmpty());
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_sessions")), qint64{0});
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs")), qint64{0});
}

void DurableScanStateTests::mediaModeTransitionPreservesNarrowingAndReseedsWidening()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();

  dedup::DiscoverySessionSeed seed;
  seed.configurationDigest = bytes(32, '\x13');
  dedup::DiscoveryScopeSeed scope;
  scope.locator = QStringLiteral("C:/media");
  scope.pathKey = bytes(8, '\x23');
  scope.rootVolumeSerial = bytes(8, '\x33');
  scope.rootFileId = bytes(16, '\x43');
  scope.volumeKey = bytes(8, '\x53');
  seed.scopes.push_back(scope);
  dedup::DiscoveryVolumeSeed volume;
  volume.volumeKey = scope.volumeKey;
  volume.volumeSerial = scope.rootVolumeSerial;
  seed.volumes.push_back(volume);

  QString error;
  const auto session = dedup::DurableScanState::createBaselineSession(database, seed, &error);
  QVERIFY2(session.has_value(), qPrintable(error));
  const qint64 directoryId = scalar(
    database,
    QStringLiteral("SELECT id FROM scan_discovery_dirs WHERE session_id=%1").arg(session->id));
  QVERIFY(directoryId > 0);

  QSqlQuery jobs(database);
  QVERIFY(jobs.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files("
    "session_id,directory_id,relative_path,path_key,volume_serial,file_id,"
    "media_type,state,created_ms,updated_ms) VALUES(?,?,?,?,?,?,?,2,100,100)")));
  for (int mediaType = 1; mediaType <= 2; ++mediaType)
  {
    jobs.bindValue(0, session->id);
    jobs.bindValue(1, directoryId);
    jobs.bindValue(2, QStringLiteral("file-%1").arg(mediaType));
    jobs.bindValue(3, bytes(8, static_cast<char>('\x60' + mediaType)));
    jobs.bindValue(4, scope.rootVolumeSerial);
    jobs.bindValue(5, bytes(16, static_cast<char>('\x70' + mediaType)));
    jobs.bindValue(6, mediaType);
    QVERIFY2(jobs.exec(), qPrintable(jobs.lastError().text()));
  }
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_dirs SET state=3 WHERE id=%1").arg(directoryId)));

  QVERIFY2(
    dedup::DurableScanState::transitionMediaMode(
      database, session->id, dedup::MediaMode::Photos, bytes(32, '\x14'), &error),
    qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1")
        .arg(session->id)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT media_type FROM scan_discovery_files WHERE session_id=%1")
        .arg(session->id)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id=%1").arg(directoryId)),
    qint64{3});

  QVERIFY2(
    dedup::DurableScanState::transitionMediaMode(
      database, session->id, dedup::MediaMode::Both, bytes(32, '\x15'), &error),
    qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1")
        .arg(session->id)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE id=%1").arg(directoryId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1 AND generation=2")
        .arg(session->id)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT coverage_state FROM scan_discovery_sessions WHERE id=%1")
        .arg(session->id)),
    qint64{0});
}

void DurableScanStateTests::mediaModeWideningRetiresOldFrontierAndDeduplicatesCurrentGeneration()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();

  dedup::DiscoverySessionSeed seed;
  seed.configurationDigest = bytes(32, '\x16');
  seed.mediaMode = dedup::MediaMode::Photos;
  for (int ordinal = 0; ordinal < 2; ++ordinal)
  {
    dedup::DiscoveryScopeSeed scope;
    scope.ordinal = ordinal;
    scope.locator = QStringLiteral("C:/media-%1").arg(ordinal);
    scope.pathKey = bytes(8, static_cast<char>('\x26' + ordinal));
    scope.rootVolumeSerial = bytes(8, static_cast<char>('\x36' + ordinal));
    scope.rootFileId = bytes(16, static_cast<char>('\x46' + ordinal));
    scope.volumeKey = bytes(8, static_cast<char>('\x56' + ordinal));
    seed.scopes.push_back(scope);

    dedup::DiscoveryVolumeSeed volume;
    volume.volumeKey = scope.volumeKey;
    volume.volumeSerial = scope.rootVolumeSerial;
    seed.volumes.push_back(volume);
  }

  QString error;
  const auto session = dedup::DurableScanState::createBaselineSession(database, seed, &error);
  QVERIFY2(session.has_value(), qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1 AND generation=1")
        .arg(session->id)),
    qint64{2});

  QSqlQuery roots(database);
  QVERIFY(roots.prepare(QStringLiteral(
    "SELECT id FROM scan_discovery_dirs WHERE session_id=? AND generation=1 "
    "ORDER BY scope_ordinal")));
  roots.addBindValue(session->id);
  QVERIFY2(roots.exec(), qPrintable(roots.lastError().text()));
  QVector<qint64> rootIds;
  while (roots.next())
  {
    rootIds.push_back(roots.value(0).toLongLong());
  }
  QCOMPARE(rootIds.size(), 2);

  // Keep a child in the old frontier so the regression covers the full
  // subtree, not only the two duplicate root rows.
  QSqlQuery child(database);
  QVERIFY(child.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id,scope_ordinal,generation,relative_path,relative_path_key,"
    "volume_key,directory_file_id,parent_directory_id,state) "
    "VALUES(?,0,1,'nested',?,?,?, ?,0)")));
  child.addBindValue(session->id);
  child.addBindValue(QByteArrayLiteral("old-child-key"));
  child.addBindValue(seed.scopes.at(0).volumeKey);
  child.addBindValue(bytes(16, '\x66'));
  child.addBindValue(rootIds.constFirst());
  QVERIFY2(child.exec(), qPrintable(child.lastError().text()));

  QVERIFY2(seedCanonicalFile(database, session->id), qPrintable(error));
  QVERIFY(insertDirectoryIssue(
    database,
    session->id,
    seed.scopes.at(0).pathKey,
    QByteArrayLiteral("old-child-key"),
    seed.scopes.at(0).locator,
    QStringLiteral("C:/media-0/nested"),
    QStringLiteral("old frontier issue")));

  const QVector<QByteArray> paths{
    QByteArrayLiteral("media-path-a"), QByteArrayLiteral("media-path-b")};
  QVERIFY2(database.transaction(), qPrintable(database.lastError().text()));
  qint64 inserted = 0;
  QVERIFY2(
    dedup::DurableScanState::registerDiscoveryCandidatePathKeys(
      database, session->id, {paths.at(0), paths.at(0), paths.at(1), paths.at(1)}, &inserted, &error),
    qPrintable(error));
  QCOMPARE(inserted, qint64{2});
  QVERIFY2(database.commit(), qPrintable(database.lastError().text()));

  QVERIFY2(
    dedup::DurableScanState::transitionMediaMode(
      database, session->id, dedup::MediaMode::Both, bytes(32, '\x17'), &error),
    qPrintable(error));
  const auto widened = dedup::DurableScanState::sessionById(database, session->id, &error);
  QVERIFY2(widened.has_value(), qPrintable(error));
  QCOMPARE(widened->generation, 2);
  QCOMPARE(widened->mediaMode, dedup::MediaMode::Both);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT candidate_plan_state FROM scan_discovery_sessions WHERE id=%1")
        .arg(session->id)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT candidate_count_valid FROM scan_discovery_sessions WHERE id=%1")
        .arg(session->id)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT discovered_candidates FROM scan_discovery_sessions WHERE id=%1")
        .arg(session->id)),
    qint64{0});

  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1 AND generation=1")
        .arg(session->id)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1 AND generation=2")
        .arg(session->id)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM (SELECT scope_ordinal FROM scan_discovery_dirs "
        "WHERE session_id=%1 AND generation=2 GROUP BY scope_ordinal "
        "HAVING COUNT(*)<>1)")
        .arg(session->id)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1 "
        "AND generation=2 AND relative_path_key=X'00'")
        .arg(session->id)),
    qint64{2});

  // Widening resets the current count but retains retired membership history. Replaying
  // the same paths under the new generation must update each key once, not
  // fabricate duplicate candidates from the retired frontier.
  QVERIFY2(database.transaction(), qPrintable(database.lastError().text()));
  inserted = 0;
  QVERIFY2(
    dedup::DurableScanState::registerDiscoveryCandidatePathKeys(
      database, session->id, {paths.at(0), paths.at(0), paths.at(1), paths.at(1)}, &inserted, &error),
    qPrintable(error));
  QCOMPARE(inserted, qint64{2});
  QVERIFY2(database.commit(), qPrintable(database.lastError().text()));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership WHERE session_id=%1")
        .arg(session->id)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM (SELECT DISTINCT prefix_id,leaf_hash "
        "FROM scan_discovery_candidate_membership WHERE session_id=%1)")
        .arg(session->id)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership "
        "WHERE session_id=%1 AND plan_generation=2")
        .arg(session->id)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM (SELECT prefix_id,leaf_hash FROM scan_discovery_candidate_membership "
        "WHERE session_id=%1 AND plan_generation=2 GROUP BY prefix_id,leaf_hash HAVING COUNT(*)<>1)")
        .arg(session->id)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT discovered_candidates FROM scan_discovery_sessions WHERE id=%1")
        .arg(session->id)),
    qint64{2});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM files WHERE discovery_session_id=%1").arg(session->id)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues WHERE session_id=%1")
        .arg(session->id)),
    qint64{1});
}

void DurableScanStateTests::excludedWorkRepairIsBoundedIdempotentAndPreservesIssueHistory()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QSqlQuery exclusion(database);
  QVERIFY(exclusion.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_scopes("
    "session_id,scope_kind,ordinal,locator,path_key,root_volume_serial,"
    "root_file_id,volume_key,enabled) VALUES(?,1,0,?,?,?,?,?,1)")));
  exclusion.addBindValue(sessionId);
  exclusion.addBindValue(QStringLiteral("C:\\scope\\blocked"));
  exclusion.addBindValue(bytes(8, '\x24'));
  exclusion.addBindValue(bytes(8, '\x33'));
  exclusion.addBindValue(bytes(16, '\x56'));
  exclusion.addBindValue(bytes(8, '\x22'));
  QVERIFY2(exclusion.exec(), qPrintable(exclusion.lastError().text()));

  const qint64 rootId = scalar(
    database,
    QStringLiteral(
      "SELECT id FROM scan_discovery_dirs WHERE session_id=%1 AND relative_path=''")
      .arg(sessionId));
  QVERIFY(rootId > 0);
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_dirs SET state=2 WHERE id=%1").arg(rootId)));

  const auto insertDirectory = [&](const QString& relativePath,
                                   const QByteArray& pathKey,
                                   const QByteArray& fileId,
                                   const qint64 parentId) {
    QSqlQuery directory(database);
    directory.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_dirs("
      "session_id,scope_ordinal,generation,relative_path,relative_path_key,"
      "volume_key,directory_file_id,parent_directory_id,state) "
      "VALUES(?,0,1,?,?,?,?,?,0)"));
    directory.addBindValue(sessionId);
    directory.addBindValue(relativePath);
    directory.addBindValue(pathKey);
    directory.addBindValue(bytes(8, '\x22'));
    directory.addBindValue(fileId);
    directory.addBindValue(parentId);
    if (!directory.exec())
    {
      return qint64{0};
    }
    return directory.lastInsertId().toLongLong();
  };
  const qint64 blockedId =
    insertDirectory(QStringLiteral("blocked"), canonicalKey("C:/scope/blocked"), bytes(16, '\x71'), rootId);
  const qint64 blockedChildId = insertDirectory(
    QStringLiteral("blocked\\child"), canonicalKey("C:/scope/blocked/child"), bytes(16, '\x72'), blockedId);
  const qint64 siblingId = insertDirectory(
    QStringLiteral("blocked-sibling"), canonicalKey("C:/scope/blocked-sibling"), bytes(16, '\x73'), rootId);
  QVERIFY(blockedId > 0);
  QVERIFY(blockedChildId > 0);
  QVERIFY(siblingId > 0);

  const auto insertCandidate = [&](const qint64 directoryId,
                                   const QString& relativePath,
                                   const QByteArray& pathKey,
                                   const QByteArray& fileId,
                                   const bool spool) {
    QSqlQuery candidate(database);
    candidate.prepare(
      spool
        ? QStringLiteral(
            "INSERT INTO scan_discovery_file_spool("
            "session_id,directory_id,entry_kind,entry_key,relative_path,volume_serial,file_id,"
            "parent_volume_serial,parent_file_id,media_type,created_ms,updated_ms) "
            "VALUES(?,?,1,?,?,?,?,?,?,1,100,100)")
        : QStringLiteral(
            "INSERT INTO scan_discovery_files("
            "session_id,directory_id,relative_path,path_key,volume_serial,file_id,"
            "media_type,state,created_ms,updated_ms) VALUES(?,?,?,?,?,?,1,0,100,100)"));
    candidate.addBindValue(sessionId);
    candidate.addBindValue(directoryId);
    if (spool)
    {
      candidate.addBindValue(pathKey);
      candidate.addBindValue(relativePath);
    }
    else
    {
      candidate.addBindValue(relativePath);
      candidate.addBindValue(pathKey);
    }
    candidate.addBindValue(bytes(8, '\x33'));
    candidate.addBindValue(fileId);
    if (spool)
    {
      candidate.addBindValue(bytes(8, '\x33'));
      candidate.addBindValue(bytes(16, '\x55'));
    }
    return candidate.exec();
  };
  QVERIFY(insertCandidate(
    blockedId,
    QStringLiteral("blocked/a.jpg"),
    canonicalKey("C:/scope/blocked/a.jpg"),
    bytes(16, '\x74'),
    false));
  QVERIFY(insertCandidate(
    blockedChildId,
    QStringLiteral("blocked/child/b.jpg"),
    canonicalKey("C:/scope/blocked/child/b.jpg"),
    bytes(16, '\x75'),
    true));
  QVERIFY(insertCandidate(
    siblingId,
    QStringLiteral("blocked-sibling/keep.jpg"),
    canonicalKey("C:/scope/blocked-sibling/keep.jpg"),
    bytes(16, '\x76'),
    false));

  QVERIFY(exec(
    database,
    QStringLiteral(
      "INSERT INTO scan_directory_issues("
      "session_id,scope_ordinal,scope_path_key,directory_path_key,"
      "scope_locator,directory_locator,reason_category,reason_text,"
      "first_seen_ms,last_seen_ms,occurrence_count) "
      "VALUES(%1,0,X'21',X'%2','C:/scope','C:/scope/blocked',"
      "0,'Access denied',100,100,1)")
      .arg(sessionId)
      .arg(QString::fromLatin1(canonicalKey("C:/scope/blocked").toHex()))));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "INSERT INTO scan_directory_issues("
      "session_id,scope_ordinal,scope_path_key,directory_path_key,"
      "scope_locator,directory_locator,reason_category,reason_text,"
      "first_seen_ms,last_seen_ms,occurrence_count) "
      "VALUES(%1,0,X'21',X'%2','C:/scope','C:/scope/blocked-sibling',"
      "0,'Sibling access denied',100,100,1)")
      .arg(sessionId)
      .arg(QString::fromLatin1(canonicalKey("C:/scope/blocked-sibling").toHex()))));

  QVERIFY(exec(
    database,
    QStringLiteral(
      "INSERT INTO scan_runs(started_ms,finished_ms,media_mode,is_partial) "
      "VALUES(100,200,0,1)")));
  const qint64 runId = scalar(database, QStringLiteral("SELECT MAX(id) FROM scan_runs"));
  QVERIFY(runId > 0);
  const auto insertCached = [&](const QString& table, const QString& path, const int suffix) {
    qint64 dirId = 0;
    QString leafName;
    if (!dedup::ensureFileDirectoryForPath(database, path, &dirId, &leafName))
    {
      return false;
    }
    QSqlQuery cached(database);
    cached.prepare(QStringLiteral(
      "INSERT INTO %1("
      "dir_id,leaf_name,hash,size_bytes,media_type,last_seen_run,discovery_session_id) "
      "VALUES(?,?,?,?,0,?,?)")
                     .arg(table));
    cached.addBindValue(dirId);
    cached.addBindValue(leafName);
    cached.addBindValue(QCryptographicHash::hash(
      QByteArrayLiteral("durable-retired-") + QByteArray::number(suffix),
      QCryptographicHash::Sha256));
    cached.addBindValue(100 + suffix);
    cached.addBindValue(runId);
    cached.addBindValue(sessionId);
    return cached.exec();
  };
  int suffix = 1;
  for (const QString& table :
       {QStringLiteral("files"),
        QStringLiteral("scan_stage_files"),
        QStringLiteral("scan_publish_files")})
  {
    QVERIFY(insertCached(table, QStringLiteral("C:/scope/blocked"), suffix++));
    QVERIFY(insertCached(table, QStringLiteral("C:/scope/blocked/child/file.mov"), suffix++));
    QVERIFY(insertCached(table, QStringLiteral("C:/scope/blocked-sibling/keep.mov"), suffix++));
  }

  const auto insertChange = [&](const qint64 usn,
                                const QString& oldPath,
                                const QString& newPath,
                                const char identityByte) {
    const auto oldKey = dedup::binaryPathKeyForDatabase(QStringView(oldPath));
    const auto newKey = dedup::binaryPathKeyForDatabase(QStringView(newPath));
    if (!oldKey || !newKey)
    {
      return false;
    }
    QSqlQuery change(database);
    change.prepare(QStringLiteral(
      "INSERT INTO scan_change_queue("
      "session_id,volume_key,usn,reason_mask,file_id,parent_file_id,"
      "old_path_key,new_path_key,change_kind,state) "
      "VALUES(?,?,?,?,?,?,?,?,0,0)"));
    change.addBindValue(sessionId);
    change.addBindValue(bytes(8, '\x22'));
    change.addBindValue(usn);
    change.addBindValue(1);
    change.addBindValue(bytes(16, identityByte));
    change.addBindValue(bytes(16, '\x55'));
    change.addBindValue(*oldKey);
    change.addBindValue(*newKey);
    return change.exec();
  };
  QVERIFY(insertChange(
    101,
    QStringLiteral("C:/scope/blocked/old.mov"),
    QStringLiteral("C:/scope/blocked/new.mov"),
    '\x77'));
  QVERIFY(insertChange(
    102,
    QStringLiteral("C:/scope/blocked-sibling/old.mov"),
    QStringLiteral("C:/scope/blocked-sibling/new.mov"),
    '\x78'));

  // A newer failed compatible session and a newer active incompatible session
  // do not supersede the requested authoritative compatible session.
  QSqlQuery newerSession(database);
  QVERIFY(newerSession.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_sessions("
    "configuration_digest,generation,state,coverage_state,media_mode,"
    "authorization_epoch,created_ms,updated_ms) VALUES(?,2,6,0,0,1,200,200)")));
  newerSession.addBindValue(bytes(32, '\x11'));
  QVERIFY2(newerSession.exec(), qPrintable(newerSession.lastError().text()));
  newerSession.finish();
  QVERIFY(newerSession.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_sessions("
    "configuration_digest,generation,state,coverage_state,media_mode,"
    "authorization_epoch,created_ms,updated_ms) VALUES(?,1,0,0,0,1,300,300)")));
  newerSession.addBindValue(bytes(32, '\x12'));
  QVERIFY2(newerSession.exec(), qPrintable(newerSession.lastError().text()));

  QString error;
  int repairCalls = 0;
  bool moreRemaining = false;
  do
  {
    const auto repaired =
      dedup::DurableScanState::repairExcludedWork(database, sessionId, 2, &error);
    QVERIFY2(repaired.has_value(), qPrintable(error));
    QVERIFY(repaired->rowsRetired >= 0);
    QVERIFY(repaired->rowsRetired <= 2);
    moreRemaining = repaired->moreRemaining;
    ++repairCalls;
    QVERIFY2(repairCalls < 32, "Excluded-work repair did not converge.");
  } while (moreRemaining);
  QVERIFY(repairCalls > 1);

  const auto repeated =
    dedup::DurableScanState::repairExcludedWork(database, sessionId, 2, &error);
  QVERIFY2(repeated.has_value(), qPrintable(error));
  QCOMPARE(repeated->rowsRetired, qint64{0});
  QVERIFY(!repeated->moreRemaining);

  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs "
        "WHERE session_id=%1 AND replace(relative_path,'\\','/') "
        "LIKE 'blocked/%%' COLLATE NOCASE")
        .arg(sessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_change_queue WHERE session_id=%1")
        .arg(sessionId)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs "
        "WHERE session_id=%1 AND relative_path='blocked'")
        .arg(sessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs "
        "WHERE session_id=%1 AND relative_path='blocked-sibling'")
        .arg(sessionId)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_files "
        "WHERE session_id=%1")
        .arg(sessionId)),
    qint64{1});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_file_spool "
        "WHERE session_id=%1")
        .arg(sessionId)),
    qint64{0});
  const auto keepSplit = dedup::splitCanonicalFilePath(u"C:/scope/blocked-sibling/keep.mov");
  QVERIFY(keepSplit.has_value());
  for (const QString& table :
       {QStringLiteral("files"),
        QStringLiteral("scan_stage_files"),
        QStringLiteral("scan_publish_files")})
  {
    QCOMPARE(
      scalar(
        database,
        QStringLiteral("SELECT COUNT(*) FROM %1").arg(table)),
      qint64{1});
    QCOMPARE(
      scalar(
        database,
        QStringLiteral(
          "SELECT COUNT(*) FROM %1 t JOIN file_directories d ON d.dir_id=t.dir_id "
          "WHERE d.dir_key=X'%2' AND t.leaf_name='%3'")
          .arg(
            table,
            QString::fromLatin1(keepSplit->dirKey.toHex()),
            keepSplit->leafName)),
      qint64{1});
  }
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_directory_issues")),
    qint64{2});
  const dedup::DiscoveryProgress progress =
    dedup::DurableScanState::progress(database, sessionId, &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(progress.scopes.size(), 1);
  QCOMPARE(progress.scopes.constFirst().activeIssues, qint64{1});
  QCOMPARE(progress.volumes.size(), 1);
  QCOMPARE(progress.volumes.constFirst().activeIssues, qint64{1});
}

void DurableScanStateTests::excludedWorkRepairUsesIndexedCacheKeyLanes()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QSqlQuery exclusion(database);
  QVERIFY(exclusion.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_scopes("
    "session_id,scope_kind,ordinal,locator,path_key,root_volume_serial,"
    "root_file_id,volume_key,enabled) VALUES(?,1,0,?,?,?,?,?,1)")));
  exclusion.addBindValue(sessionId);
  exclusion.addBindValue(QStringLiteral("C:\\scope\\blocked"));
  exclusion.addBindValue(bytes(8, '\x24'));
  exclusion.addBindValue(bytes(8, '\x33'));
  exclusion.addBindValue(bytes(16, '\x56'));
  exclusion.addBindValue(bytes(8, '\x22'));
  QVERIFY2(exclusion.exec(), qPrintable(exclusion.lastError().text()));

  QVERIFY(exec(
    database,
    QStringLiteral(
      "INSERT INTO scan_runs(started_ms,finished_ms,media_mode,is_partial) "
      "VALUES(100,200,0,1)")));
  const qint64 runId = scalar(database, QStringLiteral("SELECT MAX(id) FROM scan_runs"));
  QVERIFY(runId > 0);

  // Keep most of the cache unrelated to the exclusion.  The repair query is
  // expected to seek the four affected key/path lanes rather than inspect
  // these 60,000 rows before applying its bounded deletion limit.
  qint64 unrelatedDirId = 0;
  QString unrelatedLeafIgnored;
  QString unrelatedDirError;
  QVERIFY2(
    dedup::ensureFileDirectoryForPath(
      database, u"C:/unrelated/0.bin", &unrelatedDirId, &unrelatedLeafIgnored, &unrelatedDirError),
    qPrintable(unrelatedDirError));
  QVERIFY2(database.transaction(), qPrintable(database.lastError().text()));
  QSqlQuery unrelated(database);
  QVERIFY(unrelated.prepare(QStringLiteral(
    "INSERT INTO files(dir_id,leaf_name,hash,size_bytes,media_type,last_seen_run,"
    "discovery_session_id) VALUES(?,?,?,?,0,?,?)")));
  bool unrelatedInserted = true;
  QString unrelatedError;
  for (int index = 0; index < 60'000; ++index)
  {
    unrelated.bindValue(0, unrelatedDirId);
    unrelated.bindValue(1, QStringLiteral("%1.bin").arg(index));
    unrelated.bindValue(2, QByteArray(32, static_cast<char>(index & 0xff)));
    unrelated.bindValue(3, 100 + index);
    unrelated.bindValue(4, runId);
    unrelated.bindValue(5, sessionId);
    if (!unrelated.exec())
    {
      unrelatedInserted = false;
      unrelatedError = unrelated.lastError().text();
      break;
    }
  }
  if (!unrelatedInserted)
  {
    database.rollback();
  }
  QVERIFY2(unrelatedInserted, qPrintable(unrelatedError));
  QVERIFY2(database.commit(), qPrintable(database.lastError().text()));

  struct CachedTarget
  {
    QString dirPath;
    QByteArray dirKey;
    QString leafName;
  };
  const QString excludedRoot = QStringLiteral("C:/scope/blocked");
  const auto rootSplit = dedup::splitCanonicalFilePath(QStringView(excludedRoot));
  const auto childSplit =
    dedup::splitCanonicalFilePath(u"C:/scope/blocked/child/canonical.jpg");
  QVERIFY(rootSplit.has_value());
  QVERIFY(childSplit.has_value());
  const QVector<CachedTarget> targets{
    {rootSplit->dirPath, rootSplit->dirKey, rootSplit->leafName},
    {childSplit->dirPath, childSplit->dirKey, childSplit->leafName},
    {QStringLiteral("c:\\SCOPE\\BLOCKED\\"),
     QByteArrayLiteral("legacy-key"),
     QStringLiteral("legacy.mov")},
    {QStringLiteral("C:/scope/blocked/"), QByteArray("WL\x01", 3), QStringLiteral("shortkey.bin")}};

  const auto insertCached = [&](const QString& table, const CachedTarget& target) {
    qint64 targetDirId = 0;
    QString targetDirError;
    if (!dedup::ensureFileDirectoryId(
          database, target.dirPath, target.dirKey, &targetDirId, &targetDirError))
    {
      return false;
    }
    QSqlQuery cached(database);
    cached.prepare(QStringLiteral(
      "INSERT INTO %1(dir_id,leaf_name,hash,size_bytes,media_type,last_seen_run,"
      "discovery_session_id) VALUES(?,?,?,?,0,?,?)")
                     .arg(table));
    cached.addBindValue(targetDirId);
    cached.addBindValue(target.leafName);
    cached.addBindValue(QCryptographicHash::hash(
      QByteArrayLiteral("excluded-repair-target")
        + (target.dirPath + target.leafName).toUtf8(),
      QCryptographicHash::Sha256));
    cached.addBindValue(100);
    cached.addBindValue(runId);
    cached.addBindValue(sessionId);
    return cached.exec();
  };
  const auto siblingSplit =
    dedup::splitCanonicalFilePath(u"C:/scope/blocked-sibling/keep.mov");
  QVERIFY(siblingSplit.has_value());
  const CachedTarget sibling{
    siblingSplit->dirPath, siblingSplit->dirKey, siblingSplit->leafName};
  for (const QString& table :
       {QStringLiteral("scan_stage_files"),
        QStringLiteral("scan_publish_files"),
        QStringLiteral("files")})
  {
    for (const CachedTarget& target : targets)
    {
      QVERIFY2(insertCached(table, target), qPrintable(database.lastError().text()));
    }
    QVERIFY2(insertCached(table, sibling), qPrintable(database.lastError().text()));
  }
  // Keep one non-canonical dir_key row in scan_stage_files so repair covers
  // malformed-key fallback alongside canonical directory ranges.
  const CachedTarget nonCanonicalStage{
    QStringLiteral("c:/SCOPE/BLOCKED/"),
    QByteArrayLiteral("legacy-stage-key"),
    QStringLiteral("legacy-text.mov")};
  QVERIFY2(insertCached(QStringLiteral("scan_stage_files"), nonCanonicalStage),
           qPrintable(database.lastError().text()));

  // Retain one pre-v9/orphaned stage row.  Current connections enforce the
  // scan-run foreign key, but repair must still be able to clean rows left by
  // an older connection (or a damaged cache) without silently dropping them
  // from the stage-run enumeration.
  QVERIFY(exec(database, QStringLiteral("PRAGMA foreign_keys=OFF")));
  qint64 orphanDirId = 0;
  QString orphanLeaf;
  QString orphanError;
  QVERIFY2(
    dedup::ensureFileDirectoryForPath(
      database, u"C:/scope/blocked/orphan.mov", &orphanDirId, &orphanLeaf, &orphanError),
    qPrintable(orphanError));
  QSqlQuery orphan(database);
  QVERIFY(orphan.prepare(QStringLiteral(
    "INSERT INTO scan_stage_files(dir_id,leaf_name,hash,size_bytes,media_type,last_seen_run,"
    "discovery_session_id) VALUES(?,?,?,?,0,?,?)")));
  orphan.addBindValue(orphanDirId);
  orphan.addBindValue(orphanLeaf);
  orphan.addBindValue(QCryptographicHash::hash(
    QByteArrayLiteral("excluded-repair-orphan"), QCryptographicHash::Sha256));
  orphan.addBindValue(100);
  orphan.addBindValue(qint64{999});
  orphan.addBindValue(sessionId);
  QVERIFY2(orphan.exec(), qPrintable(orphan.lastError().text()));
  orphan.finish();
  QVERIFY(exec(database, QStringLiteral("PRAGMA foreign_keys=ON")));

  const auto explainPlan = [&](const QString& statement, const QVariantList& values) {
    QSqlQuery plan(database);
    if (!plan.prepare(QStringLiteral("EXPLAIN QUERY PLAN ") + statement))
    {
      return QStringLiteral("ERROR: ") + plan.lastError().text();
    }
    for (int index = 0; index < values.size(); ++index)
    {
      plan.bindValue(index, values.at(index));
    }
    if (!plan.exec())
    {
      return QStringLiteral("ERROR: ") + plan.lastError().text();
    }
    QStringList details;
    while (plan.next())
    {
      details.push_back(plan.value(3).toString());
    }
    return details.join(QStringLiteral(" | "));
  };
  const auto range = dedup::directoryKeyRangeForScopePath(QStringView(excludedRoot));
  QVERIFY(range.has_value());

  const QString exactPlan = explainPlan(
    QStringLiteral(
      "DELETE FROM files WHERE rowid IN ("
      "SELECT w.rowid FROM files AS w "
      "WHERE (w.dir_id=(SELECT dir_id FROM file_directories WHERE dir_key=?) AND w.leaf_name=?) "
      "LIMIT ?)"),
    {childSplit->dirKey, childSplit->leafName, 1});
  QVERIFY2(exactPlan.contains(QStringLiteral("SEARCH"), Qt::CaseInsensitive), qPrintable(exactPlan));
  QVERIFY2(!exactPlan.contains(QStringLiteral("SCAN files"), Qt::CaseInsensitive), qPrintable(exactPlan));
  const QString prefixPlan = explainPlan(
    QStringLiteral(
      "DELETE FROM files WHERE rowid IN ("
      "SELECT w.rowid FROM files AS w "
      "WHERE (w.dir_id IN (SELECT dir_id FROM file_directories WHERE dir_key>=? AND dir_key<?)) "
      "LIMIT ?)"),
    {range->prefix, range->upper, 1});
  QVERIFY2(prefixPlan.contains(QStringLiteral("SEARCH"), Qt::CaseInsensitive), qPrintable(prefixPlan));
  QVERIFY2(!prefixPlan.contains(QStringLiteral("SCAN files"), Qt::CaseInsensitive), qPrintable(prefixPlan));
  const QString stageRunPlan = explainPlan(
    QStringLiteral("SELECT MIN(last_seen_run) FROM scan_stage_files"), {});
  QVERIFY2(
    stageRunPlan.contains(QStringLiteral("SEARCH"), Qt::CaseInsensitive),
    qPrintable(stageRunPlan));
  QVERIFY2(
    !stageRunPlan.contains(QStringLiteral("SCAN scan_stage_files"), Qt::CaseInsensitive),
    qPrintable(stageRunPlan));
  const QString stageContinuationPlan = explainPlan(
    QStringLiteral(
      "SELECT MIN(last_seen_run) FROM scan_stage_files WHERE last_seen_run > ?"),
    {runId});
  QVERIFY2(
    stageContinuationPlan.contains(QStringLiteral("SEARCH"), Qt::CaseInsensitive),
    qPrintable(stageContinuationPlan));
  QVERIFY2(
    !stageContinuationPlan.contains(QStringLiteral("SCAN scan_stage_files"), Qt::CaseInsensitive),
    qPrintable(stageContinuationPlan));
  const QString malformedDirKeyPredicate = QStringLiteral(
    "((d.dir_key<X'574C01' OR d.dir_key=X'574C01' OR d.dir_key>=X'574C02') "
    "AND (typeof(d.dir_key)<>'blob' OR length(d.dir_key)<4 OR substr(d.dir_key,1,3)<>X'574C01'))");
  const QString malformedPlan = explainPlan(
    QStringLiteral(
      "DELETE FROM files WHERE rowid IN (SELECT w.rowid FROM files AS w WHERE ("
      "w.dir_id IN (SELECT d.dir_id FROM file_directories AS d WHERE %1) "
      "AND EXISTS (SELECT 1 FROM file_directories AS d WHERE d.dir_id=w.dir_id "
      "AND %1 AND (replace(d.dir_path || w.leaf_name,'\\','/')=? COLLATE NOCASE OR "
      "replace(d.dir_path || w.leaf_name,'\\','/') LIKE ? ESCAPE '!' COLLATE NOCASE))) LIMIT ?)")
      .arg(malformedDirKeyPredicate),
    {excludedRoot, QStringLiteral("C:/scope/blocked/%"), 1});
  QVERIFY2(!malformedPlan.contains(QStringLiteral("SCAN files"), Qt::CaseInsensitive), qPrintable(malformedPlan));

  QString error;
  const auto repaired = dedup::DurableScanState::repairExcludedWork(
    database, sessionId, 4'096, &error);
  QVERIFY2(repaired.has_value(), qPrintable(error));
  QCOMPARE(repaired->rowsRetired, qint64{14});
  QVERIFY(!repaired->moreRemaining);

  for (const QString& table :
       {QStringLiteral("scan_stage_files"),
        QStringLiteral("scan_publish_files"),
        QStringLiteral("files")})
  {
    QCOMPARE(
      scalar(
        database,
        QStringLiteral(
          "SELECT COUNT(*) FROM %1 AS w "
          "JOIN file_directories AS dir ON dir.dir_id=w.dir_id "
          "WHERE (dir.dir_path || w.leaf_name)='C:/scope/blocked' COLLATE NOCASE OR "
          "replace(dir.dir_path || w.leaf_name,'\\','/') LIKE 'C:/scope/blocked/%%' COLLATE NOCASE")
          .arg(table)),
      qint64{0});
    QCOMPARE(
      scalar(
        database,
        QStringLiteral(
          "SELECT COUNT(*) FROM %1 AS w "
          "JOIN file_directories AS dir ON dir.dir_id=w.dir_id "
          "WHERE dir.dir_path='C:/scope/blocked-sibling/' AND w.leaf_name='keep.mov'")
          .arg(table)),
      qint64{1});
  }
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM files "
        "JOIN file_directories AS dir ON dir.dir_id=files.dir_id "
        "WHERE dir.dir_path LIKE 'C:/unrelated/%%'")),
    qint64{60'000});
  const auto repeated = dedup::DurableScanState::repairExcludedWork(
    database, sessionId, 4'096, &error);
  QVERIFY2(repeated.has_value(), qPrintable(error));
  QCOMPARE(repeated->rowsRetired, qint64{0});
  QVERIFY(!repeated->moreRemaining);
}

void DurableScanStateTests::excludedWorkRepairUsesBoundedCanonicalDirectoryRanges()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const qint64 rootId = scalar(
    database,
    QStringLiteral(
      "SELECT id FROM scan_discovery_dirs WHERE session_id=%1 AND relative_path='' LIMIT 1")
      .arg(sessionId));
  QVERIFY(rootId > 0);

  QSqlQuery exclusion(database);
  QVERIFY(exclusion.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_scopes("
    "session_id,scope_kind,ordinal,locator,path_key,root_volume_serial,"
    "root_file_id,volume_key,enabled) VALUES(?,1,0,?,?,?,?,?,1)")));
  exclusion.addBindValue(sessionId);
  exclusion.addBindValue(QStringLiteral("C:/scope/blocked"));
  exclusion.addBindValue(bytes(8, '\x24'));
  exclusion.addBindValue(bytes(8, '\x33'));
  exclusion.addBindValue(bytes(16, '\x56'));
  exclusion.addBindValue(bytes(8, '\x22'));
  QVERIFY2(exclusion.exec(), qPrintable(exclusion.lastError().text()));

  const QString excludedPath = QStringLiteral("C:/scope/blocked");
  const auto excludedKey = dedup::binaryPathKeyForDatabase(QStringView(excludedPath));
  QVERIFY(excludedKey.has_value());

  QSqlQuery directories(database);
  QVERIFY(directories.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id,scope_ordinal,generation,relative_path,relative_path_key,volume_key,"
    "directory_file_id,parent_directory_id,state) VALUES(?,0,1,?,?,?,?,?,0)")));
  QVERIFY(database.transaction());
  bool inserted = true;
  QString insertError;
  auto insertDirectory = [&](const QString& path, const QByteArray& pathKey,
                             const qint64 parentId, const int index) {
    QByteArray fileId = QByteArray::number(index).rightJustified(16, '0');
    directories.bindValue(0, sessionId);
    directories.bindValue(1, path);
    directories.bindValue(2, pathKey);
    directories.bindValue(3, bytes(8, '\x22'));
    directories.bindValue(4, fileId);
    directories.bindValue(5, parentId);
    if (!directories.exec())
    {
      insertError = directories.lastError().text();
      return false;
    }
    directories.finish();
    return true;
  };
  if (!insertDirectory(excludedPath, *excludedKey, rootId, 1))
  {
    inserted = false;
  }
  if (inserted && !insertDirectory(
        QStringLiteral("blocked/legacy"), QByteArray(1, '\x01'), rootId, 2))
  {
    inserted = false;
  }
  constexpr int kUnrelatedDirectories = 60'000;
  for (int index = 0; inserted && index < kUnrelatedDirectories; ++index)
  {
    const QString path = QStringLiteral("C:/scope/unrelated/%1").arg(index);
    const auto pathKey = dedup::binaryPathKeyForDatabase(QStringView(path));
    if (!pathKey || !insertDirectory(path, *pathKey, rootId, index + 2))
    {
      inserted = false;
      if (insertError.isEmpty())
      {
        insertError = QStringLiteral("Failed to encode or insert an unrelated directory.");
      }
      break;
    }
  }
  if (inserted)
  {
    inserted = database.commit();
    if (!inserted)
    {
      insertError = database.lastError().text();
    }
  }
  else
  {
    static_cast<void>(database.rollback());
  }
  QVERIFY2(inserted, qPrintable(insertError));
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_sessions SET generation=2 WHERE id=%1")
      .arg(sessionId)));
  // Retain a matching canonical frontier row in the current generation as
  // well.  Journal-backed rows from generation 1 and a rebuilt sibling from
  // generation 2 must both be repaired without widening either indexed seek
  // to a generation-independent path scan.
  QSqlQuery currentGenerationDirectory(database);
  QVERIFY(currentGenerationDirectory.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id,scope_ordinal,generation,relative_path,relative_path_key,volume_key,"
    "directory_file_id,parent_directory_id,state) VALUES(?,0,2,?,?,?,?,?,0)")));
  currentGenerationDirectory.addBindValue(sessionId);
  currentGenerationDirectory.addBindValue(excludedPath);
  currentGenerationDirectory.addBindValue(*excludedKey);
  currentGenerationDirectory.addBindValue(bytes(8, '\x22'));
  currentGenerationDirectory.addBindValue(bytes(16, '\x58'));
  currentGenerationDirectory.addBindValue(rootId);
  QVERIFY2(
    currentGenerationDirectory.exec(),
    qPrintable(currentGenerationDirectory.lastError().text()));
  const qint64 excludedDirectoryId = scalar(
    database,
    QStringLiteral(
      "SELECT id FROM scan_discovery_dirs WHERE session_id=%1 AND relative_path='C:/scope/blocked' "
      "LIMIT 1")
      .arg(sessionId));
  QVERIFY(excludedDirectoryId > 0);

  QSqlQuery file(database);
  QVERIFY(file.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files("
    "session_id,directory_id,relative_path,path_key,volume_serial,file_id,"
    "parent_volume_serial,parent_file_id,media_type,state,created_ms,updated_ms) "
    "VALUES(?,?,?,?,?,?,?, ?,1,0,100,100)")));
  file.addBindValue(sessionId);
  file.addBindValue(excludedDirectoryId);
  file.addBindValue(QStringLiteral("C:/scope/blocked/keep.jpg"));
  const auto filePathKey = dedup::binaryPathKeyForDatabase(
    QStringView(QStringLiteral("C:/scope/blocked/keep.jpg")));
  QVERIFY(filePathKey.has_value());
  file.addBindValue(*filePathKey);
  file.addBindValue(bytes(8, '\x33'));
  file.addBindValue(bytes(16, '\x57'));
  file.addBindValue(bytes(8, '\x33'));
  file.addBindValue(bytes(16, '\x56'));
  QVERIFY2(file.exec(), qPrintable(file.lastError().text()));
  file.finish();

  const auto explainPlan = [&](const QString& statement, const QVariantList& values) {
    QSqlQuery plan(database);
    if (!plan.prepare(QStringLiteral("EXPLAIN QUERY PLAN ") + statement))
    {
      return QStringLiteral("ERROR: ") + plan.lastError().text();
    }
    for (int index = 0; index < values.size(); ++index)
    {
      plan.bindValue(index, values.at(index));
    }
    if (!plan.exec())
    {
      return QStringLiteral("ERROR: ") + plan.lastError().text();
    }
    QStringList details;
    while (plan.next())
    {
      details.push_back(plan.value(3).toString());
    }
    return details.join(QStringLiteral(" | "));
  };
  const QByteArray upperKey = [&]() {
    QByteArray upper = *excludedKey;
    upper.append('/');
    upper.append('\0');
    qsizetype index = upper.size() - 1;
    while (index >= 0 && static_cast<unsigned char>(upper.at(index)) == 0xffU)
    {
      --index;
    }
    if (index >= 0)
    {
      upper[index] = static_cast<char>(static_cast<unsigned char>(upper.at(index)) + 1U);
      upper.truncate(index + 1);
    }
    return upper;
  }();
  const QString directoryPlan = explainPlan(
    QStringLiteral(
      "SELECT d.id FROM scan_discovery_dirs AS d WHERE d.session_id=? "
      "AND d.scope_ordinal=? AND d.generation=? AND length(d.relative_path_key)>=10 "
      "AND d.relative_path_key>=X'574C0101' AND d.relative_path_key<X'574C0103' "
      "AND d.relative_path_key>=? AND d.relative_path_key<? LIMIT ?"),
    {sessionId, 0, 1, *excludedKey, upperKey, 1});
  QVERIFY2(directoryPlan.contains(QStringLiteral("SEARCH"), Qt::CaseInsensitive),
           qPrintable(directoryPlan));
  QVERIFY2(!directoryPlan.contains(QStringLiteral("SCAN scan_discovery_dirs"), Qt::CaseInsensitive),
           qPrintable(directoryPlan));
  const QString rootSentinelPlan = explainPlan(
    QStringLiteral(
      "SELECT d.id FROM scan_discovery_dirs AS d WHERE d.session_id=? "
      "AND d.scope_ordinal=? AND d.generation=? "
      "AND d.relative_path_key<X'574C0101' "
      "AND (replace(d.relative_path,'\\','/')=? COLLATE NOCASE OR "
      "replace(d.relative_path,'\\','/') LIKE ? ESCAPE '!' COLLATE NOCASE) LIMIT ?"),
    {sessionId, 0, 1, QStringLiteral("blocked"), QStringLiteral("blocked/%"), 1});
  QVERIFY2(rootSentinelPlan.contains(QStringLiteral("SEARCH"), Qt::CaseInsensitive),
           qPrintable(rootSentinelPlan));
  QVERIFY2(!rootSentinelPlan.contains(QStringLiteral("SCAN scan_discovery_dirs"), Qt::CaseInsensitive),
           qPrintable(rootSentinelPlan));
  const QString generationPlan = explainPlan(
    QStringLiteral(
      "SELECT MIN(generation) FROM scan_discovery_dirs "
      "WHERE session_id=? AND scope_ordinal=?"),
    {sessionId, 0});
  QVERIFY2(generationPlan.contains(QStringLiteral("SEARCH"), Qt::CaseInsensitive),
           qPrintable(generationPlan));
  QVERIFY2(!generationPlan.contains(QStringLiteral("SCAN scan_discovery_dirs"), Qt::CaseInsensitive),
           qPrintable(generationPlan));
  const QString generationContinuationPlan = explainPlan(
    QStringLiteral(
      "SELECT MIN(generation) FROM scan_discovery_dirs "
      "WHERE session_id=? AND scope_ordinal=? AND generation>?"),
    {sessionId, 0, 1});
  QVERIFY2(
    generationContinuationPlan.contains(QStringLiteral("SEARCH"), Qt::CaseInsensitive),
    qPrintable(generationContinuationPlan));
  QVERIFY2(
    !generationContinuationPlan.contains(QStringLiteral("SCAN scan_discovery_dirs"), Qt::CaseInsensitive),
    qPrintable(generationContinuationPlan));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "CREATE TEMP TABLE dedup_excluded_directory_ids(directory_id INTEGER PRIMARY KEY) "
      "WITHOUT ROWID")));
  QVERIFY(exec(
    database,
    QStringLiteral("INSERT INTO temp.dedup_excluded_directory_ids VALUES(%1)")
      .arg(excludedDirectoryId)));
  const QString childPlan = explainPlan(
    QStringLiteral(
      "DELETE FROM scan_discovery_files WHERE id IN (SELECT work.id FROM "
      "temp.dedup_excluded_directory_ids AS affected CROSS JOIN scan_discovery_files AS work "
      "WHERE work.session_id=? AND work.directory_id=affected.directory_id LIMIT ?)"),
    {sessionId, 1});
  QVERIFY2(childPlan.contains(QStringLiteral("SEARCH"), Qt::CaseInsensitive),
           qPrintable(childPlan));
  QVERIFY2(!childPlan.contains(QStringLiteral("SCAN scan_discovery_files"), Qt::CaseInsensitive),
           qPrintable(childPlan));

  QString error;
  const auto repaired = dedup::DurableScanState::repairExcludedWork(
    database, sessionId, 4'096, &error);
  QVERIFY2(repaired.has_value(), qPrintable(error));
  // Both generations of the canonical directory, its file, and the
  // sentinel-lane row below the canonical key space.
  QCOMPARE(repaired->rowsRetired, qint64{4});
  QVERIFY(!repaired->moreRemaining);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs WHERE id=%1")
        .arg(excludedDirectoryId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE directory_id=%1")
        .arg(excludedDirectoryId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1 "
        "AND replace(relative_path,'\\','/') LIKE 'C:/scope/unrelated/%%'")
        .arg(sessionId)),
    qint64{kUnrelatedDirectories});
  const auto repeated = dedup::DurableScanState::repairExcludedWork(
    database, sessionId, 4'096, &error);
  QVERIFY2(repeated.has_value(), qPrintable(error));
  QCOMPARE(repeated->rowsRetired, qint64{0});
  QVERIFY(!repeated->moreRemaining);
}

void DurableScanStateTests::excludedWorkRepairLeafPageAvoidsDepthSortAndPreservesParentSemantics()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const qint64 rootId = scalar(
    database,
    QStringLiteral(
      "SELECT id FROM scan_discovery_dirs WHERE session_id=%1 AND relative_path='' LIMIT 1")
      .arg(sessionId));
  QVERIFY(rootId > 0);

  const QString excludedRoot = QStringLiteral("C:/scope/blocked");
  const auto excludedRootKey = dedup::binaryPathKeyForDatabase(QStringView(excludedRoot));
  QVERIFY(excludedRootKey.has_value());
  QSqlQuery exclusion(database);
  QVERIFY(exclusion.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_scopes("
    "session_id,scope_kind,ordinal,locator,path_key,root_volume_serial,"
    "root_file_id,volume_key,enabled) VALUES(?,1,0,?,?,?,?,?,1)")));
  exclusion.addBindValue(sessionId);
  exclusion.addBindValue(excludedRoot);
  exclusion.addBindValue(*excludedRootKey);
  exclusion.addBindValue(bytes(8, '\x33'));
  exclusion.addBindValue(bytes(16, '\x66'));
  exclusion.addBindValue(bytes(8, '\x22'));
  QVERIFY2(exclusion.exec(), qPrintable(exclusion.lastError().text()));

  // Keep a large unrelated frontier in the same session.  The matching leaf
  // page must remain bounded and must not pay for a depth sort over all these
  // directories before applying LIMIT.
  QVERIFY2(database.transaction(), qPrintable(database.lastError().text()));
  QSqlQuery unrelated(database);
  QVERIFY(unrelated.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id,scope_ordinal,generation,relative_path,relative_path_key,"
    "volume_key,directory_file_id,state,pending_file_jobs) "
    "VALUES(?,0,1,?,?,?,?,2,0)")));
  bool unrelatedInserted = true;
  QString unrelatedError;
  for (int index = 0; index < 60'000; ++index)
  {
    unrelated.bindValue(0, sessionId);
    unrelated.bindValue(1, QStringLiteral("unrelated/%1").arg(index));
    unrelated.bindValue(2, QByteArrayLiteral("unrelated-") + QByteArray::number(index));
    unrelated.bindValue(3, bytes(8, '\x22'));
    unrelated.bindValue(4, QByteArray(16, static_cast<char>(index & 0xff)));
    if (!unrelated.exec())
    {
      unrelatedInserted = false;
      unrelatedError = unrelated.lastError().text();
      break;
    }
  }
  if (!unrelatedInserted)
  {
    database.rollback();
  }
  QVERIFY2(unrelatedInserted, qPrintable(unrelatedError));
  QVERIFY2(database.commit(), qPrintable(database.lastError().text()));

  QSqlQuery parent(database);
  QVERIFY(parent.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id,scope_ordinal,generation,relative_path,relative_path_key,"
    "volume_key,directory_file_id,parent_directory_id,state,pending_file_jobs) "
    "VALUES(?,0,1,?,?,?,?,?,2,0)")));
  parent.bindValue(0, sessionId);
  parent.bindValue(1, QStringLiteral("blocked/a"));
  parent.bindValue(2, canonicalKey("C:/scope/blocked/a"));
  parent.bindValue(3, bytes(8, '\x22'));
  parent.bindValue(4, bytes(16, '\x67'));
  parent.bindValue(5, rootId);
  QVERIFY2(parent.exec(), qPrintable(parent.lastError().text()));
  const qint64 parentAId = parent.lastInsertId().toLongLong();
  QVERIFY(parentAId > 0);

  QSqlQuery child(database);
  QVERIFY(child.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id,scope_ordinal,generation,relative_path,relative_path_key,"
    "volume_key,directory_file_id,parent_directory_id,state,pending_file_jobs) "
    "VALUES(?,0,1,?,?,?,?,?,2,0)")));
  child.bindValue(0, sessionId);
  child.bindValue(1, QStringLiteral("blocked/a/leaf"));
  child.bindValue(2, canonicalKey("C:/scope/blocked/a/leaf"));
  child.bindValue(3, bytes(8, '\x22'));
  child.bindValue(4, bytes(16, '\x68'));
  child.bindValue(5, parentAId);
  QVERIFY2(child.exec(), qPrintable(child.lastError().text()));

  QSqlQuery parentB(database);
  QVERIFY(parentB.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id,scope_ordinal,generation,relative_path,relative_path_key,"
    "volume_key,directory_file_id,parent_directory_id,state,pending_file_jobs) "
    "VALUES(?,0,1,?,?,?,?,?,2,0)")));
  parentB.bindValue(0, sessionId);
  parentB.bindValue(1, QStringLiteral("blocked/b"));
  parentB.bindValue(2, canonicalKey("C:/scope/blocked/b"));
  parentB.bindValue(3, bytes(8, '\x22'));
  parentB.bindValue(4, bytes(16, '\x69'));
  parentB.bindValue(5, rootId);
  QVERIFY2(parentB.exec(), qPrintable(parentB.lastError().text()));
  const qint64 parentBId = parentB.lastInsertId().toLongLong();
  QVERIFY(parentBId > 0);

  QSqlQuery childB(database);
  QVERIFY(childB.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id,scope_ordinal,generation,relative_path,relative_path_key,"
    "volume_key,directory_file_id,parent_directory_id,state,pending_file_jobs) "
    "VALUES(?,0,1,?,?,?,?,?,2,0)")));
  childB.bindValue(0, sessionId);
  childB.bindValue(1, QStringLiteral("blocked/b/leaf"));
  childB.bindValue(2, canonicalKey("C:/scope/blocked/b/leaf"));
  childB.bindValue(3, bytes(8, '\x22'));
  childB.bindValue(4, bytes(16, '\x6a'));
  childB.bindValue(5, parentBId);
  QVERIFY2(childB.exec(), qPrintable(childB.lastError().text()));

  const auto explainPlan = [&](const QString& statement) {
    QSqlQuery plan(database);
    if (!plan.exec(QStringLiteral("EXPLAIN QUERY PLAN ") + statement))
    {
      return QStringLiteral("ERROR: ") + plan.lastError().text();
    }
    QStringList details;
    while (plan.next())
    {
      details.push_back(plan.value(3).toString());
    }
    return details.join(QStringLiteral(" | "));
  };
  const QString leafPredicate = QStringLiteral(
    "d.session_id=%1 AND d.scope_ordinal=0 AND ("
    "replace(d.relative_path,'\\','/')='blocked' COLLATE NOCASE OR "
    "replace(d.relative_path,'\\','/') LIKE 'blocked/%%' ESCAPE '!' COLLATE NOCASE) ")
                                  .arg(sessionId);
  QVERIFY(exec(
    database,
    QStringLiteral(
      "CREATE TEMP TABLE dedup_excluded_directory_page("
      "directory_id INTEGER PRIMARY KEY,parent_directory_id INTEGER) WITHOUT ROWID")));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "INSERT INTO temp.dedup_excluded_directory_page(directory_id,parent_directory_id) "
      "VALUES(999999,NULL)")));
  const QString pagePlan = explainPlan(
    QStringLiteral(
      "INSERT INTO temp.dedup_excluded_directory_page(directory_id,parent_directory_id) "
      "SELECT d.id,d.parent_directory_id FROM scan_discovery_dirs AS d "
      "WHERE %1"
      "AND NOT EXISTS(SELECT 1 FROM scan_discovery_dirs AS child "
      "WHERE child.parent_directory_id=d.id) "
      "AND NOT EXISTS(SELECT 1 FROM scan_discovery_files AS file "
      "WHERE file.directory_id=d.id) "
      "AND NOT EXISTS(SELECT 1 FROM scan_discovery_file_spool AS spool "
      "WHERE spool.session_id=d.session_id AND spool.directory_id=d.id) "
      "LIMIT 1")
      .arg(leafPredicate));
  QVERIFY2(
    !pagePlan.contains(QStringLiteral("USE TEMP B-TREE"), Qt::CaseInsensitive),
    qPrintable(pagePlan));
  const QString deletePlan = explainPlan(
    QStringLiteral(
      "DELETE FROM scan_discovery_dirs WHERE id IN("
      "SELECT directory_id FROM temp.dedup_excluded_directory_page)"));
  QVERIFY2(
    deletePlan.contains(QStringLiteral("INTEGER PRIMARY KEY"), Qt::CaseInsensitive),
    qPrintable(deletePlan));
  QVERIFY2(
    !deletePlan.contains(QStringLiteral("SCAN scan_discovery_dirs"), Qt::CaseInsensitive),
    qPrintable(deletePlan));

  const auto verifyNoCompletedParentOwnsChild = [&]() {
    return scalar(
             database,
             QStringLiteral(
               "SELECT COUNT(*) FROM scan_discovery_dirs AS parent "
               "WHERE parent.session_id=%1 AND parent.state=3 "
               "AND parent.relative_path IN ('blocked/a','blocked/b') "
               "AND EXISTS(SELECT 1 FROM scan_discovery_dirs AS child "
               "WHERE child.parent_directory_id=parent.id)")
               .arg(sessionId))
           == 0;
  };

  QString error;
  const auto first = dedup::DurableScanState::repairExcludedWork(
    database, sessionId, 1, &error);
  QVERIFY2(first.has_value(), qPrintable(error));
  QCOMPARE(first->rowsRetired, qint64{1});
  QVERIFY(first->moreRemaining);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1 "
        "AND replace(relative_path,'\\','/') LIKE 'blocked/%%' COLLATE NOCASE")
        .arg(sessionId)),
    qint64{3});
  QVERIFY(verifyNoCompletedParentOwnsChild());

  const auto second = dedup::DurableScanState::repairExcludedWork(
    database, sessionId, 1, &error);
  QVERIFY2(second.has_value(), qPrintable(error));
  QCOMPARE(second->rowsRetired, qint64{1});
  QVERIFY(second->moreRemaining);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1 "
        "AND replace(relative_path,'\\','/') LIKE 'blocked/%%' COLLATE NOCASE")
        .arg(sessionId)),
    qint64{2});
  QVERIFY(verifyNoCompletedParentOwnsChild());

  const auto third = dedup::DurableScanState::repairExcludedWork(
    database, sessionId, 1, &error);
  QVERIFY2(third.has_value(), qPrintable(error));
  QCOMPARE(third->rowsRetired, qint64{1});
  QVERIFY(third->moreRemaining);
  const auto fourth = dedup::DurableScanState::repairExcludedWork(
    database, sessionId, 1, &error);
  QVERIFY2(fourth.has_value(), qPrintable(error));
  QCOMPARE(fourth->rowsRetired, qint64{1});
  QVERIFY(!fourth->moreRemaining);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1 "
        "AND replace(relative_path,'\\','/') LIKE 'blocked/%%' COLLATE NOCASE")
        .arg(sessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1 "
        "AND relative_path LIKE 'unrelated/%%'")
        .arg(sessionId)),
    qint64{60'000});
}

void DurableScanStateTests::excludedWorkRepairResolvesCurrentConfigurationSession()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  const QByteArray digest(32, '\x11');
  QString error;

  const auto resolved = dedup::DurableScanState::resolveExcludedWorkRepairSession(
    database, digest, &error);
  QVERIFY2(resolved.has_value(), qPrintable(error));
  QCOMPARE(
    resolved->status,
    dedup::ExcludedWorkRepairSessionStatus::Ready);
  QVERIFY(resolved->session.has_value());
  QCOMPARE(resolved->session->id, sessionId);

  const auto absent = dedup::DurableScanState::resolveExcludedWorkRepairSession(
    database, QByteArray(32, '\x12'), &error);
  QVERIFY2(absent.has_value(), qPrintable(error));
  QCOMPARE(
    absent->status,
    dedup::ExcludedWorkRepairSessionStatus::NotApplicable);
  QVERIFY(!absent->session.has_value());

  // A failed newer row is not an authoritative repair candidate.
  QSqlQuery failed(database);
  QVERIFY(failed.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_sessions("
    "configuration_digest,generation,state,coverage_state,media_mode,"
    "authorization_epoch,created_ms,updated_ms) VALUES(?,2,6,0,0,1,200,200)")));
  failed.addBindValue(digest);
  QVERIFY2(failed.exec(), qPrintable(failed.lastError().text()));
  const auto stillResolved = dedup::DurableScanState::resolveExcludedWorkRepairSession(
    database, digest, &error);
  QVERIFY2(stillResolved.has_value(), qPrintable(error));
  QCOMPARE(stillResolved->status, dedup::ExcludedWorkRepairSessionStatus::Ready);
  QCOMPARE(stillResolved->session->id, sessionId);
}

void DurableScanStateTests::excludedWorkRepairRejectsContractMismatchAndAmbiguousSession()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  const QByteArray digest(32, '\x11');
  QString error;

  const auto mismatch = dedup::DurableScanState::repairExcludedWork(
    database, sessionId, QByteArray(32, '\x22'), 4, &error);
  QVERIFY(!mismatch.has_value());
  QVERIFY(error.contains(QStringLiteral("does not match")));

  QSqlQuery duplicate(database);
  QVERIFY(duplicate.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_sessions("
    "configuration_digest,generation,state,coverage_state,media_mode,"
    "authorization_epoch,created_ms,updated_ms) VALUES(?,2,0,0,0,1,200,200)")));
  duplicate.addBindValue(digest);
  QVERIFY2(duplicate.exec(), qPrintable(duplicate.lastError().text()));
  duplicate.finish();
  duplicate.addBindValue(digest);
  QVERIFY2(duplicate.exec(), qPrintable(duplicate.lastError().text()));
  const auto ambiguous = dedup::DurableScanState::resolveExcludedWorkRepairSession(
    database, digest, &error);
  QVERIFY2(ambiguous.has_value(), qPrintable(error));
  QCOMPARE(ambiguous->status, dedup::ExcludedWorkRepairSessionStatus::Ambiguous);
  QVERIFY(!ambiguous->session.has_value());

  error.clear();
  const auto rejected = dedup::DurableScanState::repairExcludedWork(
    database, sessionId, digest, 4, &error);
  QVERIFY(!rejected.has_value());
  QVERIFY(error.contains(QStringLiteral("ambiguous"), Qt::CaseInsensitive));
}

void DurableScanStateTests::progressReportsBoundedScopeAndVolumeAggregates()
{
  TemporaryDatabase temporary;
  QVERIFY2(temporary.isValid(), qPrintable(temporary.error()));
  QSqlDatabase& database = temporary.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QSqlQuery scopes(database);
  QVERIFY(scopes.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_scopes("
    "session_id,scope_kind,ordinal,locator,path_key,root_volume_serial,"
    "root_file_id,volume_key,enabled) VALUES(?,0,?,?,?,?,?,?,1)")));
  for (int ordinal = 0; ordinal < 260; ++ordinal)
  {
    scopes.bindValue(0, sessionId);
    scopes.bindValue(1, ordinal);
    scopes.bindValue(2, QStringLiteral("C:/scope-%1").arg(ordinal));
    scopes.bindValue(3, QByteArray::number(ordinal + 1));
    scopes.bindValue(4, bytes(8, '\x33'));
    scopes.bindValue(5, bytes(16, '\x55'));
    scopes.bindValue(6, bytes(8, '\x22'));
    QVERIFY2(scopes.exec(), qPrintable(scopes.lastError().text()));
  }

  QVERIFY(exec(
    database,
    QStringLiteral(
      "INSERT INTO scan_discovery_dirs("
      "session_id,scope_ordinal,generation,relative_path,relative_path_key,"
      "volume_key,directory_file_id,state,error) "
      "VALUES(%1,0,1,'done',X'10',X'2222222222222222',"
      "X'56565656565656565656565656565656',3,'')")
      .arg(sessionId)));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "INSERT INTO scan_discovery_dirs("
      "session_id,scope_ordinal,generation,relative_path,relative_path_key,"
      "volume_key,directory_file_id,state,error) "
      "VALUES(%1,0,1,'rejected',X'11',X'2222222222222222',"
      "X'57575757575757575757575757575757',3,'unavailable')")
      .arg(sessionId)));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "INSERT INTO scan_change_queue("
      "session_id,volume_key,usn,reason_mask,file_id,parent_file_id,"
      "change_kind,state) VALUES"
      "(%1,X'2222222222222222',11,1,X'61616161616161616161616161616161',"
      "X'62626262626262626262626262626262',0,0),"
      "(%1,X'2222222222222222',12,1,X'63636363636363636363636363636363',"
      "X'64646464646464646464646464646464',0,1)")
      .arg(sessionId)));

  QString error;
  const dedup::DiscoveryProgress progress =
    dedup::DurableScanState::progress(database, sessionId, &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(progress.scopes.size(), 256);
  QCOMPARE(progress.volumes.size(), 1);
  QCOMPARE(progress.scopes.constFirst().locator, QStringLiteral("C:/scope-0"));
  QCOMPARE(progress.scopes.constFirst().directoriesCompleted, qint64{1});
  QCOMPARE(progress.scopes.constFirst().directoriesPending, qint64{1});
  QCOMPARE(progress.scopes.constFirst().directoriesRejected, qint64{1});
  QCOMPARE(progress.volumes.constFirst().includedScopeCount, 260);
  QCOMPARE(progress.volumes.constFirst().directoriesCompleted, qint64{1});
  QCOMPARE(progress.volumes.constFirst().directoriesPending, qint64{1});
  QCOMPARE(progress.volumes.constFirst().directoriesRejected, qint64{1});
  QCOMPARE(progress.volumes.constFirst().changesProcessed, qint64{1});
  QCOMPARE(progress.volumes.constFirst().changesPending, qint64{1});

  QSqlQuery plan(database);
  QVERIFY(plan.exec(QStringLiteral(
    "EXPLAIN QUERY PLAN SELECT scope_ordinal,state,error "
    "FROM scan_discovery_dirs WHERE session_id=1 ORDER BY scope_ordinal")));
  QString planText;
  while (plan.next())
  {
    planText += plan.value(3).toString();
  }
  QVERIFY(planText.contains(QStringLiteral("idx_scan_discovery_dirs_scope_progress")));
}

void DurableScanStateTests::cloudFilePostponementPreservesWorkBackoffAndRejectsLateAttempts()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  QString error;
  const qint64 directoryId = scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs"));
  QVERIFY(exec(database, QStringLiteral(
    "INSERT INTO scan_discovery_files(session_id,directory_id,relative_path,path_key,volume_serial,"
    "file_id,state,created_ms,updated_ms) VALUES(%1,%2,'cloud.jpg',X'01',zeroblob(8),"
    "zeroblob(16),0,100,100),(%1,%2,'healthy.jpg',X'02',zeroblob(8),zeroblob(16),0,100,100)")
      .arg(sessionId).arg(directoryId), &error));
  QVERIFY(exec(database, QStringLiteral(
    "UPDATE scan_discovery_dirs SET state=2,pending_file_jobs=2,cloud_backed=1"), &error));
  auto leased = dedup::DurableScanState::leaseFileCandidates(database, sessionId, 1, &error);
  QCOMPARE(leased.size(), 1);
  QVERIFY(leased.constFirst().cloudBacked);
  qint64 cloudId = leased.constFirst().id;
  const QByteArray firstToken = QByteArrayLiteral("cloud-attempt-1");
  QVERIFY2(dedup::DurableScanState::beginCloudAttempt(database, dedup::CloudWorkKind::File,
    sessionId, cloudId, firstToken, &error), qPrintable(error));
  const qint64 timestamp = QDateTime::currentMSecsSinceEpoch();
  QVERIFY2(dedup::DurableScanState::postponeCloudAttempt(database, dedup::CloudWorkKind::File,
    sessionId, cloudId, firstToken, QStringLiteral("No downloaded bytes"), &error, timestamp), qPrintable(error));
  const auto summary = dedup::DurableScanState::cloudPendingSummary(database, sessionId, &error);
  QVERIFY2(summary.has_value(), qPrintable(error));
  QCOMPARE(summary->files, qint64{1});
  QCOMPARE(summary->nextRetryMs, timestamp + 30'000);
  auto capacity = dedup::DurableScanState::activeCandidateCounts(database, sessionId, &error);
  QVERIFY(capacity.has_value());
  QCOMPARE(capacity->total(), qint64{1});
  leased = dedup::DurableScanState::leaseFileCandidates(database, sessionId, 2, &error);
  QCOMPARE(leased.size(), 1);
  QVERIFY(leased.constFirst().id != cloudId);
  QVERIFY2(dedup::DurableScanState::finishFileCandidates(database, sessionId,
    {leased.constFirst().id}, {}, {}, &error), qPrintable(error));
  QVERIFY(dedup::DurableScanState::leaseFileCandidates(database, sessionId, 1, &error).isEmpty());
  QVERIFY2(dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_cloud_work")), qint64{1});
  QVERIFY(!dedup::DurableScanState::completeSession(database, sessionId, &error));
  error.clear();
  const qint64 delays[]{60'000,120'000,240'000,300'000,300'000};
  for (int attempt = 0; attempt < 5; ++attempt)
  {
    QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_cloud_work SET next_retry_ms=1")));
    leased = dedup::DurableScanState::leaseFileCandidates(database, sessionId, 1, &error);
    QCOMPARE(leased.size(), 1);
    QCOMPARE(leased.constFirst().id, cloudId);
    const QByteArray token = QByteArrayLiteral("cloud-retry-") + QByteArray::number(attempt);
    QVERIFY2(dedup::DurableScanState::beginCloudAttempt(database, dedup::CloudWorkKind::File,
      sessionId, cloudId, token, &error), qPrintable(error));
    const auto stale = dedup::DurableScanState::cloudAttemptIsCurrent(database,
      dedup::CloudWorkKind::File, sessionId, cloudId, firstToken, &error);
    QVERIFY(stale.has_value() && !*stale);
    QVERIFY2(dedup::DurableScanState::postponeCloudAttempt(database, dedup::CloudWorkKind::File,
      sessionId, cloudId, token, QStringLiteral("Still stalled"), &error, timestamp), qPrintable(error));
    QCOMPARE(scalar(database, QStringLiteral("SELECT next_retry_ms FROM scan_discovery_cloud_work")),
      timestamp + delays[attempt]);
  }
  // Returning an in-flight lease must revoke its token before the row can be
  // re-leased, even if the old helper replies before the next helper starts.
  const qint64 previousCloudId = cloudId;
  QVERIFY2(exec(database, QStringLiteral(
    "UPDATE scan_discovery_volumes SET journal_supported=0,journal_id=NULL,state=1"), &error),
    qPrintable(error));
  QVERIFY2(dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  QCOMPARE(scalar(database, QStringLiteral(
    "SELECT retry_count FROM scan_discovery_cloud_work")), qint64{6});
  QCOMPARE(scalar(database, QStringLiteral(
    "SELECT COUNT(*) FROM scan_discovery_cloud_work WHERE file_id IS NULL")), qint64{1});
  auto rebuilt = dedup::DurableScanState::leaseNextDirectory(database, sessionId,
    QByteArrayLiteral("rebuilt-root-lease"), &error);
  QVERIFY2(rebuilt.has_value(), qPrintable(error));
  const QVector<dedup::DiscoveryFileCandidate> rediscovered{{
    .relativePath=QStringLiteral("cloud.jpg"), .pathKey=QByteArray::fromHex("01"),
    .volumeSerial=bytes(8, '\0'), .fileId=bytes(16, '\0'),
    .parentVolumeSerial=bytes(8, '\0'), .parentFileId=bytes(16, '\0')}};
  QVERIFY2(commitEnumeration(database, *rebuilt,
    {}, rediscovered, &error), qPrintable(error));
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_cloud_work SET next_retry_ms=1")));
  leased = dedup::DurableScanState::leaseFileCandidates(database, sessionId, 1, &error);
  QCOMPARE(leased.size(), 1);
  cloudId = leased.constFirst().id;
  QVERIFY(cloudId != previousCloudId);
  QCOMPARE(scalar(database, QStringLiteral("SELECT work_id FROM scan_discovery_cloud_work")), cloudId);
  QCOMPARE(scalar(database, QStringLiteral("SELECT retry_count FROM scan_discovery_cloud_work")), qint64{6});
  const QByteArray cancelledToken = QByteArrayLiteral("cancelled-cloud-attempt");
  QVERIFY(dedup::DurableScanState::beginCloudAttempt(database, dedup::CloudWorkKind::File,
    sessionId, cloudId, cancelledToken, &error));
  QVERIFY(dedup::DurableScanState::returnLeasedFileJobs(database, sessionId, {cloudId}, &error));
  leased = dedup::DurableScanState::leaseFileCandidates(database, sessionId, 1, &error);
  QCOMPARE(leased.size(), 1);
  const auto stale = dedup::DurableScanState::cloudAttemptIsCurrent(database,
    dedup::CloudWorkKind::File, sessionId, cloudId, cancelledToken, &error);
  QVERIFY(stale.has_value() && !*stale);
  QVERIFY(dedup::DurableScanState::beginCloudAttempt(database, dedup::CloudWorkKind::File,
    sessionId, cloudId, QByteArrayLiteral("final-attempt"), &error));
  QVERIFY(dedup::DurableScanState::finishCloudAttempt(database, dedup::CloudWorkKind::File,
    sessionId, cloudId, QByteArrayLiteral("final-attempt"), &error));
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_cloud_work")), qint64{0});
}

void DurableScanStateTests::cloudDirectoryPostponementPreservesCommittedChildrenAcrossRecovery()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  QString error;
  const qint64 sessionId = seedSession(database);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  auto directory = dedup::DurableScanState::leaseNextDirectory(database, sessionId,
    QByteArrayLiteral("root-lease"), &error);
  QVERIFY2(directory.has_value(), qPrintable(error));
  const qint64 rootId = directory->id;
  directory->cloudBacked = true;
  QVERIFY(dedup::DurableScanState::beginCloudAttempt(database, dedup::CloudWorkKind::Directory,
    sessionId, rootId, QByteArrayLiteral("root-attempt"), &error));
  const QVector<dedup::DiscoveryChildDirectory> children{{
    .relativePath=QStringLiteral("child"), .relativePathKey=QByteArrayLiteral("child"),
    .volumeKey=bytes(8, '\x22'), .directoryFileId=bytes(16, '\x66')}};
  // Compact frontier rows reconstruct this canonical key from scope + leaf;
  // the membership ledger must receive the same identity at admission.
  const auto cloudPathKey = dedup::binaryPathKeyForDatabase(QStringView(u"C:/scope/cloud.jpg"));
  QVERIFY(cloudPathKey.has_value());
  const QVector<dedup::DiscoveryFileCandidate> files{{
    .relativePath=QStringLiteral("cloud.jpg"), .pathKey=*cloudPathKey,
    .volumeSerial=bytes(8, '\x33'), .fileId=bytes(16, '\x77'),
    .parentVolumeSerial=bytes(8, '\x33'), .parentFileId=bytes(16, '\x55'),
    .attributes=dedup::kFileAttributeReparsePoint, .reparseTag=0x9000101AU}};
  QVERIFY2(dedup::DurableScanState::appendDirectoryEnumerationChunk(database, *directory,
    children, files, &error), qPrintable(error));
  QCOMPARE(scalar(database, QStringLiteral("SELECT reparse_tag FROM scan_discovery_file_spool")),
    qint64{0x9000101AU});
  QVERIFY2(dedup::DurableScanState::postponeCloudAttempt(database, dedup::CloudWorkKind::Directory,
    sessionId, rootId, QByteArrayLiteral("root-attempt"), QStringLiteral("Directory identity changed"),
    &error, 0, true),
    qPrintable(error));
  QCOMPARE(scalar(database, QStringLiteral("SELECT rediscovery_required FROM scan_discovery_cloud_work")),
    qint64{1});
  auto child = dedup::DurableScanState::leaseNextDirectory(database, sessionId,
    QByteArrayLiteral("child-lease"), &error);
  QVERIFY2(child.has_value(), qPrintable(error));
  QVERIFY(child->id != rootId);
  QVERIFY(child->cloudBacked);
  QVERIFY(dedup::DurableScanState::finishDirectoryEnumeration(database, *child, &error));
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_cloud_work SET next_retry_ms=1")));
  directory = dedup::DurableScanState::leaseNextDirectory(database, sessionId,
    QByteArrayLiteral("root-retry-lease"), &error);
  QVERIFY2(directory.has_value(), qPrintable(error));
  QCOMPARE(directory->id, rootId);
  QVERIFY(dedup::DurableScanState::beginCloudAttempt(database, dedup::CloudWorkKind::Directory,
    sessionId, rootId, QByteArrayLiteral("root-retry-attempt"), &error));
  QVERIFY2(dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs")), qint64{2});
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool")), qint64{1});
  directory = dedup::DurableScanState::leaseNextDirectory(database, sessionId,
    QByteArrayLiteral("root-resume-lease"), &error);
  QVERIFY2(directory.has_value(), qPrintable(error));
  QVERIFY2(dedup::DurableScanState::appendDirectoryEnumerationChunk(database, *directory,
    children, files, &error), qPrintable(error));
  QVERIFY(dedup::DurableScanState::returnOutstandingLeases(database, sessionId, &error));
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_dirs")), qint64{2});
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool")), qint64{1});
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_cloud_work")), qint64{1});
  QVERIFY2(exec(database, QStringLiteral(
    "UPDATE scan_discovery_volumes SET journal_supported=0,journal_id=NULL,state=1"), &error),
    qPrintable(error));
  QVERIFY2(dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  QCOMPARE(scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_cloud_work")), qint64{1});
  directory = dedup::DurableScanState::leaseNextDirectory(database, sessionId,
    QByteArrayLiteral("rebuilt-cloud-root-lease"), &error);
  QVERIFY2(directory.has_value(), qPrintable(error));
  QVERIFY(directory->id != rootId);
  QVERIFY(directory->cloudBacked);
  QCOMPARE(scalar(database, QStringLiteral("SELECT work_id FROM scan_discovery_cloud_work")), directory->id);
  QCOMPARE(scalar(database, QStringLiteral("SELECT rediscovery_required FROM scan_discovery_cloud_work")),
    qint64{0});
  // A committed prefix may complete after its parent enumeration times out.
  // The parked parent remains Pending and must not make that file lease stale.
  QVERIFY(dedup::DurableScanState::beginCloudAttempt(database, dedup::CloudWorkKind::Directory,
    sessionId, directory->id, QByteArrayLiteral("prefix-attempt"), &error));
  QVERIFY2(dedup::DurableScanState::appendDirectoryEnumerationChunk(database, *directory,
    {}, files, &error), qPrintable(error));
  QVERIFY(dedup::DurableScanState::postponeCloudAttempt(database, dedup::CloudWorkKind::Directory,
    sessionId, directory->id, QByteArrayLiteral("prefix-attempt"), QStringLiteral("Stalled after prefix"), &error));
  const auto prefix = dedup::DurableScanState::leaseFileCandidates(database, sessionId, 1, &error);
  QCOMPARE(prefix.size(), 1);
  QCOMPARE(prefix.constFirst().pathKey, *cloudPathKey);
  QCOMPARE(prefix.constFirst().attributes, dedup::kFileAttributeReparsePoint);
  QCOMPARE(prefix.constFirst().reparseTag, quint32{0x9000101AU});
  // The admitted cloud tag must survive append, recovery and spool promotion.
  // Dropping it would make the real helper reject a reparse-backed media file.
  dedup::CloudFileWorkerRequest request;
  request.relativePath = prefix.constFirst().relativePath;
  request.expectedIdentity.attributes = prefix.constFirst().attributes;
  request.expectedIdentity.reparseTag = prefix.constFirst().reparseTag;
  request.expectedParentIdentity.emplace();
  request.allowedMediaExtensions = {QStringLiteral("jpg")};
  request.attemptToken = QStringLiteral("durable-cloud-tag-roundtrip");
  QString requestError;
  QVERIFY2(dedup::validateCloudFileRequest(request, &requestError), qPrintable(requestError));
  request.expectedIdentity.reparseTag = 0;
  QVERIFY(!dedup::validateCloudFileRequest(request, &requestError));
  QVERIFY2(dedup::DurableScanState::finishFileCandidates(database, sessionId,
    {prefix.constFirst().id}, {}, {}, &error), qPrintable(error));
  QCOMPARE(scalar(database, QStringLiteral("SELECT state FROM scan_discovery_dirs WHERE id=%1")
    .arg(directory->id)), qint64{0});
  QCOMPARE(scalar(database, QStringLiteral("SELECT pending_file_jobs FROM scan_discovery_dirs WHERE id=%1")
    .arg(directory->id)), qint64{0});
}

void DurableScanStateTests::slowVolumeDeferralPersistsAndRetriesWithoutDroppingWork()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  const qint64 directoryId = scalar(
    database, QStringLiteral("SELECT id FROM scan_discovery_dirs WHERE session_id=%1").arg(sessionId));
  QVERIFY(directoryId > 0);
  QSqlQuery candidate(database);
  candidate.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files("
    "session_id,directory_id,relative_path,path_key,volume_serial,file_id,"
    "media_type,state,created_ms,updated_ms) VALUES(?,?,'slow.mov',?,?,?,2,0,100,100)"));
  candidate.addBindValue(sessionId);
  candidate.addBindValue(directoryId);
  candidate.addBindValue(bytes(8, '\x61'));
  candidate.addBindValue(bytes(8, '\x33'));
  candidate.addBindValue(bytes(16, '\x71'));
  QVERIFY2(candidate.exec(), qPrintable(candidate.lastError().text()));
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_dirs SET pending_file_jobs=1 WHERE id=%1")
      .arg(directoryId)));

  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_sessions SET state=5,coverage_state=1,completed_ms=100 "
      "WHERE id=%1")
      .arg(sessionId)));
  QString error;
  auto onlyDeferred =
    dedup::DurableScanState::onlyDeferredVolumeWorkRemains(database, sessionId, &error);
  QVERIFY2(onlyDeferred.has_value(), qPrintable(error));
  QVERIFY(!*onlyDeferred);
  QVERIFY2(
    dedup::DurableScanState::deferVolume(
      database,
      sessionId,
      bytes(8, '\x22'),
      QStringLiteral("Metadata validation exceeded the latency threshold."),
      13'870,
      0.8,
      &error),
    qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT coverage_state FROM scan_discovery_sessions WHERE id=%1")
        .arg(sessionId)),
    qint64{0});

  auto deferred = dedup::DurableScanState::isVolumeDeferred(
    database, sessionId, bytes(8, '\x22'), &error);
  QVERIFY2(deferred.has_value(), qPrintable(error));
  QVERIFY(*deferred);
  // The pending file is parked on the deferred volume, so no ordinary take
  // can advance the frontier until the volume is explicitly retried.
  onlyDeferred =
    dedup::DurableScanState::onlyDeferredVolumeWorkRemains(database, sessionId, &error);
  QVERIFY2(onlyDeferred.has_value(), qPrintable(error));
  QVERIFY(*onlyDeferred);
  const auto rows = dedup::DurableScanState::deferredVolumes(database, sessionId, &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(rows.size(), 1);
  QCOMPARE(rows.constFirst().metadataP95Ms, qint64{13'870});
  QCOMPARE(rows.constFirst().metadataThroughputPerSecond, 0.8);
  QCOMPARE(rows.constFirst().retryCount, 0);

  QVERIFY2(dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  deferred = dedup::DurableScanState::isVolumeDeferred(
    database, sessionId, bytes(8, '\x22'), &error);
  QVERIFY(deferred.has_value());
  QVERIFY(*deferred);
  const dedup::DiscoveryProgress progress =
    dedup::DurableScanState::progress(database, sessionId, &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(progress.directoriesPending, qint64{0});
  QCOMPARE(progress.directoriesDeferred, qint64{1});
  QCOMPARE(progress.filesPending, qint64{0});
  QCOMPARE(progress.filesDeferred, qint64{1});
  QCOMPARE(progress.volumes.size(), 1);
  QVERIFY(progress.volumes.constFirst().deferred);
  QCOMPARE(progress.volumes.constFirst().directoriesPending, qint64{0});
  QCOMPARE(progress.volumes.constFirst().directoriesDeferred, qint64{1});
  QCOMPARE(progress.volumes.constFirst().filesDeferred, qint64{1});
  QCOMPARE(progress.scopes.size(), 1);
  QVERIFY(progress.scopes.constFirst().volumeDeferred);
  QCOMPARE(progress.scopes.constFirst().directoriesPending, qint64{0});
  QCOMPARE(progress.scopes.constFirst().directoriesDeferred, qint64{1});
  QCOMPARE(progress.scopes.constFirst().filesDeferred, qint64{1});

  QVERIFY2(
    dedup::DurableScanState::retryDeferredVolume(
      database, sessionId, bytes(8, '\x22'), &error),
    qPrintable(error));
  deferred = dedup::DurableScanState::isVolumeDeferred(
    database, sessionId, bytes(8, '\x22'), &error);
  QVERIFY(deferred.has_value());
  QVERIFY(!*deferred);
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT retry_count FROM scan_discovery_volume_deferrals")),
    qint64{1});
  QCOMPARE(dedup::DurableScanState::deferredVolumes(database, sessionId, &error).size(), 0);
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files")), qint64{1});
  onlyDeferred =
    dedup::DurableScanState::onlyDeferredVolumeWorkRemains(database, sessionId, &error);
  QVERIFY2(onlyDeferred.has_value(), qPrintable(error));
  QVERIFY(!*onlyDeferred);
}

void DurableScanStateTests::deferredVolumeIsExcludedFromDurableAdmission()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QSqlQuery volume(database);
  volume.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_volumes("
    "session_id,volume_key,volume_serial,journal_supported,baseline_usn,cursor_usn,state) "
    "VALUES(?,?,?,0,0,0,0)"));
  volume.addBindValue(sessionId);
  volume.addBindValue(bytes(8, '\x23'));
  volume.addBindValue(bytes(8, '\x34'));
  QVERIFY2(volume.exec(), qPrintable(volume.lastError().text()));
  QSqlQuery scope(database);
  scope.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_scopes("
    "session_id,scope_kind,ordinal,locator,path_key,root_volume_serial,root_file_id,"
    "volume_key,enabled) VALUES(?,0,1,'D:/scope',?,?,?,?,1)"));
  scope.addBindValue(sessionId);
  scope.addBindValue(bytes(8, '\x24'));
  scope.addBindValue(bytes(8, '\x34'));
  scope.addBindValue(bytes(16, '\x56'));
  scope.addBindValue(bytes(8, '\x23'));
  QVERIFY2(scope.exec(), qPrintable(scope.lastError().text()));
  QSqlQuery directory(database);
  directory.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id,scope_ordinal,generation,relative_path,relative_path_key,volume_key,"
    "directory_file_id,state) VALUES(?,1,1,'',?,?,?,0)"));
  directory.addBindValue(sessionId);
  directory.addBindValue(bytes(1, '\x01'));
  directory.addBindValue(bytes(8, '\x23'));
  directory.addBindValue(bytes(16, '\x56'));
  QVERIFY2(directory.exec(), qPrintable(directory.lastError().text()));

  const qint64 slowDirectoryId = scalar(
    database,
    QStringLiteral(
      "SELECT id FROM scan_discovery_dirs WHERE session_id=%1 AND scope_ordinal=0")
      .arg(sessionId));
  const qint64 fastDirectoryId = scalar(
    database,
    QStringLiteral(
      "SELECT id FROM scan_discovery_dirs WHERE session_id=%1 AND scope_ordinal=1")
      .arg(sessionId));
  QVERIFY(slowDirectoryId > 0);
  QVERIFY(fastDirectoryId > 0);
  const auto addCandidate = [&](const qint64 directoryId, const QString& path, const char key) {
    QSqlQuery insert(database);
    insert.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_files("
      "session_id,directory_id,relative_path,path_key,volume_serial,file_id,"
      "media_type,state,created_ms,updated_ms) VALUES(?,?,?,?,?,?,2,0,100,100)"));
    insert.addBindValue(sessionId);
    insert.addBindValue(directoryId);
    insert.addBindValue(path);
    insert.addBindValue(bytes(8, key));
    insert.addBindValue(bytes(8, static_cast<char>(key + 1)));
    insert.addBindValue(bytes(16, static_cast<char>(key + 2)));
    return insert.exec();
  };
  QVERIFY(addCandidate(slowDirectoryId, QStringLiteral("slow.mov"), '\x61'));
  QVERIFY(addCandidate(fastDirectoryId, QStringLiteral("fast.mov"), '\x71'));
  QSqlQuery fillSlowVolume(database);
  QVERIFY(fillSlowVolume.prepare(QStringLiteral(
    "WITH digit(value) AS ("
    "VALUES(0),(1),(2),(3),(4),(5),(6),(7),(8),(9),(10),(11),(12),(13),(14),(15)"
    "), numbers(value) AS ("
    "SELECT a.value+16*b.value+256*c.value+4096*d.value "
    "FROM digit a CROSS JOIN digit b CROSS JOIN digit c CROSS JOIN digit d"
    ") INSERT INTO scan_discovery_files("
    "session_id,directory_id,relative_path,path_key,volume_serial,file_id,"
    "media_type,state,created_ms,updated_ms) "
    "SELECT ?,?,printf('slow-%05x.mov',value),"
    "CAST(printf('slow-%05x',value) AS BLOB),?,zeroblob(16),2,0,100,100 "
    "FROM numbers WHERE value>0")));
  fillSlowVolume.addBindValue(sessionId);
  fillSlowVolume.addBindValue(slowDirectoryId);
  fillSlowVolume.addBindValue(bytes(8, '\x33'));
  QVERIFY2(fillSlowVolume.exec(), qPrintable(fillSlowVolume.lastError().text()));
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files")),
    dedup::kMaximumPendingDiscoveryFiles + 1);
  // The lease path intentionally trusts the trigger-maintained pending count
  // and uses its sparse directory index.  Synchronize this hand-seeded
  // legacy-style fixture before exercising the deferred-volume decision.
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs AS directory SET pending_file_jobs=("
      "SELECT COUNT(*) FROM scan_discovery_files AS file "
      "WHERE file.directory_id=directory.id) WHERE directory.session_id=%1")
      .arg(sessionId)));

  QString error;
  QVERIFY2(
    dedup::DurableScanState::deferVolume(
      database,
      sessionId,
      bytes(8, '\x22'),
      QStringLiteral("Slow metadata"),
      10'000,
      0.5,
      &error),
    qPrintable(error));
  const auto files =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 2, &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(files.size(), 1);
  QCOMPARE(files.constFirst().relativePath, QStringLiteral("fast.mov"));

  const auto leasedDirectory = dedup::DurableScanState::leaseNextDirectory(
    database, sessionId, bytes(16, '\x42'), &error);
  QVERIFY2(leasedDirectory.has_value(), qPrintable(error));
  QCOMPARE(leasedDirectory->volumeKey, bytes(8, '\x23'));

  QVERIFY2(
    dedup::DurableScanState::retryDeferredVolume(
      database, sessionId, bytes(8, '\x22'), &error),
    qPrintable(error));
  const auto slowFiles =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 1, &error);
  QCOMPARE(slowFiles.size(), 1);
  QCOMPARE(slowFiles.constFirst().relativePath, QStringLiteral("slow.mov"));
  QVERIFY2(
    dedup::DurableScanState::deferVolume(
      database,
      sessionId,
      bytes(8, '\x22'),
      QStringLiteral("Still slow"),
      12'000,
      0.4,
      &error),
    qPrintable(error));
  QVERIFY2(
    dedup::DurableScanState::returnLeasedFileJobsForVolume(
      database, sessionId, bytes(8, '\x22'), &error),
    qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT state FROM scan_discovery_files WHERE relative_path='slow.mov'")),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT retry_count FROM scan_discovery_files WHERE relative_path='slow.mov'")),
    qint64{1});
}

void DurableScanStateTests::sparseDirectoryLeasesRotateDurablyAcrossVolumes()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  QSqlQuery volume(database);
  volume.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_volumes("
    "session_id,volume_key,volume_serial,journal_supported,journal_id,"
    "baseline_usn,cursor_usn,state) VALUES(?,?,?,1,?,10,10,0)"));
  volume.addBindValue(sessionId);
  volume.addBindValue(bytes(8, '\x23'));
  volume.addBindValue(bytes(8, '\x34'));
  volume.addBindValue(bytes(8, '\x45'));
  QVERIFY2(volume.exec(), qPrintable(volume.lastError().text()));
  QSqlQuery scope(database);
  scope.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_scopes("
    "session_id,scope_kind,ordinal,locator,path_key,root_volume_serial,root_file_id,"
    "volume_key,enabled) VALUES(?,0,1,'D:/scope',?,?,?,?,1)"));
  scope.addBindValue(sessionId);
  scope.addBindValue(bytes(8, '\x24'));
  scope.addBindValue(bytes(8, '\x34'));
  scope.addBindValue(bytes(16, '\x56'));
  scope.addBindValue(bytes(8, '\x23'));
  QVERIFY2(scope.exec(), qPrintable(scope.lastError().text()));

  QSqlQuery directory(database);
  directory.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id,scope_ordinal,generation,relative_path,relative_path_key,volume_key,"
    "directory_file_id,state) VALUES(?,?,?,?,?,?,?,0)"));
  for (int volumeOrdinal = 0; volumeOrdinal < 2; ++volumeOrdinal)
  {
    const int firstIndex = volumeOrdinal == 0 ? 1 : 0;
    for (int index = firstIndex; index < 4; ++index)
    {
      directory.bindValue(0, sessionId);
      directory.bindValue(1, volumeOrdinal);
      directory.bindValue(2, 1);
      directory.bindValue(3, QStringLiteral("dir-%1").arg(index));
      directory.bindValue(4, QByteArray::number(volumeOrdinal * 10 + index + 1));
      directory.bindValue(5, bytes(8, static_cast<char>('\x22' + volumeOrdinal)));
      directory.bindValue(6, bytes(16, static_cast<char>('\x60' + volumeOrdinal * 4 + index)));
      QVERIFY2(directory.exec(), qPrintable(directory.lastError().text()));
    }
  }

  QHash<QByteArray, int> leasedCounts;
  QString error;
  for (int index = 0; index < 8; ++index)
  {
    const auto leased = dedup::DurableScanState::leaseNextDirectory(
      database, sessionId, bytes(16, static_cast<char>('\x70' + index)), &error);
    QVERIFY2(leased.has_value(), qPrintable(error));
    leasedCounts[leased->volumeKey] = leasedCounts.value(leased->volumeKey) + 1;
  }
  QCOMPARE(leasedCounts.value(bytes(8, '\x22')), 4);
  QCOMPARE(leasedCounts.value(bytes(8, '\x23')), 4);
  QVERIFY2(dedup::DurableScanState::recoverInterruptedWork(database, &error), qPrintable(error));
  const auto next = dedup::DurableScanState::leaseNextDirectory(
    database, sessionId, bytes(16, '\x7f'), &error);
  QVERIFY2(next.has_value(), qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT MIN(directory_lease_count) FROM scan_discovery_volume_admission")),
    qint64{4});
}

void DurableScanStateTests::singleFileLeasesDoNotStarveLaterVolumes()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_dirs SET state=2")));

  QVERIFY(exec(
    database,
    QStringLiteral(
      "INSERT INTO scan_discovery_volumes("
      "session_id,volume_key,volume_serial,journal_supported,baseline_usn,cursor_usn,state) "
      "VALUES(%1,X'2323232323232323',X'3434343434343434',0,0,0,0)")
      .arg(sessionId)));
  QVERIFY(exec(
    database,
    QStringLiteral(
      "INSERT INTO scan_discovery_dirs("
      "session_id,scope_ordinal,generation,relative_path,relative_path_key,volume_key,"
      "directory_file_id,state) VALUES(%1,1,1,'',X'01',X'2323232323232323',"
      "X'56565656565656565656565656565656',2)")
      .arg(sessionId)));
  const qint64 firstDirectory = scalar(
    database,
    QStringLiteral("SELECT id FROM scan_discovery_dirs WHERE scope_ordinal=0"));
  const qint64 secondDirectory = scalar(
    database,
    QStringLiteral("SELECT id FROM scan_discovery_dirs WHERE scope_ordinal=1"));
  QSqlQuery file(database);
  file.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files("
    "session_id,directory_id,relative_path,path_key,volume_serial,file_id,"
    "media_type,state,created_ms,updated_ms) VALUES(?,?,?,?,?,?,2,0,100,100)"));
  for (int volumeOrdinal = 0; volumeOrdinal < 2; ++volumeOrdinal)
  {
    for (int index = 0; index < 4; ++index)
    {
      file.bindValue(0, sessionId);
      file.bindValue(1, volumeOrdinal == 0 ? firstDirectory : secondDirectory);
      file.bindValue(2, QStringLiteral("%1-%2.mov").arg(volumeOrdinal).arg(index));
      file.bindValue(3, QByteArray::number(volumeOrdinal * 10 + index + 1));
      file.bindValue(4, bytes(8, static_cast<char>('\x33' + volumeOrdinal)));
      file.bindValue(5, bytes(16, static_cast<char>('\x60' + volumeOrdinal * 4 + index)));
      QVERIFY2(file.exec(), qPrintable(file.lastError().text()));
    }
  }
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET pending_file_jobs=4 "
      "WHERE session_id=%1 AND state=2")
      .arg(sessionId)));

  QVector<int> order;
  QString error;
  for (int index = 0; index < 8; ++index)
  {
    const auto leased =
      dedup::DurableScanState::leaseFileCandidates(database, sessionId, 1, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(leased.size(), 1);
    QCOMPARE(leased.constFirst().scopeOrdinal, order.size() % 2);
    QCOMPARE(
      leased.constFirst().volumeKey,
      order.size() % 2 == 0 ? bytes(8, static_cast<char>(0x22))
                            : bytes(8, static_cast<char>(0x23)));
    order.push_back(leased.constFirst().relativePath.startsWith(QStringLiteral("0-")) ? 0 : 1);
  }
  QCOMPARE(order, QVector<int>({0, 1, 0, 1, 0, 1, 0, 1}));
}

void DurableScanStateTests::imbalancedFileAdmissionBalancesBoundedLeaseRounds()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  const QByteArray volumeA = bytes(8, '\x22');
  const QByteArray volumeB = bytes(8, '\x23');
  const QByteArray serialA = bytes(8, '\x33');
  const QByteArray serialB = bytes(8, '\x34');
  const qint64 directoryA = scalar(
    database,
    QStringLiteral(
      "SELECT id FROM scan_discovery_dirs WHERE session_id=%1 AND scope_ordinal=0")
      .arg(sessionId));
  QVERIFY(directoryA > 0);

  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET state=2,pending_file_jobs=256 "
      "WHERE session_id=%1 AND scope_ordinal=0")
      .arg(sessionId)));

  QSqlQuery volume(database);
  QVERIFY(volume.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_volumes(session_id,volume_key,volume_serial,"
    "journal_supported,journal_id,baseline_usn,cursor_usn,fence_usn,state) "
    "VALUES(?,?,?,1,?,10,10,0,0)")));
  volume.addBindValue(sessionId);
  volume.addBindValue(volumeB);
  volume.addBindValue(serialB);
  volume.addBindValue(bytes(8, '\x45'));
  QVERIFY2(volume.exec(), qPrintable(volume.lastError().text()));

  QSqlQuery scope(database);
  QVERIFY(scope.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_scopes(session_id,scope_kind,ordinal,locator,path_key,"
    "root_volume_serial,root_file_id,volume_key,enabled) VALUES(?,0,1,?,?,?,?,?,1)")));
  scope.addBindValue(sessionId);
  scope.addBindValue(QStringLiteral("D:/lane-b"));
  scope.addBindValue(QByteArrayLiteral("lane-b-scope"));
  scope.addBindValue(serialB);
  scope.addBindValue(bytes(16, '\x56'));
  scope.addBindValue(volumeB);
  QVERIFY2(scope.exec(), qPrintable(scope.lastError().text()));

  QSqlQuery directory(database);
  QVERIFY(directory.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs(session_id,scope_ordinal,generation,relative_path,"
    "relative_path_key,volume_key,directory_file_id,state,pending_file_jobs) "
    "VALUES(?,1,1,'',X'00',?,?,2,256)")));
  directory.addBindValue(sessionId);
  directory.addBindValue(volumeB);
  directory.addBindValue(bytes(16, '\x56'));
  QVERIFY2(directory.exec(), qPrintable(directory.lastError().text()));
  const qint64 directoryB = directory.lastInsertId().toLongLong();
  QVERIFY(directoryB > directoryA);

  QString insertError;
  const auto insertLane = [&](
                          const qint64 directoryId,
                          const QByteArray& volumeSerial,
                          const QString& prefix) {
    QSqlQuery files(database);
    if (!files.prepare(QStringLiteral(
          "WITH digit(value) AS ("
          "VALUES(0),(1),(2),(3),(4),(5),(6),(7),(8),(9),(10),(11),(12),(13),(14),(15)),"
          "numbers(value) AS (SELECT a.value+16*b.value FROM digit AS a CROSS JOIN digit AS b) "
          "INSERT INTO scan_discovery_files(session_id,directory_id,relative_path,path_key,"
          "volume_serial,file_id,media_type,state,created_ms,updated_ms) "
          "SELECT ?,?,printf(? || '-%04x.dat',value),"
          "CAST(printf(? || '-%04x',value) AS BLOB),"
          "?,CAST(printf('%08x%08x',value,0) AS BLOB),1,0,100,100 "
          "FROM numbers ORDER BY value")))
    {
      insertError = files.lastError().text();
      return false;
    }
    files.addBindValue(sessionId);
    files.addBindValue(directoryId);
    files.addBindValue(prefix);
    files.addBindValue(prefix);
    files.addBindValue(volumeSerial);
    if (!files.exec())
    {
      insertError = files.lastError().text();
      return false;
    }
    return true;
  };
  QVERIFY2(insertLane(directoryA, serialA, QStringLiteral("lane-a")), qPrintable(insertError));
  QVERIFY2(insertLane(directoryB, serialB, QStringLiteral("lane-b")), qPrintable(insertError));

  QSqlQuery admission(database);
  QVERIFY(admission.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_volume_admission(session_id,volume_key,directory_lease_count,"
    "file_lease_count,updated_ms) VALUES(?,?,0,?,100)")));
  admission.addBindValue(sessionId);
  admission.addBindValue(volumeA);
  admission.addBindValue(qint64{0});
  QVERIFY2(admission.exec(), qPrintable(admission.lastError().text()));
  admission.finish();
  admission.bindValue(0, sessionId);
  admission.bindValue(1, volumeB);
  admission.bindValue(2, qint64{1'000'000});
  QVERIFY2(admission.exec(), qPrintable(admission.lastError().text()));

  QString error;
  const auto initialCounts = dedup::DurableScanState::activeCandidateCounts(
    database, sessionId, &error);
  QVERIFY2(initialCounts.has_value(), qPrintable(error));
  QCOMPARE(initialCounts->pending, qint64{512});
  QCOMPARE(initialCounts->leased, qint64{0});

  error.clear();
  const QVector<dedup::DiscoveryFileCandidate> leased =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 256, &error, 512);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(leased.size(), 256);

  QHash<QByteArray, int> laneOffsets;
  QSet<qint64> leasedIds;
  for (qsizetype index = 0; index < leased.size(); ++index)
  {
    const dedup::DiscoveryFileCandidate& candidate = leased.at(index);
    const QByteArray expectedVolume = index % 2 == 0 ? volumeA : volumeB;
    const QString expectedPrefix = index % 2 == 0 ? QStringLiteral("lane-a")
                                                  : QStringLiteral("lane-b");
    QCOMPARE(candidate.volumeKey, expectedVolume);
    const int laneOffset = laneOffsets.value(expectedVolume);
    QCOMPARE(
      candidate.relativePath,
      QStringLiteral("%1-%2.dat").arg(expectedPrefix).arg(laneOffset, 4, 16, QChar('0')));
    QVERIFY(candidate.id > 0);
    QVERIFY(!leasedIds.contains(candidate.id));
    leasedIds.insert(candidate.id);
    laneOffsets[expectedVolume] = laneOffset + 1;
  }
  QCOMPARE(laneOffsets.value(volumeA), 128);
  QCOMPARE(laneOffsets.value(volumeB), 128);

  const auto finalCounts = dedup::DurableScanState::activeCandidateCounts(
    database, sessionId, &error);
  QVERIFY2(finalCounts.has_value(), qPrintable(error));
  QCOMPARE(finalCounts->pending, qint64{256});
  QCOMPARE(finalCounts->leased, qint64{256});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1 AND state=1")
        .arg(sessionId)),
    qint64{256});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1 AND state=0")
        .arg(sessionId)),
    qint64{256});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT pending_count FROM scan_discovery_active_volume_counts "
        "WHERE session_id=%1 AND volume_key=X'2222222222222222'")
        .arg(sessionId)),
    qint64{128});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT leased_count FROM scan_discovery_active_volume_counts "
        "WHERE session_id=%1 AND volume_key=X'2222222222222222'")
        .arg(sessionId)),
    qint64{128});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT pending_count FROM scan_discovery_active_volume_counts "
        "WHERE session_id=%1 AND volume_key=X'2323232323232323'")
        .arg(sessionId)),
    qint64{128});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT leased_count FROM scan_discovery_active_volume_counts "
        "WHERE session_id=%1 AND volume_key=X'2323232323232323'")
        .arg(sessionId)),
    qint64{128});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT file_lease_count FROM scan_discovery_volume_admission "
        "WHERE session_id=%1 AND volume_key=X'2222222222222222'")
        .arg(sessionId)),
    qint64{128});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT file_lease_count FROM scan_discovery_volume_admission "
        "WHERE session_id=%1 AND volume_key=X'2323232323232323'")
        .arg(sessionId)),
    qint64{1'000'128});

  error.clear();
  const QVector<dedup::DiscoveryFileCandidate> secondLeased =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 256, &error, 512);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(secondLeased.size(), 256);

  QHash<QByteArray, int> secondLaneOffsets;
  QSet<qint64> secondLeasedIds;
  for (qsizetype index = 0; index < secondLeased.size(); ++index)
  {
    const dedup::DiscoveryFileCandidate& candidate = secondLeased.at(index);
    const QByteArray expectedVolume = index % 2 == 0 ? volumeA : volumeB;
    const QString expectedPrefix = index % 2 == 0 ? QStringLiteral("lane-a")
                                                  : QStringLiteral("lane-b");
    QCOMPARE(candidate.volumeKey, expectedVolume);
    const int laneOffset = 128 + secondLaneOffsets.value(expectedVolume);
    QCOMPARE(
      candidate.relativePath,
      QStringLiteral("%1-%2.dat").arg(expectedPrefix).arg(laneOffset, 4, 16, QChar('0')));
    QVERIFY(candidate.id > 0);
    QVERIFY(!leasedIds.contains(candidate.id));
    QVERIFY(!secondLeasedIds.contains(candidate.id));
    secondLeasedIds.insert(candidate.id);
    secondLaneOffsets[expectedVolume] = secondLaneOffsets.value(expectedVolume) + 1;
  }
  QCOMPARE(secondLaneOffsets.value(volumeA), 128);
  QCOMPARE(secondLaneOffsets.value(volumeB), 128);
  QCOMPARE(secondLeasedIds.size(), 256);

  const auto exhaustedCounts = dedup::DurableScanState::activeCandidateCounts(
    database, sessionId, &error);
  QVERIFY2(exhaustedCounts.has_value(), qPrintable(error));
  QCOMPARE(exhaustedCounts->pending, qint64{0});
  QCOMPARE(exhaustedCounts->leased, qint64{512});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT pending_count FROM scan_discovery_active_volume_counts "
        "WHERE session_id=%1 AND volume_key=X'2222222222222222'")
        .arg(sessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT leased_count FROM scan_discovery_active_volume_counts "
        "WHERE session_id=%1 AND volume_key=X'2222222222222222'")
        .arg(sessionId)),
    qint64{256});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT pending_count FROM scan_discovery_active_volume_counts "
        "WHERE session_id=%1 AND volume_key=X'2323232323232323'")
        .arg(sessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT leased_count FROM scan_discovery_active_volume_counts "
        "WHERE session_id=%1 AND volume_key=X'2323232323232323'")
        .arg(sessionId)),
    qint64{256});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT file_lease_count FROM scan_discovery_volume_admission "
        "WHERE session_id=%1 AND volume_key=X'2222222222222222'")
        .arg(sessionId)),
    qint64{256});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT file_lease_count FROM scan_discovery_volume_admission "
        "WHERE session_id=%1 AND volume_key=X'2323232323232323'")
        .arg(sessionId)),
    qint64{1'000'256});

  QVector<qint64> allLeasedIds;
  allLeasedIds.reserve(leasedIds.size() + secondLeasedIds.size());
  for (const qint64 id : leasedIds)
  {
    allLeasedIds.push_back(id);
  }
  for (const qint64 id : secondLeasedIds)
  {
    allLeasedIds.push_back(id);
  }
  QCOMPARE(allLeasedIds.size(), 512);
  error.clear();
  QVERIFY2(
    dedup::DurableScanState::returnLeasedFileJobs(
      database, sessionId, allLeasedIds, &error),
    qPrintable(error));

  const auto returnedCounts = dedup::DurableScanState::activeCandidateCounts(
    database, sessionId, &error);
  QVERIFY2(returnedCounts.has_value(), qPrintable(error));
  QCOMPARE(returnedCounts->pending, qint64{512});
  QCOMPARE(returnedCounts->leased, qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1 AND state=0")
        .arg(sessionId)),
    qint64{512});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1 AND state=1")
        .arg(sessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT pending_count FROM scan_discovery_active_volume_counts "
        "WHERE session_id=%1 AND volume_key=X'2222222222222222'")
        .arg(sessionId)),
    qint64{256});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT leased_count FROM scan_discovery_active_volume_counts "
        "WHERE session_id=%1 AND volume_key=X'2222222222222222'")
        .arg(sessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT pending_count FROM scan_discovery_active_volume_counts "
        "WHERE session_id=%1 AND volume_key=X'2323232323232323'")
        .arg(sessionId)),
    qint64{256});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT leased_count FROM scan_discovery_active_volume_counts "
        "WHERE session_id=%1 AND volume_key=X'2323232323232323'")
        .arg(sessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT file_lease_count FROM scan_discovery_volume_admission "
        "WHERE session_id=%1 AND volume_key=X'2222222222222222'")
        .arg(sessionId)),
    qint64{256});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral(
        "SELECT file_lease_count FROM scan_discovery_volume_admission "
        "WHERE session_id=%1 AND volume_key=X'2323232323232323'")
        .arg(sessionId)),
    qint64{1'000'256});
}

void DurableScanStateTests::softLanesShareTheGlobalCandidateCap()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  QVERIFY(exec(database, QStringLiteral("UPDATE scan_discovery_dirs SET state=2")));

  QVector<qint64> directoryIds;
  directoryIds.push_back(scalar(database, QStringLiteral("SELECT id FROM scan_discovery_dirs")));
  for (int ordinal = 1; ordinal < 8; ++ordinal)
  {
    const QByteArray volumeKey = bytes(8, static_cast<char>('\x22' + ordinal));
    const QByteArray volumeSerial = bytes(8, static_cast<char>('\x33' + ordinal));
    QSqlQuery volume(database);
    volume.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_volumes("
      "session_id,volume_key,volume_serial,journal_supported,baseline_usn,cursor_usn,state) "
      "VALUES(?,?,?,0,0,0,0)"));
    volume.addBindValue(sessionId);
    volume.addBindValue(volumeKey);
    volume.addBindValue(volumeSerial);
    QVERIFY2(volume.exec(), qPrintable(volume.lastError().text()));
    QSqlQuery directory(database);
    directory.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_dirs("
      "session_id,scope_ordinal,generation,relative_path,relative_path_key,volume_key,"
      "directory_file_id,state) VALUES(?,?,1,'',?,?,?,2)"));
    directory.addBindValue(sessionId);
    directory.addBindValue(ordinal);
    directory.addBindValue(QByteArray::number(ordinal + 1));
    directory.addBindValue(volumeKey);
    directory.addBindValue(bytes(16, static_cast<char>('\x50' + ordinal)));
    QVERIFY2(directory.exec(), qPrintable(directory.lastError().text()));
    directoryIds.push_back(directory.lastInsertId().toLongLong());
  }

  for (int ordinal = 0; ordinal < 8; ++ordinal)
  {
    QSqlQuery spool(database);
    const QString sql = QStringLiteral(
      "WITH digit(value) AS ("
      "VALUES(0),(1),(2),(3),(4),(5),(6),(7),(8),(9)),"
      "numbers(value) AS (SELECT a.value+10*b.value+100*c.value+1000*d.value "
      "FROM digit a CROSS JOIN digit b CROSS JOIN digit c CROSS JOIN digit d) "
      "INSERT INTO scan_discovery_file_spool("
      "session_id,directory_id,entry_kind,entry_key,relative_path,volume_serial,file_id,"
      "parent_volume_serial,parent_file_id,media_type,created_ms,updated_ms) "
      "SELECT ?,?,1,CAST(printf('v%d-%04d',?,value) AS BLOB),"
      "printf('v%d-%04d.mov',?,value),?,zeroblob(16),?,zeroblob(16),"
      "2,100,100 FROM numbers");
    QVERIFY2(spool.prepare(sql), qPrintable(spool.lastError().text()));
    spool.addBindValue(sessionId);
    spool.addBindValue(directoryIds.at(ordinal));
    spool.addBindValue(ordinal);
    spool.addBindValue(ordinal);
    spool.addBindValue(bytes(8, static_cast<char>('\x33' + ordinal)));
    spool.addBindValue(bytes(8, static_cast<char>('\x33' + ordinal)));
    QVERIFY2(spool.exec(), qPrintable(spool.lastError().text()));
  }
  QVERIFY(exec(
    database,
    QStringLiteral(
      "UPDATE scan_discovery_dirs SET pending_file_jobs=10000 "
      "WHERE session_id=%1 AND state=2")
      .arg(sessionId)));
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool")),
    qint64{80'000});

  QString error;
  const auto leased =
    dedup::DurableScanState::leaseFileCandidates(database, sessionId, 1, &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(leased.size(), 1);
  QSqlQuery counts(database);
  QVERIFY(counts.exec(QStringLiteral(
    "SELECT directory.volume_key,COUNT(*) FROM scan_discovery_files AS file "
    "JOIN scan_discovery_dirs AS directory ON directory.id=file.directory_id "
    "WHERE file.state IN(0,1) GROUP BY directory.volume_key ORDER BY directory.volume_key")));
  int volumeCount = 0;
  while (counts.next())
  {
    QCOMPARE(
      counts.value(1).toLongLong(),
      dedup::kDiscoverySpoolPromotionBatchSize / qint64{8});
    ++volumeCount;
  }
  QCOMPARE(volumeCount, 8);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_files WHERE state IN(0,1)")),
    dedup::kDiscoverySpoolPromotionBatchSize);
}

void DurableScanStateTests::supersededSessionGcRangeDeletePreservesBoundariesAndActiveRows()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  QVERIFY(exec(database, QStringLiteral("PRAGMA journal_mode=WAL")));
  QVERIFY(exec(database, QStringLiteral("PRAGMA wal_autocheckpoint=0")));

  const qint64 superseded = seedSession(database, bytes(32, '\x21'));
  const qint64 current = seedSession(database, bytes(32, '\x22'));
  QVERIFY(superseded > 0 && current > superseded);
  QVERIFY(seedIncludedScope(database, superseded));
  QVERIFY(seedIncludedScope(database, current));
  QVERIFY(seedVolumeAndDirectory(database, superseded));
  QVERIFY(seedVolumeAndDirectory(database, current));
  const qint64 dirSuperseded = scalar(
    database,
    QStringLiteral("SELECT id FROM scan_discovery_dirs WHERE session_id=%1 LIMIT 1").arg(superseded));
  const qint64 dirCurrent = scalar(
    database,
    QStringLiteral("SELECT id FROM scan_discovery_dirs WHERE session_id=%1 LIMIT 1").arg(current));

  const auto insertCompact = [&](const QString& table, const qint64 sessionId, const qint64 dirId,
                                 const int state, const QString& prefix, const int count) {
    const bool spool = table == QStringLiteral("scan_discovery_file_spool");
    QSqlQuery q(database);
    QVERIFY2(
      q.prepare(
        spool
          ? QStringLiteral(
              "INSERT INTO scan_discovery_file_spool("
              "session_id,directory_id,entry_kind,entry_key,leaf_name,"
              "volume_serial,file_id,parent_volume_serial,parent_file_id,created_ms,updated_ms) "
              "VALUES(?,?,0,?,?,zeroblob(8),zeroblob(16),zeroblob(8),zeroblob(16),100,100)")
          : QStringLiteral(
              "INSERT INTO %1(session_id,directory_id,relative_path,path_key,leaf_name,leaf_key,"
              "volume_serial,file_id,parent_volume_serial,parent_file_id,created_ms,updated_ms%2) "
              "VALUES(?,?,NULL,NULL,?,?,zeroblob(8),zeroblob(16),zeroblob(8),zeroblob(16),100,100%3)")
              .arg(table, state >= 0 ? QStringLiteral(",state,error") : QString{},
                   state >= 0 ? QStringLiteral(",%1,''").arg(state) : QString{})),
      qPrintable(q.lastError().text()));
    for (int i = 0; i < count; ++i)
    {
      const QString leaf = QStringLiteral("%1-%2.jpg").arg(prefix).arg(i);
      QByteArray leafKey("LK\1", 3);
      leafKey.append(reinterpret_cast<const char*>(leaf.utf16()), leaf.size() * 2);
      q.bindValue(0, sessionId);
      q.bindValue(1, dirId);
      q.bindValue(2, spool ? QVariant(leafKey) : QVariant(leaf));
      q.bindValue(3, spool ? QVariant(leaf) : QVariant(leafKey));
      QVERIFY2(q.exec(), qPrintable(q.lastError().text()));
      q.finish();
    }
  };

  // Seed 40 spool rows, plus mixed uniform (10x state=2, 5x state=3) and non-compact rows.
  insertCompact(QStringLiteral("scan_discovery_file_spool"), superseded, dirSuperseded, -1,
                QStringLiteral("sp"), 40);
  insertCompact(QStringLiteral("scan_discovery_file_spool"), current, dirCurrent, -1,
                QStringLiteral("cursp"), 7);
  insertCompact(QStringLiteral("scan_discovery_files"), superseded, dirSuperseded, 2,
                QStringLiteral("f2"), 10);
  insertCompact(QStringLiteral("scan_discovery_files"), superseded, dirSuperseded, 3,
                QStringLiteral("f3"), 5);
  insertCompact(QStringLiteral("scan_discovery_files"), current, dirCurrent, 2,
                QStringLiteral("curf"), 6);

  QString error;
  dedup::SupersededSessionGcContinuation continuation;
  bool moreRemaining = true;
  int steps = 0;
  while (moreRemaining && steps++ < 32)
  {
    // Page size 13 exercises straddling across FileSpool and state 2->3 DiscoveryFiles boundaries.
    const auto gc = dedup::DurableScanState::retireSupersededSessions(
      database, current, 13, &error, 0, &continuation);
    QVERIFY2(gc.has_value(), qPrintable(error));
    moreRemaining = gc->moreRemaining;
  }
  QVERIFY(!moreRemaining);
  QCOMPARE(scalar(database, QStringLiteral(
    "SELECT COUNT(*) FROM scan_discovery_file_spool WHERE session_id=%1").arg(superseded)), qint64{0});
  QCOMPARE(scalar(database, QStringLiteral(
    "SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1").arg(superseded)), qint64{0});
  QCOMPARE(scalar(database, QStringLiteral(
    "SELECT COUNT(*) FROM scan_discovery_file_spool WHERE session_id=%1").arg(current)), qint64{7});
  QCOMPARE(scalar(database, QStringLiteral(
    "SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1").arg(current)), qint64{6});
}

void DurableScanStateTests::rollingStoragePressureReliefReclaimsMultipleFreelistPages()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  QVERIFY(exec(database, QStringLiteral("PRAGMA journal_mode=WAL")));
  const qint64 current = seedSession(database, bytes(32, '\x33'));
  QVERIFY(current > 0);

  QVERIFY(exec(database, QStringLiteral("CREATE TABLE relief_blob(id INTEGER PRIMARY KEY, payload BLOB)")));
  QVERIFY(database.transaction());
  QSqlQuery insert(database);
  QVERIFY(insert.prepare(QStringLiteral("INSERT INTO relief_blob(payload) VALUES(?)")));
  const QByteArray payload(4096, 'r');
  for (int i = 0; i < 120; ++i)
  {
    insert.bindValue(0, payload);
    QVERIFY(insert.exec());
    insert.finish();
  }
  QVERIFY(database.commit());
  QVERIFY(exec(database, QStringLiteral("DROP TABLE relief_blob")));
  const qint64 freelistBefore = scalar(database, QStringLiteral("PRAGMA freelist_count"));
  QVERIFY(freelistBefore > 16);

  const dedup::RollingStoragePressureReliefResult relief =
    dedup::DurableScanState::relieveRollingSlotStoragePressure(
      database, database.databaseName(), current, 16);
  QVERIFY2(relief.ready(), qPrintable(relief.errorMessage));
  QVERIFY(relief.incrementalVacuumAttempted);
  QVERIFY(relief.incrementalVacuumPagesReclaimed > 16);
  QVERIFY(relief.incrementalVacuumPagesReclaimed <= relief.incrementalVacuumPagesRequested);
}

void DurableScanStateTests::successfulFilePruneSupportsExpandedPageAndPreservesDefaults()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  QVERIFY(exec(database, QStringLiteral("PRAGMA journal_mode=WAL")));
  const qint64 sessionId = seedSession(database, bytes(32, '\x44'));
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  QVERIFY(exec(database, QStringLiteral(
    "UPDATE scan_discovery_sessions SET candidate_count_valid=1, unique_checked_count_valid=1 WHERE id=%1")
    .arg(sessionId)));
  const qint64 dirId = scalar(
    database,
    QStringLiteral("SELECT id FROM scan_discovery_dirs WHERE session_id=%1 LIMIT 1").arg(sessionId));
  QVERIFY(exec(database, QStringLiteral(
    "UPDATE scan_discovery_dirs SET state=3, error='', pending_file_jobs=0 WHERE id=%1").arg(dirId)));

  QSqlQuery insFile(database);
  QVERIFY(insFile.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_files(session_id,directory_id,relative_path,path_key,leaf_name,leaf_key,"
    "volume_serial,file_id,parent_volume_serial,parent_file_id,created_ms,updated_ms,state,error) "
    "VALUES(?,?,NULL,NULL,?,?,zeroblob(8),zeroblob(16),zeroblob(8),zeroblob(16),100,100,2,'')")));
  QVector<QByteArray> memberKeys;
  memberKeys.reserve(200);
  for (int i = 0; i < 200; ++i)
  {
    const QString leaf = QStringLiteral("prune-%1.jpg").arg(i);
    const QString fullPath = QStringLiteral("C:/scope/") + leaf;
    const QByteArray fullKey = dedup::binaryPathKeyForDatabase(QStringView(fullPath)).value();
    QByteArray leafKey("LK\1", 3);
    leafKey.append(reinterpret_cast<const char*>(leaf.utf16()), leaf.size() * 2);
    insFile.bindValue(0, sessionId);
    insFile.bindValue(1, dirId);
    insFile.bindValue(2, leaf);
    insFile.bindValue(3, leafKey);
    QVERIFY2(insFile.exec(), qPrintable(insFile.lastError().text()));
    insFile.finish();
    memberKeys.push_back(fullKey);
  }
  QString membershipError;
  QVERIFY2(
    dedup::DurableScanState::upsertCandidateMembershipKeys(
      database, sessionId, 1, memberKeys, nullptr, &membershipError, 1, false),
    qPrintable(membershipError));

  // Default signature must retain 128-file page cap for compatibility.
  QString error;
  dedup::SuccessfulFilePruneCursor defaultCursor;
  const auto defaultPage = dedup::DurableScanState::pruneSuccessfulFileWorkPage(
    database, sessionId, 1, 0, defaultCursor, &error);
  QVERIFY2(defaultPage.has_value(), qPrintable(error));
  QCOMPARE(defaultPage->filesExamined, qint64{128});
  QCOMPARE(defaultPage->rowsRemoved, qint64{128});

  // Explicit expanded parameters drain the remaining 72 rows from a fresh cursor in one call.
  dedup::SuccessfulFilePruneCursor expandedCursor;
  const auto expandedPage = dedup::DurableScanState::pruneSuccessfulFileWorkPage(
    database, sessionId, 1, 0, expandedCursor, &error, 64, 512);
  QVERIFY2(expandedPage.has_value(), qPrintable(error));
  QCOMPARE(expandedPage->rowsRemoved, qint64{72});
  QCOMPARE(scalar(database, QStringLiteral(
    "SELECT COUNT(*) FROM scan_discovery_files WHERE session_id=%1").arg(sessionId)), qint64{0});
}

void DurableScanStateTests::boundedSpoolCountersTrackInsertPromoteDeleteAndDirectoryCascade()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));

  const qint64 dir1 = scalar(
    database,
    QStringLiteral("SELECT id FROM scan_discovery_dirs WHERE session_id=%1 ORDER BY id LIMIT 1")
      .arg(sessionId));
  QVERIFY(dir1 > 0);
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_dirs SET state=2,pending_file_jobs=2 WHERE id=%1")
      .arg(dir1)));

  const auto insertSpool = [&](const qint64 dirId, const int startIndex, const int count) {
    QSqlQuery insert(database);
    QVERIFY2(
      insert.prepare(QStringLiteral(
        "INSERT INTO scan_discovery_file_spool("
        "session_id,directory_id,entry_kind,entry_key,relative_path,volume_serial,file_id,"
        "parent_volume_serial,parent_file_id,media_type,created_ms,updated_ms) "
        "VALUES(?,?,1,?,?,?,?,?,?,1,100,100)")),
      qPrintable(insert.lastError().text()));
    for (int i = 0; i < count; ++i)
    {
      const int idx = startIndex + i;
      insert.bindValue(0, sessionId);
      insert.bindValue(1, dirId);
      insert.bindValue(2, QByteArrayLiteral("spool-key-") + QByteArray::number(idx));
      insert.bindValue(3, QStringLiteral("spool-%1.jpg").arg(idx));
      insert.bindValue(4, bytes(8, '\x33'));
      insert.bindValue(5, bytes(16, static_cast<char>(0x40 + (idx % 32))));
      insert.bindValue(6, bytes(8, '\x33'));
      insert.bindValue(7, bytes(16, '\x55'));
      QVERIFY2(insert.exec(), qPrintable(insert.lastError().text()));
      insert.finish();
    }
  };

  // Pre-insert 2 rows before initializing spool counters to test lazy seeding.
  insertSpool(dir1, 0, 2);
  QString error;
  auto count = dedup::DurableScanState::spooledCandidateCount(database, sessionId, &error);
  QVERIFY2(count.has_value(), qPrintable(error));
  QCOMPARE(*count, qint64{2});

  // Promoting via leaseFileCandidates deletes from spool and triggers decrement to 0.
  const auto leased = dedup::DurableScanState::leaseFileCandidates(database, sessionId, 1, &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QCOMPARE(leased.size(), 1);
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool WHERE session_id=%1").arg(sessionId)),
    qint64{0});
  count = dedup::DurableScanState::spooledCandidateCount(database, sessionId, &error);
  QVERIFY2(count.has_value(), qPrintable(error));
  QCOMPARE(*count, qint64{0});

  // Insert child directory and 3 spool rows -> trigger increments counter to 3.
  QSqlQuery addDir(database);
  QVERIFY2(
    addDir.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_dirs("
      "session_id,scope_ordinal,generation,relative_path,relative_path_key,"
      "volume_key,directory_file_id,parent_directory_id,state) "
      "VALUES(?,0,1,'child',?,?,?, ?,0)")),
    qPrintable(addDir.lastError().text()));
  addDir.bindValue(0, sessionId);
  addDir.bindValue(1, QByteArrayLiteral("child-key"));
  addDir.bindValue(2, bytes(8, '\x22'));
  addDir.bindValue(3, bytes(16, '\x56'));
  addDir.bindValue(4, dir1);
  QVERIFY2(addDir.exec(), qPrintable(addDir.lastError().text()));
  const qint64 dir2 = addDir.lastInsertId().toLongLong();
  addDir.finish();
  insertSpool(dir2, 10, 3);
  count = dedup::DurableScanState::spooledCandidateCount(database, sessionId, &error);
  QVERIFY2(count.has_value(), qPrintable(error));
  QCOMPARE(*count, qint64{3});

  // Cascade-deleting child directory subtracts via BEFORE DELETE trigger without underflow.
  QVERIFY(exec(database, QStringLiteral("DELETE FROM scan_discovery_dirs WHERE id=%1").arg(dir2)));
  count = dedup::DurableScanState::spooledCandidateCount(database, sessionId, &error);
  QVERIFY2(count.has_value(), qPrintable(error));
  QCOMPARE(*count, qint64{0});

  // Deferred volume exclusions apply to spooledCandidateCount().
  insertSpool(dir1, 20, 2);
  count = dedup::DurableScanState::spooledCandidateCount(database, sessionId, &error);
  QVERIFY2(count.has_value(), qPrintable(error));
  QCOMPARE(*count, qint64{2});

  QSqlQuery defer(database);
  QVERIFY2(
    defer.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_volume_deferrals("
      "session_id,volume_key,reason,is_deferred,deferred_ms,updated_ms) "
      "VALUES(?,?,'slow volume',1,100,100)")),
    qPrintable(defer.lastError().text()));
  defer.bindValue(0, sessionId);
  defer.bindValue(1, bytes(8, '\x22'));
  QVERIFY2(defer.exec(), qPrintable(defer.lastError().text()));
  defer.finish();

  count = dedup::DurableScanState::spooledCandidateCount(database, sessionId, &error);
  QVERIFY2(count.has_value(), qPrintable(error));
  QCOMPARE(*count, qint64{0});

  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_volume_deferrals SET is_deferred=0 WHERE session_id=%1")
      .arg(sessionId)));
  count = dedup::DurableScanState::spooledCandidateCount(database, sessionId, &error);
  QVERIFY2(count.has_value(), qPrintable(error));
  QCOMPARE(*count, qint64{2});
}

void DurableScanStateTests::prefetchDirectoryLeaseEnforcesSpoolWatermarksAndPerVolumeSoftCap()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);

  const QByteArray vol1 = bytes(8, '\x21');
  const QByteArray vol2 = bytes(8, '\x22');
  const QByteArray vol3Deferred = bytes(8, '\x23');
  const QByteArray* volumes[] = {&vol1, &vol2, &vol3Deferred};
  for (int i = 0; i < 3; ++i)
  {
    QSqlQuery scope(database);
    QVERIFY2(
      scope.prepare(QStringLiteral(
        "INSERT INTO scan_discovery_scopes("
        "session_id,scope_kind,ordinal,locator,path_key,root_volume_serial,"
        "root_file_id,volume_key,enabled) VALUES(?,0,?,?,?,?,?,?,1)")),
      qPrintable(scope.lastError().text()));
    scope.bindValue(0, sessionId);
    scope.bindValue(1, i);
    scope.bindValue(2, QStringLiteral("C:/vol-%1").arg(i));
    scope.bindValue(3, QByteArrayLiteral("scope-key-") + QByteArray::number(i));
    scope.bindValue(4, bytes(8, static_cast<char>(0x30 + i)));
    scope.bindValue(5, bytes(16, static_cast<char>(0x50 + i)));
    scope.bindValue(6, *volumes[i]);
    QVERIFY2(scope.exec(), qPrintable(scope.lastError().text()));

    QSqlQuery vol(database);
    QVERIFY2(
      vol.prepare(QStringLiteral(
        "INSERT INTO scan_discovery_volumes("
        "session_id,volume_key,volume_serial,journal_supported,journal_id,"
        "baseline_usn,cursor_usn,fence_usn,state) VALUES(?,?,?,1,?,10,10,0,0)")),
      qPrintable(vol.lastError().text()));
    vol.bindValue(0, sessionId);
    vol.bindValue(1, *volumes[i]);
    vol.bindValue(2, bytes(8, static_cast<char>(0x30 + i)));
    vol.bindValue(3, bytes(8, static_cast<char>(0x40 + i)));
    QVERIFY2(vol.exec(), qPrintable(vol.lastError().text()));
  }
  QSqlQuery defer(database);
  QVERIFY2(
    defer.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_volume_deferrals("
      "session_id,volume_key,reason,is_deferred,deferred_ms,updated_ms) "
      "VALUES(?,?,'slow',1,100,100)")),
    qPrintable(defer.lastError().text()));
  defer.bindValue(0, sessionId);
  defer.bindValue(1, vol3Deferred);
  QVERIFY2(defer.exec(), qPrintable(defer.lastError().text()));

  const auto insertDir = [&](const int scopeOrdinal, const QByteArray& volKey, const QString& path,
                             const int tokenByte) -> qint64 {
    QSqlQuery dir(database);
    dir.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_dirs("
      "session_id,scope_ordinal,generation,relative_path,relative_path_key,"
      "volume_key,directory_file_id,state) VALUES(?,?,1,?,?,?,?,0)"));
    dir.bindValue(0, sessionId);
    dir.bindValue(1, scopeOrdinal);
    dir.bindValue(2, path);
    dir.bindValue(3, path.toUtf8());
    dir.bindValue(4, volKey);
    dir.bindValue(5, bytes(16, static_cast<char>(tokenByte)));
    if (!dir.exec())
      return 0;
    return dir.lastInsertId().toLongLong();
  };

  const qint64 d1a = insertDir(0, vol1, QStringLiteral("d1a"), 0x61);
  const qint64 d1b = insertDir(0, vol1, QStringLiteral("d1b"), 0x62);
  const qint64 d1c = insertDir(0, vol1, QStringLiteral("d1c"), 0x63);
  const qint64 d2a = insertDir(1, vol2, QStringLiteral("d2a"), 0x64);
  const qint64 d3a = insertDir(2, vol3Deferred, QStringLiteral("d3a"), 0x65);
  QVERIFY(d1a > 0 && d1b > 0 && d1c > 0 && d2a > 0 && d3a > 0);

  const auto insertSpoolRows = [&](const qint64 dirId, const int prefix, const int count) {
    QSqlQuery ins(database);
    QVERIFY2(
      ins.prepare(QStringLiteral(
        "INSERT INTO scan_discovery_file_spool("
        "session_id,directory_id,entry_kind,entry_key,relative_path,volume_serial,file_id,"
        "parent_volume_serial,parent_file_id,media_type,created_ms,updated_ms) "
        "VALUES(?,?,1,?,?,?,?,?,?,1,100,100)")),
      qPrintable(ins.lastError().text()));
    for (int i = 0; i < count; ++i)
    {
      const QByteArray key =
        QByteArrayLiteral("p-") + QByteArray::number(prefix) + '-' + QByteArray::number(i);
      ins.bindValue(0, sessionId);
      ins.bindValue(1, dirId);
      ins.bindValue(2, key);
      ins.bindValue(3, QStringLiteral("f-%1-%2.jpg").arg(prefix).arg(i));
      ins.bindValue(4, bytes(8, '\x31'));
      ins.bindValue(5, bytes(16, static_cast<char>(0x70 + (i % 16))));
      ins.bindValue(6, bytes(8, '\x31'));
      ins.bindValue(7, bytes(16, '\x55'));
      QVERIFY2(ins.exec(), qPrintable(ins.lastError().text()));
      ins.finish();
    }
  };

  // Seed 4 spool rows on V1 (hits volumeSoft=4) and 10 rows on deferred V3 (must not block).
  insertSpoolRows(d1a, 1, 4);
  insertSpoolRows(d3a, 3, 10);

  QString error;
  bool capacityReached = false;
  auto lease = dedup::DurableScanState::leaseNextDirectory(
    database, sessionId, bytes(16, '\xa1'), &error, &capacityReached, true, 8, 4);
  QVERIFY2(lease.has_value(), qPrintable(error));
  QVERIFY(!capacityReached);
  QCOMPARE(lease->volumeKey, vol2);

  // V2 has no remaining pending dirs; V1 is above soft cap 4 but global non-deferred spool 4 < 8.
  lease = dedup::DurableScanState::leaseNextDirectory(
    database, sessionId, bytes(16, '\xa2'), &error, &capacityReached, true, 8, 4);
  QVERIFY2(lease.has_value(), qPrintable(error));
  QVERIFY(!capacityReached);
  QCOMPARE(lease->volumeKey, vol1);

  // Push V1 non-deferred spool to 8 == maxSpool (8): high watermark blocks prefetch.
  insertSpoolRows(d1a, 2, 4);
  lease = dedup::DurableScanState::leaseNextDirectory(
    database, sessionId, bytes(16, '\xa3'), &error, &capacityReached, true, 8, 4);
  QVERIFY(!lease.has_value());
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QVERIFY(capacityReached);

  // Hysteresis: removing 2 rows leaves 6 >= low watermark (5), still paused.
  QVERIFY(exec(
    database,
    QStringLiteral(
      "DELETE FROM scan_discovery_file_spool "
      "WHERE (session_id,directory_id,entry_kind,entry_key) IN ("
      "SELECT session_id,directory_id,entry_kind,entry_key FROM scan_discovery_file_spool "
      "WHERE session_id=%1 AND directory_id=%2 LIMIT 2)")
      .arg(sessionId).arg(d1a)));
  lease = dedup::DurableScanState::leaseNextDirectory(
    database, sessionId, bytes(16, '\xa4'), &error, &capacityReached, true, 5, 4);
  QVERIFY(!lease.has_value());
  QVERIFY2(error.isEmpty(), qPrintable(error));
  QVERIFY(capacityReached);

  // Dropping below low watermark (4 < 5) resumes leasing V1.
  QVERIFY(exec(
    database,
    QStringLiteral(
      "DELETE FROM scan_discovery_file_spool "
      "WHERE (session_id,directory_id,entry_kind,entry_key) IN ("
      "SELECT session_id,directory_id,entry_kind,entry_key FROM scan_discovery_file_spool "
      "WHERE session_id=%1 AND directory_id=%2 LIMIT 2)")
      .arg(sessionId).arg(d1a)));
  lease = dedup::DurableScanState::leaseNextDirectory(
    database, sessionId, bytes(16, '\xa5'), &error, &capacityReached, true, 5, 4);
  QVERIFY2(lease.has_value(), qPrintable(error));
  QVERIFY(!capacityReached);
  QCOMPARE(lease->volumeKey, vol1);

  // Release directory leases and retire session -> GC must drain spool counters and state cleanly.
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_dirs SET state=3,lease_token=NULL WHERE session_id=%1")
      .arg(sessionId)));
  QVERIFY(exec(
    database,
    QStringLiteral("UPDATE scan_discovery_sessions SET state=4 WHERE id=%1").arg(sessionId)));
  const auto current =
    dedup::DurableScanState::createBaselineSession(database, supersededGcSeed(2), &error);
  QVERIFY2(current.has_value(), qPrintable(error));

  bool moreRemaining = true;
  int iterations = 0;
  while (moreRemaining && iterations++ < 64)
  {
    const auto gc = dedup::DurableScanState::retireSupersededSessions(
      database, current->id, 1024, &error);
    QVERIFY2(gc.has_value(), qPrintable(error));
    moreRemaining = gc->moreRemaining;
  }
  QVERIFY(!moreRemaining);
  QCOMPARE(
    scalar(database, QStringLiteral(
      "SELECT COUNT(*) FROM scan_discovery_spool_volume_counts WHERE session_id=%1").arg(sessionId)),
    qint64{0});
  QCOMPARE(
    scalar(database, QStringLiteral(
      "SELECT COUNT(*) FROM scan_discovery_spool_volume_count_state WHERE session_id=%1").arg(sessionId)),
    qint64{0});
  QCOMPARE(
    scalar(database, QStringLiteral(
      "SELECT COUNT(*) FROM scan_discovery_file_spool WHERE session_id=%1").arg(sessionId)),
    qint64{0});
  QCOMPARE(
    scalar(database, QStringLiteral(
      "SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id=%1").arg(sessionId)),
    qint64{0});
}

void DurableScanStateTests::compactCandidateMembershipNormalizesPrefixesAndSupportsScopeRestartAndGc()
{
  // Part 1: Verify Drive, Drive-root, UNC, bare UNC root, and raw fallback normalization.
  const auto key = [](const QString& path) {
    return dedup::binaryPathKeyForDatabase(QStringView(path)).value();
  };
  {
    TemporaryDatabase fixture;
    QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
    QSqlDatabase& database = fixture.database();
    const qint64 sessionId = seedSession(database);
    QVERIFY(sessionId > 0);

    const QVector<QByteArray> keys{
      key(QStringLiteral("C:/Scope/Album/a.jpg")),
      key(QStringLiteral("C:/Scope/Album/b.jpg")),
      key(QStringLiteral("C:/Scope/Album/c.jpg")),
      key(QStringLiteral("C:/root1.jpg")),
      key(QStringLiteral("C:/root2.jpg")),
      key(QStringLiteral("//nas01/photos/sub/1.jpg")),
      key(QStringLiteral("//nas01/photos/sub/2.jpg")),
      key(QStringLiteral("//nas01/photos/root.jpg")),
      key(QStringLiteral("//nas01/photos")),
      QByteArray::fromHex("deadbeef"),
    };
    const auto bareUncParts =
      dedup::DurableScanState::compactMembershipKeyParts(key(QStringLiteral("//nas01/photos")));
    QVERIFY(bareUncParts.dirKey.isEmpty() && !bareUncParts.dirKey.isNull());
    QCOMPARE(bareUncParts.leafHash.size(), 16);
    const auto rawParts =
      dedup::DurableScanState::compactMembershipKeyParts(QByteArray::fromHex("deadbeef"));
    QVERIFY(rawParts.dirKey.isEmpty() && !rawParts.dirKey.isNull());
    QCOMPARE(rawParts.leafHash.size(), 16);
    QVERIFY(bareUncParts.leafHash != rawParts.leafHash);

    QString error;
    qint64 changed = 0;
    QVERIFY2(
      dedup::DurableScanState::upsertCandidateMembershipKeys(
        database, sessionId, 1, keys, &changed, &error),
      qPrintable(error));
    QCOMPARE(changed, qint64{keys.size()});
    QCOMPARE(
      scalar(
        database,
        QStringLiteral("SELECT COUNT(*) FROM scan_discovery_candidate_membership WHERE session_id=%1")
          .arg(sessionId)),
      qint64{keys.size()});
    // Expect 5 distinct prefix rows:
    // "WL1:1:C:/Scope/Album", "WL1:1:C:/", "WL1:2://nas01/photos/sub",
    // "WL1:2://nas01/photos", and "" (fallback raw keys).
    QCOMPARE(
      scalar(
        database,
        QStringLiteral("SELECT COUNT(*) FROM scan_discovery_membership_prefixes WHERE session_id=%1")
          .arg(sessionId)),
      qint64{5});
    QCOMPARE(
      dedup::DurableScanState::lookupCandidateMembershipPlanGeneration(
        database, sessionId, keys.first(), &error)
        .value_or(-1),
      1);
    QCOMPARE(
      dedup::DurableScanState::lookupCandidateMembershipPlanGeneration(
        database, sessionId, key(QStringLiteral("C:/Scope/Album/missing.jpg")), &error)
        .value_or(-1),
      0);
  }

  // Part 2: Verify scope restart removes target subtree + unreferenced prefixes while
  // preserving sibling prefix ("C:/Scope2"), and multi-page GC drains both tables.
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  QSqlDatabase& database = fixture.database();
  QString error;
  const auto seeded = seedIncompleteTraversalRestartTarget(database, &error);
  QVERIFY2(seeded.has_value(), qPrintable(error));
  const IncompleteTraversalRestartSeed target = *seeded;

  // Replace synthetic target scope key with a real binary WL1 key so
  // compactMembershipScopeRange resolves exact boundaries, and add sibling C:/Scope2.
  const QByteArray scope1Key = key(QStringLiteral("C:/Scope"));
  const QByteArray scope2Key = key(QStringLiteral("C:/Scope2"));
  QSqlQuery updateScope(database);
  updateScope.prepare(QStringLiteral(
    "UPDATE scan_discovery_scopes SET locator='C:/Scope', path_key=? "
    "WHERE session_id=? AND scope_kind=0 AND ordinal=0"));
  updateScope.addBindValue(scope1Key);
  updateScope.addBindValue(target.sessionId);
  QVERIFY2(updateScope.exec(), qPrintable(updateScope.lastError().text()));
  QSqlQuery updateIssue(database);
  updateIssue.prepare(QStringLiteral(
    "UPDATE scan_directory_issues SET scope_path_key=?, scope_locator='C:/Scope' WHERE id=?"));
  updateIssue.addBindValue(scope1Key);
  updateIssue.addBindValue(target.issueId);
  QVERIFY2(updateIssue.exec(), qPrintable(updateIssue.lastError().text()));

  const QByteArray siblingVolumeKey = bytes(8, '\x29');
  QSqlQuery addSiblingVolume(database);
  addSiblingVolume.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_volumes("
    "session_id,volume_key,volume_serial,journal_supported,journal_id,baseline_usn,"
    "cursor_usn,fence_usn,state) VALUES(?,?,?,1,?,10,10,10,3)"));
  addSiblingVolume.addBindValue(target.sessionId);
  addSiblingVolume.addBindValue(siblingVolumeKey);
  addSiblingVolume.addBindValue(siblingVolumeKey);
  addSiblingVolume.addBindValue(bytes(8, '\x49'));
  QVERIFY2(addSiblingVolume.exec(), qPrintable(addSiblingVolume.lastError().text()));

  QSqlQuery addSibling(database);
  addSibling.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_scopes("
    "session_id,scope_kind,ordinal,locator,path_key,root_volume_serial,root_file_id,"
    "volume_key,enabled) VALUES(?,0,1,'C:/Scope2',?,?,?,?,1)"));
  addSibling.addBindValue(target.sessionId);
  addSibling.addBindValue(scope2Key);
  addSibling.addBindValue(siblingVolumeKey);
  addSibling.addBindValue(bytes(16, '\x67'));
  addSibling.addBindValue(siblingVolumeKey);
  QVERIFY2(addSibling.exec(), qPrintable(addSibling.lastError().text()));

  const QVector<QByteArray> scopeMembers{
    key(QStringLiteral("C:/Scope/a.jpg")),
    key(QStringLiteral("C:/Scope/nested/b.jpg")),
    key(QStringLiteral("C:/Scope2/keep.jpg")),
  };
  QVERIFY2(
    dedup::DurableScanState::upsertCandidateMembershipKeys(
      database, target.sessionId, 1, scopeMembers, nullptr, &error),
    qPrintable(error));
  QVERIFY2(
    exec(
      database,
      QStringLiteral("UPDATE scan_discovery_sessions SET discovered_candidates=3 WHERE id=%1")
        .arg(target.sessionId),
      &error),
    qPrintable(error));

  QVERIFY2(
    dedup::DurableScanState::restartIncompleteTraversalScope(
      database,
      target.sessionId,
      target.issueId,
      0,
      scope1Key,
      target.rootFileId,
      target.volumeKey,
      &error),
    qPrintable(error));
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT discovered_candidates FROM scan_discovery_sessions WHERE id=%1")
        .arg(target.sessionId)),
    qint64{1});
  QCOMPARE(
    dedup::DurableScanState::lookupCandidateMembershipPlanGeneration(
      database, target.sessionId, scopeMembers.at(0), &error)
      .value_or(-1),
    0);
  QCOMPARE(
    dedup::DurableScanState::lookupCandidateMembershipPlanGeneration(
      database, target.sessionId, scopeMembers.at(1), &error)
      .value_or(-1),
    0);
  QCOMPARE(
    dedup::DurableScanState::lookupCandidateMembershipPlanGeneration(
      database, target.sessionId, scopeMembers.at(2), &error)
      .value_or(-1),
    1);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_membership_prefixes WHERE session_id=%1")
        .arg(target.sessionId)),
    qint64{1});

  const QVector<QByteArray> extraMembers{
    key(QStringLiteral("C:/Scope/a.jpg")),
    key(QStringLiteral("C:/Scope/b.jpg")),
    key(QStringLiteral("C:/Scope2/keep2.jpg")),
  };
  QVERIFY2(
    dedup::DurableScanState::upsertCandidateMembershipKeys(
      database, target.sessionId, 1, extraMembers, nullptr, &error),
    qPrintable(error));
  QVERIFY2(
    exec(
      database,
      QStringLiteral("UPDATE scan_discovery_dirs SET state=3,lease_token=NULL WHERE session_id=%1")
        .arg(target.sessionId),
      &error),
    qPrintable(error));
  QVERIFY2(
    exec(
      database,
      QStringLiteral("UPDATE scan_discovery_volumes SET state=3 WHERE session_id=%1")
        .arg(target.sessionId),
      &error),
    qPrintable(error));
  QVERIFY2(
    exec(
      database,
      QStringLiteral("UPDATE scan_directory_issues SET resolution=1 WHERE session_id=%1")
        .arg(target.sessionId),
      &error),
    qPrintable(error));
  const auto current =
    dedup::DurableScanState::createBaselineSession(database, supersededGcSeed(2), &error);
  QVERIFY2(current.has_value(), qPrintable(error));

  int iterations = 0;
  bool moreRemaining = true;
  while (moreRemaining && iterations++ < 64)
  {
    const auto gc =
      dedup::DurableScanState::retireSupersededSessions(database, current->id, 2, &error);
    QVERIFY2(gc.has_value(), qPrintable(error));
    moreRemaining = gc->moreRemaining;
  }
  QVERIFY(!moreRemaining);
  QVERIFY(iterations >= 2);
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_candidate_membership WHERE session_id=%1")
        .arg(target.sessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT COUNT(*) FROM scan_discovery_membership_prefixes WHERE session_id=%1")
        .arg(target.sessionId)),
    qint64{0});
  QCOMPARE(
    scalar(
      database,
      QStringLiteral("SELECT phase FROM scan_discovery_gc_cursor WHERE session_id=%1")
        .arg(target.sessionId)),
    qint64{10});
}

void DurableScanStateTests::compactFileSpoolWithoutRowidEnforcesPlansAndCascade()
{
  TemporaryDatabase fixture;
  QVERIFY2(fixture.isValid(), qPrintable(fixture.error()));
  auto& database = fixture.database();

  QSqlQuery schemaSql(database);
  QVERIFY2(
    schemaSql.exec(QStringLiteral(
      "SELECT sql FROM sqlite_schema WHERE type='table' AND name='scan_discovery_file_spool'")),
    qPrintable(schemaSql.lastError().text()));
  QVERIFY(schemaSql.next());
  QVERIFY(schemaSql.value(0).toString().contains(QStringLiteral("WITHOUT ROWID"), Qt::CaseInsensitive));
  schemaSql.finish();

  QHash<QString, int> columns;
  QSqlQuery tableInfo(database);
  QVERIFY2(
    tableInfo.exec(QStringLiteral("PRAGMA table_info(scan_discovery_file_spool)")),
    qPrintable(tableInfo.lastError().text()));
  while (tableInfo.next())
  {
    columns.insert(tableInfo.value(1).toString(), tableInfo.value(5).toInt());
  }
  QVERIFY(!columns.contains(QStringLiteral("id")));
  QVERIFY(!columns.contains(QStringLiteral("leaf_key")));
  QVERIFY(!columns.contains(QStringLiteral("path_key")));
  QCOMPARE(columns.value(QStringLiteral("session_id"), -1), 1);
  QCOMPARE(columns.value(QStringLiteral("directory_id"), -1), 2);
  QCOMPARE(columns.value(QStringLiteral("entry_kind"), -1), 3);
  QCOMPARE(columns.value(QStringLiteral("entry_key"), -1), 4);

  QStringList nonAutoIndexes;
  QSqlQuery indexList(database);
  QVERIFY2(
    indexList.exec(QStringLiteral("PRAGMA index_list(scan_discovery_file_spool)")),
    qPrintable(indexList.lastError().text()));
  while (indexList.next())
  {
    if (indexList.value(3).toString() != QStringLiteral("pk"))
    {
      nonAutoIndexes.push_back(indexList.value(1).toString());
    }
  }
  QCOMPARE(
    nonAutoIndexes, QStringList{QStringLiteral("idx_scan_discovery_file_spool_full_path_unique")});

  const qint64 sessionId = seedSession(database);
  QVERIFY(sessionId > 0);
  QVERIFY(seedIncludedScope(database, sessionId));
  QVERIFY(seedVolumeAndDirectory(database, sessionId));
  const qint64 dir1 = scalar(
    database,
    QStringLiteral("SELECT id FROM scan_discovery_dirs WHERE session_id=%1 LIMIT 1").arg(sessionId));
  QVERIFY(dir1 > 0);
  QSqlQuery insertDir2(database);
  QVERIFY2(
    insertDir2.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_dirs("
      "session_id,scope_ordinal,generation,relative_path,relative_path_key,volume_key,"
      "directory_file_id,parent_directory_id,state) VALUES(?,0,1,'sub',X'737562',?,?,?,2)")),
    qPrintable(insertDir2.lastError().text()));
  insertDir2.bindValue(0, sessionId);
  insertDir2.bindValue(1, bytes(8, '\x33'));
  insertDir2.bindValue(2, bytes(16, '\x56'));
  insertDir2.bindValue(3, QVariant{});
  QVERIFY2(insertDir2.exec(), qPrintable(insertDir2.lastError().text()));
  const qint64 dir2 = insertDir2.lastInsertId().toLongLong();
  QVERIFY(dir2 > dir1);

  QVERIFY(exec(
    database,
    QStringLiteral(
      "CREATE TEMP TABLE IF NOT EXISTS dedup_deferred_file_promotion_keys("
      "session_id INTEGER NOT NULL,directory_id INTEGER NOT NULL,"
      "entry_kind INTEGER NOT NULL,entry_key BLOB NOT NULL,"
      "PRIMARY KEY(session_id,directory_id,entry_kind,entry_key)) WITHOUT ROWID")));

  const auto explain = [&](const QString& sql) {
    QSqlQuery query(database);
    if (!query.exec(QStringLiteral("EXPLAIN QUERY PLAN ") + sql))
    {
      return QStringLiteral("ERROR: ") + query.lastError().text();
    }
    QStringList parts;
    while (query.next())
    {
      parts.push_back(query.value(3).toString());
    }
    return parts.join(QStringLiteral(" | "));
  };

  const QString promoPlan = explain(QStringLiteral(
    "SELECT spool.session_id,spool.directory_id,spool.entry_kind,spool.entry_key "
    "FROM scan_discovery_dirs AS directory "
    "INDEXED BY idx_scan_discovery_dirs_volume_spool_promotable "
    "CROSS JOIN scan_discovery_file_spool AS spool "
    "WHERE directory.session_id=%1 AND directory.volume_key=X'3333333333333333' "
    "AND (directory.state=1 OR (directory.state IN (0,2) AND directory.pending_file_jobs>0)) "
    "AND spool.session_id=directory.session_id AND spool.directory_id=directory.id "
    "ORDER BY directory.state,directory.id,spool.entry_kind,spool.entry_key LIMIT 64")
    .arg(sessionId));
  QVERIFY2(promoPlan.contains(QStringLiteral("PRIMARY KEY")), qPrintable(promoPlan));
  QVERIFY2(!promoPlan.contains(QStringLiteral("SCAN scan_discovery_file_spool"), Qt::CaseInsensitive), qPrintable(promoPlan));
  QVERIFY2(!promoPlan.contains(QStringLiteral("TEMP B-TREE"), Qt::CaseInsensitive), qPrintable(promoPlan));

  const QString deletePlan = explain(QStringLiteral(
    "DELETE FROM scan_discovery_file_spool "
    "WHERE (session_id,directory_id,entry_kind,entry_key) IN ("
    "SELECT session_id,directory_id,entry_kind,entry_key FROM temp.dedup_deferred_file_promotion_keys)"));
  QVERIFY2(deletePlan.contains(QStringLiteral("PRIMARY KEY")), qPrintable(deletePlan));
  QVERIFY2(!deletePlan.contains(QStringLiteral("SCAN scan_discovery_file_spool"), Qt::CaseInsensitive), qPrintable(deletePlan));

  const QString gcSeekPlan = explain(QStringLiteral(
    "SELECT directory_id,entry_kind,entry_key FROM scan_discovery_file_spool "
    "WHERE session_id=%1 AND (directory_id,entry_kind,entry_key)>(0,0,X'01') "
    "ORDER BY directory_id,entry_kind,entry_key LIMIT 64")
    .arg(sessionId));
  QVERIFY2(gcSeekPlan.contains(QStringLiteral("PRIMARY KEY")), qPrintable(gcSeekPlan));
  QVERIFY2(!gcSeekPlan.contains(QStringLiteral("TEMP B-TREE"), Qt::CaseInsensitive), qPrintable(gcSeekPlan));

  const QString gcRangePlan = explain(QStringLiteral(
    "DELETE FROM scan_discovery_file_spool WHERE session_id=%1 "
    "AND (directory_id,entry_kind,entry_key)>=(1,0,X'01') "
    "AND (directory_id,entry_kind,entry_key)<=(2,0,X'02')")
    .arg(sessionId));
  QVERIFY2(gcRangePlan.contains(QStringLiteral("PRIMARY KEY")), qPrintable(gcRangePlan));
  QVERIFY2(!gcRangePlan.contains(QStringLiteral("SCAN scan_discovery_file_spool"), Qt::CaseInsensitive), qPrintable(gcRangePlan));

  const QString leafPlan = explain(QStringLiteral(
    "SELECT 1 FROM scan_discovery_file_spool "
    "WHERE session_id=%1 AND directory_id=%2 AND entry_kind=0 AND entry_key=X'4C4B016100' LIMIT 1")
    .arg(sessionId)
    .arg(dir1));
  QVERIFY2(leafPlan.contains(QStringLiteral("PRIMARY KEY")), qPrintable(leafPlan));
  QVERIFY2(!leafPlan.contains(QStringLiteral("SCAN scan_discovery_file_spool"), Qt::CaseInsensitive), qPrintable(leafPlan));

  const QString legacyPlan = explain(QStringLiteral(
    "SELECT 1 FROM scan_discovery_file_spool "
    "WHERE session_id=%1 AND entry_kind=1 AND entry_key=X'0102' LIMIT 1")
    .arg(sessionId));
  QVERIFY2(legacyPlan.contains(QStringLiteral("idx_scan_discovery_file_spool_full_path_unique")), qPrintable(legacyPlan));
  QVERIFY2(!legacyPlan.contains(QStringLiteral("SCAN scan_discovery_file_spool"), Qt::CaseInsensitive), qPrintable(legacyPlan));

  // Verify composite FK (session_id, directory_id) ON DELETE CASCADE without any secondary dir index.
  QVERIFY(exec(
    database,
    QStringLiteral(
      "INSERT INTO scan_discovery_file_spool("
      "session_id,directory_id,entry_kind,entry_key,relative_path,leaf_name,volume_serial,file_id,"
      "parent_volume_serial,parent_file_id,media_type,created_ms,updated_ms) VALUES "
      "(%1,%2,0,X'4C4B016100',NULL,'a.jpg',zeroblob(8),zeroblob(16),zeroblob(8),zeroblob(16),1,100,100),"
      "(%1,%2,1,X'0102','a-leg.jpg',NULL,zeroblob(8),zeroblob(16),zeroblob(8),zeroblob(16),1,100,100),"
      "(%1,%3,0,X'4C4B016200',NULL,'b.jpg',zeroblob(8),zeroblob(16),zeroblob(8),zeroblob(16),1,100,100)")
      .arg(sessionId)
      .arg(dir1)
      .arg(dir2)));
  QVERIFY(exec(database, QStringLiteral("DELETE FROM scan_discovery_dirs WHERE id=%1").arg(dir1)));
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT COUNT(*) FROM scan_discovery_file_spool WHERE session_id=%1").arg(sessionId)),
    qint64{1});
  QCOMPARE(
    scalar(database, QStringLiteral("SELECT directory_id FROM scan_discovery_file_spool WHERE session_id=%1").arg(sessionId)),
    dir2);
  QSqlQuery fkCheck(database);
  QVERIFY2(fkCheck.exec(QStringLiteral("PRAGMA foreign_key_check")), qPrintable(fkCheck.lastError().text()));
  QVERIFY(!fkCheck.next());
}

QTEST_GUILESS_MAIN(DurableScanStateTests)

#include "DurableScanStateTests.moc"
