#include "DatabaseRelocationService.h"

#include "DatabaseSchema.h"
#include "FileIdentityQt.h"
#include "TrashJournal.h"

#include <QtCore/QCryptographicHash>
#include <QtCore/QDateTime>
#include <QtCore/QByteArray>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QScopeGuard>
#include <QtCore/QStorageInfo>
#include <QtCore/QUuid>
#include <QtSql/QSqlDatabase>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <limits>

#ifdef Q_OS_WIN
#include <QtCore/qt_windows.h>
#endif

namespace dedup {
namespace {

using Service = DatabaseRelocationService;

constexpr auto kTemporaryMarker = ".relocation-";

const QStringList kRequiredCurrentTables{
  QStringLiteral("scan_runs"),
  QStringLiteral("scan_volume_journals"),
  QStringLiteral("file_directories"),
  QStringLiteral("files"),
  QStringLiteral("scan_publish_files"),
  QStringLiteral("scan_stage_files"),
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
  QStringLiteral("scan_change_queue"),
  QStringLiteral("cache_validation_sweeps"),
  QStringLiteral("cache_validation_findings"),
  QStringLiteral("cache_validation_requeue"),
  QStringLiteral("cache_validation_runs"),
  QStringLiteral("cache_validation_run_scopes"),
  QStringLiteral("trash_journal_metadata"),
  QStringLiteral("trash_operations"),
  QStringLiteral("trash_items"),
};

const QStringList kCountedTables{
  QStringLiteral("scan_runs"),
  QStringLiteral("file_directories"),
  QStringLiteral("files"),
  QStringLiteral("scan_discovery_sessions"),
  QStringLiteral("scan_directory_completion_queue"),
  QStringLiteral("scan_directory_issues"),
  QStringLiteral("cache_validation_sweeps"),
  QStringLiteral("cache_validation_findings"),
  QStringLiteral("cache_validation_requeue"),
  QStringLiteral("cache_validation_runs"),
  QStringLiteral("cache_validation_run_scopes"),
  QStringLiteral("trash_operations"),
  QStringLiteral("trash_items"),
};

const QStringList kRequiredInitializedTables{
  QStringLiteral("scan_runs"),
  QStringLiteral("file_directories"),
  QStringLiteral("files"),
  QStringLiteral("trash_journal_metadata"),
  QStringLiteral("trash_operations"),
  QStringLiteral("trash_items"),
};

bool isCancelled(const std::atomic_bool* token)
{
  return token != nullptr && token->load(std::memory_order_acquire);
}

constexpr qsizetype kSqliteHeaderBytes = 100;

quint32 bigEndian32(const char* bytes)
{
  return (static_cast<quint32>(static_cast<unsigned char>(bytes[0])) << 24U)
         | (static_cast<quint32>(static_cast<unsigned char>(bytes[1])) << 16U)
         | (static_cast<quint32>(static_cast<unsigned char>(bytes[2])) << 8U)
         | static_cast<quint32>(static_cast<unsigned char>(bytes[3]));
}

quint16 bigEndian16(const char* bytes)
{
  return static_cast<quint16>(
    (static_cast<quint16>(static_cast<unsigned char>(bytes[0])) << 8U)
    | static_cast<quint16>(static_cast<unsigned char>(bytes[1])));
}

void setError(QString* output, const QString& message);

std::expected<Service::DatabaseSizeInfo, QString> boundedDatabaseSize(const QString& path)
{
  const QFileInfo file(path);
  if (!file.exists() || !file.isFile() || file.isSymLink())
  {
    return std::unexpected(QStringLiteral("The database is not a regular non-link file."));
  }
  const qint64 fileBytes = file.size();
  if (fileBytes < 0 || fileBytes > Service::kMaximumDatabaseBytes)
  {
    return std::unexpected(
      QStringLiteral("The database exceeds the %1-byte relocation limit.")
        .arg(Service::kMaximumDatabaseBytes));
  }

  QFile input(file.absoluteFilePath());
  if (!input.open(QIODevice::ReadOnly))
  {
    return std::unexpected(
      QStringLiteral("The database header could not be read: %1").arg(input.errorString()));
  }
  const QByteArray header = input.read(kSqliteHeaderBytes);
  if (header.size() < kSqliteHeaderBytes)
  {
    return std::unexpected(QStringLiteral("The database header is truncated."));
  }
  if (header.left(16) != QByteArrayLiteral("SQLite format 3\0"))
  {
    return std::unexpected(QStringLiteral("The database is not a SQLite 3 database."));
  }
  qint64 pageSize = bigEndian16(header.constData() + 16);
  if (pageSize == 1)
  {
    pageSize = 65536;
  }
  if (pageSize < 512 || pageSize > 65536 || (pageSize & (pageSize - 1)) != 0)
  {
    return std::unexpected(QStringLiteral("The database advertises an invalid SQLite page size."));
  }
  const qint64 pageCount = bigEndian32(header.constData() + 28);
  if (pageCount < 1 || pageCount > Service::kMaximumDatabasePages)
  {
    return std::unexpected(
      QStringLiteral("The database exceeds the %1-page relocation limit.")
        .arg(Service::kMaximumDatabasePages));
  }
  if (pageCount > Service::kMaximumDatabaseBytes / pageSize)
  {
    return std::unexpected(
      QStringLiteral("The database exceeds the %1-byte logical relocation limit.")
        .arg(Service::kMaximumDatabaseBytes));
  }
  const qint64 logicalBytes = pageCount * pageSize;
  return Service::DatabaseSizeInfo{fileBytes, pageCount, pageSize, logicalBytes};
}

std::expected<Service::DatabaseSizeInfo, QString> boundedDatabaseSizeFromLease(
  InspectedFile& lease, QByteArray* outHeader = nullptr)
{
  const auto current = refreshPhysicalFileHandle(lease);
  if (!current)
  {
    return std::unexpected(QStringLiteral("The retained relocation temporary identity changed."));
  }
  const qint64 fileBytes = static_cast<qint64>(current->sizeBytes);
  if (fileBytes < 0 || fileBytes > Service::kMaximumDatabaseBytes)
  {
    return std::unexpected(
      QStringLiteral("The database exceeds the %1-byte relocation limit.")
        .arg(Service::kMaximumDatabaseBytes));
  }
  if (!rewindPhysicalFileHandle(lease))
  {
    return std::unexpected(QStringLiteral("The retained database header could not be read."));
  }
  QByteArray header(kSqliteHeaderBytes, Qt::Uninitialized);
  qsizetype received = 0;
  while (received < kSqliteHeaderBytes)
  {
    const auto read = readPhysicalFileHandle(
      lease,
      std::span<std::byte>(reinterpret_cast<std::byte*>(header.data() + received),
                           static_cast<std::size_t>(kSqliteHeaderBytes - received)));
    if (!read || *read == 0U)
    {
      return std::unexpected(QStringLiteral("The database header is truncated."));
    }
    received += static_cast<qsizetype>(*read);
  }
  if (header.left(16) != QByteArrayLiteral("SQLite format 3\0"))
  {
    return std::unexpected(QStringLiteral("The database is not a SQLite 3 database."));
  }
  qint64 pageSize = bigEndian16(header.constData() + 16);
  if (pageSize == 1)
  {
    pageSize = 65536;
  }
  if (pageSize < 512 || pageSize > 65536 || (pageSize & (pageSize - 1)) != 0)
  {
    return std::unexpected(QStringLiteral("The database advertises an invalid SQLite page size."));
  }
  const qint64 pageCount = bigEndian32(header.constData() + 28);
  if (pageCount < 1 || pageCount > Service::kMaximumDatabasePages)
  {
    return std::unexpected(
      QStringLiteral("The database exceeds the %1-page relocation limit.")
        .arg(Service::kMaximumDatabasePages));
  }
  if (pageCount > Service::kMaximumDatabaseBytes / pageSize)
  {
    return std::unexpected(
      QStringLiteral("The database exceeds the %1-byte logical relocation limit.")
        .arg(Service::kMaximumDatabaseBytes));
  }
  if (outHeader != nullptr)
  {
    *outHeader = std::move(header);
  }
  return Service::DatabaseSizeInfo{fileBytes, pageCount, pageSize, pageCount * pageSize};
}

bool sqliteHeaderIsDeleteJournalMode(const QByteArray& header)
{
  return header.size() >= kSqliteHeaderBytes
         && static_cast<unsigned char>(header.at(18)) == 1U
         && static_cast<unsigned char>(header.at(19)) == 1U;
}

std::expected<QByteArray, QString> hashHeldFile(InspectedFile& lease)
{
  const auto before = refreshPhysicalFileHandle(lease);
  if (!before)
  {
    return std::unexpected(QStringLiteral("The retained relocation temporary could not be snapshotted before hashing."));
  }
  if (!rewindPhysicalFileHandle(lease))
  {
    return std::unexpected(QStringLiteral("The retained relocation temporary could not be read."));
  }
  QCryptographicHash hash(QCryptographicHash::Sha256);
  QByteArray buffer(4 * 1024 * 1024, Qt::Uninitialized);
  for (;;)
  {
    const auto read = readPhysicalFileHandle(
      lease,
      std::span<std::byte>(reinterpret_cast<std::byte*>(buffer.data()),
                           static_cast<std::size_t>(buffer.size())));
    if (!read)
    {
      return std::unexpected(QStringLiteral("The retained relocation temporary could not be hashed."));
    }
    if (*read == 0U)
    {
      break;
    }
    hash.addData(QByteArray::fromRawData(buffer.constData(), static_cast<qsizetype>(*read)));
  }
  const auto current = refreshPhysicalFileHandle(lease);
  if (!current)
  {
    return std::unexpected(QStringLiteral("The relocation temporary changed while it was hashed."));
  }
  if (!sameContentSnapshot(*before, *current))
  {
    return std::unexpected(QStringLiteral("The relocation temporary content snapshot changed while it was hashed."));
  }
  return hash.result();
}

bool flushHeldFile(InspectedFile& lease, QString* errorMessage)
{
#ifdef Q_OS_WIN
  if (!lease.handle.valid())
  {
    setError(errorMessage, QStringLiteral("The retained relocation temporary has no flushable handle."));
    return false;
  }
  const auto before = refreshPhysicalFileHandle(lease);
  if (!before)
  {
    setError(errorMessage, QStringLiteral("The retained relocation temporary changed before durable flush."));
    return false;
  }
  lease.identity = *before;
  const HANDLE handle = reinterpret_cast<HANDLE>(lease.handle.get());
  if (handle == nullptr || FlushFileBuffers(handle) == FALSE)
  {
    setError(
      errorMessage,
      QStringLiteral("Failed to durably flush the retained relocation temporary (%1).")
        .arg(GetLastError()));
    return false;
  }
  const auto after = refreshPhysicalFileHandle(lease);
  if (!after || !sameContentSnapshot(*before, *after))
  {
    setError(errorMessage, QStringLiteral("The relocation temporary changed during durable flush."));
    return false;
  }
  return true;
#else
  static_cast<void>(lease);
  static_cast<void>(errorMessage);
  return false;
#endif
}

bool enforceDatabaseByteBudget(const QString& path, QString* errorMessage)
{
  const QFileInfo file(path);
  if (!file.exists() || !file.isFile() || file.isSymLink())
  {
    return true;
  }
  const qint64 fileBytes = file.size();
  if (fileBytes < 0 || fileBytes > Service::kMaximumDatabaseBytes)
  {
    setError(
      errorMessage,
      QStringLiteral("The database exceeds the %1-byte relocation limit.")
        .arg(Service::kMaximumDatabaseBytes));
    return false;
  }
  QFile input(file.absoluteFilePath());
  if (!input.open(QIODevice::ReadOnly))
  {
    // The full validator will report the authoritative open failure.  Keep
    // the cheap inspection fail-closed only for an oversized file.
    return true;
  }
  const QByteArray header = input.read(kSqliteHeaderBytes);
  if (header.size() < kSqliteHeaderBytes || header.left(16) != QByteArrayLiteral("SQLite format 3\0"))
  {
    return true;
  }
  qint64 pageSize = bigEndian16(header.constData() + 16);
  if (pageSize == 1)
  {
    pageSize = 65536;
  }
  if (pageSize < 512 || pageSize > 65536 || (pageSize & (pageSize - 1)) != 0)
  {
    setError(errorMessage, QStringLiteral("The database advertises an invalid SQLite page size."));
    return false;
  }
  const qint64 pageCount = bigEndian32(header.constData() + 28);
  if (pageCount < 1 || pageCount > Service::kMaximumDatabasePages)
  {
    setError(
      errorMessage,
      QStringLiteral("The database exceeds the %1-page relocation limit.")
        .arg(Service::kMaximumDatabasePages));
    return false;
  }
  if (pageCount > Service::kMaximumDatabaseBytes / pageSize)
  {
    setError(
      errorMessage,
      QStringLiteral("The database exceeds the %1-byte logical relocation limit.")
        .arg(Service::kMaximumDatabaseBytes));
    return false;
  }
  return true;
}

void setError(QString* output, const QString& message)
{
  if (output != nullptr)
  {
    *output = message;
  }
}

QString normalizedAbsolutePath(const QString& path)
{
  return QDir::cleanPath(QFileInfo(path).absoluteFilePath());
}

bool pathsEqual(const QString& left, const QString& right)
{
#ifdef Q_OS_WIN
  return normalizedAbsolutePath(left).compare(normalizedAbsolutePath(right), Qt::CaseInsensitive)
         == 0;
#else
  return normalizedAbsolutePath(left) == normalizedAbsolutePath(right);
#endif
}

bool directoryPathsEqual(const QString& left, const QString& right)
{
  return pathsEqual(QFileInfo(left).absoluteFilePath(), QFileInfo(right).absoluteFilePath());
}

QString incompleteRelocationArtifact(const QString& databasePath)
{
  const QFileInfo destination(databasePath);
  const QDir parent(destination.absolutePath());
  const QStringList patterns{
    destination.fileName() + QStringLiteral(".relocation-*.tmp"),
    destination.fileName() + QStringLiteral(".relocating-*"),
  };
  const QFileInfoList artifacts =
    parent.entryInfoList(patterns, QDir::Files | QDir::Hidden | QDir::System, QDir::Name);
  return artifacts.isEmpty() ? QString() : artifacts.first().absoluteFilePath();
}

QString nativeApiPath(const QString& path)
{
#ifdef Q_OS_WIN
  QString native = QDir::toNativeSeparators(normalizedAbsolutePath(path));
  if (native.startsWith(QStringLiteral("\\\\?\\"), Qt::CaseInsensitive) || native.size() < 248)
  {
    return native;
  }
  if (native.startsWith(QStringLiteral("\\\\")))
  {
    return QStringLiteral("\\\\?\\UNC\\") + native.sliced(2);
  }
  return QStringLiteral("\\\\?\\") + native;
#else
  return normalizedAbsolutePath(path);
#endif
}

Service::DestinationVolume defaultVolumeProbe(const QString& directory)
{
  Service::DestinationVolume result;
  const QStorageInfo storage(directory);
  result.valid = storage.isValid();
  result.ready = storage.isReady();
  result.readOnly = storage.isReadOnly();
  result.bytesAvailable = storage.bytesAvailable();
  result.rootPath = storage.rootPath();
  result.fileSystem = QString::fromLatin1(storage.fileSystemType()).trimmed();
  if (!result.valid || !result.ready)
  {
    result.errorMessage = QStringLiteral("The destination volume is unavailable.");
    return result;
  }

#ifdef Q_OS_WIN
  const QString nativeRoot = QDir::toNativeSeparators(result.rootPath);
  const UINT driveType = GetDriveTypeW(reinterpret_cast<LPCWSTR>(nativeRoot.utf16()));
  result.localFixed = driveType == DRIVE_FIXED;
#else
  result.localFixed = !storage.isRemote();
#endif
  return result;
}

bool defaultFlushFile(const QString& path, QString* errorMessage);
bool removeIdentityBoundDatabaseAndSidecars(
  const QString& path,
  QString* errorMessage,
  const std::optional<DatabaseStoragePhysicalIdentity>& expectedDatabaseIdentity = std::nullopt);
std::expected<InspectedFile, QString> createTemporaryLease(
  const QString& temporaryPath,
  const QString& destinationPath,
  FileContentLeaseMode leaseMode);
std::expected<DatabaseStoragePhysicalIdentity, QString> storageIdentityFromPhysical(
  const PhysicalFileIdentity& physical, bool directory);

bool defaultWriteProbe(const QString& directory, QString* errorMessage)
{
  const QString path = QDir(directory).filePath(
    QStringLiteral(".dedup-relocation-probe-%1").arg(QUuid::createUuid().toString(QUuid::Id128)));
#ifdef Q_OS_WIN
  const QString native = nativeApiPath(path);
  const HANDLE probe = CreateFileW(
    reinterpret_cast<LPCWSTR>(native.utf16()),
    GENERIC_WRITE | DELETE,
    FILE_SHARE_READ,
    nullptr,
    CREATE_NEW,
    FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_WRITE_THROUGH,
    nullptr);
  if (probe == INVALID_HANDLE_VALUE)
  {
    setError(
      errorMessage,
      QStringLiteral("The destination directory is not writable (Windows error %1).")
        .arg(GetLastError()));
    return false;
  }
  const auto closeProbe = qScopeGuard([&]() { static_cast<void>(CloseHandle(probe)); });
  static constexpr char kProbe[] = "dedup-relocation-probe";
  DWORD written = 0;
  const bool contentWritten =
    WriteFile(probe, kProbe, static_cast<DWORD>(sizeof(kProbe) - 1), &written, nullptr) != FALSE
    && written == sizeof(kProbe) - 1 && FlushFileBuffers(probe) != FALSE;
  FILE_DISPOSITION_INFO disposition{};
  disposition.DeleteFile = TRUE;
  const bool removed = SetFileInformationByHandle(
                         probe,
                         FileDispositionInfo,
                         &disposition,
                         static_cast<DWORD>(sizeof(disposition)))
                       != FALSE;
  if (!contentWritten || !removed)
  {
    setError(
      errorMessage,
      QStringLiteral("The destination write probe failed or could not remove its held identity."));
    return false;
  }
  return true;
#else
  QFile probe(path);
  if (!probe.open(QIODevice::WriteOnly | QIODevice::NewOnly))
  {
    setError(
      errorMessage,
      QStringLiteral("The destination directory is not writable: %1").arg(probe.errorString()));
    return false;
  }
  static constexpr char kProbe[] = "dedup-relocation-probe";
  if (probe.write(kProbe, sizeof(kProbe) - 1) != sizeof(kProbe) - 1 || !probe.flush())
  {
    setError(
      errorMessage,
      QStringLiteral("The destination write probe failed: %1").arg(probe.errorString()));
    probe.close();
    static_cast<void>(QFile::remove(path));
    return false;
  }
  probe.close();
  if (!QFile::remove(path))
  {
    setError(errorMessage, QStringLiteral("The destination write probe could not be removed."));
    return false;
  }
  return true;
#endif
}

bool defaultSqliteWalProbe(const QString& directory, QString* errorMessage)
{
  const QString path = QDir(directory).filePath(
    QStringLiteral(".dedup-relocation-sqlite-probe-%1.sqlite")
      .arg(QUuid::createUuid().toString(QUuid::Id128)));
  const QString firstConnection =
    QStringLiteral("relocation_wal_probe_a_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  const QString secondConnection =
    QStringLiteral("relocation_wal_probe_b_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  bool success = false;
  std::optional<DatabaseStoragePhysicalIdentity> probeIdentity;
#ifdef Q_OS_WIN
  std::optional<InspectedFile> probeLease;
  auto createdProbe = createTemporaryLease(path, path, FileContentLeaseMode::NoDeleteSharing);
  if (!createdProbe)
  {
    setError(
      errorMessage,
      QStringLiteral("The exFAT SQLite WAL probe could not bind its temporary leaf: %1")
        .arg(createdProbe.error()));
    return false;
  }
  probeLease = std::move(*createdProbe);
#endif
  {
    QSqlDatabase first = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), firstConnection);
    first.setDatabaseName(path);
    if (!first.open())
    {
      setError(
        errorMessage,
        QStringLiteral("The exFAT SQLite WAL probe could not open: %1")
          .arg(first.lastError().text()));
    }
    else
    {
      QSqlQuery journal(first);
      QSqlQuery setup(first);
      bool ready = journal.exec(QStringLiteral("PRAGMA journal_mode=WAL")) && journal.next()
                   && journal.value(0).toString().compare(
                        QStringLiteral("wal"), Qt::CaseInsensitive)
                        == 0;
      journal.finish();
      ready = ready && setup.exec(QStringLiteral("PRAGMA synchronous=FULL"))
              && setup.exec(QStringLiteral("CREATE TABLE probe(value INTEGER NOT NULL)"));
      setup.finish();
      if (ready)
      {
        QSqlQuery checkpoint(first);
        ready = checkpoint.exec(QStringLiteral("PRAGMA wal_checkpoint(PASSIVE)"))
                && checkpoint.next();
        checkpoint.finish();
      }
      if (!ready)
      {
        setError(
          errorMessage,
          QStringLiteral("The exFAT volume failed the SQLite WAL/write-lock probe: %1")
            .arg(setup.lastError().text()));
      }
      if (ready)
      {
        QSqlDatabase second =
          QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), secondConnection);
        second.setConnectOptions(QStringLiteral("QSQLITE_BUSY_TIMEOUT=0"));
        second.setDatabaseName(path);
        ready = second.open();
        if (ready)
        {
          QSqlQuery reader(second);
          ready = reader.exec(QStringLiteral("SELECT COUNT(*) FROM probe")) && reader.next()
                  && reader.value(0).toLongLong() == 0;
          reader.finish();
          ready = ready && setup.exec(QStringLiteral("BEGIN IMMEDIATE"))
                  && setup.exec(QStringLiteral("INSERT INTO probe(value) VALUES(1)"))
                  && reader.exec(QStringLiteral("SELECT COUNT(*) FROM probe")) && reader.next()
                  && reader.value(0).toLongLong() == 0;
          reader.finish();
          if (!ready)
          {
            setError(
              errorMessage,
              QStringLiteral("The exFAT volume failed concurrent SQLite WAL reads: %1")
                .arg(reader.lastError().text()));
          }
        }
        else
        {
          setError(
            errorMessage,
            QStringLiteral("The exFAT volume failed concurrent SQLite locking: %1")
              .arg(second.lastError().text()));
        }
        second.close();
      }
      if (ready)
      {
        ready = setup.exec(QStringLiteral("COMMIT"))
                && setup.exec(QStringLiteral("PRAGMA wal_checkpoint(TRUNCATE)"));
        if (!ready)
        {
          setError(
            errorMessage,
            QStringLiteral("The exFAT volume failed SQLite commit/checkpoint: %1")
              .arg(setup.lastError().text()));
        }
      }
      first.close();
      success = ready;
    }
  }
  QSqlDatabase::removeDatabase(secondConnection);
  QSqlDatabase::removeDatabase(firstConnection);
#ifdef Q_OS_WIN
  if (probeLease.has_value())
  {
    const auto captured = storageIdentityFromPhysical(probeLease->identity, false);
    if (captured)
    {
      probeIdentity = *captured;
    }
    else if (success)
    {
      setError(
        errorMessage,
        QStringLiteral("The SQLite probe identity could not be retained: %1")
          .arg(captured.error()));
      success = false;
    }
    if (success && !flushHeldFile(*probeLease, errorMessage))
    {
      success = false;
    }
    probeLease.reset();
  }
#else
  if (success)
  {
    auto captured = DatabaseStorageManifest::capturePhysicalIdentity(path, false);
    if (captured)
    {
      probeIdentity = std::move(*captured);
    }
    else
    {
      setError(
        errorMessage,
        QStringLiteral("The SQLite probe identity could not be retained: %1")
          .arg(captured.error()));
      success = false;
    }
  }
  if (success)
  {
    success = defaultFlushFile(path, errorMessage);
  }
#endif
  const bool removed = probeIdentity.has_value()
                         && removeIdentityBoundDatabaseAndSidecars(
                           path, errorMessage, *probeIdentity);
  if (!removed && success)
  {
    setError(
      errorMessage,
      QStringLiteral("The exFAT SQLite WAL probe could not remove its owned temporary files."));
    success = false;
  }
  return success;
}

bool defaultFlushFile(const QString& path, QString* errorMessage)
{
#ifdef Q_OS_WIN
  auto parentLease = inspectPhysicalDirectoryForNamespaceLease(
    nativePath(QFileInfo(path).absolutePath()));
  if (!parentLease)
  {
    setError(
      errorMessage,
      QStringLiteral("Failed to bind the prepared database parent for a durable flush."));
    return false;
  }
  auto inspected = inspectPhysicalFile(
    nativePath(path), {}, FileContentLeaseMode::NoDeleteSharing);
  if (!inspected)
  {
    setError(
      errorMessage,
      QStringLiteral("Failed to bind the prepared database for a durable flush."));
    return false;
  }
  const QString native = nativeApiPath(path);
  const HANDLE handle = CreateFileW(
    reinterpret_cast<LPCWSTR>(native.utf16()),
    GENERIC_WRITE,
    FILE_SHARE_READ | FILE_SHARE_WRITE,
    nullptr,
    OPEN_EXISTING,
    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
    nullptr);
  if (handle == INVALID_HANDLE_VALUE)
  {
    setError(errorMessage, QStringLiteral("Failed to open the prepared database for a durable flush."));
    return false;
  }
  const BOOL flushed = FlushFileBuffers(handle);
  const DWORD flushError = flushed != FALSE ? ERROR_SUCCESS : GetLastError();
  const BOOL closed = CloseHandle(handle);
  if (flushed != FALSE && closed != FALSE)
  {
    auto after = revalidatePhysicalFileHandle(*inspected);
    if (after && sameContentSnapshot(inspected->identity, *after))
    {
      return true;
    }
  }
  setError(
    errorMessage,
    QStringLiteral("Failed to durably flush the prepared database (%1).").arg(flushError));
  return false;
#else
  QFile file(path);
  if (!file.open(QIODevice::ReadWrite) || !file.flush())
  {
    setError(errorMessage, QStringLiteral("Failed to flush the prepared database."));
    return false;
  }
  return true;
#endif
}

bool defaultCopyFile(
  const QString& source,
  const QString& destination,
  const std::atomic_bool* cancellationToken,
  const std::function<void(qint64, qint64, const QString&)>& progress,
  QString* errorMessage,
  std::optional<InspectedFile>* retainedDestinationLease = nullptr,
  QByteArray* copiedSourceDigest = nullptr)
{
  if (isCancelled(cancellationToken))
  {
    setError(errorMessage, QStringLiteral("Database relocation was cancelled."));
    return false;
  }
#ifdef Q_OS_WIN
  auto sourceParentLease = inspectPhysicalDirectoryForNamespaceLease(
    nativePath(QFileInfo(source).absolutePath()));
  if (!sourceParentLease)
  {
    setError(errorMessage, QStringLiteral("Cannot bind the source parent for copying."));
    return false;
  }
  auto destinationParentLease = inspectPhysicalDirectoryForNamespaceLease(
    nativePath(QFileInfo(destination).absolutePath()));
  if (!destinationParentLease)
  {
    setError(errorMessage, QStringLiteral("Cannot bind the destination parent for copying."));
    return false;
  }
  auto sourceLease = inspectPhysicalFile(
    nativePath(source), {}, FileContentLeaseMode::NoWriteOrDeleteSharing);
  if (!sourceLease)
  {
    setError(
      errorMessage,
      QStringLiteral(
        "Cannot acquire a write- and rename-exclusive lease on the source database for copying."));
    return false;
  }
  const PhysicalFileIdentity sourceBefore = sourceLease->identity;
  const QFileInfo destinationInfo(destination);
  const QString destinationLeaf = destinationInfo.fileName();
  if (destinationLeaf.isEmpty())
  {
    setError(errorMessage, QStringLiteral("The relocation temporary path is invalid."));
    return false;
  }
  auto destinationFile = createPhysicalChildForMutation(
    *destinationParentLease, std::filesystem::path(destinationLeaf.toStdWString()));
  if (!destinationFile)
  {
    setError(
      errorMessage,
      QStringLiteral("Cannot create and retain the relocation temporary file relative to its "
                     "authorized parent."));
    return false;
  }
  std::optional<InspectedFile> ownedDestinationLease;
  if (retainedDestinationLease != nullptr)
  {
    *retainedDestinationLease = std::move(*destinationFile);
  }
  else
  {
    ownedDestinationLease = std::move(*destinationFile);
  }
  InspectedFile* destinationHandle = retainedDestinationLease != nullptr
                                      ? &retainedDestinationLease->value()
                                      : &ownedDestinationLease.value();
  if (rewindPhysicalFileHandle(*sourceLease))
  {
    QCryptographicHash sourceHash(QCryptographicHash::Sha256);
    QByteArray buffer(4 * 1024 * 1024, Qt::Uninitialized);
    qint64 copied = 0;
    const qint64 total = static_cast<qint64>(sourceBefore.sizeBytes);
    bool copiedSuccessfully = true;
    while (copiedSuccessfully)
    {
      if (isCancelled(cancellationToken))
      {
        copiedSuccessfully = false;
        setError(errorMessage, QStringLiteral("Database relocation was cancelled."));
        break;
      }
      const auto read = readPhysicalFileHandle(
        *sourceLease, std::span<std::byte>(reinterpret_cast<std::byte*>(buffer.data()),
                                           static_cast<std::size_t>(buffer.size())));
      if (!read)
      {
        copiedSuccessfully = false;
        setError(errorMessage, QStringLiteral("Failed to read the database snapshot handle."));
        break;
      }
      if (*read == 0U)
      {
        break;
      }
      sourceHash.addData(QByteArray::fromRawData(buffer.constData(), static_cast<qsizetype>(*read)));
      DWORD written = 0U;
      if (
        WriteFile(
          reinterpret_cast<HANDLE>(destinationHandle->handle.get()),
          buffer.constData(),
          static_cast<DWORD>(*read),
          &written,
          nullptr)
        == FALSE
        || written != *read)
      {
        copiedSuccessfully = false;
        setError(errorMessage, QStringLiteral("Failed to write the database snapshot handle."));
        break;
      }
      copied += static_cast<qint64>(*read);
      if (progress)
      {
        progress(copied, total, QStringLiteral("Copying database snapshot"));
      }
    }
    if (copiedSuccessfully && FlushFileBuffers(reinterpret_cast<HANDLE>(destinationHandle->handle.get())) == FALSE)
    {
      copiedSuccessfully = false;
      setError(errorMessage, QStringLiteral("Failed to flush the copied database snapshot handle."));
    }
    if (copiedSuccessfully)
    {
      const auto sourceAfter = refreshPhysicalFileHandle(*sourceLease);
      const auto destinationAfter = refreshPhysicalFileHandle(*destinationHandle);
      const auto destinationParentAfter = queryPhysicalFileHandle(*destinationParentLease);
      if (
        !sourceAfter || !sameContentSnapshot(sourceBefore, *sourceAfter)
        || !destinationAfter || !samePhysicalFile(*destinationAfter, destinationHandle->identity)
        || !destinationParentAfter
        || !samePhysicalFile(*destinationParentAfter, destinationParentLease->identity))
      {
        copiedSuccessfully = false;
        setError(
          errorMessage,
          QStringLiteral("The source or relocation temporary changed during the handle-bound "
                         "copy."));
      }
    }
    if (copiedSuccessfully)
    {
      const auto refreshedDestination = refreshPhysicalFileHandle(*destinationHandle);
      if (!refreshedDestination)
      {
        setError(
          errorMessage,
          QStringLiteral("The relocation temporary identity could not be refreshed after copy."));
        return false;
      }
      destinationHandle->identity = *refreshedDestination;
      if (copiedSourceDigest != nullptr)
      {
        *copiedSourceDigest = sourceHash.result();
      }
      return true;
    }
    return false;
  }
  setError(errorMessage, QStringLiteral("Failed to seek the database snapshot handle."));
  return false;
#else
  QFile input(source);
  QFile output(destination);
  if (!input.open(QIODevice::ReadOnly) || !output.open(QIODevice::WriteOnly | QIODevice::NewOnly))
  {
    setError(errorMessage, QStringLiteral("Failed to open the database snapshot copy."));
    return false;
  }
  const qint64 total = input.size();
  qint64 copied = 0;
  QByteArray buffer(4 * 1024 * 1024, Qt::Uninitialized);
  while (!input.atEnd())
  {
    if (isCancelled(cancellationToken))
    {
      output.close();
      static_cast<void>(QFile::remove(destination));
      setError(errorMessage, QStringLiteral("Database relocation was cancelled."));
      return false;
    }
    const qint64 read = input.read(buffer.data(), buffer.size());
    if (read <= 0 || output.write(buffer.constData(), read) != read)
    {
      output.close();
      static_cast<void>(QFile::remove(destination));
      setError(errorMessage, QStringLiteral("Failed while copying the database snapshot."));
      return false;
    }
    copied += read;
    if (progress)
    {
      progress(copied, total, QStringLiteral("Copying database snapshot"));
    }
  }
  if (!output.flush())
  {
    output.close();
    static_cast<void>(QFile::remove(destination));
    setError(errorMessage, QStringLiteral("Failed to flush the copied database snapshot."));
    return false;
  }
  return true;
#endif
}

bool physicalIdentityMatchesStorage(
  const PhysicalFileIdentity& actual, const DatabaseStoragePhysicalIdentity& expected)
{
  constexpr FileAttributes kDirectoryAttribute = 0x00000010U;
  return expected.valid() && actual.volumeSerial == expected.volumeSerial
         && fileIdBytes(actual.fileId) == expected.fileId
         && actual.attributes == expected.attributes && actual.reparseTag == expected.reparseTag
         && ((actual.attributes & kDirectoryAttribute) != 0U) == expected.directory
         && !actual.deletePending;
}

std::expected<DatabaseStoragePhysicalIdentity, QString> storageIdentityFromPhysical(
  const PhysicalFileIdentity& physical, const bool directory)
{
  DatabaseStoragePhysicalIdentity identity;
  identity.volumeSerial = physical.volumeSerial;
  identity.fileId = fileIdBytes(physical.fileId);
  identity.attributes = physical.attributes;
  identity.reparseTag = physical.reparseTag;
  identity.directory = directory;
  if (!identity.valid())
  {
    return std::unexpected(QStringLiteral("The retained relocation identity is incomplete."));
  }
  return identity;
}

bool defaultPublishFile(
  const QString& source,
  const QString& destination,
  const std::optional<DatabaseStoragePhysicalIdentity>& expectedSource,
  QString* errorMessage,
  const PhysicalFileIdentity* expectedPreRenameSnapshot = nullptr,
  std::optional<PhysicalFileIdentity>* outPostRenameIdentity = nullptr)
{
  if (outPostRenameIdentity != nullptr)
  {
    outPostRenameIdentity->reset();
  }
  if (!expectedSource.has_value())
  {
    setError(errorMessage, QStringLiteral("The prepared database identity was not retained."));
    return false;
  }
  if (QFileInfo::exists(destination))
  {
    setError(errorMessage, QStringLiteral("The destination database already exists."));
    return false;
  }
#ifdef Q_OS_WIN
  auto inspected = inspectPhysicalFile(nativePath(source));
  if (!inspected || !physicalIdentityMatchesStorage(inspected->identity, *expectedSource))
  {
    setError(
      errorMessage,
      QStringLiteral("The prepared database changed before publication."));
    return false;
  }
  auto mutation = openPhysicalFileForMutation(nativePath(source), inspected->identity);
  if (!mutation || !physicalIdentityMatchesStorage(mutation->identity, *expectedSource))
  {
    setError(
      errorMessage,
      QStringLiteral("Cannot retain the prepared database identity for publication."));
    return false;
  }
  const auto currentMutationIdentity = refreshPhysicalFileHandle(*mutation);
  if (!currentMutationIdentity)
  {
    setError(errorMessage, QStringLiteral("Cannot refresh the prepared database publication lease."));
    return false;
  }
  const bool matchedPreRename =
    expectedPreRenameSnapshot != nullptr
    && sameContentSnapshot(*currentMutationIdentity, *expectedPreRenameSnapshot)
    && currentMutationIdentity->linkCount == 1
    && !currentMutationIdentity->deletePending;
  mutation->identity = *currentMutationIdentity;
  auto renamed = renamePhysicalFileByHandle(
    std::move(*mutation), nativePath(destination), HandleRenamePolicy::SameVolumeRecovery);
  if (!renamed)
  {
    setError(
      errorMessage,
      QStringLiteral(
        "Failed to publish the prepared database by handle (code %1, operation %2, native %3).")
        .arg(static_cast<int>(renamed.error().code))
        .arg(static_cast<int>(renamed.error().operation))
        .arg(renamed.error().nativeError));
    return false;
  }
  // Keep the handle returned by the rename alive through the final proof. A
  // path reopen could authorize whichever object currently occupies the
  // destination locator rather than the object that was actually renamed.
  const auto finalIdentity = refreshPhysicalFileHandle(*renamed);
  if (
    !finalIdentity
    || !physicalIdentityMatchesStorage(*finalIdentity, *expectedSource)
    || !pathsEqual(
      QString::fromStdWString(finalIdentity->finalNormalizedPath), destination))
  {
    setError(errorMessage, QStringLiteral("The published database identity could not be proven."));
    return false;
  }
  if (
    outPostRenameIdentity != nullptr && matchedPreRename
    && samePhysicalFile(*finalIdentity, *currentMutationIdentity)
    && finalIdentity->sizeBytes == currentMutationIdentity->sizeBytes
    && finalIdentity->linkCount == 1 && !finalIdentity->deletePending
    && finalIdentity->attributes == currentMutationIdentity->attributes
    && finalIdentity->reparseTag == currentMutationIdentity->reparseTag)
  {
    *outPostRenameIdentity = *finalIdentity;
  }
  return true;
#else
  static_cast<void>(expectedPreRenameSnapshot);
  if (!QFile::rename(source, destination))
  {
    setError(errorMessage, QStringLiteral("Failed to publish the prepared database."));
    return false;
  }
  auto destinationFile = inspectPhysicalFile(nativePath(destination));
  if (!destinationFile || !physicalIdentityMatchesStorage(destinationFile->identity, *expectedSource))
  {
    setError(errorMessage, QStringLiteral("The published database identity could not be proven."));
    return false;
  }
  return true;
#endif
}

bool tableExists(
  QSqlDatabase& database, const QString& schema, const QString& table, QString* error)
{
  QSqlQuery query(database);
  if (!query.prepare(
        QStringLiteral("SELECT 1 FROM %1.sqlite_schema WHERE type='table' AND name=? LIMIT 1")
          .arg(schema)))
  {
    setError(error, query.lastError().text());
    return false;
  }
  query.bindValue(0, table);
  if (!query.exec())
  {
    setError(error, query.lastError().text());
    return false;
  }
  return query.next();
}

bool execute(QSqlDatabase& database, const QString& sql, QString* errorMessage)
{
  QSqlQuery query(database);
  if (query.exec(sql))
  {
    return true;
  }
  setError(errorMessage, query.lastError().text());
  return false;
}

bool copyPreservedTable(
  QSqlDatabase& database, const QString& table, const QString& columns, QString* errorMessage)
{
  return execute(
    database,
    QStringLiteral("INSERT INTO main.%1(%2) SELECT %2 FROM preserved.%1").arg(table, columns),
    errorMessage);
}

bool sourceHasSidecars(const QString& source, QString* existingSidecar)
{
  for (const QString& sidecar : Service::sqliteSidecarPaths(source))
  {
    if (QFileInfo::exists(sidecar))
    {
      if (existingSidecar != nullptr)
      {
        *existingSidecar = sidecar;
      }
      return true;
    }
  }
  return false;
}

std::optional<Service::VerifiedFileSnapshot> captureVerifiedFileSnapshot(
  const QString& path,
  const DatabaseStoragePhysicalIdentity& expectedStorageIdentity,
  const bool trashJournalSchemaReady,
  InspectedFile* existingLease = nullptr,
  PhysicalFileIdentity* outLiveIdentity = nullptr)
{
  if (!expectedStorageIdentity.valid() || sourceHasSidecars(path, nullptr))
  {
    return std::nullopt;
  }
#ifdef Q_OS_WIN
  std::optional<InspectedFile> ownedLease;
  InspectedFile* lease = existingLease;
  if (lease == nullptr)
  {
    auto inspected =
      inspectPhysicalFile(nativePath(path), {}, FileContentLeaseMode::NoWriteOrDeleteSharing);
    if (!inspected)
    {
      return std::nullopt;
    }
    ownedLease.emplace(std::move(*inspected));
    lease = &*ownedLease;
  }
  const auto before = refreshPhysicalFileHandle(*lease);
  if (
    !before || !physicalIdentityMatchesStorage(*before, expectedStorageIdentity)
    || before->linkCount != 1 || before->deletePending)
  {
    return std::nullopt;
  }
  QByteArray header;
  if (!boundedDatabaseSizeFromLease(*lease, &header))
  {
    return std::nullopt;
  }
  const auto after = refreshPhysicalFileHandle(*lease);
  if (!after || !sameContentSnapshot(*before, *after))
  {
    return std::nullopt;
  }
  if (outLiveIdentity != nullptr)
  {
    *outLiveIdentity = *before;
  }
  Service::VerifiedFileSnapshot snapshot;
  snapshot.physicalIdentity = expectedStorageIdentity;
  snapshot.sizeBytes = static_cast<qint64>(before->sizeBytes);
  snapshot.changeTime100ns = before->changeTime;
  snapshot.linkCount = before->linkCount;
  snapshot.deleteJournalMode = sqliteHeaderIsDeleteJournalMode(header);
  snapshot.trashJournalSchemaReady = trashJournalSchemaReady;
  snapshot.sqliteHeader = std::move(header);
  return snapshot;
#else
  static_cast<void>(trashJournalSchemaReady);
  static_cast<void>(existingLease);
  static_cast<void>(outLiveIdentity);
  return std::nullopt;
#endif
}

bool verifiedFileSnapshotMatchesLive(
  const QString& path,
  const Service::VerifiedFileSnapshot& expected,
  PhysicalFileIdentity* outLiveIdentity = nullptr)
{
  if (
    !expected.physicalIdentity.valid() || expected.linkCount != 1
    || expected.sqliteHeader.size() != kSqliteHeaderBytes)
  {
    return false;
  }
  PhysicalFileIdentity liveIdentity;
  const auto live = captureVerifiedFileSnapshot(
    path, expected.physicalIdentity, expected.trashJournalSchemaReady, nullptr, &liveIdentity);
  if (
    !live.has_value() || live->sizeBytes != expected.sizeBytes
    || live->changeTime100ns != expected.changeTime100ns
    || live->linkCount != expected.linkCount
    || live->deleteJournalMode != expected.deleteJournalMode
    || live->sqliteHeader != expected.sqliteHeader)
  {
    return false;
  }
  if (outLiveIdentity != nullptr)
  {
    *outLiveIdentity = std::move(liveIdentity);
  }
  return true;
}

bool readOnlyTrashJournalSchemaReady(QSqlDatabase& database)
{
  QSqlQuery metadata(database);
  if (
    !metadata.exec(QStringLiteral(
      "SELECT COUNT(*), MIN(schema_version), MAX(schema_version) "
      "FROM main.trash_journal_metadata WHERE singleton = 1"))
    || !metadata.next() || metadata.value(0).toLongLong() != 1
    || metadata.value(1).toInt() != TrashJournal::schemaVersion()
    || metadata.value(2).toInt() != TrashJournal::schemaVersion())
  {
    return false;
  }
  metadata.finish();
  QSqlQuery indexes(database);
  if (
    !indexes.exec(QStringLiteral(
      "SELECT COUNT(*) FROM main.sqlite_schema WHERE type='index' AND name IN "
      "('idx_trash_operations_incomplete','idx_trash_items_operation_state')"))
    || !indexes.next() || indexes.value(0).toLongLong() != 2)
  {
    return false;
  }
  return true;
}

bool removeIdentityBoundDatabaseAndSidecars(
  const QString& path,
  QString* errorMessage,
  const std::optional<DatabaseStoragePhysicalIdentity>& expectedDatabaseIdentity)
{
#ifdef Q_OS_WIN
  const QFileInfo rootInfo(path);
  auto parentLease = inspectPhysicalDirectoryForNamespaceLease(
    nativePath(rootInfo.absolutePath()));
  if (!parentLease)
  {
    setError(
      errorMessage,
      QStringLiteral("Cannot retain the cleanup parent namespace for '%1'.").arg(path));
    return false;
  }
  const auto removeIdentityBound = [&](const QString& candidate, const bool databaseLeaf) {
    if (!QFileInfo::exists(candidate))
    {
      return true;
    }
    const QFileInfo candidateInfo(candidate);
    if (!pathsEqual(candidateInfo.absolutePath(), rootInfo.absolutePath()))
    {
      setError(
        errorMessage,
        QStringLiteral("Refusing cleanup outside the authorized relocation parent: '%1'.")
          .arg(candidate));
      return false;
    }
    const QString leaf = candidateInfo.fileName();
    auto inspected = inspectPhysicalChildForRead(
      *parentLease,
      std::filesystem::path(leaf.toStdWString()),
      {},
      FileContentLeaseMode::NoDeleteSharing);
    if (!inspected)
    {
      if (!QFileInfo::exists(candidate))
      {
        return true;
      }
      setError(errorMessage, QStringLiteral("Cannot bind '%1' for identity-authorized cleanup.").arg(candidate));
      return false;
    }
    if (
      databaseLeaf && expectedDatabaseIdentity.has_value()
      && !physicalIdentityMatchesStorage(inspected->identity, *expectedDatabaseIdentity))
    {
      setError(
        errorMessage,
        QStringLiteral("The cleanup database '%1' is not the manifest-authorized object.")
          .arg(candidate));
      return false;
    }
    const PhysicalFileIdentity inspectedIdentity = inspected->identity;
    inspected = InspectedFile{};
    auto mutation = inspectPhysicalChildForMutation(
      *parentLease,
      std::filesystem::path(leaf.toStdWString()),
      inspectedIdentity);
    if (!mutation)
    {
      setError(
        errorMessage,
        QStringLiteral("The cleanup target '%1' changed before removal.").arg(candidate));
      return false;
    }
    FILE_DISPOSITION_INFO disposition{};
    disposition.DeleteFile = TRUE;
    const HANDLE handle = reinterpret_cast<HANDLE>(mutation->handle.get());
    if (
      handle == nullptr
      || SetFileInformationByHandle(
           handle, FileDispositionInfo, &disposition, static_cast<DWORD>(sizeof(disposition)))
           == FALSE)
    {
      setError(errorMessage, QStringLiteral("Failed to remove '%1'.").arg(candidate));
      return false;
    }
    return true;
  };

  bool success = true;
  bool databaseLeaf = true;
  for (const QString& candidate : QStringList{path} + Service::sqliteSidecarPaths(path))
  {
    if (!removeIdentityBound(candidate, databaseLeaf))
    {
      success = false;
    }
    databaseLeaf = false;
  }
  return success;
#else
  const auto removeIdentityBound = [&](const QString& candidate, const bool databaseLeaf) {
    if (!QFileInfo::exists(candidate))
    {
      return true;
    }
    auto inspected = inspectPhysicalFile(nativePath(candidate));
    if (!inspected)
    {
      if (!QFileInfo::exists(candidate))
      {
        return true;
      }
      setError(errorMessage, QStringLiteral("Cannot bind '%1' for cleanup.").arg(candidate));
      return false;
    }
    if (
      databaseLeaf && expectedDatabaseIdentity.has_value()
      && !physicalIdentityMatchesStorage(inspected->identity, *expectedDatabaseIdentity))
    {
      setError(
        errorMessage,
        QStringLiteral("The cleanup database '%1' is not the manifest-authorized object.")
          .arg(candidate));
      return false;
    }
    auto mutation = openPhysicalFileForMutation(nativePath(candidate), inspected->identity);
    if (!mutation)
    {
      setError(
        errorMessage,
        QStringLiteral("The cleanup target '%1' changed before removal.").arg(candidate));
      return false;
    }
#ifdef Q_OS_WIN
    FILE_DISPOSITION_INFO disposition{};
    disposition.DeleteFile = TRUE;
    const HANDLE handle = reinterpret_cast<HANDLE>(mutation->handle.get());
    if (
      handle == nullptr
      || SetFileInformationByHandle(
           handle, FileDispositionInfo, &disposition, static_cast<DWORD>(sizeof(disposition)))
           == FALSE)
    {
      setError(errorMessage, QStringLiteral("Failed to remove '%1'.").arg(candidate));
      return false;
    }
    return true;
#else
    auto current = revalidatePhysicalFileHandle(*mutation);
    if (!current || !samePhysicalFile(*current, inspected->identity) || !QFile::remove(candidate))
    {
      setError(errorMessage, QStringLiteral("Failed to remove '%1'.").arg(candidate));
      return false;
    }
    return true;
#endif
  };

  bool success = true;
  bool databaseLeaf = true;
  for (const QString& candidate : QStringList{path} + Service::sqliteSidecarPaths(path))
  {
    if (!removeIdentityBound(candidate, databaseLeaf))
    {
      success = false;
    }
    databaseLeaf = false;
  }
  return success;
#endif
}

void cleanupPreparedTemporary(
  Service::PreparedRelocation& result,
  const std::optional<DatabaseStoragePhysicalIdentity>& expectedIdentity = std::nullopt)
{
  if (result.temporaryDatabasePath.isEmpty())
  {
    return;
  }
  if (!expectedIdentity.has_value())
  {
    result.errorMessage +=
      QStringLiteral(
        " Manual recovery is required; the relocation temporary was retained at '%1' because "
        "its cleanup identity could not be proven.")
        .arg(result.temporaryDatabasePath);
    return;
  }
  QString cleanupError;
  if (removeIdentityBoundDatabaseAndSidecars(
        result.temporaryDatabasePath, &cleanupError, expectedIdentity))
  {
    result.temporaryDatabasePath.clear();
    return;
  }
  const QString detail = cleanupError.isEmpty()
                           ? QStringLiteral("the cleanup result was ambiguous")
                           : cleanupError;
  result.errorMessage +=
    QStringLiteral(" Manual recovery is required; the relocation temporary was retained at "
                   "'%1' (%2).")
      .arg(result.temporaryDatabasePath, detail);
}

QString uniqueTemporaryPath(const QString& destinationPath)
{
  return destinationPath + QString::fromLatin1(kTemporaryMarker)
         + QUuid::createUuid().toString(QUuid::Id128);
}

std::expected<InspectedFile, QString> bindTemporaryLease(
  const QString& temporaryPath,
  const QString& destinationPath,
  const FileContentLeaseMode leaseMode = FileContentLeaseMode::NoWriteOrDeleteSharing)
{
  auto destinationParentLease = inspectPhysicalDirectoryForNamespaceLease(
    nativePath(QFileInfo(destinationPath).absolutePath()));
  if (!destinationParentLease)
  {
    return std::unexpected(
      QStringLiteral("Cannot retain the destination parent while binding the relocation "
                     "temporary file."));
  }
  const QString temporaryLeaf = QFileInfo(temporaryPath).fileName();
  if (temporaryLeaf.isEmpty())
  {
    return std::unexpected(QStringLiteral("The relocation temporary path has no leaf name."));
  }
  auto openedTemporary = inspectPhysicalChildForRead(
    *destinationParentLease,
    std::filesystem::path(temporaryLeaf.toStdWString()),
    {},
    leaseMode);
  if (!openedTemporary)
  {
    return std::unexpected(
      QStringLiteral("Cannot retain the relocation temporary against replacement before "
                     "validation."));
  }
  return std::move(*openedTemporary);
}

std::expected<InspectedFile, QString> createTemporaryLease(
  const QString& temporaryPath,
  const QString& destinationPath,
  const FileContentLeaseMode leaseMode)
{
  auto destinationParentLease = inspectPhysicalDirectoryForNamespaceLease(
    nativePath(QFileInfo(destinationPath).absolutePath()));
  if (!destinationParentLease)
  {
    return std::unexpected(
      QStringLiteral("Cannot retain the destination parent while creating the relocation "
                     "temporary file."));
  }
  const QString temporaryLeaf = QFileInfo(temporaryPath).fileName();
  if (temporaryLeaf.isEmpty())
  {
    return std::unexpected(QStringLiteral("The relocation temporary path has no leaf name."));
  }
  auto createdTemporary = createPhysicalChildForMutation(
    *destinationParentLease,
    std::filesystem::path(temporaryLeaf.toStdWString()),
    leaseMode);
  if (!createdTemporary)
  {
    return std::unexpected(
      QStringLiteral("Cannot create the relocation temporary relative to its authorized "
                     "destination parent."));
  }
  return std::move(*createdTemporary);
}

bool verifySourceUnchanged(
  const QFileInfo& before, const QString& sourcePath, QString* errorMessage)
{
  const QFileInfo after(sourcePath);
  if (
    !after.exists() || !after.isFile() || after.isSymLink() || before.size() != after.size()
    || before.lastModified() != after.lastModified())
  {
    setError(
      errorMessage,
      QStringLiteral(
        "The source database changed while the snapshot was prepared; the destination was "
        "discarded."));
    return false;
  }
  return true;
}

bool captureRelocationIdentities(
  Service::PreparedRelocation* result, QString* errorMessage)
{
  auto sourceIdentity =
    DatabaseStorageManifest::capturePhysicalIdentity(result->sourceDatabasePath, false);
  if (!sourceIdentity)
  {
    setError(
      errorMessage,
      QStringLiteral("Cannot bind the source database identity: %1").arg(sourceIdentity.error()));
    return false;
  }
  auto sourceParent = DatabaseStorageManifest::capturePhysicalIdentity(
    QFileInfo(result->sourceDatabasePath).absolutePath(), true);
  if (!sourceParent)
  {
    setError(
      errorMessage,
      QStringLiteral("Cannot bind the source parent identity: %1").arg(sourceParent.error()));
    return false;
  }
  auto destinationParent = DatabaseStorageManifest::capturePhysicalIdentity(
    QFileInfo(result->destinationDatabasePath).absolutePath(), true);
  if (!destinationParent)
  {
    setError(
      errorMessage,
      QStringLiteral("Cannot bind the destination parent identity: %1")
        .arg(destinationParent.error()));
    return false;
  }
  result->sourceDatabaseIdentity = std::move(*sourceIdentity);
  result->sourceParentIdentity = std::move(*sourceParent);
  result->destinationParentIdentity = std::move(*destinationParent);
  return true;
}

bool validateRelocationIdentity(
  const QString& path,
  const bool directory,
  const std::optional<DatabaseStoragePhysicalIdentity>& expected,
  const QString& role,
  QString* errorMessage)
{
  if (!expected.has_value())
  {
    setError(errorMessage, QStringLiteral("The %1 identity was not retained.").arg(role));
    return false;
  }
  auto valid = DatabaseStorageManifest::validatePhysicalIdentity(path, directory, *expected);
  if (!valid)
  {
    setError(
      errorMessage,
      QStringLiteral("The %1 changed during relocation at '%2': %3")
        .arg(role, path, valid.error()));
    return false;
  }
  return true;
}

bool validateRelocationInputs(
  const Service::PreparedRelocation& prepared, QString* errorMessage)
{
  return validateRelocationIdentity(
           prepared.sourceDatabasePath,
           false,
           prepared.sourceDatabaseIdentity,
           QStringLiteral("source database"),
           errorMessage)
         && validateRelocationIdentity(
           QFileInfo(prepared.sourceDatabasePath).absolutePath(),
           true,
           prepared.sourceParentIdentity,
           QStringLiteral("source parent directory"),
           errorMessage)
         && validateRelocationIdentity(
           QFileInfo(prepared.destinationDatabasePath).absolutePath(),
           true,
           prepared.destinationParentIdentity,
           QStringLiteral("destination parent directory"),
           errorMessage);
}

bool validateSourceForFreshCopy(QSqlDatabase& source, QString* errorMessage)
{
  QSqlQuery version(source);
  if (
    !version.exec(QStringLiteral("PRAGMA user_version")) || !version.next()
    || version.value(0).toInt() != kCurrentDatabaseSchemaVersion)
  {
    setError(
      errorMessage, QStringLiteral("The source database schema is uninitialized or unsupported."));
    return false;
  }
  const QStringList requiredTables{
    QStringLiteral("trash_journal_metadata"),
    QStringLiteral("trash_operations"),
    QStringLiteral("trash_items")};
  for (const QString& table : requiredTables)
  {
    QString tableError;
    if (!tableExists(source, QStringLiteral("main"), table, &tableError))
    {
      setError(
        errorMessage,
        tableError.isEmpty()
          ? QStringLiteral("The source database is missing required table '%1'.").arg(table)
          : tableError);
      return false;
    }
  }
  QSqlQuery metadata(source);
  if (
    !metadata.exec(QStringLiteral(
      "SELECT singleton,schema_version FROM trash_journal_metadata ORDER BY singleton"))
    || !metadata.next() || metadata.value(0).toInt() != 1
    || metadata.value(1).toInt() != TrashJournal::schemaVersion() || metadata.next())
  {
    setError(errorMessage, QStringLiteral("The source Trash journal metadata is invalid."));
    return false;
  }
  QSqlQuery active(source);
  if (
    !active.exec(
      QStringLiteral("SELECT COUNT(*) FROM trash_operations WHERE finished_at_ms IS NULL"))
    || !active.next())
  {
    setError(errorMessage, active.lastError().text());
    return false;
  }
  if (active.value(0).toLongLong() != 0)
  {
    setError(
      errorMessage,
      QStringLiteral(
        "Trash recovery is incomplete; finish recovery before creating a fresh scan index."));
    return false;
  }
  return true;
}

bool prepareFreshDatabase(
  const Service::PrepareRequest& request, const QString& temporaryPath, QString* errorMessage)
{
  const QString sourceConnection =
    QStringLiteral("relocation_source_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  const QString destinationConnection =
    QStringLiteral("relocation_destination_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  bool success = false;
  {
    QSqlDatabase source = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), sourceConnection);
    source.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
    source.setDatabaseName(request.destination.sourceDatabasePath);
    if (!source.open())
    {
      setError(errorMessage, source.lastError().text());
    }
    else if (!dedup::enableAndVerifyForeignKeys(source, errorMessage))
    {
    }
    else if (!validateSourceForFreshCopy(source, errorMessage))
    {
    }
    else
    {
      QSqlDatabase destination =
        QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), destinationConnection);
      destination.setDatabaseName(temporaryPath);
      if (!destination.open())
      {
        setError(errorMessage, destination.lastError().text());
      }
      else
      {
        bool ready = dedup::enableAndVerifyForeignKeys(destination, errorMessage)
                     && initializeEmptyDatabaseSchema(destination, errorMessage);
        if (ready)
        {
          const auto journal = TrashJournal::ensureSchema(destination);
          if (!journal)
          {
            ready = false;
            setError(
              errorMessage,
              QStringLiteral("Failed to initialize the destination Trash journal: %1")
                .arg(journal.error().message));
          }
        }
        if (ready && isCancelled(request.cancellationToken))
        {
          ready = false;
          setError(errorMessage, QStringLiteral("Database relocation was cancelled."));
        }
        if (ready)
        {
          QSqlQuery attach(destination);
          ready = attach.prepare(QStringLiteral("ATTACH DATABASE ? AS preserved"));
          if (ready)
          {
            attach.bindValue(0, request.destination.sourceDatabasePath);
            ready = attach.exec();
          }
          if (!ready)
          {
            setError(errorMessage, attach.lastError().text());
          }
        }
        if (ready && !destination.transaction())
        {
          ready = false;
          setError(errorMessage, destination.lastError().text());
        }
        if (ready)
        {
          ready =
            execute(destination, QStringLiteral("DELETE FROM main.trash_items"), errorMessage)
            && execute(
              destination, QStringLiteral("DELETE FROM main.trash_operations"), errorMessage)
            && execute(
              destination, QStringLiteral("DELETE FROM main.trash_journal_metadata"), errorMessage);
        }

        struct CopySpec
        {
          QString table;
          QString columns;
          bool optional = false;
        };
        QList<CopySpec> specifications;
        specifications.append(
          {QStringLiteral("trash_journal_metadata"), QStringLiteral("singleton,schema_version")});
        specifications.append(
          {QStringLiteral("trash_operations"),
           QStringLiteral("operation_id,state,created_at_ms,updated_at_ms,finished_at_ms,error")});
        specifications.append(
          {QStringLiteral("trash_items"),
           QStringLiteral(
             "item_id,operation_id,ordinal,state,original_path,staged_path,path_key,volume_serial,"
             "file_id,expected_sha256,error,created_at_ms,updated_at_ms")});
        qint64 copiedTables = 0;
        for (const CopySpec& specification : specifications)
        {
          if (!ready)
          {
            break;
          }
          if (isCancelled(request.cancellationToken))
          {
            ready = false;
            setError(errorMessage, QStringLiteral("Database relocation was cancelled."));
            break;
          }
          QString existsError;
          const bool exists = tableExists(
            destination, QStringLiteral("preserved"), specification.table, &existsError);
          if (!exists && !existsError.isEmpty())
          {
            ready = false;
            setError(errorMessage, existsError);
            break;
          }
          if (!exists && specification.optional)
          {
            ++copiedTables;
            continue;
          }
          if (!exists)
          {
            ready = false;
            setError(
              errorMessage,
              QStringLiteral("The source database is missing required table '%1'.")
                .arg(specification.table));
            break;
          }
          ready = copyPreservedTable(
            destination, specification.table, specification.columns, errorMessage);
          ++copiedTables;
          if (ready && request.progressCallback)
          {
            request.progressCallback(
              copiedTables, specifications.size(), QStringLiteral("Preserving Trash journal"));
          }
        }
        if (ready)
        {
          if (!destination.commit())
          {
            ready = false;
            setError(errorMessage, destination.lastError().text());
          }
        }
        else
        {
          static_cast<void>(destination.rollback());
        }
        QSqlQuery detach(destination);
        static_cast<void>(detach.exec(QStringLiteral("DETACH DATABASE preserved")));
        if (
          ready
          && (!execute(destination, QStringLiteral("PRAGMA wal_checkpoint(TRUNCATE)"), errorMessage) || !execute(destination, QStringLiteral("PRAGMA journal_mode=DELETE"), errorMessage)))
        {
          ready = false;
        }
        destination.close();
        success = ready;
      }
      source.close();
    }
  }
  QSqlDatabase::removeDatabase(destinationConnection);
  QSqlDatabase::removeDatabase(sourceConnection);
  return success;
}

}  // namespace

Service::CandidateInspection Service::inspectDestination(const InspectRequest& request)
{
  CandidateInspection result;
  if (request.operatingReserveBytes < 0 || request.estimatedSnapshotBytes < -1)
  {
    result.errorMessage = QStringLiteral("Relocation byte limits are invalid.");
    return result;
  }
  const QFileInfo source(request.sourceDatabasePath);
  if (!source.exists() || !source.isFile() || source.isSymLink())
  {
    result.errorMessage =
      QStringLiteral("The source database must be an existing regular non-link file.");
    return result;
  }
  result.sourceDatabasePath = source.absoluteFilePath();
  const auto sourceFootprint =
    Service::databaseFootprintBytesForAdmission(result.sourceDatabasePath);
  if (!sourceFootprint)
  {
    result.errorMessage =
      QStringLiteral("The source database footprint could not be measured safely.");
    return result;
  }
  result.sourceBytes = *sourceFootprint;
  if (!enforceDatabaseByteBudget(result.sourceDatabasePath, &result.errorMessage))
  {
    return result;
  }
  if (request.estimatedSnapshotBytes > Service::kMaximumDatabaseBytes)
  {
    result.errorMessage =
      QStringLiteral("The estimated snapshot exceeds the %1-byte relocation limit.")
        .arg(Service::kMaximumDatabaseBytes);
    return result;
  }

  const QFileInfo directoryInfo(request.destinationDirectory);
  if (
    !directoryInfo.exists() || !directoryInfo.isDir() || directoryInfo.isSymLink()
    || directoryInfo.canonicalFilePath().isEmpty()
    || !pathsEqual(directoryInfo.canonicalFilePath(), directoryInfo.absoluteFilePath())
    || request.finalFileName.isEmpty()
    || QFileInfo(request.finalFileName).fileName() != request.finalFileName)
  {
    result.errorMessage =
      QStringLiteral("Select an existing non-link directory and a simple destination file name.");
    return result;
  }
  result.destinationDirectory = directoryInfo.absoluteFilePath();
  result.destinationDatabasePath =
    QDir(result.destinationDirectory).filePath(request.finalFileName);
  if (pathsEqual(result.sourceDatabasePath, result.destinationDatabasePath))
  {
    result.errorMessage = QStringLiteral("The destination database must differ from the source.");
    return result;
  }
  if (QFileInfo::exists(result.destinationDatabasePath)
      && (!request.destinationGuardIdentity
          || !validateCompatibilityGuard(result.destinationDatabasePath,
               *request.destinationGuardIdentity, &result.errorMessage)))
  {
    result.errorMessage =
      QStringLiteral("The destination database already exists; choose another destination.");
    return result;
  }
  const QString incompleteArtifact =
    incompleteRelocationArtifact(result.destinationDatabasePath);
  if (!incompleteArtifact.isEmpty())
  {
    result.errorMessage =
      QStringLiteral(
        "The destination contains an incomplete database-relocation artifact at '%1'. "
        "Choose another folder or resolve that artifact explicitly.")
        .arg(incompleteArtifact);
    return result;
  }

#ifdef Q_OS_WIN
  const QString nativeDirectory = nativeApiPath(result.destinationDirectory);
  const DWORD attributes = GetFileAttributesW(reinterpret_cast<LPCWSTR>(nativeDirectory.utf16()));
  if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
  {
    result.errorMessage =
      QStringLiteral("The destination directory cannot be a reparse point or unavailable.");
    return result;
  }
#endif

  const auto probe = request.hooks.volumeProbe ? request.hooks.volumeProbe : defaultVolumeProbe;
  const DestinationVolume volume = probe(result.destinationDirectory);
  result.fileSystem = volume.fileSystem.trimmed();
  result.availableBytes = volume.bytesAvailable;
  if (!volume.errorMessage.isEmpty())
  {
    result.errorMessage = volume.errorMessage;
    return result;
  }
  if (!volume.valid || !volume.ready || volume.readOnly || !volume.localFixed)
  {
    result.errorMessage =
      QStringLiteral("The destination must be a ready, writable local fixed volume.");
    return result;
  }
  if (
    result.fileSystem.compare(QStringLiteral("NTFS"), Qt::CaseInsensitive) != 0
    && result.fileSystem.compare(QStringLiteral("ReFS"), Qt::CaseInsensitive) != 0
    && result.fileSystem.compare(QStringLiteral("exFAT"), Qt::CaseInsensitive) != 0)
  {
    result.errorMessage =
      QStringLiteral("Only local NTFS, ReFS, and exFAT destination volumes are supported.");
    return result;
  }
  if (result.fileSystem.compare(QStringLiteral("exFAT"), Qt::CaseInsensitive) == 0)
  {
    result.warningMessage = QStringLiteral(
      "exFAT is supported, but has weaker crash-recovery semantics than NTFS. The source remains "
      "authoritative until the destination is validated and explicitly activated.");
    const auto walProbe =
      request.hooks.sqliteWalProbe ? request.hooks.sqliteWalProbe : defaultSqliteWalProbe;
    if (!walProbe(result.destinationDirectory, &result.errorMessage))
    {
      return result;
    }
  }
  const qint64 estimate =
    request.estimatedSnapshotBytes >= 0 ? request.estimatedSnapshotBytes : result.sourceBytes;
  const qint64 reserve = qMax<qint64>(0, request.operatingReserveBytes);
  if (estimate > std::numeric_limits<qint64>::max() - reserve)
  {
    result.errorMessage = QStringLiteral("The relocation space estimate overflowed.");
    return result;
  }
  result.requiredBytes = estimate + reserve;
  if (result.availableBytes < result.requiredBytes)
  {
    result.errorMessage =
      QStringLiteral("The destination needs at least %1 bytes free; %2 bytes are available.")
        .arg(result.requiredBytes)
        .arg(result.availableBytes);
    return result;
  }
  const auto writeProbe = request.hooks.writeProbe ? request.hooks.writeProbe : defaultWriteProbe;
  if (!writeProbe(result.destinationDirectory, &result.errorMessage))
  {
    return result;
  }
  result.acceptable = true;
  return result;
}

Service::CandidateInspection Service::inspectExistingDestination(
  const QString& databasePath, const Hooks& hooks)
{
  CandidateInspection result;
  const QFileInfo databaseInfo(databasePath);
  if (!databaseInfo.exists() || !databaseInfo.isFile() || databaseInfo.isSymLink())
  {
    result.errorMessage =
      QStringLiteral("The selected existing database must be a regular non-link file.");
    return result;
  }
  const QFileInfo directoryInfo(databaseInfo.absolutePath());
  if (
    !directoryInfo.exists() || !directoryInfo.isDir() || directoryInfo.isSymLink()
    || directoryInfo.canonicalFilePath().isEmpty()
    || !pathsEqual(directoryInfo.canonicalFilePath(), directoryInfo.absoluteFilePath()))
  {
    result.errorMessage =
      QStringLiteral("The existing database directory is unavailable or is a link.");
    return result;
  }
  result.destinationDirectory = directoryInfo.absoluteFilePath();
  result.destinationDatabasePath = databaseInfo.absoluteFilePath();
  result.sourceBytes = databaseInfo.size();
  if (!enforceDatabaseByteBudget(result.destinationDatabasePath, &result.errorMessage))
  {
    return result;
  }
  const QString incompleteArtifact =
    incompleteRelocationArtifact(result.destinationDatabasePath);
  if (!incompleteArtifact.isEmpty())
  {
    result.errorMessage =
      QStringLiteral(
        "The selected database has an incomplete relocation artifact at '%1'. "
        "Resolve it before activation.")
        .arg(incompleteArtifact);
    return result;
  }
#ifdef Q_OS_WIN
  const QString nativeDirectory = nativeApiPath(result.destinationDirectory);
  const DWORD attributes = GetFileAttributesW(reinterpret_cast<LPCWSTR>(nativeDirectory.utf16()));
  if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
  {
    result.errorMessage =
      QStringLiteral("The existing database directory cannot be a reparse point.");
    return result;
  }
#endif
  const auto probe = hooks.volumeProbe ? hooks.volumeProbe : defaultVolumeProbe;
  const DestinationVolume volume = probe(result.destinationDirectory);
  result.fileSystem = volume.fileSystem.trimmed();
  result.availableBytes = volume.bytesAvailable;
  if (!volume.errorMessage.isEmpty())
  {
    result.errorMessage = volume.errorMessage;
    return result;
  }
  if (!volume.valid || !volume.ready || volume.readOnly || !volume.localFixed)
  {
    result.errorMessage =
      QStringLiteral("The existing database must be on a ready, writable local fixed volume.");
    return result;
  }
  if (
    result.fileSystem.compare(QStringLiteral("NTFS"), Qt::CaseInsensitive) != 0
    && result.fileSystem.compare(QStringLiteral("ReFS"), Qt::CaseInsensitive) != 0
    && result.fileSystem.compare(QStringLiteral("exFAT"), Qt::CaseInsensitive) != 0)
  {
    result.errorMessage =
      QStringLiteral("Only local NTFS, ReFS, and exFAT database volumes are supported.");
    return result;
  }
  if (result.fileSystem.compare(QStringLiteral("exFAT"), Qt::CaseInsensitive) == 0)
  {
    result.warningMessage = QStringLiteral(
      "exFAT has weaker crash-recovery semantics than NTFS or ReFS.");
    const auto walProbe = hooks.sqliteWalProbe ? hooks.sqliteWalProbe : defaultSqliteWalProbe;
    if (!walProbe(result.destinationDirectory, &result.errorMessage))
    {
      return result;
    }
  }
  const auto writeProbe = hooks.writeProbe ? hooks.writeProbe : defaultWriteProbe;
  if (!writeProbe(result.destinationDirectory, &result.errorMessage))
  {
    return result;
  }
  result.acceptable = true;
  return result;
}

Service::PreparedRelocation Service::prepare(const PrepareRequest& request)
{
  PreparedRelocation result;
  result.mode = request.mode;
  result.destinationGuardIdentity = request.destination.destinationGuardIdentity;
  result.sourceAuthoritative = true;
  const CandidateInspection inspection = inspectDestination(request.destination);
  result.sourceDatabasePath = inspection.sourceDatabasePath;
  result.destinationDatabasePath = inspection.destinationDatabasePath;
  result.sourceBytes = inspection.sourceBytes;
  result.warningMessage = inspection.warningMessage;
  if (!inspection.acceptable)
  {
    result.errorMessage = inspection.errorMessage;
    return result;
  }
  if (isCancelled(request.cancellationToken))
  {
    result.cancelled = true;
    result.errorMessage = QStringLiteral("Database relocation was cancelled.");
    return result;
  }
  QString sidecar;
  if (sourceHasSidecars(result.sourceDatabasePath, &sidecar))
  {
    result.errorMessage =
      QStringLiteral(
        "The source database is not a closed checkpointed single-file snapshot; sidecar '%1' "
        "exists.")
        .arg(sidecar);
    return result;
  }

  if (!captureRelocationIdentities(&result, &result.errorMessage))
  {
    return result;
  }
  const QFileInfo sourceBefore(result.sourceDatabasePath);
  if (!request.temporaryDatabasePath.isEmpty())
  {
    const QFileInfo requestedTemporary(request.temporaryDatabasePath);
    if (
      pathsEqual(requestedTemporary.absoluteFilePath(), result.destinationDatabasePath)
      || !pathsEqual(
        requestedTemporary.absolutePath(), QFileInfo(result.destinationDatabasePath).absolutePath())
      || requestedTemporary.exists())
    {
      result.errorMessage =
        QStringLiteral("The recorded relocation temporary path is invalid or already exists.");
      return result;
    }
    result.temporaryDatabasePath = requestedTemporary.absoluteFilePath();
  }
  else
  {
    result.temporaryDatabasePath = uniqueTemporaryPath(result.destinationDatabasePath);
  }
  std::optional<InspectedFile> temporaryLease;
  const auto cleanupTemporary = [&]() {
    std::optional<DatabaseStoragePhysicalIdentity> expectedIdentity;
    if (temporaryLease.has_value())
    {
      const auto captured = storageIdentityFromPhysical(temporaryLease->identity, false);
      if (captured)
      {
        expectedIdentity = *captured;
      }
      temporaryLease.reset();
    }
    cleanupPreparedTemporary(result, expectedIdentity);
  };
  QByteArray expectedSourceDigest;
  if (request.mode == PrepareMode::ExistingDatabaseSnapshot)
  {
    auto sourceLease = inspectPhysicalFile(
      nativePath(result.sourceDatabasePath), {}, FileContentLeaseMode::NoWriteOrDeleteSharing);
    if (!sourceLease)
    {
      result.errorMessage =
        QStringLiteral("Cannot retain the source database while binding its snapshot digest.");
      return result;
    }
    const auto sourceDigest = hashHeldFile(*sourceLease);
    if (!sourceDigest)
    {
      result.errorMessage = sourceDigest.error();
      return result;
    }
    expectedSourceDigest = *sourceDigest;
  }
  QByteArray copiedSourceDigest;
  QString operationError;
  bool operationSucceeded = false;
  if (request.mode == PrepareMode::ExistingDatabaseSnapshot)
  {
    if (request.destination.hooks.copyFile)
    {
      operationSucceeded = request.destination.hooks.copyFile(
        result.sourceDatabasePath,
        result.temporaryDatabasePath,
        request.cancellationToken,
        request.progressCallback,
        &operationError);
    }
    else
    {
      operationSucceeded = defaultCopyFile(
        result.sourceDatabasePath,
        result.temporaryDatabasePath,
        request.cancellationToken,
        request.progressCallback,
        &operationError,
        &temporaryLease,
        &copiedSourceDigest);
    }
  }
  else
  {
#ifdef Q_OS_WIN
    auto createdTemporary = createTemporaryLease(
      result.temporaryDatabasePath,
      result.destinationDatabasePath,
      FileContentLeaseMode::NoDeleteSharing);
    if (!createdTemporary)
    {
      operationError = createdTemporary.error();
    }
    else
    {
      temporaryLease = std::move(*createdTemporary);
      operationSucceeded =
        prepareFreshDatabase(request, result.temporaryDatabasePath, &operationError);
    }
#else
    operationSucceeded =
      prepareFreshDatabase(request, result.temporaryDatabasePath, &operationError);
#endif
  }
  if (!operationSucceeded)
  {
    result.cancelled = isCancelled(request.cancellationToken)
                       || operationError.contains(QStringLiteral("cancel"), Qt::CaseInsensitive);
    result.errorMessage = operationError.isEmpty()
                            ? QStringLiteral("Failed to prepare the destination database.")
                            : operationError;
    cleanupTemporary();
    return result;
  }
  if (!temporaryLease)
  {
    auto openedTemporary = bindTemporaryLease(
      result.temporaryDatabasePath, result.destinationDatabasePath);
    if (!openedTemporary)
    {
      result.errorMessage = openedTemporary.error();
      cleanupTemporary();
      return result;
    }
    temporaryLease = std::move(*openedTemporary);
  }
  if (!verifySourceUnchanged(sourceBefore, result.sourceDatabasePath, &result.errorMessage))
  {
    cleanupTemporary();
    return result;
  }
  if (!validateRelocationInputs(result, &result.errorMessage))
  {
    cleanupTemporary();
    return result;
  }
  if (isCancelled(request.cancellationToken))
  {
    result.cancelled = true;
    result.errorMessage = QStringLiteral("Database relocation was cancelled.");
    cleanupTemporary();
    return result;
  }

  const PhysicalFileIdentity temporaryIdentityBefore = temporaryLease->identity;
  const auto digestBefore = hashHeldFile(*temporaryLease);
  if (!digestBefore)
  {
    result.errorMessage = digestBefore.error();
    cleanupTemporary();
    return result;
  }
  if (
    request.mode == PrepareMode::ExistingDatabaseSnapshot
    && (!expectedSourceDigest.isEmpty() ? *digestBefore != expectedSourceDigest
                                        : (!copiedSourceDigest.isEmpty()
                                           && *digestBefore != copiedSourceDigest)))
  {
    result.errorMessage =
      QStringLiteral("The relocation temporary content does not match the retained source "
                     "snapshot.");
    cleanupTemporary();
    return result;
  }
  // SQLite's path-based driver must be able to open the file for validation.
  // Release the write/delete-exclusive lease only for that bounded operation;
  // the physical identity and SHA-256 are rebound and compared immediately
  // afterwards, so a replacement or mutation cannot be published.
  temporaryLease.reset();
  auto validationLeaseResult = bindTemporaryLease(
    result.temporaryDatabasePath,
    result.destinationDatabasePath,
    FileContentLeaseMode::NoDeleteSharing);
  if (!validationLeaseResult)
  {
    result.errorMessage = validationLeaseResult.error();
    cleanupTemporary();
    return result;
  }
  InspectedFile validationLease = std::move(*validationLeaseResult);
  result.validation = validateDatabaseFile(
    result.temporaryDatabasePath,
    request.mode == PrepareMode::ExistingDatabaseSnapshot
      ? ValidationPolicy::SupportedInitializedExisting
      : ValidationPolicy::CurrentSchema,
    &validationLease);
  validationLease = InspectedFile{};
  if (!result.validation.valid)
  {
    result.errorMessage = result.validation.errorMessage;
    cleanupTemporary();
    return result;
  }
  auto reboundTemporary = bindTemporaryLease(
    result.temporaryDatabasePath,
    result.destinationDatabasePath,
    FileContentLeaseMode::NoDeleteSharing);
  if (!reboundTemporary || !samePhysicalFile(reboundTemporary->identity, temporaryIdentityBefore))
  {
    result.errorMessage = reboundTemporary
                            ? QStringLiteral("The relocation temporary was replaced during "
                                             "validation.")
                            : reboundTemporary.error();
    std::optional<DatabaseStoragePhysicalIdentity> reboundIdentity;
    if (reboundTemporary)
    {
      const auto captured = storageIdentityFromPhysical(reboundTemporary->identity, false);
      if (captured)
      {
        reboundIdentity = *captured;
      }
      InspectedFile released = std::move(*reboundTemporary);
      released = InspectedFile{};
    }
    cleanupPreparedTemporary(result, reboundIdentity);
    return result;
  }
  temporaryLease = std::move(*reboundTemporary);
  const auto digestAfter = hashHeldFile(*temporaryLease);
  if (!digestAfter || *digestBefore != *digestAfter)
  {
    result.errorMessage = digestAfter
                            ? QStringLiteral("The relocation temporary content changed during "
                                             "validation.")
                            : digestAfter.error();
    cleanupTemporary();
    return result;
  }
  if (!validateRelocationInputs(result, &result.errorMessage))
  {
    cleanupTemporary();
    return result;
  }
  bool flushed = false;
#ifdef Q_OS_WIN
  if (temporaryLease.has_value())
  {
    flushed = flushHeldFile(*temporaryLease, &result.errorMessage);
  }
#endif
  if (!temporaryLease.has_value())
  {
    const auto flush =
      request.destination.hooks.flushFile ? request.destination.hooks.flushFile : defaultFlushFile;
    flushed = flush(result.temporaryDatabasePath, &result.errorMessage);
  }
  if (!flushed)
  {
    cleanupTemporary();
    return result;
  }
  std::expected<DatabaseStoragePhysicalIdentity, QString> preparedIdentity =
    temporaryLease.has_value()
      ? storageIdentityFromPhysical(temporaryLease->identity, false)
      : DatabaseStorageManifest::capturePhysicalIdentity(result.temporaryDatabasePath, false);
  if (!preparedIdentity)
  {
    result.errorMessage =
      QStringLiteral("Cannot bind the prepared database identity: %1").arg(preparedIdentity.error());
    cleanupTemporary();
    return result;
  }
  if (preparedIdentity->sameObject(*result.sourceDatabaseIdentity))
  {
    result.errorMessage =
      QStringLiteral("The prepared database is a physical alias of the source database.");
    cleanupTemporary();
    return result;
  }
  result.preparedDatabaseIdentity = std::move(*preparedIdentity);
  result.verifiedPreparedSnapshot = captureVerifiedFileSnapshot(
    result.temporaryDatabasePath,
    *result.preparedDatabaseIdentity,
    result.validation.trashJournalSchemaReady,
    temporaryLease.has_value() ? &*temporaryLease : nullptr);
  result.destinationBytes = QFileInfo(result.temporaryDatabasePath).size();
  result.prepared = true;
  return result;
}

Service::ValidationResult
  Service::validateDatabaseFile(
    const QString& databasePath,
    const ValidationPolicy policy,
    InspectedFile* heldLease)
{
  ValidationResult result;
  const bool heldExclusiveLease = heldLease != nullptr;
  const QFileInfo file(databasePath);
  if (!file.exists() || !file.isFile() || file.isSymLink())
  {
    result.errorMessage = QStringLiteral("The prepared database is not a regular non-link file.");
    return result;
  }
#ifdef Q_OS_WIN
  std::optional<InspectedFile> parentLease;
  std::optional<InspectedFile> fileLease;
  if (!heldExclusiveLease)
  {
    auto openedParent = inspectPhysicalDirectoryForNamespaceLease(
      nativePath(file.absolutePath()));
    if (!openedParent)
    {
      result.errorMessage =
        QStringLiteral("Cannot retain the database parent namespace during validation.");
      return result;
    }
    parentLease = std::move(*openedParent);
    auto openedFile = inspectPhysicalFile(
      nativePath(file.absoluteFilePath()), {}, FileContentLeaseMode::NoDeleteSharing);
    if (!openedFile)
    {
      result.errorMessage =
        QStringLiteral("Cannot retain the database leaf against rename during validation.");
      return result;
    }
    fileLease = std::move(*openedFile);
  }
  const auto sizeInfo = heldLease != nullptr ? boundedDatabaseSizeFromLease(*heldLease)
                                             : boundedDatabaseSize(file.absoluteFilePath());
  if (!sizeInfo)
  {
    result.errorMessage = sizeInfo.error();
    return result;
  }
#else
  if (!enforceDatabaseByteBudget(file.absoluteFilePath(), &result.errorMessage))
  {
    return result;
  }
#endif
  const QString connection =
    QStringLiteral("relocation_validate_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  {
    QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
    if (heldExclusiveLease)
    {
      database.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
    }
    database.setDatabaseName(file.absoluteFilePath());
    if (!database.open())
    {
      result.errorMessage = database.lastError().text();
    }
    else if (!dedup::enableAndVerifyForeignKeys(database, &result.errorMessage))
    {
    }
    else
    {
      QSqlQuery version(database);
      bool valid = version.exec(QStringLiteral("PRAGMA user_version")) && version.next();
      if (valid)
      {
        result.schemaVersion = version.value(0).toInt();
        valid = result.schemaVersion == kCurrentDatabaseSchemaVersion;
      }
      if (!valid && result.errorMessage.isEmpty())
      {
        result.errorMessage =
          QStringLiteral("The database is not the supported schema v%1.")
            .arg(kCurrentDatabaseSchemaVersion);
      }
      version.finish();
      const bool requiresCurrentSchema =
        policy == ValidationPolicy::CurrentSchema;
      const QStringList& requiredTables =
        requiresCurrentSchema ? kRequiredCurrentTables : kRequiredInitializedTables;
      for (const QString& table : requiredTables)
      {
        if (!valid)
        {
          break;
        }
        QString tableError;
        if (!tableExists(database, QStringLiteral("main"), table, &tableError))
        {
          valid = false;
          result.errorMessage =
            tableError.isEmpty()
              ? QStringLiteral("The destination is missing required table '%1'.").arg(table)
              : tableError;
        }
      }
      if (valid)
      {
        QSqlQuery quick(database);
        valid = quick.exec(QStringLiteral("PRAGMA quick_check")) && quick.next()
                && quick.value(0).toString() == QStringLiteral("ok") && !quick.next();
        if (!valid)
        {
          result.errorMessage = quick.lastError().isValid()
                                  ? quick.lastError().text()
                                  : QStringLiteral("The destination failed SQLite quick_check.");
        }
        quick.finish();
      }
      if (valid)
      {
        QSqlQuery foreignKeys(database);
        valid = foreignKeys.exec(QStringLiteral("PRAGMA foreign_key_check")) && !foreignKeys.next();
        if (!valid)
        {
          result.errorMessage =
            foreignKeys.lastError().isValid()
              ? foreignKeys.lastError().text()
              : QStringLiteral("The destination contains invalid foreign-key records.");
        }
        foreignKeys.finish();
      }
      if (valid && !heldExclusiveLease)
      {
        const auto journal = TrashJournal::ensureSchema(database);
        valid = journal.has_value();
        if (valid)
        {
          result.trashJournalSchemaReady = true;
        }
        else
        {
          result.errorMessage = QStringLiteral("Destination Trash journal validation failed: %1")
                                  .arg(journal.error().message);
        }
      }
      else if (valid && heldExclusiveLease)
      {
        result.trashJournalSchemaReady = readOnlyTrashJournalSchemaReady(database);
      }
      for (const QString& table : kCountedTables)
      {
        if (!valid)
        {
          break;
        }
        QString tableError;
        if (!tableExists(database, QStringLiteral("main"), table, &tableError))
        {
          if (policy == ValidationPolicy::SupportedInitializedExisting && tableError.isEmpty())
          {
            continue;
          }
          valid = false;
          result.errorMessage = tableError;
          break;
        }
        QSqlQuery count(database);
        if (!count.exec(QStringLiteral("SELECT COUNT(*) FROM main.%1").arg(table)) || !count.next())
        {
          valid = false;
          result.errorMessage = count.lastError().text();
          break;
        }
        result.rowCounts.insert(table, count.value(0).toLongLong());
      }
      if (
        valid && !heldExclusiveLease
        && (!execute(
              database, QStringLiteral("PRAGMA wal_checkpoint(TRUNCATE)"), &result.errorMessage)
            || !execute(
              database, QStringLiteral("PRAGMA journal_mode=DELETE"), &result.errorMessage)))
      {
        valid = false;
      }
      database.close();
      result.valid = valid;
    }
  }
  QSqlDatabase::removeDatabase(connection);
  if (result.valid)
  {
    QString cleanupError;
    for (const QString& sidecar : sqliteSidecarPaths(file.absoluteFilePath()))
    {
      if (
        QFileInfo::exists(sidecar)
        && !removeIdentityBoundDatabaseAndSidecars(sidecar, &cleanupError))
      {
        result.valid = false;
        if (cleanupError.isEmpty())
        {
          cleanupError =
            QStringLiteral("Failed to remove prepared SQLite sidecar '%1'.").arg(sidecar);
        }
        break;
      }
    }
    if (!result.valid)
    {
      result.errorMessage = cleanupError;
    }
  }
  return result;
}

bool Service::validateCompatibilityGuard(
  const QString& path, const DatabaseStoragePhysicalIdentity& expected,
  QString* errorMessage, InspectedFile* heldLease)
{
  const auto fail = [&]() {
    setError(errorMessage, QStringLiteral("The canonical destination is not the exact empty compatibility guard."));
    return false;
  };
  std::optional<InspectedFile> owned;
  if (heldLease == nullptr)
  {
    auto inspected = inspectPhysicalFile(nativePath(path), {}, FileContentLeaseMode::NoWriteOrDeleteSharing);
    if (!inspected) return fail();
    owned.emplace(std::move(*inspected));
    heldLease = &*owned;
  }
  const auto before = refreshPhysicalFileHandle(*heldLease);
  QString sidecar;
  if (!before || !physicalIdentityMatchesStorage(*before, expected)
      || before->sizeBytes != 4096 || before->linkCount != 1
      || !pathsEqual(QString::fromStdWString(before->finalNormalizedPath), path)
      || sourceHasSidecars(path, &sidecar) || !rewindPhysicalFileHandle(*heldLease)) return fail();
  QByteArray page(4096, Qt::Uninitialized);
  const auto read = readPhysicalFileHandle(*heldLease,
    std::span<std::byte>(reinterpret_cast<std::byte*>(page.data()), 4096));
  if (!read || *read != 4096) return fail();
  const auto u32 = [&](int offset) {
    quint32 value = 0;
    for (int i = 0; i < 4; ++i) value = (value << 8) | static_cast<unsigned char>(page.at(offset + i));
    return value;
  };
  // createFutureSchemaGuard writes one empty SQLite b-tree page. Checking
  // its complete empty payload through the held handle avoids a second path
  // open and excludes populated, deleted-content, and arbitrary invalid DBs.
  // The guard keeps the schema version of the build that wrote it.
  if (page.first(16) != QByteArray("SQLite format 3\0", 16)
      || static_cast<unsigned char>(page[16]) != 16 || page[17] != 0
      || page[18] != 1 || page[19] != 1 || page[20] != 0
      || page[21] != 64 || page[22] != 32 || page[23] != 32
      || u32(28) != 1 || u32(32) != 0 || u32(36) != 0 || u32(40) != 0
      || (u32(44) != 0 && u32(44) != 4) || u32(48) != 0 || u32(52) != 0
      || (u32(56) != 0 && u32(56) != 1) || u32(60) < 1 || u32(60) > kCurrentDatabaseSchemaVersion
      || u32(64) != 0 || u32(68) != 0 || u32(24) != u32(92)
      || page[100] != 13 || page[101] != 0 || page[102] != 0
      || page[103] != 0 || page[104] != 0 || page[105] != 16
      || page[106] != 0 || page[107] != 0) return fail();
  for (int index = 72; index < 92; ++index) if (page[index] != 0) return fail();
  for (int index = 108; index < page.size(); ++index) if (page[index] != 0) return fail();
  const auto after = refreshPhysicalFileHandle(*heldLease);
  return after && sameContentSnapshot(*before, *after) ? true : fail();
}

Service::ValidationResult Service::validateExistingDatabaseFile(const QString& databasePath)
{
  ValidationResult result;
  const QFileInfo file(databasePath);
  if (!file.exists() || !file.isFile() || file.isSymLink())
  {
    result.errorMessage = QStringLiteral("The selected database is not a regular non-link file.");
    return result;
  }
#ifdef Q_OS_WIN
  auto parentLease = inspectPhysicalDirectoryForNamespaceLease(
    nativePath(file.absolutePath()));
  if (!parentLease)
  {
    result.errorMessage =
      QStringLiteral("Cannot retain the selected database parent namespace during validation.");
    return result;
  }
  auto fileLease = inspectPhysicalFile(
    nativePath(file.absoluteFilePath()), {}, FileContentLeaseMode::NoDeleteSharing);
  if (!fileLease)
  {
    result.errorMessage =
      QStringLiteral("Cannot retain the selected database leaf against rename during validation.");
    return result;
  }
  const auto sizeInfo = boundedDatabaseSize(file.absoluteFilePath());
  if (!sizeInfo)
  {
    result.errorMessage = sizeInfo.error();
    return result;
  }
#else
  if (!enforceDatabaseByteBudget(file.absoluteFilePath(), &result.errorMessage))
  {
    return result;
  }
#endif
  const QString connection =
    QStringLiteral("relocation_inspect_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  {
    QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
    database.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
    database.setDatabaseName(file.absoluteFilePath());
    if (!database.open())
    {
      result.errorMessage = database.lastError().text();
    }
    else if (!dedup::enableAndVerifyForeignKeys(database, &result.errorMessage))
    {
    }
    else
    {
      bool valid = true;
      QSqlQuery version(database);
      if (!version.exec(QStringLiteral("PRAGMA user_version")) || !version.next())
      {
        valid = false;
        result.errorMessage = version.lastError().text();
      }
      else
      {
        result.schemaVersion = version.value(0).toInt();
        valid = result.schemaVersion == kCurrentDatabaseSchemaVersion;
        if (!valid)
        {
          result.errorMessage = QStringLiteral("The database is not the supported schema v%1.")
                                  .arg(kCurrentDatabaseSchemaVersion);
        }
      }
      const QStringList& requiredTables = kRequiredInitializedTables;
      for (const QString& table : requiredTables)
      {
        if (!valid)
        {
          break;
        }
        QString tableError;
        if (!tableExists(database, QStringLiteral("main"), table, &tableError))
        {
          valid = false;
          result.errorMessage =
            tableError.isEmpty()
              ? QStringLiteral("The selected database is missing required table '%1'.").arg(table)
              : tableError;
        }
      }
      if (valid)
      {
        QSqlQuery quick(database);
        valid = quick.exec(QStringLiteral("PRAGMA quick_check")) && quick.next()
                && quick.value(0).toString() == QStringLiteral("ok") && !quick.next();
        if (!valid)
        {
          result.errorMessage =
            quick.lastError().isValid()
              ? quick.lastError().text()
              : QStringLiteral("The selected database failed SQLite quick_check.");
        }
      }
      if (valid)
      {
        QSqlQuery foreignKeys(database);
        valid = foreignKeys.exec(QStringLiteral("PRAGMA foreign_key_check")) && !foreignKeys.next();
        if (!valid)
        {
          result.errorMessage =
            foreignKeys.lastError().isValid()
              ? foreignKeys.lastError().text()
              : QStringLiteral("The selected database contains invalid foreign-key records.");
        }
      }
      if (valid)
      {
        QSqlQuery metadata(database);
        valid = metadata.exec(QStringLiteral(
                  "SELECT singleton,schema_version FROM trash_journal_metadata "
                  "ORDER BY singleton"))
                && metadata.next() && metadata.value(0).toInt() == 1
                && metadata.value(1).toInt() == TrashJournal::schemaVersion() && !metadata.next();
        if (!valid)
        {
          result.errorMessage =
            metadata.lastError().isValid()
              ? metadata.lastError().text()
              : QStringLiteral("The selected database has invalid Trash journal metadata.");
        }
      }
      for (const QString& table : kCountedTables)
      {
        if (!valid)
        {
          break;
        }
        QString tableError;
        if (!tableExists(database, QStringLiteral("main"), table, &tableError))
        {
          if (tableError.isEmpty())
          {
            continue;
          }
          valid = false;
          result.errorMessage = tableError;
          break;
        }
        QSqlQuery count(database);
        if (!count.exec(QStringLiteral("SELECT COUNT(*) FROM main.%1").arg(table)) || !count.next())
        {
          valid = false;
          result.errorMessage = count.lastError().text();
          break;
        }
        result.rowCounts.insert(table, count.value(0).toLongLong());
      }
      result.valid = valid;
      database.close();
    }
  }
  QSqlDatabase::removeDatabase(connection);
  return result;
}

std::expected<DatabaseRelocationService::DatabaseSizeInfo, QString>
  DatabaseRelocationService::inspectDatabaseSize(const QString& databasePath)
{
  return boundedDatabaseSize(databasePath);
}

qint64 Service::estimateFreshDatabaseBytes(const QString& databasePath)
{
  const QFileInfo sourceInfo(databasePath);
  if (!sourceInfo.exists() || !sourceInfo.isFile())
  {
    return -1;
  }
  constexpr qint64 kSchemaAndIndexAllowance = 16LL * 1024LL * 1024LL;
  const QString connection =
    QStringLiteral("relocation_fresh_estimate_%1")
      .arg(QUuid::createUuid().toString(QUuid::Id128));
  qint64 preservedPageBytes = -1;
  {
    QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
    database.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
    database.setDatabaseName(sourceInfo.absoluteFilePath());
    if (database.open() && dedup::enableAndVerifyForeignKeys(database, nullptr))
    {
      QSqlQuery pages(database);
      if (
        pages.exec(QStringLiteral(
          "SELECT COALESCE(SUM(pgsize),0) FROM dbstat "
          "WHERE name IN ('scopes','excluded_scopes','scope_preferences',"
          "'scope_locator_exclusions','trash_journal_metadata','trash_operations','trash_items')"))
        && pages.next())
      {
        preservedPageBytes = qMax<qint64>(0, pages.value(0).toLongLong());
      }
      database.close();
    }
  }
  QSqlDatabase::removeDatabase(connection);
  if (preservedPageBytes < 0)
  {
    // dbstat may be omitted by a SQLite build. The complete source remains a safe conservative
    // upper bound and still preserves correct low-disk behavior.
    return qMax<qint64>(kSchemaAndIndexAllowance, sourceInfo.size());
  }
  if (preservedPageBytes > (std::numeric_limits<qint64>::max() - kSchemaAndIndexAllowance) / 2)
  {
    return sourceInfo.size();
  }
  return qMax<qint64>(
    kSchemaAndIndexAllowance, preservedPageBytes * 2 + kSchemaAndIndexAllowance);
}

Service::PublishResult Service::publish(PreparedRelocation* prepared, const Hooks& hooks)
{
  PublishResult result;
  result.sourceAuthoritative = true;
  if (
    prepared == nullptr || !prepared->prepared || prepared->temporaryDatabasePath.isEmpty()
    || prepared->destinationDatabasePath.isEmpty())
  {
    result.errorMessage = QStringLiteral("No validated relocation is ready to publish.");
    return result;
  }
  result.destinationDatabasePath = prepared->destinationDatabasePath;
  if (
    (QFileInfo::exists(result.destinationDatabasePath) && !prepared->destinationGuardIdentity)
    || !directoryPathsEqual(
      QFileInfo(prepared->temporaryDatabasePath).absolutePath(),
      QFileInfo(result.destinationDatabasePath).absolutePath()))
  {
    result.errorMessage =
      QStringLiteral("The destination changed or is outside the prepared destination directory.");
    return result;
  }
  if (!validateRelocationInputs(*prepared, &result.errorMessage))
  {
    return result;
  }
  if (!validateRelocationIdentity(
        prepared->temporaryDatabasePath,
        false,
        prepared->preparedDatabaseIdentity,
        QStringLiteral("prepared database"),
        &result.errorMessage))
  {
    return result;
  }
  const ValidationPolicy validationPolicy = prepared->mode == PrepareMode::ExistingDatabaseSnapshot
                                              ? ValidationPolicy::SupportedInitializedExisting
                                              : ValidationPolicy::CurrentSchema;
  ValidationResult validation;
  bool reusedPreparedValidation = false;
  if (
    prepared->validation.valid && prepared->verifiedPreparedSnapshot.has_value()
    && prepared->verifiedPreparedSnapshot->deleteJournalMode
    && prepared->verifiedPreparedSnapshot->trashJournalSchemaReady
    && prepared->verifiedPreparedSnapshot->physicalIdentity.sameObject(
      *prepared->preparedDatabaseIdentity)
    && verifiedFileSnapshotMatchesLive(
      prepared->temporaryDatabasePath, *prepared->verifiedPreparedSnapshot))
  {
    validation = prepared->validation;
    reusedPreparedValidation = true;
  }
  else
  {
    validation = validateDatabaseFile(prepared->temporaryDatabasePath, validationPolicy);
    ++result.fullValidationCount;
    if (!validation.valid)
    {
      result.errorMessage = validation.errorMessage;
      return result;
    }
  }
  const auto flush = hooks.flushFile ? hooks.flushFile : defaultFlushFile;
  if (!flush(prepared->temporaryDatabasePath, &result.errorMessage))
  {
    return result;
  }
  if (
    !validateRelocationInputs(*prepared, &result.errorMessage)
    || !validateRelocationIdentity(
      prepared->temporaryDatabasePath,
      false,
      prepared->preparedDatabaseIdentity,
      QStringLiteral("prepared database"),
      &result.errorMessage))
  {
    return result;
  }
  std::optional<PhysicalFileIdentity> preRenameLiveIdentity;
  std::optional<VerifiedFileSnapshot> preRenameSnapshot;
  {
    PhysicalFileIdentity capturedLiveIdentity;
    preRenameSnapshot = captureVerifiedFileSnapshot(
      prepared->temporaryDatabasePath,
      *prepared->preparedDatabaseIdentity,
      validation.trashJournalSchemaReady,
      nullptr,
      &capturedLiveIdentity);
    if (preRenameSnapshot.has_value())
    {
      preRenameLiveIdentity = std::move(capturedLiveIdentity);
    }
  }
  if (
    reusedPreparedValidation
    && (!preRenameSnapshot.has_value()
        || !preRenameSnapshot->deleteJournalMode
        || preRenameSnapshot->sizeBytes != prepared->verifiedPreparedSnapshot->sizeBytes
        || preRenameSnapshot->changeTime100ns != prepared->verifiedPreparedSnapshot->changeTime100ns
        || preRenameSnapshot->sqliteHeader != prepared->verifiedPreparedSnapshot->sqliteHeader))
  {
    // A custom flush hook or external writer modified the staged file after
    // pre-rename checks; fall back to full validation before publishing.
    validation = validateDatabaseFile(prepared->temporaryDatabasePath, validationPolicy);
    ++result.fullValidationCount;
    if (!validation.valid)
    {
      result.errorMessage = validation.errorMessage;
      return result;
    }
    preRenameLiveIdentity.reset();
    PhysicalFileIdentity capturedLiveIdentity;
    preRenameSnapshot = captureVerifiedFileSnapshot(
      prepared->temporaryDatabasePath,
      *prepared->preparedDatabaseIdentity,
      validation.trashJournalSchemaReady,
      nullptr,
      &capturedLiveIdentity);
    if (preRenameSnapshot.has_value())
    {
      preRenameLiveIdentity = std::move(capturedLiveIdentity);
    }
  }
  std::optional<InspectedFile> retainedGuard;
  const QString guardBackup = prepared->temporaryDatabasePath + QStringLiteral(".guard");
  if (prepared->destinationGuardIdentity)
  {
    const bool stillAtDestination = QFileInfo::exists(result.destinationDatabasePath);
    if (stillAtDestination && QFileInfo::exists(guardBackup))
    {
      result.errorMessage = QStringLiteral("The compatibility guard backup already exists; nothing was replaced.");
      return result;
    }
    const QString guardPath = stillAtDestination ? result.destinationDatabasePath : guardBackup;
    auto guard = inspectPhysicalFile(nativePath(guardPath), {}, FileContentLeaseMode::NoWriteSharingForMutation);
    if (!guard || !validateCompatibilityGuard(guardPath, *prepared->destinationGuardIdentity,
                                               &result.errorMessage, &*guard))
    {
      if (result.errorMessage.isEmpty()) result.errorMessage = QStringLiteral("The retained compatibility guard changed.");
      return result;
    }
    if (stillAtDestination)
    {
      auto parked = renamePhysicalFileByHandle(std::move(*guard), nativePath(guardBackup),
        HandleRenamePolicy::SameVolumeRecovery);
      if (!parked)
      {
        result.errorMessage = QStringLiteral("The compatibility guard could not be retained for publication.");
        return result;
      }
      retainedGuard.emplace(std::move(*parked));
    }
    else retainedGuard.emplace(std::move(*guard));
  }
  std::optional<PhysicalFileIdentity> postRenameIdentity;
  const bool published = hooks.publishFile
                           ? hooks.publishFile(
                               prepared->temporaryDatabasePath,
                               result.destinationDatabasePath,
                               &result.errorMessage)
                           : defaultPublishFile(
                               prepared->temporaryDatabasePath,
                               result.destinationDatabasePath,
                               prepared->preparedDatabaseIdentity,
                               &result.errorMessage,
                               preRenameLiveIdentity.has_value() ? &*preRenameLiveIdentity
                                                                 : nullptr,
                               &postRenameIdentity);
  if (!published)
  {
    if (retainedGuard && !QFileInfo::exists(result.destinationDatabasePath))
    {
      auto restored = renamePhysicalFileByHandle(std::move(*retainedGuard),
        nativePath(result.destinationDatabasePath), HandleRenamePolicy::SameVolumeRecovery);
      if (!restored) result.errorMessage += QStringLiteral(" The recorded guard backup was retained for recovery.");
    }
    return result;
  }
  result.destinationCreatedByService = true;
  auto publishedIdentity =
    DatabaseStorageManifest::capturePhysicalIdentity(result.destinationDatabasePath, false);
  if (!publishedIdentity)
  {
    result.errorMessage =
      QStringLiteral("Cannot bind the published database identity: %1").arg(publishedIdentity.error());
    return result;
  }
  if (
    !prepared->preparedDatabaseIdentity.has_value()
    || !publishedIdentity->sameObject(*prepared->preparedDatabaseIdentity))
  {
    result.errorMessage =
      QStringLiteral("The published destination is not the physically validated prepared database.");
    return result;
  }
  result.destinationDatabaseIdentity = *publishedIdentity;
  prepared->temporaryDatabasePath.clear();
  prepared->prepared = false;
  bool postRenameVerified = false;
  if (
    postRenameIdentity.has_value() && preRenameSnapshot.has_value()
    && preRenameSnapshot->deleteJournalMode && preRenameSnapshot->trashJournalSchemaReady)
  {
    VerifiedFileSnapshot expectedPublishedSnapshot = *preRenameSnapshot;
    expectedPublishedSnapshot.physicalIdentity = *publishedIdentity;
    expectedPublishedSnapshot.changeTime100ns = postRenameIdentity->changeTime;
    PhysicalFileIdentity livePublishedIdentity;
    if (
      verifiedFileSnapshotMatchesLive(
        result.destinationDatabasePath, expectedPublishedSnapshot, &livePublishedIdentity)
      && sameContentSnapshot(livePublishedIdentity, *postRenameIdentity))
    {
      result.validation = validation;
      postRenameVerified = true;
    }
  }
  if (!postRenameVerified)
  {
    result.validation = validateDatabaseFile(result.destinationDatabasePath, validationPolicy);
    ++result.fullValidationCount;
    if (!result.validation.valid)
    {
      result.errorMessage = QStringLiteral("The published destination failed final validation: %1")
                              .arg(result.validation.errorMessage);
      return result;
    }
  }
  result.published = true;
  return result;
}

bool Service::restoreCompatibilityGuard(const PendingDatabaseRelocation& pending, QString* errorMessage)
{
  if (!pending.destinationGuardIdentity) return true;
  const QString backup = pending.temporaryDatabasePath + QStringLiteral(".guard");
  if (!pending.destinationParentIdentity)
  { setError(errorMessage, QStringLiteral("The guard destination parent identity is missing.")); return false; }
  const auto parent = DatabaseStorageManifest::validatePhysicalIdentity(
    QFileInfo(pending.destinationDatabasePath).absolutePath(), true, *pending.destinationParentIdentity);
  if (!parent) { setError(errorMessage, parent.error()); return false; }
  if (!QFileInfo::exists(backup))
    return validateCompatibilityGuard(pending.destinationDatabasePath, *pending.destinationGuardIdentity, errorMessage);
  auto guard = inspectPhysicalFile(nativePath(backup), {}, FileContentLeaseMode::NoWriteSharingForMutation);
  if (!guard || !validateCompatibilityGuard(backup, *pending.destinationGuardIdentity, errorMessage, &*guard))
    return false;
  if (QFileInfo::exists(pending.destinationDatabasePath))
  {
    // Keep the failed, owned destination as the already-recorded temporary;
    // cleanup follows only after the original guard has been restored.
    if (!pending.publishedDatabaseIdentity
        || !defaultPublishFile(pending.destinationDatabasePath, pending.temporaryDatabasePath,
             pending.publishedDatabaseIdentity, errorMessage)) return false;
  }
  auto restored = renamePhysicalFileByHandle(std::move(*guard), nativePath(pending.destinationDatabasePath),
    HandleRenamePolicy::SameVolumeRecovery);
  if (!restored) { setError(errorMessage, QStringLiteral("The recorded compatibility guard could not be restored.")); return false; }
  return true;
}

bool Service::discardActivatedCompatibilityGuard(const PendingDatabaseRelocation& pending, QString* errorMessage)
{
  if (!pending.destinationGuardIdentity) return true;
  if (pending.phase != DatabaseRelocationPhase::DestinationActivated
      || !pending.destinationParentIdentity || !pending.publishedDatabaseIdentity)
  { setError(errorMessage, QStringLiteral("The compatibility guard must remain until activation succeeds.")); return false; }
  if (!DatabaseStorageManifest::validatePhysicalIdentity(pending.destinationDatabasePath, false,
        *pending.publishedDatabaseIdentity)
      || !DatabaseStorageManifest::validatePhysicalIdentity(
        QFileInfo(pending.destinationDatabasePath).absolutePath(), true, *pending.destinationParentIdentity))
  { setError(errorMessage, QStringLiteral("The activated destination changed before guard cleanup.")); return false; }
  const QString backup = pending.temporaryDatabasePath + QStringLiteral(".guard");
  if (!QFileInfo::exists(backup)) return true; // Idempotent after successful cleanup.
  auto guard = inspectPhysicalFile(nativePath(backup), {}, FileContentLeaseMode::NoWriteSharingForMutation);
  if (!guard || !validateCompatibilityGuard(backup, *pending.destinationGuardIdentity, errorMessage, &*guard))
    return false;
  if (!removePhysicalFileByHandle(std::move(*guard)))
  { setError(errorMessage, QStringLiteral("The retained compatibility guard could not be removed.")); return false; }
  return true;
}

bool Service::rollbackPublishedDestination(
  const PublishResult& published, const RollbackConfirmation confirmation, QString* errorMessage)
{
  if (confirmation != RollbackConfirmation::Confirmed)
  {
    setError(errorMessage, QStringLiteral("Destination rollback was not explicitly confirmed."));
    return false;
  }
  if (
    !published.destinationCreatedByService || !published.sourceAuthoritative
    || published.destinationDatabasePath.isEmpty()
    || !published.destinationDatabaseIdentity.has_value())
  {
    setError(
      errorMessage,
      QStringLiteral(
        "Rollback is allowed only for a destination whose physical identity was retained while "
        "the original source remained authoritative."));
    return false;
  }
  return removeIdentityBoundDatabaseAndSidecars(
    published.destinationDatabasePath, errorMessage, published.destinationDatabaseIdentity);
}

bool Service::discardPrepared(PreparedRelocation* prepared, QString* errorMessage)
{
  if (prepared == nullptr || prepared->temporaryDatabasePath.isEmpty())
  {
    return true;
  }
  const QFileInfo temporary(prepared->temporaryDatabasePath);
  if (
    !temporary.fileName().contains(QString::fromLatin1(kTemporaryMarker))
    || !directoryPathsEqual(
      temporary.absolutePath(), QFileInfo(prepared->destinationDatabasePath).absolutePath()))
  {
    setError(errorMessage, QStringLiteral("Refusing to remove an unrecognized relocation path."));
    return false;
  }
  if (!removeIdentityBoundDatabaseAndSidecars(prepared->temporaryDatabasePath, errorMessage))
  {
    return false;
  }
  prepared->temporaryDatabasePath.clear();
  prepared->prepared = false;
  return true;
}

bool Service::removeDatabaseAndSidecars(const QString& databasePath, QString* errorMessage)
{
  return removeIdentityBoundDatabaseAndSidecars(databasePath, errorMessage);
}

bool Service::removeDatabaseAndSidecars(
  const QString& databasePath,
  const DatabaseStoragePhysicalIdentity& expectedDatabaseIdentity,
  QString* errorMessage)
{
  return removeIdentityBoundDatabaseAndSidecars(
    databasePath, errorMessage, expectedDatabaseIdentity);
}

std::optional<qint64> Service::databaseFootprintBytesForAdmission(const QString& databasePath)
{
  const QFileInfo databaseInfo(databasePath);
  if (databasePath.isEmpty() || databaseInfo.isSymLink())
  {
    return std::nullopt;
  }

  const QString absoluteDatabasePath = databaseInfo.absoluteFilePath();
  qint64 bytes = 0;
  for (const QString& path :
       QStringList{absoluteDatabasePath} + Service::sqliteSidecarPaths(absoluteDatabasePath))
  {
    const QFileInfo info(path);
    if (!info.exists())
    {
      // A dangling link is not a safely measurable missing sidecar.
      if (info.isSymLink())
      {
        return std::nullopt;
      }
      continue;
    }
    if (!info.isFile() || info.isSymLink())
    {
      return std::nullopt;
    }
    const qint64 size = info.size();
    if (size < 0 || bytes > std::numeric_limits<qint64>::max() - size)
    {
      return std::nullopt;
    }
    bytes += size;
  }
  return bytes;
}

QStringList Service::sqliteSidecarPaths(const QString& databasePath)
{
  return {
    databasePath + QStringLiteral("-wal"),
    databasePath + QStringLiteral("-shm"),
    databasePath + QStringLiteral("-journal"),
  };
}

}  // namespace dedup
