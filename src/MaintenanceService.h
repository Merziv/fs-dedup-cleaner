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
  // AutomaticSlice deliberately retains the existing small, low-priority
  // maintenance quantum. ManualFull is a resumable foreground coordinator;
  // it uses the same secure helper proof but is allowed to stream a larger
  // bounded slice before yielding back to the event loop.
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
    // The bounded verifier reached a safe boundary but could not admit the
    // next publication because an application-owned reader/WAL checkpoint is
    // still in the way.  The durable cursor is safe to retry.
    WaitingForResources = 4,
    // The database volume cannot retain the configured reserve (or the WAL
    // cannot be brought below its hard ceiling).  No uncommitted work is
    // discarded; the run remains resumable with partial coverage.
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

  // Retired discovery sessions retain a small provenance row, but their
  // frontier tables can be much larger.  The durable GC advances a cursor in
  // bounded, resumable pages and reports admission blockers instead of
  // pretending that the whole session was reclaimed.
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
    // Dedicated reclamation may finish its eligible sweep while retaining
    // held rows. This is not GC completion and never permits full compaction.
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
    // Optional application-wide reader registration.  When supplied, the
    // lease covers the read connection and is released before any WAL
    // checkpoint; a reader barrier can cancel this low-priority verifier.
    std::shared_ptr<DatabaseReadCoordinator> readCoordinator;
    // Rows under configured included scopes are removed only by a successful
    // scope-bound scan publication. Idle probing must not erase an index merely
    // because a removable or permission-limited root is temporarily offline.
    QStringList protectedScopes;
    // All configured included scopes, including scopes currently disabled for
    // foreground scanning.  Idle verification uses this list so disabling a
    // scope does not make its cached rows permanently unverifiable.  When it
    // is empty, protectedScopes is used instead.
    QStringList configuredScopes;
    // All enabled skipped folders. The verifier helper refuses a cached row
    // under one of them by path text before the file is opened and reports it
    // as missing, so the row leaves the cache.
    // shortcut: only the query-helper path reads this, wire the in-process verifier too if production ever runs with useQueryHelper off.
    QStringList lexicalExcludedScopes;
    QString resumeAfterPathKey;
    int maxCheckedPaths = 4096;
    qint64 maxElapsedMs = 1500;
    int invalidRowBatchSize = 32;
    int deleteChunkSize = 64;
    // Production cache verification runs each bounded scope page in the
    // disposable database-query helper so a non-cooperative filesystem open
    // cannot pin the UI worker or the database indefinitely.  Unit callers
    // may leave this disabled to exercise the in-process verifier directly.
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
    // Durable manual-run lane/cursor tuple.  The controller advances these
    // per-scope values in the order Untracked -> NeverSuccessfullyVerified
    // -> SuccessfullyVerified; automatic cleanup leaves the canonical lane.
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
    // A scan/checkpoint reader barrier temporarily closed admission. This is
    // a retryable wait, not a failed verification slice.
    bool readerAdmissionDeferred = false;
    // Storage/WAL admission is separate from the reader barrier.  Keeping it
    // typed prevents callers from presenting a full verification as complete
    // merely because a bounded publication had to stop at a safe boundary.
    bool resourceAdmissionDeferred = false;
    bool partialCoverageBlocked = false;
    QString resourceWaitReason;
    // Idle maintenance also retires cached rows below an intrinsically
    // protected Windows root.  Keep this separate from the
    // ordinary stale/missing counters so callers can explain the policy
    // cleanup without changing the cache-verification result semantics.
    int intrinsicProtectedRowsRemoved = 0;
    bool intrinsicProtectedRowsMoreRemaining = false;
    // Ordinary idle cleanup performs bounded superseded-session GC or an
    // incremental vacuum in separate slices after its existing row work
    // reaches a safe writer boundary. These fields are telemetry; storage maintenance
    // must not turn a successful cache-verification slice into a failure.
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
    // A manual slice is bounded by both rows and wall time.  The coordinator
    // persists its cursor after each call and invokes this again immediately
    // (through the caller's event loop) while moreRemaining is true.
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

  // Storage inspection is deliberately represented by DatabaseManager's
  // value type.  Keeping the service as the asynchronous boundary means the
  // controller never opens a cache connection on the GUI thread while the
  // DatabaseManager remains the owner of SQLite/schema details.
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
