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

// Typed terminal outcome shared by the scan control plane and the worker
// result.  In particular, a Prepared rolling slot can be returned locally
// without turning the user-visible operation into a cancellation.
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
  // The scan made a safe, actionable partial stop because a database reader
  // outside the worker prevented the WAL checkpoint from completing.  This is
  // deliberately distinct from both a failed scan and a user cancellation.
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
  // A previously reserved 4,096 slot finished while an 8,192 trial was
  // armed.  It must not consume or reject the trial; the next actual 8,192
  // slot remains eligible for evaluation.
  TrialAwaitingActualSlot,
  // The actual 8,192 slot did not fill its reservation.  This is an
  // inconclusive sample and must not start the six-commit rejection cooldown.
  TrialInconclusive,
  WaitingForQueueReady,
  WaitingForWalSamples,
  RecoveredFromHardPressure,
};

// The target is deliberately separate from the size reserved by either
// rolling slot.  A slot keeps the size with which it was admitted; this state
// only governs the next reservation.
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
  // Three preceding stable 4,096-slot rates are retained to make the 8,192
  // trial comparison operation-wide and deterministic without allocating in
  // the noexcept policy evaluator.
  std::array<double, 3> stable4096ThroughputSamples{};
  int stable4096ThroughputSampleCount = 0;
  // Partial 4,096 reservations are accumulated into an equivalent sample so
  // discovery boundaries do not prevent a trial when a directory or scope
  // temporarily yields fewer candidates than the slot target.
  qint64 stable4096AccumulatedCandidates = 0;
  qint64 stable4096AccumulatedDurationMs = 0;
  qint64 stable4096AccumulatedValidatedCandidates = 0;
  qint64 stable4096AccumulatedReusedHashes = 0;
  double trialBaselineRowsPerSecond = 0.0;
};

struct RollingAdaptiveCommitTelemetry
{
  qint64 committedSlotCandidates = 0;
  // Immutable target with which the slot being evaluated was admitted.  This
  // is intentionally separate from the next-slot policy target: Head may
  // reserve a successor before its own commit is evaluated.
  qint64 reservedSlotCandidates = 0;
  // Approximate ready work observed at the boundary.  Zero means the caller
  // has no bounded queue estimate.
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
  // Admission is owned by the slot being evaluated.  A rejected Prepared
  // successor must not poison the current Head's adaptive state.
  bool slotAdmissionAllowed = true;
  bool memoryPressure = false;
  bool walPressure = false;
  bool diskPressure = false;
  bool pinnedReaderPressure = false;
  // A failed rolling admission is meaningful only when it comes from the
  // bounded memory/WAL/disk/pinned-reader gate.  It is intentionally distinct
  // from slow-volume telemetry, which must not poison healthy slots.
  bool hardResourcePressure = false;
  bool slowVolumePressure = false;
};

// Bounded diagnostic phases for a Prepared replay feeder while a Head commit
// is being measured.  The phase is advisory only: it never changes replay
// admission, scheduler limits, or cancellation behavior.  The fixed order is
// also the order used by RollingCommitTimingTelemetry::preparedFeederPhaseIdleNs
// and the corresponding JSON fields.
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

// Exact diagnostics for one rolling Head publication transaction.  The
// nanosecond fields are deliberately separate from the millisecond
// progress fields: they describe only the interval after SQLite transaction()
// succeeded and until commit/rollback returned.  Prepared-state fields support
// an overlap cohort only when validation was actually admitted at transaction
// start; a reserved or pending slot is not evidence of work.
struct RollingCommitTimingTelemetry
{
  QString operationId;
  qint64 runId = 0;
  qint64 headSlot = 0;
  // Ordinal of the actual submitProgressiveCommit invocation for this Head
  // boundary.  A failed transaction followed by a repair retry therefore has
  // distinct timing identities even when the run/head slot is unchanged.
  qint64 transactionAttempt = 0;
  qint64 preparedSlot = 0;
  qint64 transactionStartUtcMs = 0;
  qint64 transactionEndUtcMs = 0;
  qint64 transactionNs = 0;
  qint64 preparedOverlapNs = 0;
  // Diagnostics for time inside the Head transaction when no Prepared native
  // worker was executing.  Scheduler fields are the last O(1) view of the
  // Prepared task's device queue; queued work may belong to another slot, so
  // these fields distinguish feeder-empty from device-queued time without
  // claiming per-slot ownership.  None participates in overlap or policy.
  qint64 preparedIdleNs = 0;
  qint64 preparedFeederEmptyIdleNs = 0;
  qint64 preparedSchedulerQueuedIdleNs = 0;
  qint64 preparedSchedulerBlockedIdleNs = 0;
  qint64 preparedUnknownIdleNs = 0;
  qint64 preparedIdleTransitions = 0;
  // Feeder-empty idle time partitioned by the Prepared foreground feeder's
  // current bounded phase.  The entries sum to preparedFeederEmptyIdleNs for
  // a valid timing record; queued/unknown idle is intentionally not assigned
  // to a feeder phase.
  std::array<qint64, kRollingPreparedFeederPhaseCount> preparedFeederPhaseIdleNs{};
  bool preparedReadyAtStart = false;
  bool preparedActiveAtStart = false;
  bool preparedFinishedBeforeCommitEnd = false;
  // Production-safe evidence for qualifying a Prepared cohort.  These fields
  // are scoped to the immutable `preparedSlot` above; they must never be
  // inferred from the reserved target or from a still-pending slot future.
  // Work counters include metadata validation and content-hash workers,
  // because both contribute to the active overlap gate. Native counters are
  // deliberately narrower: they cover only metadata candidates that crossed
  // the native validation boundary and whose results were retired.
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

// Reader-barrier plumbing is intentionally a small callback contract at the
// worker boundary.  The controller/database layer can cancel an app-owned
// result reader and wait for its connection to close without making the scan
// worker depend on a particular helper-process implementation.  The worker
// retries the original WAL admission after a drained result and reports a
// persistent external pin as actionable Partial coverage.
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
  // Optional SQLite checkpoint telemetry supplied by the controller/helper.
  // Zero means that the probe did not expose frame counts; the worker keeps
  // the fields in the request/response contract so diagnostics can include
  // them whenever the underlying reader coordinator has them.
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
  // Per-volume metadata-validator admission telemetry.  These values are
  // copied from WorkScheduler's bounded device snapshot so the details view
  // can explain a slow or trial-limited volume without exposing scheduler
  // internals in the normal operation strip.
  bool metadataValidationTelemetryAvailable = false;
  int metadataValidationLimit = 0;
  int metadataValidationBestLimit = 0;
  int activeMetadataValidations = 0;
  int queuedValidations = 0;
  bool metadataValidationTrialActive = false;
  bool metadataPathological = false;
  QString metadataValidationDecisionReason;
  QString journalFallbackReason;
  // Path-free scheduler lane identity used to correlate per-volume durable
  // progress with the physical-device admission telemetry.  A missing live
  // scheduler snapshot is represented explicitly instead of retaining a
  // previous slot value.
  qsizetype schedulerDeviceSlot = -1;
};

struct ScanRequest
{
  dedup::OperationContext context;
  QString databasePath;
  QStringList scopes;
  // Configured roots retain cached results even while their scan switch is off.
  QStringList retainedCacheScopes;
  // Every exclusion is a configured path boundary. Scan discovery, journal
  // replay, and cache filtering apply it without opening its directory target.
  QStringList excludedScopes;
  // Compatibility field: when supplied, this must remain a valid subset of
  // excludedScopes. All scan exclusions now use the same lexical policy.
  QStringList locatorOnlyExcludedScopes;
  dedup::MediaMode mediaMode = dedup::MediaMode::Both;
  dedup::ScanSchedulingMode schedulingMode = dedup::ScanSchedulingMode::Deduplicate;
  // Opt-in: let each durable take validate/hash a bounded discovered batch
  // before the whole frontier drains, so duplicates appear sooner on very
  // large trees. Ignored in Cleanup mode, whose ordering needs the complete
  // cohort. The default keeps discovery strictly before hashing.
  bool hashDuringDiscovery = false;
  // Discard the saved traversal frontier once at operation startup. Cached
  // signatures remain eligible for normal identity-checked reuse.
  bool restartFromBeginning = false;
  std::shared_ptr<DbWriteCoordinator> writeCoordinator;
  std::shared_ptr<dedup::ResourceGovernor> resourceGovernor;
  std::shared_ptr<dedup::WorkScheduler> workScheduler;
  // Explicit user retries for durable slow-volume barriers. Each value is the
  // canonical volume key exposed by ScanVolumeProgress; retry never discards
  // or rewinds pending work.
  QVector<QByteArray> retryDeferredVolumeKeys;
  // Invoked after an accepted cancellation has durably merged its validated
  // staged rows. The callback runs on the database-writer thread and must
  // marshal UI work back to the owning thread.
  std::function<void(const PartialScanPersistenceResult&)> partialPersistenceFinished;
  // Runs on the database-writer thread after a staged batch owns execution
  // and immediately before its SQLite upsert. Tests use it to request Cancel
  // at the ReleaseCallerWhenRunning boundary; production leaves it empty.
  std::function<void()> beforeStageWriteForTesting;
  // Runs on the producer immediately before handing a full newer batch to
  // the already-active stage writer. Production leaves this empty.
  std::function<void()> beforeStageWriteReapForTesting;
  // Observes each bounded canonical-key cache lookup immediately before
  // execution; production composition leaves this empty.
  std::function<void(qsizetype)> observeCacheLookupPageForTesting;
  // Observes the same lookup with the rolling-slot identity.  `slotSequence`
  // is zero for a non-rolling pass, and `prepared` is true only for the
  // Prepared successor.  This keeps cache-preload ordering tests from having
  // to infer worker ownership from thread ids while leaving production
  // lookup behavior unchanged.
  std::function<void(qint64, bool, bool, qsizetype)> observeRollingSlotCacheLookupPageForTesting;
  std::shared_ptr<const dedup::ScanVolumePlan> scanVolumePlanOverrideForTesting;
  // Optional retained included-root authority. Mixed include/exclude snapshots
  // are rejected; physical exclusions belong only to destructive operations.
  std::shared_ptr<const dedup::ScopeAuthorizationSnapshot> authorizationSnapshot;
  std::function<dedup::LocalFileState(const QString&)> pathStateOverride;
  // Deterministic provider boundary for the approved isolated cloud regressions.
  std::function<dedup::CloudFileWorkerResult(
    const dedup::InspectedFile&, const dedup::CloudFileWorkerRequest&, const std::atomic_bool*)>
    cloudWorkerOverrideForTesting;
  // Test failpoint invoked by the production handle-bound hash after the
  // first non-empty chunk has been consumed and before the final identity
  // snapshot is queried.
  std::function<void(const QString&)> afterFirstHashChunk;
  // Deterministic test seams around handle-free queueing and native-handle
  // admission. They are never populated by production composition.
  std::function<void(const QString&)> beforeHashHandleAdmission;
  std::function<void(const QString&)> beforeEnumeratedCandidateOpen;
  std::function<void()> afterTraversalCompleteForTesting;
  // Test-only gate invoked only by the operation-owned asynchronous
  // candidate-plan fence after it has captured its immutable identity and
  // before it performs root revalidation or any writer action. Returning
  // false models a retryable proof deferral; production composition leaves
  // this empty.
  std::function<bool()> beforeAsyncCandidatePlanFenceForTesting;
  std::function<void()> observeAsyncCandidatePlanIdentityStaleForTesting;
  // Test-only hook immediately before the durable candidate-plan closure
  // query. It allows plan-closure telemetry regressions to simulate a
  // journal reconciliation shrinking the exact membership count after a
  // larger discovery lower bound was already published.
  std::function<void()> beforeCandidatePlanClosureForTesting;
  // Observes the actual journal identity lookup statement for isolated
  // EXPLAIN regressions. Never populated by production composition.
  std::function<void(const QString&)> observeJournalIdentityLookupSqlForTesting;
  // Runs on the foreground operation thread immediately after the durable
  // materialized-journal replay descriptor is loaded and before the existing
  // cancellation gate. Tests use the `(hasReplay, deferred)` notification to
  // request cancellation at that exact ownership boundary; production leaves
  // it empty and it never changes replay state.
  std::function<void(bool, bool)> afterMaterializedJournalReplayForTesting;
  // Observes each candidate-plan closure decision before its guard returns.
  // The first argument identifies the rolling Prepared replay; the second is
  // true when closure was skipped (including the Prepared-only guard).  This
  // makes the single-writer ownership rule observable without requiring a
  // writer transaction for a decision that must be skipped.
  std::function<void(bool, bool)> observeCandidatePlanClosureDecisionForTesting;
  // Invoked after the stale-spool iterator yields an entry and before that
  // entry is inspected. Tests use it to request cancellation while startup
  // scavenging is in progress; production composition leaves it empty.
  std::function<void()> beforeStaleSpoolScavengeEntryForTesting;
  // Test observer invoked before a regular candidate receives FILE_READ_DATA.
  // It is guaranteed to run only after all traversal workers have joined and
  // released their directory-handle reservations.
  std::function<void(const QString&)> beforeCandidateContentOpen;
  // Test-only observer invoked synchronously after a candidate validation task
  // has been accepted by the scheduler.  This is intentionally distinct from
  // beforeCandidateContentOpen: the latter runs on a scheduler worker and is
  // not a deterministic admission boundary for pipeline-order tests.
  std::function<void()> afterCandidateValidationAdmissionForTesting;
  // Test-only hook after a candidate crosses the Prepared readiness gate and
  // immediately before its native content-open path. The slot sequence
  // distinguishes Head from Prepared without blocking readiness signalling.
  std::function<void(qint64, const QString&)> beforeRollingSlotCandidateContentOpenForTesting;
  std::function<void(int)> afterHashTaskQueued;
  std::function<void()> observeHashPeakHandles;
  int hashWorkerCountOverrideForTesting = 0;
  int maxInFlightHashTasksOverrideForTesting = 0;
  int progressiveCommitRowThresholdOverrideForTesting = 0;
  qint64 progressiveCommitIntervalMsOverrideForTesting = 0;
  // Test failpoint invoked after a progressive batch has published its
  // verified rows, advanced its durable frontier, finalized the partial run,
  // and created the next run, but before the encompassing transaction commits.
  // Throwing rolls the entire batch back. Production leaves this empty.
  std::function<void()> afterProgressiveBatchAppliedBeforeCommitForTesting;
  qint64 maxPhysicalIdentityEntriesOverrideForTesting = 0;
  qint64 maxEligibilitySpoolSegmentBytesOverrideForTesting = 0;
  qint64 maxEligibilitySpoolTotalBytesOverrideForTesting = 0;
  std::function<void(qint64, qint64)> observePhysicalIdentitySetUsageForTesting;
  std::function<void(qint64, qint64)> observePhysicalIdentitySpoolLimitsForTesting;
  // Test failpoint invoked at the beginning of a deferred staged-run cleanup
  // batch. Production composition leaves this empty.
  std::function<void()> beforeAsyncStagedRunCleanupBatchForTesting;
  int stagedRunCleanupBatchSizeOverrideForTesting = 0;
  // This seam runs immediately before the eligibility spool admission. It is
  // intentionally outside the spool implementation so tests can request
  // cancellation at the same boundary as a real user cancellation race.
  std::function<void()> beforeEligibilitySpoolOpenForTesting;
  // Test-only paths used to validate crash cleanup and the private SQLite
  // schema. Production composition leaves both observers empty.
  // The first namespace-race seam runs after the complete TEMP component
  // lease is acquired but before a private spool leaf is created. The second
  // runs after exact SQLite child creation and immediately before QSQLITE opens its
  // path locator. Production leaves both empty.
  std::function<void()> afterPrivateSpoolNamespaceLeaseForTesting;
  std::function<void()> beforePrivateSqliteOpenForTesting;
  std::function<void(qsizetype)> observePrivateSpoolNamespaceHandlesForTesting;
  std::function<void(const QString&)> observeEligibilitySpoolPathForTesting;
  std::function<void(qint64, qint64, qint64)> observeEligibilitySpoolUsageForTesting;
  // Counts successful eligibility-spool flushes.  Production composition
  // leaves this empty; the regression uses it to verify that random replay
  // reads do not flush the same already-written spool once per candidate.
  std::function<void()> observeEligibilitySpoolFlushForTesting;
  std::function<void(const QString&)> observeEligibilityAppendForTesting;
  std::function<void(const QString&)> observeDeduplicateSchedulePathForTesting;
  std::function<void(const QString&)> observeCleanupSchedulePathForTesting;
  // Test-only bounded-phase probes. Callbacks run at numeric batch boundaries
  // and may request cancellation; production composition leaves them empty.
  std::function<void(qint64)> beforeCleanupCanonicalizationBatchForTesting;
  std::function<void(qint64)> beforeCleanupCohortRebuildBatchForTesting;
  std::function<void(qint64)> beforeCleanupScheduleMaterializationBatchForTesting;
  // Numeric-only synthetic rows exercise bounded Cleanup materialization at
  // production scale without creating locator-bearing test fixtures. The
  // unique-size form drives cohort ranking; the per-device form deliberately
  // supplies one equal-rank cohort in device-list order. Production leaves
  // both empty.
  qint64 cleanupSyntheticUniqueCohortRowsForTesting = 0;
  QVector<qint64> cleanupSyntheticSameCohortRowsByDeviceForTesting;
  std::function<void(qint64)> beforeDeduplicateScheduleBatchForTesting;
  // Numeric-only replay batch probe; the flag identifies Prepared replay.
  std::function<void(bool, qsizetype)> observeReplayCandidateBatchForTesting;
  std::function<void(int, const QString&)> observeDurableDirectoryLeaseForTesting;
  // Observes the one startup-only durable recovery transaction. Continuations
  // in the same foreground operation reuse their established session instead
  // of repeating session-wide crash recovery work.
  std::function<void()> beforeDurableStartupRecoveryForTesting;
  // Test-only notification after startup recovery has committed and before
  // compatible-session admission. Tests use this narrow boundary to install
  // a live journal-candidate lease without creating an orphan that startup
  // recovery would legitimately return. Production leaves it empty.
  std::function<void()> afterDurableStartupRecoveryForTesting;
  std::function<void()> beforeCleanupScheduleReplayForTesting;
  std::function<void(qint64, qint64)> observeCleanupDispatchForTesting;
  // Runs on the self-contained native USN worker immediately before a journal
  // query, read, or file-ID resolution. Captures must own every object they
  // may access because a deliberately non-cooperative test provider can be
  // retained in the single bounded quarantine after scan cancellation.
  std::function<void()> beforeUsnNativeOperationForTesting;
  // Runs inside the admitted scheduler task before the isolated native USN
  // call. Numeric-only values let tests prove exact handle ownership and
  // truthful descriptor/result-memory admission without exposing locators.
  std::function<void(qsizetype, std::uint64_t, std::uint64_t)> observeUsnAdmissionForTesting;
  // Runs after the scheduler task publishes its USN result but before that
  // task returns and retires its active-task accounting.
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
  // Runs inside the journal fast-path writer transaction before its first
  // cancellation check. Tests use an owned direct operation token to prove
  // late cancellation rolls the checkpoint back.
  std::function<void()> beforeJournalFastPathCommitForTesting;
  bool forceJournalCheckpointAdvanceForTesting = false;
  // Numeric-only replay observers used to prove bounded aging and device
  // ordering and scheduler-level device fairness without exposing candidate locators.
  std::function<void(qint64)> observeCleanupAgingRowsInspectedForTesting;
  std::function<void(qint64, int, qint64, qint64)> observeCleanupDeviceDispatchForTesting;
  // Final-publication cancellation probes. The first runs immediately before
  // the cancellation short-circuit; the second runs only for a scope that is
  // actually about to be reopened for locator revalidation.
  std::function<void()> beforeFinalScopeRevalidationForTesting;
  std::function<void(qsizetype)> beforeScopeLocatorRevalidationForTesting;
  std::function<void(const QString&)> observePhysicalIdentitySpoolPathForTesting;
  std::shared_ptr<dedup::OperationHandleBudget> authorizationHandleBudgetOverrideForTesting;
  std::function<void(bool, qsizetype)> observeFailedScopeHandleRetirementForTesting;
  // Deterministic scope-local traversal rejection. This exists only so tests
  // can prove failed-root handle retirement without relying on path depth or
  // host-specific native-handle pressure.
  std::function<bool(qsizetype)> rejectScopeTraversalForTesting;
  // Deterministic native walk failure for one leased durable directory.  Given
  // the directory's scope-relative path and the automatic traversal retries it
  // has already used, return a Win32 error to fail its directory listing, or
  // nullopt to walk it normally.  Exercises the retry-then-archive policy
  // without host-specific I/O failures.
  std::function<std::optional<int>(const QString&, int)>
    durableDirectoryWalkErrorOverrideForTesting;
  // Test observer invoked immediately before final publication validation opens
  // a file with content-read access. Preserved CloudPlaceholder/ProbeFailed rows
  // must never reach this observer.
  std::function<void(const QString&)> beforeFinalPublicationContentOpenForTesting;
  // Test failpoint invoked immediately before the final content and authority
  // revalidation that precedes publication.
  std::function<void()> beforePublicationCommitForTesting;
  // Runs after ScanControl has atomically claimed CommitOwned and immediately
  // before SQLite commit. Tests may hold this boundary to prove that a late
  // cancellation is rejected rather than misreported as a cancelled run.
  std::function<void()> afterPublicationCommitOwnershipForTesting;
  // Runs after the last scan-thread scope proof but before the publication
  // command begins its transaction. A bounded proof inside the transaction
  // must still reject a namespace replacement introduced at this boundary.
  std::function<void()> afterFinalScopeProofBeforePublicationTransactionForTesting;
  // Ownership-safe deterministic seam for a native provider that stops
  // responding during the bounded scope proof inside the publication
  // transaction. Captures must own all state they may use after cancellation.
  std::function<void(const dedup::ScopeAuthorizationNativeOpenContext&)>
    beforePublicationScopeNativeOpenForTesting;
  // Durable-frontier crash-boundary seams. Production composition leaves all
  // of these empty; tests use them to prove that no committed work can be
  // skipped when a process stops at a transaction boundary.
  std::function<void()> afterDirectoryLeaseForTesting;
  // Runs on the sole writer before a durable directory lease, not on the
  // validation feeder. Used to verify bounded async lease ownership.
  std::function<void()> beforeDurableDirectoryLeaseForTesting;
  // Runs on the sole writer after a file-lease transaction has returned its
  // rows and immediately before the bounded active-candidate counter refresh.
  // The bool is true for a Prepared rolling slot and false for Head. Tests
  // use this to inject a writer exception at the exact post-lease boundary;
  // production leaves it empty so the returned rows remain the authority for
  // exact lease recovery.
  std::function<void(bool)> beforeDurableCandidateCountAfterLeaseForTesting;
  // Called only when the operation-owned immutable discovery writer endpoint
  // is created, never once per rolling validation slot.
  std::function<void(qint64, quint64)> observeDurableDiscoveryWriterContextForTesting;
  // Observes accepted producer-mailbox events with their immutable operation
  // identity and monotonic mailbox sequence. Production leaves this empty;
  // tests use it to prove stale events cannot update coordinator counters.
  std::function<void(qint64, quint64, quint64)> observeDurableDiscoveryProducerEventForTesting;
  // Path-free observer for the producer-owned native boundary. Arguments are
  // native entries consumed, eligible file rows staged, and the producer's
  // monotonic continuation revision. Production leaves it empty; tests use
  // it to prove native progress crosses the operation-owned producer rather
  // than a rolling slot callback.
  std::function<void(qint64, qint64, quint64)> observeDurableDiscoveryNativeAdvanceForTesting;
  // Invoked on the operation-owned native admission actor immediately before
  // descriptor/handle admission.  The callback receives only the scope index,
  // durable directory id, and immutable authorization epoch; it must not
  // capture a slot-local ScanResult or retain native handles.
  std::function<void(qsizetype, qint64, quint64)> observeDurableNativeAdmissionForTesting;
  // Actor-owned observation after a child native open and before its outcome
  // is classified. Capture shared-lifetime state only; bool is open success.
  std::function<void(bool)> observeDurableNativeInspectionForTesting;
  std::function<void()> beforeDirectoryEnumerationCommitForTesting;
  // Test-only hook inside the writer transaction, immediately before the
  // bounded directory-finalization statement. This is distinct from the
  // submit-side hook above so tests can hold the writer boundary without
  // preventing the scan thread from admitting validation work.
  std::function<void()> beforeDirectoryEnumerationFinishForTesting;
  // Test-only: the durable discovery actor waits for a detached directory
  // completion future to become ready before polling it. Because the writer is
  // FIFO, the speculative successor lease queued ahead of that finish has
  // settled too, forcing the 'lease and finish both settled' interleaving.
  bool settleDetachedDirectoryCompletionBeforePollForTesting = false;
  // Test-only: invoked on the producer actor immediately before it reports
  // ServiceStatus::FrontierDrained, with the durable session id.
  std::function<void(qint64)> observeDurableDiscoveryFrontierDrainedForTesting;
  std::function<QString()> directoryEnumerationStorageReserveFailureForTesting;
  // Runs on the writer before one immutable discovery append is published.
  std::function<void(qint64, qsizetype, qsizetype)> beforeDirectoryEnumerationAppendForTesting;
  // Observes the defensive recovery of durable file leases at a terminal
  // scan exit. In-process frontier continuations must retain their already
  // settled lease state and never invoke this full-table recovery pass.
  std::function<void()> beforeReturnOutstandingDurableLeasesForTesting;
  // Runs only for the operation-level retirement recovery, immediately before
  // its filtered session-return writer transaction. This is distinct from the
  // per-pass hook above so tests can prove deferred Head recovery happens only
  // after all Prepared futures and exact cleanup have settled.
  std::function<void()> beforeOperationRetirementDurableLeaseRecoveryForTesting;
  // Runs inside the exact file-lease return transaction immediately before
  // the bounded update. The bool identifies a Prepared successor. Production
  // leaves this empty; tests use a one-shot throw to prove that Prepared keeps
  // its exact IDs for an outer retry after the slot future settles.
  std::function<void(bool)> beforeReturnCurrentTakeFileLeasesForTesting;
  // Runs on the writer before each bounded journal-stage/lease cleanup
  // attempt (1 or 2). Production leaves this empty. Tests inject transient
  // and persistent failures without weakening the durable recovery marker.
  std::function<void(int)> beforeReturnJournalPageLeasesForTesting;
  // Runs on the scan thread immediately before an exact Prepared lease/run
  // cleanup task is submitted to the serialized writer. The callback receives
  // the abandoned reserved run id and must use an independent test connection
  // only; it must never submit work to the writer from inside this callback.
  std::function<void(qint64)> beforePreparedLeaseCleanupForTesting;
  // Runs on the scan thread immediately before the bounded current/queued
  // exact-lease recovery retry. The callback receives the immutable session,
  // reserved-run, and file-id proof; production leaves it empty.
  std::function<void(qint64, qint64, const QVector<qint64>&)>
    beforePreparedLeaseRecoveryRetryForTesting;
  // Called once per foreground operation immediately before initial journal
  // recovery admission. Production leaves this empty.
  std::function<void()> beforeJournalRecoveryForTesting;
  // Counts authoritative aggregate refreshes. Local transactional deltas
  // between refreshes must not invoke this hook.
  std::function<void()> observeDurableProgressQueryForTesting;
  // Force one initial Prepared aggregate query for a delivery-race fixture.
  // false retains its copied local cache; true drops only that local copy.
  // The operation summary and real writer/commit boundaries remain intact.
  // Unset in production, which never adds this aggregate query.
  std::optional<bool> refreshPreparedDurableProgressForTesting;
  // Delays delivery, not execution, of an authoritative query so a test can
  // let a real committed producer receipt overtake it. Empty in production.
  // The arguments identify a Prepared caller and an existing local cache,
  // preventing a test from waiting for a commit owned by its own callback.
  std::function<void(bool, bool)> afterDurableProgressQueryForTesting;
  // Read-only cache snapshots, valid only for the duration of the callback.
  // A rejected read retains the previous cache or, on first use, adopts a
  // matching newer operation snapshot. It never installs the rejected read.
  std::function<void(bool, const dedup::DiscoveryProgress*, const dedup::DiscoveryProgress*)>
    observeDurableProgressCacheDecisionForTesting;
  // Forces an authoritative aggregate read after each discovery mutation has
  // committed but before its acknowledgement is merged. This reproduces the
  // writer/mailbox overtaking race deterministically; production leaves it
  // disabled.
  bool forceAuthoritativeProgressBeforeEnumerationAckForTesting = false;
  std::function<void(qsizetype)> observeDurableEnumerationBufferedEntriesForTesting;
  // Reports the bounded discovery-publication queue depth.  Production keeps
  // at most one writer transaction in flight and one queued successor; the
  // seam makes that backpressure contract observable without exposing it in
  // the normal progress strip.
  std::function<void(qsizetype)> observeDurableEnumerationWriteQueueDepthForTesting;
  // Observes an immutable discovery envelope after its writer transaction has
  // committed.  Counts are the actual INSERT counts, not the attempted
  // buffered sizes; this is test-only evidence of durable membership
  // publication ordering.
  std::function<void(qint64, qint64)> observeDurableEnumerationAppendForTesting;
  // Makes one otherwise valid native entry follow the production
  // missing-path-key/identity branch. This proves that a poisoned entry cannot
  // pin its containing durable directory at the head of every resumed take.
  std::function<bool(const QString&)> invalidateDurableEnumerationEntryForTesting;
  // Bounds one in-process durable-frontier take so tests can exercise the
  // production 65,536-file continuation without creating that many files.
  qint64 durableFrontierTakeFileLimitOverrideForTesting = 0;
  // Replaces the wall-clock budget after which hash-during-discovery stops
  // discovering and checks whatever files are already waiting.
  qint64 discoveryInterleaveTimeBudgetMsOverrideForTesting = 0;
  // Reports each hash-during-discovery early exit from the discovery loop
  // ("batch_full" or "time_budget") with the number of waiting files.
  std::function<void(const QString&, qint64)> observeInterleavedDiscoveryExitForTesting;
  // Reports that the durable discovery producer is about to run.  Prepared
  // rolling successors never invoke this producer because they replay the
  // prefix reserved by Head.
  std::function<void(bool)> observeDurableDiscoveryPumpForTesting;
  // Test-only observation of the operation-owned producer service performed
  // while the foreground coordinator is collecting a recursive Prepared
  // chain. The callback receives the completed Head sequence, producer event
  // revision, and absolute committed candidate high-water.
  std::function<void(qint64, quint64, qint64)>
    observeForwardedDiscoveryServiceForTesting;
  // Actor-owned observation immediately before the producer decides whether
  // its retained native envelope is ready for publication.  The arguments
  // are the retained entry count and the operation-scope envelope age in
  // milliseconds; production leaves this empty.
  std::function<void(qsizetype, qint64)> observeDurableDiscoveryEnvelopeForTesting;
  // Actor-owned notification after a service quantum has reached a genuine
  // writer/native/admission wait.  This is distinct from the coordinator's
  // enqueue observer and is used only to prove actor progress in tests.
  std::function<void()> observeDurableDiscoveryServiceWaitForTesting;
  // Overrides the ordinary/replay discovery pump deadline. Production keeps
  // the default 250 ms quantum; tests use a shorter boundary to prove that a
  // single large directory cannot monopolize validation admission.
  qint64 durableDiscoveryPumpMaximumMsOverrideForTesting = 0;
  // Test-only clock seam for the durable discovery envelope. Production uses
  // the normal 100 ms age bound; a long value lets the capacity regression
  // deterministically reach the near-full (4,096 - native quantum) boundary
  // without relying on host filesystem speed.
  qint64 durableDiscoveryEnvelopeMaximumAgeMsOverrideForTesting = 0;
  // Observes operation-lifetime bounded rolling-slot state. The sequence is
  // one-based and monotonically increases in durable publication order.
  // Production leaves this empty. The callback is deliberately notification
  // only: it must not retain worker-owned state or block production work.
  std::function<void(qint64, const QString&)> observeRollingSlotForTesting;
  // Runs on the scan thread immediately before the bounded Head commit is
  // submitted to the single database writer. This lets tests hold the commit
  // boundary without allowing a Prepared slot to publish out of order.
  std::function<void(qint64)> beforeRollingSlotCommitForTesting;
  // Runs after a rolling Head transaction has committed successfully and
  // before the scan thread observes or promotes the Prepared successor.  The
  // callback is notification-only; it exists to prove that Head publication
  // is durable even while Prepared validation is still running.
  std::function<void(qint64)> afterRollingSlotCommitForTesting;
  // Test-only seam immediately after Head publication.  When it returns true
  // for a Prepared sequence, the scan thread requests that slot's local gate
  // abort and waits only for the bounded Prepared future, making the typed
  // timeout result deterministic before the normal collector observes it.
  // Production composition leaves it empty.
  std::function<bool(qint64, const std::function<void()>&)>
    forcePreparedLocalReturnAfterHeadCommitForTesting;
  // Exact row-completion witness for deterministic rolling-slot tests.  The
  // bool identifies Prepared replay; the count is incremented after the row
  // has been accepted into the slot's completion bookkeeping and before any
  // progress cadence/commit boundary runs.  Production leaves it empty.
  std::function<void(bool, qint64)> observeFinishedCandidateForTesting;
  // Observes the exact structured timing record emitted for each completed
  // rolling Head transaction. Production composition leaves this empty; the
  // callback exists so deterministic tests can validate operation binding and
  // distinguish an actually-ready Prepared slot from reservation-only work.
  std::function<void(const RollingCommitTimingTelemetry&)>
    observeRollingCommitTimingForTesting;
  // Test-only override for the logical rolling slot capacity. A positive
  // value bypasses adaptation and is clamped to the durable-frontier bound.
  qint64 rollingPipelineSlotLimitOverrideForTesting = 0;
  // Caps physical fixture leasing without changing the adaptive policy target.
  qint64 rollingPipelinePhysicalLeaseLimitOverrideForTesting = 0;
  bool rollingAdaptiveTreatPhysicalLeaseAsFullSlotForTesting = false;
  bool rollingAdaptiveAssumeCacheReuseForTesting = false;
  std::optional<RollingAdaptivePolicyState> rollingInitialAdaptiveStateOverrideForTesting;
  std::function<qint64()> rollingMonotonicMillisecondsForTesting;
  std::function<void(qint64, qint64)> observeRollingSlotTargetForTesting;
  // Observes the active durable promotion target used by a Prepared replay.
  // This is the bounded Head+Prepared target, distinct from the immutable
  // per-slot target exposed above, and is intentionally test-only telemetry.
  std::function<void(qint64, qint64)> observeRollingPreparedPromotionTargetForTesting;
  // Deterministic queue-readiness seam for adaptive runtime tests. A
  // non-negative value represents an authoritative bounded Pending+Leased
  // estimate; production composition leaves this unset so the worker uses
  // DurableScanState::activeCandidateCounts(). A negative value means the
  // test deliberately withholds the estimate and exercises fail-closed
  // WaitingForQueueReady behavior.
  std::function<qint64()> rollingQueueReadyCandidatesOverrideForTesting;
  // Returns a non-empty named hard-pressure reason to reject this logical
  // reservation before it leases candidates. Production leaves this empty;
  // deterministic tests use it to prove that a temporary 2,048 admission
  // retries the normal 4,096 floor at the next unreserved boundary.
  std::function<QString(qint64)> rollingSlotAdmissionFailureForTesting;
  // Test-only provider for the optional Prepared successor's storage reserve.
  // The argument is the effective two-slot projection target (the larger of
  // the current Head and Prepared targets). A non-empty return simulates the
  // real disk-reserve rejection; production leaves it unset so the 5 GiB
  // reserve and projected WAL/database growth checks remain authoritative.
  std::function<QString(qint64)> rollingPreparedStorageReserveFailureForTesting;
  std::function<void(const RollingAdaptiveDecision&)>
    observeRollingAdaptiveDecisionForTesting;
  // Observes the bounded adaptive-history snapshot after one slot's policy
  // evaluation. The callback is test-only and reports sequence, WAL sample
  // count, candidate-size sample count, and both observed P95 values. It is
  // used to prove that a Prepared hand-off carries each predecessor sample
  // exactly once rather than re-evaluating or dropping history.
  std::function<void(qint64, qsizetype, qsizetype, qint64, qint64)>
    observeRollingAdaptiveHistoryForTesting;
  std::function<void(
    qint64, qint64, qint64, const RollingRateWindowSnapshot&)>
    observeRollingRateForTesting;
  // Test-only production-gate seam.  `false` retains the former bounded
  // sequential commit/drain behavior so the same Release binary can compare
  // it with the rolling successor pipeline on an identical isolated fixture.
  // Production callers leave this unset.
  std::optional<bool> rollingPipelineSuccessorEnabledOverrideForTesting;
  // Fires immediately before a rolling-slot candidate receives FILE_READ_DATA.
  // The locator is test-only and must not be retained by production code.
  std::function<void(qint64, const QString&)> observeRollingSlotNativeValidationForTesting;
  // Notification-only seam on the executing metadata worker, immediately
  // before it publishes Prepared readiness. Must not block; native-validation
  // fault/hold callbacks above run after readiness has been published.
  std::function<void(qint64)> observeRollingSlotValidationExecutionForTesting;
  // Observes a durable candidate lease owned by a rolling slot, after the
  // lease transaction commits and before that candidate is scheduled.
  std::function<void(qint64, qsizetype)> observeRollingSlotCandidateLeaseForTesting;
  // Observes rolling-slot resource admission.  `attempted` is false for a
  // Prepared successor because Head has already made and copied the durable
  // WAL/memory/storage decision; the successor must not repeat that writer-
  // serializing admission path.
  std::function<void(qint64, bool)> observeRollingSlotResourceAdmissionForTesting;
  // Fires immediately before a rolling slot starts scheduling candidate
  // validation. Production leaves this empty.
  std::function<void(qint64)> observeRollingSlotScheduleReadyForTesting;
  // Test-only seam that makes one Prepared replay return an empty durable
  // prefix without leasing a candidate. The caller must use this only with
  // a fixture that still has pending foreground work; production leaves it
  // empty. This exercises the empty-successor readiness boundary without
  // relying on timing or device scheduling.
  std::function<bool()> forceEmptyRollingPreparedReplayForTesting;
  // Test-only seam immediately before a Prepared replay's optional bounded
  // stage-buffer memory reservation. The argument is the exact bounded
  // request in bytes; a test may occupy request+1 bytes to force the
  // non-blocking two-batch fallback without exhausting validator headroom.
  std::function<void(qint64)> beforePreparedStageBufferAdmissionForTesting;
  // Reports the optional Prepared stage-buffer reservation. `requestedBytes`
  // is the bounded request, `reservedBytes` is zero when the optional permit
  // was denied, and `maximumExtraRows` is the corresponding row capacity.
  std::function<void(qint64, qint64, qint64, bool)>
    observePreparedStageBufferAdmissionForTesting;
  // Reports the rows/retained bytes currently held by the optional Prepared
  // deferred/in-flight buffers. Production composition leaves this empty.
  std::function<void(qint64, qint64)> observePreparedStageBufferUsageForTesting;
  // Test-only seam immediately before a Prepared slot's replay scratch
  // descriptor reservation. It can occupy the remaining bounded scheduler
  // descriptors to prove the independent readiness watchdog can cancel a
  // pre-admission wait without touching the foreground Head.
  std::function<void()> beforeRollingPreparedScratchAdmissionForTesting;
  // Observes a rolling-slot native validation after its finished future has
  // been retired from the coordinator queue, before its result is handled.
  // This is notification-only and exists to prove that a slow device-head
  // cannot prevent later completed work from being consumed.
  std::function<void(qint64, const QString&)> observeRollingSlotValidationRetiredForTesting;
  std::function<void(const QString&)> observeBufferedIdentityValidationForTesting;
  std::function<void(qint64)> observeRollingProducerWaitForTesting;
  // Test-only seam invoked by the first Prepared worker immediately before it
  // publishes its readiness signal. The worker has started actual metadata
  // validation or content hashing; queue admission alone does not invoke it.
  // It is used with the timeout override below to deterministically exercise
  // local Prepared-slot return without touching the shared ScanControl.
  std::function<void()> beforeRollingPreparedValidationStartedForTesting;
  // A positive value replaces the production bounded Prepared readiness
  // grace. Production composition leaves this at zero. The grace is kept
  // deliberately longer than a normal Head commit so a slow, but healthy,
  // Prepared bootstrap is not mistaken for a failed successor.
  qint64 rollingPreparedReadinessTimeoutMsOverrideForTesting = 0;
  // Test-only seam immediately before the operation folds terminal plan
  // telemetry into a bounded page. Production leaves this empty. It allows
  // generation replacement to be exercised without depending on timing
  // between Head and Prepared callbacks.
  std::function<void(ScanResult&)> beforeTerminalPlanTelemetryFoldForTesting;
  // Test-only seam immediately after a bounded page returns from the worker
  // pipeline and before the operation-level baseline guard copies its latched
  // prefix. Production leaves this empty. It makes a late page from a
  // different generation observable without introducing a database query or
  // relying on Prepared scheduling.
  std::function<void(ScanResult&)> beforeReturnedPageBaselineGuardForTesting;
  // Test-only seam immediately before a Prepared progress packet is merged
  // with its sealed Head snapshot. Production leaves this empty. It lets the
  // generation-boundary merge be tested without making the result depend on
  // scheduler timing or an external restart race.
  std::function<void(ScanProgress&)> beforeRollingPreparedProgressMergeForTesting;
  std::function<void()> beforeFileBatchCommitForTesting;
  std::function<void()> beforeJournalPageCommitForTesting;
  std::function<void()> afterJournalPageAppliedBeforeCommitForTesting;
  // Numeric-only observer for the bounded journal-page WAL guard. `before`
  // identifies the safe admission/checkpoint boundary and `walBytes` is the
  // observed allocation at that boundary (before or after the commit).
  std::function<void(bool before, qint64 walBytes)>
    observeJournalPageWalBoundaryForTesting;
  std::function<void()> beforeFrontierPruneForTesting;
  // Small-fixture coverage for the bounded notification queue. Zero uses 4096.
  int successfulFilePruneQueueLimitOverrideForTesting = 0;
  // Observes committed maintenance pages: removed rows, examined rows, queued
  // directory IDs, and whether this generation coalesced an overflow sweep.
  std::function<void(qint64, qint64, qsizetype, bool)>
    observeSuccessfulFilePrunePageForTesting;
  // Called only after a WAL admission attempt reports a pinned reader. The
  // callback must cancel/drain app-owned readers and return without changing
  // ScanControl. It may report ExternalPinned while a bounded retry window is
  // still in progress. A missing callback keeps the fail-closed retry path,
  // which is useful for core tests and older controller composition.
  std::function<RollingReaderBarrierResult(const RollingReaderBarrierRequest&)>
    rollingReaderBarrier;
  // Paired with rollingReaderBarrier. The controller keeps its read barrier
  // lease (and therefore closes admission for new long readers) until this
  // callback is invoked after the checkpoint/admission retry has either
  // succeeded or reached its bounded terminal outcome.
  std::function<void(const RollingReaderBarrierRequest&)> rollingReaderBarrierReleased;
  qint64 maximumSpooledDiscoveryFilesOverrideForTesting = 0;
  qint64 resumeSpooledDiscoveryFilesOverrideForTesting = 0;
};

struct ScanProgress
{
  int processed = 0;
  int total = 0;
  // Number of members in the current durable candidate-plan generation that
  // were already checked before this user-visible ScanWorker operation began.
  // This is deliberately separate from `processed`: the latter remains an
  // operation-local delta for rate/ETA and simple callers.  Consumers that
  // render an exact "checked of N" value can use the baseline plus processed
  // without counting a resumed prefix twice.  The baseline is generation
  // scoped by candidatePlanGeneration and is unknown until a durable progress
  // snapshot has been accepted.
  qint64 processedBaseline = 0;
  bool processedBaselineKnown = false;
  // `total` remains the bounded take total for compatibility.  These
  // operation-level counters describe the candidate plan without pretending
  // that discovery is complete before the traversal frontier closes.
  qint64 discoveredCandidates = 0;
  qint64 plannedTotal = 0;
  qint64 remainingKnown = 0;
  qint64 elapsedMs = 0;
  qint64 estimatedRemainingMs = -1;
  bool plannedTotalFinal = false;
  bool etaStable = false;
  // True while plannedTotal is a near-complete durable count that is not yet
  // final only because enumerated directories await an automatic traversal
  // retry. Consumers may show it as an approximate total and estimate the
  // remaining time, but must not treat it as exact. Always false when
  // plannedTotalFinal is true.
  bool plannedTotalProvisional = false;
  // When true, discoveredCandidates/plannedTotal are the durable, session-wide
  // candidate-plan count.  When false they describe only this bounded take and
  // the operation wrapper must merge them additively for compatibility.
  bool candidatePlanCountSessionWide = false;
  // Durable discovery generation owning the session-wide count. A later
  // generation starts a new plan phase, so the operation wrapper retains the
  // already-processed prefix as that phase's denominator offset.
  int candidatePlanGeneration = 0;
  // The durable membership plan was invalidated during this bounded take.
  // Consumers must discard cached lower bounds from the superseded plan and
  // keep only the already-processed prefix until a fresh durable count is
  // published.  This is intentionally separate from candidatePlanGeneration:
  // invalidation can happen without changing the scan session generation.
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
  // Directory counters are meaningful only when they came from a durable
  // discovery snapshot.  Validation-only and Prepared packets may carry the
  // default zero values and must not replace the last accepted frontier.
  bool directoriesSnapshotAuthoritative = false;
  // Operation-wide durable breakdown version. Repeated heartbeats retain the
  // version so consumers do not mistake an old snapshot for fresh progress.
  quint64 durableBreakdownRevision = 0;
  // Committed, generation-scoped unique-membership progress. This is kept
  // separate from processed/validated event counters; an omitted snapshot is
  // not the same as an authoritative unknown-count snapshot.
  ScanUniqueCheckedSnapshot uniqueChecked;
  QString currentDirectory;
  qint64 currentDirectoryEntriesProcessed = 0;
  qint64 currentDirectoryFilesDiscovered = 0;
  qint64 changedFilesProcessed = 0;
  qint64 changedFilesPending = 0;
  // Authoritative active directory-issue count for the current session. A
  // negative value means that this packet does not carry an aggregate and
  // must not overwrite a previously accepted count.
  qint64 activeDirectoryIssues = -1;
  // Prepared rolling-slot packets contain local durable snapshots that may
  // have been captured before the committed Head slot.  They must never
  // replace the application's live aggregate; only Head/coordinator packets
  // set this flag.
  bool activeDirectoryIssuesAuthoritative = true;
  // Cumulative work counters for the current user-visible scan operation. Cached
  // candidates that pass the complete secure validation path increment both
  // validatedCandidates and reusedHashes, but do not increment the content-hash
  // counters. This keeps cache replay distinct from physical content reads.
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
  // These fields describe the last completed Head commit, not the currently
  // validating Prepared slot.  The authority marker lets the controller
  // retain that historical sample when a Prepared packet carries zeroes.
  bool rollingCommitMetricsAuthoritative = true;
  bool rollingCommitMetricsValid = false;
  qint64 rollingLastCompletedHeadSlotSequence = 0;
  // Duration of the measured Head commit path covered by actual Prepared
  // metadata-validation or content-hash worker execution. Producer/FIFO,
  // scheduler-admission, native-admission, and writer waits are excluded.
  qint64 rollingCommitOverlapMs = 0;
  qint64 rollingValidatorIdleMs = 0;
  qint64 rollingAdaptiveTargetCandidates = 4'096;
  // Rolling diagnostics deliberately distinguish the target for the next
  // reservation from the size actually reserved by each slot.  The latter is
  // immutable for the lifetime of that slot and must never be inferred from
  // the adaptive target after a policy transition.
  qint64 rollingHeadReservedCandidates = 0;
  qint64 rollingPreparedReservedCandidates = 0;
  double rollingCommittedFilesPerSecond = 0.0;
  qint64 rollingPredictedWalBytes = 0;
  qint64 rollingPredictedCandidateMemoryBytes = 0;
  QString rollingAdaptiveDecisionReason;
  QVector<ScanScopeProgress> scopeProgress;
  QVector<ScanVolumeProgress> volumeProgress;
  bool committedResultsAvailable = false;
  // Monotonic within one user-visible scan operation. It advances only after
  // a new database-backed batch is published, so sticky progress packets do
  // not trigger redundant duplicate-group reloads.
  quint64 committedResultsGeneration = 0;
  // Controller delivery provenance, bound once at dispatch rather than
  // inferred from whatever operation is current when the mailbox drains.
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
  // Some conservative filesystem fallbacks deliberately close the current
  // atomic take through the cancellation commit path before a required final
  // consistency traversal. This is not a user cancellation and must not be
  // described as one in diagnostics or the UI.
  bool automaticConsistencyContinuation = false;
  int processed = 0;
  int total = 0;
  // See ScanProgress::processedBaseline.  `processed` remains the work done
  // by this invocation so existing cancellation and throughput accounting do
  // not change; the baseline is the durable prefix available to a resumed
  // user operation.
  qint64 processedBaseline = 0;
  bool processedBaselineKnown = false;
  // Operation-level candidate-plan telemetry.  Simple callers may continue
  // reading `processed`/`total`; these fields are monotonic across bounded
  // durable takes and only claim an exact plan after discovery closes.
  qint64 discoveredCandidates = 0;
  qint64 plannedTotal = 0;
  qint64 remainingKnown = 0;
  qint64 elapsedMs = 0;
  qint64 estimatedRemainingMs = -1;
  bool plannedTotalFinal = false;
  bool etaStable = false;
  // See ScanProgress::candidatePlanCountSessionWide.  This marker prevents
  // the outer continuation loop from summing the same durable ledger count on
  // every bounded take.
  bool candidatePlanCountSessionWide = false;
  int candidatePlanGeneration = 0;
  // See ScanProgress::candidatePlanInvalidated.  The outer operation uses this
  // marker to retire its cached lower bound even when the durable generation
  // number itself is unchanged.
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
  // See ScanProgress::directoriesSnapshotAuthoritative.  A terminal result
  // without a durable snapshot must not reset the UI's last known frontier.
  bool directoriesSnapshotAuthoritative = false;
  quint64 durableBreakdownRevision = 0;
  // Committed, generation-scoped unique-membership progress. This is kept
  // separate from processed/validated event counters; an omitted snapshot is
  // not the same as an authoritative unknown-count snapshot.
  ScanUniqueCheckedSnapshot uniqueChecked;
  qint64 changedFilesProcessed = 0;
  qint64 changedFilesPending = 0;
  qint64 activeDirectoryIssues = -1;
  // Reserved for parity with ScanProgress when a terminal result is forwarded
  // through a rolling slot.  The controller still treats the terminal result
  // as authoritative only after its final durable snapshot.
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
  // Duration of the measured Head commit path covered by actual Prepared
  // metadata-validation or content-hash worker execution. Producer/FIFO,
  // scheduler-admission, native-admission, and writer waits are excluded.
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
  // Number of validated file results atomically published during this user operation.
  // This counts inserts/replacements, not the net number of rows currently in the index.
  qint64 committedFileResults = 0;
  // Internal continuation signal used by ScanWorker::run to drain bounded
  // durable-frontier takes without stopping at the 65,536-file backpressure
  // boundary or requiring another user scan.
  bool durableFrontierMorePending = false;
  QByteArray durableFrontierContinuationToken;
  // Internal continuation signal used by ScanWorker::run to drain bounded
  // journal pages without requiring another user scan.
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

  // Returns false once final publication owns the outcome. Callers must then
  // treat the operation as finishing, because its atomic commit can no longer
  // be cancelled without lying about the durable result.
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

  // Scope/data-epoch mutation and final publication are serialized by the
  // same state transition. If publication already owns the outcome, the epoch
  // is deliberately left unchanged.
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

  // Orderly application shutdown must not erase an explicit user cancellation
  // that already won the state transition. A running scan is still aborted.
  // CancelRequested and PartialCommitOwned have already published their stop
  // signal; CommitOwned and Finished must remain completely untouched.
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

  // A scan may finish normally while coverage remains incomplete because a
  // directory was durably rejected.  Preserve that outcome through the
  // lifetime guard instead of letting markFinished() relabel it Completed.
  void markPartialCoverage() noexcept
  {
    setTerminationReasonIfUnset(TerminationReason::PartialCoverage);
  }

  // A checkpoint barrier can stop a scan safely while preserving all already
  // committed rows. It is not an error and must not enter ScanControl's
  // cancellation state.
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
  // A bounded replay feeder may have several physical devices with durable
  // work remaining.  The scheduler credit is the number of additional
  // metadata tasks that can be queued for that device; inFlight is this
  // operation's already-admitted validation prefix.  The pure allocator below
  // uses these values to keep the global validation window work-conserving
  // without weakening any scheduler/device admission limit.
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
  // Hydrate a small prefix while the rest of the admitted validation window
  // remains available to workers. This changes only refill granularity, not
  // the reserved scratch capacity or scheduler admission limits.
  [[nodiscard]] static qsizetype boundedPreparedReplayRefillLimit(
    qsizetype batchLimit, qsizetype validationWindow, qsizetype metadataLimit) noexcept;
  [[nodiscard]] static bool isCloudPlaceholderPath(const QString& path);
  // A native content-read race is not automatically evidence that a storage
  // device is slow or unhealthy. This classifier is public only so the exact
  // permission/missing/placeholder boundary can be regression-tested without
  // manufacturing destructive device faults.
  [[nodiscard]] static bool
    nativeReadErrorCountsAsDeviceFailure(std::uint32_t nativeError) noexcept;
  [[nodiscard]] static RollingAdaptiveDecision evaluateRollingAdaptiveCommit(
    const RollingAdaptivePolicyState& state,
    const RollingAdaptiveCommitTelemetry& telemetry) noexcept;
  // WAL-per-row calibration is only representative after a real bounded
  // rolling commit.  Short startup/metadata-only commits retain the fixed
  // conservative fallback and must not poison the two-slot admission model.
  // The logical-full argument is a test-only contract for production-sized
  // fixtures whose physical lease is intentionally capped; production passes
  // false and therefore requires actual committed rows.
  [[nodiscard]] static bool isRepresentativeRollingWalSample(
    qint64 committedRows,
    qint64 reservedRows,
    bool logicalFullForTesting) noexcept;
  [[nodiscard]] static qint64 boundedRollingSlotTarget(
    qint64 desiredTargetCandidates, qint64 alreadyReservedCandidates) noexcept;
  // Returns the bounded per-slot replay scratch descriptor count.  Rolling
  // scans reserve scratch for both Head and Prepared, and retain enough
  // global descriptor headroom for each slot's validation tasks plus one
  // Prepared candidate admission.  Non-rolling callers retain the historical
  // single-slot calculation.
  [[nodiscard]] static std::size_t boundedRollingReplayScratchDescriptorCapacity(
    std::size_t schedulerDescriptorLimit,
    std::size_t maxInFlightTasks,
    bool rollingPipeline) noexcept;
  [[nodiscard]] static RollingRateWindowSnapshot calculateRollingRateWindow(
    const QVector<RollingRateWindowPoint>& samples) noexcept;
  // Completes an atomic partial merge left unfinished by an accepted user
  // cancellation before the UI reads cached results. Shutdown cancellation
  // stops recovery without exposing an unlabelled subset of the staged rows.
  [[nodiscard]] static PartialScanPersistenceResult recoverInterruptedPartialResults(
    const std::shared_ptr<DbWriteCoordinator>& writeCoordinator, const std::stop_token& stopToken);

  static ScanResult run(
    const ScanRequest& request,
    const std::function<void(const ScanProgress&)>& progressCallback,
    const std::shared_ptr<ScanControl>& scanControl);

private:
  friend class scan_internal::PipelineSlotRunner;

  // Lifetime is one user-visible ScanWorker::run operation.  Bounded durable
  // frontier takes are an implementation detail, so they must not repeatedly
  // reopen every authorized root, rescan the private-spool namespace, or reset
  // the scheduler's adaptive per-volume state between takes.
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
