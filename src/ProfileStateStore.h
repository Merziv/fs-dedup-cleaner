#pragma once

// The profile state store deliberately has no dependency on the scan-cache
// database.  It owns the small amount of configuration which should survive
// cache relocation/reset and is safe to open before the scan database.

#include <QtCore/QByteArray>
#include <QtCore/QString>
#include <QtCore/QVector>
#include <QtSql/QSqlDatabase>

#include <expected>

namespace dedup {

inline constexpr int kProfileStateSchemaVersion = 1;

enum class ProfileScopeKind : unsigned char
{
  Included = 0,
  Excluded = 1,
};

struct ProfileScopeRecord
{
  QString path;
  bool enabled = true;

  friend bool operator==(const ProfileScopeRecord&, const ProfileScopeRecord&) = default;
};

// Locator exclusions are policy, rather than scan results.  The provenance
// fields intentionally remain scalar values: a profile database must not
// carry a foreign key into a relocatable scan-cache database.
struct ProfileLocatorExclusionRecord
{
  QString path;
  QString anchorScope;
  QByteArray sourceCacheIdentity;
  qint64 sourceIssueId = 0;
  QString sourceIssueOperation;
  qint64 sourceIssueTimestampMs = 0;
  qint64 createdMs = 0;

  friend bool operator==(
    const ProfileLocatorExclusionRecord&,
    const ProfileLocatorExclusionRecord&) = default;
};

enum class ProfileInitializationState : unsigned char
{
  Uninitialized = 0,
  Initialized = 1,
};

struct ProfileStateProvenance
{
  ProfileInitializationState state{ProfileInitializationState::Uninitialized};
  QString origin = QStringLiteral("new");
  QByteArray sourceCacheIdentity;
  int sourceSchemaVersion = 0;
  qint64 initializedMs = 0;
};

struct ProfileConfigurationSnapshot
{
  qint64 revision = 0;
  QByteArray configurationDigest;
  qint64 updatedMs = 0;
  ProfileStateProvenance provenance;
  QVector<ProfileScopeRecord> includedScopes;
  QVector<ProfileScopeRecord> excludedScopes;
  QVector<ProfileLocatorExclusionRecord> locatorExclusions;

  [[nodiscard]] bool isEmpty() const noexcept
  {
    return includedScopes.isEmpty() && excludedScopes.isEmpty() && locatorExclusions.isEmpty();
  }

  friend bool operator==(
    const ProfileConfigurationSnapshot& lhs,
    const ProfileConfigurationSnapshot& rhs)
  {
    return lhs.includedScopes == rhs.includedScopes
        && lhs.excludedScopes == rhs.excludedScopes
        && lhs.locatorExclusions == rhs.locatorExclusions;
  }
};

struct ProfileStateHealth
{
  bool ready = false;
  bool exists = false;
  bool created = false;
  // The profile database is bound to the physical object first observed at
  // this fixed locator.  A replacement is never accepted merely because it
  // contains valid profile tables: callers must see the identity failure and
  // re-establish the profile explicitly.
  bool identityBound = false;
  bool identityVerified = false;
  bool replacementDetected = false;
  int schemaVersion = 0;
  qint64 revision = 0;
  QByteArray configurationDigest;
  QByteArray databaseIdentity;
  QByteArray parentIdentity;
  QString databasePath;
  QString errorMessage;
  ProfileStateProvenance provenance;
};

class ProfileStateStore final
{
public:
  ProfileStateStore();
  explicit ProfileStateStore(QString databasePath);
  ~ProfileStateStore();

  ProfileStateStore(const ProfileStateStore&) = delete;
  ProfileStateStore& operator=(const ProfileStateStore&) = delete;
  ProfileStateStore(ProfileStateStore&&) = delete;
  ProfileStateStore& operator=(ProfileStateStore&&) = delete;

  // These paths are profile-owned and never follow the relocatable scan
  // cache.  Tests and recovery tools may pass an explicit absolute path to
  // the constructor instead.
  [[nodiscard]] static QString defaultProfileDirectory();
  [[nodiscard]] static QString defaultDatabasePath();

  bool open(QString* errorMessage = nullptr);
  void close();
  [[nodiscard]] bool isOpen() const noexcept;
  [[nodiscard]] QString databasePath() const;
  [[nodiscard]] ProfileStateHealth health() const;

  [[nodiscard]] std::expected<ProfileConfigurationSnapshot, QString> loadSnapshot() const;
  [[nodiscard]] std::expected<ProfileStateProvenance, QString> loadProvenance() const;

  // A newly created store is deliberately left Uninitialized until startup
  // makes an explicit choice.  Calling this records the user's choice to keep
  // an intentionally empty profile.
  bool initializeEmptyProfile(QString* errorMessage = nullptr);

  // The replacement is atomic.  A revision is advanced only when the
  // effective configuration changes, and the digest is computed from the
  // committed values rather than caller ordering.
  bool replaceConfiguration(
    const QVector<ProfileScopeRecord>& includedScopes,
    const QVector<ProfileScopeRecord>& excludedScopes,
    const QVector<ProfileLocatorExclusionRecord>& locatorExclusions,
    QString* errorMessage = nullptr);

  bool setScopeEnabled(
    ProfileScopeKind kind,
    const QString& path,
    bool enabled,
    QString* errorMessage = nullptr);

  bool addLocatorExclusion(
    const ProfileLocatorExclusionRecord& exclusion,
    QString* errorMessage = nullptr);
  bool removeLocatorExclusion(const QString& path, QString* errorMessage = nullptr);

  [[nodiscard]] static QByteArray configurationDigest(const ProfileConfigurationSnapshot& snapshot);

  // JSON export/import is a portable configuration backup.  Numeric values
  // are encoded as decimal strings so no JavaScript-number precision is
  // involved.  Import never trusts the incoming revision: local revisions
  // remain monotonic.
  bool exportConfiguration(const QString& destinationPath, QString* errorMessage = nullptr) const;
  bool importConfiguration(
    const QString& sourcePath,
    bool replaceExisting,
    QString* errorMessage = nullptr);

  // Creates and validates a SQLite snapshot in the destination directory.
  // The destination must not be the active database and is never activated
  // implicitly.
  bool backupDatabase(const QString& destinationPath, QString* errorMessage = nullptr) const;
  [[nodiscard]] static bool validateDatabaseFile(
    const QString& databasePath,
    ProfileStateHealth* health = nullptr,
    QString* errorMessage = nullptr);

private:
  struct Metadata
  {
    qint64 revision = 0;
    QByteArray digest;
    qint64 updatedMs = 0;
  };

  [[nodiscard]] bool createSchema(QString* errorMessage);
  [[nodiscard]] bool loadMetadata(Metadata* metadata, QString* errorMessage) const;
  [[nodiscard]] bool loadRows(
    ProfileConfigurationSnapshot* snapshot,
    QString* errorMessage,
    bool verifyMetadata) const;
  [[nodiscard]] bool storeRevisionAndDigest(
    const ProfileConfigurationSnapshot& snapshot,
    qint64 previousRevision,
    const QString& initializationOrigin,
    const QByteArray& sourceCacheIdentity,
    int sourceSchemaVersion,
    QString* errorMessage);
  [[nodiscard]] bool validateSnapshot(
    const ProfileConfigurationSnapshot& snapshot,
    QString* errorMessage) const;
  [[nodiscard]] bool verifyPhysicalIdentity(QString* errorMessage) const;
  [[nodiscard]] bool bindOrVerifyPhysicalIdentity(QString* errorMessage);
  [[nodiscard]] bool replaceConfigurationInTransaction(
    const ProfileConfigurationSnapshot& desired,
    const QString& initializationOrigin,
    const QByteArray& sourceCacheIdentity,
    int sourceSchemaVersion,
    bool replaceExisting,
    QString* errorMessage);

  QString m_databasePath;
  QString m_connectionName;
  QSqlDatabase m_database;
  bool m_createdOnOpen = false;
  QByteArray m_databaseIdentity;
  QByteArray m_parentIdentity;
  bool m_identityBound = false;
};

}  // namespace dedup
