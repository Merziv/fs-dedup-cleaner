#pragma once

#include "DatabaseStorageLocation.h"

#include <QtCore/QByteArray>
#include <QtCore/QHash>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>

namespace dedup {

struct InspectedFile;

class DatabaseRelocationService final
{
public:
  // Checked before SQLite opens the file. The header can claim far more pages than are on disk, so
  // both the file size and the claimed logical size are limited.
  inline static constexpr qint64 kMaximumDatabaseBytes =
    128LL * 1024LL * 1024LL * 1024LL;
  inline static constexpr qint64 kMaximumDatabasePages = 268435456LL;

  struct DatabaseSizeInfo
  {
    qint64 fileBytes = 0;
    qint64 pageCount = 0;
    qint64 pageSize = 0;
    qint64 logicalBytes = 0;
  };

  enum class PrepareMode : std::uint8_t
  {
    ExistingDatabaseSnapshot,
    // Copies only the Trash journal. Profile configuration belongs to the separate profile store.
    FreshPreservingTrash,
  };

  enum class RollbackConfirmation : std::uint8_t
  {
    NotConfirmed,
    Confirmed,
  };

  enum class ValidationPolicy : std::uint8_t
  {
    CurrentSchema,
    SupportedInitializedExisting,
  };

  struct DestinationVolume
  {
    bool valid = false;
    bool ready = false;
    bool readOnly = true;
    bool localFixed = false;
    qint64 bytesAvailable = 0;
    QString rootPath;
    QString fileSystem;
    QString errorMessage;
  };

  struct Hooks
  {
    std::function<DestinationVolume(const QString&)> volumeProbe;
    std::function<bool(const QString&, QString*)> writeProbe;
    std::function<bool(const QString&, QString*)> sqliteWalProbe;
    std::function<bool(
      const QString&,
      const QString&,
      const std::atomic_bool*,
      const std::function<void(qint64, qint64, const QString&)>&,
      QString*)>
      copyFile;
    std::function<bool(const QString&, const QString&, QString*)> publishFile;
    std::function<bool(const QString&, QString*)> flushFile;
  };

  struct InspectRequest
  {
    QString sourceDatabasePath;
    QString destinationDirectory;
    QString finalFileName = QStringLiteral("dedup_cache_safe.sqlite");
    qint64 operatingReserveBytes = 5LL * 1024LL * 1024LL * 1024LL;
    qint64 estimatedSnapshotBytes = -1;
    Hooks hooks;
    std::optional<DatabaseStoragePhysicalIdentity> destinationGuardIdentity;
  };

  struct CandidateInspection
  {
    bool acceptable = false;
    QString sourceDatabasePath;
    QString destinationDirectory;
    QString destinationDatabasePath;
    QString fileSystem;
    qint64 sourceBytes = 0;
    qint64 requiredBytes = 0;
    qint64 availableBytes = 0;
    QString warningMessage;
    QString errorMessage;
  };

  struct ValidationResult
  {
    bool valid = false;
    bool trashJournalSchemaReady = false;
    int schemaVersion = 0;
    QHash<QString, qint64> rowCounts;
    QString errorMessage;
  };

  struct VerifiedFileSnapshot
  {
    DatabaseStoragePhysicalIdentity physicalIdentity;
    qint64 sizeBytes = 0;
    qint64 changeTime100ns = 0;
    quint64 linkCount = 0;
    bool deleteJournalMode = false;
    bool trashJournalSchemaReady = false;
    QByteArray sqliteHeader;
  };

  struct PrepareRequest
  {
    InspectRequest destination;
    PrepareMode mode = PrepareMode::ExistingDatabaseSnapshot;
    // Set by the manifest owner. Has to be a unique sibling of destinationDatabasePath. Recording
    // it before the copy starts lets recovery find an interrupted copy without scanning a folder.
    QString temporaryDatabasePath;
    const std::atomic_bool* cancellationToken = nullptr;
    std::function<void(qint64, qint64, const QString&)> progressCallback;
  };

  struct PreparedRelocation
  {
    bool prepared = false;
    bool cancelled = false;
    bool sourceAuthoritative = true;
    PrepareMode mode = PrepareMode::ExistingDatabaseSnapshot;
    QString sourceDatabasePath;
    QString temporaryDatabasePath;
    QString destinationDatabasePath;
    qint64 sourceBytes = 0;
    qint64 destinationBytes = 0;
    std::optional<DatabaseStoragePhysicalIdentity> sourceDatabaseIdentity;
    std::optional<DatabaseStoragePhysicalIdentity> sourceParentIdentity;
    std::optional<DatabaseStoragePhysicalIdentity> destinationParentIdentity;
    std::optional<DatabaseStoragePhysicalIdentity> preparedDatabaseIdentity;
    std::optional<DatabaseStoragePhysicalIdentity> destinationGuardIdentity;
    std::optional<VerifiedFileSnapshot> verifiedPreparedSnapshot;
    QString warningMessage;
    ValidationResult validation;
    QString errorMessage;
  };

  struct PublishResult
  {
    bool published = false;
    bool destinationCreatedByService = false;
    bool sourceAuthoritative = true;
    int fullValidationCount = 0;
    QString destinationDatabasePath;
    // The object the service published. Rollback needs it, because deleting by path could hit a
    // replacement.
    std::optional<DatabaseStoragePhysicalIdentity> destinationDatabaseIdentity;
    ValidationResult validation;
    QString errorMessage;
  };

  [[nodiscard]] static CandidateInspection inspectDestination(const InspectRequest& request);
  [[nodiscard]] static CandidateInspection inspectExistingDestination(
    const QString& databasePath, const Hooks& hooks = {});

  // The source must be closed and checkpointed. Any SQLite sidecar makes this fail, and WAL/SHM
  // files are never copied. FreshPreservingTrash creates a separate content cache with only the
  // Trash journal. The caller must have extracted the profile configuration before publishing.
  [[nodiscard]] static PreparedRelocation prepare(const PrepareRequest& request);

  // Validates a closed destination database and returns it to DELETE journal mode, so publishing
  // moves a single file.
  [[nodiscard]] static ValidationResult validateDatabaseFile(
    const QString& databasePath,
    ValidationPolicy policy = ValidationPolicy::CurrentSchema,
    InspectedFile* heldLease = nullptr);

  // Read-only check of an existing database picked by the user. Accepts initialized schemas up to
  // the current version, so the one-time reset is still offered after activation.
  [[nodiscard]] static ValidationResult validateExistingDatabaseFile(const QString& databasePath);
  // Only for the controller's own inactive destination holding this empty guard. Other occupied
  // destinations are still rejected.
  [[nodiscard]] static bool validateCompatibilityGuard(
    const QString& path, const DatabaseStoragePhysicalIdentity& expected,
    QString* errorMessage = nullptr, InspectedFile* heldLease = nullptr);
  [[nodiscard]] static bool restoreCompatibilityGuard(
    const PendingDatabaseRelocation& pending, QString* errorMessage = nullptr);
  [[nodiscard]] static bool discardActivatedCompatibilityGuard(
    const PendingDatabaseRelocation& pending, QString* errorMessage = nullptr);
  // Leaves every other file alone and returns false.
  static bool removeCompatibilityGuard(const QString& path);
  // Quick SQLite header and size check before the expensive schema, journal or integrity
  // validation. The helper process uses it too, to reject hostile sparse files before opening
  // SQLite.
  [[nodiscard]] static std::expected<DatabaseSizeInfo, QString>
    inspectDatabaseSize(const QString& databasePath);
  // Upper estimate, in bytes, of the database Start fresh creates. An empty path means there is no
  // source to keep anything from. Returns -1 when a named source cannot be inspected.
  [[nodiscard]] static qint64 estimateFreshDatabaseBytes(const QString& databasePath);

  // Publishes only inside the destination directory. Never removes, renames or changes the source
  // database.
  [[nodiscard]] static PublishResult publish(PreparedRelocation* prepared, const Hooks& hooks = {});

  // Removes a destination this service published while the source is still the active database.
  // Needs explicit confirmation.
  [[nodiscard]] static bool rollbackPublishedDestination(
    const PublishResult& published,
    RollbackConfirmation confirmation,
    QString* errorMessage = nullptr);

  // Best-effort cleanup for a unique unpublished temporary file.
  [[nodiscard]] static bool
    discardPrepared(PreparedRelocation* prepared, QString* errorMessage = nullptr);

  // Removes a database and its SQLite sidecars, each only after its physical identity is bound. On
  // false the target was ambiguous or could not be removed safely, so callers must keep their
  // manifest.
  [[nodiscard]] static bool removeDatabaseAndSidecars(
    const QString& databasePath, QString* errorMessage = nullptr);
  [[nodiscard]] static bool removeDatabaseAndSidecars(
    const QString& databasePath,
    const DatabaseStoragePhysicalIdentity& expectedDatabaseIdentity,
    QString* errorMessage = nullptr);

  // Bytes used by the main database and all SQLite sidecars. A missing sidecar counts as zero.
  // Returns std::nullopt for an unreadable, non-regular or linked entry, or on overflow.
  [[nodiscard]] static std::optional<qint64>
    databaseFootprintBytesForAdmission(const QString& databasePath);

  [[nodiscard]] static QStringList sqliteSidecarPaths(const QString& databasePath);
};

}  // namespace dedup
