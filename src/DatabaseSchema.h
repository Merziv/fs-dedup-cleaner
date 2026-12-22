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

// Version 2 stores directory paths once in `file_directories`, keeps validation state in
// `files`/`scan_publish_files` and has no oldest/newest touch columns. A cache with any other
// version needs a confirmed clean reset.
inline constexpr int kCurrentDatabaseSchemaVersion = 2;

struct SchemaMaintenanceStatus
{
  bool cleanResetRequired = false;
  int sourceSchemaVersion = 0;
};

// Finds a cached file whose scan run no longer exists. Runs at startup and has to stay an index
// seek.
[[nodiscard]] QString missingRunPreflightSql();

#ifdef FS_DEDUP_TESTING_STORAGE_RESERVE
// For tests: tells the cheap startup recovery preflight from the recovery work itself.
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

// SQLite foreign keys are off by default and set per connection. This turns them on and checks that
// SQLite accepted it. Every production scan-cache connection must call it right after open, before
// any schema or data work.
[[nodiscard]] bool enableAndVerifyForeignKeys(
  QSqlDatabase& db, QString* errorMessage = nullptr);

[[nodiscard]] bool databaseSchemaRequiresCleanReset(
  QSqlDatabase& db, int* sourceSchemaVersion = nullptr, QString* errorMessage = nullptr);

// Creates the full baseline schema in an empty, open database, for reset and fresh-relocation
// replacements. Copies no profile configuration. Refuses a non-empty database, because existing
// caches are never upgraded in place.
bool initializeEmptyDatabaseSchema(QSqlDatabase& db, QString* errorMessage = nullptr);

bool ensureDatabaseSchema(
  QSqlDatabase& db,
  QString* errorMessage = nullptr,
  SchemaMaintenanceStatus* maintenanceStatus = nullptr,
  const std::atomic_bool* cancelToken = nullptr);

// Creates the staging indexes on the inactive publication table. Both index sets have identical
// definitions and stay with their table when the names are swapped, so queries have to look up
// which set currently belongs to `files`.
[[nodiscard]] bool ensureScanPublishFileIndexes(QSqlDatabase& db, QString* errorMessage = nullptr);

// Returns the index of the pair that currently belongs to `files`. The name is internal and safe to
// put in an INDEXED BY clause. Read-only. Checks both sides of the pair and fails on a partly
// swapped layout.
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

// For tests and maintenance: splits a file path, makes sure its file_directories row exists and
// returns (dirId, leafName).
[[nodiscard]] bool ensureFileDirectoryForPath(
  QSqlDatabase& db,
  QStringView path,
  qint64* dirId,
  QString* leafName,
  QString* errorMessage = nullptr);

// The results revision: a one-row table whose random token is replaced by triggers on every write
// the duplicate-group aggregate can see. The lineage changes whenever ensureDatabaseSchema()
// (re)creates the objects.
struct ResultsRevisionState
{
  QByteArray lineage;
  qint64 revision = 0;
};

// Returns a value only when the table, its row and all 15 triggers match their definitions. Runs
// several reads, so call it inside your transaction when the result must share a snapshot with
// other reads.
[[nodiscard]] std::optional<ResultsRevisionState> readResultsRevisionState(const QSqlDatabase& db);

}  // namespace dedup
