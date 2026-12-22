#pragma once

#include "DatabaseManager.h"
#include "DatabaseReadCoordinator.h"
#include "DurableScanState.h"
#include "OperationContext.h"
#include "OperationError.h"

#include <QtCore/QStringList>
#include <QtCore/QVector>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

class DbWriteCoordinator;

namespace dedup {

class MaintenanceService final
{
public:
  // AutomaticSlice is the small low-priority maintenance step. ManualFull is a resumable foreground
  // run with the same secure helper check, but it may stream a larger slice before returning to the
  // event loop.
  enum class CacheVerificationMode : std::uint8_t
  {
    AutomaticSlice = 0,
    ManualFull = 1,
  };

  enum class CacheVerificationOrder : std::uint8_t
  {
    Canonical = 0,
    OldestFirst = 1,
  };

  enum class CacheVerificationTermination : std::uint8_t
  {
    Completed = 0,
    Paused = 1,
    Cancelled = 2,
    Failed = 3,
    // The verifier stopped cleanly but couldn't publish, because one of our own readers or a WAL
    // checkpoint is in the way. Safe to retry from the saved cursor.
    WaitingForResources = 4,
    // Publishing would eat into the configured free-space reserve, or the WAL can't be brought
    // below its hard limit. No uncommitted work is thrown away. The run can resume and has partial
    // coverage until then.
    PartialCoverageBlocked = 5,
  };

  enum class ProgressPhase : std::uint8_t
  {
    OpeningDatabase,
    AuthorizingScope,
    CheckingFiles,
    WaitingForFilesystem,
    SavingResults,
  };

  struct ProgressUpdate final
  {
    ProgressPhase phase = ProgressPhase::OpeningDatabase;
    QString scope;
    QString currentPath;
    QString waitReason;
    int checkedPaths = 0;
    int removedPaths = 0;
    QByteArray cursorPathKey;
    qint64 cursorRowId = 0;
  };

  using ProgressCallback = std::function<void(const ProgressUpdate& update)>;

  // A retired discovery session keeps a small provenance row, but its frontier tables can be much
  // larger. GC works through them in limited pages with a saved cursor and reports what blocked it,
  // so a half-collected session isn't shown as reclaimed.
  struct StorageSessionGcResult final
  {
    bool attempted = false;
    bool completed = false;
    bool moreRemaining = false;
    bool blockedByLease = false;
    bool blockedByUnresolvedIssues = false;
    bool blockedByWal = false;
    bool blockedByDependencies = false;
    qint64 rowsRemoved = 0;
    qint64 sessionsRetired = 0;
    qint64 sessionsCleared = 0;
    QString errorMessage;
  };

  struct StorageMaintenanceContinuation final
  {
    SupersededSessionGcContinuation gc;
    bool retiredComplete = false;
    bool gcComplete = false;
    // Dedicated reclamation can finish its sweep of eligible rows while held rows are still there.
    // That doesn't mean GC is complete, and it never allows full compaction.
    bool eligibleSweepExhausted = false;
    QString retainedBlocker;
    qint64 lastVacuumMs = 0;
    bool vacuumCheckpointPending = false;
    int lastGcBlockerFlags = 0;
  };

  struct CleanupRequest
  {
    QString databasePath;
    std::shared_ptr<DbWriteCoordinator> writeCoordinator;
    // Optional. Registers this reader application-wide. The lease covers the read connection and is
    // released before any WAL checkpoint. A reader barrier can cancel this low-priority verifier.
    std::shared_ptr<DatabaseReadCoordinator> readCoordinator;
    // Rows under configured included scopes are removed only when a scan of that scope publishes
    // successfully. Idle probing must not drop them just because a removable or restricted root is
    // offline for a while.
    QStringList protectedScopes;
    // All configured included scopes, also the ones turned off for scanning. Idle verification uses
    // this list so that rows of a disabled scope can still be verified. If it is empty,
    // protectedScopes is used.
    QStringList configuredScopes;
    // All enabled skipped folders. The helper verifier and the in-process verifier both check
    // cached rows against them by normalized path before opening the file. A match is reported as
    // FindingReason::Excluded so the row leaves the cache.
    QStringList lexicalExcludedScopes;
    QString resumeAfterPathKey;
    int maxCheckedPaths = 4096;
    qint64 maxElapsedMs = 1500;
    int invalidRowBatchSize = 32;
    int deleteChunkSize = 64;
    // In production each scope page is verified in the disposable database-query helper, so a
    // filesystem open that hangs can't block the UI worker or the database forever. Unit tests can
    // leave this off to run the in-process verifier.
    bool useQueryHelper = false;
    bool storageMaintenanceOnly = false;
    bool attachedStorageMaintenanceAllowed = true;
    StorageMaintenanceContinuation storageContinuation;
    qint64 queryHelperWallTimeoutMs = 2500;
    CacheVerificationMode verificationMode = CacheVerificationMode::AutomaticSlice;
    CacheVerificationOrder verificationOrder = CacheVerificationOrder::Canonical;
    qint64 verificationRunId = 0;
    quint64 targetScanGeneration = 0;
    bool prioritizeOldest = false;
    // Saved lane and cursor of a manual run. The controller moves each scope through Untracked ->
    // NeverSuccessfullyVerified -> SuccessfullyVerified. Automatic cleanup leaves this at the
    // canonical lane.
    DatabaseManager::CacheValidationOrderingLane orderingLane{
      DatabaseManager::CacheValidationOrderingLane::Untracked};
    DatabaseManager::CacheValidationTimestampLane timestampLane{
      DatabaseManager::CacheValidationTimestampLane::NeverSuccessfullyVerified};
    qint64 resumeAfterLastAttemptMs = 0;
    qint64 resumeAfterLastSuccessfulMs = 0;
    qint64 resumeAfterFirstIndexedMs = 0;
    OperationContext context;
    ProgressCallback progressCallback;
  };

  struct CleanupResult : DatabaseManager::CacheCleanupResult
  {
    QString operationId;
    quint64 dataEpoch = 0;
    DatabaseManager::WalCheckpointResult walCheckpoint;
    std::optional<OperationError> error;
    CacheVerificationMode verificationMode = CacheVerificationMode::AutomaticSlice;
    CacheVerificationOrder verificationOrder = CacheVerificationOrder::Canonical;
    qint64 verificationRunId = 0;
    quint64 targetScanGeneration = 0;
    CacheVerificationTermination termination = CacheVerificationTermination::Completed;
    bool streamedRowsCommitted = false;
    // A scan or checkpoint has closed reader admission for now. Wait and retry. The slice didn't
    // fail.
    bool readerAdmissionDeferred = false;
    // Storage or the WAL stopped a publication. Separate from the reader barrier above, so callers
    // don't show a full verification as complete when it only stopped at a safe point.
    bool resourceAdmissionDeferred = false;
    bool partialCoverageBlocked = false;
    QString resourceWaitReason;
    // Cached rows below a protected Windows root that idle maintenance removed. Counted apart from
    // stale and missing rows so callers can explain them without changing the verification result.
    int intrinsicProtectedRowsRemoved = 0;
    bool intrinsicProtectedRowsMoreRemaining = false;
    // After its row work, ordinary idle cleanup may also run GC of superseded sessions or an
    // incremental vacuum, in separate slices. These fields are telemetry. A storage maintenance
    // error must not turn a successful verification slice into a failure.
    StorageSessionGcResult sessionGc;
    DatabaseManager::IncrementalVacuumResult incrementalVacuum;
    QString storageMaintenanceError;
    bool storageMaintenanceOnly = false;
    bool storageMaintenanceAttempted = false;
    bool storageMaintenancePending = false;
    bool storageMaintenanceDeferred = false;
    qint64 storageNextDelayMs = 0;
    StorageMaintenanceContinuation storageContinuation;
  };

  struct ManualVerificationRequest final
  {
    CleanupRequest cleanup;
    CacheVerificationOrder order = CacheVerificationOrder::OldestFirst;
    qint64 runId = 0;
    quint64 targetScanGeneration = 0;
    // Limits for one manual slice, in rows and wall time. While moreRemaining is true the
    // coordinator saves its cursor after each call and calls again right away through the caller's
    // event loop.
    int sliceRows = 4096;
    qint64 sliceElapsedMs = 2000;
    bool prioritizeOldest = true;
  };

  struct ManualVerificationResult final
  {
    CleanupResult slice;
    CacheVerificationTermination termination = CacheVerificationTermination::Completed;
    bool resumable = false;
    bool moreRemaining = false;
  };

  struct ScopePruneRequest
  {
    std::shared_ptr<DbWriteCoordinator> writeCoordinator;
    QStringList scopes;
    int maxRows = 256;
    OperationContext context;
  };

  struct ScopePruneResult
  {
    QStringList scopes;
    int deletedRows = 0;
    QString errorMessage;
    bool cancelled = false;
    bool moreRemaining = false;
    QString operationId;
    quint64 dataEpoch = 0;
    std::optional<OperationError> error;
  };

  // Storage inspection returns DatabaseManager's own value type. The controller goes through this
  // asynchronous service and never opens a cache connection on the GUI thread. DatabaseManager
  // still owns the SQLite and schema details.
  using StorageDiagnostics = DatabaseManager::StorageDiagnostics;

  struct StorageDiagnosticsRequest final
  {
    QString databasePath;
    int largestObjectLimit = 12;
    bool includeDetails = true;
    qint64 retentionBeforeSessionId = -1;
    OperationContext context;
  };

  struct StorageOptimizationRequest final
  {
    QString databasePath;
    std::shared_ptr<DbWriteCoordinator> writeCoordinator;
    int incrementalVacuumPages = 16384;
    int sessionGcRows = dedup::kMaximumSupersededSessionGcRows;
    int maximumElapsedMs = 500;
    bool dedicated = true;
    bool allowCompaction = true;
    StorageMaintenanceContinuation continuation;
    OperationContext context;
  };

  struct StorageOptimizationResult final
  {
    QString operationId;
    QString databasePath;
    quint64 dataEpoch = 0;
    bool success = false;
    bool cancelled = false;
    QString errorMessage;
    StorageDiagnostics before;
    StorageDiagnostics after;
    StorageSessionGcResult sessionGc;
    DatabaseManager::IncrementalVacuumResult vacuum;
    bool compactionRecommended = false;
    QString compactionRecommendation;
    StorageMaintenanceContinuation continuation;
    bool moreRemaining = false;
    bool deferred = false;
    bool reclamationPending = false;
    qint64 nextDelayMs = 0;
  };

  [[nodiscard]] static CleanupResult cleanupStaleCache(CleanupRequest request);
  [[nodiscard]] static ManualVerificationResult runManualVerificationSlice(
    ManualVerificationRequest request);
  [[nodiscard]] static ScopePruneResult pruneScopes(ScopePruneRequest request);
  [[nodiscard]] static StorageDiagnostics inspectStorage(StorageDiagnosticsRequest request);
  [[nodiscard]] static StorageOptimizationResult optimizeStorage(
    StorageOptimizationRequest request);
};

}  // namespace dedup
