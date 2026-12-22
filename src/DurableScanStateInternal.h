#pragma once

#include "DurableScanState.h"

#include <QtCore/QByteArrayView>
#include <QtCore/QLoggingCategory>
#include <QtCore/QStringView>
#include <QtSql/QSqlQuery>

Q_DECLARE_LOGGING_CATEGORY(durableScanStateLog)

namespace dedup::durable_scan_internal {

// The smaller charge applies only to compact, small rows without dependencies. Deleting them
// dirties far fewer index pages than the 1 MiB full-path limit allows for.
inline constexpr int kGcFileSubpageRows = 4096;
// Each directory candidate is probed for dependencies only in tables that still have rows in this
// session. Keep slices small so every write yields quickly.
inline constexpr int kGcDirectorySubpageRows = 2048;
inline constexpr qint64 kGcWriterQuantumMs = 25;
inline constexpr qint64 kGcIdleWriterQuantumMs = 200;

struct MembershipPrefixCache final
{
  qint64 sessionId = 0;
  QString lastDirKey;
  qint64 lastPrefixId = -1;
  QHash<QString, qint64> ids;

  void resetForSession(const qint64 nextSessionId)
  {
    if (sessionId != nextSessionId)
    {
      sessionId = nextSessionId;
      lastDirKey.clear();
      lastPrefixId = -1;
      ids.clear();
    }
  }
};

struct GcNumericPage
{
  QVector<qint64> ids;
  qint64 rowsExamined = 0;
  qint64 projectedWalBytes = 0;
  qint64 compactRows = 0;
  bool budgetExhausted = false;
  bool uniformState = false;
  int stateValue = 0;
};

struct MembershipGcKey final
{
  qint64 prefixId = 0;
  QByteArray leafHash;
};

struct CheckedGenerationLeaseHint final
{
  int checkedGeneration = 0;
  bool known = false;
};

[[nodiscard]] qint64 nowMs();

// Clamps the projected WAL allowance a caller asks for per transaction to the idle-cleanup maximum.
// The passive-checkpoint limits still apply.
[[nodiscard]] qint64 gcWalGrowthBudget(qint64 requested) noexcept;

[[nodiscard]] std::optional<qint64> databaseWalBytes(
  const QSqlDatabase& database, QString* errorMessage);

[[nodiscard]] qint64 saturatingAdd(qint64 left, qint64 right) noexcept;

[[nodiscard]] qint64 saturatingMultiplyNonNegative(qint64 left, qint64 right) noexcept;

bool fail(const QString& message, QString* errorMessage);
bool fail(const QSqlQuery& query, QString* errorMessage);

bool rollback(QSqlDatabase& database, const QString& message, QString* errorMessage);
bool rollback(QSqlDatabase& database, const QSqlQuery& query, QString* errorMessage);

[[nodiscard]] bool validIdentity(const QByteArray& value, qsizetype size) noexcept;

[[nodiscard]] bool verifyJournalCandidatePlanIdentity(
  const QSqlDatabase& database,
  qint64 sessionId,
  const DiscoveryCandidatePlanIdentity& expectedIdentity,
  QString* errorMessage);

[[nodiscard]] QByteArray encodeCompactDiscoveryLeafKey(QStringView leafName);

[[nodiscard]] std::optional<QByteArray> compactDiscoveryLeafKey(QStringView leafName);

[[nodiscard]] bool matchesCompactDiscoveryLeafKey(QStringView leafName, QByteArrayView leafKey);

[[nodiscard]] std::optional<QString> compactDiscoveryLeafName(QStringView relativePath);

[[nodiscard]] bool materializeCompactDiscoveryPath(
  const QString& directoryPath,
  const QString& scopeLocator,
  const QString& leafName,
  const QByteArray& leafKey,
  QString* relativePath,
  QByteArray* pathKey);

[[nodiscard]] QString nonNullMembershipText(const QString& value);

[[nodiscard]] std::optional<qint64> lookupMembershipPrefixId(
  QSqlDatabase& database,
  qint64 sessionId,
  const QString& dirKey,
  MembershipPrefixCache& cache,
  QString* errorMessage);

[[nodiscard]] QString escapeSqlLikeWithBang(QString value);

[[nodiscard]] QString joinedDirectoryLocator(
  const QString& scopeLocator, const QString& relativePath);

[[nodiscard]] bool normalizeDirectoryIssuesInTransaction(
  QSqlDatabase& database, qint64 sessionId, QString* errorMessage);

[[nodiscard]] bool pruneCachedLocatorInTransaction(
  QSqlDatabase& database, const QString& locator);

[[nodiscard]] QString completedSessionActiveWorkSql();

[[nodiscard]] std::optional<qint64> compactGcWalBytesPerRow(
  QSqlDatabase& database, QString* errorMessage);

[[nodiscard]] QString compactGcFileRowPredicate(
  const QString& alias,
  bool files,
  bool checkCloudWork = true,
  bool allowPendingState = false);

[[nodiscard]] std::optional<GcNumericPage> selectBudgetedGcFilePage(
  QSqlDatabase& database,
  const QString& tableName,
  qint64 sessionId,
  qint64 cursor,
  int maximumRows,
  qint64 availableWalBytes,
  qint64 compactRowCharge,
  QString* errorMessage,
  bool checkCloudWork = true,
  bool allowPendingState = false);

[[nodiscard]] std::optional<QVector<qint64>> selectSupersededSessionNumericPage(
  QSqlDatabase& database,
  const QString& tableName,
  const QString& idColumn,
  qint64 sessionId,
  qint64 cursor,
  int maximumRows,
  const QString& predicate,
  bool useCursor,
  QString* errorMessage);

[[nodiscard]] std::optional<QVector<qint64>> selectGcDirectoryCandidates(
  QSqlDatabase& database,
  qint64 sessionId,
  qint64 cursor,
  int maximumRows,
  QString* errorMessage,
  bool completedOnly = false);

[[nodiscard]] std::optional<bool> sessionTableHasRows(
  QSqlDatabase& database,
  const QString& tableName,
  qint64 sessionId,
  QString* errorMessage);

[[nodiscard]] std::optional<qint64> deleteGcDeletableDirectories(
  QSqlDatabase& database,
  qint64 sessionId,
  const QVector<qint64>& candidates,
  QString* errorMessage,
  bool completedOnly = false,
  bool checkFiles = true,
  bool checkSpool = true,
  bool checkCompletionQueue = true);

[[nodiscard]] bool deleteSupersededSessionNumericPage(
  QSqlDatabase& database,
  const QString& tableName,
  const QString& idColumn,
  qint64 sessionId,
  const QVector<qint64>& ids,
  qint64* rowsRemoved,
  QString* errorMessage);

[[nodiscard]] bool deleteBudgetedGcFilePage(
  QSqlDatabase& database,
  const QString& tableName,
  qint64 sessionId,
  const GcNumericPage& page,
  qint64* rowsRemoved,
  QString* errorMessage);

[[nodiscard]] std::optional<QVector<MembershipGcKey>> selectSupersededSessionMembershipPage(
  QSqlDatabase& database,
  qint64 sessionId,
  qint64 afterPrefixId,
  const QByteArray& afterLeafHash,
  int maximumRows,
  QString* errorMessage);

[[nodiscard]] bool deleteSupersededSessionMembershipPage(
  QSqlDatabase& database,
  qint64 sessionId,
  const QVector<MembershipGcKey>& keys,
  qint64* rowsRemoved,
  QString* errorMessage);

[[nodiscard]] std::optional<QVector<qint64>> selectSupersededSessionMembershipPrefixPage(
  QSqlDatabase& database,
  qint64 sessionId,
  qint64 afterId,
  int maximumRows,
  QString* errorMessage);

[[nodiscard]] bool deleteSupersededSessionMembershipPrefixPage(
  QSqlDatabase& database,
  qint64 sessionId,
  const QVector<qint64>& ids,
  qint64* rowsRemoved,
  QString* errorMessage);

[[nodiscard]] std::optional<DirectoryCompletionDrainResult>
drainDirectoryCompletionQueueInTransaction(
  QSqlDatabase& database,
  qint64 sessionId,
  int maximumRows,
  QString* errorMessage);

[[nodiscard]] bool enqueueDirectoryCompletionCandidate(
  QSqlDatabase& database,
  qint64 sessionId,
  qint64 directoryId,
  QString* errorMessage);

[[nodiscard]] bool readUniqueCheckedReceipt(
  const QSqlDatabase& database,
  qint64 sessionId,
  int generation,
  CandidateMembershipCheckDelta* receipt,
  QString* errorMessage);

[[nodiscard]] bool markOwnedCandidateMembershipsCheckedInTransaction(
  QSqlDatabase& database,
  qint64 sessionId,
  const DiscoveryCandidatePlanIdentity& expectedIdentity,
  const QVector<MembershipGcKey>& sortedOwnedKeysToMark,
  qint64* newlyCheckedCount,
  QString* errorMessage);

[[nodiscard]] std::optional<QHash<QByteArray, CheckedGenerationLeaseHint>>
loadCheckedGenerationLeaseHints(
  QSqlDatabase& database,
  qint64 sessionId,
  std::optional<int> planGeneration,
  const QVector<QByteArray>& pathKeys,
  QString* errorMessage);

[[nodiscard]] bool upsertDiscoveryCandidateMembershipKeys(
  QSqlDatabase& database,
  qint64 sessionId,
  int planGeneration,
  const QVector<QByteArray>& orderedKeys,
  qint64* changedCount,
  QString* errorMessage,
  std::optional<int> checkedGeneration = std::nullopt);

[[nodiscard]] bool registerDiscoveryCandidatePathKeysInTransaction(
  QSqlDatabase& database,
  qint64 sessionId,
  const QVector<QByteArray>& pathKeys,
  qint64* insertedCount,
  QString* errorMessage);

[[nodiscard]] bool invalidateDiscoveryCandidatePlanInTransaction(
  QSqlDatabase& database, qint64 sessionId, QString* errorMessage);

[[nodiscard]] std::optional<QVector<qint64>> decodePreparedStageRunFileIds(
  const QByteArray& encoded, QString* errorMessage);

[[nodiscard]] bool validatePreparedStageRunOwner(
  const PreparedStageRunMarkerOwner& owner, qint64 sessionId, QString* errorMessage);

[[nodiscard]] bool markPreparedStageRunInTransaction(
  QSqlDatabase& database,
  const PreparedStageRunMarkerOwner& owner,
  const QVector<qint64>& leasedFileIds,
  qint64 expectedSessionId,
  QString* errorMessage);

[[nodiscard]] bool dropVanishedDirectoryStateInTransaction(
  QSqlDatabase& database,
  qint64 sessionId,
  int scopeOrdinal,
  const QString& relativePath,
  const QByteArray& relativePathKey,
  QString* errorMessage);

}  // namespace dedup::durable_scan_internal
