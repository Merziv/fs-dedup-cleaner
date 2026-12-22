#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QString>
#include <QtCore/QtTypes>
#include <cstdint>
#include <expected>
#include <optional>

namespace dedup {

inline constexpr int kDatabaseStorageManifestVersion = 1;

struct DatabaseStorageRoots
{
  QString roamingAppDataDirectory;
  QString localAppDataDirectory;
};

enum class DatabaseRelocationPhase : std::uint8_t
{
  Copying,
  CopyReady,
  DestinationPublished,
  DestinationActivated,
  SourceReactivatedAfterActivationFailure,
};

enum class DatabaseRelocationRecoveryAction : std::uint8_t
{
  None,
  RemoveIncompleteTemporaryAndRetry,
  ResumeDestinationPublication,
  ResumeDestinationActivation,
  FinishSourceCleanup,
  ResolveDestinationActivationFailure,
};

enum class DatabaseRelocationIntent : std::uint8_t
{
  Migrate,
  Fresh,
  UseExisting,
};

// Physical identity of a database file or its folder, independent of the path. The manifest stores
// the volume serial and 128-bit file ID as strings/bytes, because JSON numbers would lose
// precision. The attributes catch a directory, file or reparse point swapped in at the same path.
struct DatabaseStoragePhysicalIdentity
{
  quint64 volumeSerial = 0;
  QByteArray fileId;
  quint32 attributes = 0;
  quint32 reparseTag = 0;
  bool directory = false;

  [[nodiscard]] bool valid() const noexcept;
  [[nodiscard]] bool sameObject(const DatabaseStoragePhysicalIdentity& other) const noexcept;
};

struct PendingDatabaseRelocation
{
  QString operationId;
  QString sourceDatabasePath;
  QString destinationDatabasePath;
  QString temporaryDatabasePath;
  DatabaseRelocationPhase phase = DatabaseRelocationPhase::Copying;
  DatabaseRelocationIntent intent = DatabaseRelocationIntent::UseExisting;
  bool intentRecorded = false;
  bool destinationExistedAtStart = false;
  std::optional<DatabaseStoragePhysicalIdentity> sourceDatabaseIdentity;
  std::optional<DatabaseStoragePhysicalIdentity> sourceParentIdentity;
  std::optional<DatabaseStoragePhysicalIdentity> destinationParentIdentity;
  std::optional<DatabaseStoragePhysicalIdentity> preparedDatabaseIdentity;
  std::optional<DatabaseStoragePhysicalIdentity> publishedDatabaseIdentity;
  // During publishing a compatibility guard is kept at temporaryDatabasePath + ".guard", until the
  // destination is activated.
  std::optional<DatabaseStoragePhysicalIdentity> destinationGuardIdentity;
};

struct DatabaseStorageLocation
{
  QString databasePath;
  QString defaultDatabasePath;
  QString roamingDatabasePath;
  // Set only when the user activated an existing database and the previous one was neither merged
  // nor deleted.
  QString inactiveBackupDatabasePath;
  QString manifestPath;
  QString roamingAppDataDirectory;
  QString localAppDataDirectory;
  qint64 footprintBytes = 0;
  std::optional<PendingDatabaseRelocation> pendingRelocation;
  DatabaseRelocationRecoveryAction pendingRecoveryAction = DatabaseRelocationRecoveryAction::None;
};

class DatabaseStorageManifest final
{
public:
  DatabaseStorageManifest() = delete;

  [[nodiscard]] static DatabaseStorageRoots systemRoots();
  [[nodiscard]] static std::expected<DatabaseStorageLocation, QString>
    resolve(DatabaseStorageRoots roots = {});
  // For recovery only. Atomically replaces an unreadable or unavailable manifest after the user
  // picks a database path. Never changes that database file.
  [[nodiscard]] static std::expected<DatabaseStorageLocation, QString> selectActiveForRecovery(
    const QString& databasePath, DatabaseStorageRoots roots = {});
  [[nodiscard]] static std::expected<DatabaseStorageLocation, QString>
    beginRelocation(const DatabaseStorageLocation& location, PendingDatabaseRelocation pending);
  [[nodiscard]] static std::expected<DatabaseStorageLocation, QString>
    markCopyReady(const DatabaseStorageLocation& location, const QString& operationId);
  [[nodiscard]] static std::expected<DatabaseStorageLocation, QString>
    markDestinationPublished(const DatabaseStorageLocation& location, const QString& operationId);
  [[nodiscard]] static std::expected<DatabaseStorageLocation, QString>
    activateDestination(const DatabaseStorageLocation& location, const QString& operationId);
  [[nodiscard]] static std::expected<DatabaseStorageLocation, QString>
    reactivateSourceAfterActivationFailure(
      const DatabaseStorageLocation& location, const QString& operationId);
  // Must succeed right before the inactive source is removed, once the destination has initialized.
  // Fails if the source file or either parent directory no longer has its recorded identity.
  [[nodiscard]] static std::expected<void, QString>
    validateSourceCleanup(const DatabaseStorageLocation& location, const QString& operationId,
      bool* sourceAlreadyRemoved = nullptr);
  // Authorizes cleanup of this operation's unpublished temporary file. In CopyReady the file must
  // still have its recorded identity. In Copying only the destination parent can be checked.
  [[nodiscard]] static std::expected<void, QString>
    validateTemporaryCleanup(const DatabaseStorageLocation& location, const QString& operationId);
  [[nodiscard]] static std::expected<DatabaseStorageLocation, QString>
    clearPendingRelocation(const DatabaseStorageLocation& location, const QString& operationId);

  [[nodiscard]] static std::expected<DatabaseStoragePhysicalIdentity, QString>
    capturePhysicalIdentity(const QString& path, bool directory);
  [[nodiscard]] static std::expected<void, QString> validatePhysicalIdentity(
    const QString& path,
    bool directory,
    const DatabaseStoragePhysicalIdentity& expected);

  [[nodiscard]] static qint64 databaseFootprintBytes(const QString& databasePath);
};

}  // namespace dedup
