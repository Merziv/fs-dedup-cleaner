#include "TrashService.h"

#include "BoundedTrashCapability.h"
#include "DatabaseManager.h"
#include "DatabaseSchema.h"
#include "DbWriteCoordinator.h"
#include "Diagnostics.h"
#include "FileIdentityQt.h"
#include "IntrinsicPathPolicy.h"
#include "OperationHandleBudget.h"
#include "PathUtils.h"
#include "ResourceGovernor.h"
#include "ScopeAuthorization.h"

#include <QtCore/QCryptographicHash>
#include <QtCore/QDebug>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QHash>
#include <QtCore/QMutex>
#include <QtCore/QMutexLocker>
#include <QtCore/QScopeGuard>
#include <QtCore/QSet>
#include <QtCore/QThread>
#include <QtCore/QUuid>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <expected>
#include <initializer_list>
#include <limits>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <string>
#include <thread>
#include <type_traits>
#include <tuple>
#include <utility>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <objbase.h>
#include <shlobj_core.h>
#include <sherrors.h>
#include <shobjidl_core.h>

namespace {

constexpr qint64 kStrictHashReadChunkBytes = 8LL * 1024LL * 1024LL;
constexpr qint64 kProgressMiB = 1024LL * 1024LL;
constexpr qint64 kProgressForwardIntervalMs = 250;
constexpr qsizetype kShellAndDatabaseHandleHeadroom = 32;
// Peer rows come in pages so a very large duplicate group (or its identities) is never held in
// memory at once. One verified survivor is enough, but a stale or changed row in front of it must
// not end the search early. No candidate is moved until a peer has passed the full identity and
// SHA-256 check.
constexpr qsizetype kPeerVerificationPageSize = 256;
constexpr QLatin1StringView kManualRecoveryPrefix("[manual] ");
constexpr QLatin1StringView kAcknowledgedRecoveryPrefix("[acknowledged-unresolved] ");

QString manualRecoveryError(const QString& detail)
{
  return QString(kManualRecoveryPrefix) + detail;
}

QString acknowledgedRecoveryError(
  const QString& previousError, const bool durableIdentityAbsenceProven = true)
{
  const QString identityDetail =
    durableIdentityAbsenceProven
      ? QStringLiteral(
          "the recorded physical identity was not present on the journaled volume")
      : QStringLiteral(
          "the legacy volume does not support a durable physical-ID absence check");
  return QString(kAcknowledgedRecoveryPrefix)
         + QStringLiteral(
            "The user acknowledged an unknown historical shell outcome after a fresh check proved "
            "that both recorded locators were absent and %1. No file was moved, deleted, or "
            "restored by this acknowledgement. Previous recovery detail: %2")
              .arg(identityDetail, previousError);
}

bool isManualRecoveryError(const QString& error)
{
  return error.startsWith(kManualRecoveryPrefix);
}

template<typename Function>
bool forEachCandidateBatch(
  const qsizetype candidateCount, qsizetype* batchesProcessed, Function&& function)
{
  if (candidateCount < 0) return false;
  for (qsizetype begin = 0; begin < candidateCount;
       begin += TrashService::maximumVerificationBatchCandidates())
  {
    const qsizetype end =
      qMin(candidateCount, begin + TrashService::maximumVerificationBatchCandidates());
    if (batchesProcessed != nullptr) ++*batchesProcessed;
    if (!function(begin, end)) return false;
  }
  return true;
}

struct PersistedFile
{
  QString path;
  QByteArray pathKey;
  QString volumeKey;
  QByteArray hash;
  qint64 sizeBytes = 0;
  int mediaType = 0;
  int width = 0;
  int height = 0;
  qsizetype authorizedScopeIndex = -1;
  std::filesystem::path authorizedRelativePath;
  dedup::TrashCapability trashCapability{dedup::TrashCapability::ScanOnly};
  dedup::PhysicalFileIdentity identity;
};

struct VerificationJob
{
  QVector<PersistedFile> candidates;
  // Peer metadata is not kept here. verifyJob() reads pages on the worker's own read connection and
  // closes each page's query before any filesystem or SHA-256 work, so a slow stale peer cannot pin
  // the database and memory does not grow with the group.
  QByteArray hash;
  qint64 sizeBytes = 0;
  int mediaType = 0;
  int width = 0;
  int height = 0;
};

struct VerifiedCandidate
{
  PersistedFile persisted;
  PersistedFile survivingPeer;
  QByteArray digest;
};

struct VerificationResult
{
  QVector<VerifiedCandidate> verified;
  QStringList unsafe;
  QStringList stale;
  QStringList changedCandidates;
  QStringList unstableCandidates;
  QStringList changedSurvivors;
  QStringList unstableSurvivors;
  QStringList noVerifiedSurvivors;
  QVector<TrashService::Result::StrictVerificationFailure> failures;
  bool cancelled = false;
};

struct StrictHashResult
{
  enum class Failure : std::uint8_t
  {
    None,
    Missing,
    AuthorizationFailed,
    MetadataChanged,
    ReadFailed,
    UnstableSnapshot,
  };

  QByteArray digest;
  std::optional<dedup::PhysicalFileIdentity> verifiedIdentity;
  bool cancelled = false;
  bool handleBudgetExceeded = false;
  bool missing = false;
  bool changedSinceScan = false;
  Failure failure = Failure::None;
};

struct BudgetedAuthorizedPath
{
  dedup::OperationHandleBudget::Lease lease;
  dedup::AuthorizedPath path;
};

struct BudgetedInspectedFile
{
  // The file closes before its exact lease is released.
  dedup::OperationHandleBudget::Lease lease;
  dedup::InspectedFile file;
};

QString journalErrorText(const TrashJournal::Error& error)
{
  return error.message.isEmpty() ? QStringLiteral("Trash journal operation failed.")
                                 : error.message;
}

QString coordinatorUnavailableText(const std::shared_ptr<DbWriteCoordinator>& coordinator)
{
  QString detail = coordinator ? coordinator->initializationError() : QString();
  if (detail.isEmpty())
  {
    detail = QStringLiteral("Database write coordinator is unavailable.");
  }
  return detail;
}

template<typename Function>
using CoordinatedWriteValue = std::invoke_result_t<std::decay_t<Function>, QSqlDatabase&>;

template<typename Function>
std::expected<CoordinatedWriteValue<Function>, QString> coordinatedWrite(
  const std::shared_ptr<DbWriteCoordinator>& coordinator,
  Function&& function,
  std::shared_ptr<std::atomic_bool> cancellationToken = {})
{
  try
  {
    return coordinator->execute(std::forward<Function>(function), std::move(cancellationToken));
  }
  catch (const std::exception& exception)
  {
    QString detail = QString::fromUtf8(exception.what()).trimmed();
    if (detail.isEmpty())
    {
      detail = QStringLiteral("Unknown database write coordinator failure.");
    }
    return std::unexpected(detail);
  }
  catch (...)
  {
    return std::unexpected(QStringLiteral("Unknown database write coordinator failure."));
  }
}

bool recoveryCancellationRequested(const std::atomic_bool* cancellationToken)
{
  return cancellationToken != nullptr && cancellationToken->load(std::memory_order_acquire);
}

bool isCompletedRecoveryItemState(const TrashJournal::ItemState state)
{
  return state == TrashJournal::ItemState::Reconciled
         || state == TrashJournal::ItemState::RolledBack
         || state == TrashJournal::ItemState::Failed;
}

QString deletePersistedCacheRow(
  QSqlDatabase& database, const QByteArray& pathKey)
{
  const auto splitKey = dedup::splitBinaryPathKey(pathKey);
  if (!splitKey)
  {
    return QStringLiteral("The canonical path key is unavailable.");
  }
  if (!database.transaction())
  {
    return database.lastError().text();
  }
  QSqlQuery query(database);
  if (!query.prepare(QStringLiteral(
        "DELETE FROM files "
        "WHERE dir_id=(SELECT dir_id FROM file_directories WHERE dir_key=?) AND leaf_name=?")))
  {
    const QString error = query.lastError().text();
    database.rollback();
    return error;
  }
  query.bindValue(0, splitKey->dirKey);
  query.bindValue(1, splitKey->leafName);
  if (!query.exec())
  {
    const QString error = query.lastError().text();
    database.rollback();
    return error;
  }
  if (!database.commit())
  {
    const QString error = database.lastError().text();
    database.rollback();
    return error;
  }
  return {};
}

QString validPathIdentityWhereClause()
{
  return QStringLiteral(
    "files.dir_id > 0 AND files.leaf_name IS NOT NULL AND files.leaf_name <> '' "
    "AND dir.dir_path IS NOT NULL AND dir.dir_path <> '' "
    "AND dir.dir_key IS NOT NULL AND length(dir.dir_key) > 0");
}

QString completedRunWhereClause()
{
  return QStringLiteral(
    "EXISTS (SELECT 1 FROM scan_runs WHERE scan_runs.id = files.last_seen_run "
    "AND scan_runs.finished_ms > 0)");
}

constexpr QLatin1StringView kPersistedIdentityColumns(
  "files.volume_serial, files.physical_file_id, files.change_time_100ns, "
  "files.link_count, files.reparse_tag");

[[nodiscard]] QString trashPeerLookupSql()
{
  return QStringLiteral(
           "SELECT dir.dir_path || files.leaf_name, dir.dir_key, files.leaf_name, %1, files.file_id "
           "FROM files AS files "
           "CROSS JOIN file_directories AS dir ON dir.dir_id = files.dir_id "
           "WHERE typeof(files.hash) = 'blob' AND length(files.hash) = 32 "
           "AND files.hash = ? AND files.size_bytes = ? AND files.media_type = ? "
           "AND files.width = ? AND files.height = ? AND %2 AND %3 "
           "AND files.file_id > ? "
           "ORDER BY files.file_id ASC LIMIT ?")
    .arg(QString(kPersistedIdentityColumns),
         validPathIdentityWhereClause(),
         completedRunWhereClause());
}

bool cancellationRequested(const TrashService::Request& request)
{
  return request.context.cancellationRequested();
}

int wholeMiB(const qint64 bytes)
{
  return static_cast<int>(
    std::clamp<qint64>(bytes / kProgressMiB, 0, std::numeric_limits<int>::max()));
}

void closeConnection(QSqlDatabase& database, const QString& connectionName)
{
  if (database.isOpen())
  {
    database.close();
  }
  database = QSqlDatabase();
  QSqlDatabase::removeDatabase(connectionName);
}

bool openReadOnlyConnection(
  QSqlDatabase* database,
  QString* connectionName,
  const QString& databasePath,
  QString* errorMessage)
{
  *connectionName =
    QStringLiteral("trash_service_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  *database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), *connectionName);
  database->setDatabaseName(databasePath);
  database->setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
  if (!database->open())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = database->lastError().text();
    }
    closeConnection(*database, *connectionName);
    return false;
  }
  if (!dedup::enableAndVerifyForeignKeys(*database, errorMessage))
  {
    closeConnection(*database, *connectionName);
    return false;
  }
  QSqlQuery pragma(*database);
  pragma.exec(QStringLiteral("PRAGMA busy_timeout = 50"));
  pragma.exec(QStringLiteral("PRAGMA query_only = ON"));
  return true;
}

bool persistedIdentityFromQuery(
  const QSqlQuery& query,
  int firstColumn,
  const qint64 expectedSizeBytes,
  dedup::PhysicalFileIdentity* identity)
{
  if (identity == nullptr || expectedSizeBytes < 0)
  {
    return false;
  }
  identity->volumeSerial =
    dedup::unsignedIdentityValueFromSqlInteger(query.value(firstColumn).toLongLong());
  if (!dedup::fileIdFromBytes(query.value(firstColumn + 1).toByteArray(), &identity->fileId))
  {
    return false;
  }
  identity->changeTime = query.value(firstColumn + 2).toLongLong();
  identity->sizeBytes = static_cast<dedup::FileSize>(expectedSizeBytes);
  identity->linkCount = query.value(firstColumn + 3).toULongLong();
  identity->deletePending = false;
  identity->reparseTag = query.value(firstColumn + 4).toUInt();
  identity->attributes =
    identity->reparseTag == dedup::kNoReparseTag ? 0U : dedup::kFileAttributeReparsePoint;
  // Filesystems such as exFAT may report no NTFS change time. The destructive path still requires
  // volume + file index, size, link count, no-reparse traversal and a fresh SHA-256 before and
  // after the shell move.
  return identity->linkCount != 0 && identity->reparseTag == dedup::kNoReparseTag;
}

bool matchesPersistedIdentity(
  const dedup::PhysicalFileIdentity& current, const dedup::PhysicalFileIdentity& persisted)
{
  return dedup::samePhysicalFile(current, persisted) && current.changeTime == persisted.changeTime
         && current.sizeBytes == persisted.sizeBytes && current.linkCount == persisted.linkCount
         && !current.deletePending && !dedup::isReparsePoint(current.attributes)
         && current.reparseTag == persisted.reparseTag;
}

bool matchesPersistedHashAdmission(
  const dedup::PhysicalFileIdentity& current, const dedup::PhysicalFileIdentity& persisted)
{
  // NTFS can commit a delayed last-access update after the scanner closes its read handle, which
  // moves the change time without touching the file or its content. Let only the same physical
  // object with unchanged structure through to a fresh full SHA-256 check. The newly verified live
  // snapshot is then the identity required for staging and mutation.
  return dedup::samePhysicalFile(current, persisted) && current.sizeBytes == persisted.sizeBytes
         && current.linkCount == persisted.linkCount && !current.deletePending
         && !dedup::isReparsePoint(current.attributes)
         && current.reparseTag == persisted.reparseTag;
}

bool differsOnlyByChangeTime(
  const dedup::PhysicalFileIdentity& before, const dedup::PhysicalFileIdentity& after)
{
  return dedup::samePhysicalFile(before, after) && before.changeTime != after.changeTime
         && before.sizeBytes == after.sizeBytes && before.linkCount == after.linkCount
         && !before.deletePending && !after.deletePending && before.attributes == after.attributes
         && before.reparseTag == after.reparseTag;
}

bool isMissingIdentityError(const dedup::FileIdentityError& error)
{
  return error.code == dedup::FileIdentityErrorCode::PathNotFound;
}

bool isMissingPhysicalIdError(const dedup::FileIdentityError& error)
{
  if (isMissingIdentityError(error))
  {
    return true;
  }
  // OpenFileById returns ERROR_INVALID_PARAMETER for a well-formed extended file ID that no longer
  // resolves, even through a valid NTFS handle. Callers use this only after reopening the no-follow
  // parent, checking its volume and checking the journal's fixed-size file ID.
  return error.code == dedup::FileIdentityErrorCode::OpenFailed
         && error.operation == dedup::FileIdentityOperation::OpenRelative
         && error.nativeErrorDomain == dedup::NativeErrorDomain::Win32
         && error.nativeError == ERROR_INVALID_PARAMETER;
}

bool isUnsupportedPhysicalIdLookupError(const dedup::FileIdentityError& error)
{
  if (error.nativeErrorDomain != dedup::NativeErrorDomain::Win32)
  {
    return false;
  }
  const bool unsupportedCode =
    error.nativeError == ERROR_NOT_SUPPORTED || error.nativeError == ERROR_INVALID_FUNCTION;
  return unsupportedCode
         && ((error.code == dedup::FileIdentityErrorCode::MetadataQueryFailed
              && error.operation == dedup::FileIdentityOperation::QueryFileId)
             || (error.code == dedup::FileIdentityErrorCode::OpenFailed
                 && error.operation == dedup::FileIdentityOperation::OpenRelative));
}

bool fileHasAncestorIdentity(
  const dedup::InspectedFile& file, const dedup::PhysicalFileIdentity& identity)
{
  if (dedup::samePhysicalFile(file.identity, identity))
  {
    return true;
  }
  return std::ranges::any_of(
    file.ancestorIdentities, [&identity](const dedup::PhysicalFileIdentity& ancestor) {
      return dedup::samePhysicalFile(ancestor, identity);
    });
}

std::optional<std::filesystem::path>
  relativeLocatorPath(const QString& scopeLocator, const QString& childLocator)
{
  const QString relativeText = QDir(scopeLocator).relativeFilePath(childLocator);
  if (relativeText.isEmpty() || relativeText == QLatin1StringView(".")) return std::nullopt;
  const std::filesystem::path relative = dedup::nativePath(QDir::toNativeSeparators(relativeText));
  if (
    relative.empty() || relative.is_absolute() || relative.has_root_name()
    || relative.has_root_directory())
  {
    return std::nullopt;
  }
  for (const std::filesystem::path& component : relative)
  {
    if (component == std::filesystem::path(L".") || component == std::filesystem::path(L".."))
    {
      return std::nullopt;
    }
  }
  return relative;
}

std::optional<qsizetype> absoluteOpenHandleReservation(const QString& locator)
{
  const auto normalized = dedup::parseWindowsAbsoluteLocator(QStringView(locator));
  if (!normalized)
  {
    return std::nullopt;
  }
  const qsizetype reservation = dedup::absolutePathHandleReservation(*normalized);
  if (reservation <= 0 || reservation > dedup::OperationHandleBudget::MaximumHandles)
  {
    return std::nullopt;
  }
  return reservation;
}

std::optional<qsizetype> checkedHandleSum(std::initializer_list<qsizetype> values)
{
  qsizetype sum = 0;
  for (const qsizetype value : values)
  {
    if (value < 0 || value > dedup::OperationHandleBudget::MaximumHandles - sum)
    {
      return std::nullopt;
    }
    sum += value;
  }
  return sum;
}

bool leaseCovers(
  const dedup::OperationHandleBudget& budget,
  const dedup::OperationHandleBudget::Lease& lease,
  const qsizetype required) noexcept
{
  return required > 0 && lease.belongsTo(budget) && lease.count() >= required;
}

std::optional<qsizetype> renameTransientHandleReservation(const QString& destination)
{
  return absoluteOpenHandleReservation(destination);
}

std::optional<qsizetype> recoveryFileOpenPeakHandleReservation(const QString& locator)
{
  const std::optional<qsizetype> absolute = absoluteOpenHandleReservation(locator);
  if (!absolute || *absolute >= dedup::OperationHandleBudget::MaximumHandles)
  {
    return std::nullopt;
  }
  // openRecoveryFileForRead holds the absolute parent while it opens a two-handle relative child
  // chain.
  return *absolute + 1;
}

std::optional<qsizetype> recycleAncestryProofHandleReservation(const QString& locator)
{
  const auto normalized = dedup::parseWindowsAbsoluteLocator(QStringView(locator));
  if (!normalized || normalized->kind() != dedup::NormalizedLocator::Kind::Drive)
  {
    return std::nullopt;
  }
  const qsizetype recycledPathHandles = dedup::absolutePathHandleReservation(*normalized);
  const qsizetype recycleRootHandles = 2;
  return checkedHandleSum({recycledPathHandles, recycleRootHandles});
}

std::optional<qsizetype> recycleDestinationVerificationHandleReservation(
  const QString& locator, const dedup::PhysicalFileIdentity::Source identitySource)
{
  const std::optional<qsizetype> openPeak = recoveryFileOpenPeakHandleReservation(locator);
  const std::optional<qsizetype> ancestry = recycleAncestryProofHandleReservation(locator);
  if (!openPeak || !ancestry)
  {
    return std::nullopt;
  }
  // With extended IDs the final proof holds the two-handle destination opened by path plus one
  // OpenFileById handle. Legacy file indexes can't be reopened by ID, so their proof holds two
  // independent no-reparse path opens while it checks the absolute Recycle Bin ancestry.
  const qsizetype finalReopenHandles =
    identitySource == dedup::PhysicalFileIdentity::Source::ExtendedFileId ? 1 : 2;
  const std::optional<qsizetype> finalProof = checkedHandleSum({2, finalReopenHandles, *ancestry});
  return finalProof ? std::optional<qsizetype>(std::max(*openPeak, *finalProof)) : std::nullopt;
}

std::optional<qsizetype> movementHandleReservation(
  const qsizetype peerPathHandles,
  const qsizetype candidatePathHandles,
  const qsizetype scopeProofHandles,
  const qsizetype renameTransientHandles)
{
  if (
    peerPathHandles <= 0 || candidatePathHandles <= 0 || scopeProofHandles <= 0
    || renameTransientHandles <= 0)
  {
    return std::nullopt;
  }
  // Each entry is a separate phase of live handles. Scope proof handles don't overlap the peer's
  // relative rebound, and candidateAuthorized closes before the mutation handle overlaps the
  // absolute rename destination.
  const std::optional<qsizetype> peerPhase =
    checkedHandleSum({peerPathHandles, std::max(peerPathHandles, scopeProofHandles)});
  const std::optional<qsizetype> candidateAuthorizationPhase = checkedHandleSum(
    {peerPathHandles, candidatePathHandles, candidatePathHandles, scopeProofHandles});
  const std::optional<qsizetype> candidateRenamePhase =
    checkedHandleSum({peerPathHandles, candidatePathHandles, renameTransientHandles});
  if (!peerPhase || !candidateAuthorizationPhase || !candidateRenamePhase)
  {
    return std::nullopt;
  }
  return std::max({*peerPhase, *candidateAuthorizationPhase, *candidateRenamePhase});
}

// The candidate phases of movementHandleReservation, for later candidates of a run whose survivor
// is already held under its own path lease.
std::optional<qsizetype> heldSurvivorMovementHandleReservation(
  const qsizetype candidatePathHandles,
  const qsizetype scopeProofHandles,
  const qsizetype renameTransientHandles)
{
  if (candidatePathHandles <= 0 || scopeProofHandles <= 0 || renameTransientHandles <= 0)
  {
    return std::nullopt;
  }
  const std::optional<qsizetype> candidateAuthorizationPhase =
    checkedHandleSum({candidatePathHandles, candidatePathHandles, scopeProofHandles});
  const std::optional<qsizetype> candidateRenamePhase =
    checkedHandleSum({candidatePathHandles, renameTransientHandles});
  if (!candidateAuthorizationPhase || !candidateRenamePhase)
  {
    return std::nullopt;
  }
  return std::max(*candidateAuthorizationPhase, *candidateRenamePhase);
}

std::optional<qsizetype> authorizedOperationHandleReservation(
  const qsizetype pathHandles, const qsizetype maximumScopeHandles)
{
  if (pathHandles <= 0 || maximumScopeHandles <= 0)
  {
    return std::nullopt;
  }

  // The path stays held while the scope proof and the relative rebound run one after the other, so
  // their temporary handles never overlap.
  return checkedHandleSum({pathHandles, std::max(pathHandles, maximumScopeHandles)});
}

std::optional<qsizetype> authorizedOperationHandleReservation(
  const std::filesystem::path& relativePath, const qsizetype maximumScopeHandles)
{
  return authorizedOperationHandleReservation(
    dedup::authorizedPathHandleReservation(relativePath), maximumScopeHandles);
}

// Strict hashing runs on worker threads. Reuse one buffer per thread instead of allocating 8 MiB
// for every file.
QByteArray& strictHashReadBuffer()
{
  thread_local QByteArray buffer;
  if (buffer.size() != static_cast<qsizetype>(kStrictHashReadChunkBytes))
  {
    buffer = QByteArray(static_cast<qsizetype>(kStrictHashReadChunkBytes), Qt::Uninitialized);
  }
  return buffer;
}

QByteArray sha256ForAuthorizedHandle(
  dedup::AuthorizedPath& authorizedPath,
  const dedup::OperationContext& context,
  const std::function<void(qint64)>& onBytesRead = {})
{
  const auto before = authorizedPath.queryOpenedFileIdentity();
  if (!before)
  {
    return {};
  }
  if (!authorizedPath.rewindOpenedFile()) return {};
  QCryptographicHash hash(QCryptographicHash::Sha256);
  QByteArray& buffer = strictHashReadBuffer();
  for (;;)
  {
    if (context.cancellationRequested())
    {
      return {};
    }
    std::span<std::byte> destination(
      reinterpret_cast<std::byte*>(buffer.data()), static_cast<std::size_t>(buffer.size()));
    auto bytesRead = authorizedPath.readOpenedFile(destination);
    if (!bytesRead)
    {
      return {};
    }
    if (*bytesRead == 0)
    {
      break;
    }
    hash.addData(QByteArrayView(buffer.constData(), static_cast<qsizetype>(*bytesRead)));
    if (onBytesRead) onBytesRead(static_cast<qint64>(*bytesRead));
  }
  if (context.cancellationRequested())
  {
    return {};
  }
  const auto after = authorizedPath.queryOpenedFileIdentity();
  return after && dedup::sameContentSnapshot(*before, *after) ? hash.result() : QByteArray();
}

std::uint64_t boundedOutstandingReadBytes(const qint64 sizeBytes, const std::uint64_t limitBytes)
{
  if (limitBytes == 0)
  {
    return 0;
  }
  const std::uint64_t positiveSize =
    sizeBytes > 0 ? static_cast<std::uint64_t>(sizeBytes) : std::uint64_t{1};
  return std::min(positiveSize, limitBytes);
}

QByteArray sha256ForRecoveryHandle(
  dedup::InspectedFile& openedFile,
  const std::atomic_bool* cancellationToken,
  const std::function<void(qint64)>& onBytesRead = {})
{
  const auto before = dedup::queryPhysicalFileHandle(openedFile);
  if (!before || !dedup::rewindPhysicalFileHandle(openedFile)) return {};
  QCryptographicHash hash(QCryptographicHash::Sha256);
  QByteArray& buffer = strictHashReadBuffer();
  for (;;)
  {
    if (cancellationToken != nullptr && cancellationToken->load(std::memory_order_acquire))
    {
      return {};
    }
    std::span<std::byte> destination(
      reinterpret_cast<std::byte*>(buffer.data()), static_cast<std::size_t>(buffer.size()));
    const auto bytesRead = dedup::readPhysicalFileHandle(openedFile, destination);
    if (!bytesRead)
    {
      return {};
    }
    if (*bytesRead == 0)
    {
      break;
    }
    hash.addData(QByteArrayView(buffer.constData(), static_cast<qsizetype>(*bytesRead)));
    if (onBytesRead) onBytesRead(static_cast<qint64>(*bytesRead));
  }
  const auto after = dedup::queryPhysicalFileHandle(openedFile);
  return after && dedup::sameContentSnapshot(*before, *after) ? hash.result() : QByteArray();
}

dedup::FileInspectionResult openRecoveryFileForRead(
  const QString& locator,
  const std::function<void()>& peakHandleObserver = {},
  const dedup::FileContentLeaseMode leaseMode = dedup::FileContentLeaseMode::SharedRead)
{
  const std::filesystem::path path = dedup::nativePath(locator);
  if (path.parent_path().empty() || path.filename().empty())
  {
    return std::unexpected(
      dedup::FileIdentityError{
        dedup::FileIdentityErrorCode::InvalidPath,
        dedup::FileIdentityOperation::OpenRelative,
        dedup::NativeErrorDomain::None,
        0U,
        path,
        std::nullopt});
  }
  auto parent = dedup::inspectPhysicalDirectoryForTraversal(path.parent_path());
  if (!parent) return std::unexpected(parent.error());
  dedup::FileInspectionResult child = dedup::inspectPhysicalChildForRead(
    *parent, path.filename(), {}, leaseMode);
  if (child && peakHandleObserver)
  {
    peakHandleObserver();
  }
  return child;
}

dedup::FileInspectionResult
  handleAdmissionError(const QString& locator, const dedup::FileIdentityOperation operation)
{
  return std::unexpected(
    dedup::FileIdentityError{
      dedup::FileIdentityErrorCode::OpenFailed,
      operation,
      dedup::NativeErrorDomain::None,
      0U,
      dedup::nativePath(locator),
      std::nullopt});
}

using BudgetedInspectionResult = std::expected<BudgetedInspectedFile, dedup::FileIdentityError>;

BudgetedInspectionResult openRecoveryFileForReadBudgeted(
  const QString& locator,
  dedup::OperationHandleBudget& handleBudget,
  bool* handleBudgetExceeded,
  const std::function<void()>& peakHandleObserver = {},
  const dedup::FileContentLeaseMode leaseMode = dedup::FileContentLeaseMode::SharedRead)
{
  const std::optional<qsizetype> peakReservation = recoveryFileOpenPeakHandleReservation(locator);
  dedup::OperationHandleBudget::AcquireResult admission;
  if (peakReservation)
  {
    admission = handleBudget.tryAcquire(*peakReservation);
  }
  if (!peakReservation || !admission)
  {
    if (handleBudgetExceeded != nullptr) *handleBudgetExceeded = true;
    return std::unexpected(
      handleAdmissionError(locator, dedup::FileIdentityOperation::OpenRelative).error());
  }
  dedup::OperationHandleBudget::Lease peakLease = std::move(admission.lease);
  dedup::FileInspectionResult opened =
    openRecoveryFileForRead(locator, peakHandleObserver, leaseMode);
  if (!opened) return std::unexpected(std::move(opened.error()));
  const qsizetype exactHandles = dedup::nativeHandleCount(*opened);
  dedup::OperationHandleBudget::Lease exactLease = peakLease.splitOff(exactHandles);
  if (!exactLease || exactHandles != 2)
  {
    if (handleBudgetExceeded != nullptr) *handleBudgetExceeded = true;
    return std::unexpected(
      handleAdmissionError(locator, dedup::FileIdentityOperation::OpenRelative).error());
  }
  peakLease.release();
  return BudgetedInspectedFile{std::move(exactLease), std::move(*opened)};
}

BudgetedInspectionResult openPhysicalDirectoryBudgeted(
  const QString& locator,
  dedup::OperationHandleBudget& handleBudget,
  bool* handleBudgetExceeded,
  const std::function<void()>& peakHandleObserver = {})
{
  const std::optional<qsizetype> reservation = absoluteOpenHandleReservation(locator);
  dedup::OperationHandleBudget::AcquireResult admission;
  if (reservation)
  {
    admission = handleBudget.tryAcquire(*reservation);
  }
  if (!reservation || !admission)
  {
    if (handleBudgetExceeded != nullptr) *handleBudgetExceeded = true;
    return std::unexpected(
      handleAdmissionError(locator, dedup::FileIdentityOperation::OpenRoot).error());
  }
  dedup::OperationHandleBudget::Lease exactLease = std::move(admission.lease);
  dedup::FileInspectionResult opened =
    dedup::inspectPhysicalDirectoryForTraversal(dedup::nativePath(locator));
  if (!opened) return std::unexpected(std::move(opened.error()));
  if (peakHandleObserver) peakHandleObserver();
  if (dedup::nativeHandleCount(*opened) != *reservation)
  {
    if (handleBudgetExceeded != nullptr) *handleBudgetExceeded = true;
    return std::unexpected(
      handleAdmissionError(locator, dedup::FileIdentityOperation::OpenRoot).error());
  }
  return BudgetedInspectedFile{std::move(exactLease), std::move(*opened)};
}

BudgetedInspectionResult openPhysicalFileByIdBudgeted(
  const dedup::InspectedFile& volumeHandleHint,
  const dedup::FileId128& fileId,
  dedup::OperationHandleBudget& handleBudget,
  bool* handleBudgetExceeded,
  const std::function<void()>& peakHandleObserver = {})
{
  dedup::OperationHandleBudget::AcquireResult admission = handleBudget.tryAcquire(1);
  if (!admission)
  {
    if (handleBudgetExceeded != nullptr) *handleBudgetExceeded = true;
    return std::unexpected(handleAdmissionError(
                             dedup::finalPathString(volumeHandleHint.identity),
                             dedup::FileIdentityOperation::OpenRelative)
                             .error());
  }
  dedup::OperationHandleBudget::Lease exactLease = std::move(admission.lease);
  dedup::FileInspectionResult opened = dedup::inspectPhysicalFileById(volumeHandleHint, fileId);
  if (!opened) return std::unexpected(std::move(opened.error()));
  if (peakHandleObserver) peakHandleObserver();
  if (dedup::nativeHandleCount(*opened) != 1)
  {
    if (handleBudgetExceeded != nullptr) *handleBudgetExceeded = true;
    return std::unexpected(handleAdmissionError(
                             dedup::finalPathString(volumeHandleHint.identity),
                             dedup::FileIdentityOperation::OpenRelative)
                             .error());
  }
  return BudgetedInspectedFile{std::move(exactLease), std::move(*opened)};
}

// Opens a no-reparse directory on the journaled volume as the anchor for OpenFileById. Uses the
// original parent directory first, so a reparse-point parent is refused. Falls back to the drive
// root only when that folder itself was deleted or renamed (PathNotFound). expectedVolumeSerial
// always has to match.
std::optional<BudgetedInspectedFile> openRecoveryVolumeAnchorBudgeted(
  const QString& originalPath,
  const quint64 expectedVolumeSerial,
  dedup::OperationHandleBudget& handleBudget,
  bool* handleBudgetExceeded)
{
  const auto normalized = dedup::parseWindowsAbsoluteLocator(QStringView(originalPath));
  const QString parentPath =
    normalized ? QFileInfo(normalized->lexical()).absolutePath()
               : QFileInfo(originalPath).absolutePath();
  if (handleBudgetExceeded != nullptr) *handleBudgetExceeded = false;
  auto anchor = openPhysicalDirectoryBudgeted(parentPath, handleBudget, handleBudgetExceeded);
  if (
    !anchor && (handleBudgetExceeded == nullptr || !*handleBudgetExceeded)
    && isMissingIdentityError(anchor.error()) && normalized
    && normalized->kind() == dedup::NormalizedLocator::Kind::Drive
    && normalized->lexical().size() >= 3)
  {
    const QString volumeRoot = normalized->lexical().left(3);
    if (volumeRoot.compare(parentPath, Qt::CaseInsensitive) != 0)
    {
      if (handleBudgetExceeded != nullptr) *handleBudgetExceeded = false;
      anchor = openPhysicalDirectoryBudgeted(volumeRoot, handleBudget, handleBudgetExceeded);
    }
  }
  if (!anchor || anchor->file.identity.volumeSerial != expectedVolumeSerial)
  {
    return std::nullopt;
  }
  return std::move(*anchor);
}

QString trashCandidateBatchLookupSql(const int pairCount, const QString& identityColumns)
{
  if (pairCount <= 0)
  {
    return {};
  }
  QStringList valueTuples;
  valueTuples.reserve(pairCount);
  for (int index = 0; index < pairCount; ++index)
  {
    valueTuples.push_back(QStringLiteral("(?,?)"));
  }
  return QStringLiteral(
           "WITH targets(dir_key, leaf_name) AS (VALUES %1) "
           "SELECT dir.dir_key, files.leaf_name, "
           "files.hash, files.size_bytes, files.media_type, files.width, files.height, %2 "
           "FROM targets "
           "CROSS JOIN file_directories AS dir ON dir.dir_key = targets.dir_key "
           "CROSS JOIN files AS files ON files.dir_id = dir.dir_id "
           "AND files.leaf_name = targets.leaf_name "
           "WHERE %3 AND %4")
    .arg(
      valueTuples.join(QLatin1Char(',')),
      identityColumns,
      validPathIdentityWhereClause(),
      completedRunWhereClause());
}

BudgetedInspectionResult renameBudgetedInspectedFile(
  BudgetedInspectedFile& openedFile,
  const QString& destination,
  const dedup::HandleRenamePolicy policy,
  dedup::OperationHandleBudget& handleBudget,
  bool* handleBudgetExceeded,
  const std::function<void()>& peakHandleObserver = {})
{
  const std::optional<qsizetype> reservation = renameTransientHandleReservation(destination);
  dedup::OperationHandleBudget::AcquireResult admission;
  if (reservation)
  {
    admission = handleBudget.tryAcquire(*reservation);
  }
  if (!reservation || !admission)
  {
    if (handleBudgetExceeded != nullptr) *handleBudgetExceeded = true;
    return std::unexpected(
      handleAdmissionError(destination, dedup::FileIdentityOperation::RenameByHandle).error());
  }
  dedup::OperationHandleBudget::Lease transientLease = std::move(admission.lease);
  dedup::FileInspectionResult renamed = dedup::renamePhysicalFileByHandle(
    std::move(openedFile.file),
    dedup::nativePath(destination),
    policy,
    nullptr,
    peakHandleObserver);
  if (!renamed) return std::unexpected(std::move(renamed.error()));
  const qsizetype exactHandles = dedup::nativeHandleCount(*renamed);
  if (
    exactHandles <= 0
    || exactHandles != openedFile.lease.count())
  {
    if (handleBudgetExceeded != nullptr) *handleBudgetExceeded = true;
    return std::unexpected(
      dedup::FileIdentityError{
        dedup::FileIdentityErrorCode::PathChangedAfterMutation,
        dedup::FileIdentityOperation::RenameByHandle,
        dedup::NativeErrorDomain::None,
        0U,
        dedup::nativePath(destination),
        std::nullopt});
  }
  return BudgetedInspectedFile{std::move(openedFile.lease), std::move(*renamed)};
}

QString signatureKey(const PersistedFile& file)
{
  const auto hashHex = dedup::sha256HexFromDigest(QByteArrayView(file.hash));
  if (!hashHex)
  {
    return {};
  }
  return dedup::buildGroupKey(
    *hashHex,
    file.sizeBytes,
    static_cast<dedup::MediaType>(file.mediaType),
    file.width,
    file.height);
}

// Windows deletes a file that is over the limit of its volume, or any file when NukeOnDelete is set,
// instead of moving it to the Recycle Bin. A missing value stays unknown, and then only the question
// from FOF_WANTNUKEWARNING protects the file.
TrashService::RecycleBinLimit recycleBinLimitForPath(const QString& path)
{
  TrashService::RecycleBinLimit limit;
  std::vector<wchar_t> volumeRoot(32'768);
  std::array<wchar_t, 64> volumeName{};
  if (
    !GetVolumePathNameW(
      dedup::nativePath(path).c_str(), volumeRoot.data(), static_cast<DWORD>(volumeRoot.size()))
    || !GetVolumeNameForVolumeMountPointW(
      volumeRoot.data(), volumeName.data(), static_cast<DWORD>(volumeName.size())))
  {
    return limit;
  }
  // The name has the form \\?\Volume{guid}\ and the registry key is {guid}.
  const QString guid =
    QString::fromWCharArray(volumeName.data()).mid(QLatin1StringView("\\\\?\\Volume").size()).chopped(1);
  const std::wstring key =
    (QStringLiteral(
       "Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\BitBucket\\Volume\\")
     + guid)
      .toStdWString();
  const auto readValue = [&key](const wchar_t* name) -> std::optional<DWORD> {
    DWORD value = 0;
    DWORD bytes = sizeof(value);
    if (
      RegGetValueW(
        HKEY_CURRENT_USER, key.c_str(), name, RRF_RT_REG_DWORD, nullptr, &value, &bytes)
      != ERROR_SUCCESS)
    {
      return std::nullopt;
    }
    return value;
  };
  limit.disabled = readValue(L"NukeOnDelete").value_or(0) != 0;
  if (const std::optional<DWORD> maxCapacityMiB = readValue(L"MaxCapacity"))
  {
    limit.maxFileBytes = static_cast<qint64>(*maxCapacityMiB) * 1'024 * 1'024;
  }
  return limit;
}

bool validPersistedSignature(const PersistedFile& file)
{
  return dedup::isSha256Digest(QByteArrayView(file.hash))
         && (file.mediaType == static_cast<int>(dedup::MediaType::Photo)
             || file.mediaType == static_cast<int>(dedup::MediaType::Video));
}

void appendUnique(QStringList* paths, QSet<QString>* seen, const QString& path)
{
  if (path.isEmpty() || seen->contains(path))
  {
    return;
  }
  seen->insert(path);
  paths->push_back(path);
}

class ScopedComInitialization final
{
public:
  ScopedComInitialization()
    : m_result(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))
    , m_uninitialize(SUCCEEDED(m_result))
  {}
  ~ScopedComInitialization()
  {
    if (m_uninitialize)
    {
      CoUninitialize();
    }
  }
  [[nodiscard]] bool available() const
  {
    // IFileOperation needs the calling thread in an STA. An existing incompatible apartment never
    // counts as usable.
    return SUCCEEDED(m_result);
  }

private:
  HRESULT m_result = E_FAIL;
  bool m_uninitialize = false;
};

class DeleteProgressSink final : public IFileOperationProgressSink
{
public:
  explicit DeleteProgressSink(
    const dedup::InspectedFile& expectedFile,
    const std::atomic_bool* cancellationToken = nullptr,
    std::function<void()> peakHandleObserver = {},
    std::function<void()> afterPreDeleteAcceptanceForTesting = {})
    : m_expectedFile(&expectedFile)
    , m_expectedIdentity(expectedFile.identity)
    , m_cancellationToken(cancellationToken)
    , m_peakHandleObserver(std::move(peakHandleObserver))
    , m_afterPreDeleteAcceptanceForTesting(
        std::move(afterPreDeleteAcceptanceForTesting))
  {}
  ~DeleteProgressSink()
  {
    if (m_newlyCreatedItem != nullptr)
    {
      m_newlyCreatedItem->Release();
    }
  }

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override
  {
    if (object == nullptr)
    {
      return E_POINTER;
    }
    if (iid == IID_IUnknown || iid == IID_IFileOperationProgressSink)
    {
      *object = static_cast<IFileOperationProgressSink*>(this);
      AddRef();
      return S_OK;
    }
    *object = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override
  {
    return m_references.fetch_add(1, std::memory_order_relaxed) + 1;
  }
  ULONG STDMETHODCALLTYPE Release() override
  {
    const ULONG remaining = m_references.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (remaining == 0)
    {
      delete this;
    }
    return remaining;
  }
  HRESULT STDMETHODCALLTYPE StartOperations() override
  {
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE FinishOperations(HRESULT) override
  {
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE PreRenameItem(DWORD, IShellItem*, LPCWSTR) override
  {
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE
    PostRenameItem(DWORD, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override
  {
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE PreMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override
  {
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE
    PostMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override
  {
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE PreCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override
  {
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE
    PostCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override
  {
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE PreDeleteItem(DWORD flags, IShellItem* item) override
  {
    m_sawPreDelete = true;
    // Without this flag the shell deletes the file for good and FOF_WANTNUKEWARNING doesn't ask.
    // Seen for paths over MAX_PATH on volumes without 8.3 names.
    m_shellWillRecycle = (flags & TSF_DELETE_RECYCLE_IF_POSSIBLE) != 0;
    if (!m_shellWillRecycle)
    {
      return E_ABORT;
    }
    if (m_cancellationToken != nullptr && m_cancellationToken->load(std::memory_order_acquire))
    {
      m_preDeleteAccepted = false;
      return E_ABORT;
    }
    if (item == nullptr || m_expectedFile == nullptr)
    {
      m_preDeleteAccepted = false;
      return E_POINTER;
    }

    PWSTR displayName = nullptr;
    const HRESULT displayResult = item->GetDisplayName(SIGDN_FILESYSPATH, &displayName);
    if (FAILED(displayResult) || displayName == nullptr)
    {
      if (displayName != nullptr) CoTaskMemFree(displayName);
      m_preDeleteAccepted = false;
      return FAILED(displayResult) ? displayResult : E_FAIL;
    }
    const QString shellPath = QString::fromWCharArray(displayName);
    CoTaskMemFree(displayName);

    m_preDeleteAccepted =
      TrashService::shellLocatorMatchesHeldIdentity(
        shellPath, *m_expectedFile, m_peakHandleObserver)
      && dedup::sameContentSnapshot(m_expectedFile->identity, m_expectedIdentity);
    if (m_cancellationToken != nullptr && m_cancellationToken->load(std::memory_order_acquire))
    {
      m_preDeleteAccepted = false;
      return E_ABORT;
    }
    if (m_preDeleteAccepted && m_afterPreDeleteAcceptanceForTesting)
    {
      m_afterPreDeleteAcceptanceForTesting();
      PWSTR reboundDisplayName = nullptr;
      const HRESULT reboundDisplayResult =
        item->GetDisplayName(SIGDN_FILESYSPATH, &reboundDisplayName);
      if (FAILED(reboundDisplayResult) || reboundDisplayName == nullptr)
      {
        if (reboundDisplayName != nullptr) CoTaskMemFree(reboundDisplayName);
        m_preDeleteAccepted = false;
        return FAILED(reboundDisplayResult) ? reboundDisplayResult : E_FAIL;
      }
      const QString reboundPath = QString::fromWCharArray(reboundDisplayName);
      CoTaskMemFree(reboundDisplayName);
      m_preDeleteAccepted = TrashService::shellLocatorMatchesHeldIdentity(
        reboundPath, *m_expectedFile, m_peakHandleObserver);
      if (!m_preDeleteAccepted)
      {
        return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
      }
    }
    return m_preDeleteAccepted ? S_OK : HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
  }
  HRESULT STDMETHODCALLTYPE
    PostDeleteItem(DWORD, IShellItem*, HRESULT deleteResult, IShellItem* newlyCreatedItem) override
  {
    if (m_sawDelete)
    {
      m_ambiguousDeleteCallback = true;
    }
    m_sawDelete = true;
    m_deleteResult = deleteResult;
    if (newlyCreatedItem != nullptr && m_newlyCreatedItem == nullptr)
    {
      newlyCreatedItem->AddRef();
      m_newlyCreatedItem = newlyCreatedItem;
    }
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE PreNewItem(DWORD, IShellItem*, LPCWSTR) override
  {
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE
    PostNewItem(DWORD, IShellItem*, LPCWSTR, LPCWSTR, DWORD, HRESULT, IShellItem*) override
  {
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE UpdateProgress(UINT, UINT) override
  {
    return m_cancellationToken != nullptr && m_cancellationToken->load(std::memory_order_acquire)
             ? E_ABORT
             : S_OK;
  }
  HRESULT STDMETHODCALLTYPE ResetTimer() override
  {
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE PauseTimer() override
  {
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE ResumeTimer() override
  {
    return S_OK;
  }

  [[nodiscard]] bool itemSucceeded() const
  {
    return m_sawPreDelete && m_preDeleteAccepted && m_sawDelete && !m_ambiguousDeleteCallback
           && SUCCEEDED(m_deleteResult) && m_newlyCreatedItem != nullptr;
  }
  [[nodiscard]] bool itemDeletedPermanently() const
  {
    return m_preDeleteAccepted && m_sawDelete && !m_ambiguousDeleteCallback
           && SUCCEEDED(m_deleteResult) && m_newlyCreatedItem == nullptr;
  }
  [[nodiscard]] bool preDeleteAccepted() const
  {
    return m_sawPreDelete && m_preDeleteAccepted;
  }
  [[nodiscard]] bool shellWillRecycle() const
  {
    return m_shellWillRecycle;
  }
  [[nodiscard]] std::optional<QString> newlyCreatedPath() const
  {
    if (m_newlyCreatedItem == nullptr)
    {
      return std::nullopt;
    }
    PWSTR displayName = nullptr;
    const HRESULT result = m_newlyCreatedItem->GetDisplayName(SIGDN_FILESYSPATH, &displayName);
    if (FAILED(result) || displayName == nullptr)
    {
      if (displayName != nullptr)
      {
        CoTaskMemFree(displayName);
      }
      return std::nullopt;
    }
    QString path = QString::fromWCharArray(displayName);
    CoTaskMemFree(displayName);
    return path.isEmpty() ? std::nullopt : std::optional<QString>(std::move(path));
  }

private:
  std::atomic<ULONG> m_references{1};
  const dedup::InspectedFile* m_expectedFile = nullptr;
  dedup::PhysicalFileIdentity m_expectedIdentity;
  const std::atomic_bool* m_cancellationToken = nullptr;
  std::function<void()> m_peakHandleObserver;
  std::function<void()> m_afterPreDeleteAcceptanceForTesting;
  bool m_sawPreDelete = false;
  bool m_shellWillRecycle = true;
  bool m_preDeleteAccepted = false;
  bool m_sawDelete = false;
  bool m_ambiguousDeleteCallback = false;
  HRESULT m_deleteResult = E_PENDING;
  IShellItem* m_newlyCreatedItem = nullptr;
};

QString hresultText(HRESULT result)
{
  return QStringLiteral("0x%1").arg(
    static_cast<qulonglong>(static_cast<unsigned long>(result)), 8, 16, QLatin1Char('0'));
}

bool heldIdentityIsInVolumeRecycleBin(
  const dedup::InspectedFile& openedFile,
  const dedup::OperationHandleBudget& handleBudget,
  const dedup::OperationHandleBudget::Lease& transientReservation,
  const std::function<void()>& peakHandleObserver = {})
{
  const auto currentIdentity = dedup::queryPhysicalFileHandle(openedFile);
  if (
    !currentIdentity || !dedup::sameObjectAfterHandleRename(openedFile.identity, *currentIdentity))
  {
    return false;
  }
  const auto currentLocator =
    dedup::parseWindowsAbsoluteLocator(QStringView(dedup::finalPathString(*currentIdentity)));
  if (!currentLocator || currentLocator->kind() != dedup::NormalizedLocator::Kind::Drive)
  {
    return false;
  }
  const std::optional<qsizetype> requiredReservation =
    recycleAncestryProofHandleReservation(currentLocator->lexical());
  if (
    !requiredReservation || !leaseCovers(handleBudget, transientReservation, *requiredReservation))
  {
    return false;
  }
  const QString rootPrefix = currentLocator->lexical().left(3);
  if (
    rootPrefix.size() != 3
    || !currentLocator->lexical().startsWith(
      rootPrefix + QStringLiteral("$Recycle.Bin/"), Qt::CaseInsensitive))
  {
    return false;
  }

  const QString recycleRootPath = rootPrefix + QStringLiteral("$Recycle.Bin");
  auto recycleRoot =
    dedup::inspectPhysicalDirectoryForTraversal(dedup::nativePath(recycleRootPath));
  auto rebound = dedup::inspectPhysicalFile(dedup::nativePath(currentLocator->nativeText()));
  if (recycleRoot && rebound && peakHandleObserver)
  {
    peakHandleObserver();
  }
  return recycleRoot && rebound
         && recycleRoot->identity.volumeSerial == currentIdentity->volumeSerial
         && dedup::sameContentSnapshot(rebound->identity, *currentIdentity)
         && fileHasAncestorIdentity(*rebound, recycleRoot->identity);
}

bool recycledFileMatchesExpected(
  const QString& recycledPath,
  const dedup::InspectedFile& volumeHandleHint,
  const dedup::PhysicalFileIdentity& expectedIdentity,
  const QByteArrayView expectedSha256,
  const std::atomic_bool* cancellationToken,
  const dedup::OperationHandleBudget& handleBudget,
  const dedup::OperationHandleBudget::Lease& verificationReservation,
  const std::function<void()>& peakHandleObserver,
  const std::function<void()>& destinationHashObserver,
  const std::function<void(qint64)>& destinationBytesRead,
  QString* errorMessage)
{
  const std::optional<qsizetype> requiredReservation =
    recycleDestinationVerificationHandleReservation(recycledPath, expectedIdentity.source);
  if (
    !requiredReservation
    || !leaseCovers(handleBudget, verificationReservation, *requiredReservation))
  {
    *errorMessage =
      QStringLiteral("The shell-reported Recycle Bin locator exceeds its admitted handle proof.");
    return false;
  }
  auto recycled = openRecoveryFileForRead(recycledPath, peakHandleObserver);
  if (!recycled)
  {
    *errorMessage =
      QStringLiteral(
        "The shell-reported Recycle Bin object could not be opened without following reparses "
        "(code=%1, native=%2).")
        .arg(static_cast<int>(recycled.error().code))
        .arg(recycled.error().nativeError);
    return false;
  }
  const dedup::PhysicalFileIdentity& destinationIdentity = recycled->identity;
  if (
    destinationIdentity.source != expectedIdentity.source
    || !dedup::samePhysicalFile(destinationIdentity, expectedIdentity)
    || destinationIdentity.sizeBytes != expectedIdentity.sizeBytes
    || destinationIdentity.linkCount != expectedIdentity.linkCount
    || destinationIdentity.attributes != expectedIdentity.attributes
    || destinationIdentity.reparseTag != expectedIdentity.reparseTag
    || destinationIdentity.deletePending)
  {
    *errorMessage = QStringLiteral(
      "The shell-reported Recycle Bin object did not retain the candidate volume, file ID, or "
      "content shape.");
    return false;
  }
  if (!heldIdentityIsInVolumeRecycleBin(
        *recycled, handleBudget, verificationReservation, peakHandleObserver))
  {
    *errorMessage =
      QStringLiteral("The shell-reported destination was not physically bound below $Recycle.Bin.");
    return false;
  }

  // With extended file IDs the object stays the same across the shell move, and its content was
  // already pinned by the strict digest, write-denied staging and the PreDeleteItem snapshot check,
  // so hashing it again proves nothing. Legacy FAT-family indexes and attributes can change on
  // recycle, so there the digest ties the destination to the verified bytes.
  if (expectedIdentity.source != dedup::PhysicalFileIdentity::Source::ExtendedFileId)
  {
    if (destinationHashObserver) destinationHashObserver();
    const QByteArray digest =
      sha256ForRecoveryHandle(*recycled, cancellationToken, destinationBytesRead);
    if (!dedup::isSha256Digest(QByteArrayView(digest)) || digest != expectedSha256)
    {
      *errorMessage =
        cancellationToken != nullptr && cancellationToken->load(std::memory_order_acquire)
          ? QStringLiteral("Recycle verification was cancelled while hashing the destination.")
          : QStringLiteral("The Recycle Bin object did not match the candidate SHA-256 digest.");
      return false;
    }
  }

  if (expectedIdentity.source == dedup::PhysicalFileIdentity::Source::ExtendedFileId)
  {
    auto byId = dedup::inspectPhysicalFileById(volumeHandleHint, expectedIdentity.fileId);
    if (byId && peakHandleObserver)
    {
      peakHandleObserver();
    }
    if (
      !byId || byId->identity.source != dedup::PhysicalFileIdentity::Source::ExtendedFileId
      || !dedup::sameContentSnapshot(byId->identity, recycled->identity)
      || !heldIdentityIsInVolumeRecycleBin(
        *byId, handleBudget, verificationReservation, peakHandleObserver))
    {
      *errorMessage = QStringLiteral(
        "Final by-ID Recycle Bin revalidation did not match the hashed destination object.");
      return false;
    }
    const auto finalIdentity = dedup::queryPhysicalFileHandle(*byId);
    if (!finalIdentity || !dedup::sameContentSnapshot(*finalIdentity, recycled->identity))
    {
      *errorMessage =
        QStringLiteral("The Recycle Bin object changed after final by-ID revalidation.");
      return false;
    }
    return true;
  }

  if (expectedIdentity.source != dedup::PhysicalFileIdentity::Source::LegacyFileIndex)
  {
    *errorMessage =
      QStringLiteral("The shell-reported Recycle Bin object has no supported identity proof.");
    return false;
  }

  auto finalByLocator = openRecoveryFileForRead(recycledPath, peakHandleObserver);
  if (
    !finalByLocator
    || finalByLocator->identity.source != dedup::PhysicalFileIdentity::Source::LegacyFileIndex
    || !dedup::sameContentSnapshot(finalByLocator->identity, recycled->identity)
    || !heldIdentityIsInVolumeRecycleBin(
      *finalByLocator, handleBudget, verificationReservation, peakHandleObserver))
  {
    *errorMessage = QStringLiteral(
      "Final no-reparse Recycle Bin locator revalidation did not match the hashed destination "
      "object.");
    return false;
  }
  const auto finalIdentity = dedup::queryPhysicalFileHandle(*finalByLocator);
  if (
    !finalIdentity || finalIdentity->source != dedup::PhysicalFileIdentity::Source::LegacyFileIndex
    || !dedup::sameContentSnapshot(*finalIdentity, recycled->identity))
  {
    *errorMessage =
      QStringLiteral("The Recycle Bin object changed after final locator revalidation.");
    return false;
  }
  return true;
}

TrashService::RecycleOutcome recycleVerifiedFile(
  const quintptr ownerWindow,
  const QString& path,
  const dedup::InspectedFile& openedFile,
  const QByteArrayView expectedSha256,
  const std::atomic_bool* cancellationToken,
  dedup::OperationHandleBudget& handleBudget,
  const std::function<void()>& peakHandleObserver,
  const std::function<void()>& afterPreDeleteAcceptanceForTesting,
  const std::function<void()>& destinationHashObserver,
  const std::function<void(qint64)>& destinationBytesRead,
  bool* handleBudgetExceeded,
  QString* recycledPath,
  dedup::PhysicalFileIdentity* recycledIdentity,
  QString* errorMessage)
{
  if (recycledPath != nullptr) recycledPath->clear();
  if (recycledIdentity != nullptr) *recycledIdentity = {};
  if (openedFile.contentLeaseMode != dedup::FileContentLeaseMode::SharedReadForMutation)
  {
    *errorMessage =
      QStringLiteral("The candidate file has no shell-compatible mutation lease for recycle.");
    return TrashService::RecycleOutcome::Kept;
  }
  const std::optional<qsizetype> candidateLocatorReservation = absoluteOpenHandleReservation(path);
  dedup::OperationHandleBudget::AcquireResult candidateLocatorAdmission;
  if (candidateLocatorReservation)
  {
    candidateLocatorAdmission = handleBudget.tryAcquire(*candidateLocatorReservation);
  }
  if (!candidateLocatorReservation || !candidateLocatorAdmission)
  {
    if (handleBudgetExceeded != nullptr) *handleBudgetExceeded = true;
    *errorMessage = QStringLiteral("The candidate locator exceeds its native-handle proof admission.");
    return TrashService::RecycleOutcome::Kept;
  }
  dedup::OperationHandleBudget::Lease candidateLocatorLease =
    std::move(candidateLocatorAdmission.lease);
  if (!dedup::refreshPhysicalFileHandle(openedFile))
  {
    *errorMessage = QStringLiteral("The candidate physical identity is no longer at its locator.");
    return TrashService::RecycleOutcome::Kept;
  }
  const QString parentPath = QFileInfo(path).absolutePath();
  const std::optional<qsizetype> parentReservation = absoluteOpenHandleReservation(parentPath);
  dedup::OperationHandleBudget::AcquireResult parentAdmission;
  if (parentReservation)
  {
    parentAdmission = handleBudget.tryAcquire(*parentReservation);
  }
  if (!parentReservation || !parentAdmission)
  {
    if (handleBudgetExceeded != nullptr) *handleBudgetExceeded = true;
    *errorMessage =
      QStringLiteral("The candidate file's parent exceeds the admitted native-handle proof.");
    return TrashService::RecycleOutcome::Kept;
  }
  dedup::OperationHandleBudget::Lease parentLease = std::move(parentAdmission.lease);
  auto volumeHandleHint =
    dedup::inspectPhysicalDirectoryForTraversal(dedup::nativePath(parentPath));
  if (volumeHandleHint && peakHandleObserver)
  {
    peakHandleObserver();
  }
  if (
    !volumeHandleHint || dedup::nativeHandleCount(*volumeHandleHint) != *parentReservation
    || volumeHandleHint->identity.volumeSerial != openedFile.identity.volumeSerial)
  {
    *errorMessage =
      QStringLiteral("The candidate file's no-reparse volume handle hint is unavailable.");
    return TrashService::RecycleOutcome::Kept;
  }
  const ScopedComInitialization com;
  if (!com.available())
  {
    *errorMessage = QStringLiteral("Windows recycle operation could not initialize COM.");
    return TrashService::RecycleOutcome::Kept;
  }

  const QString nativePath = QDir::toNativeSeparators(QFileInfo(path).absoluteFilePath());
  IShellItem* item = nullptr;
  IFileOperation* operation = nullptr;
  auto* sink = new DeleteProgressSink(
    openedFile,
    cancellationToken,
    peakHandleObserver,
    afterPreDeleteAcceptanceForTesting);
  HRESULT result = SHCreateItemFromParsingName(
    reinterpret_cast<const wchar_t*>(nativePath.utf16()), nullptr, IID_PPV_ARGS(&item));
  if (SUCCEEDED(result))
  {
    auto boundIdentity = dedup::inspectPhysicalFile(dedup::nativePath(path));
    if (boundIdentity && peakHandleObserver)
    {
      peakHandleObserver();
    }
    if (
      !boundIdentity || !dedup::sameContentSnapshot(boundIdentity->identity, openedFile.identity)
      || boundIdentity->identity.source != openedFile.identity.source)
    {
      result = HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
      *errorMessage = QStringLiteral("Shell binding no longer identifies the candidate file.");
    }
  }
  if (SUCCEEDED(result))
  {
    result = CoCreateInstance(
      CLSID_FileOperation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&operation));
  }
  if (SUCCEEDED(result))
  {
    // Without FOF_WANTNUKEWARNING Windows deletes a file it can't recycle for good and doesn't ask.
    const DWORD flags =
      FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT | FOFX_RECYCLEONDELETE
      | FOF_WANTNUKEWARNING;
    result = operation->SetOperationFlags(flags);
    // Without an owner the question can open behind the app, which then looks stuck. A question
    // owned by a window hidden to the tray would have no taskbar button.
    if (const HWND owner = reinterpret_cast<HWND>(ownerWindow); IsWindowVisible(owner) != FALSE)
    {
      static_cast<void>(operation->SetOwnerWindow(owner));
    }
  }
  if (SUCCEEDED(result))
  {
    result = operation->DeleteItem(item, sink);
  }
  if (SUCCEEDED(result))
  {
    result = operation->PerformOperations();
  }
  BOOL aborted = FALSE;
  if (operation != nullptr)
  {
    operation->GetAnyOperationsAborted(&aborted);
    operation->Release();
  }
  if (item != nullptr)
  {
    item->Release();
  }
  const bool itemSucceeded = sink->itemSucceeded();
  const bool itemDeletedPermanently = sink->itemDeletedPermanently();
  const bool preDeleteAccepted = sink->preDeleteAccepted();
  const bool shellWillRecycle = sink->shellWillRecycle();
  const std::optional<QString> newlyCreatedPath = sink->newlyCreatedPath();
  sink->Release();
  candidateLocatorLease.release();

  const bool pathGone = !QFileInfo::exists(path);
  const dedup::PhysicalIdentityResult movedHeldIdentity =
    dedup::queryPhysicalFileHandle(openedFile);
  FILE_STANDARD_INFO heldInformation{};
  if (
    SUCCEEDED(result) && aborted == FALSE && itemDeletedPermanently && pathGone
    && GetFileInformationByHandleEx(
         reinterpret_cast<HANDLE>(openedFile.handle.get()),
         FileStandardInfo,
         &heldInformation,
         sizeof(heldInformation))
         != FALSE
    && heldInformation.DeletePending != FALSE)
  {
    return TrashService::RecycleOutcome::DeletedPermanently;
  }
  if (
    result == COPYENGINE_E_USER_CANCELLED
    && (cancellationToken == nullptr || !cancellationToken->load(std::memory_order_acquire)))
  {
    *errorMessage = QStringLiteral(
      "Windows could only delete this file permanently, and you chose to keep it");
    return TrashService::RecycleOutcome::Kept;
  }
  const bool heldIdentityContinuous =
    movedHeldIdentity
    && dedup::sameObjectAfterHandleRename(openedFile.identity, *movedHeldIdentity);
  if (!heldIdentityContinuous && errorMessage->isEmpty())
  {
    *errorMessage =
      movedHeldIdentity
        ? QStringLiteral(
            "The held legacy identity did not remain continuous across shell recycle "
            "(beforeSource=%1, afterSource=%2, beforeVolume=%3, afterVolume=%4, "
            "beforeSize=%5, afterSize=%6, beforeDelete=%7, afterDelete=%8).")
            .arg(static_cast<int>(openedFile.identity.source))
            .arg(static_cast<int>(movedHeldIdentity->source))
            .arg(openedFile.identity.volumeSerial)
            .arg(movedHeldIdentity->volumeSerial)
            .arg(openedFile.identity.sizeBytes)
            .arg(movedHeldIdentity->sizeBytes)
            .arg(openedFile.identity.deletePending)
            .arg(movedHeldIdentity->deletePending)
        : QStringLiteral("The held identity could not be queried after shell recycle.");
  }
  dedup::OperationHandleBudget::AcquireResult verificationAdmission;
  std::optional<qsizetype> verificationReservation;
  if (newlyCreatedPath)
  {
    verificationReservation = recycleDestinationVerificationHandleReservation(
      *newlyCreatedPath, openedFile.identity.source);
    if (verificationReservation)
    {
      verificationAdmission = handleBudget.tryAcquire(*verificationReservation);
    }
    if (!verificationReservation || !verificationAdmission)
    {
      if (handleBudgetExceeded != nullptr) *handleBudgetExceeded = true;
      *errorMessage =
        QStringLiteral("The Recycle Bin destination exceeds the admitted native-handle proof.");
    }
  }
  dedup::OperationHandleBudget::Lease verificationLease = std::move(verificationAdmission.lease);
  const bool authorizedIdentityMovedToRecycle =
    verificationReservation && verificationLease
    && heldIdentityIsInVolumeRecycleBin(
      openedFile, handleBudget, verificationLease, peakHandleObserver);
  const bool destinationVerified = newlyCreatedPath.has_value() && verificationReservation
                                   && verificationLease && heldIdentityContinuous
                                   && recycledFileMatchesExpected(
                                     *newlyCreatedPath,
                                     *volumeHandleHint,
                                     *movedHeldIdentity,
                                     expectedSha256,
                                     cancellationToken,
                                     handleBudget,
                                     verificationLease,
                                     peakHandleObserver,
                                     destinationHashObserver,
                                     destinationBytesRead,
                                     errorMessage);
  if (
    SUCCEEDED(result) && aborted == FALSE && itemSucceeded && pathGone
    && authorizedIdentityMovedToRecycle && destinationVerified)
  {
    if (recycledPath != nullptr) *recycledPath = *newlyCreatedPath;
    if (recycledIdentity != nullptr) *recycledIdentity = *movedHeldIdentity;
    return TrashService::RecycleOutcome::Recycled;
  }
  if (!shellWillRecycle)
  {
    *errorMessage = QStringLiteral(
      "Windows can't move this file to the Recycle Bin. Its path may be too long.");
  }
  else if (aborted != FALSE)
  {
    *errorMessage = QStringLiteral("Windows recycle operation was aborted.");
  }
  else if (!itemSucceeded)
  {
    *errorMessage =
      preDeleteAccepted
        ? QStringLiteral("Windows shell did not confirm the item recycle result.")
        : QStringLiteral("Windows shell item identity changed before the recycle callback.");
  }
  else if (!pathGone)
  {
    *errorMessage = QStringLiteral("Recycle postcondition failed; the original path still exists.");
  }
  else if (!newlyCreatedPath.has_value())
  {
    *errorMessage =
      QStringLiteral("Windows shell did not identify the newly created Recycle Bin object.");
  }
  else if (!destinationVerified)
  {
    if (errorMessage->isEmpty())
    {
      *errorMessage = QStringLiteral("Recycle destination verification failed.");
    }
  }
  else if (!authorizedIdentityMovedToRecycle)
  {
    *errorMessage =
      QStringLiteral("The held candidate identity was not physically bound below $Recycle.Bin.");
  }
  else
  {
    *errorMessage =
      QStringLiteral("Windows recycle operation failed (%1).").arg(hresultText(result));
  }
  return TrashService::RecycleOutcome::Kept;
}

qsizetype processHandleCountForTesting()
{
  DWORD count = 0;
  return GetProcessHandleCount(GetCurrentProcess(), &count) != FALSE ? static_cast<qsizetype>(count)
                                                                     : qsizetype{-1};
}

std::optional<std::vector<dedup::NativeFileHandle>>
  allocateKernelHandlesForTesting(const qsizetype count)
{
  if (count < 0) return std::nullopt;
  std::vector<dedup::NativeFileHandle> handles;
  handles.reserve(static_cast<std::size_t>(count));
  for (qsizetype index = 0; index < count; ++index)
  {
    const HANDLE eventHandle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (eventHandle == nullptr) return std::nullopt;
    handles.emplace_back(
      reinterpret_cast<dedup::NativeFileHandle::native_handle_type>(eventHandle));
  }
  return handles;
}

TrashService::RouteHandleBudgetMetrics exerciseSingleHandleAdmissionForTesting(
  const std::optional<qsizetype> required, const qsizetype limit)
{
  TrashService::RouteHandleBudgetMetrics metrics;
  if (!required) return metrics;
  metrics.requiredHandles = *required;

  dedup::OperationHandleBudget budget(0, limit);
  metrics.processHandleBaseline = processHandleCountForTesting();
  metrics.processHandlePeak = metrics.processHandleBaseline;
  dedup::OperationHandleBudget::AcquireResult admission = budget.tryAcquire(*required);
  if (admission)
  {
    auto kernelHandles = allocateKernelHandlesForTesting(*required);
    if (kernelHandles)
    {
      metrics.processHandlePeak = processHandleCountForTesting();
      metrics.admitted = true;
      kernelHandles->clear();
    }
    admission.lease.release();
  }
  metrics.peakLiveHandles = budget.telemetry().peakLiveHandles;
  metrics.processHandleFinal = processHandleCountForTesting();
  return metrics;
}

}  // namespace

bool TrashService::shellLocatorMatchesHeldIdentity(
  const QString& locator,
  const dedup::InspectedFile& heldFile,
  const std::function<void()>& peakHandleObserver)
{
  const auto heldIdentity = dedup::refreshPhysicalFileHandle(heldFile);
  const auto locatorIdentity = dedup::inspectPhysicalFile(dedup::nativePath(locator));
  if (locatorIdentity && peakHandleObserver)
  {
    peakHandleObserver();
  }
  return heldIdentity && locatorIdentity
         && dedup::sameContentSnapshot(*heldIdentity, heldFile.identity)
         && dedup::sameContentSnapshot(locatorIdentity->identity, heldFile.identity);
}

bool TrashService::recycleApartmentAvailableForCurrentThread()
{
  const ScopedComInitialization com;
  return com.available();
}

bool TrashService::exercisePreDeleteItemForTesting(
  const QString& shellLocator,
  const dedup::InspectedFile& heldFile,
  const std::atomic_bool* cancellationToken,
  std::function<void()> afterPreDeleteAcceptanceForTesting,
  const bool shellWillRecycle)
{
  const ScopedComInitialization com;
  if (!com.available()) return false;
  const QString nativePath = QDir::toNativeSeparators(QFileInfo(shellLocator).absoluteFilePath());
  IShellItem* item = nullptr;
  const HRESULT itemResult = SHCreateItemFromParsingName(
    reinterpret_cast<const wchar_t*>(nativePath.utf16()), nullptr, IID_PPV_ARGS(&item));
  if (FAILED(itemResult) || item == nullptr) return false;
  auto* sink = new DeleteProgressSink(
    heldFile,
    cancellationToken,
    {},
    std::move(afterPreDeleteAcceptanceForTesting));
  const HRESULT callbackResult =
    sink->PreDeleteItem(shellWillRecycle ? TSF_DELETE_RECYCLE_IF_POSSIBLE : TSF_NORMAL, item);
  const bool accepted = SUCCEEDED(callbackResult) && sink->preDeleteAccepted();
  sink->Release();
  item->Release();
  return accepted;
}

bool TrashService::recyclePostconditionMatchesHeldIdentityForTesting(
  const dedup::InspectedFile& heldFile)
{
  const auto current = dedup::queryPhysicalFileHandle(heldFile);
  if (!current) return false;
  const std::optional<qsizetype> required =
    recycleAncestryProofHandleReservation(dedup::finalPathString(*current));
  if (!required) return false;
  dedup::OperationHandleBudget budget;
  dedup::OperationHandleBudget::AcquireResult admission = budget.tryAcquire(*required);
  return admission && heldIdentityIsInVolumeRecycleBin(heldFile, budget, admission.lease);
}

TrashService::RouteHandleBudgetMetrics TrashService::exerciseMovementRouteHandleBudgetForTesting(
  const qsizetype peerPathHandles,
  const qsizetype candidatePathHandles,
  const qsizetype scopeProofHandles,
  const qsizetype absoluteDestinationHandles,
  const qsizetype limit)
{
  const std::optional<qsizetype> required = movementHandleReservation(
    peerPathHandles, candidatePathHandles, scopeProofHandles, absoluteDestinationHandles);
  return exerciseSingleHandleAdmissionForTesting(required, limit);
}

TrashService::RouteHandleBudgetMetrics TrashService::exerciseAuthorizedRouteHandleBudgetForTesting(
  const qsizetype pathHandles, const qsizetype scopeProofHandles, const qsizetype limit)
{
  return exerciseSingleHandleAdmissionForTesting(
    authorizedOperationHandleReservation(pathHandles, scopeProofHandles), limit);
}

TrashService::RouteHandleBudgetMetrics TrashService::exerciseRecycleRouteHandleBudgetForTesting(
  const qsizetype peerPathHandles,
  const qsizetype stagedPathHandles,
  const qsizetype stagedLocatorHandles,
  const qsizetype parentHintHandles,
  const qsizetype destinationVerificationHandles,
  const qsizetype limit)
{
  RouteHandleBudgetMetrics metrics;
  const std::optional<qsizetype> preShellPeak =
    checkedHandleSum({peerPathHandles, stagedPathHandles, stagedLocatorHandles, parentHintHandles});
  const std::optional<qsizetype> verificationPeak = checkedHandleSum(
    {peerPathHandles, stagedPathHandles, parentHintHandles, destinationVerificationHandles});
  if (!preShellPeak || !verificationPeak) return metrics;
  metrics.requiredHandles = std::max(*preShellPeak, *verificationPeak);

  dedup::OperationHandleBudget budget(0, limit);
  metrics.processHandleBaseline = processHandleCountForTesting();
  metrics.processHandlePeak = metrics.processHandleBaseline;
  std::vector<dedup::OperationHandleBudget::Lease> leases;
  leases.reserve(4);
  std::vector<std::vector<dedup::NativeFileHandle>> kernelHandleGroups;
  kernelHandleGroups.reserve(4);
  auto acquire = [&](const qsizetype count) {
    dedup::OperationHandleBudget::AcquireResult admission = budget.tryAcquire(count);
    if (!admission) return false;
    auto kernelHandles = allocateKernelHandlesForTesting(count);
    if (!kernelHandles)
    {
      admission.lease.release();
      return false;
    }
    kernelHandleGroups.push_back(std::move(*kernelHandles));
    metrics.processHandlePeak = std::max(metrics.processHandlePeak, processHandleCountForTesting());
    leases.push_back(std::move(admission.lease));
    return true;
  };
  auto releaseLast = [&]() {
    if (leases.empty()) return;
    kernelHandleGroups.back().clear();
    kernelHandleGroups.pop_back();
    leases.back().release();
    leases.pop_back();
  };

  // Same order as production: hold the peer and staged route leases, overlap the staged locator
  // with the parent hint through PreDeleteItem, then swap the locator proof for the new Recycle Bin
  // destination proof.
  const bool openedPreShell = acquire(peerPathHandles) && acquire(stagedPathHandles)
                              && acquire(stagedLocatorHandles) && acquire(parentHintHandles);
  if (openedPreShell)
  {
    // Parent is the newest group. Move it aside so the locator group can close while the parent
    // stays held.
    dedup::OperationHandleBudget::Lease parentLease = std::move(leases.back());
    leases.pop_back();
    std::vector<dedup::NativeFileHandle> parentHandles = std::move(kernelHandleGroups.back());
    kernelHandleGroups.pop_back();
    releaseLast();
    leases.push_back(std::move(parentLease));
    kernelHandleGroups.push_back(std::move(parentHandles));
    metrics.admitted = acquire(destinationVerificationHandles);
  }

  while (!leases.empty())
    releaseLast();
  metrics.peakLiveHandles = budget.telemetry().peakLiveHandles;
  metrics.processHandleFinal = processHandleCountForTesting();
  return metrics;
}

TrashService::HandleBudgetMetrics TrashService::exerciseHandleBudgetForTesting(
  const qsizetype candidateCount,
  const qsizetype retainedScopeHandles,
  const qsizetype handlesPerCandidate)
{
  HandleBudgetMetrics metrics;
  if (candidateCount < 0 || retainedScopeHandles < 0 || handlesPerCandidate <= 0)
  {
    metrics.exhausted = true;
    return metrics;
  }

  dedup::OperationHandleBudget budget(retainedScopeHandles);
  auto processHandleCount = []() -> qsizetype {
    DWORD count = 0;
    return GetProcessHandleCount(GetCurrentProcess(), &count) != FALSE
             ? static_cast<qsizetype>(count)
             : qsizetype{-1};
  };
  auto allocateKernelHandles =
    [](const qsizetype count) -> std::optional<std::vector<dedup::NativeFileHandle>> {
    std::vector<dedup::NativeFileHandle> handles;
    handles.reserve(static_cast<std::size_t>(count));
    for (qsizetype index = 0; index < count; ++index)
    {
      const HANDLE eventHandle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
      if (eventHandle == nullptr) return std::nullopt;
      handles.emplace_back(
        reinterpret_cast<dedup::NativeFileHandle::native_handle_type>(eventHandle));
    }
    return handles;
  };
  metrics.processHandleBaseline = processHandleCount();
  auto retainedKernelHandles = allocateKernelHandles(retainedScopeHandles);
  if (!retainedKernelHandles)
  {
    metrics.exhausted = true;
    metrics.processHandleFinal = processHandleCount();
    return metrics;
  }
  metrics.processHandlePeak = processHandleCount();
  const bool completed = forEachCandidateBatch(
    candidateCount, &metrics.batchesProcessed, [&](const qsizetype begin, const qsizetype end) {
      for (qsizetype index = begin; index < end; ++index)
      {
        dedup::OperationHandleBudget::AcquireResult admission =
          budget.acquire(handlesPerCandidate, static_cast<const std::atomic_bool*>(nullptr));
        if (!admission)
        {
          metrics.exhausted = true;
          return false;
        }
        dedup::OperationHandleBudget::Lease lease = std::move(admission.lease);
        auto candidateKernelHandles = allocateKernelHandles(handlesPerCandidate);
        if (!candidateKernelHandles)
        {
          metrics.exhausted = true;
          return false;
        }
        metrics.processHandlePeak = qMax(metrics.processHandlePeak, processHandleCount());
        ++metrics.candidatesProcessed;
        // As in the real verifier, leases end here: no candidate or survivor handle is held across
        // candidates or batches.
      }
      return true;
    });
  metrics.exhausted = metrics.exhausted || !completed;
  metrics.peakLiveHandles = budget.telemetry().peakLiveHandles;
  retainedKernelHandles->clear();
  metrics.processHandleFinal = processHandleCount();
  return metrics;
}

TrashService::HandleBudgetCancellationMetrics
  TrashService::exerciseDeepHandleBudgetCancellationForTesting()
{
  HandleBudgetCancellationMetrics metrics;
  constexpr qsizetype kRetainedHandles = 100;
  constexpr qsizetype kFirstOperationHandles = 800;
  constexpr qsizetype kBlockedDeepOperationHandles = 200;
  dedup::OperationHandleBudget budget(kRetainedHandles);
  auto firstAdmission =
    budget.acquire(kFirstOperationHandles, static_cast<const std::atomic_bool*>(nullptr));
  if (!firstAdmission) return metrics;
  dedup::OperationHandleBudget::Lease firstLease = std::move(firstAdmission.lease);

  auto processHandleCount = []() -> qsizetype {
    DWORD count = 0;
    return GetProcessHandleCount(GetCurrentProcess(), &count) != FALSE
             ? static_cast<qsizetype>(count)
             : qsizetype{-1};
  };
  metrics.processHandleBaseline = processHandleCount();
  std::vector<dedup::NativeFileHandle> heldHandles;
  heldHandles.reserve(kRetainedHandles + kFirstOperationHandles);
  for (qsizetype index = 0; index < kRetainedHandles + kFirstOperationHandles; ++index)
  {
    const HANDLE handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (handle == nullptr) return metrics;
    heldHandles.emplace_back(reinterpret_cast<dedup::NativeFileHandle::native_handle_type>(handle));
  }

  std::atomic_bool cancel{false};
  std::promise<dedup::OperationHandleBudget::AcquireOutcome> outcomePromise;
  auto outcome = outcomePromise.get_future();
  std::jthread waiter([&]() {
    auto blocked = budget.acquire(kBlockedDeepOperationHandles, &cancel);
    outcomePromise.set_value(blocked.outcome);
  });
  QElapsedTimer waitForBlock;
  waitForBlock.start();
  while (budget.telemetry().waitingAcquisitions == 0 && waitForBlock.elapsed() < 1'000)
  {
    std::this_thread::yield();
  }
  metrics.waiterBlocked = budget.telemetry().waitingAcquisitions > 0;
  QElapsedTimer cancellationTimer;
  cancellationTimer.start();
  cancel.store(true, std::memory_order_release);
  budget.notifyWaiters();
  waiter.join();
  metrics.cancellationLatencyMs = cancellationTimer.elapsed();
  metrics.cancelled = outcome.get() == dedup::OperationHandleBudget::AcquireOutcome::Cancelled;
  firstLease.release();
  metrics.peakLiveHandles = budget.telemetry().peakLiveHandles;
  heldHandles.clear();
  metrics.processHandleFinal = processHandleCount();
  return metrics;
}

TrashService::Result TrashService::execute(const Request& request)
{
  const dedup::diagnostics::OperationScope operationLogScope(request.context.operationId);
  Result result;
  result.operationId = request.context.operationId;
  result.dataEpoch = request.context.dataEpoch;
  const int candidateCount = static_cast<int>(
    qMin<qsizetype>(request.candidatePaths.size(), std::numeric_limits<int>::max()));

  // Per-operation gate: forward a new stage, a changed 0 or final value, or
  // anything after 250 ms. Strict workers report concurrently.
  QMutex progressGateMutex;
  QElapsedTimer sinceProgressForward;
  sinceProgressForward.start();
  QString forwardedStage;
  int forwardedProcessed = -1;
  int forwardedTotal = -1;
  const auto reportProgress = [&](const int processed, const int total, const QString& stage) {
    if (!request.progressCallback)
    {
      return;
    }
    const int normalizedTotal = qMax(0, total);
    const int normalizedProcessed =
      normalizedTotal > 0 ? qBound(0, processed, normalizedTotal) : qMax(0, processed);
    QMutexLocker locker(&progressGateMutex);
    const bool newBar = stage != forwardedStage;
    const bool advanced =
      normalizedProcessed != forwardedProcessed || normalizedTotal != forwardedTotal;
    const bool boundary = normalizedProcessed == 0 || normalizedProcessed == normalizedTotal;
    // Drop exact repeats so sub-MiB runs don't flood the UI.
    if (
      !newBar
      && (!advanced || (!boundary && !sinceProgressForward.hasExpired(kProgressForwardIntervalMs))))
    {
      return;
    }
    forwardedStage = stage;
    forwardedProcessed = normalizedProcessed;
    forwardedTotal = normalizedTotal;
    sinceProgressForward.restart();
    request.progressCallback(normalizedProcessed, normalizedTotal, stage);
  };

  QElapsedTimer operationTimer;
  operationTimer.start();
  QElapsedTimer stageTimer;
  stageTimer.start();
  // Counts and milliseconds only. Never log a path here.
  const auto logStage = [&](const char* stageName, const QString& counts = QString()) {
    qCInfo(dedup::diagnostics::trash).noquote().nospace()
      << "trash_stage stage=" << stageName << " stage_ms=" << stageTimer.restart()
      << " total_ms=" << operationTimer.elapsed() << (counts.isEmpty() ? "" : " ") << counts;
  };
  logStage(
    "begin",
    QStringLiteral("candidates=%1 included=%2 excluded=%3")
      .arg(candidateCount)
      .arg(request.includedScopes.size())
      .arg(request.excludedScopes.size()));
  reportProgress(0, 0, QStringLiteral("Checking locations"));
  if (request.databasePath.isEmpty() || request.candidatePaths.isEmpty())
  {
    result.verificationDbUnavailable = request.databasePath.isEmpty();
    return result;
  }
  if (cancellationRequested(request))
  {
    result.cancelled = true;
    return result;
  }

  // Protected Windows roots are off limits for the whole process, unlike user exclusions. Check
  // them before the capability probe or any other filesystem access, so a stale result or a
  // directly supplied scope cannot make a system or metadata directory actionable. Only the first
  // component below a volume root counts, so nested user folders with the same name are fine.
  const auto rejectIntrinsicPath = [&](const QString& path, const QString& role) {
    if (!dedup::isIntrinsicProtectedRootFilesystemPath(dedup::nativePath(path)))
    {
      return false;
    }
    result.strictUnsafePaths = request.candidatePaths;
    result.unsafeDuplicateCount = candidateCount;
    result.authorizationInvalid = true;
    result.firstFailurePath = path;
    result.firstFailureError =
      QStringLiteral("%1 is protected by the application's intrinsic Windows safety policy.")
        .arg(role);
    return true;
  };
  for (const QString& path : request.candidatePaths)
  {
    if (rejectIntrinsicPath(path, QStringLiteral("The marked path")))
    {
      return result;
    }
  }
  for (const QString& locator : request.includedScopes)
  {
    if (rejectIntrinsicPath(locator, QStringLiteral("The selected scope")))
    {
      return result;
    }
  }
  for (const QString& locator : request.excludedScopes)
  {
    if (rejectIntrinsicPath(locator, QStringLiteral("The selected exclusion")))
    {
      return result;
    }
  }
  for (const QString& locator : request.locatorOnlyExcludedScopes)
  {
    if (rejectIntrinsicPath(locator, QStringLiteral("The selected exclusion")))
    {
      return result;
    }
  }

  QStringList locatorOnlyExcludedScopes = request.locatorOnlyExcludedScopes;
  locatorOnlyExcludedScopes.removeDuplicates();
  QSet<QByteArray> excludedScopeKeys;
  excludedScopeKeys.reserve(request.excludedScopes.size());
  for (const QString& locator : request.excludedScopes)
  {
    const auto key = dedup::binaryPathKeyForDatabase(QStringView(locator));
    if (key && !key->isEmpty())
    {
      excludedScopeKeys.insert(*key);
    }
  }
  QSet<QByteArray> locatorOnlyExcludedKeys;
  locatorOnlyExcludedKeys.reserve(locatorOnlyExcludedScopes.size());
  for (const QString& locator : locatorOnlyExcludedScopes)
  {
    const auto key = dedup::binaryPathKeyForDatabase(QStringView(locator));
    if (!key || key->isEmpty() || !excludedScopeKeys.contains(*key))
    {
      qWarning().noquote()
        << "Trash authorization rejected an unbound locator-only exclusion:" << locator;
      result.strictUnsafePaths = request.candidatePaths;
      result.unsafeDuplicateCount = candidateCount;
      result.authorizationInvalid = true;
      return result;
    }
    locatorOnlyExcludedKeys.insert(*key);
  }
  const auto underLocatorOnlyExclusion = [&locatorOnlyExcludedScopes](const QString& path) {
    return std::ranges::any_of(
      locatorOnlyExcludedScopes,
      [&path](const QString& excluded) { return dedup::pathContains(excluded, path); });
  };

  std::shared_ptr<DbWriteCoordinator> writeCoordinator = request.writeCoordinator;
  if (!writeCoordinator)
  {
    writeCoordinator = std::shared_ptr<DbWriteCoordinator>(
      new DbWriteCoordinator(request.databasePath), [](DbWriteCoordinator* coordinator) {
        if (coordinator != nullptr)
        {
          static_cast<void>(coordinator->stopAndJoin());
          delete coordinator;
        }
      });
  }
  if (!writeCoordinator->ready())
  {
    const QString error = coordinatorUnavailableText(writeCoordinator);
    result.cachePruneError = error;
    result.journalError = error;
    result.failedPaths = request.candidatePaths;
    return result;
  }

  const auto capabilityForLocator = [&](const QString& locator) {
    dedup::BoundedTrashCapabilityOptions options;
    options.cancellationToken = request.context.cancellationToken;
    // WorkerOccupied is temporary: the controller may still be finishing the capability probe that
    // made this action available. Give it time to end, then run our own probe with its own time
    // limit. A quarantined provider is still refused at once.
    const auto admissionDeadline =
      std::chrono::steady_clock::now()
      + (dedup::BoundedTrashCapabilityOptions::MaximumPlanTimeout * 2);
    dedup::BoundedTrashCapabilityResult capability;
    do
    {
      capability = dedup::boundedTrashCapabilityForLocator(
        options, locator, request.scopeCapabilityResolver);
      if (
        capability.completion
          != dedup::BoundedTrashCapabilityCompletion::WorkerOccupied
        || cancellationRequested(request))
      {
        return capability;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds{5});
    } while (std::chrono::steady_clock::now() < admissionDeadline);
    return capability;
  };
  QStringList trashIncludedScopes;
  QStringList trashExcludedScopes;
  for (const QString& locator : request.includedScopes)
  {
    const dedup::BoundedTrashCapabilityResult capability = capabilityForLocator(locator);
    if (
      capability.completion == dedup::BoundedTrashCapabilityCompletion::Cancelled
      || cancellationRequested(request))
    {
      result.cancelled = true;
      return result;
    }
    if (capability.completed() && capability.capability == dedup::TrashCapability::RecycleBin)
    {
      trashIncludedScopes.push_back(locator);
    }
  }
  for (const QString& locator : request.excludedScopes)
  {
    const auto locatorKey = dedup::binaryPathKeyForDatabase(QStringView(locator));
    if (locatorKey && locatorOnlyExcludedKeys.contains(*locatorKey))
    {
      // Locator-only rules only deny by path text. Opening one here would turn it into a physical
      // authorization root.
      continue;
    }
    const dedup::BoundedTrashCapabilityResult capability = capabilityForLocator(locator);
    if (
      capability.completion == dedup::BoundedTrashCapabilityCompletion::Cancelled
      || cancellationRequested(request))
    {
      result.cancelled = true;
      return result;
    }
    if (!capability.completed() || capability.capability != dedup::TrashCapability::RecycleBin)
    {
      // Skipping an enabled exclusion would let us delete in places the user ruled out. Reject the
      // whole operation before authorization or any filesystem observer sees a locator.
      result.strictUnsafePaths = request.candidatePaths;
      result.unsafeDuplicateCount = candidateCount;
      result.authorizationInvalid = true;
      return result;
    }
    trashExcludedScopes.push_back(locator);
  }
  logStage("capability_probes");
  if (trashIncludedScopes.isEmpty())
  {
    result.strictUnsafePaths = request.candidatePaths;
    result.unsafeDuplicateCount = candidateCount;
    result.authorizationInvalid = true;
    return result;
  }
  if (request.filesystemOpenObserver)
  {
    for (const QString& locator : trashIncludedScopes)
    {
      request.filesystemOpenObserver(locator);
    }
    for (const QString& locator : trashExcludedScopes)
    {
      request.filesystemOpenObserver(locator);
    }
  }

  dedup::ScopeAuthorizationOptions authorizationOptions;
  authorizationOptions.cancellationToken = request.context.cancellationToken;
  const dedup::ScopeAuthorizationResult scopeAuthorization = dedup::authorizePersistedScopes(
    std::move(authorizationOptions),
    trashIncludedScopes,
    trashExcludedScopes,
    request.context.dataEpoch);
  logStage("authorize");
  if (scopeAuthorization.completion != dedup::ScopeAuthorizationCompletion::Completed)
  {
    result.cancelled =
      scopeAuthorization.completion == dedup::ScopeAuthorizationCompletion::Cancelled
      || cancellationRequested(request);
    if (!result.cancelled)
    {
      result.strictUnsafePaths = request.candidatePaths;
      result.unsafeDuplicateCount = candidateCount;
      result.authorizationInvalid = true;
    }
    return result;
  }
  if (
    !scopeAuthorization.quarantinedScopes.isEmpty() || scopeAuthorization.authorizedScopes().empty()
    || !scopeAuthorization.snapshot)
  {
    result.strictUnsafePaths = request.candidatePaths;
    result.unsafeDuplicateCount = candidateCount;
    result.authorizationInvalid = true;
    return result;
  }

  const std::shared_ptr<const dedup::ScopeAuthorizationSnapshot> authorizationSnapshot =
    scopeAuthorization.snapshot;
  const std::shared_ptr<dedup::OperationHandleBudget> handleBudget =
    authorizationSnapshot->handleBudget();
  const qsizetype retainedRootHandles = authorizationSnapshot->retainedHandleReservation();
  const qsizetype maximumScopeHandles =
    dedup::maximumScopeRevalidationHandleReservation(*authorizationSnapshot);
  if (
    !handleBudget || retainedRootHandles >= maximumLiveHandleBudget() || maximumScopeHandles <= 0
    || retainedRootHandles > maximumLiveHandleBudget() - kShellAndDatabaseHandleHeadroom)
  {
    result.strictUnsafePaths = request.candidatePaths;
    result.unsafeDuplicateCount = candidateCount;
    result.handleBudgetExceeded = true;
    result.peakLiveHandles = qMin(retainedRootHandles, maximumLiveHandleBudget());
    return result;
  }
  dedup::OperationHandleBudget::AcquireResult infrastructureHeadroom =
    handleBudget->tryAcquire(kShellAndDatabaseHandleHeadroom);
  if (!infrastructureHeadroom)
  {
    result.strictUnsafePaths = request.candidatePaths;
    result.unsafeDuplicateCount = candidateCount;
    result.handleBudgetExceeded = true;
    return result;
  }
  const qsizetype availableOperationHandles =
    maximumLiveHandleBudget() - retainedRootHandles - kShellAndDatabaseHandleHeadroom;
  std::atomic_bool handleBudgetExceeded{false};
  std::atomic_bool authorizationInvalid{false};

  struct AuthorizedRoute
  {
    qsizetype scopeIndex = -1;
    std::filesystem::path relativePath;
  };

  auto routesForFile = [&](const PersistedFile& file, const bool requireRecycleBin) {
    std::vector<AuthorizedRoute> routes;
    const auto appendRoute =
      [&](const qsizetype scopeIndex, const std::filesystem::path& relativePath) {
        if (
          scopeIndex < 0
          || scopeIndex >= static_cast<qsizetype>(authorizationSnapshot->authorizedScopes().size()))
        {
          return;
        }
        const dedup::AuthorizedScope& scope =
          authorizationSnapshot->authorizedScopes().at(static_cast<std::size_t>(scopeIndex));
        if (
          scope.kind() != dedup::PersistedScopeKind::Included
          || (requireRecycleBin && scope.trashCapability() != dedup::TrashCapability::RecycleBin))
        {
          return;
        }
        routes.push_back(AuthorizedRoute{scopeIndex, relativePath});
      };

    if (file.authorizedScopeIndex >= 0 && !file.authorizedRelativePath.empty())
    {
      appendRoute(file.authorizedScopeIndex, file.authorizedRelativePath);
      return routes;
    }
    for (qsizetype index = 0;
         index < static_cast<qsizetype>(authorizationSnapshot->authorizedScopes().size());
         ++index)
    {
      const dedup::AuthorizedScope& scope =
        authorizationSnapshot->authorizedScopes().at(static_cast<std::size_t>(index));
      if (scope.kind() != dedup::PersistedScopeKind::Included) continue;
      const auto relative = relativeLocatorPath(scope.locator(), file.path);
      if (relative) appendRoute(index, *relative);
    }
    return routes;
  };

  auto openAuthorizedRoute = [&](
                               PersistedFile& file,
                               const AuthorizedRoute& route,
                               dedup::OperationHandleBudget::Lease& retainedHeadroom,
                               const bool requireRecycleBin,
                               bool* missing,
                               const dedup::FileContentLeaseMode contentLeaseMode)
    -> std::optional<dedup::AuthorizedPath> {
    if (missing != nullptr) *missing = false;
    for (qsizetype index = 0;
         index < static_cast<qsizetype>(authorizationSnapshot->authorizedScopes().size());
         ++index)
    {
      const dedup::AuthorizedScope& scope =
        authorizationSnapshot->authorizedScopes().at(static_cast<std::size_t>(index));
      // A candidate is authorized by its own included root. Other included roots cannot widen that,
      // and requiring all of them to stay available would cause unrelated failures on large
      // multi-volume scans. Exclusions are different: every enabled one has to stay bound, because
      // leaving one out would widen what we may delete.
      if (
        index != route.scopeIndex
        && scope.kind() != dedup::PersistedScopeKind::Excluded)
      {
        continue;
      }
      if (request.filesystemOpenObserver)
      {
        request.filesystemOpenObserver(scope.locator());
      }
      const dedup::PhysicalIdentityResult scopeProof =
        dedup::revalidateAuthorizedScopeLocator(*authorizationSnapshot, index, retainedHeadroom);
      if (!scopeProof)
      {
        qWarning().noquote()
          << "Trash authorization scope revalidation failed:"
          << dedup::fileIdentityErrorDescription(scopeProof.error());
        authorizationInvalid.store(true, std::memory_order_release);
        return std::nullopt;
      }
    }
    if (request.filesystemOpenObserver)
    {
      request.filesystemOpenObserver(file.path);
    }
    const qsizetype exactPathHandles = dedup::authorizedPathHandleReservation(route.relativePath);
    dedup::OperationHandleBudget::Lease exactPathReservation =
      retainedHeadroom.splitOff(exactPathHandles);
    if (!exactPathReservation)
    {
      handleBudgetExceeded.store(true, std::memory_order_release);
      return std::nullopt;
    }
    auto opened = dedup::openAuthorizedPathForRead(
      *authorizationSnapshot,
      route.scopeIndex,
      route.relativePath,
      std::move(exactPathReservation),
      contentLeaseMode);
    if (!opened && missing != nullptr && isMissingIdentityError(opened.error()))
    {
      *missing = true;
    }
    if (
      !opened || !dedup::authorizedPathMatchesSnapshot(*opened, *authorizationSnapshot)
      || (requireRecycleBin && opened->trashCapability() != dedup::TrashCapability::RecycleBin)
      || opened->contentLeaseMode() != contentLeaseMode
      || dedup::nativeHandleCount(opened->openedFile()) != exactPathHandles
      || opened->retainedHandleReservation() != exactPathHandles)
    {
      return std::nullopt;
    }
    for (const dedup::AuthorizedScope& excluded : authorizationSnapshot->authorizedScopes())
    {
      if (
        excluded.kind() == dedup::PersistedScopeKind::Excluded
        && fileHasAncestorIdentity(opened->openedFile(), excluded.identity()))
      {
        return std::nullopt;
      }
    }
    if (request.filesystemOpenObserver)
    {
      request.filesystemOpenObserver(file.path);
    }
    const dedup::PhysicalIdentityResult pathProof =
      dedup::revalidateAuthorizedPathLocator(*opened, *authorizationSnapshot, retainedHeadroom);
    if (!pathProof)
    {
      qWarning().noquote()
        << "Trash authorization path revalidation failed:"
        << dedup::fileIdentityErrorDescription(pathProof.error());
      authorizationInvalid.store(true, std::memory_order_release);
      return std::nullopt;
    }
    file.authorizedScopeIndex = route.scopeIndex;
    file.authorizedRelativePath = route.relativePath;
    file.trashCapability = opened->trashCapability();
    return std::move(*opened);
  };

  auto openAuthorizedFile = [&](PersistedFile& file, const bool requireRecycleBin, bool* missing)
    -> std::optional<BudgetedAuthorizedPath> {
    if (missing != nullptr) *missing = false;
    const std::vector<AuthorizedRoute> routes = routesForFile(file, requireRecycleBin);
    for (const AuthorizedRoute& route : routes)
    {
      const std::optional<qsizetype> reservation =
        authorizedOperationHandleReservation(route.relativePath, maximumScopeHandles);
      if (!reservation || *reservation > availableOperationHandles)
      {
        handleBudgetExceeded.store(true, std::memory_order_release);
        return std::nullopt;
      }
      dedup::OperationHandleBudget::AcquireResult admission =
        handleBudget->acquire(*reservation, request.context.cancellationToken.get());
      if (!admission)
      {
        if (
          admission.outcome != dedup::OperationHandleBudget::AcquireOutcome::Cancelled
          && !cancellationRequested(request))
        {
          handleBudgetExceeded.store(true, std::memory_order_release);
        }
        return std::nullopt;
      }
      dedup::OperationHandleBudget::Lease lease = std::move(admission.lease);
      bool routeMissing = false;
      std::optional<dedup::AuthorizedPath> opened =
        openAuthorizedRoute(
          file,
          route,
          lease,
          requireRecycleBin,
          &routeMissing,
          dedup::FileContentLeaseMode::SharedRead);
      if (routeMissing && missing != nullptr) *missing = true;
      if (opened)
      {
        return BudgetedAuthorizedPath{std::move(lease), std::move(*opened)};
      }
      if (authorizationInvalid.load(std::memory_order_acquire)) return std::nullopt;
    }
    return std::nullopt;
  };

  reportProgress(0, 0, QStringLiteral("Reading saved results"));
  QString readConnectionName;
  QSqlDatabase readDatabase;
  QString databaseError;
  if (!openReadOnlyConnection(
        &readDatabase, &readConnectionName, request.databasePath, &databaseError))
  {
    result.verificationDbUnavailable = true;
    result.strictUnsafePaths = request.candidatePaths;
    return result;
  }

  constexpr qsizetype kCandidateLookupBatchSize = 256;
  const QString identityColumns(kPersistedIdentityColumns);
  QSqlQuery fullBatchQuery(readDatabase);
  bool fullBatchQueryPrepared = false;
  const auto closeReadConnection = [&]() {
    fullBatchQuery.finish();
    fullBatchQuery = QSqlQuery();
    closeConnection(readDatabase, readConnectionName);
  };
  {
    QSqlQuery schemaProbeQuery(readDatabase);
    const bool queriesReady =
      schemaProbeQuery.prepare(trashCandidateBatchLookupSql(1, identityColumns));
    schemaProbeQuery.finish();
    if (!queriesReady)
    {
      result.verificationDbUnavailable = true;
      result.strictUnsafePaths = request.candidatePaths;
      closeReadConnection();
      return result;
    }
  }
  logStage("db_open");

  QSet<QByteArray> candidateKeys;
  for (const QString& path : request.candidatePaths)
  {
    const auto key = dedup::binaryPathKeyForDatabase(QStringView(path));
    if (key && !key->isEmpty())
    {
      candidateKeys.insert(*key);
    }
  }
  QSet<QByteArray> unsafeKeys;
  for (const QString& unsafe :
       DatabaseManager::validateTrashCandidatesFromDatabase(
         readDatabase, request.candidatePaths, request.context.cancellationToken.get()))
  {
    const auto key = dedup::binaryPathKeyForDatabase(QStringView(unsafe));
    if (key)
    {
      unsafeKeys.insert(*key);
    }
  }
  logStage("db_validate");
  if (cancellationRequested(request))
  {
    result.cancelled = true;
    closeReadConnection();
    return result;
  }
  // The scanner keeps one cache row per physical file. If a marked path is a hard link of that row,
  // the all-copies check rejects the marked alias, but a later peer query could still take the
  // cached path for an unmarked independent survivor.
  QSet<QString> unresolvedMarkedPhysicalKeys;
  const auto captureUnresolvedMarkedPhysicalIdentity =
    [&](const QString& path, const QByteArray& pathKey) {
      PersistedFile unresolved;
      unresolved.path = path;
      unresolved.pathKey = pathKey;
      bool missing = false;
      if (auto authorized = openAuthorizedFile(unresolved, true, &missing))
      {
        if (const auto identity = authorized->path.queryOpenedFileIdentity())
        {
          unresolvedMarkedPhysicalKeys.insert(dedup::physicalIdentityKey(*identity));
        }
      }
    };

  QHash<QString, QVector<PersistedFile>> candidatesBySignature;
  QSet<QString> staleSeen;
  QHash<quint64, RecycleBinLimit> recycleBinLimitByVolume;
  bool unresolvedMarkedCandidate = false;
  using StrictFailure = TrashService::Result::StrictVerificationFailure;
  const auto strictFailure = [](const QString& path,
                                const StrictFailure::Role role,
                                const StrictFailure::Reason reason) {
    return StrictFailure{path, role, reason};
  };
  struct CachedCandidateRow
  {
    PersistedFile persisted;
    bool identityValid = false;
  };
  int checked = 0;
  reportProgress(0, candidateCount, QStringLiteral("Checking duplicate groups"));
  for (qsizetype chunkStart = 0; chunkStart < request.candidatePaths.size();
       chunkStart += kCandidateLookupBatchSize)
  {
    if (cancellationRequested(request))
    {
      result.cancelled = true;
      break;
    }
    const qsizetype chunkEnd =
      (std::min)(request.candidatePaths.size(), chunkStart + kCandidateLookupBatchSize);

    QVector<dedup::SplitCanonicalFilePath> chunkLookupPairs;
    chunkLookupPairs.reserve(chunkEnd - chunkStart);
    QSet<QByteArray> chunkLookupSeen;
    chunkLookupSeen.reserve(chunkEnd - chunkStart);
    for (qsizetype index = chunkStart; index < chunkEnd; ++index)
    {
      const QString& path = request.candidatePaths.at(index);
      if (dedup::isIntrinsicProtectedRootPath(path.toStdWString())) continue;
      const auto pathKey = dedup::binaryPathKeyForDatabase(QStringView(path));
      if (!pathKey || pathKey->isEmpty()) continue;
      if (underLocatorOnlyExclusion(path) || unsafeKeys.contains(*pathKey)) continue;
      if (chunkLookupSeen.contains(*pathKey)) continue;
      const auto splitKey = dedup::splitCanonicalFilePath(QStringView(path));
      if (!splitKey) continue;
      chunkLookupSeen.insert(*pathKey);
      chunkLookupPairs.push_back(*splitKey);
    }

    QHash<QByteArray, CachedCandidateRow> chunkRowsByPathKey;
    if (!chunkLookupPairs.isEmpty())
    {
      chunkRowsByPathKey.reserve(chunkLookupPairs.size());
      const bool useFullBatch = chunkLookupPairs.size() == kCandidateLookupBatchSize;
      QSqlQuery tailQuery;
      QSqlQuery* activeQuery = nullptr;
      bool batchReady = true;
      if (useFullBatch)
      {
        if (!fullBatchQueryPrepared)
        {
          fullBatchQuery.setForwardOnly(true);
          fullBatchQueryPrepared = fullBatchQuery.prepare(trashCandidateBatchLookupSql(
            static_cast<int>(kCandidateLookupBatchSize), identityColumns));
        }
        batchReady = fullBatchQueryPrepared;
        activeQuery = &fullBatchQuery;
      }
      else
      {
        tailQuery = QSqlQuery(readDatabase);
        tailQuery.setForwardOnly(true);
        batchReady = tailQuery.prepare(trashCandidateBatchLookupSql(
          static_cast<int>(chunkLookupPairs.size()), identityColumns));
        activeQuery = &tailQuery;
      }

      if (batchReady && activeQuery != nullptr)
      {
        int bindIndex = 0;
        for (const dedup::SplitCanonicalFilePath& splitKey : chunkLookupPairs)
        {
          activeQuery->bindValue(bindIndex++, splitKey.dirKey);
          activeQuery->bindValue(bindIndex++, splitKey.leafName);
        }
        if (activeQuery->exec())
        {
          while (activeQuery->next())
          {
            const QByteArray rowPathKey = dedup::composeBinaryPathKey(
              activeQuery->value(0).toByteArray(), activeQuery->value(1).toString());
            CachedCandidateRow row;
            row.persisted.pathKey = rowPathKey;
            row.persisted.hash = activeQuery->value(2).toByteArray();
            row.persisted.sizeBytes = activeQuery->value(3).toLongLong();
            row.persisted.mediaType = activeQuery->value(4).toInt();
            row.persisted.width = activeQuery->value(5).toInt();
            row.persisted.height = activeQuery->value(6).toInt();
            row.identityValid = persistedIdentityFromQuery(
              *activeQuery, 7, row.persisted.sizeBytes, &row.persisted.identity);
            chunkRowsByPathKey.insert(rowPathKey, std::move(row));
          }
        }
        activeQuery->finish();
      }
    }

    for (qsizetype index = chunkStart; index < chunkEnd; ++index)
    {
      const QString& path = request.candidatePaths.at(index);
      if (cancellationRequested(request))
      {
        result.cancelled = true;
        break;
      }
      ++checked;
      reportProgress(checked, candidateCount, QStringLiteral("Checking duplicate groups"));
      if (dedup::isIntrinsicProtectedRootPath(path.toStdWString()))
      {
        result.strictUnsafePaths.push_back(path);
        result.strictVerificationFailures.push_back(strictFailure(
          path, StrictFailure::Role::MarkedFile, StrictFailure::Reason::AuthorizationFailed));
        ++result.unsafeDuplicateCount;
        continue;
      }
      const auto pathKey = dedup::binaryPathKeyForDatabase(QStringView(path));
      if (!pathKey || pathKey->isEmpty())
      {
        result.strictUnsafePaths.push_back(path);
        result.strictVerificationFailures.push_back(strictFailure(
          path, StrictFailure::Role::MarkedFile, StrictFailure::Reason::CachedRecordInvalid));
        ++result.unsafeDuplicateCount;
        continue;
      }

      if (underLocatorOnlyExclusion(path))
      {
        result.strictUnsafePaths.push_back(path);
        result.strictVerificationFailures.push_back(strictFailure(
          path, StrictFailure::Role::MarkedFile, StrictFailure::Reason::AuthorizationFailed));
        ++result.unsafeDuplicateCount;
        continue;
      }

      if (unsafeKeys.contains(*pathKey))
      {
        captureUnresolvedMarkedPhysicalIdentity(path, *pathKey);
        result.strictVerificationFailures.push_back(strictFailure(
          path, StrictFailure::Role::MarkedFile, StrictFailure::Reason::NoIndependentPeer));
        ++result.unsafeDuplicateCount;
        continue;
      }

      const auto splitKey = dedup::splitCanonicalFilePath(QStringView(path));
      if (!splitKey)
      {
        result.strictUnsafePaths.push_back(path);
        result.strictVerificationFailures.push_back(strictFailure(
          path, StrictFailure::Role::MarkedFile, StrictFailure::Reason::CachedRecordInvalid));
        ++result.unsafeDuplicateCount;
        continue;
      }

      const auto cachedIt = chunkRowsByPathKey.constFind(*pathKey);
      if (cachedIt == chunkRowsByPathKey.cend())
      {
        unresolvedMarkedCandidate = true;
        captureUnresolvedMarkedPhysicalIdentity(path, *pathKey);
        result.strictUnsafePaths.push_back(path);
        result.strictVerificationFailures.push_back(strictFailure(
          path, StrictFailure::Role::MarkedFile, StrictFailure::Reason::CachedRecordInvalid));
        ++result.unsafeDuplicateCount;
        continue;
      }
      PersistedFile persisted = cachedIt->persisted;
      persisted.path = path;
      persisted.pathKey = *pathKey;
      const bool identityValid = cachedIt->identityValid;
      if (!identityValid || !validPersistedSignature(persisted))
      {
        result.strictUnsafePaths.push_back(path);
        result.strictVerificationFailures.push_back(strictFailure(
          path, StrictFailure::Role::MarkedFile, StrictFailure::Reason::CachedRecordInvalid));
        continue;
      }
      bool candidateMissing = false;
      auto authorized = openAuthorizedFile(persisted, true, &candidateMissing);
      if (!authorized)
      {
        if (candidateMissing)
        {
          appendUnique(&result.staleCachePaths, &staleSeen, path);
          result.strictVerificationFailures.push_back(strictFailure(
            path, StrictFailure::Role::MarkedFile, StrictFailure::Reason::Missing));
        }
        else
        {
          result.strictUnsafePaths.push_back(path);
          result.strictVerificationFailures.push_back(strictFailure(
            path,
            StrictFailure::Role::MarkedFile,
            StrictFailure::Reason::AuthorizationFailed));
        }
        continue;
      }
      if (!matchesPersistedHashAdmission(authorized->path.openedIdentity(), persisted.identity))
      {
        result.strictUnsafePaths.push_back(path);
        result.strictVerificationFailures.push_back(strictFailure(
          path, StrictFailure::Role::MarkedFile, StrictFailure::Reason::MetadataChanged));
        continue;
      }
      if (authorized->path.openedIdentity().linkCount > 1)
      {
        // A cache row holds only one path of a physical file. Moving a hard-linked candidate could
        // leave an unindexed alias that looks like an independent survivor, or remove the last
        // indexed copy when another marked path is processed. Reject hard-linked candidates before
        // peer selection.
        result.strictUnsafePaths.push_back(path);
        result.strictVerificationFailures.push_back(strictFailure(
          path, StrictFailure::Role::MarkedFile, StrictFailure::Reason::NoIndependentPeer));
        ++result.unsafeDuplicateCount;
        continue;
      }
      const quint64 volumeSerial = persisted.identity.volumeSerial;
      auto limit = recycleBinLimitByVolume.constFind(volumeSerial);
      if (limit == recycleBinLimitByVolume.cend())
      {
        limit = recycleBinLimitByVolume.insert(
          volumeSerial,
          request.recycleBinLimitOverrideForTesting
            ? request.recycleBinLimitOverrideForTesting(path)
            : recycleBinLimitForPath(path));
      }
      if (limit->disabled || (limit->maxFileBytes && persisted.sizeBytes > *limit->maxFileBytes))
      {
        result.strictUnsafePaths.push_back(path);
        result.notRecyclablePaths.push_back(path);
        result.strictVerificationFailures.push_back(strictFailure(
          path,
          StrictFailure::Role::MarkedFile,
          limit->disabled ? StrictFailure::Reason::RecycleBinDisabled
                          : StrictFailure::Reason::TooLargeForRecycleBin));
        continue;
      }
      candidatesBySignature[signatureKey(persisted)].push_back(std::move(persisted));
    }
    if (result.cancelled)
    {
      break;
    }
  }

  QVector<VerificationJob> jobs;
  jobs.reserve(candidatesBySignature.size());
  // The marked set is one decision. If any marked path has no current cache row, move nothing: the
  // other marks could rest on a collapsed hard-link alias or stale group membership. The caller can
  // rescan and retry the remaining marks.
  if (!result.cancelled && !unresolvedMarkedCandidate)
  {
    for (auto it = candidatesBySignature.cbegin(); it != candidatesBySignature.cend(); ++it)
    {
      const QVector<PersistedFile>& candidates = it.value();
      if (candidates.isEmpty())
      {
        continue;
      }
      const PersistedFile& signature = candidates.constFirst();
      VerificationJob job;
      job.candidates = candidates;
      job.hash = signature.hash;
      job.sizeBytes = signature.sizeBytes;
      job.mediaType = signature.mediaType;
      job.width = signature.width;
      job.height = signature.height;
      jobs.push_back(std::move(job));
    }
  }
  closeReadConnection();

  std::shared_ptr<dedup::ResourceGovernor> resourceGovernor = request.resourceGovernor;
  if (!resourceGovernor)
  {
    resourceGovernor = std::make_shared<dedup::ResourceGovernor>();
  }
  QSet<QString> registeredVerificationVolumes;
  QMutex verificationVolumeMutex;
  auto assignVerificationVolume = [&](PersistedFile& file) {
    QMutexLocker locker(&verificationVolumeMutex);
    file.volumeKey = dedup::ResourceGovernor::normalizedVolumeKey(file.path);
    if (file.volumeKey.isEmpty() || registeredVerificationVolumes.contains(file.volumeKey))
    {
      return;
    }
    const dedup::ResourceGovernor::VolumeInfo volumeInfo =
      dedup::ResourceGovernor::defaultVolumeInfoForPath(file.path);
    if (volumeInfo.isValid())
    {
      file.volumeKey = volumeInfo.key;
      static_cast<void>(resourceGovernor->registerVolume(volumeInfo));
    }
    registeredVerificationVolumes.insert(file.volumeKey);
  };
  for (VerificationJob& job : jobs)
  {
    for (PersistedFile& candidate : job.candidates)
    {
      assignVerificationVolume(candidate);
    }
  }
  const dedup::ResourceGovernor::Limits governorLimits = resourceGovernor->limits();
  const std::uint64_t strictQueuedMemoryBytes = std::min(
    static_cast<std::uint64_t>(kStrictHashReadChunkBytes), governorLimits.globalQueuedMemoryBytes);
  const std::atomic_bool* cancellationToken = request.context.cancellationToken.get();

  const int strictTotal =
    std::accumulate(jobs.cbegin(), jobs.cend(), 0, [](int total, const VerificationJob& job) {
      return total + static_cast<int>(job.candidates.size());
    });
  logStage(
    "candidate_check",
    QStringLiteral("checked=%1 accepted=%2 groups=%3")
      .arg(checked)
      .arg(strictTotal)
      .arg(jobs.size()));
  // Each group reads its candidates and one survivor in full.
  qint64 plannedStrictBytes = 0;
  for (const VerificationJob& job : jobs)
  {
    plannedStrictBytes += (job.candidates.size() + 1) * job.sizeBytes;
  }
  const int plannedStrictMiB = qMax(1, wholeMiB(plannedStrictBytes + kProgressMiB - 1));
  const QString verifyingStage = QStringLiteral("Verifying file contents (MiB)");
  // No groups means nothing is read: skip the strict bar rather than flash "0 of 1".
  if (!jobs.isEmpty()) reportProgress(0, plannedStrictMiB, verifyingStage);
  std::atomic_int strictSurvivors{0};
  std::atomic<qsizetype> verificationBatchCount{0};
  QMutex progressMutex;
  // Guarded by progressMutex, so concurrent workers report a monotonic count.
  qint64 strictBytesRead = 0;
  // Also guarded by progressMutex. Extra survivor-search peers and the metadata-only retry read
  // past the plan, so the total grows to stay 1 MiB ahead and the bar is never full mid-read.
  int strictTotalMiB = plannedStrictMiB;
  const auto reportStrictBytes = [&](const qint64 chunkBytes) {
    QMutexLocker locker(&progressMutex);
    strictBytesRead += chunkBytes;
    if (strictBytesRead > plannedStrictBytes)
    {
      strictTotalMiB = qMax(strictTotalMiB, wholeMiB(strictBytesRead) + 1);
    }
    reportProgress(wholeMiB(strictBytesRead), strictTotalMiB, verifyingStage);
  };
  auto strictHashForFile = [&](PersistedFile& file, const bool requireRecycleBin) {
    StrictHashResult hashResult;
    if (cancellationRequested(request))
    {
      hashResult.cancelled = true;
      return hashResult;
    }
    if (underLocatorOnlyExclusion(file.path))
    {
      hashResult.failure = StrictHashResult::Failure::AuthorizationFailed;
      return hashResult;
    }

    dedup::ResourceGovernor::WorkRequest workRequest{
      .workload = dedup::ResourceGovernor::WorkloadClass::StrictVerificationRead,
      .path = file.path,
      .volumeKey = file.volumeKey,
      .queuedMemoryBytes = strictQueuedMemoryBytes,
      .volumeOutstandingBytes =
        boundedOutstandingReadBytes(file.sizeBytes, governorLimits.perVolumeOutstandingBytes),
      .needsReader = true,
    };
    dedup::ResourceGovernor::AcquireResult admission =
      resourceGovernor->reserveWork(workRequest, cancellationToken);
    if (!admission)
    {
      hashResult.cancelled = admission.outcome == dedup::ResourceGovernor::AcquireOutcome::Cancelled
                             || cancellationRequested(request);
      return hashResult;
    }

    dedup::ResourceGovernor::Permit permit = std::move(admission.permit);
    const dedup::ResourceGovernor::AcquireOutcome readerOutcome =
      permit.beginRead(cancellationToken);
    if (readerOutcome != dedup::ResourceGovernor::AcquireOutcome::Acquired)
    {
      hashResult.cancelled = readerOutcome == dedup::ResourceGovernor::AcquireOutcome::Cancelled
                             || cancellationRequested(request);
      return hashResult;
    }

    for (int attempt = 0; attempt < 2; ++attempt)
    {
      // Reopen for the retry so its snapshot starts after the metadata-only change. The first
      // AuthorizedPath would fail its locator proof against the new change time, and the retry
      // could never succeed.
      auto authorized = openAuthorizedFile(file, requireRecycleBin, &hashResult.missing);
      if (!authorized)
      {
        hashResult.cancelled = cancellationRequested(request);
        hashResult.handleBudgetExceeded = handleBudgetExceeded.load(std::memory_order_acquire);
        if (hashResult.missing)
        {
          hashResult.failure = StrictHashResult::Failure::Missing;
        }
        else if (!hashResult.cancelled && !hashResult.handleBudgetExceeded)
        {
          hashResult.failure = StrictHashResult::Failure::AuthorizationFailed;
        }
        return hashResult;
      }
      auto before = authorized->path.queryOpenedFileIdentity();
      if (!before || !matchesPersistedHashAdmission(*before, file.identity))
      {
        hashResult.changedSinceScan = before.has_value();
        hashResult.failure = before ? StrictHashResult::Failure::MetadataChanged
                                    : StrictHashResult::Failure::ReadFailed;
        return hashResult;
      }

      QByteArray digest =
        sha256ForAuthorizedHandle(authorized->path, request.context, reportStrictBytes);
      if (attempt == 0 && request.afterFirstStrictHashForTesting)
      {
        request.afterFirstStrictHashForTesting(file.path);
      }
      auto after = authorized->path.queryOpenedFileIdentity();
      if (digest.isEmpty())
      {
        if (!cancellationRequested(request))
        {
          hashResult.failure = StrictHashResult::Failure::ReadFailed;
        }
        return hashResult;
      }
      if (
        !after || !matchesPersistedHashAdmission(*after, file.identity)
        || !dedup::authorizedPathMatchesSnapshot(authorized->path, *authorizationSnapshot))
      {
        hashResult.changedSinceScan =
          after.has_value() && !matchesPersistedHashAdmission(*after, file.identity);
        hashResult.failure = hashResult.changedSinceScan
                               ? StrictHashResult::Failure::MetadataChanged
                               : StrictHashResult::Failure::AuthorizationFailed;
        return hashResult;
      }
      if (!dedup::sameContentSnapshot(*before, *after))
      {
        if (attempt == 0 && differsOnlyByChangeTime(*before, *after))
        {
          // Windows can commit a delayed last-access update during the first strict read. Retry one
          // full hash from a fresh snapshot. All identity, shape, content and survivor checks still
          // apply.
          continue;
        }
        hashResult.failure = StrictHashResult::Failure::UnstableSnapshot;
        return hashResult;
      }

      const auto rebound = dedup::revalidateAuthorizedPathLocator(
        authorized->path, *authorizationSnapshot, authorized->lease);
      const auto finalIdentity = authorized->path.queryOpenedFileIdentity();
      if (
        !rebound || !finalIdentity
        || !matchesPersistedHashAdmission(*finalIdentity, file.identity))
      {
        hashResult.changedSinceScan =
          finalIdentity.has_value()
          && !matchesPersistedHashAdmission(*finalIdentity, file.identity);
        hashResult.failure = hashResult.changedSinceScan
                               ? StrictHashResult::Failure::MetadataChanged
                               : StrictHashResult::Failure::AuthorizationFailed;
        return hashResult;
      }
      if (!dedup::sameContentSnapshot(*after, *finalIdentity))
      {
        if (attempt == 0 && differsOnlyByChangeTime(*after, *finalIdentity))
        {
          continue;
        }
        hashResult.failure = StrictHashResult::Failure::UnstableSnapshot;
        return hashResult;
      }
      hashResult.digest = std::move(digest);
      hashResult.verifiedIdentity = std::move(*finalIdentity);
      hashResult.cancelled = cancellationRequested(request);
      return hashResult;
    }
    hashResult.failure = StrictHashResult::Failure::UnstableSnapshot;
    return hashResult;
  };
  auto verifyJob = [&](VerificationJob job) {
    VerificationResult verification;
    if (job.candidates.isEmpty())
    {
      return verification;
    }

    QSet<QString> candidatePhysicalKeys;
    for (const PersistedFile& candidate : job.candidates)
    {
      candidatePhysicalKeys.insert(dedup::physicalIdentityKey(candidate.identity));
    }

    std::optional<PersistedFile> survivor;
    QByteArray survivorDigest;
    QStringList changedSurvivorAttempts;
    QStringList unstableSurvivorAttempts;
    QVector<StrictFailure> survivorFailures;
    const auto failureReasonForHash =
      [](const StrictHashResult& hashResult) -> StrictFailure::Reason {
      using HashFailure = StrictHashResult::Failure;
      switch (hashResult.failure)
      {
      case HashFailure::Missing:
        return StrictFailure::Reason::Missing;
      case HashFailure::AuthorizationFailed:
        return StrictFailure::Reason::AuthorizationFailed;
      case HashFailure::MetadataChanged:
        return StrictFailure::Reason::MetadataChanged;
      case HashFailure::UnstableSnapshot:
        return StrictFailure::Reason::UnstableSnapshot;
      case HashFailure::ReadFailed:
      case HashFailure::None:
        return StrictFailure::Reason::ReadFailed;
      }
      return StrictFailure::Reason::ReadFailed;
    };
    // Don't load every locator of a large group up front. Each worker reads one keyset page on its
    // own short-lived connection, closes the query, then does the slow identity and SHA-256 work. A
    // valid survivor ends the search. Otherwise every page is checked, so stale rows in front of a
    // valid survivor don't matter.
    QString peerConnectionName;
    QSqlDatabase peerDatabase;
    const bool peerDatabaseOpened = openReadOnlyConnection(
      &peerDatabase, &peerConnectionName, request.databasePath, nullptr);
    QSqlQuery peerQuery(peerDatabase);
    bool peerQueryReady = false;
    if (peerDatabaseOpened)
    {
      peerQuery.setForwardOnly(true);
      peerQueryReady = peerQuery.prepare(trashPeerLookupSql());
    }

    bool peerDatabaseClosed = false;
    const auto closePeerDatabase = [&]() {
      if (peerDatabaseClosed)
      {
        return;
      }
      peerDatabaseClosed = true;
      peerQuery.finish();
      peerQuery = QSqlQuery();
      if (peerDatabaseOpened)
      {
        closeConnection(peerDatabase, peerConnectionName);
      }
    };

    qint64 cursorFileId = 0;
    bool peerPageMayRemain = peerQueryReady;
    while (!survivor && peerPageMayRemain)
    {
      if (cancellationRequested(request))
      {
        verification.cancelled = true;
        closePeerDatabase();
        return verification;
      }

      peerQuery.bindValue(0, job.hash);
      peerQuery.bindValue(1, job.sizeBytes);
      peerQuery.bindValue(2, job.mediaType);
      peerQuery.bindValue(3, job.width);
      peerQuery.bindValue(4, job.height);
      peerQuery.bindValue(5, cursorFileId);
      // Fetch one extra row so a full page can tell whether another request is needed.
      peerQuery.bindValue(6, kPeerVerificationPageSize + 1);
      if (!peerQuery.exec())
      {
        qWarning().noquote() << "Trash peer query failed:" << peerQuery.lastError().text();
        peerPageMayRemain = false;
        break;
      }

      QVector<PersistedFile> peerPage;
      peerPage.reserve(kPeerVerificationPageSize);
      bool hasRow = peerQuery.next();
      qsizetype rowsRead = 0;
      while (hasRow && rowsRead < kPeerVerificationPageSize)
      {
        const QString peerPath = peerQuery.value(0).toString();
        cursorFileId = peerQuery.value(8).toLongLong();
        ++rowsRead;

        // Check the policy before opening any identity. Protected rows from older caches can exist
        // until idle pruning reaches them, and they may never count in a peer decision.
        if (!dedup::isIntrinsicProtectedRootPath(peerPath.toStdWString()))
        {
          const QByteArray peerPathKey = dedup::composeBinaryPathKey(
            peerQuery.value(1).toByteArray(), peerQuery.value(2).toString());
          if (!peerPathKey.isEmpty() && !candidateKeys.contains(peerPathKey))
          {
            PersistedFile peer;
            peer.path = peerPath;
            peer.pathKey = peerPathKey;
            peer.hash = job.hash;
            peer.sizeBytes = job.sizeBytes;
            peer.mediaType = job.mediaType;
            peer.width = job.width;
            peer.height = job.height;
            if (persistedIdentityFromQuery(peerQuery, 3, peer.sizeBytes, &peer.identity))
            {
              if (!unresolvedMarkedPhysicalKeys.contains(
                    dedup::physicalIdentityKey(peer.identity)))
              {
                peerPage.push_back(std::move(peer));
              }
            }
          }
        }
        hasRow = peerQuery.next();
      }
      peerQuery.finish();
      // On a full page, hasRow tells whether the extra row exists. The cursor points to the last
      // row copied into the page, so the next query returns the extra row again.
      peerPageMayRemain = hasRow;

      for (PersistedFile& peer : peerPage)
      {
        if (cancellationRequested(request))
        {
          verification.cancelled = true;
          closePeerDatabase();
          return verification;
        }
        if (candidatePhysicalKeys.contains(dedup::physicalIdentityKey(peer.identity)))
        {
          continue;
        }
        assignVerificationVolume(peer);
        StrictHashResult hashResult = strictHashForFile(peer, true);
        if (hashResult.cancelled)
        {
          verification.cancelled = true;
          closePeerDatabase();
          return verification;
        }
        if (hashResult.missing)
        {
          if (verification.stale.size() < kPeerVerificationPageSize)
          {
            verification.stale.push_back(peer.path);
          }
          if (survivorFailures.size() < kPeerVerificationPageSize)
          {
            survivorFailures.push_back(strictFailure(
              peer.path, StrictFailure::Role::SurvivingPeer, StrictFailure::Reason::Missing));
          }
          continue;
        }
        if (
          dedup::isSha256Digest(QByteArrayView(hashResult.digest))
          && hashResult.verifiedIdentity.has_value()
          && hashResult.digest == peer.hash)
        {
          peer.identity = std::move(*hashResult.verifiedIdentity);
          survivor = peer;
          survivorDigest = std::move(hashResult.digest);
          break;
        }
        if (
          dedup::isSha256Digest(QByteArrayView(hashResult.digest))
          && hashResult.verifiedIdentity.has_value())
        {
          if (changedSurvivorAttempts.size() < kPeerVerificationPageSize)
          {
            changedSurvivorAttempts.push_back(peer.path);
          }
          if (survivorFailures.size() < kPeerVerificationPageSize)
          {
            survivorFailures.push_back(strictFailure(
              peer.path, StrictFailure::Role::SurvivingPeer, StrictFailure::Reason::HashMismatch));
          }
        }
        else if (hashResult.changedSinceScan)
        {
          if (changedSurvivorAttempts.size() < kPeerVerificationPageSize)
          {
            changedSurvivorAttempts.push_back(peer.path);
          }
          if (survivorFailures.size() < kPeerVerificationPageSize)
          {
            survivorFailures.push_back(strictFailure(
              peer.path,
              StrictFailure::Role::SurvivingPeer,
              StrictFailure::Reason::MetadataChanged));
          }
        }
        else
        {
          if (unstableSurvivorAttempts.size() < kPeerVerificationPageSize)
          {
            unstableSurvivorAttempts.push_back(peer.path);
          }
          if (survivorFailures.size() < kPeerVerificationPageSize)
          {
            survivorFailures.push_back(strictFailure(
              peer.path, StrictFailure::Role::SurvivingPeer, failureReasonForHash(hashResult)));
          }
        }
      }
    }
    closePeerDatabase();
    if (!survivor)
    {
      verification.changedSurvivors = std::move(changedSurvivorAttempts);
      verification.unstableSurvivors = std::move(unstableSurvivorAttempts);
      verification.failures.append(std::move(survivorFailures));
    }
    if (survivor) strictSurvivors.fetch_add(1, std::memory_order_relaxed);

    qsizetype localBatchCount = 0;
    const bool completed = forEachCandidateBatch(
      job.candidates.size(), &localBatchCount, [&](const qsizetype begin, const qsizetype end) {
        for (qsizetype index = begin; index < end; ++index)
        {
          PersistedFile& candidate = job.candidates[index];
          if (cancellationRequested(request))
          {
            verification.cancelled = true;
            return false;
          }
          // Ticks once this candidate is done (after its hash), on every exit path.
          const auto candidateTick = qScopeGuard([&reportStrictBytes]() { reportStrictBytes(0); });
          if (!survivor || dedup::samePhysicalFile(candidate.identity, survivor->identity))
          {
            verification.unsafe.push_back(candidate.path);
            verification.noVerifiedSurvivors.push_back(candidate.path);
            if (!survivor)
            {
              verification.failures.push_back(strictFailure(
                candidate.path,
                StrictFailure::Role::MarkedFile,
                StrictFailure::Reason::NoIndependentPeer));
            }
            continue;
          }
          StrictHashResult hashResult = strictHashForFile(candidate, true);
          if (hashResult.cancelled)
          {
            verification.cancelled = true;
            return false;
          }
          if (
            hashResult.digest == survivorDigest
            && hashResult.verifiedIdentity.has_value()
            && hashResult.digest == candidate.hash)
          {
            candidate.identity = std::move(*hashResult.verifiedIdentity);
            verification.verified.push_back(
              VerifiedCandidate{candidate, *survivor, std::move(hashResult.digest)});
          }
          else
          {
            if (hashResult.missing)
            {
              verification.stale.push_back(candidate.path);
              verification.failures.push_back(strictFailure(
                candidate.path, StrictFailure::Role::MarkedFile, StrictFailure::Reason::Missing));
            }
            else if (
              dedup::isSha256Digest(QByteArrayView(hashResult.digest))
              && hashResult.verifiedIdentity.has_value())
            {
              verification.changedCandidates.push_back(candidate.path);
              verification.unsafe.push_back(candidate.path);
              verification.failures.push_back(strictFailure(
                candidate.path,
                StrictFailure::Role::MarkedFile,
                StrictFailure::Reason::HashMismatch));
            }
            else if (hashResult.changedSinceScan)
            {
              verification.changedCandidates.push_back(candidate.path);
              verification.unsafe.push_back(candidate.path);
              verification.failures.push_back(strictFailure(
                candidate.path,
                StrictFailure::Role::MarkedFile,
                StrictFailure::Reason::MetadataChanged));
            }
            else
            {
              verification.unstableCandidates.push_back(candidate.path);
              verification.unsafe.push_back(candidate.path);
              verification.failures.push_back(strictFailure(
                candidate.path,
                StrictFailure::Role::MarkedFile,
                failureReasonForHash(hashResult)));
            }
          }
        }
        return true;
      });
    verificationBatchCount.fetch_add(localBatchCount, std::memory_order_acq_rel);
    if (!completed && cancellationRequested(request)) verification.cancelled = true;
    return verification;
  };

  QVector<VerificationResult> verificationResults;
  if (!result.cancelled && !jobs.isEmpty())
  {
    const int workerCount =
      qMin(static_cast<int>(jobs.size()), qBound(1, QThread::idealThreadCount() - 1, 8));
    std::atomic<qsizetype> nextJob{0};
    std::vector<QVector<VerificationResult>> workerResults(static_cast<std::size_t>(workerCount));
    std::vector<std::jthread> workers;
    workers.reserve(static_cast<std::size_t>(workerCount));
    for (int workerIndex = 0; workerIndex < workerCount; ++workerIndex)
    {
      workers.emplace_back([&, workerIndex]() {
        QVector<VerificationResult>& local = workerResults[static_cast<std::size_t>(workerIndex)];
        while (!cancellationRequested(request))
        {
          const qsizetype index = nextJob.fetch_add(1, std::memory_order_acq_rel);
          if (index >= jobs.size())
          {
            break;
          }
          local.push_back(verifyJob(jobs.at(index)));
        }
      });
    }
    for (std::jthread& worker : workers)
    {
      worker.join();
    }
    for (QVector<VerificationResult>& local : workerResults)
    {
      verificationResults.append(std::move(local));
    }
  }

  QVector<VerifiedCandidate> verified;
  for (VerificationResult& verification : verificationResults)
  {
    verified.append(std::move(verification.verified));
    result.strictUnsafePaths.append(verification.unsafe);
    result.changedCandidatePaths.append(verification.changedCandidates);
    result.unstableCandidatePaths.append(verification.unstableCandidates);
    result.changedSurvivorPaths.append(verification.changedSurvivors);
    result.unstableSurvivorPaths.append(verification.unstableSurvivors);
    result.noVerifiedSurvivorPaths.append(verification.noVerifiedSurvivors);
    result.strictVerificationFailures.append(std::move(verification.failures));
    for (const QString& stale : verification.stale)
    {
      appendUnique(&result.staleCachePaths, &staleSeen, stale);
    }
    result.cancelled = result.cancelled || verification.cancelled;
  }
  result.cancelled = result.cancelled || cancellationRequested(request);
  result.peakLiveHandles = handleBudget->telemetry().peakLiveHandles;
  result.verificationBatchCount = verificationBatchCount.load(std::memory_order_acquire);
  result.handleBudgetExceeded = handleBudgetExceeded.load(std::memory_order_acquire);
  // Workers are joined, so the grown total is read without progressMutex.
  if (!jobs.isEmpty()) reportProgress(strictTotalMiB, strictTotalMiB, verifyingStage);
  logStage(
    "strict_hash",
    QStringLiteral("files=%1 survivors=%2 bytes=%3")
      .arg(strictTotal)
      .arg(strictSurvivors.load(std::memory_order_relaxed))
      .arg(strictBytesRead));

  if (authorizationInvalid.load(std::memory_order_acquire) || result.handleBudgetExceeded)
  {
    result.strictUnsafePaths = request.candidatePaths;
    result.unsafeDuplicateCount = candidateCount;
    result.authorizationInvalid = authorizationInvalid.load(std::memory_order_acquire);
    return result;
  }
  if (result.cancelled)
  {
    return result;
  }

  auto failVerifiedCandidates = [&]() {
    result.failedPaths.reserve(result.failedPaths.size() + verified.size());
    for (const VerifiedCandidate& candidate : verified)
    {
      result.failedPaths.push_back(candidate.persisted.path);
    }
  };

  reportProgress(0, 0, QStringLiteral("Preparing the move"));
  auto schemaWrite = coordinatedWrite(
    writeCoordinator,
    [](QSqlDatabase& database) { return TrashJournal::ensureSchema(database); },
    request.context.cancellationToken);
  if (!schemaWrite)
  {
    if (cancellationRequested(request))
    {
      result.cancelled = true;
      return result;
    }
    result.cachePruneError = schemaWrite.error();
    result.journalError = schemaWrite.error();
    result.journalComplete = verified.isEmpty();
    failVerifiedCandidates();
    return result;
  }
  auto schema = std::move(*schemaWrite);
  if (!schema)
  {
    result.journalError = journalErrorText(schema.error());
    result.journalComplete = false;
    failVerifiedCandidates();
    return result;
  }

  auto reachedBoundary = [&](const Boundary boundary) {
    if (request.boundaryObserver) request.boundaryObserver(boundary);
    if (request.failpoint && request.failpoint(boundary))
    {
      result.simulatedCrash = true;
      result.simulatedCrashBoundary = boundary;
      result.peakLiveHandles = handleBudget->telemetry().peakLiveHandles;
      return true;
    }
    return false;
  };

  std::optional<TrashJournal::BegunOperation> journalOperation;
  if (!verified.isEmpty() && !result.cancelled)
  {
    QVector<TrashJournal::ItemInput> journalInputs;
    journalInputs.reserve(verified.size());
    for (const VerifiedCandidate& candidate : verified)
    {
      journalInputs.push_back(
        TrashJournal::ItemInput{
           candidate.persisted.path,
           dedup::pathKeyForDatabase(candidate.persisted.path),
          candidate.persisted.identity.volumeSerial,
          dedup::fileIdBytes(candidate.persisted.identity.fileId),
          candidate.digest});
    }
    auto begunWrite = coordinatedWrite(
      writeCoordinator,
      [journalInputs = std::move(journalInputs)](QSqlDatabase& database) {
        return TrashJournal::beginOperation(database, journalInputs);
      },
      request.context.cancellationToken);
    if (!begunWrite)
    {
      if (cancellationRequested(request))
      {
        result.cancelled = true;
        return result;
      }
      result.journalError = begunWrite.error();
      result.journalComplete = false;
      failVerifiedCandidates();
      return result;
    }
    auto begun = std::move(*begunWrite);
    if (!begun)
    {
      result.journalError = journalErrorText(begun.error());
      result.journalComplete = false;
      failVerifiedCandidates();
      return result;
    }
    journalOperation = std::move(*begun);
    result.journalComplete = false;
    if (reachedBoundary(Boundary::JournalBegun)) return result;
    if (cancellationRequested(request))
    {
      result.cancelled = true;
      result.peakLiveHandles = handleBudget->telemetry().peakLiveHandles;
      return result;
    }
    if (request.beforeFirstMutation) request.beforeFirstMutation();
    if (cancellationRequested(request))
    {
      result.cancelled = true;
      result.peakLiveHandles = handleBudget->telemetry().peakLiveHandles;
      return result;
    }
  }
  if (!journalOperation.has_value())
  {
    verified.clear();
  }
  logStage("journal_begin");

  const int verifiedCount = static_cast<int>(verified.size());
  reportProgress(0, verifiedCount, QStringLiteral("Moving files to recycle bin"));
  // Whole-file re-reads between file ticks: one locked survivor per run of
  // its group, plus each recycled file on a legacy-ID volume.
  qint64 plannedMoveBytes = 0;
  for (qsizetype index = 0; index < verified.size(); ++index)
  {
    const VerifiedCandidate& planned = verified.at(index);
    if (index == 0 || verified.at(index - 1).survivingPeer.path != planned.survivingPeer.path)
    {
      plannedMoveBytes += planned.survivingPeer.sizeBytes;
    }
    if (planned.persisted.identity.source != dedup::PhysicalFileIdentity::Source::ExtendedFileId)
    {
      plannedMoveBytes += planned.persisted.sizeBytes;
    }
  }
  const int plannedMoveMiB = qMax(1, wholeMiB(plannedMoveBytes + kProgressMiB - 1));
  qint64 moveBytesRead = 0;
  QElapsedTimer currentMoveReadTimer;
  const auto beginMoveRead = [&]() { currentMoveReadTimer.restart(); };
  const auto endMoveRead = [&]() { currentMoveReadTimer.invalidate(); };
  const std::function<void(qint64)> reportMoveBytes = [&](const qint64 chunkBytes) {
    moveBytesRead += chunkBytes;
    // Move-stage re-reads run on one thread. Time each from its own start so short files never
    // flash the MiB label. reportProgress() throttles later updates of the same bar through
    // sinceProgressForward.
    if (
      currentMoveReadTimer.isValid()
      && currentMoveReadTimer.hasExpired(kProgressForwardIntervalMs))
    {
      reportProgress(wholeMiB(moveBytesRead), plannedMoveMiB, verifyingStage);
    }
  };
  QVector<qint64> movedJournalItems;
  bool mutationsHealthy = true;
  int moveProcessed = 0;
  auto recordFailure = [&](const QString& path, const QString& error) {
    result.failedPaths.push_back(path);
    if (result.firstFailurePath.isEmpty())
    {
      result.firstFailurePath = path;
      result.firstFailureError = error;
    }
  };
  auto updateJournal = [&](
                         TrashJournal::ItemUpdate update,
                         TrashJournal::ItemRecord* item,
                         const bool cancellationAware) {
    if (!mutationsHealthy)
    {
      return false;
    }
    if (cancellationAware && cancellationRequested(request))
    {
      result.cancelled = true;
      return false;
    }
    std::shared_ptr<std::atomic_bool> cancellationToken =
      cancellationAware ? request.context.cancellationToken : std::shared_ptr<std::atomic_bool>{};
    const TrashJournal::ItemState writtenState = update.state;
    auto updatedWrite = coordinatedWrite(
      writeCoordinator,
      [update = std::move(update)](QSqlDatabase& database) {
        return TrashJournal::updateItem(database, update);
      },
      std::move(cancellationToken));
    if (updatedWrite && *updatedWrite && request.journalItemWriteObserverForTesting)
    {
      request.journalItemWriteObserverForTesting(writtenState);
    }
    if (!updatedWrite)
    {
      if (cancellationRequested(request))
      {
        result.cancelled = true;
      }
      else
      {
        mutationsHealthy = false;
        if (result.journalError.isEmpty())
        {
          result.journalError = updatedWrite.error();
        }
      }
      return false;
    }
    auto updated = std::move(*updatedWrite);
    if (!updated)
    {
      mutationsHealthy = false;
      if (result.journalError.isEmpty())
      {
        result.journalError = journalErrorText(updated.error());
      }
      return false;
    }
    if (item != nullptr)
    {
      *item = std::move(*updated);
    }
    return true;
  };
  auto renameHeldFile = [&](
                          BudgetedInspectedFile& openedFile,
                          const QString& destination,
                          const dedup::HandleRenamePolicy policy) {
    bool exceeded = false;
    BudgetedInspectionResult renamed = renameBudgetedInspectedFile(
      openedFile,
      destination,
      policy,
      *handleBudget,
      &exceeded,
      request.nativeHandlePeakObserverForTesting);
    if (exceeded) handleBudgetExceeded.store(true, std::memory_order_release);
    return renamed;
  };

  // The locked survivor for the current run of candidates. Its AuthorizedPath owns the path lease
  // split from the admission that opened it.
  struct HeldSurvivor
  {
    QString sourcePath;
    dedup::PhysicalFileIdentity verifiedIdentity;
    dedup::PhysicalFileIdentity lockedIdentity;
    dedup::AuthorizedPath path;
  };
  std::optional<HeldSurvivor> heldSurvivor;
  // Entered at the first shell recycle and kept for the rest of the loop, so later calls only add a
  // reference instead of initializing and tearing down COM per file.
  std::optional<ScopedComInitialization> movementApartment;

  for (qsizetype index = 0; index < verified.size(); ++index)
  {
    VerifiedCandidate& candidate = verified[index];
    if (cancellationRequested(request))
    {
      result.cancelled = true;
      break;
    }
    TrashJournal::ItemRecord& journalItem = journalOperation->items[index];
    // Candidates of one duplicate group are contiguous and share a survivor, which stays locked for
    // the run. Switching runs releases the old lock before the next admission.
    const bool survivorHeld =
      heldSurvivor && heldSurvivor->sourcePath == candidate.survivingPeer.path
      && dedup::samePhysicalFile(
        heldSurvivor->verifiedIdentity, candidate.survivingPeer.identity);
    if (!survivorHeld) heldSurvivor.reset();
    const std::vector<AuthorizedRoute> peerRoutes =
      survivorHeld ? std::vector<AuthorizedRoute>{} : routesForFile(candidate.survivingPeer, true);
    const std::vector<AuthorizedRoute> candidateRoutes = routesForFile(candidate.persisted, true);
    const QString recyclePath = candidate.persisted.path;
    const qsizetype peerPathHandles =
      survivorHeld ? heldSurvivor->path.retainedHandleReservation()
      : peerRoutes.empty()
        ? 0
        : dedup::authorizedPathHandleReservation(peerRoutes.front().relativePath);
    const qsizetype candidatePathHandles =
      candidateRoutes.empty()
        ? 0
        : dedup::authorizedPathHandleReservation(candidateRoutes.front().relativePath);
    const std::optional<qsizetype> recoveryTransient = renameTransientHandleReservation(recyclePath);
    // A held survivor keeps its path handles under its own lease, so this candidate only reserves
    // the phases after it.
    const std::optional<qsizetype> movementReservation =
      !recoveryTransient ? std::nullopt
      : survivorHeld
        ? heldSurvivorMovementHandleReservation(
            candidatePathHandles, maximumScopeHandles, *recoveryTransient)
        : movementHandleReservation(
            peerPathHandles, candidatePathHandles, maximumScopeHandles, *recoveryTransient);
    const bool combinedReservationValid =
      movementReservation
      && *movementReservation + (survivorHeld ? peerPathHandles : 0) <= availableOperationHandles;
    dedup::OperationHandleBudget::AcquireResult movementAdmission;
    if (combinedReservationValid)
    {
      movementAdmission =
        handleBudget->acquire(*movementReservation, request.context.cancellationToken.get());
    }
    if (!combinedReservationValid || !movementAdmission)
    {
      if (cancellationRequested(request))
      {
        result.cancelled = true;
      }
      else
      {
        handleBudgetExceeded.store(true, std::memory_order_release);
        result.handleBudgetExceeded = true;
      }
      break;
    }
    dedup::OperationHandleBudget::Lease movementLease = std::move(movementAdmission.lease);
    const auto rejectUnmovedCandidate = [&](const QString& error) {
      const bool updated = updateJournal(
        {journalItem.itemId, std::nullopt, TrashJournal::ItemState::RolledBack, QString()},
        &journalItem,
        true);
      recordFailure(candidate.persisted.path, error);
      ++moveProcessed;
      reportProgress(moveProcessed, verifiedCount, QStringLiteral("Moving files to recycle bin"));
      return updated;
    };
    if (!survivorHeld)
    {
      // The survivor was verified earlier through a short-lived read handle. Reopen it with write
      // and delete sharing denied and hash it under that lock. For the rest of the run it can
      // neither change nor disappear, so every duplicate moved in this run leaves this copy behind.
      auto peerAuthorized = openAuthorizedRoute(
        candidate.survivingPeer,
        peerRoutes.front(),
        movementLease,
        true,
        nullptr,
        dedup::FileContentLeaseMode::NoWriteOrDeleteSharing);
      if (
        !peerAuthorized
        || !matchesPersistedIdentity(
          peerAuthorized->openedIdentity(), candidate.survivingPeer.identity))
      {
        if (!rejectUnmovedCandidate(
              QStringLiteral("The confirmed surviving peer changed before recycle preparation.")))
        {
          break;
        }
        continue;
      }
      beginMoveRead();
      if (request.movementContentHashObserverForTesting)
      {
        request.movementContentHashObserverForTesting(
          MovementContentHash::SurvivingPeer, candidate.survivingPeer.path);
      }
      const QByteArray lockedPeerDigest =
        sha256ForAuthorizedHandle(*peerAuthorized, request.context, reportMoveBytes);
      endMoveRead();
      const auto lockedPeerIdentity = peerAuthorized->queryOpenedFileIdentity();
      if (
        lockedPeerDigest.isEmpty() || lockedPeerDigest != candidate.digest
        || lockedPeerDigest != candidate.survivingPeer.hash || !lockedPeerIdentity)
      {
        if (!rejectUnmovedCandidate(
              QStringLiteral("The surviving peer changed before candidate recycling.")))
        {
          break;
        }
        continue;
      }
      heldSurvivor.emplace(
        HeldSurvivor{
          candidate.survivingPeer.path,
          candidate.survivingPeer.identity,
          *lockedPeerIdentity,
          std::move(*peerAuthorized)});
    }
    auto candidateAuthorized = openAuthorizedRoute(
      candidate.persisted,
      candidateRoutes.front(),
      movementLease,
      true,
      nullptr,
      dedup::FileContentLeaseMode::SharedRead);
    if (
      !candidateAuthorized
      || !matchesPersistedIdentity(
        candidateAuthorized->openedIdentity(), candidate.persisted.identity)
      || dedup::samePhysicalFile(
        heldSurvivor->path.openedIdentity(), candidateAuthorized->openedIdentity()))
    {
      if (!rejectUnmovedCandidate(
            QStringLiteral("The candidate changed before recycle preparation.")))
      {
        break;
      }
      continue;
    }
    const bool pendingJournalUpdateNeeded =
      journalItem.state != TrashJournal::ItemState::Pending || !journalItem.stagedPath.isEmpty()
      || !journalItem.error.isEmpty();
    if (
      pendingJournalUpdateNeeded
      && !updateJournal(
        {journalItem.itemId, QString(), TrashJournal::ItemState::Pending, QString()},
        &journalItem,
        true))
    {
      recordFailure(
        candidate.persisted.path,
        QStringLiteral("Could not durably record the recycle preparation."));
      break;
    }
    if (reachedBoundary(Boundary::CandidateValidated)) return result;
    if (cancellationRequested(request))
    {
      result.cancelled = true;
      break;
    }

    auto mutation = dedup::openAuthorizedPathForMutation(
      *candidateAuthorized, *authorizationSnapshot, movementLease);
    if (!mutation)
    {
      const QString error = QStringLiteral("Candidate identity changed before recycle preparation.");
      const bool updated = updateJournal(
        {journalItem.itemId, QString(), TrashJournal::ItemState::RolledBack, QString()},
        &journalItem,
        true);
      recordFailure(candidate.persisted.path, error);
      ++moveProcessed;
      reportProgress(moveProcessed, verifiedCount, QStringLiteral("Moving files to recycle bin"));
      if (!updated)
      {
        break;
      }
      continue;
    }
    if (dedup::nativeHandleCount(*mutation) != candidatePathHandles)
    {
      const QString error = QStringLiteral("Candidate mutation handle exceeded the safety budget.");
      handleBudgetExceeded.store(true, std::memory_order_release);
      result.handleBudgetExceeded = true;
      const bool updated = updateJournal(
        {journalItem.itemId, QString(), TrashJournal::ItemState::RolledBack, QString()},
        &journalItem,
        true);
      recordFailure(candidate.persisted.path, error);
      ++moveProcessed;
      reportProgress(moveProcessed, verifiedCount, QStringLiteral("Moving files to recycle bin"));
      if (!updated) break;
      continue;
    }
    dedup::OperationHandleBudget::Lease mutationExactLease =
      movementLease.splitOff(candidatePathHandles);
    if (!mutationExactLease)
    {
      const QString error =
        QStringLiteral("Candidate mutation handle lost its exact safety reservation.");
      handleBudgetExceeded.store(true, std::memory_order_release);
      result.handleBudgetExceeded = true;
      const bool updated = updateJournal(
        {journalItem.itemId, QString(), TrashJournal::ItemState::RolledBack, QString()},
        &journalItem,
        true);
      recordFailure(candidate.persisted.path, error);
      ++moveProcessed;
      reportProgress(moveProcessed, verifiedCount, QStringLiteral("Moving files to recycle bin"));
      if (!updated) break;
      continue;
    }
    BudgetedInspectedFile mutationFile{std::move(mutationExactLease), std::move(*mutation)};
    const auto observeMovementPhase =
      [&](const NativeHandlePhase phase, const qsizetype exactPhaseHandles) {
        if (request.nativeHandlePeakObserverForTesting)
        {
          request.nativeHandlePeakObserverForTesting();
        }
        if (request.nativeHandlePhaseObserverForTesting)
        {
          const qsizetype liveHandles = handleBudget->telemetry().liveHandles;
          request.nativeHandlePhaseObserverForTesting(
            phase,
            qMax(qsizetype{0}, liveHandles - kShellAndDatabaseHandleHeadroom),
            exactPhaseHandles);
        }
      };
    observeMovementPhase(NativeHandlePhase::MutationLeaseEstablished, mutationFile.lease.count());
    candidateAuthorized.reset();
    movementLease.release();
    observeMovementPhase(
      NativeHandlePhase::CandidateAuthorizationReleased, mutationFile.lease.count());
    // Recycle from the original locator so Windows records the user's name and Restore location.
    // Keep the mutation handle until the shell-compatible handle is proven to overlap it.
    std::optional<BudgetedInspectedFile> candidateFile(std::in_place, std::move(mutationFile));
    if (reachedBoundary(Boundary::CandidatePrepared)) return result;
    if (cancellationRequested(request))
    {
      // The shell changed nothing. Leave the pending row for identity-based recovery, since another
      // process may have changed what the locator points to.
      result.cancelled = true;
      break;
    }

    // IFileOperation has to open the candidate with write and delete sharing, but the mutation
    // handle denies writes while the candidate is prepared and journaled. So overlap the two: while
    // the stronger handle is open, prove that the permissive one names the same content snapshot
    // and has DELETE access for a handle-relative rollback, then release the stronger lease.
    // Recycle overrides in tests keep the stronger lease so they can't become a second production
    // permission path.
    if (!request.recycleOverrideForTesting)
    {
      bool shellLeaseBudgetExceeded = false;
      BudgetedInspectionResult shellLeaseResult = openRecoveryFileForReadBudgeted(
        recyclePath,
        *handleBudget,
        &shellLeaseBudgetExceeded,
        request.nativeHandlePeakObserverForTesting,
        dedup::FileContentLeaseMode::SharedReadForMutation);
      if (shellLeaseBudgetExceeded)
      {
        handleBudgetExceeded.store(true, std::memory_order_release);
        result.handleBudgetExceeded = true;
      }

      const dedup::PhysicalIdentityResult strictIdentity =
        dedup::queryPhysicalFileHandle(candidateFile->file);
      dedup::PhysicalIdentityResult shellIdentity =
        shellLeaseResult
          ? dedup::queryPhysicalFileHandle(shellLeaseResult->file)
          : std::unexpected(
              dedup::FileIdentityError{
                dedup::FileIdentityErrorCode::OpenFailed,
                dedup::FileIdentityOperation::OpenRelative,
                dedup::NativeErrorDomain::None,
                0U,
                dedup::nativePath(recyclePath),
                std::nullopt});
      const bool shellLeaseBound =
        shellLeaseResult && strictIdentity && shellIdentity
        && shellLeaseResult->file.contentLeaseMode
             == dedup::FileContentLeaseMode::SharedReadForMutation
        && strictIdentity->source == shellIdentity->source
        && dedup::sameContentSnapshot(*strictIdentity, *shellIdentity);
      if (!shellLeaseBound)
      {
        const QString rebindDetail =
          !shellLeaseResult
            ? QStringLiteral("open failed (native error %1)")
                .arg(shellLeaseResult.error().nativeError)
            : !strictIdentity
                ? QStringLiteral("the retained identity query failed (native error %1)")
                    .arg(strictIdentity.error().nativeError)
                : !shellIdentity
                    ? QStringLiteral("the shell-compatible identity query failed (native error %1)")
                        .arg(shellIdentity.error().nativeError)
                    : QStringLiteral("the overlapping content snapshots did not match");
        const QString error =
          QStringLiteral("The candidate could not be rebound for the Windows Recycle Bin (%1).")
            .arg(rebindDetail);
        // Nothing has been moved or renamed. If the failed handoff left the locator ambiguous,
        // recovery checks the original identity.
        const bool updated = updateJournal(
          {journalItem.itemId, QString(), TrashJournal::ItemState::Failed, error},
          &journalItem,
          false);
        recordFailure(candidate.persisted.path, error);
        ++moveProcessed;
        reportProgress(moveProcessed, verifiedCount, QStringLiteral("Moving files to recycle bin"));
        if (!updated)
        {
          break;
        }
        continue;
      }

      candidateFile.reset();
      candidateFile.emplace(std::move(*shellLeaseResult));
    }

    QString recycleError;
    bool itemJournalUpdated = true;
    if (reachedBoundary(Boundary::BeforeShellRecycle)) return result;
    if (cancellationRequested(request))
    {
      // No shell change happened. Leave the pending row for identity-based recovery instead of
      // assuming the locator still names the file.
      result.cancelled = true;
      break;
    }
    const auto restoreCandidate = [&]() {
      const auto heldNow = dedup::queryPhysicalFileHandle(candidateFile->file);
      if (heldNow && dedup::sameContentSnapshot(*heldNow, candidateFile->file.identity)
          && heldNow->finalNormalizedPath == candidateFile->file.identity.finalNormalizedPath)
      {
        return true;
      }
      return static_cast<bool>(renameHeldFile(
        *candidateFile, recyclePath, dedup::HandleRenamePolicy::SameVolumeRecovery));
    };
    const std::atomic_bool* recycleCancellationToken =
      request.context.cancellationToken ? request.context.cancellationToken.get() : nullptr;
    bool recycleHandleBudgetExceeded = false;
    QString recycledPath;
    dedup::PhysicalFileIdentity recycledIdentity;
    const std::function<void()> destinationHashObserver =
      [&beginMoveRead, &request, &candidate]() {
        beginMoveRead();
        if (request.movementContentHashObserverForTesting)
        {
          request.movementContentHashObserverForTesting(
            MovementContentHash::RecycleDestination, candidate.persisted.path);
        }
      };
    if (!request.recycleOverrideForTesting && !movementApartment) movementApartment.emplace();
    const RecycleOutcome outcome = request.recycleOverrideForTesting
                                     ? request.recycleOverrideForTesting(recyclePath, &recycleError)
                                     : recycleVerifiedFile(
                                         request.ownerWindow,
                                         recyclePath,
                                         candidateFile->file,
                                         QByteArrayView(candidate.digest),
                                         recycleCancellationToken,
                                         *handleBudget,
                                         request.nativeHandlePeakObserverForTesting,
                                         request.afterShellPreDeleteAcceptanceForTesting,
                                         destinationHashObserver,
                                         reportMoveBytes,
                                         &recycleHandleBudgetExceeded,
                                         &recycledPath,
                                         &recycledIdentity,
                                         &recycleError);
    endMoveRead();
    if (recycleHandleBudgetExceeded)
    {
      handleBudgetExceeded.store(true, std::memory_order_release);
      result.handleBudgetExceeded = true;
    }
    if (outcome == RecycleOutcome::Recycled)
    {
      // The survivor has been held with write and delete sharing denied since its locked hash, so
      // its bytes cannot have changed. Check that it is still at its authorized locator before the
      // candidate counts as moved. A failure restores the candidate from the Recycle Bin.
      // A simulated removal in tests has no shell destination, so keep its original locator for
      // identity/absence recovery and the Moved schema rule. A successful production move always
      // has the verified bin path.
      const std::optional<QString> journaledRecycledPath =
        !recycledPath.isEmpty() ? std::optional<QString>(recycledPath)
        : request.recycleOverrideForTesting ? std::optional<QString>(recyclePath)
                                           : std::nullopt;
      const std::optional<QByteArray> journaledRecycledFileId =
        recycledPath.isEmpty() ? std::nullopt
                               : std::optional<QByteArray>(dedup::fileIdBytes(recycledIdentity.fileId));
      const qsizetype peerHeadroom = dedup::authorizedPathPhysicalRevalidationHeadroomReservation(
        heldSurvivor->path, *authorizationSnapshot);
      dedup::OperationHandleBudget::AcquireResult peerAdmission =
        handleBudget->tryAcquire(peerHeadroom);
      if (!peerAdmission)
      {
        handleBudgetExceeded.store(true, std::memory_order_release);
        result.handleBudgetExceeded = true;
      }
      // The locator check reopens the held object from its scope root and requires it to be live
      // and not delete-pending. Reopening by absolute path would ask for write access, which the
      // survivor's own lock refuses.
      bool survivorStillBound = false;
      if (peerAdmission)
      {
        const dedup::PhysicalIdentityResult survivorNow = dedup::revalidateAuthorizedPathLocator(
          heldSurvivor->path, *authorizationSnapshot, peerAdmission.lease);
        survivorStillBound =
          survivorNow && dedup::sameContentSnapshot(*survivorNow, heldSurvivor->lockedIdentity);
      }
      peerAdmission.lease.release();
      if (survivorStillBound)
      {
        // One commit records the verified Recycle Bin locator and the Moved state, so startup
        // recovery on legacy-ID volumes never has to guess the destination with OpenFileById.
        if (!updateJournal(
              {journalItem.itemId,
               journaledRecycledPath,
               TrashJournal::ItemState::Moved,
               QString(),
               journaledRecycledFileId},
              &journalItem,
              false))
        {
          const bool restored = restoreCandidate();
          recordFailure(
            candidate.persisted.path,
            restored
              ? QStringLiteral(
                  "The Recycle Bin destination could not be journaled; the candidate was "
                  "restored.")
              : manualRecoveryError(QStringLiteral(
                  "The Recycle Bin destination could not be journaled and the candidate could "
                  "not be restored.")));
          ++moveProcessed;
          reportProgress(
            moveProcessed, verifiedCount, QStringLiteral("Moving files to recycle bin"));
          break;
        }
        result.movedPaths.push_back(candidate.persisted.path);
        movedJournalItems.push_back(journalItem.itemId);
        if (reachedBoundary(Boundary::AfterShellRecycle)) return result;
        if (reachedBoundary(Boundary::MovedStateCommitted)) return result;
        if (cancellationRequested(request))
        {
          result.cancelled = true;
        }
      }
      else
      {
        heldSurvivor.reset();
        const bool restored = restoreCandidate();
        if (restored)
        {
          itemJournalUpdated = updateJournal(
            {journalItem.itemId, QString(), TrashJournal::ItemState::RolledBack, QString()},
            &journalItem,
            false);
          recordFailure(
            candidate.persisted.path,
            QStringLiteral("The surviving peer disappeared; the candidate was restored."));
        }
        else
        {
          const QString error = manualRecoveryError(QStringLiteral(
            "The surviving peer disappeared and the recycled candidate could not be restored."));
          itemJournalUpdated = updateJournal(
            {journalItem.itemId,
             journaledRecycledPath,
             TrashJournal::ItemState::Failed,
             error,
             journaledRecycledFileId},
            &journalItem,
            false);
          recordFailure(candidate.persisted.path, error);
        }
      }
    }
    else if (outcome == RecycleOutcome::DeletedPermanently)
    {
      // Nothing is left to restore, so the item is finished before the cache cleanup.
      itemJournalUpdated = updateJournal(
        {journalItem.itemId, QString(), TrashJournal::ItemState::Reconciled, QString()},
        &journalItem,
        false);
      result.movedPaths.push_back(candidate.persisted.path);
      result.permanentlyDeletedPaths.push_back(candidate.persisted.path);
    }
    else
    {
      const bool restored = restoreCandidate();
      const QString error = restored
        ? recycleError
        : manualRecoveryError(
            QStringLiteral("Recycle result was inconclusive and the candidate could not be restored: %1")
              .arg(recycleError));
      itemJournalUpdated = updateJournal(
        {journalItem.itemId,
         QString(),
         restored ? TrashJournal::ItemState::RolledBack : TrashJournal::ItemState::Failed,
         restored ? QString() : error},
        &journalItem,
        false);
      recordFailure(candidate.persisted.path, error);
    }
    ++moveProcessed;
    reportProgress(moveProcessed, verifiedCount, QStringLiteral("Moving files to recycle bin"));
    if (!itemJournalUpdated || !mutationsHealthy)
    {
      break;
    }
    if (cancellationRequested(request))
    {
      result.cancelled = true;
      break;
    }
  }
  heldSurvivor.reset();
  movementApartment.reset();
  logStage("move", QStringLiteral("moved=%1").arg(result.movedPaths.size()));

  reportProgress(0, 0, QStringLiteral("Updating saved results"));
  QStringList prunePaths = result.movedPaths;
  QSet<QString> pruneSeen;
  pruneSeen.reserve(prunePaths.size());
  for (const QString& path : prunePaths)
  {
    pruneSeen.insert(path);
  }
  for (const QString& stale : result.staleCachePaths)
  {
    appendUnique(&prunePaths, &pruneSeen, stale);
  }
  if (
    !prunePaths.isEmpty() && mutationsHealthy && !result.cancelled
    && !cancellationRequested(request))
  {
    const std::shared_ptr<std::atomic_bool> pruneCancellationToken =
      request.context.cancellationToken;
    auto pruneWrite = coordinatedWrite(
      writeCoordinator,
      [prunePaths, pruneCancellationToken](QSqlDatabase& database) {
        QString pruneError;
        QStringList prunedGroupKeys;
        const bool pruned = DatabaseManager::deleteFilesByPathFromDatabase(
          database, prunePaths, &pruneError, pruneCancellationToken.get(), true,
          &prunedGroupKeys);
        return std::tuple<bool, QString, QStringList>{
          pruned, std::move(pruneError), std::move(prunedGroupKeys)};
      },
      pruneCancellationToken);
    if (!pruneWrite)
    {
      if (cancellationRequested(request))
      {
        result.cancelled = true;
      }
      else
      {
        result.cachePruneError = pruneWrite.error();
      }
      mutationsHealthy = false;
    }
    else
    {
      auto [pruned, pruneError, prunedGroupKeys] = std::move(*pruneWrite);
      result.cachePruned = pruned;
      if (pruned)
      {
        result.prunedGroupKeys = std::move(prunedGroupKeys);
        if (reachedBoundary(Boundary::CachePruned)) return result;
        if (cancellationRequested(request))
        {
          result.cancelled = true;
        }
      }
      if (!pruned)
      {
        if (cancellationRequested(request))
        {
          result.cancelled = true;
        }
        else
        {
          result.cachePruneError = std::move(pruneError);
        }
        mutationsHealthy = false;
      }
    }
  }

  if (
    result.cachePruned && journalOperation.has_value() && mutationsHealthy && !result.cancelled
    && !movedJournalItems.isEmpty() && !cancellationRequested(request))
  {
    // The cache rows of all moved items are already pruned. Reconcile the items in one commit
    // instead of one fsync per file.
    QVector<TrashJournal::ItemUpdate> reconcileUpdates;
    reconcileUpdates.reserve(movedJournalItems.size());
    for (const qint64 itemId : movedJournalItems)
    {
      reconcileUpdates.push_back({itemId, std::nullopt, TrashJournal::ItemState::Reconciled, QString()});
    }
    auto reconciledWrite = coordinatedWrite(
      writeCoordinator,
      [reconcileUpdates](QSqlDatabase& database) {
        return TrashJournal::updateItems(database, reconcileUpdates);
      },
      request.context.cancellationToken);
    if (!reconciledWrite)
    {
      if (cancellationRequested(request))
      {
        result.cancelled = true;
      }
      else
      {
        mutationsHealthy = false;
        if (result.journalError.isEmpty()) result.journalError = reconciledWrite.error();
      }
    }
    else if (!*reconciledWrite)
    {
      mutationsHealthy = false;
      if (result.journalError.isEmpty())
      {
        result.journalError = journalErrorText(reconciledWrite->error());
      }
    }
    else
    {
      QHash<qint64, qsizetype> journalIndexByItemId;
      journalIndexByItemId.reserve(journalOperation->items.size());
      for (qsizetype index = 0; index < journalOperation->items.size(); ++index)
      {
        journalIndexByItemId.insert(journalOperation->items.at(index).itemId, index);
      }
      for (TrashJournal::ItemRecord& record : **reconciledWrite)
      {
        const auto itemIt = journalIndexByItemId.constFind(record.itemId);
        if (itemIt != journalIndexByItemId.cend())
        {
          journalOperation->items[itemIt.value()] = std::move(record);
        }
        if (request.journalItemWriteObserverForTesting)
        {
          request.journalItemWriteObserverForTesting(TrashJournal::ItemState::Reconciled);
        }
      }
      if (reachedBoundary(Boundary::ReconciledStateCommitted)) return result;
      if (cancellationRequested(request))
      {
        result.cancelled = true;
      }
    }
  }

  result.cancelled = result.cancelled || cancellationRequested(request);
  if (journalOperation.has_value() && mutationsHealthy && !result.cancelled)
  {
    bool anyFailed = false;
    bool allCompleted = true;
    bool allRolledBack = true;
    for (const TrashJournal::ItemRecord& item : journalOperation->items)
    {
      anyFailed = anyFailed || item.state == TrashJournal::ItemState::Failed;
      allCompleted = allCompleted && isCompletedRecoveryItemState(item.state);
      allRolledBack = allRolledBack && item.state == TrashJournal::ItemState::RolledBack;
    }
    if (!anyFailed && allCompleted)
    {
      const TrashJournal::OperationState finalState = allRolledBack
                                                        ? TrashJournal::OperationState::RolledBack
                                                        : TrashJournal::OperationState::Reconciled;
      auto finishedWrite = coordinatedWrite(
        writeCoordinator,
        [operationId = journalOperation->operation.operationId,
         finalState](QSqlDatabase& database) {
          return TrashJournal::finishOperation(database, operationId, finalState);
        },
        request.context.cancellationToken);
      if (!finishedWrite)
      {
        if (cancellationRequested(request))
        {
          result.cancelled = true;
        }
        else
        {
          result.journalError = finishedWrite.error();
        }
      }
      else
      {
        auto finished = std::move(*finishedWrite);
        if (finished)
        {
          result.journalComplete = true;
          if (reachedBoundary(Boundary::OperationFinished)) return result;
        }
        else
        {
          result.journalError = journalErrorText(finished.error());
        }
      }
    }
  }

  result.cancelled = result.cancelled || cancellationRequested(request);
  result.peakLiveHandles = qMax(result.peakLiveHandles, handleBudget->telemetry().peakLiveHandles);
  result.handleBudgetExceeded =
    result.handleBudgetExceeded || handleBudgetExceeded.load(std::memory_order_acquire);
  logStage("finish");
  return result;
}

TrashService::RecoveryResult TrashService::recoverIncompleteOperations(
  const QString& databasePath,
  const std::atomic_bool* cancellationToken,
  std::shared_ptr<DbWriteCoordinator> writeCoordinator,
  std::function<dedup::TrashCapability(const QString&)> capabilityResolver,
  std::function<void(const QString&)> filesystemOpenObserver,
  const RecoveryPolicy policy,
  std::function<void()> afterRecoveryHashForTesting)
{
  RecoveryResult result;
  if (databasePath.isEmpty())
  {
    result.errorMessage = QStringLiteral("Database path is empty.");
    return result;
  }
  if (recoveryCancellationRequested(cancellationToken))
  {
    result.cancelled = true;
    return result;
  }
  if (!writeCoordinator)
  {
    writeCoordinator = std::make_shared<DbWriteCoordinator>(databasePath);
  }
  if (!writeCoordinator->ready())
  {
    result.errorMessage = coordinatorUnavailableText(writeCoordinator);
    return result;
  }
  auto recoveryHandleBudget = std::make_shared<dedup::OperationHandleBudget>();
  dedup::OperationHandleBudget::AcquireResult recoveryInfrastructureHeadroom =
    recoveryHandleBudget->tryAcquire(kShellAndDatabaseHandleHeadroom);
  if (!recoveryInfrastructureHeadroom)
  {
    result.errorMessage = QStringLiteral("Recovery native-handle headroom is unavailable.");
    return result;
  }

  // Folds the coordinator and journal error channels of one short write into a message.
  const auto writeError = [](const auto& write) -> QString {
    if (!write) return write.error();
    if (!*write) return journalErrorText(write->error());
    return {};
  };

  // Step 1: the only writer task that sees every item, and it only reads them.
  auto loadedWrite = coordinatedWrite(
    writeCoordinator,
    [](QSqlDatabase& database) -> TrashJournal::Result<QVector<TrashJournal::ItemRecord>> {
      auto schema = TrashJournal::ensureSchema(database);
      if (!schema) return std::unexpected(schema.error());
      return TrashJournal::loadIncompleteItems(database);
    });
  result.errorMessage = writeError(loadedWrite);
  if (!result.errorMessage.isEmpty()) return result;
  QVector<TrashJournal::ItemRecord> loaded = std::move(**loadedWrite);

  const auto deleteCacheRow =
    [](QSqlDatabase& database, const TrashJournal::ItemRecord& item) -> QString {
    const QByteArray pathKey =
      dedup::binaryPathKeyForDatabase(QStringView(item.originalPath)).value_or(QByteArray{});
    return deletePersistedCacheRow(database, pathKey);
  };
  using Decision = TrashJournal::Result<TrashJournal::ReconcileDecision>;
  // Returns nullopt once a finished probe says Recycle Bin. Otherwise returns Cancelled, which
  // leaves the journal row untouched, or a Failed decision that keeps recovery away from this
  // locator.
  // WorkerOccupied only means another caller (the GUI) holds the single probe worker for a moment,
  // so wait for it as execute() does and still react quickly to cancellation. A probe with no
  // answer says nothing about the volume: that item stays retryable and never becomes [manual].
  const auto locatorBlock = [&](const QString& locator) -> std::optional<Decision> {
    const auto cancelledDecision = [&]() -> Decision {
      result.cancelled = true;
      return std::unexpected(
        TrashJournal::Error{
          TrashJournal::ErrorCode::Cancelled, QStringLiteral("Recovery cancelled.")});
    };
    if (recoveryCancellationRequested(cancellationToken))
    {
      return cancelledDecision();
    }
    const auto admissionDeadline =
      std::chrono::steady_clock::now()
      + (dedup::BoundedTrashCapabilityOptions::MaximumPlanTimeout * 2);
    dedup::BoundedTrashCapabilityResult capability;
    do
    {
      if (recoveryCancellationRequested(cancellationToken))
      {
        return cancelledDecision();
      }
      capability = dedup::boundedTrashCapabilityForLocator(locator, capabilityResolver);
      if (recoveryCancellationRequested(cancellationToken))
      {
        return cancelledDecision();
      }
      if (capability.completion != dedup::BoundedTrashCapabilityCompletion::WorkerOccupied)
      {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds{5});
    } while (std::chrono::steady_clock::now() < admissionDeadline);
    if (recoveryCancellationRequested(cancellationToken))
    {
      return cancelledDecision();
    }
    if (!capability.completed())
    {
      return Decision(TrashJournal::ReconcileDecision{
        TrashJournal::ItemState::Failed,
        std::nullopt,
        QStringLiteral("Recovery locator could not be classified; recovery will retry.")});
    }
    if (capability.capability != dedup::TrashCapability::RecycleBin)
    {
      return Decision(TrashJournal::ReconcileDecision{
        TrashJournal::ItemState::Failed,
        std::nullopt,
        manualRecoveryError(QStringLiteral(
          "Recovery locator is no longer on a local "
          "fixed-volume scope."))});
    }
    return std::nullopt;
  };
  qint64 acknowledgedItems = 0;

  // Step 2 runs on the calling thread, so probes, opens, hashing and the staged rollback rename
  // never hold the writer FIFO. Each filesystem step still comes before its journal write.
  const TrashJournal::ReconcileCallback decide =
    [&](const TrashJournal::ItemRecord& item) -> Decision {
    if (cancellationToken != nullptr && cancellationToken->load(std::memory_order_acquire))
    {
      result.cancelled = true;
      return std::unexpected(
        TrashJournal::Error{
          TrashJournal::ErrorCode::Cancelled, QStringLiteral("Recovery cancelled.")});
    }
    if (item.state == TrashJournal::ItemState::Failed && isManualRecoveryError(item.error))
    {
      if (policy == RecoveryPolicy::Automatic)
      {
        return TrashJournal::ReconcileDecision{
          TrashJournal::ItemState::Failed, std::nullopt, item.error};
      }
    }
    if (const auto blocked = locatorBlock(item.originalPath))
    {
      return *blocked;
    }
    if (!item.stagedPath.isEmpty())
    {
      if (const auto blocked = locatorBlock(item.stagedPath))
      {
        return *blocked;
      }
    }
    dedup::PhysicalFileIdentity expected;
    expected.volumeSerial = item.volumeSerial;
    if (!dedup::fileIdFromBytes(item.fileId, &expected.fileId))
    {
      return TrashJournal::ReconcileDecision{
        TrashJournal::ItemState::Failed,
        std::nullopt,
        manualRecoveryError(QStringLiteral("Journal file identity is invalid."))};
    }

    bool recoveryBudgetExceeded = false;
    const auto verifyRecycleAncestry = [&](const dedup::InspectedFile& file) {
      const auto current = dedup::queryPhysicalFileHandle(file);
      if (!current) return false;
      const std::optional<qsizetype> reservation =
        recycleAncestryProofHandleReservation(dedup::finalPathString(*current));
      dedup::OperationHandleBudget::AcquireResult admission;
      if (reservation)
      {
        admission = recoveryHandleBudget->tryAcquire(*reservation);
      }
      if (!reservation || !admission)
      {
        recoveryBudgetExceeded = true;
        return false;
      }
      return heldIdentityIsInVolumeRecycleBin(file, *recoveryHandleBudget, admission.lease);
    };

    if (filesystemOpenObserver) filesystemOpenObserver(item.originalPath);
    auto original = openRecoveryFileForReadBudgeted(
      item.originalPath, *recoveryHandleBudget, &recoveryBudgetExceeded);
    const bool originalMissing = !original && isMissingIdentityError(original.error());
    if (!original && !originalMissing)
    {
      return TrashJournal::ReconcileDecision{
        TrashJournal::ItemState::Failed,
        std::nullopt,
        recoveryBudgetExceeded ? manualRecoveryError(QStringLiteral(
                                   "Original recovery locator exceeds "
                                   "native-handle "
                                   "admission."))
                               : QStringLiteral(
                                   "Original path could not be inspected; recovery "
                                   "will retry.")};
    }

    std::optional<BudgetedInspectedFile> stagedFile;
    bool stagedFileIsInRecycleBin = false;
    bool stagedMissing = item.stagedPath.isEmpty();
    if (!item.stagedPath.isEmpty())
    {
      if (filesystemOpenObserver) filesystemOpenObserver(item.stagedPath);
      recoveryBudgetExceeded = false;
      auto staged = openRecoveryFileForReadBudgeted(
        item.stagedPath,
        *recoveryHandleBudget,
        &recoveryBudgetExceeded,
        {},
        dedup::FileContentLeaseMode::NoWriteSharingForMutation);
      stagedMissing = !staged && isMissingIdentityError(staged.error());
      if (!staged && !stagedMissing)
      {
        return TrashJournal::ReconcileDecision{
          TrashJournal::ItemState::Failed,
          std::nullopt,
          recoveryBudgetExceeded ? manualRecoveryError(QStringLiteral(
                                     "Staging recovery locator exceeds "
                                     "native-handle admission."))
                                 : QStringLiteral(
                                     "Staging path could not be inspected; "
                                     "recovery "
                                     "will retry.")};
      }
      if (staged)
      {
        if (!dedup::samePhysicalFile(staged->file.identity, expected))
        {
          return TrashJournal::ReconcileDecision{
            TrashJournal::ItemState::Failed,
            std::nullopt,
            QStringLiteral(
              "Staging path contains a different physical "
              "file.")};
        }
        stagedFile = std::move(*staged);
        stagedFileIsInRecycleBin = verifyRecycleAncestry(stagedFile->file);
      }
    }

    if (stagedFileIsInRecycleBin)
    {
      if (!originalMissing)
      {
        return TrashJournal::ReconcileDecision{
          TrashJournal::ItemState::Failed,
          std::nullopt,
          manualRecoveryError(QStringLiteral(
            "The original path is occupied while the "
            "journaled identity is in the Recycle Bin."))};
      }
      const QByteArray digest = sha256ForRecoveryHandle(stagedFile->file, cancellationToken);
      if (afterRecoveryHashForTesting) afterRecoveryHashForTesting();
      if (recoveryCancellationRequested(cancellationToken))
      {
        return std::unexpected(
          TrashJournal::Error{
            TrashJournal::ErrorCode::Cancelled, QStringLiteral("Recovery cancelled.")});
      }
      if (digest != item.expectedSha256)
      {
        return TrashJournal::ReconcileDecision{
          TrashJournal::ItemState::Failed,
          std::nullopt,
          manualRecoveryError(QStringLiteral(
            "The journaled Recycle Bin destination no longer "
            "matches the expected digest."))};
      }

      const dedup::PhysicalFileIdentity recycledSnapshot = stagedFile->file.identity;
      if (recycledSnapshot.source == dedup::PhysicalFileIdentity::Source::ExtendedFileId)
      {
        recoveryBudgetExceeded = false;
        auto volumeAnchor = openRecoveryVolumeAnchorBudgeted(
          item.originalPath, item.volumeSerial, *recoveryHandleBudget, &recoveryBudgetExceeded);
        if (!volumeAnchor)
        {
          return TrashJournal::ReconcileDecision{
            TrashJournal::ItemState::Failed,
            std::nullopt,
            manualRecoveryError(QStringLiteral(
              "The journaled volume is unavailable for "
              "extended-ID Recycle Bin revalidation."))};
        }
        recoveryBudgetExceeded = false;
        auto finalById = openPhysicalFileByIdBudgeted(
          volumeAnchor->file, expected.fileId, *recoveryHandleBudget, &recoveryBudgetExceeded);
        if (
          !finalById
          || finalById->file.identity.source != dedup::PhysicalFileIdentity::Source::ExtendedFileId
          || !dedup::sameContentSnapshot(finalById->file.identity, recycledSnapshot)
          || !verifyRecycleAncestry(finalById->file))
        {
          return TrashJournal::ReconcileDecision{
            TrashJournal::ItemState::Failed,
            std::nullopt,
            manualRecoveryError(QStringLiteral(
              "The journaled Recycle Bin destination could "
              "not be revalidated by extended file ID."))};
        }
      }
      else if (recycledSnapshot.source == dedup::PhysicalFileIdentity::Source::LegacyFileIndex)
      {
        recoveryBudgetExceeded = false;
        auto finalByLocator = openRecoveryFileForReadBudgeted(
          item.stagedPath, *recoveryHandleBudget, &recoveryBudgetExceeded);
        if (
          !finalByLocator
          || finalByLocator->file.identity.source
               != dedup::PhysicalFileIdentity::Source::LegacyFileIndex
          || !dedup::sameContentSnapshot(finalByLocator->file.identity, recycledSnapshot)
          || !verifyRecycleAncestry(finalByLocator->file))
        {
          return TrashJournal::ReconcileDecision{
            TrashJournal::ItemState::Failed,
            std::nullopt,
            manualRecoveryError(QStringLiteral(
              "The journaled legacy-ID Recycle Bin locator "
              "changed after hashing."))};
        }
      }
      else
      {
        return TrashJournal::ReconcileDecision{
          TrashJournal::ItemState::Failed,
          std::nullopt,
          manualRecoveryError(QStringLiteral(
            "The journaled Recycle Bin destination has no "
            "supported identity proof."))};
      }

      return TrashJournal::ReconcileDecision{
        TrashJournal::ItemState::Reconciled, item.stagedPath, QString()};
    }

    if (original && dedup::samePhysicalFile(original->file.identity, expected))
    {
      if (recoveryCancellationRequested(cancellationToken))
      {
        return std::unexpected(
          TrashJournal::Error{
            TrashJournal::ErrorCode::Cancelled, QStringLiteral("Recovery cancelled.")});
      }
      // The original never left its path, so this item removes nothing and needs no digest check.
      // Comparing the journaled digest here would turn an ordinary edit of the file into a
      // permanent recovery failure.
      if (stagedFile.has_value())
      {
        return TrashJournal::ReconcileDecision{
          TrashJournal::ItemState::Failed,
          std::nullopt,
          manualRecoveryError(QStringLiteral(
            "Original and staging locators are hard-link "
            "aliases; manual recovery is "
            "required."))};
      }
      return TrashJournal::ReconcileDecision{
        TrashJournal::ItemState::RolledBack, QString(), QString()};
    }

    if (stagedFile.has_value())
    {
      if (!originalMissing)
      {
        return TrashJournal::ReconcileDecision{
          TrashJournal::ItemState::Failed,
          std::nullopt,
          QStringLiteral(
            "Original path is occupied; staged recovery will "
            "not overwrite it.")};
      }
      const QByteArray digest = sha256ForRecoveryHandle(stagedFile->file, cancellationToken);
      if (afterRecoveryHashForTesting) afterRecoveryHashForTesting();
      if (recoveryCancellationRequested(cancellationToken))
      {
        return std::unexpected(
          TrashJournal::Error{
            TrashJournal::ErrorCode::Cancelled, QStringLiteral("Recovery cancelled.")});
      }
      if (digest != item.expectedSha256)
      {
        return TrashJournal::ReconcileDecision{
          TrashJournal::ItemState::Failed,
          std::nullopt,
          QStringLiteral(
            "Staged file content no longer matches the "
            "journaled digest.")};
      }
      const QByteArray finalDigest = sha256ForRecoveryHandle(stagedFile->file, cancellationToken);
      if (recoveryCancellationRequested(cancellationToken))
      {
        return std::unexpected(
          TrashJournal::Error{
            TrashJournal::ErrorCode::Cancelled, QStringLiteral("Recovery cancelled.")});
      }
      if (finalDigest != item.expectedSha256)
      {
        return TrashJournal::ReconcileDecision{
          TrashJournal::ItemState::Failed,
          std::nullopt,
          manualRecoveryError(QStringLiteral(
            "Staged file content changed before the rollback "
            "rename."))};
      }
      // The staged handle has DELETE access and denies write sharing. Use it for both the content
      // check and the rollback rename. Reopening the locator here would lose the link between the
      // digest and the object.
      recoveryBudgetExceeded = false;
      auto rolledBack = renameBudgetedInspectedFile(
        *stagedFile,
        item.originalPath,
        dedup::HandleRenamePolicy::SameVolumeRecovery,
        *recoveryHandleBudget,
        &recoveryBudgetExceeded);
      if (!rolledBack)
      {
        return TrashJournal::ReconcileDecision{
          TrashJournal::ItemState::Failed,
          std::nullopt,
          recoveryBudgetExceeded ? manualRecoveryError(QStringLiteral(
                                     "Rollback destination exceeds native-handle "
                                     "admission."))
                                 : QStringLiteral(
                                     "Could not roll staged identity back to its "
                                     "original path.")};
      }
      return TrashJournal::ReconcileDecision{
        TrashJournal::ItemState::RolledBack, QString(), QString()};
    }

    if (!originalMissing || !stagedMissing)
    {
      return TrashJournal::ReconcileDecision{
        TrashJournal::ItemState::Failed,
        std::nullopt,
        QStringLiteral("Recovery identity state is inconsistent.")};
    }
    recoveryBudgetExceeded = false;
    auto volumeAnchor = openRecoveryVolumeAnchorBudgeted(
      item.originalPath, item.volumeSerial, *recoveryHandleBudget, &recoveryBudgetExceeded);
    if (!volumeAnchor)
    {
      return TrashJournal::ReconcileDecision{
        TrashJournal::ItemState::Failed,
        std::nullopt,
        manualRecoveryError(QStringLiteral(
          "The original no-reparse parent directory or "
          "journaled volume is unavailable."))};
    }

    recoveryBudgetExceeded = false;
    auto recycledIdentity = openPhysicalFileByIdBudgeted(
      volumeAnchor->file, expected.fileId, *recoveryHandleBudget, &recoveryBudgetExceeded);
    const bool durableIdentityAbsenceProven =
      !recycledIdentity && isMissingPhysicalIdError(recycledIdentity.error());
    const bool legacyIdentityCheckUnsupported =
      !recycledIdentity && isUnsupportedPhysicalIdLookupError(recycledIdentity.error());
    if (
      !recycledIdentity && !recoveryBudgetExceeded
      && policy == RecoveryPolicy::AcknowledgeAbsentHistory
      && (durableIdentityAbsenceProven || legacyIdentityCheckUnsupported))
    {
      return TrashJournal::ReconcileDecision{
        TrashJournal::ItemState::Reconciled,
        item.stagedPath,
        acknowledgedRecoveryError(item.error, durableIdentityAbsenceProven)};
    }
    if (
      !recycledIdentity || recycledIdentity->file.identity.volumeSerial != item.volumeSerial
      || !dedup::samePhysicalFile(recycledIdentity->file.identity, expected)
      || !verifyRecycleAncestry(recycledIdentity->file))
    {
      return TrashJournal::ReconcileDecision{
        TrashJournal::ItemState::Failed,
        std::nullopt,
        manualRecoveryError(QStringLiteral(
          "The journaled physical identity could not be "
          "verified in the local Recycle Bin; "
          "recovery cannot infer movement."))};
    }
    const QByteArray recycledDigest =
      sha256ForRecoveryHandle(recycledIdentity->file, cancellationToken);
    if (recoveryCancellationRequested(cancellationToken))
    {
      return std::unexpected(
        TrashJournal::Error{
          TrashJournal::ErrorCode::Cancelled, QStringLiteral("Recovery cancelled.")});
    }
    if (recycledDigest != item.expectedSha256)
    {
      return TrashJournal::ReconcileDecision{
        TrashJournal::ItemState::Failed,
        std::nullopt,
        manualRecoveryError(QStringLiteral(
          "The physical identity found in the Recycle Bin no "
          "longer matches the journaled "
          "digest."))};
    }
    recoveryBudgetExceeded = false;
    auto finalById = openPhysicalFileByIdBudgeted(
      volumeAnchor->file, expected.fileId, *recoveryHandleBudget, &recoveryBudgetExceeded);
    if (
      !finalById
      || !dedup::sameContentSnapshot(finalById->file.identity, recycledIdentity->file.identity)
      || !verifyRecycleAncestry(finalById->file))
    {
      return TrashJournal::ReconcileDecision{
        TrashJournal::ItemState::Failed,
        std::nullopt,
        manualRecoveryError(QStringLiteral(
          "The recycled physical identity changed after "
          "hashing; recovery cannot infer "
          "movement."))};
    }
    return TrashJournal::ReconcileDecision{
      TrashJournal::ItemState::Reconciled,
      dedup::finalPathString(finalById->file.identity),
      QString()};
  };

  QVector<qint64> operationOrder;
  QHash<qint64, QVector<TrashJournal::ItemRecord>> itemsByOperation;
  for (TrashJournal::ItemRecord& item : loaded)
  {
    if (!itemsByOperation.contains(item.operationId)) operationOrder.append(item.operationId);
    itemsByOperation[item.operationId].append(std::move(item));
  }
  const auto isTerminal = [](const TrashJournal::ItemState state) {
    return state == TrashJournal::ItemState::Reconciled
           || state == TrashJournal::ItemState::RolledBack;
  };

  qint64 reconciled = 0;
  qint64 rolledBack = 0;
  qint64 failed = 0;
  for (const qint64 operationId : operationOrder)
  {
    QVector<TrashJournal::ItemRecord>& items = itemsByOperation[operationId];
    for (TrashJournal::ItemRecord& item : items)
    {
      // Failed items are decided again on every run; that is the retry path.
      if (isTerminal(item.state)) continue;

      auto update = TrashJournal::decideItem(decide, item);
      if (!update)
      {
        // Only Cancelled escapes decideItem, and nothing has been written for this item.
        result.cancelled = true;
        return result;
      }

      // Step 3: one short write per item. If we crash before it, the filesystem step has already
      // happened.
      auto updatedWrite = coordinatedWrite(
        writeCoordinator,
        [&](QSqlDatabase& database) -> TrashJournal::Result<TrashJournal::ItemRecord> {
          if (update->state == TrashJournal::ItemState::Reconciled)
          {
            const QString deleteError = deleteCacheRow(database, item);
            if (!deleteError.isEmpty())
            {
              // Keep the item retryable rather than reconcile it over a stale cache row.
              update->state = TrashJournal::ItemState::Failed;
              update->stagedPath.reset();
              update->error = QStringLiteral("Cache reconciliation failed: %1").arg(deleteError);
            }
          }
          return TrashJournal::updateItem(database, *update);
        });
      result.errorMessage = writeError(updatedWrite);
      if (!result.errorMessage.isEmpty()) return result;
      if (
        update->state == TrashJournal::ItemState::Reconciled
        && update->error.startsWith(kAcknowledgedRecoveryPrefix))
      {
        ++acknowledgedItems;
      }
      item = std::move(**updatedWrite);
    }

    bool anyFailed = false;
    bool allCompleted = true;
    bool allRolledBack = true;
    for (const TrashJournal::ItemRecord& item : items)
    {
      anyFailed = anyFailed || item.state == TrashJournal::ItemState::Failed;
      allCompleted = allCompleted && isTerminal(item.state);
      allRolledBack = allRolledBack && item.state == TrashJournal::ItemState::RolledBack;

      if (item.state == TrashJournal::ItemState::Reconciled)
        ++reconciled;
      else if (item.state == TrashJournal::ItemState::RolledBack)
        ++rolledBack;
      else if (item.state == TrashJournal::ItemState::Failed)
        ++failed;
    }
    if (anyFailed || !allCompleted) continue;

    if (recoveryCancellationRequested(cancellationToken))
    {
      // The next recovery finishes it: loadIncompleteItems returns terminal items too.
      result.cancelled = true;
      return result;
    }
    // Step 4: one short write per operation whose items are all terminal.
    auto finishedWrite = coordinatedWrite(writeCoordinator, [&](QSqlDatabase& database) {
      return TrashJournal::finishOperation(
        database,
        operationId,
        allRolledBack ? TrashJournal::OperationState::RolledBack
                      : TrashJournal::OperationState::Reconciled);
    });
    result.errorMessage = writeError(finishedWrite);
    if (!result.errorMessage.isEmpty()) return result;
  }

  result.reconciledItems = reconciled;
  result.rolledBackItems = rolledBack;
  result.acknowledgedItems = acknowledgedItems;
  result.failedItems = failed;
  result.success = failed == 0;
  if (!result.success)
  {
    result.errorMessage =
      QStringLiteral("One or more interrupted trash items require manual recovery.");
  }
  return result;
}

QString TrashService::peerLookupSqlForTesting()
{
  return trashPeerLookupSql();
}
