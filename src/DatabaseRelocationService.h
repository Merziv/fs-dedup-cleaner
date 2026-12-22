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
  // Relocation validation is deliberately bounded before SQLite is opened.  A
  // database file can advertise a page geometry which is much larger than the
  // bytes currently present on disk; both the physical file size and the
  // advertised logical size are therefore checked.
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
    // Only the safety-critical Trash journal is copied; profile configuration
    // is owned by the fixed profile store.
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
    // When supplied by the manifest owner, this must be a unique sibling of
    // destinationDatabasePath. Recording it before copy begins makes an
    // interrupted copy deterministic to recover without scanning a folder.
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
    // The exact object published by the service is required for any later
    // rollback.  A path-only rollback could delete a replacement object.
    std::optional<DatabaseStoragePhysicalIdentity> destinationDatabaseIdentity;
    ValidationResult validation;
    QString errorMessage;
  };

  [[nodiscard]] static CandidateInspection inspectDestination(const InspectRequest& request);
  [[nodiscard]] static CandidateInspection inspectExistingDestination(
    const QString& databasePath, const Hooks& hooks = {});

  // The source must be closed and checkpointed. Any SQLite sidecar causes a
  // fail-closed result; WAL/SHM files are never copied.  FreshPreservingTrash
  // creates a detached content cache and preserves only Trash; it requires
  // the caller to have extracted profile configuration before publication.
  [[nodiscard]] static PreparedRelocation prepare(const PrepareRequest& request);

  // Validates a closed destination database and returns it to DELETE journal
  // mode so publication is a single-file operation.
  [[nodiscard]] static ValidationResult validateDatabaseFile(
    const QString& databasePath,
    ValidationPolicy policy = ValidationPolicy::CurrentSchema,
    InspectedFile* heldLease = nullptr);

  // Non-mutating compatibility inspection for a user-selected existing
  // database. This accepts initialized schemas up to the current version so
  // the normal one-time reset flow remains available after activation.
  [[nodiscard]] static ValidationResult validateExistingDatabaseFile(const QString& databasePath);
  // Only the controller's canonical inactive destination may opt into this
  // exact empty guard check. Ordinary occupied destinations remain rejected.
  [[nodiscard]] static bool validateCompatibilityGuard(
    const QString& path, const DatabaseStoragePhysicalIdentity& expected,
    QString* errorMessage = nullptr, InspectedFile* heldLease = nullptr);
  [[nodiscard]] static bool restoreCompatibilityGuard(
    const PendingDatabaseRelocation& pending, QString* errorMessage = nullptr);
  [[nodiscard]] static bool discardActivatedCompatibilityGuard(
    const PendingDatabaseRelocation& pending, QString* errorMessage = nullptr);
  // Performs the bounded SQLite header/size check used before any expensive
  // schema, journal, or integrity validation.  This is also used by the
  // helper process to reject hostile sparse files before opening SQLite.
  [[nodiscard]] static std::expected<DatabaseSizeInfo, QString>
    inspectDatabaseSize(const QString& databasePath);
  // Conservative estimate for the configuration and Trash-journal tables retained by Start
  // fresh. Returns -1 when the source cannot be inspected.
  [[nodiscard]] static qint64 estimateFreshDatabaseBytes(const QString& databasePath);

  // Publishes only inside the destination directory. It never removes,
  // renames, or otherwise changes the source database.
  [[nodiscard]] static PublishResult publish(PreparedRelocation* prepared, const Hooks& hooks = {});

  // Removes a destination this service published while the source is still
  // authoritative. This intentionally requires an explicit confirmation.
  [[nodiscard]] static bool rollbackPublishedDestination(
    const PublishResult& published,
    RollbackConfirmation confirmation,
    QString* errorMessage = nullptr);

  // Best-effort cleanup for a unique unpublished temporary file.
  [[nodiscard]] static bool
    discardPrepared(PreparedRelocation* prepared, QString* errorMessage = nullptr);

  // Removes a database and its SQLite sidecars only after binding each target
  // to its physical identity.  Callers must retain their manifest when this
  // returns false because the cleanup target was ambiguous or could not be
  // removed safely.
  [[nodiscard]] static bool removeDatabaseAndSidecars(
    const QString& databasePath, QString* errorMessage = nullptr);
  [[nodiscard]] static bool removeDatabaseAndSidecars(
    const QString& databasePath,
    const DatabaseStoragePhysicalIdentity& expectedDatabaseIdentity,
    QString* errorMessage = nullptr);

  // Returns the physical footprint of the main database and all SQLite
  // sidecars.  A missing sidecar contributes zero; an unreadable, non-regular,
  // linked, or overflowed entry fails closed with std::nullopt.
  [[nodiscard]] static std::optional<qint64>
    databaseFootprintBytesForAdmission(const QString& databasePath);

  [[nodiscard]] static QStringList sqliteSidecarPaths(const QString& databasePath);
};

}  // namespace dedup
