#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QString>
#include <QtCore/QVector>
#include <atomic>
#include <cstdint>
#include <optional>

#ifdef FS_DEDUP_TESTING_STORAGE_RESERVE
#include <functional>
#endif

QT_FORWARD_DECLARE_CLASS(QSqlDatabase)

namespace dedup {

// Schema version 2 normalizes file directory paths into `file_directories`,
// folds cache validation state onto `files`/`scan_publish_files`, and drops
// derived oldest/newest touch columns. Caches with unsupported versions are
// handled via migration (where supported) or explicit clean reset.
inline constexpr int kCurrentDatabaseSchemaVersion = 2;

struct SchemaMaintenanceStatus
{
  bool cleanResetRequired = false;
  int sourceSchemaVersion = 0;
};

// The cache deliberately keeps a small, explicit index contract.  Every
// entry below is exercised by a production-shaped EXPLAIN QUERY PLAN gate in
// the schema tests.  Keeping the SQL shape beside the index name makes an
// index change reviewable: a replacement must still prepare and use the same
// bounded access path.
struct ProductionQueryIndexManifestEntry final
{
  QString queryName;
  QString indexName;
  QString explainSql;
  // A full publication swaps the table objects, so SQLite naturally moves
  // the equivalent staging index family onto `files`.  Production SQL
  // resolves this paired name at runtime; the manifest keeps both names so
  // schema/EXPLAIN gates can validate either published orientation.
  QString alternateIndexName;
};

[[nodiscard]] const QVector<ProductionQueryIndexManifestEntry>&
  productionQueryIndexManifest();

#ifdef FS_DEDUP_TESTING_STORAGE_RESERVE
// A narrow observer used by schema tests to distinguish the cheap startup
// recovery preflight from the bounded recovery work.  It is intentionally
// test-only so production callers cannot depend on recovery implementation
// details.
struct StartupRecoveryTestStats
{
  bool unfinishedRunPreflightChecked = false;
  bool unfinishedRunPreflightFound = false;
  bool missingRunPreflightChecked = false;
  bool missingRunPreflightFound = false;
  bool fullFilesCleanupAttempted = false;
  bool fullFilesCleanupSkipped = false;
};

using StartupRecoveryTestObserver = std::function<void(const StartupRecoveryTestStats&)>;

void setStartupRecoveryTestObserverForTesting(StartupRecoveryTestObserver observer);
#endif

bool validateDatabaseSchemaVersion(QSqlDatabase& db, QString* errorMessage = nullptr);

// SQLite foreign-key enforcement is connection-local and disabled by default.
// Every production scan-cache connection must enable it immediately after open
// and verify that SQLite accepted the setting before any schema or data work.
[[nodiscard]] bool enableAndVerifyForeignKeys(
  QSqlDatabase& db, QString* errorMessage = nullptr);

[[nodiscard]] bool databaseSchemaRequiresCleanReset(
  QSqlDatabase& db, int* sourceSchemaVersion = nullptr, QString* errorMessage = nullptr);

// Creates the complete baseline schema in an empty, already-open SQLite
// database.  It is used for reset and fresh-relocation replacements, which
// copy no profile configuration.  A non-empty database is refused: existing
// caches are never upgraded in place.
bool initializeEmptyDatabaseSchema(QSqlDatabase& db, QString* errorMessage = nullptr);

bool ensureDatabaseSchema(
  QSqlDatabase& db,
  QString* errorMessage = nullptr,
  SchemaMaintenanceStatus* maintenanceStatus = nullptr,
  const std::atomic_bool* cancelToken = nullptr);

// Ensure the staging index family exists on the inactive publication image.
// The paired canonical/staging families have identical definitions; after a
// table-object swap SQLite keeps each family attached to its original object,
// so production queries resolve whichever family currently owns `files`.
[[nodiscard]] bool ensureScanPublishFileIndexes(QSqlDatabase& db, QString* errorMessage = nullptr);

// Return the index from the paired publication family that currently belongs
// to `files`.  The returned identifier is an internal schema name and is safe
// to interpolate into an INDEXED BY clause.  This read-only probe deliberately
// validates both sides of the pair so a partially swapped layout fails closed.
[[nodiscard]] QString activePublicationIndexName(
  const QSqlDatabase& db,
  const QString& canonicalIndexName,
  QString* errorMessage = nullptr);

[[nodiscard]] bool validateCurrentStorageLayout(
  QSqlDatabase& db, QString* errorMessage = nullptr);

[[nodiscard]] bool ensureFileDirectoryId(
  QSqlDatabase& db,
  const QString& dirPath,
  const QByteArray& dirKey,
  qint64* dirId,
  QString* errorMessage = nullptr);

[[nodiscard]] std::optional<qint64> lookupFileDirectoryId(
  const QSqlDatabase& db,
  const QByteArray& dirKey,
  QString* errorMessage = nullptr);

// Convenience helper for tests/maintenance: splits a canonical file path,
// ensures its file_directories row, and outputs (dirId, leafName).
[[nodiscard]] bool ensureFileDirectoryForPath(
  QSqlDatabase& db,
  QStringView path,
  qint64* dirId,
  QString* leafName,
  QString* errorMessage = nullptr);

// The durable results revision: a one-row table whose random token is replaced
// by triggers on every write the duplicate-group aggregate can observe.  The
// lineage changes whenever ensureDatabaseSchema() (re)creates the objects.
struct ResultsRevisionState
{
  QByteArray lineage;
  qint64 revision = 0;
};

// Returns a value only when the table, its row and all 15 triggers match the
// expected definitions exactly.  It runs several reads: call it inside the
// caller's transaction when the result must share a snapshot with other reads.
[[nodiscard]] std::optional<ResultsRevisionState> readResultsRevisionState(const QSqlDatabase& db);

}  // namespace dedup
