#include "DatabaseManager.h"

#include "DatabaseManagerInternal.h"
#include "DatabaseSchema.h"
#include "DatabaseStorageLocation.h"
#include "FileIdentity.h"
#include "FileIdentityQt.h"
#include "IntrinsicPathPolicy.h"
#include "PathUtils.h"
#include "TrashJournal.h"

#include <QtCore/QCryptographicHash>
#include <QtCore/QDataStream>
#include <QtCore/QDateTime>
#include <QtCore/QDebug>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QMetaType>
#include <QtCore/QScopeGuard>
#include <QtCore/QStorageInfo>
#include <QtCore/QUuid>
#include <QtCore/QtGlobal>
#include <QtCore/QVariant>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <algorithm>
#include <limits>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <qt_windows.h>
#endif

namespace {

constexpr QLatin1StringView kScanCacheResetNewSuffix(".scan-cache-reset-new");
constexpr QLatin1StringView kScanCacheResetBackupSuffix(".scan-cache-reset-backup");

qint64 databaseFootprintBytesAtPath(const QString& databasePath)
{
  qint64 bytes = 0;
  for (const QString& suffix :
       {QString(), QStringLiteral("-wal"), QStringLiteral("-shm"), QStringLiteral("-journal")})
  {
    const QFileInfo info(databasePath + suffix);
    if (info.isFile())
    {
      bytes += info.size();
    }
  }
  return bytes;
}

DatabaseManager::WalCheckpointResult checkpointWalAtSafeBoundaryImpl(
  QSqlDatabase& db, const qint64 maximumWalBytes,
  const std::function<bool()>& shouldStop = {})
{
  DatabaseManager::WalCheckpointResult result;
  const QString databasePath = db.databaseName();
  if (databasePath.isEmpty() || databasePath == QStringLiteral(":memory:"))
  {
    return result;
  }

  const dedup::WalFileSizeResult walBefore =
    dedup::DurableScanState::inspectWalFileSize(databasePath);
  if (!walBefore.known)
  {
    result.walBytesBefore = -1;
    result.walBytesAfter = -1;
    result.errorMessage = walBefore.errorMessage;
    return result;
  }
  result.walBytesBefore = walBefore.bytes;
  result.walBytesAfter = result.walBytesBefore;
  if (result.walBytesBefore <= qMax<qint64>(0, maximumWalBytes))
  {
    return result;
  }

  if (shouldStop && shouldStop())
    return result;
  result.attempted = true;
  QSqlQuery passive(db);
  if (!passive.exec(QStringLiteral("PRAGMA wal_checkpoint(PASSIVE)")) || !passive.next())
  {
    result.errorMessage = passive.lastError().isValid()
                            ? passive.lastError().text()
                            : QStringLiteral("SQLite passive WAL checkpoint failed.");
    return result;
  }
  result.busy = passive.value(0).toInt() != 0;
  result.logFrames = passive.value(1).toInt();
  result.checkpointedFrames = passive.value(2).toInt();
  passive.finish();
  const dedup::WalFileSizeResult walAfterPassive =
    dedup::DurableScanState::inspectWalFileSize(databasePath);
  if (!walAfterPassive.known)
  {
    result.walBytesAfter = -1;
    result.errorMessage = walAfterPassive.errorMessage;
    return result;
  }
  result.walBytesAfter = walAfterPassive.bytes;

  if (result.busy || result.checkpointedFrames < result.logFrames)
  {
    result.blocker = QStringLiteral(
      "An active database reader is retaining %1 WAL frame(s).")
                       .arg(qMax(0, result.logFrames - result.checkpointedFrames));
    return result;
  }
  if (result.walBytesAfter <= qMax<qint64>(0, maximumWalBytes))
  {
    return result;
  }

  if (shouldStop && shouldStop())
    return result;
  result.escalatedToTruncate = true;
  QSqlQuery truncate(db);
  if (!truncate.exec(QStringLiteral("PRAGMA wal_checkpoint(TRUNCATE)")) || !truncate.next())
  {
    result.errorMessage = truncate.lastError().isValid()
                            ? truncate.lastError().text()
                            : QStringLiteral("SQLite truncate WAL checkpoint failed.");
    return result;
  }
  result.busy = truncate.value(0).toInt() != 0;
  result.logFrames = truncate.value(1).toInt();
  result.checkpointedFrames = truncate.value(2).toInt();
  truncate.finish();
  const dedup::WalFileSizeResult walAfterTruncate =
    dedup::DurableScanState::inspectWalFileSize(databasePath);
  if (!walAfterTruncate.known)
  {
    result.walBytesAfter = -1;
    result.errorMessage = walAfterTruncate.errorMessage;
    return result;
  }
  result.walBytesAfter = walAfterTruncate.bytes;
  if (result.busy)
  {
    result.blocker = QStringLiteral("A database reader became active during WAL truncation.");
  }
  return result;
}

bool execResetSql(QSqlDatabase& database, const QString& sql, QString* errorMessage)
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

bool copyResetTable(
  QSqlDatabase& destination, const QString& table, const QString& columns, QString* errorMessage)
{
  QSqlQuery copy(destination);
  const QString sql =
    QStringLiteral("INSERT INTO main.%1(%2) SELECT %2 FROM preserved.%1").arg(table, columns);
  if (copy.exec(sql))
  {
    return true;
  }
  if (errorMessage != nullptr)
  {
    *errorMessage =
      QStringLiteral("Failed to preserve table '%1': %2").arg(table, copy.lastError().text());
  }
  return false;
}

bool validateResetDatabaseFile(
  const QString& databasePath,
  const bool requireCurrentSchema,
  QString* errorMessage,
  int* schemaVersion = nullptr)
{
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  if (!QFileInfo::exists(databasePath))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("Database file does not exist.");
    }
    return false;
  }
  const QString connectionName =
    QStringLiteral("db_reset_validate_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  bool valid = false;
  {
    QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
    database.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
    database.setDatabaseName(databasePath);
    if (database.open())
    {
      QString foreignKeyError;
      if (!dedup::enableAndVerifyForeignKeys(database, &foreignKeyError))
      {
        if (errorMessage != nullptr)
        {
          *errorMessage = foreignKeyError;
        }
      }
      else
      {
        QSqlQuery version(database);
        if (version.exec(QStringLiteral("PRAGMA user_version")) && version.next())
        {
          const int observedVersion = version.value(0).toInt();
          if (schemaVersion != nullptr)
          {
            *schemaVersion = observedVersion;
          }
          QSqlQuery quickCheck(database);
          QSqlQuery foreignKeyCheck(database);
          valid = (!requireCurrentSchema || observedVersion == dedup::kCurrentDatabaseSchemaVersion)
                  && observedVersion > 0 && quickCheck.exec(QStringLiteral("PRAGMA quick_check"))
                  && quickCheck.next() && quickCheck.value(0).toString() == QStringLiteral("ok")
                  && !quickCheck.next()
                  && foreignKeyCheck.exec(QStringLiteral("PRAGMA foreign_key_check"))
                  && !foreignKeyCheck.next();
          if (valid && requireCurrentSchema
              && observedVersion == dedup::kCurrentDatabaseSchemaVersion)
          {
            QString layoutError;
            valid = dedup::validateCurrentStorageLayout(database, &layoutError);
            if (!valid && errorMessage != nullptr && errorMessage->isEmpty())
            {
              *errorMessage = layoutError;
            }
            if (valid)
            {
              QSqlQuery autoVacuum(database);
              if (!autoVacuum.exec(QStringLiteral("PRAGMA auto_vacuum")) || !autoVacuum.next())
              {
                valid = false;
                if (errorMessage != nullptr)
                {
                  *errorMessage = autoVacuum.lastError().isValid()
                                    ? autoVacuum.lastError().text()
                                    : QStringLiteral(
                                        "The current scan cache auto-vacuum mode could not be read.");
                }
              }
              else if (autoVacuum.value(0).toInt() != 2)
              {
                valid = false;
                if (errorMessage != nullptr)
                {
                  *errorMessage = QStringLiteral(
                    "The current scan cache requires incremental auto-vacuum (mode 2), but the "
                    "replacement reported mode %1.")
                                    .arg(autoVacuum.value(0).toInt());
                }
              }
            }
          }
        }
      }
      database.close();
    }
    if (!valid && errorMessage != nullptr && errorMessage->isEmpty())
    {
      *errorMessage = database.lastError().isValid()
                        ? database.lastError().text()
                        : QStringLiteral("The database failed schema or integrity validation.");
    }
  }
  QSqlDatabase::removeDatabase(connectionName);
  return valid;
}

// Validate the path while it still points at the object we published. The no-delete-sharing lease
// blocks a replacement during the SQLite reopen, and the second identity/content snapshot catches
// an in-place change before any rollback file is removed.
bool validateResetDatabaseFileAtExpectedIdentity(
  const QString& databasePath,
  const bool requireCurrentSchema,
  const dedup::PhysicalFileIdentity* expectedIdentity,
  QString* errorMessage)
{
  if (expectedIdentity == nullptr)
  {
    return validateResetDatabaseFile(databasePath, requireCurrentSchema, errorMessage);
  }
#ifdef Q_OS_WIN
  const auto before = dedup::inspectPhysicalFile(
    std::filesystem::path(databasePath.toStdWString()),
    {},
    dedup::FileContentLeaseMode::NoDeleteSharing);
  if (
    !before || before->identity.linkCount != 1U
    || !dedup::samePhysicalFile(*expectedIdentity, before->identity))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
        "The published scan cache no longer matches its identity-bound destination.");
    }
    return false;
  }

  QString validationError;
  if (!validateResetDatabaseFile(databasePath, requireCurrentSchema, &validationError))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = validationError.isEmpty()
                        ? QStringLiteral("The published scan cache failed integrity validation.")
                        : validationError;
    }
    return false;
  }

  const auto after = dedup::inspectPhysicalFile(
    std::filesystem::path(databasePath.toStdWString()),
    {},
    dedup::FileContentLeaseMode::NoDeleteSharing);
  if (
    !after || !dedup::samePhysicalFile(*expectedIdentity, after->identity)
    || !dedup::sameContentSnapshot(before->identity, after->identity))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
        "The published scan cache changed while its identity-bound destination was validated.");
    }
    return false;
  }
  return true;
#else
  Q_UNUSED(expectedIdentity);
  return validateResetDatabaseFile(databasePath, requireCurrentSchema, errorMessage);
#endif
}

bool validateIncrementalAutoVacuumMode(const QString& databasePath, QString* errorMessage)
{
  const QString connectionName =
    QStringLiteral("db_reset_validate_vacuum_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  bool valid = false;
  {
    QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
    database.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
    database.setDatabaseName(databasePath);
    if (!database.open())
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = database.lastError().isValid()
                          ? database.lastError().text()
                          : QStringLiteral(
                              "The compacted replacement could not be reopened to verify its "
                              "auto-vacuum mode.");
      }
    }
    else
    {
      QString foreignKeyError;
      if (!dedup::enableAndVerifyForeignKeys(database, &foreignKeyError))
      {
        if (errorMessage != nullptr)
        {
          *errorMessage = foreignKeyError;
        }
      }
      else
      {
        QSqlQuery mode(database);
        if (!mode.exec(QStringLiteral("PRAGMA auto_vacuum")) || !mode.next())
        {
          if (errorMessage != nullptr)
          {
            *errorMessage = mode.lastError().isValid()
                              ? mode.lastError().text()
                              : QStringLiteral(
                                  "The compacted replacement auto-vacuum mode could not be read.");
          }
        }
        else
        {
          const int observedMode = mode.value(0).toInt();
          valid = observedMode == 2; // SQLITE_AUTO_VACUUM_INCREMENTAL
          if (!valid && errorMessage != nullptr)
          {
            *errorMessage = QStringLiteral(
                              "The compacted replacement did not establish incremental auto-"
                              "vacuum (mode %1).")
                              .arg(observedMode);
          }
        }
      }
      database.close();
    }
  }
  QSqlDatabase::removeDatabase(connectionName);
  return valid;
}

bool removeResetSidecars(const QString& path)
{
  bool success = true;
  for (const QString& suffix :
       {QStringLiteral("-wal"), QStringLiteral("-shm"), QStringLiteral("-journal")})
  {
    const QString sidecar = path + suffix;
    if (QFileInfo::exists(sidecar))
    {
      success = QFile::remove(sidecar) && success;
    }
  }
  return success;
}

// Reads the whole file, so call it only after a reset has failed.
bool databaseFileIsDamaged(const QString& path)
{
  const QString connectionName =
    QStringLiteral("db_reset_damage_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  bool damaged = false;
  {
    QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
    database.setDatabaseName(path);
    if (database.open())
    {
      QSqlQuery check(database);
      if (check.exec(QStringLiteral("PRAGMA quick_check(1)")) && check.next())
      {
        damaged = check.value(0).toString() != QStringLiteral("ok");
      }
      else
      {
        // The low byte of an extended SQLite code is the primary code.
        const int code = check.lastError().nativeErrorCode().toInt() & 0xff;
        damaged = code == 11 || code == 26;  // SQLITE_CORRUPT, SQLITE_NOTADB
      }
    }
  }
  QSqlDatabase::removeDatabase(connectionName);
  return damaged;
}

bool replaceDamagedDatabase(const QString& path, QString* keptPath, QString* errorMessage)
{
  const QString kept =
    path + QStringLiteral(".damaged-")
    + QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"));
  // QFile::rename copies the whole file when another program holds it.
  const auto rename = [](const QString& from, const QString& to) {
    std::error_code error;
    std::filesystem::rename(
      std::filesystem::path(from.toStdWString()), std::filesystem::path(to.toStdWString()), error);
    return !error;
  };
  QStringList moved;
  const auto undo = [&](const QString& message) {
    for (const QString& suffix : std::as_const(moved))
    {
      static_cast<void>(rename(kept + suffix, path + suffix));
    }
    if (errorMessage != nullptr)
    {
      *errorMessage = message;
    }
    return false;
  };
  for (const QString& suffix :
       {QString(), QStringLiteral("-wal"), QStringLiteral("-shm"), QStringLiteral("-journal")})
  {
    if (!QFileInfo::exists(path + suffix))
    {
      continue;
    }
    if (!rename(path + suffix, kept + suffix))
    {
      return undo(QStringLiteral(
                    "The damaged file could not be renamed. Close other programs that use it: %1")
                    .arg(path + suffix));
    }
    moved.push_back(suffix);
  }
  // Startup reports a missing file in a custom folder as an unreachable folder. SQLite takes an
  // empty file for a new database.
  QFile fresh(path);
  if (!fresh.open(QIODevice::WriteOnly | QIODevice::NewOnly))
  {
    return undo(
      QStringLiteral("A new cache file could not be created: %1").arg(fresh.errorString()));
  }
  *keptPath = kept;
  return true;
}

bool removeResetDatabaseAndSidecars(const QString& path, QString* errorMessage)
{
  if (!removeResetSidecars(path))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("SQLite sidecars could not be removed: %1").arg(path);
    }
    return false;
  }
  if (QFileInfo::exists(path) && !QFile::remove(path))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("The temporary database could not be removed: %1").arg(path);
    }
    return false;
  }
  return true;
}

#ifdef Q_OS_WIN
bool removeResetSidecarsIdentityBound(
  const QString& path, const dedup::InspectedFile& parentLease, QString* errorMessage)
{
  const std::filesystem::path leafName =
    std::filesystem::path(QFileInfo(path).fileName().toStdWString());
  if (leafName.empty())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("The reset sidecar path has no valid leaf name.");
    }
    return false;
  }
  for (const QString& suffix :
       {QStringLiteral("-wal"), QStringLiteral("-shm"), QStringLiteral("-journal")})
  {
    const QString sidecarPath = path + suffix;
    if (!QFileInfo::exists(sidecarPath))
    {
      continue;
    }
    const std::filesystem::path relativePath = leafName.native() + suffix.toStdWString();
    dedup::PhysicalFileIdentity expectedIdentity;
    {
    const auto observed = dedup::inspectPhysicalChildForRead(
        parentLease, relativePath, {}, dedup::FileContentLeaseMode::SharedRead);
      if (!observed || observed->identity.linkCount != 1U)
      {
        if (errorMessage != nullptr)
        {
          *errorMessage = QStringLiteral(
                            "The reset sidecar could not be identity-bound or is multiply "
                            "linked: %1")
                            .arg(sidecarPath);
        }
        return false;
      }
      expectedIdentity = observed->identity;
    }
    auto mutation = dedup::inspectPhysicalChildForMutation(
      parentLease, relativePath, expectedIdentity);
    if (!mutation)
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = QStringLiteral(
                          "The reset sidecar changed before identity-authorized removal: %1")
                          .arg(sidecarPath);
      }
      return false;
    }
    if (!dedup::removePhysicalFileByHandle(std::move(*mutation)))
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = QStringLiteral(
                          "The reset sidecar could not be removed by its retained identity: %1")
                          .arg(sidecarPath);
      }
      return false;
    }
  }
  return true;
}

// Delete a reset file only if the path still has the identity this operation created. After the
// source connection closes, another process can put its own file at this well-known path, so VACUUM
// INTO success is not enough proof. The parent lease is held while the child is opened, so a
// replacement is detected and left alone.
bool removeResetArtifactIdentityBound(
  const QString& path,
  const dedup::PhysicalFileIdentity& expectedIdentity,
  QString* errorMessage)
{
  if (!QFileInfo::exists(path))
  {
    return true;
  }
  const QString parentPath = QFileInfo(path).absolutePath();
  const std::filesystem::path leafName =
    std::filesystem::path(QFileInfo(path).fileName().toStdWString());
  if (parentPath.isEmpty() || leafName.empty())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("The reset artifact path has no valid parent or leaf name.");
    }
    return false;
  }
  auto parentLease = dedup::inspectPhysicalDirectoryForNamespaceLease(
    std::filesystem::path(parentPath.toStdWString()), 64U);
  if (!parentLease)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
                        "The reset artifact parent namespace could not be protected before "
                        "identity-authorized removal: %1")
                        .arg(path);
    }
    return false;
  }

  // Bind the main file before touching sidecars. If it was swapped after VACUUM INTO, nothing
  // beside that path is safe to delete.
  auto mutation = dedup::inspectPhysicalChildForMutation(*parentLease, leafName, expectedIdentity);
  if (!mutation)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
                        "The reset artifact changed before identity-authorized removal: %1")
                        .arg(path);
    }
    return false;
  }
  // Sidecars are separate files. Remove only the ones seen under this held parent. A late or
  // swapped sidecar stays for recovery.
  if (!removeResetSidecarsIdentityBound(path, *parentLease, errorMessage))
  {
    return false;
  }
  if (!dedup::removePhysicalFileByHandle(std::move(*mutation)))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
                        "The reset artifact could not be removed by its retained identity: %1")
                        .arg(path);
    }
    return false;
  }
  return true;
}
#endif

#ifdef Q_OS_WIN
[[nodiscard]] QString resetWindowsApiPath(const QString& path)
{
  QString nativePath = QDir::toNativeSeparators(QFileInfo(path).absoluteFilePath());
  if (
    nativePath.startsWith(QStringLiteral("\\\\?\\"), Qt::CaseInsensitive)
    || nativePath.size() < 248)
  {
    return nativePath;
  }
  if (nativePath.startsWith(QStringLiteral("\\\\")))
  {
    return QStringLiteral("\\\\?\\UNC\\") + nativePath.sliced(2);
  }
  return QStringLiteral("\\\\?\\") + nativePath;
}

bool flushResetDatabaseFile(const QString& path, QString* errorMessage)
{
  const QString nativePath = resetWindowsApiPath(path);
  const HANDLE file = CreateFileW(
    reinterpret_cast<LPCWSTR>(nativePath.utf16()),
    GENERIC_WRITE,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    nullptr,
    OPEN_EXISTING,
    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
    nullptr);
  if (file == INVALID_HANDLE_VALUE)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage =
        QStringLiteral("Failed to open the validated reset database for durable publication (%1).")
          .arg(GetLastError());
    }
    return false;
  }
  const BOOL flushed = FlushFileBuffers(file);
  const DWORD flushError = flushed != FALSE ? ERROR_SUCCESS : GetLastError();
  const BOOL closed = CloseHandle(file);
  const DWORD closeError = closed != FALSE ? ERROR_SUCCESS : GetLastError();
  if (flushed != FALSE && closed != FALSE)
  {
    return true;
  }
  if (errorMessage != nullptr)
  {
    *errorMessage =
      QStringLiteral("Failed to flush the validated reset database before publication (%1).")
        .arg(flushed == FALSE ? flushError : closeError);
  }
  return false;
}
#endif

bool publishResetDatabaseAtomically(
  const QString& databasePath,
  const QString& replacementPath,
  const QString& backupPath,
  QString* errorMessage,
  const dedup::PhysicalFileIdentity* expectedDatabaseIdentity = nullptr,
  const dedup::PhysicalFileIdentity* expectedReplacementIdentity = nullptr,
  dedup::PhysicalFileIdentity* publishedDatabaseIdentity = nullptr,
  dedup::PhysicalFileIdentity* publishedBackupIdentity = nullptr)
{
#ifndef Q_OS_WIN
  Q_UNUSED(publishedDatabaseIdentity);
  Q_UNUSED(publishedBackupIdentity);
#endif
#ifdef Q_OS_WIN
  // Hold the parent while both files are opened, validated and moved. QSQLITE cannot adopt a native
  // handle, so each validation by path runs while that file's identity lease is alive.
  auto namespaceLease = dedup::inspectPhysicalDirectoryForNamespaceLease(
    std::filesystem::path(QFileInfo(databasePath).absolutePath().toStdWString()), 64U);
  if (!namespaceLease)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
                        "The scan-cache reset parent namespace could not be protected before "
                        "publication.");
    }
    return false;
  }
  if (!flushResetDatabaseFile(replacementPath, errorMessage))
  {
    return false;
  }
  const auto retainPublicationFile = [&](const QString& path, const bool validateReplacement)
    -> std::optional<dedup::InspectedFile> {
    dedup::PhysicalFileIdentity observedIdentity;
    {
      const auto before = dedup::inspectPhysicalFile(
        std::filesystem::path(path.toStdWString()),
        {},
        dedup::FileContentLeaseMode::NoDeleteSharing);
      if (!before)
      {
        if (errorMessage != nullptr)
        {
          *errorMessage = QStringLiteral(
                            "The reset artifact could not be inspected before validation: %1")
                            .arg(path);
        }
        return std::nullopt;
      }
      const dedup::PhysicalFileIdentity* expectedIdentity =
        path == databasePath ? expectedDatabaseIdentity : expectedReplacementIdentity;
      if (before->identity.linkCount != 1U
          || (expectedIdentity != nullptr
              && !dedup::samePhysicalFile(*expectedIdentity, before->identity)))
      {
        if (errorMessage != nullptr)
        {
          *errorMessage = QStringLiteral(
                            "The reset artifact no longer matches the identity bound before "
                            "publication: %1")
                            .arg(path);
        }
        return std::nullopt;
      }
      // Only the replacement has to be usable. The old cache already gave up its preserved records
      // and is about to be discarded.
      if (validateReplacement && !validateResetDatabaseFile(path, true, errorMessage))
      {
        return std::nullopt;
      }
      const auto after = dedup::inspectPhysicalFile(
        std::filesystem::path(path.toStdWString()),
        {},
        dedup::FileContentLeaseMode::NoDeleteSharing);
      if (!after || !dedup::sameContentSnapshot(before->identity, after->identity))
      {
        if (errorMessage != nullptr)
        {
          *errorMessage = QStringLiteral(
                            "The reset artifact changed while SQLite validation was running; "
                            "publication was refused: %1")
                            .arg(path);
        }
        return std::nullopt;
      }
      observedIdentity = after->identity;
    }
    auto mutation = dedup::openPhysicalFileForMutation(
      std::filesystem::path(path.toStdWString()), observedIdentity);
    if (!mutation)
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = QStringLiteral(
                          "The reset artifact could not be retained against writer mutation "
                          "after validation: %1")
                          .arg(path);
      }
      return std::nullopt;
    }
    std::optional<dedup::InspectedFile> retained;
    retained.emplace(std::move(*mutation));
    return retained;
  };

  auto retainedReplacement = retainPublicationFile(replacementPath, true);
  if (!retainedReplacement)
  {
    return false;
  }
  auto retainedDatabase = retainPublicationFile(databasePath, false);
  if (!retainedDatabase)
  {
    return false;
  }
  // Even a read-only SQLite check can leave empty WAL/SHM files. They belong to this path and must
  // not end up beside the new main file after the move.
  if (
    !removeResetSidecarsIdentityBound(databasePath, *namespaceLease, errorMessage)
    || !removeResetSidecarsIdentityBound(replacementPath, *namespaceLease, errorMessage))
  {
    if (errorMessage != nullptr)
    {
      if (errorMessage->isEmpty())
      {
        *errorMessage = QStringLiteral(
          "SQLite sidecars could not be identity-bound before reset publication.");
      }
    }
    // Stop if any sidecar could not be removed. SQLite could attach a stale or swapped
    // WAL/SHM/journal at the next open and invalidate the new cache.
    return false;
  }

  // The mutation leases hold both files across the two renames below: main to recovery backup, then
  // replacement to main. The pair is not atomic. If the second rename fails we try to restore the
  // backup. After a crash in between there is no main, and interrupted-reset recovery installs the
  // replacement if it validates, otherwise the backup if that does.
  // The namespace lease is released first because its sharing mode would block the renames.
  namespaceLease->handle.reset();
  namespaceLease->ancestorHandles.clear();
  namespaceLease->ancestorIdentities.clear();

  auto backupLease = dedup::renamePhysicalFileByHandle(
    std::move(*retainedDatabase),
    std::filesystem::path(backupPath.toStdWString()),
    dedup::HandleRenamePolicy::SameVolumeRecovery);
  if (!backupLease)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
                        "Failed to move the validated scan-cache database to its recovery "
                        "backup without reopening its path (identity operation %1, native %2).")
                        .arg(static_cast<int>(backupLease.error().operation))
                        .arg(backupLease.error().nativeError);
    }
    return false;
  }
  auto publishedLease = dedup::renamePhysicalFileByHandle(
    std::move(*retainedReplacement),
    std::filesystem::path(databasePath.toStdWString()),
    dedup::HandleRenamePolicy::SameVolumeRecovery);
  if (!publishedLease)
  {
    const bool publicationAmbiguous =
      publishedLease.error().code == dedup::FileIdentityErrorCode::PathChangedAfterMutation;
    bool backupRestored = false;
    if (!QFileInfo::exists(databasePath))
    {
      const auto restored = dedup::renamePhysicalFileByHandle(
        std::move(*backupLease),
        std::filesystem::path(databasePath.toStdWString()),
        dedup::HandleRenamePolicy::SameVolumeRecovery);
      backupRestored = restored.has_value();
    }
    if (errorMessage != nullptr)
    {
      *errorMessage =
        publicationAmbiguous
          ? QStringLiteral(
              "The scan-cache reset replacement publication became ambiguous after the namespace "
              "mutation; the original database was %1.")
              .arg(backupRestored ? QStringLiteral("restored") : QStringLiteral("retained"))
          : QStringLiteral(
              "The scan-cache reset replacement could not be published by its retained file handle; "
              "the original database was %1.")
              .arg(backupRestored ? QStringLiteral("restored") : QStringLiteral("retained"));
    }
    return false;
  }
  const auto publishedCurrent = dedup::refreshPhysicalFileHandle(*publishedLease);
  const auto backupCurrent = dedup::refreshPhysicalFileHandle(*backupLease);
  if (!publishedCurrent || !backupCurrent)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
                        "A scan-cache reset publication identity could not be revalidated; recovery "
                        "state was retained.");
    }
    return false;
  }
  if (publishedBackupIdentity != nullptr)
  {
    *publishedBackupIdentity = *backupCurrent;
  }
  if (publishedDatabaseIdentity != nullptr)
  {
    *publishedDatabaseIdentity = *publishedCurrent;
  }
  // The rollback copy stays here. The caller removes it by its refreshed identity after reopening
  // and validating the new main.
  return true;
#else
  // Windows uses the two identity-bound renames above. This is the same order with plain renames,
  // for cross-platform tests.
  if (!QFile::rename(databasePath, backupPath))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("Failed to create the scan-cache reset recovery backup.");
    }
    return false;
  }
  if (QFile::rename(replacementPath, databasePath))
  {
    return true;
  }
  static_cast<void>(QFile::rename(backupPath, databasePath));
  if (errorMessage != nullptr)
  {
    *errorMessage = QStringLiteral("Failed to publish the scan-cache reset replacement database.");
  }
  return false;
#endif
}

// Publishing has two phases. The old main stays at the recovery path while this function opens the
// new main and runs the same schema and integrity checks as startup recovery. Only then is the
// rollback copy bound by identity and removed.
bool validateAndFinalizePublishedReset(
  const QString& databasePath,
  QString* errorMessage,
  const dedup::PhysicalFileIdentity* expectedPublishedIdentity = nullptr,
  const dedup::PhysicalFileIdentity* expectedBackupIdentity = nullptr)
{
  QString validationError;
  if (!validateResetDatabaseFileAtExpectedIdentity(
        databasePath, true, expectedPublishedIdentity, &validationError))
  {
    QString restoreError;
    if (!DatabaseManager::restoreResetDatabaseBackupAtPath(
          databasePath,
          &restoreError,
          expectedPublishedIdentity,
          expectedBackupIdentity))
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = validationError.isEmpty()
                          ? QStringLiteral(
                              "The published database could not be reopened and its rollback "
                              "copy could not be restored: %1")
                              .arg(restoreError)
                          : QStringLiteral(
                              "%1 The rollback copy could not be restored: %2")
                              .arg(validationError, restoreError);
      }
    }
    else if (errorMessage != nullptr)
    {
      *errorMessage = validationError.isEmpty()
                        ? QStringLiteral(
                            "The published database failed post-publication validation; the "
                            "original database was restored.")
                        : QStringLiteral(
                            "%1 The original database was restored.").arg(validationError);
    }
    return false;
  }

  QString finalizeError;
  if (!DatabaseManager::finalizeResetDatabaseBackupAtPath(
        databasePath,
        &finalizeError,
        expectedPublishedIdentity,
        expectedBackupIdentity))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = finalizeError.isEmpty()
                        ? QStringLiteral(
                            "The published database was validated, but its rollback copy could "
                            "not be removed safely.")
                        : finalizeError;
    }
    return false;
  }
  return true;
}

bool installValidatedResetDatabase(
  const QString& databasePath,
  const QString& validatedPath,
  QString* errorMessage,
  const dedup::PhysicalFileIdentity* expectedCandidateIdentity = nullptr,
  const bool requireCurrentSchema = false)
{
#ifdef Q_OS_WIN
  auto namespaceLease = dedup::inspectPhysicalDirectoryForNamespaceLease(
    std::filesystem::path(QFileInfo(databasePath).absolutePath().toStdWString()), 64U);
  if (!namespaceLease)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
                        "The reset recovery parent namespace could not be protected before "
                        "installing a validated artifact.");
    }
    return false;
  }

  dedup::PhysicalFileIdentity candidateIdentity;
  {
    const auto candidateBefore = dedup::inspectPhysicalFile(
      std::filesystem::path(validatedPath.toStdWString()),
      {},
      dedup::FileContentLeaseMode::NoDeleteSharing);
    if (
      !candidateBefore || candidateBefore->identity.linkCount != 1U
      || (expectedCandidateIdentity != nullptr
          && !dedup::samePhysicalFile(*expectedCandidateIdentity, candidateBefore->identity))
      || !validateResetDatabaseFile(validatedPath, requireCurrentSchema, errorMessage))
    {
      if (errorMessage != nullptr && errorMessage->isEmpty())
      {
        *errorMessage = QStringLiteral(
                          "The validated reset candidate could not be inspected or opened.");
      }
      return false;
    }
    const auto candidateAfter = dedup::inspectPhysicalFile(
      std::filesystem::path(validatedPath.toStdWString()),
      {},
      dedup::FileContentLeaseMode::NoDeleteSharing);
    if (
      !candidateAfter || !dedup::sameContentSnapshot(
                           candidateBefore->identity, candidateAfter->identity)
      || (expectedCandidateIdentity != nullptr
          && !dedup::samePhysicalFile(*expectedCandidateIdentity, candidateAfter->identity)))
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = QStringLiteral(
                          "The validated reset candidate changed during recovery validation.");
      }
      return false;
    }
    candidateIdentity = candidateAfter->identity;
  }
  auto candidateLease = dedup::openPhysicalFileForMutation(
    std::filesystem::path(validatedPath.toStdWString()), candidateIdentity);
  if (!candidateLease)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
                        "The validated reset candidate could not be retained for handle-relative "
                        "recovery publication.");
    }
    return false;
  }

  if (QFileInfo::exists(databasePath))
  {
    dedup::PhysicalFileIdentity destinationIdentity;
    {
      const auto destinationBefore = dedup::inspectPhysicalFile(
        std::filesystem::path(databasePath.toStdWString()),
        {},
        dedup::FileContentLeaseMode::NoDeleteSharing);
      if (!destinationBefore || destinationBefore->identity.linkCount != 1U)
      {
        if (errorMessage != nullptr)
        {
          *errorMessage = QStringLiteral(
                            "The interrupted reset destination could not be identity-bound.");
        }
        return false;
      }
      QString destinationValidationError;
      if (validateResetDatabaseFile(databasePath, false, &destinationValidationError))
      {
        if (errorMessage != nullptr)
        {
          *errorMessage = QStringLiteral(
                            "Refusing to replace a valid reset destination during recovery.");
        }
        return false;
      }
      destinationIdentity = destinationBefore->identity;
    }
    auto destinationLease = dedup::openPhysicalFileForMutation(
      std::filesystem::path(databasePath.toStdWString()), destinationIdentity);
    if (!destinationLease || !dedup::removePhysicalFileByHandle(std::move(*destinationLease)))
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = QStringLiteral(
                          "The invalid interrupted reset destination could not be removed by "
                          "its retained identity.");
      }
      return false;
    }
  }

  if (
    !removeResetSidecarsIdentityBound(databasePath, *namespaceLease, errorMessage)
    || !removeResetSidecarsIdentityBound(validatedPath, *namespaceLease, errorMessage))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
                        "Interrupted reset SQLite sidecars could not be removed before "
                        "handle-relative recovery publication.");
    }
    return false;
  }

  namespaceLease->handle.reset();
  namespaceLease->ancestorHandles.clear();
  namespaceLease->ancestorIdentities.clear();

  auto installed = dedup::renamePhysicalFileByHandle(
    std::move(*candidateLease),
    std::filesystem::path(databasePath.toStdWString()),
    dedup::HandleRenamePolicy::SameVolumeRecovery);
  if (!installed || !dedup::refreshPhysicalFileHandle(*installed))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
                        "The validated reset candidate could not be installed by its retained "
                        "file handle.");
    }
    return false;
  }
  const dedup::PhysicalFileIdentity installedIdentity = installed->identity;
  installed->handle.reset();
  installed->ancestorHandles.clear();
  installed->ancestorIdentities.clear();
  QString installedValidationError;
  if (!validateResetDatabaseFileAtExpectedIdentity(
        databasePath, requireCurrentSchema, &installedIdentity, &installedValidationError))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = installedValidationError.isEmpty()
                        ? QStringLiteral(
                            "The installed reset database failed its final schema validation; "
                            "the rollback artifact was retained.")
                        : installedValidationError;
    }
    return false;
  }
  return true;
#else
  if (!validateResetDatabaseFile(validatedPath, requireCurrentSchema, errorMessage))
  {
    return false;
  }
  if (QFileInfo::exists(databasePath) && !QFile::remove(databasePath))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("Failed to remove an invalid interrupted reset database.");
    }
    return false;
  }
  if (QFile::rename(validatedPath, databasePath))
  {
    return validateResetDatabaseFile(databasePath, requireCurrentSchema, errorMessage);
  }
  if (errorMessage != nullptr)
  {
    *errorMessage = QStringLiteral("Failed to install a validated reset database.");
  }
  return false;
#endif
}

#ifdef Q_OS_WIN
struct ScanCacheResetArtifact final
{
  bool exists = false;
  bool valid = false;
  int schemaVersion = 0;
  dedup::PhysicalFileIdentity identity;
};

std::optional<ScanCacheResetArtifact> inspectScanCacheResetArtifact(
  const QString& path, const bool requireCurrentSchema, QString* errorMessage,
  const bool validateContents = true)
{
  ScanCacheResetArtifact artifact;
  artifact.exists = QFileInfo::exists(path);
  if (!artifact.exists)
  {
    return artifact;
  }
  const auto before = dedup::inspectPhysicalFile(
    std::filesystem::path(path.toStdWString()),
    {},
    dedup::FileContentLeaseMode::NoDeleteSharing);
  if (!before)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
                        "Interrupted reset recovery could not inspect artifact '%1'.")
                        .arg(path);
    }
    return std::nullopt;
  }
  QString validationError;
  if (validateContents)
  {
    artifact.valid = validateResetDatabaseFile(
      path, requireCurrentSchema, &validationError, &artifact.schemaVersion);
  }
  const auto after = dedup::inspectPhysicalFile(
    std::filesystem::path(path.toStdWString()),
    {},
    dedup::FileContentLeaseMode::NoDeleteSharing);
  if (!after || !dedup::sameContentSnapshot(before->identity, after->identity))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
                        "Interrupted reset artifact changed during identity validation: %1")
                        .arg(path);
    }
    return std::nullopt;
  }
  artifact.identity = after->identity;
  return artifact;
}

std::optional<dedup::InspectedFile> retainScanCacheResetArtifact(
  const QString& path,
  const ScanCacheResetArtifact& artifact,
  QString* errorMessage)
{
  if (!artifact.exists)
  {
    return std::nullopt;
  }
  auto retained = dedup::openPhysicalFileForMutation(
    std::filesystem::path(path.toStdWString()), artifact.identity);
  if (!retained)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
                        "Interrupted reset artifact could not be retained by identity: %1")
                        .arg(path);
    }
    return std::nullopt;
  }
  std::optional<dedup::InspectedFile> lease;
  lease.emplace(std::move(*retained));
  return lease;
}

void releaseScanCacheResetNamespaceLease(dedup::InspectedFile& lease) noexcept
{
  lease.handle.reset();
  lease.ancestorHandles.clear();
  lease.ancestorIdentities.clear();
}

bool recoverInterruptedScanCacheResetWindows(
  const QString& databasePath,
  const QString& replacementPath,
  const QString& backupPath,
  QString* errorMessage,
  dedup::PhysicalFileIdentity* completedMainIdentity,
  dedup::PhysicalFileIdentity* completedBackupIdentity,
  bool* completedPublication)
{
  if (completedPublication != nullptr)
  {
    *completedPublication = false;
  }
  // Hold the parent while each file is inspected and validated, then keep a handle with delete
  // access for every file to be removed. Release the parent handle before a rename, because its
  // sharing mode blocks it.
  auto namespaceLease = dedup::inspectPhysicalDirectoryForNamespaceLease(
    std::filesystem::path(QFileInfo(databasePath).absolutePath().toStdWString()), 64U);
  if (!namespaceLease)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
                        "Interrupted reset recovery could not protect the database parent "
                        "namespace.");
    }
    return false;
  }

  const auto main = inspectScanCacheResetArtifact(databasePath, false, errorMessage);
  if (!main)
  {
    return false;
  }
  // With a usable main the siblings only need cleanup. Reading their discarded tables here could
  // block every startup.
  const auto replacement =
    inspectScanCacheResetArtifact(replacementPath, true, errorMessage, !main->valid);
  if (!replacement)
  {
    return false;
  }
  const auto backup =
    inspectScanCacheResetArtifact(
      backupPath, false, errorMessage, !main->valid && !replacement->valid);
  if (!backup)
  {
    return false;
  }

  if (main->valid)
  {
    std::optional<dedup::InspectedFile> replacementLease;
    std::optional<dedup::InspectedFile> backupLease;
    const bool retainCompletedBackup =
      main->schemaVersion == dedup::kCurrentDatabaseSchemaVersion && backup->exists;
    // A replacement next to a current main and a rollback copy is ambiguous: the publish may have
    // collided with an unrelated file at the destination. Do not remove either file or let the
    // startup finalizer accept this path as the new database.
    if (retainCompletedBackup && replacement->exists)
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = QStringLiteral(
          "Interrupted reset recovery found a replacement collision beside the current main; "
          "rollback artifacts were retained for identity-bound recovery.");
      }
      return false;
    }
    if (replacement->exists)
    {
      replacementLease =
        retainScanCacheResetArtifact(replacementPath, *replacement, errorMessage);
      if (!replacementLease)
      {
        return false;
      }
    }
    if (backup->exists && !retainCompletedBackup)
    {
      backupLease = retainScanCacheResetArtifact(backupPath, *backup, errorMessage);
      if (!backupLease)
      {
        return false;
      }
    }
    releaseScanCacheResetNamespaceLease(*namespaceLease);
    if (replacementLease && !dedup::removePhysicalFileByHandle(std::move(*replacementLease)))
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = QStringLiteral(
                          "Failed to remove the identity-bound interrupted reset replacement.");
      }
      return false;
    }
    if (backupLease && !dedup::removePhysicalFileByHandle(std::move(*backupLease)))
    {
      if (QFileInfo::exists(backupPath))
      {
        const auto expected = backup->identity;
        auto rebound = dedup::openPhysicalFileForMutation(
          std::filesystem::path(backupPath.toStdWString()), expected);
        if (!rebound || !dedup::removePhysicalFileByHandle(std::move(*rebound)))
        {
          if (errorMessage != nullptr)
          {
            *errorMessage = QStringLiteral(
                              "Failed to remove the identity-bound completed reset backup.");
          }
          return false;
        }
      }
    }
    // A current main with a backup means the publish finished but the reopen did not. Leave the
    // rollback copy for initialize(), which validates the main and finishes.
    if (retainCompletedBackup)
    {
      if (completedMainIdentity != nullptr)
      {
        *completedMainIdentity = main->identity;
      }
      if (completedBackupIdentity != nullptr)
      {
        *completedBackupIdentity = backup->identity;
      }
      if (completedPublication != nullptr)
      {
        *completedPublication = true;
      }
    }
    return true;
  }

  if (!replacement->valid && !backup->valid)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
        "Interrupted database reset recovery found no valid replacement or backup.");
    }
    return false;
  }

  const bool installReplacement = replacement->valid;
  const QString installPath = installReplacement ? replacementPath : backupPath;
  std::optional<dedup::InspectedFile> cleanupLease;
  QString cleanupPath;
  if (installReplacement && backup->exists)
  {
    cleanupPath = backupPath;
    cleanupLease = retainScanCacheResetArtifact(backupPath, *backup, errorMessage);
  }
  else if (!installReplacement && replacement->exists)
  {
    cleanupPath = replacementPath;
    cleanupLease = retainScanCacheResetArtifact(replacementPath, *replacement, errorMessage);
  }
  if (!cleanupPath.isEmpty() && !cleanupLease)
  {
    return false;
  }
  releaseScanCacheResetNamespaceLease(*namespaceLease);
  if (!installValidatedResetDatabase(
        databasePath, installPath, errorMessage, nullptr, installReplacement))
  {
    return false;
  }
  if (cleanupLease && !dedup::removePhysicalFileByHandle(std::move(*cleanupLease)))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
                        "The reset database was recovered, but its obsolete artifact could "
                        "not be removed by identity.");
    }
    return false;
  }
  if (!cleanupPath.isEmpty() && QFileInfo::exists(cleanupPath))
  {
    const ScanCacheResetArtifact& cleanupArtifact =
      installReplacement ? *backup : *replacement;
    auto rebound = retainScanCacheResetArtifact(cleanupPath, cleanupArtifact, errorMessage);
    if (!rebound || !dedup::removePhysicalFileByHandle(std::move(*rebound)))
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = QStringLiteral(
                          "The recovered database is valid, but an obsolete reset artifact "
                          "remains visible.");
      }
      return false;
    }
  }
  return true;
}
#endif

bool recoverInterruptedScanCacheReset(
  const QString& databasePath,
  QString* errorMessage,
  dedup::PhysicalFileIdentity* completedMainIdentity = nullptr,
  dedup::PhysicalFileIdentity* completedBackupIdentity = nullptr,
  bool* completedPublication = nullptr)
{
  if (completedPublication != nullptr)
  {
    *completedPublication = false;
  }
  const QString replacementPath = databasePath + kScanCacheResetNewSuffix;
  const QString backupPath = databasePath + kScanCacheResetBackupSuffix;
  const bool replacementExists = QFileInfo::exists(replacementPath);
  const bool backupExists = QFileInfo::exists(backupPath);
  if (!replacementExists && !backupExists)
  {
    return true;
  }

#ifdef Q_OS_WIN
  return recoverInterruptedScanCacheResetWindows(
    databasePath,
    replacementPath,
    backupPath,
    errorMessage,
    completedMainIdentity,
    completedBackupIdentity,
    completedPublication);
#else

  Q_UNUSED(completedMainIdentity);
  Q_UNUSED(completedBackupIdentity);

  const bool mainExists = QFileInfo::exists(databasePath);
  QString ignoredError;
  int mainVersion = 0;
  const bool mainValid =
    mainExists && validateResetDatabaseFile(databasePath, false, &ignoredError, &mainVersion);
  const bool replacementValid =
    !mainValid && replacementExists
    && validateResetDatabaseFile(replacementPath, true, &ignoredError);
  const bool backupValid =
    !mainValid && !replacementValid && backupExists
    && validateResetDatabaseFile(backupPath, false, &ignoredError);

  if (mainValid)
  {
    if (!QFile::remove(replacementPath) && replacementExists)
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = QStringLiteral("Failed to remove an interrupted reset replacement.");
      }
      return false;
    }
    // A current main means the publish finished. Keep a valid rollback copy until the caller or the
    // next full initialize has reopened the new database. With an older main the backup is
    // redundant and can go now.
    const bool keepCompletedBackup =
      mainVersion == dedup::kCurrentDatabaseSchemaVersion && backupExists;
    if (backupExists && !keepCompletedBackup && !QFile::remove(backupPath))
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = QStringLiteral("Failed to remove an obsolete reset backup.");
      }
      return false;
    }
    return true;
  }

  // Never discard the only surviving database because an integrity check failed. Replace an invalid
  // main only when a sibling or backup has passed validation.
  if (!replacementValid && !backupValid)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage =
        QStringLiteral("Interrupted database reset recovery found no valid replacement or backup.");
    }
    return false;
  }
  if (replacementValid)
  {
    if (!installValidatedResetDatabase(
          databasePath, replacementPath, errorMessage, nullptr, true))
    {
      return false;
    }
    if (backupExists && !QFile::remove(backupPath))
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = QStringLiteral("Failed to remove the reset recovery backup.");
      }
      return false;
    }
    return true;
  }
  if (backupValid && installValidatedResetDatabase(databasePath, backupPath, errorMessage))
  {
    if (replacementExists)
    {
      static_cast<void>(QFile::remove(replacementPath));
    }
    return true;
  }
  if (errorMessage != nullptr)
  {
    *errorMessage = QStringLiteral("Interrupted database reset recovery found no valid database.");
  }
  return false;
#endif
}

QString mediaWhereClause(dedup::MediaMode mode)
{
  if (mode == dedup::MediaMode::Photos)
  {
    return QStringLiteral("media_type = 1");
  }
  if (mode == dedup::MediaMode::Videos)
  {
    return QStringLiteral("media_type = 2");
  }
  return QStringLiteral("media_type IN (1, 2)");
}

QString oldestTouchSqlExpr()
{
  return QStringLiteral(
    "(CASE WHEN files.created_ms > 0 "
    "AND (files.modified_ms <= 0 OR files.created_ms <= files.modified_ms) "
    "AND (files.accessed_ms <= 0 OR files.created_ms <= files.accessed_ms) THEN files.created_ms "
    "WHEN files.modified_ms > 0 "
    "AND (files.accessed_ms <= 0 OR files.modified_ms <= files.accessed_ms) THEN files.modified_ms "
    "WHEN files.accessed_ms > 0 THEN files.accessed_ms ELSE 0 END)");
}

QString newestTouchSqlExpr()
{
  return QStringLiteral("MAX(files.created_ms, files.modified_ms, files.accessed_ms)");
}

using DuplicateGroupsAggregateSource = DatabaseManager::DuplicateGroupsAggregateSource;

// A row can enter the Trash preflight once its scan run has finished. `is_partial` is about
// coverage and says nothing about the stored SHA-256 or identity. TrashService reopens and rehashes
// the row and a separate survivor right before the move.
QString destructivelyEligibleFinishedRunWhereClause()
{
  return dedup::db_internal::completedRunWhereClause();
}

// A file is unique by (dir_id, leaf_name) through file_directories.
QString pathTargetCteSql(const int pairCount)
{
  QStringList valueTuples;
  valueTuples.reserve(qMax(0, pairCount));
  for (int index = 0; index < pairCount; ++index)
  {
    valueTuples.push_back(QStringLiteral("(?,?)"));
  }
  return QStringLiteral("WITH targets(dir_key, leaf_name) AS (VALUES ")
         + valueTuples.join(QLatin1Char(',')) + QStringLiteral(") ");
}

QString targetSignatureCteSql(const int signatureCount)
{
  QStringList valueTuples;
  valueTuples.reserve(qMax(0, signatureCount));
  for (int index = 0; index < signatureCount; ++index)
  {
    valueTuples.push_back(QStringLiteral("(?,?,?,?,?)"));
  }
  return QStringLiteral(
           "WITH target_signatures("
           "target_hash, target_size_bytes, target_media_type, target_width, target_height) "
           "AS (VALUES ")
         + valueTuples.join(QLatin1Char(',')) + QStringLiteral(") ");
}

QString partialResultMarkersSql()
{
  return QStringLiteral(
    "SELECT EXISTS(SELECT 1 FROM scan_discovery_sessions WHERE coverage_state = 0) "
    "OR EXISTS(SELECT 1 FROM scan_runs WHERE finished_ms > 0 AND is_partial = 1)");
}

}  // namespace

namespace dedup::db_internal {

bool tableExists(
  QSqlDatabase& database, const QString& schema, const QString& table, QString* errorMessage)
{
  QSqlQuery query(database);
  if (!query.prepare(
        QStringLiteral("SELECT 1 FROM %1.sqlite_schema WHERE type = 'table' AND name = ? LIMIT 1")
          .arg(schema)))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = query.lastError().text();
    }
    return false;
  }
  query.bindValue(0, table);
  if (!query.exec())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = query.lastError().text();
    }
    return false;
  }
  return query.next();
}

// Digests are stored as 32-byte BLOBs, while group keys and callers use hex text. A text value or a
// malformed BLOB read from the database is not a valid digest. QSQLITE returns BLOBs as QByteArray.
std::optional<QByteArray> sha256DigestForDatabase(const QString& hashHex)
{
  return dedup::sha256DigestFromHex(QStringView(hashHex));
}

std::optional<QString> sha256HexFromDatabaseValue(const QVariant& value)
{
  if (!value.isValid() || value.isNull() || value.metaType().id() != QMetaType::QByteArray)
  {
    return std::nullopt;
  }
  const QByteArray digest = value.toByteArray();
  return dedup::sha256HexFromDigest(QByteArrayView(digest));
}

QString duplicateGroupOrderByClause(const int sortMode)
{
  switch (sortMode)
  {
    case 1:
      return QStringLiteral(
        "total_size DESC, copies DESC, hash ASC, size_bytes ASC, "
        "media_type ASC, width ASC, height ASC");
    case 2:
      return QStringLiteral(
        "total_size ASC, copies DESC, hash ASC, size_bytes ASC, "
        "media_type ASC, width ASC, height ASC");
    case 3:
      return QStringLiteral(
        "size_bytes DESC, copies DESC, hash ASC, media_type ASC, width ASC, height ASC");
    case 4:
      return QStringLiteral(
        "CASE WHEN oldest_touch <= 0 THEN 1 ELSE 0 END ASC, "
        "oldest_touch ASC, copies DESC, hash ASC, size_bytes ASC, "
        "media_type ASC, width ASC, height ASC");
    case 5:
      return QStringLiteral(
        "newest_touch DESC, copies DESC, hash ASC, size_bytes ASC, "
        "media_type ASC, width ASC, height ASC");
    case 6:
      return QStringLiteral(
        "(total_size - size_bytes) DESC, copies DESC, hash ASC, size_bytes ASC, "
        "media_type ASC, width ASC, height ASC");
    case 7:
      return QStringLiteral(
        "(total_size - size_bytes) ASC, copies DESC, hash ASC, size_bytes ASC, "
        "media_type ASC, width ASC, height ASC");
    default:
      return QStringLiteral(
        "copies DESC, total_size DESC, hash ASC, size_bytes ASC, "
        "media_type ASC, width ASC, height ASC");
  }
}

bool isValidMediaTypeValue(int value) noexcept
{
  return value == static_cast<int>(dedup::MediaType::Photo)
         || value == static_cast<int>(dedup::MediaType::Video);
}

QString validHashWhereClause()
{
  return QStringLiteral("typeof(hash) = 'blob' AND length(hash) = 32");
}

QString validPathIdentityWhereClause()
{
  return QStringLiteral(
    "files.dir_id > 0 AND files.leaf_name IS NOT NULL AND files.leaf_name <> '' "
    "AND dir.dir_path IS NOT NULL AND dir.dir_path <> '' "
    "AND dir.dir_key IS NOT NULL AND length(dir.dir_key) > 0");
}

QString filePathSqlExpr()
{
  return QStringLiteral("(dir.dir_path || files.leaf_name)");
}

QString intrinsicProtectedPathSqlClause(const QString& pathExpression)
{
  return dedup::intrinsicProtectedPathSqlClause(pathExpression);
}

QString cacheValidationFindingsWhereClause(const QSqlDatabase& db)
{
  QString error;
  QSqlDatabase database = db;
  if (!tableExists(database, QStringLiteral("main"),
                   QStringLiteral("cache_validation_findings"), &error)
      || !error.isEmpty())
  {
    return {};
  }
  return QStringLiteral(
    "NOT EXISTS (SELECT 1 FROM cache_validation_findings AS finding "
    "WHERE finding.path = (dir.dir_path || files.leaf_name) AND finding.resolved_ms IS NULL)");
}

QString cacheValidationSweepsWhereClause(const QSqlDatabase& db)
{
  QString error;
  QSqlDatabase database = db;
  if (!tableExists(database, QStringLiteral("main"),
                   QStringLiteral("cache_validation_sweeps"), &error)
      || !error.isEmpty())
  {
    return {};
  }
  return QStringLiteral(
    "NOT EXISTS (SELECT 1 FROM cache_validation_sweeps AS unavailable "
    "WHERE unavailable.availability = 2 "
    "AND substr(dir.dir_key,1,length(unavailable.scope_path_key)) "
    "= unavailable.scope_path_key "
    "AND (length(dir.dir_key)=length(unavailable.scope_path_key) "
    "OR substr(unavailable.scope_path_key,-2,2)=X'2F00' "
    "OR substr(dir.dir_key,length(unavailable.scope_path_key)+1,2)=X'2F00') "
    "AND NOT EXISTS (SELECT 1 FROM cache_validation_sweeps AS online "
    "WHERE online.availability = 1 "
    "AND length(online.scope_path_key) > length(unavailable.scope_path_key) "
    "AND substr(dir.dir_key,1,length(online.scope_path_key)) = online.scope_path_key "
    "AND (substr(online.scope_path_key,-2,2)=X'2F00' "
    "OR substr(dir.dir_key,length(online.scope_path_key)+1,2)=X'2F00')))");
}

QString cacheValidationActiveWhereClause(const QSqlDatabase& db)
{
  const QString findingsClause = cacheValidationFindingsWhereClause(db);
  if (findingsClause.isEmpty())
  {
    // Without the cache-validation tables only intrinsic protection applies.
    return intrinsicProtectedPathSqlClause(filePathSqlExpr());
  }
  QString clause = findingsClause + QStringLiteral(" AND ")
                   + intrinsicProtectedPathSqlClause(filePathSqlExpr());
  const QString sweepsClause = cacheValidationSweepsWhereClause(db);
  if (!sweepsClause.isEmpty())
  {
    clause += QStringLiteral(" AND ") + sweepsClause;
  }
  return clause;
}

QString completedRunWhereClause()
{
  return QStringLiteral("last_seen_run IN (SELECT id FROM scan_runs WHERE finished_ms > 0)");
}

QString duplicateGroupsSummaryEligibleDirsDdl()
{
  return QStringLiteral(
    "CREATE TEMP TABLE eligible_dirs("
    "dir_id INTEGER PRIMARY KEY,dir_path TEXT NOT NULL,needs_leaf_check INTEGER NOT NULL)");
}

QString duplicateGroupsSummaryEligibleDirsSql(
  const QSqlDatabase& db, const QStringList& scopes, const QStringList& excludedScopes)
{
  const dedup::ScopeLikeFilter scopeFilter = dedup::buildScopeLikeFilter(scopes, u"dir.dir_path");
  const dedup::ScopeLikeFilter excludedScopeFilter =
    dedup::buildScopeLikeFilter(excludedScopes, u"dir.dir_path");

  const QString raw = QStringLiteral("replace(dir.dir_path,char(92),'/')");
  const QString normalized = QStringLiteral("lower(%1)").arg(raw);
  const QString comparableDirPath = QStringLiteral(
    "CASE "
    "WHEN substr(%1,1,8) IN ('//?/unc/','//./unc/') THEN '//'||substr(%1,9) "
    "WHEN substr(%2,1,4) IN ('//?/','//./') AND substr(%2,6,1)=':' THEN substr(%1,5) "
    "ELSE %1 END")
                                      .arg(normalized, raw);

  QStringList appParentPrefixes;
  for (const QString& applicationPrefix : dedup::intrinsicApplicationDirectoryPrefixes())
  {
    const QString folded = applicationPrefix.toCaseFolded();
    const qsizetype lastSlash = folded.lastIndexOf(QLatin1Char('/'));
    if (lastSlash < 0 || folded.endsWith(QLatin1Char('/')))
    {
      continue;
    }
    QString parentPrefix = folded.left(lastSlash + 1);
    parentPrefix.replace(QLatin1Char('\''), QStringLiteral("''"));
    const QString quoted = QStringLiteral("'") + parentPrefix + QStringLiteral("'");
    if (!appParentPrefixes.contains(quoted))
    {
      appParentPrefixes.push_back(quoted);
    }
  }

  // needs_leaf_check=0 only when dir_path ends with '/', has a complete first component after the
  // drive or extended-drive root, and is not the direct parent of an intrinsic application prefix.
  // Everything else gets the leaf check.
  QString safeDirCondition = QStringLiteral(
    "substr(%1,-1,1)='/' AND ("
    "(substr(%1,2,2)=':/' AND length(%1)>3) OR "
    "(substr(%1,1,4) IN ('//?/','//./') AND substr(%1,6,2)=':/' AND length(%1)>7))")
                               .arg(raw);
  if (!appParentPrefixes.isEmpty())
  {
    safeDirCondition += QStringLiteral(" AND %1 NOT IN (%2)")
                          .arg(comparableDirPath, appParentPrefixes.join(QLatin1Char(',')));
  }

  QString sql = QStringLiteral(
    "INSERT INTO temp.eligible_dirs "
    "SELECT dir.dir_id, dir.dir_path, CASE WHEN %1 THEN 0 ELSE 1 END "
    "FROM file_directories AS dir WHERE "
    "dir.dir_path IS NOT NULL AND dir.dir_path <> '' "
    "AND dir.dir_key IS NOT NULL AND length(dir.dir_key) > 0")
                  .arg(safeDirCondition);
  if (!scopeFilter.clause.isEmpty())
  {
    sql += QStringLiteral(" AND ");
    sql += scopeFilter.clause;
  }
  if (!excludedScopeFilter.clause.isEmpty())
  {
    sql += QStringLiteral(" AND NOT (");
    sql += excludedScopeFilter.clause;
    sql += QStringLiteral(")");
  }
  // Reject dir_path alone only when it ends with '/' and is deeper than a bare drive root. Rows
  // without the trailing slash and bare roots get needs_leaf_check=1 and a check on the full path.
  sql += QStringLiteral(" AND (substr(%1,-1,1)<>'/' OR length(%2)<=3 OR (%3))")
           .arg(raw, comparableDirPath, intrinsicProtectedPathSqlClause(QStringLiteral("dir.dir_path")));
  if (!cacheValidationFindingsWhereClause(db).isEmpty())
  {
    const QString sweepsClause = cacheValidationSweepsWhereClause(db);
    if (!sweepsClause.isEmpty())
    {
      sql += QStringLiteral(" AND ");
      sql += sweepsClause;
    }
  }
  return sql;
}

QString duplicateGroupsAggregateSql(
  const QSqlDatabase& db, const dedup::MediaMode mode, const QStringList& scopes,
  const QStringList& excludedScopes, const DuplicateGroupsAggregateSource source,
  const bool skipFindingsFilter)
{
  const bool useSummaryCandidates = source == DuplicateGroupsAggregateSource::SummaryCandidates;
  const QString whereClause = mediaWhereClause(mode);
  const dedup::ScopeLikeFilter scopeFilter = dedup::buildScopeLikeFilter(scopes, u"dir.dir_path");
  const dedup::ScopeLikeFilter excludedScopeFilter =
    dedup::buildScopeLikeFilter(excludedScopes, u"dir.dir_path");

  // The two spaces before FROM are kept text: the summary fingerprint hashes it.
  QString sql = QStringLiteral(
                  "SELECT hash, size_bytes, media_type, width, height, "
                  "COUNT(*) AS copies, SUM(size_bytes) AS total_size, "
                  "MIN(%1) AS oldest_touch, "
                  "MAX(%2) AS newest_touch, "
                  "MIN(dir.dir_path || files.leaf_name) AS sample_path, "
                  "MAX(CASE WHEN (discovery_session_id > 0 AND discovery_session_id IN ("
                  "SELECT id FROM scan_discovery_sessions WHERE coverage_state = 0"
                  ")) OR (discovery_session_id = 0 AND last_seen_run IN ("
                  "SELECT id FROM scan_runs WHERE finished_ms > 0 AND is_partial = 1"
                  ")) THEN 1 ELSE 0 END) AS contains_partial  "
                  ).arg(oldestTouchSqlExpr(), newestTouchSqlExpr())
                + (useSummaryCandidates
                     ? QStringLiteral(
                         "FROM files NOT INDEXED CROSS JOIN temp.group_summary_candidates AS candidate "
                         "ON files.hash=candidate.candidate_hash AND files.size_bytes=candidate.candidate_size "
                         "AND files.media_type=candidate.candidate_media AND files.width=candidate.candidate_width "
                         "AND files.height=candidate.candidate_height "
                         "CROSS JOIN temp.eligible_dirs AS dir ON dir.dir_id=files.dir_id WHERE "
                         "CASE WHEN candidate.candidate_copies>1 AND (")
                     : source == DuplicateGroupsAggregateSource::SummaryPatchSignatures
                     ? QStringLiteral(
                         "FROM temp.group_summary_patch AS candidate CROSS JOIN files "
                         "ON files.hash=candidate.candidate_hash AND files.size_bytes=candidate.candidate_size "
                         "AND files.media_type=candidate.candidate_media AND files.width=candidate.candidate_width "
                         "AND files.height=candidate.candidate_height "
                         "CROSS JOIN file_directories AS dir ON dir.dir_id=files.dir_id WHERE ")
                     : QStringLiteral(
                         "FROM files AS files CROSS JOIN file_directories AS dir "
                         "ON dir.dir_id=files.dir_id WHERE "))
                + whereClause;
  sql += QStringLiteral(" AND ");
  sql += validHashWhereClause();
  sql += QStringLiteral(" AND ");
  sql += useSummaryCandidates
           ? QStringLiteral("files.dir_id > 0 AND files.leaf_name IS NOT NULL AND files.leaf_name <> ''")
           : validPathIdentityWhereClause();
  sql += QStringLiteral(" AND ");
  sql += completedRunWhereClause();
  if (useSummaryCandidates)
  {
    sql += QStringLiteral(
             " AND ((dir.needs_leaf_check=0 AND instr(files.leaf_name,'/')=0 "
             "AND instr(files.leaf_name,char(92))=0 AND files.leaf_name NOT IN ('.','..')) OR (")
           + intrinsicProtectedPathSqlClause(filePathSqlExpr()) + QStringLiteral("))");
    if (!skipFindingsFilter)
    {
      const QString findingsClause = cacheValidationFindingsWhereClause(db);
      if (!findingsClause.isEmpty())
      {
        sql += QStringLiteral(" AND ");
        sql += findingsClause;
      }
    }
    sql += QStringLiteral(") THEN 1 ELSE 0 END ");
  }
  else
  {
    // Cheap LIKE scope terms go first so out-of-scope rows never reach the
    // intrinsic-policy CASE or the sweeps NOT EXISTS below.
    if (!scopeFilter.clause.isEmpty())
    {
      sql += QStringLiteral(" AND ");
      sql += scopeFilter.clause;
    }
    if (!excludedScopeFilter.clause.isEmpty())
    {
      sql += QStringLiteral(" AND NOT (");
      sql += excludedScopeFilter.clause;
      sql += QStringLiteral(")");
    }
    // This filter also covers the intrinsic protection, so the full aggregate does not evaluate
    // that twice per file.
    const QString cacheValidationFilter = cacheValidationActiveWhereClause(db);
    if (!cacheValidationFilter.isEmpty())
    {
      sql += QStringLiteral(" AND ");
      sql += cacheValidationFilter;
    }
  }
  sql += QStringLiteral(
    " GROUP BY hash, size_bytes, media_type, width, height "
    "HAVING COUNT(*) > 1 ");
  return sql;
}

// Table and candidate pass of the saved summary. The build and the fingerprint use the same text,
// so a summary from before a change here is never adopted.
QString duplicateGroupsSummaryGroupsDdl()
{
  return QStringLiteral(
    "CREATE TABLE group_summary.groups("
    "hash BLOB,size_bytes INTEGER,media_type INTEGER,width INTEGER,height INTEGER,"
    "copies INTEGER,total_size INTEGER,oldest_touch INTEGER,newest_touch INTEGER,"
    "sample_path TEXT,contains_partial INTEGER,"
    "PRIMARY KEY(hash,size_bytes,media_type,width,height)) WITHOUT ROWID");
}

QString duplicateGroupsSummaryMetaDdl()
{
  return QStringLiteral(
    "CREATE TABLE group_summary.summary_meta("
    "cache_key TEXT NOT NULL,total_count INTEGER NOT NULL,"
    "view_key TEXT NOT NULL,db_revision INTEGER,"
    "schema_version INTEGER NOT NULL,"
    "total_group_count INTEGER NOT NULL,"
    "total_reclaimable_bytes INTEGER NOT NULL,"
    "photo_group_count INTEGER NOT NULL,"
    "photo_reclaimable_bytes INTEGER NOT NULL,"
    "video_group_count INTEGER NOT NULL,"
    "video_reclaimable_bytes INTEGER NOT NULL,"
    "high_copy_group_count INTEGER NOT NULL,"
    "high_copy_reclaimable_bytes INTEGER NOT NULL)");
}

QString duplicateGroupsSummaryCandidatesSql(const dedup::MediaMode mode)
{
  return QStringLiteral(
           "INSERT INTO temp.group_summary_candidates "
           "SELECT hash,size_bytes,media_type,width,height,COUNT(*) FROM files WHERE ")
         + mediaWhereClause(mode) + QStringLiteral(" AND ") + validHashWhereClause()
         + QStringLiteral(" GROUP BY hash,size_bytes,media_type,width,height HAVING COUNT(*)>1");
}

QString deleteFilesByPathKeySql(const int pairCount, const bool returnGroupSignatures)
{
  if (pairCount <= 0)
  {
    return {};
  }
  // RETURNING gives the signatures removed by this transaction, so readers refresh only those
  // groups without a second scan. CROSS JOIN keeps targets as the outer loop at production batch
  // sizes without ANALYZE.
  return pathTargetCteSql(pairCount)
         + QStringLiteral(
           "DELETE FROM files WHERE file_id IN ("
           "SELECT files.file_id FROM targets "
           "CROSS JOIN file_directories AS dir ON dir.dir_key = targets.dir_key "
           "CROSS JOIN files ON files.dir_id = dir.dir_id AND files.leaf_name = targets.leaf_name)")
         + (returnGroupSignatures
              ? QStringLiteral(" RETURNING hash,size_bytes,media_type,width,height")
              : QString());
}

QString trashCandidateFileInfoSql(const int pairCount, const QString& cacheValidationFilter)
{
  if (pairCount <= 0)
  {
    return {};
  }
  QString sql =
    pathTargetCteSql(pairCount)
    + QStringLiteral(
      "SELECT dir.dir_path || files.leaf_name, dir.dir_key, files.leaf_name, "
      "files.hash, files.size_bytes, files.media_type, files.width, files.height "
      "FROM targets "
      "CROSS JOIN file_directories AS dir ON dir.dir_key = targets.dir_key "
      "CROSS JOIN files ON files.dir_id = dir.dir_id AND files.leaf_name = targets.leaf_name "
      "WHERE typeof(files.hash) = 'blob' AND length(files.hash) = 32 AND ")
    + validPathIdentityWhereClause() + QStringLiteral(" AND ")
    + intrinsicProtectedPathSqlClause(filePathSqlExpr()) + QStringLiteral(" AND ")
    + destructivelyEligibleFinishedRunWhereClause();
  if (!cacheValidationFilter.isEmpty())
  {
    sql += QStringLiteral(" AND ") + cacheValidationFilter;
  }
  sql += QStringLiteral(" ORDER BY dir.dir_key, files.leaf_name");
  return sql;
}

QString trashCandidateGroupCountSql(
  const int signatureCount, const QString& cacheValidationFilter)
{
  if (signatureCount <= 0)
  {
    return {};
  }
  // CROSS JOIN from target_signatures so SQLite uses the active group index of files (normal or
  // swapped). On large batches without ANALYZE it would pick idx_*_seen.
  QString sql =
    targetSignatureCteSql(signatureCount)
    + QStringLiteral(
      "SELECT files.hash, files.size_bytes, files.media_type, files.width, files.height, COUNT(*) "
      "FROM target_signatures "
      "CROSS JOIN files AS files "
      "ON files.media_type = target_signatures.target_media_type "
      "AND files.hash = target_signatures.target_hash "
      "AND files.size_bytes = target_signatures.target_size_bytes "
      "AND files.width = target_signatures.target_width "
      "AND files.height = target_signatures.target_height "
      "CROSS JOIN file_directories AS dir ON dir.dir_id = files.dir_id "
      "WHERE typeof(files.hash) = 'blob' AND length(files.hash) = 32 AND ")
    + validPathIdentityWhereClause() + QStringLiteral(" AND ")
    + intrinsicProtectedPathSqlClause(filePathSqlExpr()) + QStringLiteral(" AND ")
    + destructivelyEligibleFinishedRunWhereClause();
  if (!cacheValidationFilter.isEmpty())
  {
    sql += QStringLiteral(" AND ") + cacheValidationFilter;
  }
  sql += QStringLiteral(
    " GROUP BY files.hash, files.size_bytes, files.media_type, files.width, files.height");
  return sql;
}

}  // namespace dedup::db_internal

using namespace dedup::db_internal;

QString DatabaseManager::deleteFilesByPathSqlForTesting(
  const int placeholderCount, const bool returnGroupSignatures)
{
  return deleteFilesByPathKeySql(placeholderCount, returnGroupSignatures);
}

QString DatabaseManager::validateTrashCandidatesSqlForTesting(
  const QSqlDatabase& db, const int placeholderCount)
{
  return trashCandidateFileInfoSql(placeholderCount, cacheValidationActiveWhereClause(db));
}

QString DatabaseManager::validateTrashCandidateGroupCountSqlForTesting(
  const QSqlDatabase& db, const int signatureCount)
{
  return trashCandidateGroupCountSql(signatureCount, cacheValidationActiveWhereClause(db));
}

QString DatabaseManager::hasPartialResultsMarkerSqlForTesting()
{
  return partialResultMarkersSql();
}

QString DatabaseManager::duplicateGroupsAggregateSqlForTesting(
  const QSqlDatabase& db, const dedup::MediaMode mode, const DuplicateGroupsAggregateSource source,
  const QStringList& scopes, const QStringList& excludedScopes)
{
  return duplicateGroupsAggregateSql(db, mode, scopes, excludedScopes, source);
}

QByteArray DatabaseManager::duplicateGroupsSummaryFingerprint(
  const QSqlDatabase& db, const dedup::MediaMode /*mode*/, const QStringList& scopes,
  const QStringList& excludedScopes)
{
  // Saved summaries always hold MediaMode::Both. media_type is filtered at query time.
  constexpr dedup::MediaMode summaryMode = dedup::MediaMode::Both;
  QByteArray bytes;
  QDataStream stream(&bytes, QIODevice::WriteOnly);
  stream << duplicateGroupsSummaryCandidatesSql(summaryMode)
         << duplicateGroupsSummaryEligibleDirsDdl()
         << duplicateGroupsSummaryEligibleDirsSql(db, scopes, excludedScopes)
         << duplicateGroupsAggregateSql(db, summaryMode, scopes, excludedScopes,
                                        DuplicateGroupsAggregateSource::SummaryCandidates, false)
         << duplicateGroupsAggregateSql(db, summaryMode, scopes, excludedScopes,
                                        DuplicateGroupsAggregateSource::SummaryPatchSignatures, false)
         << duplicateGroupsSummaryGroupsDdl() << duplicateGroupsSummaryMetaDdl();
  for (int sort = 0; sort <= 7; ++sort)
    stream << duplicateGroupOrderByClause(sort);
  // The bound LIKE patterns: a derivation change must not adopt a summary filtered the old way.
  stream << dedup::buildScopeLikeFilter(scopes).values << dedup::buildScopeLikeFilter(excludedScopes).values;
  return QCryptographicHash::hash(bytes, QCryptographicHash::Sha256);
}

DatabaseManager::WalCheckpointResult DatabaseManager::checkpointWalAtSafeBoundary(
  QSqlDatabase& db, const qint64 maximumWalBytes)
{
  return checkpointWalAtSafeBoundaryImpl(db, maximumWalBytes);
}

DatabaseManager::IncrementalVacuumResult DatabaseManager::incrementalVacuumAtSafeBoundary(
  QSqlDatabase& db, const int maximumPages)
{
  return incrementalVacuumAtSafeBoundary(db, maximumPages, IncrementalVacuumOptions{});
}

DatabaseManager::IncrementalVacuumResult DatabaseManager::incrementalVacuumAtSafeBoundary(
  QSqlDatabase& db, const int maximumPages, const IncrementalVacuumOptions& options)
{
  IncrementalVacuumResult result;
  const int effectivePageCap = std::clamp(options.maximumPagesCap, 1, 16'384);
  result.requestedPages = std::clamp(maximumPages, 1, effectivePageCap);
  result.checkpointPending = options.checkpointOnly;
  QElapsedTimer elapsed;
  elapsed.start();
  const auto shouldStop = [&]() {
    if (options.cancellationToken != nullptr
        && options.cancellationToken->load(std::memory_order_acquire))
    {
      result.cancelled = true;
      return true;
    }
    if (options.maximumElapsedMs > 0 && elapsed.elapsed() >= options.maximumElapsedMs)
    {
      result.yielded = true;
      return true;
    }
    return false;
  };
  if (shouldStop())
    return result;
  if (!db.isOpen())
  {
    result.errorMessage = QStringLiteral("The scan-cache writer is not open.");
    return result;
  }

  auto scalar = [&](const QString& sql, qint64* value) {
    QSqlQuery query(db);
    if (!query.exec(sql) || !query.next())
    {
      result.errorMessage = query.lastError().isValid()
                              ? query.lastError().text()
                              : QStringLiteral("SQLite maintenance metadata is unavailable.");
      return false;
    }
    *value = query.value(0).toLongLong();
    return true;
  };

  qint64 autoVacuumMode = 0;
  if (!scalar(QStringLiteral("PRAGMA auto_vacuum"), &autoVacuumMode)
      || !scalar(QStringLiteral("PRAGMA page_size"), &result.pageSize)
      || !scalar(QStringLiteral("PRAGMA freelist_count"), &result.freelistPagesBefore))
  {
    return result;
  }
  result.freelistPagesAfter = result.freelistPagesBefore;
  // Stay within both limits. With pages larger than 4 KiB, the page cap alone would exceed the
  // configured reclamation budget.
  const qint64 effectiveMaxBytes = std::clamp<qint64>(
    options.maximumBytes, 4096LL, 64LL * 1024LL * 1024LL);
  if (result.pageSize > 0)
  {
    const int byteLimitedPages = static_cast<int>(qMax<qint64>(
      1, effectiveMaxBytes / result.pageSize));
    result.requestedPages = qMin(
      result.requestedPages, qMin(effectivePageCap, byteLimitedPages));
  }
  if (autoVacuumMode != 2)
  {
    result.errorMessage = QStringLiteral(
      "Incremental reclamation is unavailable because this cache is not in incremental "
      "auto-vacuum mode; use Reset scan cache or full Optimize storage first.");
    return result;
  }
  if (result.freelistPagesBefore <= 0 && !options.checkpointOnly)
  {
    result.completed = true;
    return result;
  }

  if (shouldStop())
    return result;
  result.checkpoint = checkpointWalAtSafeBoundaryImpl(db, 0, shouldStop);
  if (result.yielded || result.cancelled)
  {
    result.checkpointPending = result.checkpoint.walBytesAfter > 0;
    return result;
  }
  if (!result.checkpoint.errorMessage.isEmpty() || result.checkpoint.busy
      || !result.checkpoint.blocker.isEmpty())
  {
    result.errorMessage = !result.checkpoint.errorMessage.isEmpty()
                            ? result.checkpoint.errorMessage
                            : result.checkpoint.blocker;
    if (result.errorMessage.isEmpty())
      result.errorMessage = QStringLiteral("Waiting for database readers to release the WAL.");
    return result;
  }
  result.checkpointPending = false;
  if (options.checkpointOnly)
  {
    result.completed = true;
    return result;
  }

  const qint64 mainBytesBefore = QFileInfo(db.databaseName()).size();
  if (shouldStop())
    return result;
  QSqlQuery transaction(db);
  if (!transaction.exec(QStringLiteral("BEGIN IMMEDIATE")))
  {
    // Do not roll back a transaction owned by the caller if BEGIN fails.
    result.errorMessage = transaction.lastError().text();
    return result;
  }
  auto rollback = qScopeGuard([&]() { static_cast<void>(db.rollback()); });
  result.attempted = true;
  QSqlQuery vacuum(db);
  if (!vacuum.prepare(QStringLiteral("PRAGMA incremental_vacuum(1)")))
  {
    result.errorMessage = vacuum.lastError().text();
    return result;
  }
  QSqlQuery freelistQuery(db);
  if (!freelistQuery.prepare(QStringLiteral("PRAGMA freelist_count")))
  {
    result.errorMessage = freelistQuery.lastError().text();
    return result;
  }

  // incremental_vacuum yields zero-column rows. QSQLITE exec() performs
  // the first step but next() does not expose those rows, so requesting N
  // once can reclaim only one page. Repeat one-page statements inside one
  // owned transaction and sample freelist_count every 64 pages instead of every
  // single page so large slices avoid thousands of extra PRAGMA round-trips.
  constexpr int kFreelistCheckInterval = 64;
  qint64 remainingPages = result.freelistPagesBefore;
  qint64 lastCheckedRemaining = remainingPages;
  int stepsSinceFreelistCheck = 0;
  for (int step = 0; step < result.requestedPages && step < result.freelistPagesBefore; ++step)
  {
    if (shouldStop())
    {
      if (result.cancelled)
        return result;
      break;
    }
    // Checkpointing and starting the transaction can use up the whole time budget. Only page work
    // starts the caller's reclamation cooldown.
    if (result.startedAtMs == 0)
      result.startedAtMs = QDateTime::currentMSecsSinceEpoch();
    if (!vacuum.exec())
    {
      result.errorMessage = vacuum.lastError().text();
      return result;
    }
    while (vacuum.next())
    {
    }
    if (vacuum.lastError().isValid())
    {
      result.errorMessage = vacuum.lastError().text();
      return result;
    }
    vacuum.finish();
    ++stepsSinceFreelistCheck;
    if (stepsSinceFreelistCheck >= kFreelistCheckInterval)
    {
      if (!freelistQuery.exec() || !freelistQuery.next())
      {
        result.errorMessage = freelistQuery.lastError().isValid()
                                ? freelistQuery.lastError().text()
                                : QStringLiteral("SQLite maintenance metadata is unavailable.");
        return result;
      }
      const qint64 nextRemainingPages = freelistQuery.value(0).toLongLong();
      freelistQuery.finish();
      stepsSinceFreelistCheck = 0;
      if (nextRemainingPages <= 0 || nextRemainingPages >= lastCheckedRemaining)
      {
        remainingPages = nextRemainingPages;
        break;
      }
      lastCheckedRemaining = nextRemainingPages;
      remainingPages = nextRemainingPages;
    }
  }
  // Cancelling rolls back our transaction. Running out of time commits the progress so far, then
  // defers the required checkpoint.
  static_cast<void>(shouldStop());
  if (result.cancelled)
    return result;
  if (stepsSinceFreelistCheck > 0)
  {
    if (!freelistQuery.exec() || !freelistQuery.next())
    {
      result.errorMessage = freelistQuery.lastError().isValid()
                              ? freelistQuery.lastError().text()
                              : QStringLiteral("SQLite maintenance metadata is unavailable.");
      return result;
    }
    remainingPages = freelistQuery.value(0).toLongLong();
    freelistQuery.finish();
  }
  if (!db.commit())
  {
    result.errorMessage = db.lastError().text();
    return result;
  }
  rollback.dismiss();

  result.freelistPagesAfter = remainingPages;
  const qint64 freedPages = qMax<qint64>(0, result.freelistPagesBefore - remainingPages);
  if (result.pageSize > 0
      && freedPages <= std::numeric_limits<qint64>::max() / result.pageSize)
    result.reclaimedBytes = freedPages * result.pageSize;
  result.checkpointPending = true;
  if (shouldStop())
    return result;

  const WalCheckpointResult postCheckpoint = checkpointWalAtSafeBoundaryImpl(db, 0, shouldStop);
  if (result.yielded || result.cancelled)
  {
    result.checkpoint = postCheckpoint;
    result.checkpointPending = postCheckpoint.walBytesAfter > 0;
    return result;
  }
  if (!postCheckpoint.errorMessage.isEmpty() || postCheckpoint.busy
      || !postCheckpoint.blocker.isEmpty())
  {
    result.checkpoint = postCheckpoint;
    result.errorMessage = !postCheckpoint.errorMessage.isEmpty()
                            ? postCheckpoint.errorMessage
                            : postCheckpoint.blocker;
    if (result.errorMessage.isEmpty())
      result.errorMessage = QStringLiteral("Waiting for database readers to release the WAL.");
    return result;
  }
  result.checkpointPending = false;
  result.checkpoint = postCheckpoint.attempted ? postCheckpoint : result.checkpoint;
  if (!scalar(QStringLiteral("PRAGMA freelist_count"), &result.freelistPagesAfter))
  {
    return result;
  }
  const qint64 mainBytesAfter = QFileInfo(db.databaseName()).size();
  const qint64 physicalReclaimed =
    mainBytesBefore >= 0 && mainBytesAfter >= 0
      ? qMax<qint64>(0, mainBytesBefore - mainBytesAfter)
      : 0;
  qint64 pageReclaimed = 0;
  const qint64 observedFreedPages =
    qMax<qint64>(0, result.freelistPagesBefore - result.freelistPagesAfter);
  if (result.pageSize > 0
      && observedFreedPages <= std::numeric_limits<qint64>::max() / result.pageSize)
  {
    pageReclaimed = observedFreedPages * result.pageSize;
  }
  // The file system may report the old size briefly after SQLite moves the last pages. If the two
  // measurements disagree, take the larger one so the freelist change still counts.
  result.reclaimedBytes = qMax(physicalReclaimed, pageReclaimed);
  result.completed = true;
  return result;
}

DatabaseManager::DatabaseManager()
{
  const auto location = dedup::DatabaseStorageManifest::resolve();
  if (location)
  {
    m_databasePath = location->databasePath;
    m_defaultDatabasePath = location->defaultDatabasePath;
    m_databaseStorageManifestPath = location->manifestPath;
  }
  else
  {
    const dedup::DatabaseStorageRoots roots = dedup::DatabaseStorageManifest::systemRoots();
    m_defaultDatabasePath =
      QDir(roots.localAppDataDirectory).filePath(QStringLiteral("dedup_cache_safe.sqlite"));
    m_databasePath = m_defaultDatabasePath;
    m_databaseStorageManifestPath =
      QDir(roots.localAppDataDirectory).filePath(QStringLiteral("database-storage-v1.json"));
    m_pathConfigurationError = location.error();
  }
  initializeConnection();
}

DatabaseManager::DatabaseManager(QString databasePath)
{
  const dedup::DatabaseStorageRoots roots = dedup::DatabaseStorageManifest::systemRoots();
  m_defaultDatabasePath =
    QDir(roots.localAppDataDirectory).filePath(QStringLiteral("dedup_cache_safe.sqlite"));
  m_databaseStorageManifestPath =
    QDir(roots.localAppDataDirectory).filePath(QStringLiteral("database-storage-v1.json"));
  if (!QDir::isAbsolutePath(databasePath))
  {
    m_pathConfigurationError = QStringLiteral("The database path must be absolute.");
  }
  else
  {
    m_databasePath = QDir::cleanPath(QFileInfo(databasePath).absoluteFilePath());
  }
  initializeConnection();
}

void DatabaseManager::initializeConnection()
{
  m_connectionName = QStringLiteral("db_main_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  m_db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connectionName);
  m_db.setDatabaseName(m_databasePath);
}

bool DatabaseManager::acquireDatabaseLeases(QString* errorMessage)
{
#ifdef Q_OS_WIN
  const QFileInfo databaseInfo(m_databasePath);
  if (!m_databaseNamespaceLease.has_value())
  {
    auto namespaceLease = dedup::inspectPhysicalDirectoryForNamespaceLease(
      std::filesystem::path(databaseInfo.absolutePath().toStdWString()), 64U);
    if (!namespaceLease)
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = QStringLiteral(
                          "The database parent namespace could not be protected against rename "
                          "or replacement (%1).")
                          .arg(databaseInfo.absolutePath());
      }
      return false;
    }
    m_databaseNamespaceLease.emplace(std::move(*namespaceLease));
  }

  // SQLite opens the path itself and cannot adopt a handle. Bind (or create) the file under the
  // held parent before QSQLITE resolves the path, and keep the handle as long as the connection.
  if (!m_databaseLeafLease.has_value())
  {
    const std::filesystem::path databaseLeaf(databaseInfo.fileName().toStdWString());
    dedup::FileInspectionResult leafLease = databaseInfo.exists()
                                               ? dedup::inspectPhysicalChildForRead(
                                                   *m_databaseNamespaceLease,
                                                   databaseLeaf,
                                                   {},
                                                   dedup::FileContentLeaseMode::NoDeleteSharing)
                                               : dedup::createPhysicalChildForMutation(
                                                   *m_databaseNamespaceLease,
                                                   databaseLeaf,
                                                   dedup::FileContentLeaseMode::NoDeleteSharing);
    if (!leafLease)
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = QStringLiteral(
                          "The database leaf could not be bound relative to its protected parent "
                          "before SQLite opened it (%1).")
                          .arg(databaseInfo.absoluteFilePath());
      }
      releaseDatabaseLeases();
      return false;
    }
    m_databaseLeafLease.emplace(std::move(*leafLease));
  }

  const auto currentLeaf = dedup::refreshPhysicalFileHandle(*m_databaseLeafLease);
  constexpr dedup::FileAttributes kReparsePointAttribute = 0x00000400U;
  if (
    !currentLeaf || !dedup::samePhysicalFile(*currentLeaf, m_databaseLeafLease->identity)
    || currentLeaf->linkCount != 1U || currentLeaf->deletePending
    || (currentLeaf->attributes & kReparsePointAttribute) != 0U)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
                        "The database leaf changed, is multiply linked, is delete-pending, or is "
                        "a reparse point; the connection was rejected (%1).")
                        .arg(databaseInfo.absoluteFilePath());
    }
    releaseDatabaseLeases();
    return false;
  }
  m_databaseLeafLease->identity = *currentLeaf;
  return true;
#else
  static_cast<void>(errorMessage);
  return true;
#endif
}

void DatabaseManager::releaseDatabaseLeases() noexcept
{
  m_databaseLeafLease.reset();
  m_databaseNamespaceLease.reset();
}

DatabaseManager::~DatabaseManager()
{
  close();
  m_db = QSqlDatabase();
  QSqlDatabase::removeDatabase(m_connectionName);
}

void DatabaseManager::close()
{
  if (m_db.isOpen())
  {
    m_db.close();
  }
  releaseDatabaseLeases();
}

bool DatabaseManager::initialize(
  QString* errorMessage, InitializeMode mode, const std::atomic_bool* cancelToken)
{
  if (!m_pathConfigurationError.isEmpty())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = m_pathConfigurationError;
    }
    return false;
  }
  auto cancellationRequested = [&]() { return cancelToken != nullptr && cancelToken->load(); };
  auto cancelInitialization = [&]() -> bool {
    if (errorMessage != nullptr)
    {
      errorMessage->clear();
    }
    if (m_db.isOpen())
    {
      m_db.close();
    }
    releaseDatabaseLeases();
    return false;
  };

  if (cancellationRequested())
  {
    return cancelInitialization();
  }

  dedup::PhysicalFileIdentity recoveredMainIdentity;
  dedup::PhysicalFileIdentity recoveredBackupIdentity;
  bool recoveredPublication = false;
  if (
    mode == InitializeMode::Full
    && !recoverInterruptedScanCacheReset(
      m_databasePath,
      errorMessage,
      &recoveredMainIdentity,
      &recoveredBackupIdentity,
      &recoveredPublication))
  {
    return false;
  }
  if (cancellationRequested())
  {
    return cancelInitialization();
  }

  if (mode == InitializeMode::ReadOnlyExistingSchema)
  {
    m_db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
  }

  // Bind the file before SQLite resolves the path. The second call below checks that QSQLITE opened
  // the same one.
  if (!acquireDatabaseLeases(errorMessage))
  {
    return false;
  }
  if (!m_db.open())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = m_db.lastError().text();
    }
    releaseDatabaseLeases();
    return false;
  }
  QString foreignKeyError;
  if (!dedup::enableAndVerifyForeignKeys(m_db, &foreignKeyError))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = foreignKeyError;
    }
    m_db.close();
    releaseDatabaseLeases();
    return false;
  }
  if (!acquireDatabaseLeases(errorMessage))
  {
    m_db.close();
    return false;
  }
  if (cancellationRequested())
  {
    return cancelInitialization();
  }

  {
    QSqlQuery pragmaQuery(m_db);
    // The GUI thread uses this connection. Keep lock waits short so scans and cleanup cannot freeze
    // input for tens of seconds.
    pragmaQuery.exec(
      mode == InitializeMode::ReadOnlyExistingSchema ? QStringLiteral("PRAGMA busy_timeout = 50")
                                                     : QStringLiteral("PRAGMA busy_timeout = 750"));
  }
  if (cancellationRequested())
  {
    return cancelInitialization();
  }

  m_schemaMaintenanceStatus = {};
  if (mode == InitializeMode::OpenExistingSchema || mode == InitializeMode::ReadOnlyExistingSchema)
  {
    return dedup::validateDatabaseSchemaVersion(m_db, errorMessage);
  }
  const bool schemaReady =
    dedup::ensureDatabaseSchema(m_db, errorMessage, &m_schemaMaintenanceStatus, cancelToken);
  if (cancellationRequested())
  {
    return cancelInitialization();
  }
  if (!schemaReady)
  {
    return false;
  }
  if (m_schemaMaintenanceStatus.cleanResetRequired)
  {
    return true;
  }
  QSqlQuery journalModeQuery(m_db);
  if (
    !journalModeQuery.exec(QStringLiteral("PRAGMA journal_mode = WAL")) || !journalModeQuery.next()
    || journalModeQuery.value(0).toString().compare(QStringLiteral("wal"), Qt::CaseInsensitive)
         != 0)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = journalModeQuery.lastError().isValid()
                        ? journalModeQuery.lastError().text()
                        : QStringLiteral("Failed to enable SQLite WAL mode.");
    }
    return false;
  }
  journalModeQuery.finish();

  // A crash can hit after the replacement is published but before its validation removes the
  // rollback copy. The main is open and WAL-ready now, so retry that cleanup here. Failure is not
  // fatal: keeping the rollback copy is safer than deleting by path or blocking startup.
  QString backupCleanupError;
  if (!finalizeResetDatabaseBackupAtPath(
        m_databasePath,
        &backupCleanupError,
        recoveredPublication ? &recoveredMainIdentity : nullptr,
        recoveredPublication ? &recoveredBackupIdentity : nullptr)
      && !backupCleanupError.isEmpty())
  {
    qWarning().noquote() << backupCleanupError;
  }
  return true;
}

DatabaseManager::SchemaUpgradeInfo DatabaseManager::schemaUpgradeInfo() const
{
  SchemaUpgradeInfo info;
  info.resetRequired = m_schemaMaintenanceStatus.cleanResetRequired;
  info.sourceSchemaVersion = m_schemaMaintenanceStatus.sourceSchemaVersion;
  if (info.resetRequired)
  {
    info.scanCacheBytes = databaseFootprintBytesAtPath(m_databasePath);
  }
  return info;
}

std::optional<dedup::DiscoverySession>
  DatabaseManager::latestDurableScanSession(QString* errorMessage) const
{
  if (!m_db.isOpen())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("The database is not open.");
    }
    return std::nullopt;
  }
  return dedup::DurableScanState::latestSession(m_db, errorMessage);
}

std::optional<dedup::DiscoveryConfigurationStatus>
  DatabaseManager::classifyDurableScanConfiguration(
    const dedup::DiscoverySessionSeed& desired, QString* errorMessage) const
{
  if (!m_db.isOpen())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("The database is not open.");
    }
    return std::nullopt;
  }
  return dedup::DurableScanState::classifyConfiguration(m_db, desired, errorMessage);
}

bool DatabaseManager::resetScanCache(
  const CleanResetConfirmation confirmation, CleanResetResult* result, QString* errorMessage)
{
  close();
  if (!resetScanCacheAtPath(m_databasePath, confirmation, result, errorMessage))
  {
    return false;
  }
  m_db.setConnectOptions({});
  m_schemaMaintenanceStatus = {};
  if (initialize(errorMessage, InitializeMode::Full))
  {
    return true;
  }

  // The reset already validated the replacement before deleting its rollback copy. This is a last
  // attempt to recover when the full initialization afterwards fails.
  m_db.close();
  QString restoreError;
  if (!restoreResetDatabaseBackupAtPath(m_databasePath, &restoreError)
      && errorMessage != nullptr)
  {
    *errorMessage = errorMessage->isEmpty()
                      ? restoreError
                      : QStringLiteral("%1 Rollback detail: %2")
                          .arg(*errorMessage, restoreError);
  }
  return false;
}

bool DatabaseManager::resetScanCacheAtPath(
  const QString& databasePath,
  const CleanResetConfirmation confirmation,
  CleanResetResult* result,
  QString* errorMessage)
{
  if (result != nullptr)
  {
    *result = {};
  }
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  if (confirmation != CleanResetConfirmation::Confirmed)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("Clean scan-index reset was not explicitly confirmed.");
    }
    return false;
  }

  const QString absolutePath = QFileInfo(databasePath).absoluteFilePath();
  if (absolutePath.isEmpty())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("The database selected for reset has no valid path.");
    }
    return false;
  }
  const bool resetStateExists = QFileInfo::exists(absolutePath)
                                || QFileInfo::exists(absolutePath + kScanCacheResetNewSuffix)
                                || QFileInfo::exists(absolutePath + kScanCacheResetBackupSuffix);
  if (!resetStateExists)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("The database selected for reset does not exist.");
    }
    return false;
  }
  dedup::PhysicalFileIdentity recoveredMainIdentity;
  dedup::PhysicalFileIdentity recoveredBackupIdentity;
  bool recoveredPublication = false;
  if (!recoverInterruptedScanCacheReset(
        absolutePath,
        errorMessage,
        &recoveredMainIdentity,
        &recoveredBackupIdentity,
        &recoveredPublication))
  {
    return false;
  }
  // An earlier process may have published and stopped before the reopen. Finish that first, or its
  // rollback copy would look like a conflicting operation.
  if (QFileInfo::exists(absolutePath + kScanCacheResetBackupSuffix)
      && !finalizeResetDatabaseBackupAtPath(
        absolutePath,
        errorMessage,
        recoveredPublication ? &recoveredMainIdentity : nullptr,
        recoveredPublication ? &recoveredBackupIdentity : nullptr))
  {
    return false;
  }
  if (!QFileInfo::exists(absolutePath))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("Database reset recovery did not restore a main database.");
    }
    return false;
  }

  const QString replacementPath = absolutePath + kScanCacheResetNewSuffix;
  const QString backupPath = absolutePath + kScanCacheResetBackupSuffix;
  if (QFileInfo::exists(replacementPath) || QFileInfo::exists(backupPath))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("Database reset recovery artifacts could not be cleared.");
    }
    return false;
  }

#ifdef Q_OS_WIN
  auto resetParentLease = dedup::inspectPhysicalDirectoryForNamespaceLease(
    std::filesystem::path(QFileInfo(absolutePath).absolutePath().toStdWString()), 64U);
  if (!resetParentLease)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
                        "The scan-cache reset parent namespace could not be protected before "
                        "SQLite opened the source.");
    }
    return false;
  }
  const std::filesystem::path sourceLeaf =
    std::filesystem::path(QFileInfo(absolutePath).fileName().toStdWString());
  auto sourceLease = dedup::inspectPhysicalFile(
    std::filesystem::path(absolutePath.toStdWString()),
    {},
    dedup::FileContentLeaseMode::NoDeleteSharing);
  if (!sourceLease || sourceLease->identity.linkCount != 1U)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
                        "The scan-cache reset source could not be content-bound or is multiply "
                        "linked.");
    }
    return false;
  }
  std::optional<dedup::InspectedFile> replacementLease;
  const std::filesystem::path replacementLeaf =
    sourceLeaf.native() + QString(kScanCacheResetNewSuffix).toStdWString();
  auto createdReplacement = dedup::createPhysicalChildForMutation(
    *resetParentLease, replacementLeaf, dedup::FileContentLeaseMode::NoDeleteSharing);
  if (!createdReplacement)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
                        "The scan-cache reset replacement could not be created exclusively "
                        "relative to its held parent.");
    }
    return false;
  }
  replacementLease.emplace(std::move(*createdReplacement));
  const auto releaseResetLease = [](dedup::InspectedFile& lease) {
    lease.handle.reset();
    lease.ancestorHandles.clear();
    lease.ancestorIdentities.clear();
  };
  const auto removeCreatedReplacement = [&]() {
    if (!replacementLease.has_value())
    {
      return true;
    }
    const auto current = dedup::refreshPhysicalFileHandle(*replacementLease);
    if (!current)
    {
      return false;
    }
    releaseResetLease(*replacementLease);
    auto mutation = dedup::inspectPhysicalChildForMutation(
      *resetParentLease, replacementLeaf, *current);
    if (!mutation || !dedup::removePhysicalFileByHandle(std::move(*mutation)))
    {
      return false;
    }
    replacementLease.reset();
    return true;
  };
#endif

  const qint64 removedBytes = databaseFootprintBytesAtPath(absolutePath);
  const QString sourceConnectionName =
    QStringLiteral("db_reset_source_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  const QString destinationConnectionName =
    QStringLiteral("db_reset_destination_%1").arg(QUuid::createUuid().toString(QUuid::Id128));

  CleanResetResult resetResult;
  resetResult.removedScanCacheBytes = removedBytes;
  bool prepared = false;
  bool trashRecoveryIncomplete = false;
#ifdef Q_OS_WIN
  std::optional<dedup::PhysicalFileIdentity> sourcePublicationIdentity;
  std::optional<dedup::PhysicalFileIdentity> replacementPublicationIdentity;
  dedup::PhysicalFileIdentity publishedDatabaseIdentity;
  dedup::PhysicalFileIdentity publishedBackupIdentity;
#endif
  {
    QSqlDatabase source =
      QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), sourceConnectionName);
    source.setDatabaseName(absolutePath);
    if (!source.open())
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = source.lastError().text();
      }
    }
    else if (!dedup::enableAndVerifyForeignKeys(source, errorMessage))
    {
      source.close();
    }
    else
    {
      int sourceVersion = 0;
      QString schemaError;
      bool resetSourceAccepted = false;
      const bool requiresReset =
        dedup::databaseSchemaRequiresCleanReset(source, &sourceVersion, &schemaError);
      if (!schemaError.isEmpty())
      {
        if (errorMessage != nullptr)
        {
          *errorMessage = schemaError;
        }
      }
      else if (!requiresReset && sourceVersion == 0)
      {
        if (errorMessage != nullptr)
        {
          *errorMessage = QStringLiteral("The database is not an initialized scan cache.");
        }
      }
      else
      {
        // Profile configuration lives in its own store, so a cache holds only content. The reset
        // path below validates and keeps just the Trash journal, whether or not the source is a
        // valid baseline.
        resetSourceAccepted = true;
      }
      if (resetSourceAccepted)
      {
        QSqlQuery busy(source);
        static_cast<void>(busy.exec(QStringLiteral("PRAGMA busy_timeout = 5000")));
        QSqlQuery checkpoint(source);
        if (
          !checkpoint.exec(QStringLiteral("PRAGMA wal_checkpoint(TRUNCATE)")) || !checkpoint.next()
          || checkpoint.value(0).toInt() != 0)
        {
          if (errorMessage != nullptr)
          {
            *errorMessage = checkpoint.lastError().isValid()
                              ? checkpoint.lastError().text()
                              : QStringLiteral("The database is busy; stop all database workers.");
          }
        }
        else
        {
          checkpoint.finish();
          const auto sourceJournal = TrashJournal::ensureSchema(source);
          if (!sourceJournal)
          {
            if (errorMessage != nullptr)
            {
              *errorMessage = QStringLiteral("Trash journal validation failed: %1")
                                .arg(sourceJournal.error().message);
            }
          }
          else
          {
            QSqlQuery activeTrash(source);
            if (
              !activeTrash.exec(QStringLiteral(
                "SELECT COUNT(*) FROM trash_operations WHERE finished_at_ms IS NULL"))
              || !activeTrash.next())
            {
              if (errorMessage != nullptr)
              {
                *errorMessage = activeTrash.lastError().text();
              }
            }
            else
            {
              const qint64 activeTrashCount = activeTrash.value(0).toLongLong();
              activeTrash.finish();
              if (activeTrashCount != 0)
              {
                trashRecoveryIncomplete = true;
                if (errorMessage != nullptr)
                {
                  *errorMessage = QStringLiteral(
                    "Trash recovery is incomplete; finish recovery before resetting the scan "
                    "index.");
                }
              }
              else
              {
                QSqlDatabase destination =
                  QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), destinationConnectionName);
                destination.setDatabaseName(replacementPath);
                if (!destination.open())
                {
                  if (errorMessage != nullptr)
                  {
                    *errorMessage = destination.lastError().text();
                  }
                }
                else if (!dedup::enableAndVerifyForeignKeys(destination, errorMessage))
                {
                  destination.close();
                }
                else
                {
                  bool destinationReady =
                    execResetSql(
                      destination, QStringLiteral("PRAGMA foreign_keys = ON"), errorMessage)
                    && dedup::initializeEmptyDatabaseSchema(destination, errorMessage);
                  if (destinationReady)
                  {
                    const auto destinationJournal = TrashJournal::ensureSchema(destination);
                    if (!destinationJournal)
                    {
                      destinationReady = false;
                      if (errorMessage != nullptr)
                      {
                        *errorMessage =
                          QStringLiteral("Failed to initialize the replacement Trash journal: %1")
                            .arg(destinationJournal.error().message);
                      }
                    }
                  }
                  if (destinationReady)
                  {
                    QSqlQuery attach(destination);
                    if (!attach.prepare(QStringLiteral("ATTACH DATABASE ? AS preserved")))
                    {
                      destinationReady = false;
                      if (errorMessage != nullptr)
                      {
                        *errorMessage = attach.lastError().text();
                      }
                    }
                    else
                    {
                      attach.bindValue(0, absolutePath);
                      if (!attach.exec())
                      {
                        destinationReady = false;
                        if (errorMessage != nullptr)
                        {
                          *errorMessage = attach.lastError().text();
                        }
                      }
                    }
                  }
                  if (destinationReady && !destination.transaction())
                  {
                    destinationReady = false;
                    if (errorMessage != nullptr)
                    {
                      *errorMessage = destination.lastError().text();
                    }
                  }
                  if (destinationReady)
                  {
                    QSqlQuery clearJournal(destination);
                    destinationReady =
                      clearJournal.exec(QStringLiteral("DELETE FROM main.trash_items"))
                      && clearJournal.exec(QStringLiteral("DELETE FROM main.trash_operations"))
                      && clearJournal.exec(
                        QStringLiteral("DELETE FROM main.trash_journal_metadata"));
                    if (!destinationReady && errorMessage != nullptr && errorMessage->isEmpty())
                    {
                      *errorMessage = clearJournal.lastError().text();
                    }
                  }
                  if (destinationReady)
                  {
                    destinationReady =
                      copyResetTable(
                        destination,
                        QStringLiteral("trash_journal_metadata"),
                        QStringLiteral("singleton,schema_version"),
                        errorMessage)
                      && copyResetTable(
                        destination,
                        QStringLiteral("trash_operations"),
                        QStringLiteral(
                          "operation_id,state,created_at_ms,updated_at_ms,finished_at_ms,error"),
                        errorMessage)
                      && copyResetTable(
                        destination,
                        QStringLiteral("trash_items"),
                        QStringLiteral(
                          "item_id,operation_id,ordinal,state,original_path,staged_path,path_key,"
                          "volume_serial,file_id,expected_sha256,error,created_at_ms,updated_at_"
                          "ms"),
                        errorMessage);
                  }

                  auto countRows = [&](const QString& table, int* value) {
                    QSqlQuery count(destination);
                    if (
                      !count.exec(QStringLiteral("SELECT COUNT(*) FROM main.%1").arg(table))
                      || !count.next())
                    {
                      if (errorMessage != nullptr)
                      {
                        *errorMessage = count.lastError().text();
                      }
                      return false;
                    }
                    *value = count.value(0).toInt();
                    return true;
                  };
                  if (destinationReady)
                  {
                    destinationReady =
                      countRows(
                        QStringLiteral("trash_operations"), &resetResult.preservedTrashOperations)
                      && countRows(QStringLiteral("trash_items"), &resetResult.preservedTrashItems);
                  }
                  if (destinationReady)
                  {
                    if (!destination.commit())
                    {
                      destinationReady = false;
                      if (errorMessage != nullptr)
                      {
                        *errorMessage = destination.lastError().text();
                      }
                    }
                  }
                  else
                  {
                    destination.rollback();
                  }
                  QSqlQuery detach(destination);
                  static_cast<void>(detach.exec(QStringLiteral("DETACH DATABASE preserved")));
                  if (
                    destinationReady
                    && !execResetSql(
                      destination, QStringLiteral("PRAGMA journal_mode = DELETE"), errorMessage))
                  {
                    destinationReady = false;
                  }
                  destination.close();
                  prepared = destinationReady;
                }
              }
            }
          }
        }
      }
      source.close();
    }
  }
  QSqlDatabase::removeDatabase(destinationConnectionName);
  QSqlDatabase::removeDatabase(sourceConnectionName);

#ifdef Q_OS_WIN
  if (prepared)
  {
    // Both handles were taken before SQLite opened the paths. Now that the SQL handles are closed,
    // refresh their metadata and carry the identities into the publish step. Once these leases are
    // released the publisher has to refuse a swapped path, or it would move a different live
    // database to the recovery path.
    const auto sourceCurrent = dedup::refreshPhysicalFileHandle(*sourceLease);
    const auto replacementCurrent = dedup::refreshPhysicalFileHandle(*replacementLease);
    if (
      !sourceCurrent || sourceCurrent->linkCount != 1U || !replacementCurrent
      || replacementCurrent->linkCount != 1U)
    {
      prepared = false;
      if (errorMessage != nullptr)
      {
        *errorMessage = QStringLiteral(
          "The scan-cache reset artifacts could not be identity-refreshed before publication; "
          "the reset was not published.");
      }
    }
    else
    {
      sourcePublicationIdentity = *sourceCurrent;
      replacementPublicationIdentity = *replacementCurrent;
    }
  }
#endif

  if (!prepared)
  {
#ifdef Q_OS_WIN
    if (
      !removeResetSidecarsIdentityBound(replacementPath, *resetParentLease, errorMessage)
      || !removeCreatedReplacement())
    {
      if (errorMessage != nullptr && errorMessage->isEmpty())
      {
        *errorMessage = QStringLiteral(
                          "The incomplete scan-cache reset replacement was retained because "
                          "identity-bound cleanup was ambiguous.");
      }
      return false;
    }
    releaseResetLease(*sourceLease);
    releaseResetLease(*resetParentLease);
#else
    static_cast<void>(QFile::remove(replacementPath));
    static_cast<void>(removeResetSidecars(replacementPath));
#endif
    if (
      trashRecoveryIncomplete || !databaseFileIsDamaged(absolutePath)
      || !replaceDamagedDatabase(absolutePath, &resetResult.damagedDatabasePath, errorMessage))
    {
      return false;
    }
    if (errorMessage != nullptr)
    {
      errorMessage->clear();
    }
    resetResult.removedScanCacheBytes = 0;
    resetResult.resetPerformed = true;
    if (result != nullptr)
    {
      *result = resetResult;
    }
    return true;
  }
#ifndef Q_OS_WIN
  if (!validateResetDatabaseFile(replacementPath, true, errorMessage))
  {
    static_cast<void>(QFile::remove(replacementPath));
    return false;
  }
  if (!removeResetSidecars(absolutePath))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("Failed to remove closed SQLite reset sidecars.");
    }
    return false;
  }
#else
  if (
    !removeResetSidecarsIdentityBound(absolutePath, *resetParentLease, errorMessage)
    || !removeResetSidecarsIdentityBound(replacementPath, *resetParentLease, errorMessage))
  {
    return false;
  }
  releaseResetLease(*sourceLease);
  releaseResetLease(*replacementLease);
  replacementLease.reset();
  releaseResetLease(*resetParentLease);
#endif
  if (!publishResetDatabaseAtomically(
        absolutePath,
        replacementPath,
        backupPath,
        errorMessage,
#ifdef Q_OS_WIN
        &*sourcePublicationIdentity,
        &*replacementPublicationIdentity,
        &publishedDatabaseIdentity,
        &publishedBackupIdentity
#else
        nullptr,
        nullptr
#endif
        ))
  {
    return false;
  }
  if (!validateAndFinalizePublishedReset(
        absolutePath,
        errorMessage,
#ifdef Q_OS_WIN
        &publishedDatabaseIdentity,
        &publishedBackupIdentity
#else
        nullptr,
        nullptr
#endif
        ))
  {
    return false;
  }

  resetResult.resetPerformed = true;
  if (result != nullptr)
  {
    *result = resetResult;
  }
  return true;
}

bool DatabaseManager::finalizeResetDatabaseBackupAtPath(
  const QString& databasePath,
  QString* errorMessage,
  const dedup::PhysicalFileIdentity* expectedPublishedIdentity,
  const dedup::PhysicalFileIdentity* expectedBackupIdentity)
{
#ifndef Q_OS_WIN
  Q_UNUSED(expectedPublishedIdentity);
  Q_UNUSED(expectedBackupIdentity);
#endif
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  const QString absolutePath = QFileInfo(databasePath).absoluteFilePath();
  const QString backupPath = absolutePath + kScanCacheResetBackupSuffix;
  if (absolutePath.isEmpty())
  {
    return false;
  }
  if (!QFileInfo::exists(backupPath))
  {
    if (expectedBackupIdentity != nullptr && errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
        "The reset rollback copy disappeared before post-publication validation completed.");
      return false;
    }
    return true;
  }
#ifdef Q_OS_WIN
  if (expectedPublishedIdentity == nullptr || expectedBackupIdentity == nullptr)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
        "The reset rollback copy was retained because its published and backup identities were "
        "not both available for cleanup.");
    }
    return false;
  }
#endif

  QString mainValidationError;
  if (!validateResetDatabaseFileAtExpectedIdentity(
        absolutePath, true, expectedPublishedIdentity, &mainValidationError))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = mainValidationError.isEmpty()
                        ? QStringLiteral(
                            "The published scan cache could not be reopened before rollback "
                            "cleanup.")
                        : mainValidationError;
    }
    return false;
  }

  // The new main is already validated. Deleting the rollback file needs its physical identity but
  // no integrity scan of discarded data.
#ifdef Q_OS_WIN
  dedup::PhysicalFileIdentity backupIdentity;
  {
    const auto backupBefore = dedup::inspectPhysicalFile(
      std::filesystem::path(backupPath.toStdWString()),
      {},
      dedup::FileContentLeaseMode::NoDeleteSharing);
    if (!backupBefore || backupBefore->identity.linkCount != 1U)
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = QStringLiteral(
          "The reset rollback copy could not be identity-bound for cleanup.");
      }
      return false;
    }
    if (
      expectedBackupIdentity != nullptr
      && !dedup::samePhysicalFile(*expectedBackupIdentity, backupBefore->identity))
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = QStringLiteral(
          "The reset rollback copy was replaced before identity-authorized cleanup.");
      }
      return false;
    }
    const auto backupAfter = dedup::inspectPhysicalFile(
      std::filesystem::path(backupPath.toStdWString()),
      {},
      dedup::FileContentLeaseMode::NoDeleteSharing);
    if (
      !backupAfter || !dedup::sameContentSnapshot(backupBefore->identity, backupAfter->identity)
      || (expectedBackupIdentity != nullptr
          && !dedup::samePhysicalFile(*expectedBackupIdentity, backupAfter->identity)))
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = QStringLiteral(
          "The reset rollback copy changed while it was being validated; cleanup was deferred.");
      }
      return false;
    }
    backupIdentity = backupAfter->identity;
  }
  if (!removeResetArtifactIdentityBound(backupPath, backupIdentity, errorMessage))
  {
    return false;
  }
#else
  if (!removeResetDatabaseAndSidecars(backupPath, errorMessage))
  {
    return false;
  }
#endif

  if (QFileInfo::exists(backupPath))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
        "The reset rollback copy remained visible after identity-bound cleanup.");
    }
    return false;
  }
  return true;
}

bool DatabaseManager::restoreResetDatabaseBackupAtPath(
  const QString& databasePath,
  QString* errorMessage,
  const dedup::PhysicalFileIdentity* expectedPublishedIdentity,
  const dedup::PhysicalFileIdentity* expectedBackupIdentity)
{
#ifndef Q_OS_WIN
  Q_UNUSED(expectedPublishedIdentity);
  Q_UNUSED(expectedBackupIdentity);
#endif
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  const QString absolutePath = QFileInfo(databasePath).absoluteFilePath();
  const QString backupPath = absolutePath + kScanCacheResetBackupSuffix;
  if (absolutePath.isEmpty())
  {
    return false;
  }
  if (!QFileInfo::exists(backupPath))
  {
    if (expectedBackupIdentity != nullptr && errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
        "The reset rollback copy disappeared before it could be restored.");
      return false;
    }
    return true;
  }

  QString backupValidationError;
  if (!validateResetDatabaseFileAtExpectedIdentity(
        backupPath, false, expectedBackupIdentity, &backupValidationError))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = backupValidationError.isEmpty()
                        ? QStringLiteral("The reset rollback copy failed integrity validation.")
                        : backupValidationError;
    }
    return false;
  }

#ifdef Q_OS_WIN
  dedup::PhysicalFileIdentity backupIdentity;
  {
    const auto backupBefore = dedup::inspectPhysicalFile(
      std::filesystem::path(backupPath.toStdWString()),
      {},
      dedup::FileContentLeaseMode::NoDeleteSharing);
    if (!backupBefore || backupBefore->identity.linkCount != 1U)
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = QStringLiteral(
          "The reset rollback copy could not be identity-bound for restoration.");
      }
      return false;
    }
    if (
      expectedBackupIdentity != nullptr
      && !dedup::samePhysicalFile(*expectedBackupIdentity, backupBefore->identity))
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = QStringLiteral(
          "The reset rollback copy was replaced before identity-authorized restoration.");
      }
      return false;
    }
    const auto backupAfter = dedup::inspectPhysicalFile(
      std::filesystem::path(backupPath.toStdWString()),
      {},
      dedup::FileContentLeaseMode::NoDeleteSharing);
    if (
      !backupAfter || !dedup::sameContentSnapshot(backupBefore->identity, backupAfter->identity)
      || (expectedBackupIdentity != nullptr
          && !dedup::samePhysicalFile(*expectedBackupIdentity, backupAfter->identity)))
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = QStringLiteral(
          "The reset rollback copy changed while it was being validated; restoration was refused.");
      }
      return false;
    }
    backupIdentity = backupAfter->identity;
  }
  if (QFileInfo::exists(absolutePath))
  {
    dedup::PhysicalFileIdentity currentIdentity;
    {
      const auto current = dedup::inspectPhysicalFile(
        std::filesystem::path(absolutePath.toStdWString()),
        {},
        dedup::FileContentLeaseMode::NoDeleteSharing);
      if (!current || current->identity.linkCount != 1U)
      {
        if (errorMessage != nullptr)
        {
          *errorMessage = QStringLiteral(
            "The published scan cache could not be identity-bound for rollback.");
        }
        return false;
      }
      if (
        expectedPublishedIdentity != nullptr
        && !dedup::samePhysicalFile(*expectedPublishedIdentity, current->identity))
      {
        if (errorMessage != nullptr)
        {
          *errorMessage = QStringLiteral(
            "The published scan cache was replaced before identity-authorized rollback; the "
            "unrelated current database was preserved.");
        }
        return false;
      }
      if (expectedPublishedIdentity == nullptr)
      {
        QString currentValidationError;
        if (validateResetDatabaseFile(absolutePath, false, &currentValidationError))
        {
          if (errorMessage != nullptr)
          {
            *errorMessage = QStringLiteral(
              "Refusing to roll back over a valid current scan cache without its publication "
              "identity.");
          }
          return false;
        }
      }
      currentIdentity = current->identity;
    }
    if (!removeResetArtifactIdentityBound(absolutePath, currentIdentity, errorMessage))
    {
      return false;
    }
  }
  if (!installValidatedResetDatabase(
        absolutePath, backupPath, errorMessage, &backupIdentity))
  {
    return false;
  }
#else
  if (QFileInfo::exists(absolutePath))
  {
    if (expectedPublishedIdentity == nullptr)
    {
      QString currentValidationError;
      if (validateResetDatabaseFile(absolutePath, false, &currentValidationError))
      {
        if (errorMessage != nullptr)
        {
          *errorMessage = QStringLiteral(
            "Refusing to roll back over a valid current scan cache without its publication "
            "identity.");
        }
        return false;
      }
    }
    if (!removeResetDatabaseAndSidecars(absolutePath, errorMessage))
    {
      return false;
    }
  }
  if (!QFile::rename(backupPath, absolutePath))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
        "The validated reset rollback copy could not be restored as the main database.");
    }
    return false;
  }
#endif

  if (QFileInfo::exists(backupPath)
      || !validateResetDatabaseFile(absolutePath, false, errorMessage))
  {
    if (errorMessage != nullptr && errorMessage->isEmpty())
    {
      *errorMessage = QStringLiteral(
        "The reset rollback copy was not restored to a validated main database.");
    }
    return false;
  }
  return true;
}

DatabaseManager::CompactResult DatabaseManager::compactScanCacheAtPath(
  const QString& databasePath,
  const CleanResetConfirmation confirmation,
  const qint64 operatingReserveBytes)
{
  CompactResult result;
  if (confirmation != CleanResetConfirmation::Confirmed)
  {
    result.errorMessage = QStringLiteral("Storage optimization was not explicitly confirmed.");
    return result;
  }

  const QString absolutePath = QFileInfo(databasePath).absoluteFilePath();
  if (absolutePath.isEmpty() || !QFileInfo(absolutePath).isFile())
  {
    result.errorMessage = QStringLiteral("The scan-cache database does not exist.");
    return result;
  }
  dedup::PhysicalFileIdentity recoveredMainIdentity;
  dedup::PhysicalFileIdentity recoveredBackupIdentity;
  bool recoveredPublication = false;
  if (!recoverInterruptedScanCacheReset(
        absolutePath,
        &result.errorMessage,
        &recoveredMainIdentity,
        &recoveredBackupIdentity,
        &recoveredPublication))
  {
    return result;
  }

  const QString replacementPath = absolutePath + kScanCacheResetNewSuffix;
  const QString backupPath = absolutePath + kScanCacheResetBackupSuffix;
  if (QFileInfo::exists(backupPath)
      && !finalizeResetDatabaseBackupAtPath(
        absolutePath,
        &result.errorMessage,
        recoveredPublication ? &recoveredMainIdentity : nullptr,
        recoveredPublication ? &recoveredBackupIdentity : nullptr))
  {
    return result;
  }
  if (QFileInfo::exists(replacementPath) || QFileInfo::exists(backupPath))
  {
    result.errorMessage = QStringLiteral(
      "A previous cache replacement artifact remains; recovery must finish first.");
    return result;
  }

  result.sourceBytes = databaseFootprintBytesAtPath(absolutePath);
  const QString connectionName =
    QStringLiteral("db_compact_source_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  bool vacuumProducedReplacement = false;
  bool replacementOwnedByThisOperation = false;
#ifdef Q_OS_WIN
  std::optional<dedup::PhysicalFileIdentity> sourceContentSnapshot;
  std::optional<dedup::PhysicalFileIdentity> replacementContentSnapshot;
  dedup::PhysicalFileIdentity publishedDatabaseIdentity;
  dedup::PhysicalFileIdentity publishedBackupIdentity;
  // Bind the source before SQLite resolves the path. QSQLITE cannot adopt the handle, so hold the
  // no-delete-sharing lease (with its ancestor handles) for the whole VACUUM INTO. Otherwise a path
  // swap could make SQLite read one file while the check afterwards looks at another.
  std::optional<dedup::InspectedFile> sourceLease;
  auto retainedSource = dedup::inspectPhysicalFile(
    std::filesystem::path(absolutePath.toStdWString()),
    {},
    dedup::FileContentLeaseMode::NoDeleteSharing);
  if (!retainedSource || retainedSource->identity.linkCount != 1U)
  {
    result.errorMessage = QStringLiteral(
      "The source database could not be identity-bound before SQLite opened it.");
    return result;
  }
  sourceLease.emplace(std::move(*retainedSource));
  const auto releaseSourceLease = [&]() {
    if (sourceLease.has_value())
    {
      sourceLease->handle.reset();
      sourceLease->ancestorHandles.clear();
      sourceLease->ancestorIdentities.clear();
      sourceLease.reset();
    }
  };
#endif
  {
    QSqlDatabase source = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
    source.setDatabaseName(absolutePath);
    if (!source.open())
    {
      result.errorMessage = source.lastError().isValid()
                              ? source.lastError().text()
                              : QStringLiteral("The scan cache could not be opened for optimization.");
    }
    else if (!dedup::enableAndVerifyForeignKeys(source, &result.errorMessage))
    {
      source.close();
    }
    else
    {
      QSqlQuery setup(source);
      bool setupReady = setup.exec(QStringLiteral("PRAGMA busy_timeout = 5000"));
      if (setupReady)
      {
        setupReady = setup.exec(QStringLiteral("PRAGMA foreign_keys = ON"));
      }
      if (!setupReady)
      {
        result.errorMessage = setup.lastError().isValid()
                                ? setup.lastError().text()
                                : QStringLiteral("SQLite optimization setup failed.");
      }

      qint64 schemaVersion = 0;
      qint64 pageSize = 0;
      qint64 pageCount = 0;
      qint64 freelistCount = 0;
      auto scalar = [&](const QString& sql, qint64* value) {
        QSqlQuery query(source);
        if (!query.exec(sql) || !query.next())
        {
          result.errorMessage = query.lastError().isValid()
                                  ? query.lastError().text()
                                  : QStringLiteral("SQLite optimization metadata is unavailable.");
          return false;
        }
        *value = query.value(0).toLongLong();
        return true;
      };

      bool ready = setupReady && scalar(QStringLiteral("PRAGMA user_version"), &schemaVersion)
                   && schemaVersion == dedup::kCurrentDatabaseSchemaVersion
                   && scalar(QStringLiteral("PRAGMA page_size"), &pageSize)
                   && scalar(QStringLiteral("PRAGMA page_count"), &pageCount)
                   && scalar(QStringLiteral("PRAGMA freelist_count"), &freelistCount);
      if (result.errorMessage.isEmpty()
          && schemaVersion != dedup::kCurrentDatabaseSchemaVersion)
      {
        result.errorMessage = QStringLiteral(
          "Optimize storage requires the current scan-cache schema (expected v%1, found v%2).")
                                .arg(dedup::kCurrentDatabaseSchemaVersion)
                                .arg(schemaVersion);
      }
      if (ready)
      {
        QString tableError;
        if (tableExists(
              source, QStringLiteral("main"), QStringLiteral("trash_operations"), &tableError))
        {
          QSqlQuery activeTrash(source);
          ready = activeTrash.exec(QStringLiteral(
                    "SELECT COUNT(*) FROM trash_operations WHERE finished_at_ms IS NULL"))
                  && activeTrash.next() && activeTrash.value(0).toLongLong() == 0;
          if (!ready)
          {
            result.errorMessage = activeTrash.lastError().isValid()
                                    ? activeTrash.lastError().text()
                                    : QStringLiteral(
                                        "Trash recovery is incomplete; finish it before optimizing storage.");
          }
        }
        else if (!tableError.isEmpty())
        {
          ready = false;
          result.errorMessage = tableError;
        }
      }
      if (ready)
      {
        const WalCheckpointResult checkpoint = checkpointWalAtSafeBoundaryImpl(source, 0);
        ready = checkpoint.errorMessage.isEmpty() && !checkpoint.busy
                && checkpoint.blocker.isEmpty();
        if (!ready)
        {
          result.errorMessage = !checkpoint.errorMessage.isEmpty()
                                  ? checkpoint.errorMessage
                                  : checkpoint.blocker;
        }
      }
      if (ready)
      {
        constexpr qint64 kSchemaAllowance = 16LL * 1024LL * 1024LL;
        const qint64 livePages = qMax<qint64>(1, pageCount - qMax<qint64>(0, freelistCount));
        qint64 estimatedOutputBytes = std::numeric_limits<qint64>::max();
        if (pageSize > 0 && livePages <= (std::numeric_limits<qint64>::max() - kSchemaAllowance) / pageSize)
        {
          estimatedOutputBytes = livePages * pageSize + kSchemaAllowance;
        }
        const qint64 reserve = qMax<qint64>(0, operatingReserveBytes);
        result.requiredFreeBytes =
          estimatedOutputBytes <= std::numeric_limits<qint64>::max() - reserve
            ? estimatedOutputBytes + reserve
            : std::numeric_limits<qint64>::max();

        QStorageInfo storage(QFileInfo(absolutePath).absolutePath());
        storage.refresh();
        if (storage.isValid() && storage.isReady())
        {
          result.availableFreeBytes = qMax<qint64>(0, storage.bytesAvailable());
        }
        if (
          result.availableFreeBytes < 0
          || result.availableFreeBytes < result.requiredFreeBytes)
        {
          ready = false;
          result.errorMessage = result.availableFreeBytes < 0
                                  ? QStringLiteral(
                                      "Available space on the cache volume could not be measured.")
                                  : QStringLiteral(
                                      "Optimize storage requires %1 bytes free, but only %2 bytes are available; "
                                      "the requested operating reserve is preserved.")
                                      .arg(result.requiredFreeBytes)
                                      .arg(result.availableFreeBytes);
        }
      }
      if (ready)
      {
        // On a WAL database the assignment writes the header page even when the mode stays the
        // same. The checkpoint on close would then change the file after the snapshot below.
        QSqlQuery mode(source);
        const bool incremental = mode.exec(QStringLiteral("PRAGMA auto_vacuum"))
                                 && mode.next() && mode.value(0).toInt() == 2;
        mode.finish();
        if (!incremental && !mode.exec(QStringLiteral("PRAGMA auto_vacuum = INCREMENTAL")))
        {
          ready = false;
          result.errorMessage = mode.lastError().isValid()
                                  ? mode.lastError().text()
                                  : QStringLiteral("Incremental auto-vacuum could not be enabled.");
        }
      }
#ifdef Q_OS_WIN
      if (ready)
      {
        // Snapshot the source through the handle bound before SQLite opened it. Publishing checks
        // it again after SQLite closes, so the compacted copy cannot silently replace newer bytes
        // from another writer.
        const auto sourceBeforeVacuum = dedup::refreshPhysicalFileHandle(*sourceLease);
        if (!sourceBeforeVacuum || sourceBeforeVacuum->linkCount != 1U)
        {
          ready = false;
          result.errorMessage = QStringLiteral(
            "The source database could not be content-bound before VACUUM INTO.");
        }
        else
        {
          sourceContentSnapshot = *sourceBeforeVacuum;
        }
      }
#endif
      if (ready)
      {
        QSqlQuery vacuum(source);
        if (!vacuum.prepare(QStringLiteral("VACUUM INTO ?")))
        {
          result.errorMessage = vacuum.lastError().text();
        }
        else
        {
          vacuum.bindValue(0, replacementPath);
          if (vacuum.exec())
          {
            vacuumProducedReplacement = true;
            replacementOwnedByThisOperation = true;
          }
          else
          {
            result.errorMessage = vacuum.lastError().isValid()
                                    ? vacuum.lastError().text()
                                    : QStringLiteral("SQLite VACUUM INTO failed.");
          }
        }
      }
      source.close();
    }
  }
  QSqlDatabase::removeDatabase(connectionName);

  if (vacuumProducedReplacement)
  {
    const QString cleanupConnName =
      QStringLiteral("db_compact_orphan_dirs_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
    QString orphanCleanupError;
    {
      QSqlDatabase rep = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), cleanupConnName);
      rep.setDatabaseName(replacementPath);
      if (rep.open())
      {
        QSqlQuery hasOrphans(rep);
        if (
          hasOrphans.exec(QStringLiteral(
            "SELECT 1 FROM file_directories AS d "
            "WHERE NOT EXISTS (SELECT 1 FROM files WHERE dir_id = d.dir_id) "
            "AND NOT EXISTS (SELECT 1 FROM scan_publish_files WHERE dir_id = d.dir_id) "
            "AND NOT EXISTS (SELECT 1 FROM scan_stage_files WHERE dir_id = d.dir_id) "
            "LIMIT 1"))
          && hasOrphans.next())
        {
          hasOrphans.finish();
          QSqlQuery del(rep);
          if (
            !rep.transaction()
            || !del.exec(QStringLiteral(
              "DELETE FROM file_directories "
              "WHERE NOT EXISTS (SELECT 1 FROM files WHERE dir_id = file_directories.dir_id) "
              "AND NOT EXISTS (SELECT 1 FROM scan_publish_files WHERE dir_id = file_directories.dir_id) "
              "AND NOT EXISTS (SELECT 1 FROM scan_stage_files WHERE dir_id = file_directories.dir_id)"))
            || !rep.commit() || !del.exec(QStringLiteral("VACUUM")))
          {
            orphanCleanupError = del.lastError().isValid() ? del.lastError().text() : rep.lastError().text();
          }
        }
        rep.close();
      }
      else
      {
        orphanCleanupError = rep.lastError().text();
      }
    }
    QSqlDatabase::removeDatabase(cleanupConnName);
    if (!orphanCleanupError.isEmpty())
    {
      vacuumProducedReplacement = false;
      result.errorMessage = orphanCleanupError;
    }
  }

#ifdef Q_OS_WIN
  if (vacuumProducedReplacement)
  {
    // Bind the new replacement before deciding on cleanup. The ownership flag only says VACUUM INTO
    // succeeded. It does not allow deleting a later file with the same path.
    const auto replacementAfterVacuum = dedup::inspectPhysicalFile(
      std::filesystem::path(replacementPath.toStdWString()),
      {},
      dedup::FileContentLeaseMode::NoDeleteSharing);
    if (!replacementAfterVacuum || replacementAfterVacuum->identity.linkCount != 1U)
    {
      vacuumProducedReplacement = false;
      replacementOwnedByThisOperation = false;
      result.errorMessage = QStringLiteral(
        "The compacted replacement could not be identity-bound after VACUUM INTO; it was "
        "retained for safe recovery.");
    }
    else
    {
      replacementContentSnapshot = replacementAfterVacuum->identity;
    }
  }
  if (vacuumProducedReplacement && sourceContentSnapshot.has_value())
  {
    // The source connection is already closed. If the identity or content changed, keep the source
    // and discard the replacement below. Read the bound handle, because the path could lead to a
    // new object.
    const auto sourceAfterVacuum = dedup::refreshPhysicalFileHandle(*sourceLease);
    if (
      !sourceAfterVacuum
      || !dedup::sameContentSnapshot(*sourceContentSnapshot, *sourceAfterVacuum))
    {
      vacuumProducedReplacement = false;
      result.errorMessage = QStringLiteral(
        "The source database changed during optimization; the compacted replacement was "
        "discarded and the source remains authoritative.");
    }
  }
#endif

  const auto discardReplacement = [&]() {
    // When VACUUM INTO fails, the file at this path may belong to another process. Delete it only
    // if our VACUUM INTO succeeded.
    if (!replacementOwnedByThisOperation || !QFileInfo::exists(replacementPath))
    {
      return true;
    }
    QString cleanupError;
    const bool cleaned =
#ifdef Q_OS_WIN
      replacementContentSnapshot.has_value()
      && removeResetArtifactIdentityBound(
        replacementPath, *replacementContentSnapshot, &cleanupError);
#else
      removeResetDatabaseAndSidecars(replacementPath, &cleanupError);
#endif
    if (cleaned)
    {
      return true;
    }
    if (!cleanupError.isEmpty())
    {
      if (!result.errorMessage.isEmpty())
      {
        result.errorMessage += u' ';
      }
      result.errorMessage += QStringLiteral(
        "The unpublished compacted database was retained because safe cleanup failed: %1")
                               .arg(cleanupError);
    }
    return false;
  };

  if (!vacuumProducedReplacement)
  {
    static_cast<void>(discardReplacement());
    return result;
  }
  QString validationError;
  if (!validateResetDatabaseFile(replacementPath, true, &validationError))
  {
    result.errorMessage = validationError.isEmpty()
                            ? QStringLiteral("The compacted database failed validation.")
                            : validationError;
    static_cast<void>(discardReplacement());
    return result;
  }
  QString autoVacuumError;
  if (!validateIncrementalAutoVacuumMode(replacementPath, &autoVacuumError))
  {
    result.errorMessage = autoVacuumError.isEmpty()
                            ? QStringLiteral(
                                "The compacted replacement did not establish incremental "
                                "auto-vacuum.")
                            : autoVacuumError;
    static_cast<void>(discardReplacement());
    return result;
  }
#ifdef Q_OS_WIN
  // The source lease covered the SQLite open and VACUUM INTO. Release it before the publisher takes
  // its own leases.
  releaseSourceLease();
#endif
  if (!publishResetDatabaseAtomically(
        absolutePath,
        replacementPath,
        backupPath,
        &result.errorMessage,
#ifdef Q_OS_WIN
        sourceContentSnapshot.has_value() ? &*sourceContentSnapshot : nullptr,
        replacementContentSnapshot.has_value() ? &*replacementContentSnapshot : nullptr,
        &publishedDatabaseIdentity,
        &publishedBackupIdentity
#else
        nullptr,
        nullptr
#endif
        ))
  {
    return result;
  }
  if (!validateAndFinalizePublishedReset(
        absolutePath,
        &result.errorMessage,
#ifdef Q_OS_WIN
        &publishedDatabaseIdentity,
        &publishedBackupIdentity
#else
        nullptr,
        nullptr
#endif
        ))
  {
    return result;
  }

  result.compactedBytes = databaseFootprintBytesAtPath(absolutePath);
  result.reclaimedBytes = qMax<qint64>(0, result.sourceBytes - result.compactedBytes);
  result.compacted = true;
  return result;
}

QString DatabaseManager::databasePath() const
{
  return m_databasePath;
}

QString DatabaseManager::defaultDatabasePath() const
{
  return m_defaultDatabasePath;
}

QString DatabaseManager::databaseStorageManifestPath() const
{
  return m_databaseStorageManifestPath;
}

qint64 DatabaseManager::databaseFootprintBytes() const
{
  return dedup::DatabaseStorageManifest::databaseFootprintBytes(m_databasePath);
}

dedup::SchemaMaintenanceStatus DatabaseManager::schemaMaintenanceStatus() const
{
  return m_schemaMaintenanceStatus;
}

bool DatabaseManager::hasCompletedScanRuns() const
{
  QSqlQuery query(m_db);
  if (!query.prepare(QStringLiteral("SELECT 1 FROM scan_runs WHERE finished_ms > 0 LIMIT 1")))
  {
    return false;
  }
  return query.exec() && query.next();
}

QByteArray DatabaseManager::resultsLineage() const
{
  const auto state = dedup::readResultsRevisionState(m_db);
  return state ? state->lineage : QByteArray();
}

bool DatabaseManager::hasPartialResults() const
{
  return hasPartialResultsFromDatabase(m_db);
}

bool DatabaseManager::hasPartialResultsFromDatabase(const QSqlDatabase& db)
{
  // files.discovery_session_id has no index, so the query below visits every finished-run row
  // before it can return false. The two marker tables are tiny, so answer the common "nothing
  // partial" case from them.
  QSqlQuery markers(db);
  if (
    markers.prepare(partialResultMarkersSql())
    && markers.exec() && markers.next() && markers.value(0).toInt() == 0)
  {
    return false;
  }
  markers.finish();
  QSqlQuery query(db);
  if (!query.prepare(QStringLiteral(
        "SELECT 1 FROM files "
        "INNER JOIN scan_runs ON scan_runs.id = files.last_seen_run "
        "WHERE scan_runs.finished_ms > 0 AND ("
        "(files.discovery_session_id > 0 AND files.discovery_session_id IN ("
        "SELECT id FROM scan_discovery_sessions WHERE coverage_state = 0)) OR "
        "(files.discovery_session_id = 0 AND scan_runs.is_partial = 1)) LIMIT 1")))
  {
    return false;
  }
  return query.exec() && query.next();
}
