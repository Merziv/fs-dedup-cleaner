#pragma once

#include "OperationContext.h"
#include "CloudFileWorkerClient.h"
#include "PathUtils.h"
#include "ScanTypes.h"
#include "ScanUniqueCheckedSnapshot.h"
#include "ScopeAuthorization.h"
#include "UsnJournal.h"

#include <QtCore/QHash>
#include <QtCore/QMutex>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QVector>
#include <QtCore/QWaitCondition>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>

class DbWriteCoordinator;

namespace scan_internal {
class PipelineSlotRunner;
}  // namespace scan_internal

namespace dedup {
struct DiscoveryProgress;
class ResourceGovernor;
class ScanVolumePlan;
class WorkScheduler;

enum class ScanCancellationOrigin : std::uint8_t
{
  None = 0,
  User = 1,
  ControlledShutdown = 2,
  ConfigurationMutation = 3,
  AuthorizationInvalidation = 4,
  InternalSafetyAbort = 5,
};

// Final outcome shared by the scan controls and the worker result. A Prepared slot can be returned
// locally without the whole operation counting as cancelled.
enum class ScanTerminationReason : std::uint8_t
{
  None = 0,
  Completed = 1,
  PartialCoverage = 2,
  UserCancellation = 3,
  InternalAbort = 4,
  Shutdown = 5,
  AuthorizationInvalidation = 6,
  PreparedSlotTimeout = 7,
  AutomaticConsistencyContinuation = 8,
  Error = 9,
  // The scan stopped safely with partial results because a database reader outside the worker kept
  // the WAL checkpoint from completing. This is neither a failed scan nor a user cancellation, and
  // the user can act on it.
  PartialCoverageBlocked = 10,
};
}  // namespace dedup

struct PartialScanPersistenceResult
{
  qint64 persistedRows = 0;
  QString errorMessage;
  bool cancelled = false;
  ScanUniqueCheckedSnapshot uniqueChecked;
};

struct ScanResult;
struct ScanProgress;

enum class RollingAdaptiveDecisionReason : std::uint8_t
{
  Unchanged,
  HealthyCommit,
  GrewToNormal,
  GrewToMaximum,
  EmergencyPressure,
  Cooldown,
  UnhealthyCommit,
  TrialAccepted,
  TrialRejected,
  // A slot reserved at 4,096 finished while an 8,192 trial was armed. The trial stays open for the
  // next slot reserved at 8,192.
  TrialAwaitingActualSlot,
  // The 8,192 slot did not fill its reservation, so the sample is inconclusive and must not start
  // the six-commit rejection cooldown.
  TrialInconclusive,
  WaitingForQueueReady,
  WaitingForWalSamples,
  RecoveredFromHardPressure,
};

// Governs only the next reservation. A slot keeps the size it was admitted with.
enum class RollingAdaptiveState : std::uint8_t
{
  Normal4096,
  Trial8192,
  Preferred8192,
  HardPressure2048,
};

struct RollingAdaptivePolicyState
{
  qint64 nextSlotCandidates = 4'096;
  RollingAdaptiveState adaptiveState = RollingAdaptiveState::Normal4096;
  int consecutiveHealthy2048Commits = 0;
  int consecutiveHealthy4096Commits = 0;
  int consecutiveUnhealthyCommits = 0;
  int walMeasurementCommits = 0;
  int emergencyCooldownCommitsRemaining = 0;
  qint64 metadataP95ReferenceMs = 0;
  // Rates of the last three stable 4,096 slots, the baseline for the 8,192 trial. A fixed array
  // because the policy evaluator is noexcept and must not allocate.
  std::array<double, 3> stable4096ThroughputSamples{};
  int stable4096ThroughputSampleCount = 0;
  // Partial 4,096 reservations add up to one equivalent sample, so a directory or scope that
  // briefly yields too few candidates doesn't prevent a trial.
  qint64 stable4096AccumulatedCandidates = 0;
  qint64 stable4096AccumulatedDurationMs = 0;
  qint64 stable4096AccumulatedValidatedCandidates = 0;
  qint64 stable4096AccumulatedReusedHashes = 0;
  double trialBaselineRowsPerSecond = 0.0;
};

struct RollingAdaptiveCommitTelemetry
{
  qint64 committedSlotCandidates = 0;
  // Size the evaluated slot was admitted with. Can differ from the next-slot target, because Head
  // may reserve a successor before its own commit is evaluated.
  qint64 reservedSlotCandidates = 0;
  // Approximate work ready at the boundary. Zero means the caller has no queue estimate.
  qint64 queueReadyCandidates = 0;
  bool queueReadyEstimateKnown = false;
  qint64 commitDurationMs = 0;
  qint64 slotDurationMs = 0;
  qint64 writerQueueDelayMs = 0;
  bool writerBacklog = false;
  qint64 metadataP95Ms = 0;
  qint64 validatedCandidates = 0;
  qint64 reusedHashes = 0;
  double committedRowsPerSecond = 0.0;
  bool validationThroughputRegressed = false;
  bool walSampleSufficient = false;
  bool resourceAdmissionAllowed = true;
  // Refers to the slot being evaluated. A rejected Prepared successor must not affect the current
  // Head's adaptive state.
  bool slotAdmissionAllowed = true;
  bool memoryPressure = false;
  bool walPressure = false;
  bool diskPressure = false;
  bool pinnedReaderPressure = false;
  // Set only when the memory/WAL/disk/pinned-reader gate refused admission. Slow volumes are
  // reported separately because they must not affect healthy slots.
  bool hardResourcePressure = false;
  bool slowVolumePressure = false;
};

// What the Prepared replay feeder was doing while a Head commit was measured. For diagnostics only:
// it doesn't affect replay admission, scheduler limits or cancellation.
// RollingCommitTimingTelemetry::preparedFeederPhaseIdleNs and the matching JSON fields use the same
// order.
enum class RollingPreparedFeederPhase : std::uint8_t
{
  HydrateScheduleRead = 0,
  Admit = 1,
  RetireResult = 2,
  StageWriterWait = 3,
  DiscoveryControl = 4,
  Other = 5,
  Count = 6,
};

inline constexpr std::size_t kRollingPreparedFeederPhaseCount =
  static_cast<std::size_t>(RollingPreparedFeederPhase::Count);

// Timing of one rolling Head publication. Unlike the millisecond progress fields, the nanosecond
// fields cover only the time from a successful SQLite transaction() until commit/rollback returned.
// Prepared fields count toward overlap only if validation was already admitted when the transaction
// started. A reserved or pending slot is no evidence of work.
struct RollingCommitTimingTelemetry
{
  QString operationId;
  qint64 runId = 0;
  qint64 headSlot = 0;
  // Number of this submitProgressiveCommit call for the Head boundary. A retry after a failed
  // transaction gets its own number even when the run and head slot are the same.
  qint64 transactionAttempt = 0;
  qint64 preparedSlot = 0;
  qint64 transactionStartUtcMs = 0;
  qint64 transactionEndUtcMs = 0;
  qint64 transactionNs = 0;
  qint64 preparedOverlapNs = 0;
  // Time inside the Head transaction with no Prepared native worker running. Scheduler fields are
  // the last O(1) view of the Prepared task's device queue. Queued work there may belong to another
  // slot, so they only tell an empty feeder from a queued device. None of this affects overlap or
  // policy.
  qint64 preparedIdleNs = 0;
  qint64 preparedFeederEmptyIdleNs = 0;
  qint64 preparedSchedulerQueuedIdleNs = 0;
  qint64 preparedSchedulerBlockedIdleNs = 0;
  qint64 preparedUnknownIdleNs = 0;
  qint64 preparedIdleTransitions = 0;
  // Feeder-empty idle time split by the feeder's current phase. In a valid record the entries add
  // up to preparedFeederEmptyIdleNs. Queued or unknown idle time isn't assigned to a phase.
  std::array<qint64, kRollingPreparedFeederPhaseCount> preparedFeederPhaseIdleNs{};
  bool preparedReadyAtStart = false;
  bool preparedActiveAtStart = false;
  bool preparedFinishedBeforeCommitEnd = false;
  // Shows whether the Prepared cohort qualifies. The fields belong to `preparedSlot` above, so
  // don't derive them from the reserved target or a pending slot future.
  // Work counters include metadata validation and content hashing, since both count toward the
  // overlap gate. Native counters cover only metadata candidates that crossed the native validation
  // boundary and whose results were retired.
  qint64 preparedLeaseCount = 0;
  bool preparedLeaseCountKnown = false;
  qint64 preparedWorkStartedBegin = 0;
  qint64 preparedWorkStartedEnd = 0;
  qint64 preparedWorkFinishedBegin = 0;
  qint64 preparedWorkFinishedEnd = 0;
  qint64 preparedActiveWorkersBegin = 0;
  qint64 preparedActiveWorkersEnd = 0;
  qint64 preparedNativeStartedBegin = 0;
  qint64 preparedNativeStartedEnd = 0;
  qint64 preparedNativeRetiredBegin = 0;
  qint64 preparedNativeRetiredEnd = 0;
  qint64 preparedNativeStartFirstElapsedNs = 0;
  qint64 preparedNativeStartLastElapsedNs = 0;
  qint64 preparedNativeRetireFirstElapsedNs = 0;
  qint64 preparedNativeRetireLastElapsedNs = 0;
  bool preparedNativeCohortKnown = false;
  QString preparedCohortExhaustionWitness;
  bool success = false;
};

struct RollingAdaptiveDecision
{
  RollingAdaptivePolicyState state;
  RollingAdaptiveDecisionReason reason = RollingAdaptiveDecisionReason::Unchanged;
  bool healthy = false;
  bool targetChanged = false;
};

// Callbacks through which the worker asks the controller/database layer to cancel an app-owned
// result reader and wait for its connection to close. The worker then retries WAL admission, and
// reports a lasting external pin as Partial coverage the user can act on.
enum class RollingReaderBarrierOutcome : std::uint8_t
{
  NotNeeded = 0,
  Drained = 1,
  ExternalPinned = 2,
  Failed = 3,
};

struct RollingReaderBarrierRequest
{
  QString databasePath;
  qint64 targetCandidates = 0;
  int attempt = 0;
  qint64 elapsedMs = 0;
};

struct RollingReaderBarrierResult
{
  RollingReaderBarrierOutcome outcome = RollingReaderBarrierOutcome::NotNeeded;
  QString detail;
  qint64 waitedMs = 0;
  // Optional SQLite checkpoint numbers from the controller/helper, for diagnostics. Zero means the
  // probe reported no frame counts.
  qint64 walFrames = 0;
  qint64 walCheckpointedFrames = 0;
  qint64 walBusyFrames = 0;
};

struct RollingRateWindowPoint
{
  qint64 elapsedMs = 0;
  qint64 validatedCandidates = 0;
  qint64 reusedHashes = 0;
  qint64 contentHashedFiles = 0;
  qint64 contentHashedBytes = 0;
};

struct RollingRateWindowSnapshot
{
  double validationFilesPerSecond = 0.0;
  double hashMiBPerSecond = 0.0;
};

struct ScanScopeProgress
{
  int ordinal = 0;
  QString locator;
  bool enabled = false;
  bool journalSupported = false;
  int volumeState = 0;
  qint64 directoriesCompleted = 0;
  qint64 directoriesPending = 0;
  qint64 directoriesRejected = 0;
  qint64 activeIssues = 0;
  bool volumeDeferred = false;
  QString deferralReason;
  qint64 filesProcessed = 0;
  qint64 filesPending = 0;
  qint64 filesDeferred = 0;
};

struct ScanVolumeProgress
{
  QByteArray volumeKey;
  QString sampleLocator;
  int includedScopeCount = 0;
  bool journalSupported = false;
  int state = 0;
  qint64 cursorUsn = 0;
  qint64 fenceUsn = 0;
  qint64 directoriesCompleted = 0;
  qint64 directoriesPending = 0;
  qint64 directoriesRejected = 0;
  qint64 activeIssues = 0;
  qint64 changesProcessed = 0;
  qint64 changesPending = 0;
  qint64 filesProcessed = 0;
  qint64 filesPending = 0;
  qint64 filesDeferred = 0;
  bool deferred = false;
  QString deferralReason;
  qint64 deferredMs = 0;
  qint64 metadataP95Ms = 0;
  double metadataThroughputPerSecond = 0.0;
  int deferralRetryCount = 0;
  // Metadata-validator admission for this volume, copied from WorkScheduler's device snapshot. Lets
  // the details view explain a slow or trial-limited volume.
  bool metadataValidationTelemetryAvailable = false;
  int metadataValidationLimit = 0;
  int metadataValidationBestLimit = 0;
  int activeMetadataValidations = 0;
  int queuedValidations = 0;
  bool metadataValidationTrialActive = false;
  bool metadataPathological = false;
  QString metadataValidationDecisionReason;
  QString journalFallbackReason;
  // Scheduler lane, without any path, used to match per-volume progress with physical-device
  // admission. -1 when there is no live scheduler snapshot.
  qsizetype schedulerDeviceSlot = -1;
};

struct ScanRequest
{
  dedup::OperationContext context;
  QString databasePath;
  QStringList scopes;
  // Configured roots retain cached results even while their scan switch is off.
  QStringList retainedCacheScopes;
  // Each exclusion is a configured path boundary. Discovery, journal replay and cache filtering
  // apply it without opening the directory.
  QStringList excludedScopes;
  // Kept for compatibility. If set, it must be a valid subset of excludedScopes. All scan
  // exclusions use the same lexical rule.
  QStringList locatorOnlyExcludedScopes;
  dedup::MediaMode mediaMode = dedup::MediaMode::Both;
  dedup::ScanSchedulingMode schedulingMode = dedup::ScanSchedulingMode::Deduplicate;
  // Opt-in: each take validates and hashes a batch before the whole frontier drains, so duplicates
  // appear sooner on very large trees. Ignored in Cleanup mode, whose order needs the complete
  // cohort. By default all discovery finishes before hashing.
  bool hashDuringDiscovery = false;
  // Drop the saved traversal frontier once at the start. Cached signatures can still be reused
  // after the normal identity check.
  bool restartFromBeginning = false;
  std::shared_ptr<DbWriteCoordinator> writeCoordinator;
  std::shared_ptr<dedup::ResourceGovernor> resourceGovernor;
  std::shared_ptr<dedup::WorkScheduler> workScheduler;
  // Slow volumes the user asked to retry, as the canonical volume keys from ScanVolumeProgress. A
  // retry never discards or rewinds pending work.
  QVector<QByteArray> retryDeferredVolumeKeys;
  // Called after an accepted cancellation has merged and saved its validated rows. Runs on the
  // database-writer thread, so UI work must be marshalled back to the owning thread.
  std::function<void(const PartialScanPersistenceResult&)> partialPersistenceFinished;
  // Runs on the database-writer thread once a staged batch is executing, right before its SQLite
  // upsert. Tests cancel here at the ReleaseCallerWhenRunning boundary.
  std::function<void()> beforeStageWriteForTesting;
  // Runs on the producer right before it hands a newer full batch to the active stage writer.
  std::function<void()> beforeStageWriteReapForTesting;
  // Runs right before each canonical-key cache lookup.
  std::function<void(qsizetype)> observeCacheLookupPageForTesting;
  // Same lookup with the slot identity. `slotSequence` is zero outside rolling passes and
  // `prepared` is true only for the Prepared successor. Lets tests check cache-preload order
  // without guessing the worker from thread ids.
  std::function<void(qint64, bool, bool, qsizetype)> observeRollingSlotCacheLookupPageForTesting;
  std::shared_ptr<const dedup::ScanVolumePlan> scanVolumePlanOverrideForTesting;
  // Optional snapshot of the authorized included roots. Snapshots that mix includes and excludes
  // are rejected, because physical exclusions belong only to destructive operations.
  std::shared_ptr<const dedup::ScopeAuthorizationSnapshot> authorizationSnapshot;
  std::function<dedup::LocalFileState(const QString&)> pathStateOverride;
  // Cloud provider stand-in for isolated regression tests.
  std::function<dedup::CloudFileWorkerResult(
    const dedup::InspectedFile&, const dedup::CloudFileWorkerRequest&, const std::atomic_bool*)>
    cloudWorkerOverrideForTesting;
  // For tests: runs in the real handle-based hash after the first non-empty chunk is read and
  // before the final identity snapshot.
  std::function<void(const QString&)> afterFirstHashChunk;
  // Test hooks around queueing without a handle and native-handle admission.
  std::function<void(const QString&)> beforeHashHandleAdmission;
  std::function<void(const QString&)> beforeEnumeratedCandidateOpen;
  std::function<void()> afterTraversalCompleteForTesting;
  // Runs only in the asynchronous candidate-plan fence, after it has captured its identity and
  // before it revalidates roots or writes anything. Return false to simulate a proof deferral that
  // can be retried.
  std::function<bool()> beforeAsyncCandidatePlanFenceForTesting;
  std::function<void()> observeAsyncCandidatePlanIdentityStaleForTesting;
  // Runs right before the candidate-plan closure query. Lets tests simulate a journal
  // reconciliation that shrinks the exact membership count after a larger discovery lower bound was
  // published.
  std::function<void()> beforeCandidatePlanClosureForTesting;
  // Receives the SQL of the journal identity lookup for EXPLAIN tests.
  std::function<void(const QString&)> observeJournalIdentityLookupSqlForTesting;
  // Runs on the foreground operation thread after the materialized-journal replay descriptor is
  // loaded and before the cancellation check. Arguments are `(hasReplay, deferred)`. Doesn't change
  // replay state.
  std::function<void(bool, bool)> afterMaterializedJournalReplayForTesting;
  // Reports each candidate-plan closure decision before its guard returns. First argument: rolling
  // Prepared replay. Second: closure was skipped, which includes the Prepared-only guard. Lets
  // tests check the single-writer rule without a writer transaction for a skipped decision.
  std::function<void(bool, bool)> observeCandidatePlanClosureDecisionForTesting;
  // Runs after the stale-spool iterator yields an entry and before the entry is inspected. Tests
  // cancel here during startup scavenging.
  std::function<void()> beforeStaleSpoolScavengeEntryForTesting;
  // For tests: runs before a regular candidate is opened with FILE_READ_DATA. By then all traversal
  // workers have joined and released their directory-handle reservations.
  std::function<void(const QString&)> beforeCandidateContentOpen;
  // Runs synchronously after the scheduler accepts a validation task. beforeCandidateContentOpen
  // runs on a scheduler worker, so pipeline-order tests can't use it as a fixed admission point.
  std::function<void()> afterCandidateValidationAdmissionForTesting;
  // Runs after a candidate passes the Prepared readiness gate, right before its content is opened.
  // The slot sequence tells Head from Prepared. Doesn't block the readiness signal.
  std::function<void(qint64, const QString&)> beforeRollingSlotCandidateContentOpenForTesting;
  std::function<void(int)> afterHashTaskQueued;
  std::function<void()> observeHashPeakHandles;
  int hashWorkerCountOverrideForTesting = 0;
  int maxInFlightHashTasksOverrideForTesting = 0;
  int progressiveCommitRowThresholdOverrideForTesting = 0;
  qint64 progressiveCommitIntervalMsOverrideForTesting = 0;
  // Runs after a batch has published its verified rows, advanced the saved frontier, finished the
  // partial run and created the next one, but before the transaction commits. Throwing rolls the
  // whole batch back.
  std::function<void()> afterProgressiveBatchAppliedBeforeCommitForTesting;
  qint64 maxPhysicalIdentityEntriesOverrideForTesting = 0;
  qint64 maxEligibilitySpoolSegmentBytesOverrideForTesting = 0;
  qint64 maxEligibilitySpoolTotalBytesOverrideForTesting = 0;
  std::function<void(qint64, qint64)> observePhysicalIdentitySetUsageForTesting;
  std::function<void(qint64, qint64)> observePhysicalIdentitySpoolLimitsForTesting;
  std::function<void()> beforeAsyncStagedRunCleanupBatchForTesting;
  int stagedRunCleanupBatchSizeOverrideForTesting = 0;
  // Runs right before the eligibility spool is admitted, so tests can cancel where a real user
  // cancellation would race.
  std::function<void()> beforeEligibilitySpoolOpenForTesting;
  // For crash-cleanup and private-schema tests. The first hook runs once the lease on the full TEMP
  // path is held, before a private spool file is created. The second runs after the SQLite child
  // file is created, right before QSQLITE opens it by path.
  std::function<void()> afterPrivateSpoolNamespaceLeaseForTesting;
  std::function<void()> beforePrivateSqliteOpenForTesting;
  std::function<void(qsizetype)> observePrivateSpoolNamespaceHandlesForTesting;
  std::function<void(const QString&)> observeEligibilitySpoolPathForTesting;
  std::function<void(qint64, qint64, qint64)> observeEligibilitySpoolUsageForTesting;
  // Counts successful eligibility-spool flushes. Tests check that random replay reads don't flush
  // the same spool once per candidate.
  std::function<void()> observeEligibilitySpoolFlushForTesting;
  std::function<void(const QString&)> observeEligibilityAppendForTesting;
  std::function<void(const QString&)> observeDeduplicateSchedulePathForTesting;
  std::function<void(const QString&)> observeCleanupSchedulePathForTesting;
  // Run at numeric batch boundaries and may request cancellation.
  std::function<void(qint64)> beforeCleanupCanonicalizationBatchForTesting;
  std::function<void(qint64)> beforeCleanupCohortRebuildBatchForTesting;
  std::function<void(qint64)> beforeCleanupScheduleMaterializationBatchForTesting;
  // Synthetic numeric rows for testing Cleanup materialization at production scale without path
  // fixtures. The unique-size form drives cohort ranking. The per-device form supplies one
  // equal-rank cohort in device-list order.
  qint64 cleanupSyntheticUniqueCohortRowsForTesting = 0;
  QVector<qint64> cleanupSyntheticSameCohortRowsByDeviceForTesting;
  std::function<void(qint64)> beforeDeduplicateScheduleBatchForTesting;
  // Called for each replay batch, with numbers only. The flag marks Prepared replay.
  std::function<void(bool, qsizetype)> observeReplayCandidateBatchForTesting;
  std::function<void(int, const QString&)> observeDurableDirectoryLeaseForTesting;
  // Observes the single startup recovery transaction. Continuations in the same foreground
  // operation reuse their session and don't repeat the session-wide crash recovery.
  std::function<void()> beforeDurableStartupRecoveryForTesting;
  // Runs after startup recovery has committed and before a compatible session is admitted. Tests
  // install a live journal-candidate lease here, which startup recovery would otherwise return as
  // an orphan.
  std::function<void()> afterDurableStartupRecoveryForTesting;
  std::function<void()> beforeCleanupScheduleReplayForTesting;
  std::function<void(qint64, qint64)> observeCleanupDispatchForTesting;
  // Runs on the native USN worker right before a journal query, read or file-ID resolution.
  // Captures must own everything they touch: a test provider that never returns can stay in the
  // single quarantine slot after the scan is cancelled.
  std::function<void()> beforeUsnNativeOperationForTesting;
  // Runs in the admitted scheduler task before the native USN call. Passes only numbers, so tests
  // can check handle ownership and descriptor/result-memory admission without seeing paths.
  std::function<void(qsizetype, std::uint64_t, std::uint64_t)> observeUsnAdmissionForTesting;
  // Runs after the scheduler task publishes its USN result but before the task returns and leaves
  // the active-task count.
  std::function<void()> afterUsnPromiseCompletionForTesting;
  std::function<dedup::UsnJournalResult<dedup::UsnJournalState>(
    const std::filesystem::path&, const std::atomic_bool*)>
    usnQueryOverrideForTesting;
  std::function<dedup::UsnJournalResult<dedup::UsnReadPage>(
    const std::filesystem::path&, const dedup::UsnCheckpoint&, const dedup::UsnReadOptions&)>
    usnReadOverrideForTesting;
  std::function<dedup::UsnJournalResult<std::filesystem::path>(
    const std::filesystem::path&, const dedup::VolumeFileId&, const std::atomic_bool*)>
    usnResolveOverrideForTesting;
  // Runs in the journal fast-path writer transaction before its first cancellation check. Tests
  // cancel here through their own operation token to prove that a late cancellation rolls the
  // checkpoint back.
  std::function<void()> beforeJournalFastPathCommitForTesting;
  bool forceJournalCheckpointAdvanceForTesting = false;
  // Numeric replay observers for checking the aging limit, device order and fairness between
  // devices in the scheduler, without exposing paths.
  std::function<void(qint64)> observeCleanupAgingRowsInspectedForTesting;
  std::function<void(qint64, int, qint64, qint64)> observeCleanupDeviceDispatchForTesting;
  // Cancellation hooks for the final publication. The first runs right before the cancellation
  // check, the second only for a scope that is about to be reopened for locator revalidation.
  std::function<void()> beforeFinalScopeRevalidationForTesting;
  std::function<void(qsizetype)> beforeScopeLocatorRevalidationForTesting;
  std::function<void(const QString&)> observePhysicalIdentitySpoolPathForTesting;
  std::shared_ptr<dedup::OperationHandleBudget> authorizationHandleBudgetOverrideForTesting;
  std::function<void(bool, qsizetype)> observeFailedScopeHandleRetirementForTesting;
  // Rejects traversal of one scope, so tests can check that a failed root's handles are released
  // without depending on path depth or handle pressure on the host.
  std::function<bool(qsizetype)> rejectScopeTraversalForTesting;
  // Makes the native walk of one leased directory fail. Receives the scope-relative path and the
  // number of automatic retries already used. Return a Win32 error to fail the listing, or nullopt
  // to walk it normally. Used to test the retry-then-archive policy.
  std::function<std::optional<int>(const QString&, int)>
    durableDirectoryWalkErrorOverrideForTesting;
  // Runs right before final publication validation opens a file with content-read access. Preserved
  // CloudPlaceholder/ProbeFailed rows must not reach it.
  std::function<void(const QString&)> beforeFinalPublicationContentOpenForTesting;
  // Runs right before the final content and authority revalidation that precedes publication.
  std::function<void()> beforePublicationCommitForTesting;
  // Runs after ScanControl has atomically claimed CommitOwned, right before the SQLite commit.
  // Tests block here to check that a late cancellation is rejected and not reported as a cancelled
  // run.
  std::function<void()> afterPublicationCommitOwnershipForTesting;
  // Runs after the last scope proof on the scan thread but before the publication transaction
  // begins. The proof inside the transaction must still catch a namespace replaced at this point.
  std::function<void()> afterFinalScopeProofBeforePublicationTransactionForTesting;
  // Simulates a native provider that stops responding during the scope proof inside the publication
  // transaction. Captures must own all state they may use after cancellation.
  std::function<void(const dedup::ScopeAuthorizationNativeOpenContext&)>
    beforePublicationScopeNativeOpenForTesting;
  // Hooks at the crash boundaries of the durable frontier. Tests use them to prove that no
  // committed work is skipped when the process stops at a transaction boundary.
  std::function<void()> afterDirectoryLeaseForTesting;
  // Runs on the writer thread before a directory lease, not on the validation feeder. Used to check
  // asynchronous lease ownership.
  std::function<void()> beforeDurableDirectoryLeaseForTesting;
  // Runs on the writer thread after a file-lease transaction has returned its rows, right before
  // the active-candidate counter refresh. True for a Prepared slot, false for Head. Tests throw
  // here to check that lease recovery still uses the returned rows.
  std::function<void(bool)> beforeDurableCandidateCountAfterLeaseForTesting;
  // Called only when the operation's discovery writer endpoint is created, never once per rolling
  // slot.
  std::function<void(qint64, quint64)> observeDurableDiscoveryWriterContextForTesting;
  // Observes accepted producer-mailbox events with their operation identity and mailbox sequence.
  // Tests use it to prove that stale events can't update the coordinator's counters.
  std::function<void(qint64, quint64, quint64)> observeDurableDiscoveryProducerEventForTesting;
  // Receives native entries consumed, eligible file rows staged and the producer's continuation
  // revision, without paths. Tests use it to check that native progress goes through the
  // operation's producer and not through a rolling slot callback.
  std::function<void(qint64, qint64, quint64)> observeDurableDiscoveryNativeAdvanceForTesting;
  // Runs on the native admission actor right before descriptor/handle admission. Arguments: scope
  // index, durable directory id, authorization epoch. Must not capture a slot-local ScanResult or
  // keep native handles.
  std::function<void(qsizetype, qint64, quint64)> observeDurableNativeAdmissionForTesting;
  // Runs on the actor after a child native open, before its outcome is classified. The bool is true
  // when the open succeeded. Capture only state with shared lifetime.
  std::function<void(bool)> observeDurableNativeInspectionForTesting;
  std::function<void()> beforeDirectoryEnumerationCommitForTesting;
  // Runs inside the writer transaction right before the directory-finalization statement. The
  // submit-side hook above is separate, so a test can hold the writer here while the scan thread
  // keeps admitting validation work.
  std::function<void()> beforeDirectoryEnumerationFinishForTesting;
  // Makes the discovery actor wait for a detached directory completion before polling it. The
  // writer is FIFO, so the successor lease queued ahead of it has finished too, which forces the
  // case where both lease and finish are done.
  bool settleDetachedDirectoryCompletionBeforePollForTesting = false;
  // Runs on the producer actor right before it reports ServiceStatus::FrontierDrained, with the
  // durable session id.
  std::function<void(qint64)> observeDurableDiscoveryFrontierDrainedForTesting;
  std::function<QString()> directoryEnumerationStorageReserveFailureForTesting;
  // Runs on the writer before one immutable discovery append is published.
  std::function<void(qint64, qsizetype, qsizetype)> beforeDirectoryEnumerationAppendForTesting;
  // Observes the recovery of file leases when a scan ends. Frontier continuations in the same
  // process keep their lease state and must not trigger this full-table pass.
  std::function<void()> beforeReturnOutstandingDurableLeasesForTesting;
  // Runs only in the recovery at the end of the operation, right before the filtered transaction
  // that returns the session's leases. Tests use it to prove that deferred Head recovery waits for
  // all Prepared futures and their cleanup.
  std::function<void()> beforeOperationRetirementDurableLeaseRecoveryForTesting;
  // Runs inside the transaction that returns the exact file leases, right before the update. The
  // bool marks a Prepared successor. Tests throw once here to prove that Prepared keeps its IDs for
  // an outer retry after the slot future finishes.
  std::function<void(bool)> beforeReturnCurrentTakeFileLeasesForTesting;
  // Runs on the writer thread before each journal-stage/lease cleanup attempt (1 or 2). Tests
  // inject one-off and lasting failures without weakening the saved recovery marker.
  std::function<void(int)> beforeReturnJournalPageLeasesForTesting;
  // Runs on the scan thread right before a Prepared lease/run cleanup is submitted to the writer.
  // Receives the abandoned reserved run id. Use only a separate test connection here and never
  // submit work to the writer.
  std::function<void(qint64)> beforePreparedLeaseCleanupForTesting;
  // Runs on the scan thread right before the lease recovery retry for the current and queued slots.
  // Receives the session id, reserved run id and file ids.
  std::function<void(qint64, qint64, const QVector<qint64>&)>
    beforePreparedLeaseRecoveryRetryForTesting;
  // Called once per foreground operation, right before initial journal recovery admission.
  std::function<void()> beforeJournalRecoveryForTesting;
  // Counts aggregate refreshes from the database. Local transactional deltas in between must not
  // call this.
  std::function<void()> observeDurableProgressQueryForTesting;
  // Forces one initial Prepared aggregate query for a delivery-race test. `false` keeps its local
  // cache, `true` drops only that copy. The operation summary and the real writer/commit boundaries
  // are untouched. Production leaves this unset and never runs the query.
  std::optional<bool> refreshPreparedDurableProgressForTesting;
  // Delays the delivery of an aggregate query that has already run, so a committed producer receipt
  // can overtake it. The arguments mark a Prepared caller and an existing local cache, so a test
  // doesn't wait for a commit its own callback owns.
  std::function<void(bool, bool)> afterDurableProgressQueryForTesting;
  // Read-only cache snapshots, valid only during the callback. A rejected read is never installed:
  // the previous cache stays, or on first use a matching newer operation snapshot is taken.
  std::function<void(bool, const dedup::DiscoveryProgress*, const dedup::DiscoveryProgress*)>
    observeDurableProgressCacheDecisionForTesting;
  // Forces an aggregate read after each discovery mutation has committed but before its
  // acknowledgement is merged, which reproduces the writer/mailbox race every time.
  bool forceAuthoritativeProgressBeforeEnumerationAckForTesting = false;
  std::function<void(qsizetype)> observeDurableEnumerationBufferedEntriesForTesting;
  // Reports the discovery-publication queue depth. Production allows one writer transaction in
  // flight and one queued successor.
  std::function<void(qsizetype)> observeDurableEnumerationWriteQueueDepthForTesting;
  // Observes a discovery envelope after its writer transaction has committed. The counts are rows
  // really inserted, which can differ from the buffered sizes.
  std::function<void(qint64, qint64)> observeDurableEnumerationAppendForTesting;
  // Makes a valid native entry take the missing-path-key/identity branch, to prove that one bad
  // entry can't hold its directory at the head of every resumed take.
  std::function<bool(const QString&)> invalidateDurableEnumerationEntryForTesting;
  // Limits one durable-frontier take so tests can reach the 65,536-file continuation without
  // creating that many files.
  qint64 durableFrontierTakeFileLimitOverrideForTesting = 0;
  // Replaces the wall-clock budget after which hash-during-discovery stops
  // discovering and checks whatever files are already waiting.
  qint64 discoveryInterleaveTimeBudgetMsOverrideForTesting = 0;
  // Reports each hash-during-discovery early exit from the discovery loop
  // ("batch_full" or "time_budget") with the number of waiting files.
  std::function<void(const QString&, qint64)> observeInterleavedDiscoveryExitForTesting;
  // Reports that the durable discovery producer is about to run. Prepared successors never call it,
  // because they replay the prefix Head reserved.
  std::function<void(bool)> observeDurableDiscoveryPumpForTesting;
  // Observes the producer running while the foreground coordinator collects a recursive Prepared
  // chain. Receives the completed Head sequence, the producer event revision and the committed
  // candidate high-water mark.
  std::function<void(qint64, quint64, qint64)>
    observeForwardedDiscoveryServiceForTesting;
  // Runs on the actor right before the producer decides whether its native envelope is ready to
  // publish. Receives the number of entries held and the envelope's age in milliseconds.
  std::function<void(qsizetype, qint64)> observeDurableDiscoveryEnvelopeForTesting;
  // Runs on the actor when a service quantum has reached a real writer/native/admission wait.
  // Separate from the coordinator's enqueue observer, to prove that the actor made progress.
  std::function<void()> observeDurableDiscoveryServiceWaitForTesting;
  // Overrides the discovery pump deadline (250 ms by default). Tests shorten it to prove that one
  // large directory can't hold up validation admission.
  qint64 durableDiscoveryPumpMaximumMsOverrideForTesting = 0;
  // Replaces the 100 ms age limit of the discovery envelope. With a long value tests can reach the
  // near-full boundary (4,096 minus the native quantum) at any filesystem speed.
  qint64 durableDiscoveryEnvelopeMaximumAgeMsOverrideForTesting = 0;
  // Reports rolling-slot state. The sequence starts at one and increases in publication order. The
  // callback must not keep worker-owned state or block.
  std::function<void(qint64, const QString&)> observeRollingSlotForTesting;
  // Runs on the scan thread right before the Head commit is submitted to the writer. Tests can hold
  // the commit here without letting a Prepared slot publish out of order.
  std::function<void(qint64)> beforeRollingSlotCommitForTesting;
  // Runs after a Head transaction has committed and before the scan thread observes or promotes the
  // Prepared successor. Notification only, to prove that Head is saved while Prepared is still
  // validating.
  std::function<void(qint64)> afterRollingSlotCommitForTesting;
  // Runs right after Head publication. When it returns true for a Prepared sequence, the scan
  // thread aborts that slot's local gate and waits only for its future, so the timeout result is
  // there before the normal collector sees it.
  std::function<bool(qint64, const std::function<void()>&)>
    forcePreparedLocalReturnAfterHeadCommitForTesting;
  // Reports each finished row. The bool marks Prepared replay. The count goes up after the slot has
  // accepted the row and before any progress or commit boundary runs.
  std::function<void(bool, qint64)> observeFinishedCandidateForTesting;
  // Observes the timing record of each completed Head transaction. Tests use it to check operation
  // binding and to tell a Prepared slot that was ready from one that was only reserved.
  std::function<void(const RollingCommitTimingTelemetry&)>
    observeRollingCommitTimingForTesting;
  // Overrides the rolling slot capacity. A positive value bypasses adaptation and is clamped to the
  // durable-frontier limit.
  qint64 rollingPipelineSlotLimitOverrideForTesting = 0;
  // Caps physical fixture leasing without changing the adaptive policy target.
  qint64 rollingPipelinePhysicalLeaseLimitOverrideForTesting = 0;
  bool rollingAdaptiveTreatPhysicalLeaseAsFullSlotForTesting = false;
  bool rollingAdaptiveAssumeCacheReuseForTesting = false;
  std::optional<RollingAdaptivePolicyState> rollingInitialAdaptiveStateOverrideForTesting;
  std::function<qint64()> rollingMonotonicMillisecondsForTesting;
  std::function<void(qint64, qint64)> observeRollingSlotTargetForTesting;
  // Observes the promotion target of a Prepared replay. This is the combined Head+Prepared target.
  // The fixed per-slot target is exposed above.
  std::function<void(qint64, qint64)> observeRollingPreparedPromotionTargetForTesting;
  // Overrides the queue-ready estimate in adaptive tests. A non-negative value is a trusted
  // Pending+Leased count. A negative one withholds the estimate, which leads to
  // WaitingForQueueReady. When unset, the worker uses DurableScanState::activeCandidateCounts().
  std::function<qint64()> rollingQueueReadyCandidatesOverrideForTesting;
  // Return a non-empty hard-pressure reason to reject this reservation before it leases candidates.
  // Tests use it to prove that a temporary 2,048 admission goes back to 4,096 at the next
  // unreserved boundary.
  std::function<QString(qint64)> rollingSlotAdmissionFailureForTesting;
  // Simulates a disk-reserve rejection for the optional Prepared successor by returning a non-empty
  // string. The argument is the larger of the current Head and Prepared targets. When unset, the
  // real 5 GiB reserve and the projected WAL/database growth checks apply.
  std::function<QString(qint64)> rollingPreparedStorageReserveFailureForTesting;
  std::function<void(const RollingAdaptiveDecision&)>
    observeRollingAdaptiveDecisionForTesting;
  // Observes the adaptive history after a slot's policy evaluation: sequence, WAL sample count,
  // candidate-size sample count and both P95 values. Proves that a Prepared hand-off carries each
  // earlier sample once, with none dropped or evaluated again.
  std::function<void(qint64, qsizetype, qsizetype, qint64, qint64)>
    observeRollingAdaptiveHistoryForTesting;
  std::function<void(
    qint64, qint64, qint64, const RollingRateWindowSnapshot&)>
    observeRollingRateForTesting;
  // Set to `false` to use the sequential commit/drain path, so one Release binary can compare it
  // with the rolling pipeline on the same fixture. Production leaves it unset.
  std::optional<bool> rollingPipelineSuccessorEnabledOverrideForTesting;
  // Runs right before a rolling-slot candidate is opened with FILE_READ_DATA. Production code must
  // not keep the path.
  std::function<void(qint64, const QString&)> observeRollingSlotNativeValidationForTesting;
  // Runs on the metadata worker right before it publishes Prepared readiness. Must not block. The
  // native-validation fault/hold callbacks above run after readiness.
  std::function<void(qint64)> observeRollingSlotValidationExecutionForTesting;
  // Observes a rolling slot's candidate lease after its transaction commits and before the
  // candidate is scheduled.
  std::function<void(qint64, qsizetype)> observeRollingSlotCandidateLeaseForTesting;
  // Observes rolling-slot resource admission. `attempted` is false for a Prepared successor: Head
  // has already made and copied the WAL/memory/storage decision, and the successor must not repeat
  // it because that path serializes the writer.
  std::function<void(qint64, bool)> observeRollingSlotResourceAdmissionForTesting;
  // Runs right before a rolling slot starts scheduling candidate validation.
  std::function<void(qint64)> observeRollingSlotScheduleReadyForTesting;
  // Makes one Prepared replay return an empty prefix without leasing a candidate, to test the
  // empty-successor readiness boundary. The fixture must still have pending foreground work.
  std::function<bool()> forceEmptyRollingPreparedReplayForTesting;
  // Runs right before a Prepared replay reserves its optional stage-buffer memory. The argument is
  // the request in bytes. A test can occupy request+1 bytes to force the non-blocking two-batch
  // fallback without using up validator headroom.
  std::function<void(qint64)> beforePreparedStageBufferAdmissionForTesting;
  // Reports the optional Prepared stage-buffer reservation. `requestedBytes` is the request,
  // `reservedBytes` is zero when it was denied, and `maximumExtraRows` is the matching row
  // capacity.
  std::function<void(qint64, qint64, qint64, bool)>
    observePreparedStageBufferAdmissionForTesting;
  // Reports the rows and bytes held by the optional Prepared deferred/in-flight buffers.
  std::function<void(qint64, qint64)> observePreparedStageBufferUsageForTesting;
  // Runs right before a Prepared slot reserves its replay scratch descriptors. A test can take the
  // remaining scheduler descriptors to prove that the readiness watchdog cancels a wait before
  // admission without touching Head.
  std::function<void()> beforeRollingPreparedScratchAdmissionForTesting;
  // Observes a native validation after its finished future left the coordinator queue and before
  // the result is handled. Notification only, to prove that a slow first entry on a device doesn't
  // block later finished work.
  std::function<void(qint64, const QString&)> observeRollingSlotValidationRetiredForTesting;
  std::function<void(const QString&)> observeBufferedIdentityValidationForTesting;
  std::function<void(qint64)> observeRollingProducerWaitForTesting;
  // Called by the first Prepared worker right before it signals readiness. That worker has already
  // started validating or hashing, and queue admission alone doesn't call this. Used with the
  // timeout override below to test the local Prepared-slot return without touching the shared
  // ScanControl.
  std::function<void()> beforeRollingPreparedValidationStartedForTesting;
  // Positive values replace the production readiness grace for Prepared. That grace is longer than
  // a normal Head commit so that a slow but healthy start isn't taken for a failed successor.
  qint64 rollingPreparedReadinessTimeoutMsOverrideForTesting = 0;
  // Runs right before the operation folds final plan telemetry into a page. Lets tests replace the
  // generation without depending on Head/Prepared timing.
  std::function<void(ScanResult&)> beforeTerminalPlanTelemetryFoldForTesting;
  // Runs right after a page returns from the pipeline and before the baseline guard copies its
  // latched prefix. Lets tests see a late page from another generation without a database query or
  // Prepared scheduling.
  std::function<void(ScanResult&)> beforeReturnedPageBaselineGuardForTesting;
  // Runs right before a Prepared progress packet is merged with its sealed Head snapshot. Lets
  // tests check the merge across generations without depending on timing or an external restart.
  std::function<void(ScanProgress&)> beforeRollingPreparedProgressMergeForTesting;
  std::function<void()> beforeFileBatchCommitForTesting;
  std::function<void()> beforeJournalPageCommitForTesting;
  std::function<void()> afterJournalPageAppliedBeforeCommitForTesting;
  // Observes the WAL guard for journal pages. `before` marks the admission/checkpoint boundary, and
  // `walBytes` is the size seen there, before or after the commit.
  std::function<void(bool before, qint64 walBytes)>
    observeJournalPageWalBoundaryForTesting;
  std::function<void()> beforeFrontierPruneForTesting;
  // Lets small fixtures fill the notification queue. Zero uses 4096.
  int successfulFilePruneQueueLimitOverrideForTesting = 0;
  // Observes committed maintenance pages: removed rows, examined rows, queued directory IDs and
  // whether this generation merged in an overflow sweep.
  std::function<void(qint64, qint64, qsizetype, bool)>
    observeSuccessfulFilePrunePageForTesting;
  // Called only after WAL admission reports a pinned reader. Must cancel and drain the app's own
  // readers without changing ScanControl. May return ExternalPinned while the retry window is still
  // open. Without a callback the worker still refuses admission and retries, which suits core tests
  // and older controllers.
  std::function<RollingReaderBarrierResult(const RollingReaderBarrierRequest&)>
    rollingReaderBarrier;
  // Paired with rollingReaderBarrier. The controller holds its read barrier, which keeps out new
  // long readers, until this is called after the checkpoint/admission retry has succeeded or given
  // up.
  std::function<void(const RollingReaderBarrierRequest&)> rollingReaderBarrierReleased;
  qint64 maximumSpooledDiscoveryFilesOverrideForTesting = 0;
  qint64 resumeSpooledDiscoveryFilesOverrideForTesting = 0;
};

struct ScanProgress
{
  int processed = 0;
  int total = 0;
  // Files of the current plan generation that were already checked before this ScanWorker operation
  // began. `processed` counts only this operation, for rate and ETA. Show "checked of N" as this
  // baseline plus `processed`.
  // Belongs to candidatePlanGeneration and is unknown until a saved progress snapshot has been
  // accepted.
  qint64 processedBaseline = 0;
  bool processedBaselineKnown = false;
  // `total` is still the total of one take, for compatibility. These operation-level counters
  // describe the candidate plan, which isn't complete until the traversal frontier closes.
  qint64 discoveredCandidates = 0;
  qint64 plannedTotal = 0;
  qint64 remainingKnown = 0;
  qint64 elapsedMs = 0;
  qint64 estimatedRemainingMs = -1;
  bool plannedTotalFinal = false;
  bool etaStable = false;
  // True while plannedTotal is a nearly complete count that waits only for automatic traversal
  // retries of listed directories. Consumers may show it as approximate and estimate the remaining
  // time, but must not treat it as exact. Always false when plannedTotalFinal is true.
  bool plannedTotalProvisional = false;
  // When true, discoveredCandidates/plannedTotal are the saved count for the whole session. When
  // false they cover only this take and the operation wrapper must add them up.
  bool candidatePlanCountSessionWide = false;
  // Discovery generation that owns the session-wide count. A later generation starts a new plan
  // phase, and the operation wrapper keeps the already processed prefix as its denominator offset.
  int candidatePlanGeneration = 0;
  // The saved membership plan was invalidated during this take. Consumers must drop cached lower
  // bounds and keep only the processed prefix until a new count is published. Separate from
  // candidatePlanGeneration because invalidation can happen without a new generation.
  bool candidatePlanInvalidated = false;
  int skippedCloudFiles = 0;
  int skippedUnreadableFiles = 0;
  int skippedDirectories = 0;
  int skippedInvalidEntries = 0;
  QString stage;
  dedup::ScanPhase phase = dedup::ScanPhase::Idle;
  dedup::ScanKind kind = dedup::ScanKind::NewBaseline;
  bool baselineCoverageComplete = false;
  qint64 directoriesCompleted = 0;
  qint64 directoriesPending = 0;
  // Directory counters mean something only when they came from a saved discovery snapshot.
  // Validation-only and Prepared packets may carry zeros and must not replace the last accepted
  // frontier.
  bool directoriesSnapshotAuthoritative = false;
  // Version of the operation-wide saved breakdown. Heartbeats repeat it so consumers don't take an
  // old snapshot for new progress.
  quint64 durableBreakdownRevision = 0;
  // Committed unique-file progress for one generation, separate from the processed/validated event
  // counters. A missing snapshot is not the same as a snapshot with an unknown count.
  ScanUniqueCheckedSnapshot uniqueChecked;
  QString currentDirectory;
  qint64 currentDirectoryEntriesProcessed = 0;
  qint64 currentDirectoryFilesDiscovered = 0;
  qint64 changedFilesProcessed = 0;
  qint64 changedFilesPending = 0;
  // Active directory issues in the current session. Negative means this packet has no aggregate and
  // must not overwrite an accepted count.
  qint64 activeDirectoryIssues = -1;
  // Prepared packets carry local snapshots that may be older than the committed Head slot, so they
  // must not replace the live aggregate. Only Head/coordinator packets set this flag.
  bool activeDirectoryIssuesAuthoritative = true;
  // Cumulative work in the current scan operation. A cached candidate that passes full validation
  // counts in both validatedCandidates and reusedHashes but not in the content-hash counters, which
  // cover only physical reads.
  qint64 validatedCandidates = 0;
  qint64 reusedHashes = 0;
  qint64 contentHashedFiles = 0;
  qint64 contentHashedBytes = 0;
  double validationFilesPerSecond = 0.0;
  double hashMiBPerSecond = 0.0;
  int activeValidationWorkers = 0;
  int contentReaderLimit = 0;
  qint64 databaseWaitMs = 0;
  qint64 stageRowsPending = 0;
  qint64 stageRowsCommitted = 0;
  double deviceReadMiBPerSecond = 0.0;
  qint64 rollingHeadSlotSequence = 0;
  qint64 rollingPreparedSlotSequence = 0;
  QString rollingHeadSlotState;
  QString rollingPreparedSlotState;
  dedup::RollingSlotState rollingHeadSlotStateCode = dedup::RollingSlotState::Empty;
  dedup::RollingSlotState rollingPreparedSlotStateCode = dedup::RollingSlotState::Empty;
  dedup::ScanWaitReason waitReason = dedup::ScanWaitReason::None;
  QString waitDetail;
  dedup::ScanCancellationStep cancellationStep = dedup::ScanCancellationStep::None;
  quint64 telemetryRevision = 0;
  qint64 rollingActiveCandidates = 0;
  qint64 rollingPreparedCandidates = 0;
  qint64 rollingSealedCandidates = 0;
  qint64 rollingValidatedUncommitted = 0;
  qint64 rollingWriterQueueDelayMs = 0;
  qint64 rollingStageWriteDurationMs = 0;
  qint64 rollingCommitDurationMs = 0;
  // These fields describe the last completed Head commit and not the Prepared slot now validating.
  // The flag lets the controller keep that sample when a Prepared packet carries zeros.
  bool rollingCommitMetricsAuthoritative = true;
  bool rollingCommitMetricsValid = false;
  qint64 rollingLastCompletedHeadSlotSequence = 0;
  // Part of the measured Head commit during which Prepared metadata-validation or hash workers were
  // running. Excludes producer/FIFO, scheduler-admission, native-admission and writer waits.
  qint64 rollingCommitOverlapMs = 0;
  qint64 rollingValidatorIdleMs = 0;
  qint64 rollingAdaptiveTargetCandidates = 4'096;
  // Size reserved by each slot, fixed for the slot's lifetime. The adaptive target applies to the
  // next reservation, so don't derive these from it.
  qint64 rollingHeadReservedCandidates = 0;
  qint64 rollingPreparedReservedCandidates = 0;
  double rollingCommittedFilesPerSecond = 0.0;
  qint64 rollingPredictedWalBytes = 0;
  qint64 rollingPredictedCandidateMemoryBytes = 0;
  QString rollingAdaptiveDecisionReason;
  QVector<ScanScopeProgress> scopeProgress;
  QVector<ScanVolumeProgress> volumeProgress;
  bool committedResultsAvailable = false;
  // Only goes up within one scan operation, and only when a new batch is committed to the database.
  // Repeated progress packets therefore don't reload the duplicate groups.
  quint64 committedResultsGeneration = 0;
  // Operation this packet belongs to, set once at dispatch. Don't infer it from whatever operation
  // is current when the mailbox drains.
  QString operationId;
  quint64 dataEpoch = 0;
};

struct ScanResult
{
  QString operationId;
  quint64 dataEpoch = 0;
  bool cancelled = false;
  dedup::ScanCancellationOrigin cancellationOrigin = dedup::ScanCancellationOrigin::None;
  dedup::ScanTerminationReason terminationReason = dedup::ScanTerminationReason::None;
  // Some conservative filesystem fallbacks close the current take through the cancellation commit
  // path before a required final consistency traversal. This is not a user cancellation and must
  // not be shown as one in diagnostics or the UI.
  bool automaticConsistencyContinuation = false;
  int processed = 0;
  int total = 0;
  // See ScanProgress::processedBaseline. `processed` still counts only this invocation, and the
  // baseline is the saved prefix of a resumed operation.
  qint64 processedBaseline = 0;
  bool processedBaselineKnown = false;
  // Candidate plan for the whole operation. Simple callers can keep reading `processed`/`total`.
  // These fields only grow across takes and claim an exact plan only after discovery closes.
  qint64 discoveredCandidates = 0;
  qint64 plannedTotal = 0;
  qint64 remainingKnown = 0;
  qint64 elapsedMs = 0;
  qint64 estimatedRemainingMs = -1;
  bool plannedTotalFinal = false;
  bool etaStable = false;
  // See ScanProgress::candidatePlanCountSessionWide. Keeps the outer loop from adding the same
  // saved count on every take.
  bool candidatePlanCountSessionWide = false;
  int candidatePlanGeneration = 0;
  // See ScanProgress::candidatePlanInvalidated. Tells the outer operation to drop its cached lower
  // bound even when the generation number hasn't changed.
  bool candidatePlanInvalidated = false;
  int skippedCloudFiles = 0;
  int skippedUnreadableFiles = 0;
  int skippedDirectories = 0;
  int skippedInvalidEntries = 0;
  int skippedScopes = 0;
  bool partialPersistenceScheduled = false;
  dedup::ScanPhase phase = dedup::ScanPhase::Idle;
  dedup::ScanKind kind = dedup::ScanKind::NewBaseline;
  bool baselineCoverageComplete = false;
  qint64 directoriesCompleted = 0;
  qint64 directoriesPending = 0;
  // See ScanProgress::directoriesSnapshotAuthoritative. A final result without a saved snapshot
  // must not reset the last frontier the UI knows.
  bool directoriesSnapshotAuthoritative = false;
  quint64 durableBreakdownRevision = 0;
  // Committed unique-file progress for one generation, separate from the processed/validated event
  // counters. A missing snapshot is not the same as a snapshot with an unknown count.
  ScanUniqueCheckedSnapshot uniqueChecked;
  qint64 changedFilesProcessed = 0;
  qint64 changedFilesPending = 0;
  qint64 activeDirectoryIssues = -1;
  // Mirrors ScanProgress for final results forwarded through a rolling slot. The controller trusts
  // a final result only after its last saved snapshot.
  bool activeDirectoryIssuesAuthoritative = true;
  qint64 validatedCandidates = 0;
  qint64 reusedHashes = 0;
  qint64 contentHashedFiles = 0;
  qint64 contentHashedBytes = 0;
  double validationFilesPerSecond = 0.0;
  double hashMiBPerSecond = 0.0;
  int activeValidationWorkers = 0;
  int contentReaderLimit = 0;
  qint64 databaseWaitMs = 0;
  qint64 stageRowsPending = 0;
  qint64 stageRowsCommitted = 0;
  double deviceReadMiBPerSecond = 0.0;
  qint64 rollingHeadSlotSequence = 0;
  qint64 rollingPreparedSlotSequence = 0;
  QString rollingHeadSlotState;
  QString rollingPreparedSlotState;
  dedup::RollingSlotState rollingHeadSlotStateCode = dedup::RollingSlotState::Empty;
  dedup::RollingSlotState rollingPreparedSlotStateCode = dedup::RollingSlotState::Empty;
  dedup::ScanWaitReason waitReason = dedup::ScanWaitReason::None;
  QString waitDetail;
  dedup::ScanCancellationStep cancellationStep = dedup::ScanCancellationStep::None;
  quint64 telemetryRevision = 0;
  qint64 rollingActiveCandidates = 0;
  qint64 rollingPreparedCandidates = 0;
  qint64 rollingSealedCandidates = 0;
  qint64 rollingValidatedUncommitted = 0;
  qint64 rollingWriterQueueDelayMs = 0;
  qint64 rollingStageWriteDurationMs = 0;
  qint64 rollingCommitDurationMs = 0;
  bool rollingCommitMetricsAuthoritative = true;
  bool rollingCommitMetricsValid = false;
  qint64 rollingLastCompletedHeadSlotSequence = 0;
  // Part of the measured Head commit during which Prepared metadata-validation or hash workers were
  // running. Excludes producer/FIFO, scheduler-admission, native-admission and writer waits.
  qint64 rollingCommitOverlapMs = 0;
  qint64 rollingValidatorIdleMs = 0;
  qint64 rollingAdaptiveTargetCandidates = 4'096;
  qint64 rollingHeadReservedCandidates = 0;
  qint64 rollingPreparedReservedCandidates = 0;
  double rollingCommittedFilesPerSecond = 0.0;
  qint64 rollingPredictedWalBytes = 0;
  qint64 rollingPredictedCandidateMemoryBytes = 0;
  QString rollingAdaptiveDecisionReason;
  QVector<ScanScopeProgress> scopeProgress;
  QVector<ScanVolumeProgress> volumeProgress;
  bool committedResultsAvailable = false;
  quint64 committedResultsGeneration = 0;
  // Validated file results published during this user operation. Counts inserts and replacements,
  // so it isn't the number of rows in the index.
  qint64 committedFileResults = 0;
  // Tells ScanWorker::run to go on with the next frontier take. Otherwise the scan would stop at
  // the 65,536-file limit until the user starts it again.
  bool durableFrontierMorePending = false;
  QByteArray durableFrontierContinuationToken;
  // Tells ScanWorker::run to go on with the next journal page without another user scan.
  bool journalReconciliationMorePending = false;
  QByteArray journalContinuationToken;
  QString errorMessage;
};

class ScanControl final
{
public:
  using TerminationReason = dedup::ScanTerminationReason;

  enum class State : unsigned char
  {
    Running,
    CancelRequested,
    AbortRequested,
    PartialCommitOwned,
    CommitOwned,
    Finished,
  };

  explicit ScanControl(quint64 authorizationEpoch = 0) noexcept
    : m_authorizationEpoch(authorizationEpoch)
  {}

  ScanControl(const ScanControl&) = delete;
  ScanControl& operator=(const ScanControl&) = delete;

  // Returns false once final publication owns the outcome. Callers must then treat the operation as
  // finishing, because its atomic commit can no longer be cancelled.
  [[nodiscard]] bool requestCancellation(
    const dedup::ScanCancellationOrigin origin = dedup::ScanCancellationOrigin::User) noexcept
  {
    State observed = m_state.load(std::memory_order_acquire);
    while (observed == State::Running)
    {
      if (
        m_state.compare_exchange_weak(
          observed, State::CancelRequested, std::memory_order_acq_rel, std::memory_order_acquire))
      {
        setCancellationOriginIfUnset(origin);
        setTerminationReasonIfUnset(terminationReasonForCancellationOrigin(origin));
        publishCancellation();
        return true;
      }
    }
    if (observed == State::CancelRequested)
    {
      publishCancellation();
      return true;
    }
    return false;
  }

  // Scope/epoch changes and final publication go through the same state transition. If publication
  // already owns the outcome, the epoch is left unchanged.
  [[nodiscard]] bool requestCancellationAndSetAuthorizationEpoch(
    const quint64 authorizationEpoch,
    const dedup::ScanCancellationOrigin origin =
      dedup::ScanCancellationOrigin::ConfigurationMutation) noexcept
  {
    State observed = m_state.load(std::memory_order_acquire);
    while (observed == State::Running || observed == State::CancelRequested)
    {
      if (
        m_state.compare_exchange_weak(
          observed, State::AbortRequested, std::memory_order_acq_rel, std::memory_order_acquire))
      {
        m_authorizationEpoch.store(authorizationEpoch, std::memory_order_release);
        setCancellationOriginIfUnset(origin);
        setTerminationReasonIfUnset(TerminationReason::AuthorizationInvalidation);
        publishCancellation();
        return true;
      }
    }
    if (observed == State::AbortRequested)
    {
      m_authorizationEpoch.store(authorizationEpoch, std::memory_order_release);
      publishCancellation();
      return true;
    }
    return false;
  }

  [[nodiscard]] bool requestAbort(
    const dedup::ScanCancellationOrigin origin =
      dedup::ScanCancellationOrigin::InternalSafetyAbort) noexcept
  {
    State observed = m_state.load(std::memory_order_acquire);
    while (observed == State::Running || observed == State::CancelRequested)
    {
      if (
        m_state.compare_exchange_weak(
          observed, State::AbortRequested, std::memory_order_acq_rel, std::memory_order_acquire))
      {
        setCancellationOriginIfUnset(origin);
        setTerminationReasonIfUnset(
          origin == dedup::ScanCancellationOrigin::AuthorizationInvalidation
            ? TerminationReason::AuthorizationInvalidation
            : TerminationReason::InternalAbort);
        publishCancellation();
        return true;
      }
    }
    if (observed == State::AbortRequested)
    {
      publishCancellation();
      return true;
    }
    return false;
  }

  // Shutdown must not erase a user cancellation that already won. A running scan is still aborted.
  // CancelRequested and PartialCommitOwned have already sent their stop signal, and CommitOwned and
  // Finished must not be touched.
  void requestShutdown() noexcept
  {
    State observed = m_state.load(std::memory_order_acquire);
    while (observed == State::Running)
    {
      if (
        m_state.compare_exchange_weak(
          observed, State::AbortRequested, std::memory_order_acq_rel, std::memory_order_acquire))
      {
        setCancellationOriginIfUnset(dedup::ScanCancellationOrigin::ControlledShutdown);
        setTerminationReasonIfUnset(TerminationReason::Shutdown);
        publishCancellation();
        return;
      }
    }
    if (observed == State::AbortRequested)
    {
      publishCancellation();
    }
  }

  [[nodiscard]] bool tryOwnPartialCommit(const quint64 expectedAuthorizationEpoch) noexcept
  {
    if (authorizationEpoch() != expectedAuthorizationEpoch)
    {
      return false;
    }
    State expected = State::CancelRequested;
    return m_state.compare_exchange_strong(
      expected, State::PartialCommitOwned, std::memory_order_acq_rel, std::memory_order_acquire);
  }

  [[nodiscard]] bool tryOwnCommit() noexcept
  {
    State expected = State::Running;
    return m_state.compare_exchange_strong(
      expected, State::CommitOwned, std::memory_order_acq_rel, std::memory_order_acquire);
  }

  void markFinished() noexcept
  {
    setTerminationReasonIfUnset(TerminationReason::Completed);
    m_state.store(State::Finished, std::memory_order_release);
  }

  // A scan can finish normally with incomplete coverage because a directory was rejected. Keep that
  // outcome so markFinished() doesn't relabel it Completed.
  void markPartialCoverage() noexcept
  {
    setTerminationReasonIfUnset(TerminationReason::PartialCoverage);
  }

  // A checkpoint barrier can stop a scan safely and keep all committed rows. That is not an error
  // and must not put ScanControl into its cancellation state.
  void markPartialCoverageBlocked() noexcept
  {
    setTerminationReasonIfUnset(TerminationReason::PartialCoverageBlocked);
  }

  [[nodiscard]] State state() const noexcept
  {
    return m_state.load(std::memory_order_acquire);
  }

  [[nodiscard]] bool cancellationRequested() const noexcept
  {
    return m_cancellationRequested.load(std::memory_order_acquire);
  }

  [[nodiscard]] bool commitOwned() const noexcept
  {
    const State current = state();
    return current == State::CommitOwned || current == State::PartialCommitOwned;
  }

  [[nodiscard]] const std::atomic_bool* cancellationFlag() const noexcept
  {
    return &m_cancellationRequested;
  }

  [[nodiscard]] std::stop_token stopToken() const noexcept
  {
    return m_stopSource.get_token();
  }

  [[nodiscard]] quint64 authorizationEpoch() const noexcept
  {
    return m_authorizationEpoch.load(std::memory_order_acquire);
  }

  [[nodiscard]] TerminationReason terminationReason() const noexcept
  {
    return static_cast<TerminationReason>(
      m_terminationReason.load(std::memory_order_acquire));
  }

  [[nodiscard]] dedup::ScanCancellationOrigin cancellationOrigin() const noexcept
  {
    return static_cast<dedup::ScanCancellationOrigin>(
      m_cancellationOrigin.load(std::memory_order_acquire));
  }

  std::atomic_bool pauseRequested = false;
  QMutex pauseMutex;
  QWaitCondition pauseCondition;

private:
  [[nodiscard]] static TerminationReason terminationReasonForCancellationOrigin(
    const dedup::ScanCancellationOrigin origin) noexcept
  {
    switch (origin)
    {
    case dedup::ScanCancellationOrigin::ControlledShutdown:
      return TerminationReason::Shutdown;
    case dedup::ScanCancellationOrigin::ConfigurationMutation:
    case dedup::ScanCancellationOrigin::AuthorizationInvalidation:
      return TerminationReason::AuthorizationInvalidation;
    case dedup::ScanCancellationOrigin::InternalSafetyAbort:
      return TerminationReason::InternalAbort;
    case dedup::ScanCancellationOrigin::User:
    case dedup::ScanCancellationOrigin::None:
    default:
      return TerminationReason::UserCancellation;
    }
  }

  void setCancellationOriginIfUnset(const dedup::ScanCancellationOrigin origin) noexcept
  {
    std::uint8_t expected = static_cast<std::uint8_t>(dedup::ScanCancellationOrigin::None);
    static_cast<void>(m_cancellationOrigin.compare_exchange_strong(
      expected,
      static_cast<std::uint8_t>(origin),
      std::memory_order_acq_rel,
      std::memory_order_acquire));
  }

  void setTerminationReasonIfUnset(const TerminationReason reason) noexcept
  {
    std::uint8_t expected = static_cast<std::uint8_t>(TerminationReason::None);
    static_cast<void>(m_terminationReason.compare_exchange_strong(
      expected,
      static_cast<std::uint8_t>(reason),
      std::memory_order_acq_rel,
      std::memory_order_acquire));
  }

  void publishCancellation() noexcept
  {
    m_cancellationRequested.store(true, std::memory_order_release);
    static_cast<void>(m_stopSource.request_stop());
    QMutexLocker locker(&pauseMutex);
    pauseRequested.store(false, std::memory_order_release);
    pauseCondition.wakeAll();
  }

  std::atomic<State> m_state{State::Running};
  std::atomic_bool m_cancellationRequested{false};
  std::atomic<quint64> m_authorizationEpoch{0};
  std::atomic<std::uint8_t> m_cancellationOrigin{
    static_cast<std::uint8_t>(dedup::ScanCancellationOrigin::None)};
  std::atomic<std::uint8_t> m_terminationReason{
    static_cast<std::uint8_t>(TerminationReason::None)};
  std::stop_source m_stopSource;
};

class ScanWorker
{
public:
  // Input for sharing the validation window between devices that still have replay work. The
  // scheduler credit is how many more metadata tasks can be queued for the device, and inFlight is
  // how many validations this operation has already admitted. The allocator below keeps the window
  // full without exceeding any scheduler or device limit.
  struct MetadataReplayQuotaInput final
  {
    qint64 inFlight = 0;
    std::uint64_t schedulerCredits = 0;
    bool hasRemainingEntries = false;
  };

  [[nodiscard]] static QVector<qsizetype> allocateMetadataReplayQuotas(
    const QVector<MetadataReplayQuotaInput>& devices,
    qsizetype globalValidationLimit,
    qsizetype replayBatchLimit,
    qsizetype rotationStart);
  // Load a small prefix while workers use the rest of the admitted validation window. Changes only
  // the refill size. The reserved scratch capacity and scheduler limits stay the same.
  [[nodiscard]] static qsizetype boundedPreparedReplayRefillLimit(
    qsizetype batchLimit, qsizetype validationWindow, qsizetype metadataLimit) noexcept;
  [[nodiscard]] static bool isCloudPlaceholderPath(const QString& path);
  // A failed native content read doesn't by itself mean the storage device is slow or unhealthy.
  // Public only so tests can check the permission/missing/placeholder cases without real device
  // faults.
  [[nodiscard]] static bool
    nativeReadErrorCountsAsDeviceFailure(std::uint32_t nativeError) noexcept;
  [[nodiscard]] static RollingAdaptiveDecision evaluateRollingAdaptiveCommit(
    const RollingAdaptivePolicyState& state,
    const RollingAdaptiveCommitTelemetry& telemetry) noexcept;
  // WAL-per-row calibration needs a real rolling commit. Short startup or metadata-only commits
  // keep the fixed conservative fallback so they don't skew the two-slot admission model. The
  // logical-full argument is for production-sized test fixtures with a capped lease. Production
  // passes false and so needs rows that were really committed.
  [[nodiscard]] static bool isRepresentativeRollingWalSample(
    qint64 committedRows,
    qint64 reservedRows,
    bool logicalFullForTesting) noexcept;
  [[nodiscard]] static qint64 boundedRollingSlotTarget(
    qint64 desiredTargetCandidates, qint64 alreadyReservedCandidates) noexcept;
  // Replay scratch descriptors per slot. Rolling scans reserve scratch for Head and Prepared and
  // leave enough global descriptors for each slot's validation tasks plus one Prepared candidate.
  // Non-rolling callers use the single-slot calculation.
  [[nodiscard]] static std::size_t boundedRollingReplayScratchDescriptorCapacity(
    std::size_t schedulerDescriptorLimit,
    std::size_t maxInFlightTasks,
    bool rollingPipeline) noexcept;
  [[nodiscard]] static RollingRateWindowSnapshot calculateRollingRateWindow(
    const QVector<RollingRateWindowPoint>& samples) noexcept;
  // Finishes a partial merge left over from an accepted user cancellation, before the UI reads
  // cached results. Shutdown stops recovery without exposing an unlabelled part of the staged rows.
  [[nodiscard]] static PartialScanPersistenceResult recoverInterruptedPartialResults(
    const std::shared_ptr<DbWriteCoordinator>& writeCoordinator, const std::stop_token& stopToken);

  static ScanResult run(
    const ScanRequest& request,
    const std::function<void(const ScanProgress&)>& progressCallback,
    const std::shared_ptr<ScanControl>& scanControl);

private:
  friend class scan_internal::PipelineSlotRunner;

  // Lives for one ScanWorker::run operation, so that successive takes of the durable frontier don't
  // reopen every authorized root, rescan the private-spool namespace or reset the scheduler's
  // adaptive per-volume state.
  struct OperationResources;
  [[nodiscard]] static PartialScanPersistenceResult recoverInterruptedStageResults(
    const std::shared_ptr<DbWriteCoordinator>& writeCoordinator,
    const std::stop_token& stopToken,
    bool stageOwnersOnly);

  enum class ScanPassRole : std::uint8_t
  {
    Foreground,
    PreparedSlot,
  };

  static ScanResult runSinglePass(
    const ScanRequest& request,
    const std::function<void(const ScanProgress&)>& progressCallback,
    const std::shared_ptr<ScanControl>& scanControl,
    OperationResources* operationResources);
  static ScanResult runPipelineSlot(
    const ScanRequest& request,
    const std::function<void(const ScanProgress&)>& progressCallback,
    const std::shared_ptr<ScanControl>& scanControl,
    OperationResources* operationResources,
    ScanPassRole role);
  static ScanResult runPipelineSlotOwned(
    const ScanRequest& request,
    const std::function<void(const ScanProgress&)>& progressCallback,
    const std::shared_ptr<ScanControl>& scanControl,
    OperationResources* operationResources,
    ScanPassRole role,
    QString& journalCleanupError);
};
