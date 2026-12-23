#pragma once

// Staged file persistence, atomic partial-run merging, journal-page commit,
// deferred staged-run cleanup, successful-file pruning, and Prepared lease
// retirement helpers for ScanWorker.

#include "DbWriteCoordinator.h"
#include "DurableScanState.h"
#include "ResourceGovernor.h"
#include "ScanWorker.h"

#include <QtCore/QByteArray>
#include <QtCore/QSet>
#include <QtCore/QString>
#include <QtCore/QStringView>
#include <QtCore/QVector>
#include <QtSql/QSqlDatabase>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>

namespace scan_internal {

void logDatabaseWarningNoexcept(const char* message) noexcept;
void logDatabaseWarningNoexcept(const QString& message) noexcept;

[[nodiscard]] dedup::RollingSlotState rollingSlotStateCode(QStringView state) noexcept;

struct StagedFileRecord final
{
  QString path;
  QByteArray pathKey;
  QByteArray hash;
  qint64 sizeBytes = 0;
  int mediaType = 0;
  int width = -1;
  int height = -1;
  qint64 createdMs = 0;
  qint64 modifiedMs = 0;
  qint64 accessedMs = 0;
  qint64 oldestMs = 0;
  qint64 newestMs = 0;
  dedup::PhysicalFileIdentity identity;
  bool identityValid = false;
  int skipReason = 0;
  qint64 discoverySessionId = 0;
  bool cloudVerified = false;
};

// A Prepared successor may keep validating while Head owns the SQLite writer. Its extra in-memory
// stage capacity stays accounted for until every writer callable that can hold it has returned.
// This covers only the optional Prepared backlog. The regular 256-row pending/in-flight buffers
// have their own limit.
struct PreparedStageBufferBudget final
{
  dedup::ResourceGovernor::Permit permit;
  std::uint64_t reservedBytes = 0;
  qint64 maximumExtraRows = 0;
};

[[nodiscard]] QString writeStagedFileRecords(
  QSqlDatabase& database,
  const QVector<StagedFileRecord>& records,
  qint64 runId,
  bool manageTransaction = true);

[[nodiscard]] QString markStagedRunPartial(
  QSqlDatabase& database, qint64 runId, bool manageTransaction = true);

enum class StagedRunCleanupBatchState : std::uint8_t
{
  Error,
  More,
  Done,
};

[[nodiscard]] StagedRunCleanupBatchState deleteStagedRunBatch(
  QSqlDatabase& database,
  qint64 runId,
  int batchSize,
  bool deleteEmptyRun = true);

struct PartialMergeBatchResult final
{
  StagedRunCleanupBatchState state = StagedRunCleanupBatchState::Error;
  qint64 persistedRows = 0;
  QString errorMessage;
};

[[nodiscard]] QString partialSqlPlaceholders(qsizetype count);

// `firstRunIdInOperation` is the first run of the scan operation that staged these rows. A row of
// the same session from an older run may be the old name of a renamed file, so it does not block
// the new one. With 0 every row of the session blocks.
[[nodiscard]] PartialMergeBatchResult mergePartialStagedRunAtomically(
  QSqlDatabase& database,
  qint64 runId,
  int batchSize,
  const std::stop_token& stopToken = {},
  bool manageTransaction = true,
  bool journalPageTransaction = false,
  qint64 firstRunIdInOperation = 0);

struct JournalPageValidationPayload final
{
  qint64 runId = 0;
  QVector<qint64> acceptedIds;
  QVector<qint64> rejectedIds;
  dedup::DiscoveryCandidatePlanIdentity journalIdentity;
  QByteArray journalLeaseToken;
  QVector<qint64> acceptedJournalIds;
  QVector<qint64> rejectedJournalIds;
  QVector<QByteArray> acceptedCacheRequeueKeys;
  QVector<QByteArray> rejectedCacheRequeueKeys;
  QStringList deletePaths;
};

struct JournalPageCommitEnvelope final
{
  qint64 sessionId = 0;
  dedup::DiscoveryCandidatePlanIdentity candidatePlanIdentity;
  QString databasePath;
  QString checkpointScopeSetKey;
  QSet<QByteArray> fallbackVolumeKeys;
  QHash<QByteArray, QVector<qint64>> queueIdsByVolume;
  QHash<QByteArray, qint64> cursorByVolume;
  QHash<QByteArray, qint64> fenceByVolume;
  QVector<QByteArray> deletePathKeys;
  QVector<QByteArray> upsertPathKeys;
  bool ledgerIdentityComplete = true;
  bool reconciliationMorePending = false;
  JournalPageValidationPayload validation;
  std::stop_token stopToken;
  std::function<void(bool, qint64)> observeWalBoundary;
  std::function<void()> beforeCommit;
  std::function<void()> afterAppliedBeforeCommit;
  std::function<void(const dedup::DirectoryCompletionDrainResult&,
                     const dedup::CandidateMembershipCheckDelta*)> afterCommitted;
};

struct JournalPageCommitResult final
{
  qint64 mergedRows = 0;
  qint64 walBytesBefore = 0;
  qint64 walBytesAfter = 0;
  bool candidatePlanInvalidated = false;
  dedup::DirectoryCompletionDrainResult directoryCompletions;
  dedup::CandidateMembershipCheckDelta membershipCheck;
  bool membershipCheckAvailable = false;
  // Nothing was applied: a pinned external reader blocked the pre-commit WAL
  // preparation. Resumable, so errorMessage stays empty.
  bool pinnedReader = false;
  QString errorMessage;
};

[[nodiscard]] JournalPageCommitResult applyJournalPageCommit(
  QSqlDatabase& writeDatabase, const JournalPageCommitEnvelope& envelope);

class StagedRunCleanupPump final : public std::enable_shared_from_this<StagedRunCleanupPump>
{
public:
  enum class Mode : std::uint8_t
  {
    Cleanup,
    PersistPartial,
    Discover,
  };

  static void start(
    const std::shared_ptr<DbWriteCoordinator>& coordinator,
    const qint64 runId,
    const int batchSize,
    std::function<void()> beforeBatchForTesting = {});

  [[nodiscard]] static bool startPartial(
    const std::shared_ptr<DbWriteCoordinator>& coordinator,
    const qint64 runId,
    const qint64 discoverySessionId,
    const int batchSize,
    QVector<StagedFileRecord> pendingRecords,
    QVector<qint64> acceptedIds,
    QVector<qint64> rejectedIds,
    std::function<void(const PartialScanPersistenceResult&)> completion,
    std::function<void()> beforeBatchForTesting = {},
    std::function<ScanUniqueCheckedSnapshot(
      const dedup::CandidateMembershipCheckDelta&)> afterMembershipCommitted = {},
    const bool deferSessionLeaseReturn = false);

  static void resumeExistingStagedRuns(
    const std::shared_ptr<DbWriteCoordinator>& coordinator,
    const qint64 maximumRunId,
    const int batchSize,
    std::function<void()> beforeBatchForTesting = {},
    std::function<void(std::function<void()>)> scheduleGateForTesting = {});

private:
  StagedRunCleanupPump(
    DbWriteCoordinator::ContinuationPort continuationPort,
    const qint64 runId,
    const qint64 maximumRunId,
    const int batchSize,
    std::stop_token stopToken,
    const Mode mode,
    QVector<StagedFileRecord> bootstrapRecords,
    std::function<void(const PartialScanPersistenceResult&)> completion,
    const qint64 discoverySessionId,
    QVector<qint64> acceptedIds,
    QVector<qint64> rejectedIds,
    std::function<void()> beforeBatchForTesting,
    std::function<ScanUniqueCheckedSnapshot(
      const dedup::CandidateMembershipCheckDelta&)> afterMembershipCommitted = {},
    const bool deferSessionLeaseReturn = false,
    std::function<void(std::function<void()>)> scheduleGateForTesting = {});

  [[nodiscard]] bool scheduleBootstrap();

  [[nodiscard]] bool schedule();

  void runBootstrap(QSqlDatabase& database);

  void runBatch(QSqlDatabase& database);

  void completePartial(const PartialScanPersistenceResult& result) noexcept;

  DbWriteCoordinator::ContinuationPort m_continuationPort;
  qint64 m_runId = 0;
  qint64 m_maximumRunId = 0;
  int m_batchSize = 512;
  std::stop_token m_stopToken;
  Mode m_mode = Mode::Cleanup;
  QVector<StagedFileRecord> m_bootstrapRecords;
  std::function<void(const PartialScanPersistenceResult&)> m_completion;
  qint64 m_discoverySessionId = 0;
  QVector<qint64> m_acceptedIds;
  QVector<qint64> m_rejectedIds;
  std::function<void()> m_beforeBatchForTesting;
  std::function<void(std::function<void()>)> m_scheduleGateForTesting;
  std::function<ScanUniqueCheckedSnapshot(
    const dedup::CandidateMembershipCheckDelta&)> m_afterMembershipCommitted;
  bool m_deferSessionLeaseReturn = false;
  ScanUniqueCheckedSnapshot m_uniqueChecked;
  qint64 m_persistedRows = 0;
  bool m_completionPublished = false;
};

class SuccessfulFilePrunePump final : public std::enable_shared_from_this<SuccessfulFilePrunePump>
{
public:
  SuccessfulFilePrunePump(
    const std::shared_ptr<DbWriteCoordinator>& writer, const std::stop_token scanStop,
    const ScanRequest& request);

  void bind(const qint64 sessionId, const int generation) noexcept;

  // Pass receipts only after the publication that owns them has committed. Pruning is a separate
  // FIFO write, so its failure doesn't affect the published scan batch.
  void completed(const qint64 sessionId, const QVector<qint64>& directoryIds) noexcept;

  void nudge() noexcept;

private:
  bool stopped() const noexcept;

  void scheduleLocked();

  void runPage(QSqlDatabase& database);

  const DbWriteCoordinator::ContinuationPort m_port;
  const std::stop_token m_writerStop;
  const std::stop_token m_scanStop;
  const std::shared_ptr<std::atomic_bool> m_cancellation;
  const qsizetype m_queueLimit;
  const std::function<void()> m_beforePage;
  const std::function<void(qint64, qint64, qsizetype, bool)> m_observer;
  std::mutex m_mutex;
  qint64 m_sessionId = 0;
  int m_generation = 0;
  quint64 m_revision = 0;
  bool m_scheduled = false;
  bool m_sweepPending = false;
  bool m_resweepNeeded = false;
  bool m_sawOverflow = false;
  bool m_preferSweep = true;
  std::deque<qint64> m_pending;
  QSet<qint64> m_pendingSet;
  qint64 m_target = 0;
  dedup::SuccessfulFilePruneCursor m_targetCursor;
  dedup::SuccessfulFilePruneCursor m_sweepCursor;
};

struct PreparedLeaseRecoverySnapshot final
{
  qint64 sessionId = 0;
  // Retain the immutable reserved run, not a later successor's identity.
  qint64 runId = 0;
  QVector<qint64> fileIds;
};

void invokeBeforePreparedLeaseCleanupForTesting(const ScanRequest& request, qint64 runId);

[[nodiscard]] bool endOperationForPreparedSlowVolumeDeferral(ScanResult& prepared);

[[nodiscard]] QString cleanupPreparedLeaseAndRun(
  QSqlDatabase& writeDatabase,
  qint64 abandonedRunId,
  const std::optional<PreparedLeaseRecoverySnapshot>& pendingLeaseReturn,
  bool manageTransaction = true);

}  // namespace scan_internal
