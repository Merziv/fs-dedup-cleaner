#pragma once

#include "ScanTypes.h"

#include <QtCore/QByteArray>
#include <QtCore/QHash>
#include <QtCore/QSet>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QVector>
#include <QtSql/QSqlDatabase>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>

namespace dedup {

struct InspectedFile;

inline constexpr qint64 kMaximumPendingDiscoveryFiles = 65'536;
inline constexpr qint64 kMaximumSpooledDiscoveryFiles = 500'000;
inline constexpr qint64 kResumeSpooledDiscoveryFiles = 350'000;
inline constexpr qint64 kDiscoveryVolumeSoftLaneFiles = 8'192;
inline constexpr qint64 kDiscoveryVolumeSoftSpooledFiles = 128'000;
inline constexpr int kDiscoveryFileCommitBatchSize = 256;
inline constexpr int kDirectoryCompletionBatchSize = 256;
// The private spool is durable overflow, not a second active work queue.  Do
// not scan it after every 256-row operation: refill the active queue only
// once validators have drained it to this watermark.
inline constexpr qint64 kDiscoverySpoolPromotionLowWatermarkFiles = 2'048;
inline constexpr qint64 kDiscoverySpoolPromotionBatchSize = 4'096;
inline constexpr int kDiscoverySpoolDuplicateCleanupBatchSize = 4'096;
inline constexpr int kMaximumJournalPageRecords = 4'096;
inline constexpr int kMaximumCandidateMembershipCheckKeys =
  kMaximumJournalPageRecords * 2;
// Superseded discovery sessions are retired in the same bounded unit as the
// other durable queues.  Callers that issue IN (...) lists chunk below
// SQLITE_MAX_VARIABLE_NUMBER; WAL admission budgets still bound each commit.
inline constexpr int kMaximumSupersededSessionGcRows = 32'768;
// A superseded-frontier transaction is deliberately smaller than the global
// passive-checkpoint threshold.  The effective default cap is the observed
// WAL size plus this budget, clamped to kMaximumWalBytesBeforePassiveCheckpoint.
inline constexpr qint64 kSupersededSessionGcWalBudgetBytes = 16LL * 1024LL * 1024LL;
inline constexpr qint64 kWalCheckpointWarningBytes = 448LL * 1024LL * 1024LL;
inline constexpr qint64 kMaximumWalBytesBeforePassiveCheckpoint = 512LL * 1024LL * 1024LL;
// Adaptive rolling slots must be admitted against the next atomic Head
// publication, rather than checking the WAL only after it has grown. Until a
// representative p95 is available, assume substantial index write
// amplification for every published row.
inline constexpr qint64 kRollingWalMinimumGrowthBytes = 32LL * 1024LL * 1024LL;
inline constexpr qint64 kRollingWalFallbackBytesPerRow = 16LL * 1024LL;
inline constexpr qint64 kRollingCandidateFallbackBytes = 8LL * 1024LL;
// Candidate samples describe live Qt/C++ objects, not SQLite cells or b-tree
// pages. Charge four times the sampled descriptor size for persisted row,
// UTF-8/UTF-16 conversion, and index/page overhead before disk admission.
inline constexpr qint64 kRollingPersistedCandidateSafetyMultiplier = 4;
inline constexpr qint64 kRollingTwoSlotMemoryBudgetBytes = 128LL * 1024LL * 1024LL;
// A percentage reserve scales badly on multi-terabyte volumes and can make a
// healthy database unusable while tens of GiB remain free. Keep a fixed
// recovery margin and add the bounded growth estimate for the next batch.
inline constexpr qint64 kDatabaseFreeSpaceReserveBytes = 5LL * 1024LL * 1024LL * 1024LL;
// Old-scan-data cleanup only deletes rows and returns pages, so it must keep
// running below the scan reserve (otherwise the one task that frees space is
// blocked by the lack of it). It still stops above this smaller floor plus
// the bounded WAL growth of its next transaction.
inline constexpr qint64 kCleanupFreeSpaceFloorBytes = 512LL * 1024LL * 1024LL;
// User-configurable bounds for the database free-space reserve. The floor matches
// kCleanupFreeSpaceFloorBytes (0.5 GiB) so SQLite WAL/staging commits retain a safe
// minimum margin; the suggested slider spans 1–50 GiB while manual entry allows up
// to 1000 GiB.
inline constexpr qint64 kMinDatabaseFreeSpaceReserveBytes = kCleanupFreeSpaceFloorBytes;
inline constexpr qint64 kMaxDatabaseFreeSpaceReserveBytes =
  1000LL * 1024LL * 1024LL * 1024LL;
inline constexpr double kDatabaseFreeSpaceSliderMinGiB = 1.0;
inline constexpr double kDatabaseFreeSpaceSliderMaxGiB = 50.0;
// Idle cleanup may use a larger projected WAL allowance per transaction while
// the volume clears the cleanup floor plus this allowance. Charges are
// conservative upper bounds (observed WAL growth is far below them), and
// transactions still yield at the writer quantum.
inline constexpr qint64 kIdleCleanupWalBudgetBytes = 256LL * 1024LL * 1024LL;

enum class DiscoverySessionState : std::uint8_t
{
  BaselineDiscovery = 0,
  BaselineHashing = 1,
  JournalReconciliation = 2,
  DeltaApplying = 3,
  FallbackTraversal = 4,
  Complete = 5,
  Failed = 6
};

enum class DiscoveryCoverageState : std::uint8_t
{
  Partial = 0,
  Complete = 1
};

// Candidate-plan state is independent from the discovery session phase. A
// plan can be exact while already-enumerated file rows are still being
// validated; only the directory/journal frontier has to be closed before the
// target count is latched.
enum class DiscoveryCandidatePlanState : std::uint8_t
{
  Open = 0,
  Closed = 1,
  Partial = 2,
};

enum class DiscoveryDirectoryState : std::uint8_t
{
  Pending = 0,
  Leased = 1,
  Enumerated = 2,
  Completed = 3
};

enum class DiscoveryFileState : std::uint8_t
{
  Pending = 0,
  Leased = 1,
  Accepted = 2,
  Rejected = 3
};

enum class CloudWorkKind : std::uint8_t
{
  File = 0,
  Directory = 1
};

struct CloudPendingSummary
{
  qint64 files = 0;
  qint64 directories = 0;
  qint64 nextRetryMs = 0;
};

enum class DiscoveryChangeState : std::uint8_t
{
  Pending = 0,
  Applied = 1,
  Rejected = 2
};

enum class DirectoryIssueReasonCategory : std::uint8_t
{
  SafeReopenFailure = 0,
  IdentityChanged = 1,
  IncompleteTraversal = 2,
  Other = 3
};

// Structured provenance for a rejected directory.  The compact human-readable
// reason remains the primary UI text, while these fields let the issue dialog
// distinguish a missing path, access failure, identity replacement, and a
// native handle/metadata proof failure without parsing localized text.
struct DirectoryIssueFailureDetails
{
  int failureCode = -1;
  int failureOperation = -1;
  int nativeErrorDomain = 0;
  quint32 nativeError = 0;
  QString detail;
};

enum class DirectoryIssueResolution : std::uint8_t
{
  Active = 0,
  // Directories that no longer exist are dropped from the archive instead of
  // being recorded with a separate resolution.
  Resolved = 1,
};

// True when stored failure provenance proves the directory is absent beneath a
// live scope anchor.  See isAuthoritativeMissingComponent() in FileIdentity.h.
[[nodiscard]] bool isAuthoritativeMissingDirectoryFailure(
  const DirectoryIssueFailureDetails& details) noexcept;

struct DirectoryIssueRetryResult
{
  // Directories requeued for a fresh no-follow traversal.
  qint64 retried = 0;
  // Candidates that were not requeued (every outcome below except `retried`).
  qint64 skipped = 0;
  // Issues dropped (with the cached files beneath them) because the directory
  // no longer exists beneath a live, identity-matched scope root.
  qint64 missing = 0;
  // Requeued directories whose path now names a different folder; their
  // issues and cached files were dropped (also counted in `retried`).
  qint64 replaced = 0;
  // Issues closed because the frontier they referred to no longer exists
  // (the scope walk has already settled without them).
  qint64 superseded = 0;
  // Probes that still failed; the issue stays active and rotates to the back.
  qint64 failed = 0;
  // Orphaned issues whose directory exists and awaits the rebuilt walk.
  qint64 pending = 0;
  bool moreRemaining = false;
  QStringList circuitBrokenScopes;
  QStringList unavailableScopes;
  // Description of the most recent still-failing probe, if any.
  QString detail;
};

// True when a single-issue retry changed the issue (requeued or closed).
// Otherwise returns false and explains why the issue remains active.
[[nodiscard]] bool directoryIssueRetryHandled(
  const DirectoryIssueRetryResult& result, QString* errorMessage);

enum class DirectoryIssueProbeVerdict : std::uint8_t
{
  Exists,
  Missing,
  ScopeUnavailable,
  Failed,
  NotApplicable,
};

struct DirectoryIssueRecoveryCandidate
{
  qint64 issueId = 0;
  qint64 sessionId = 0;
  DirectoryIssueReasonCategory category = DirectoryIssueReasonCategory::Other;
  int scopeOrdinal = 0;
  QByteArray scopePathKey;
  QByteArray directoryPathKey;
  // Current authorized locator of the scope and its recorded root identity.
  QString scopeLocator;
  QByteArray rootFileId;
  QByteArray rootVolumeSerial;
  QByteArray rootVolumeKey;
  QString directoryLocator;
  // Path relative to the scope root; empty for the root itself.
  QString relativePath;
  // Terminal rejected frontier row for this path, or 0 for an orphaned issue.
  qint64 rejectedDirectoryId = 0;
  QByteArray expectedFileId;
};

struct DirectoryIssueProbeOutcome
{
  DirectoryIssueRecoveryCandidate candidate;
  DirectoryIssueProbeVerdict verdict = DirectoryIssueProbeVerdict::NotApplicable;
  QByteArray observedFileId;
  QString detail;
};

struct DirectoryIssueRecoveryFilter
{
  // Restrict to one issue (manual retry) or one scope locator (retry all).
  qint64 issueId = 0;
  QString scopeLocator;
};

// State for one recovery pass.  A pass visits every candidate at most once:
// each applied outcome stamps last_retry_ms with passStartMs and the loader
// only selects rows stamped before the pass began.  Scope roots are opened
// once per pass; an unreachable or replaced root excludes the whole scope so
// an offline volume is never read as deleted directories.
struct DirectoryIssueRecoveryPass
{
  struct ScopeState
  {
    QString locator;
    std::shared_ptr<InspectedFile> root;
    bool unavailable = false;
    bool circuitBroken = false;
    QHash<QString, int> identicalFailures;
  };

  qint64 passStartMs = 0;
  bool manualRetry = false;
  QHash<QByteArray, ScopeState> scopes;

  [[nodiscard]] QSet<QByteArray> excludedScopeKeys() const;
};

// Runs a closure on the serialized writer connection and blocks until it
// returns.  Production callers wrap DbWriteCoordinator::submit(...).get();
// tests call the closure directly on their connection.
using DirectoryIssueWriterRunner =
  std::function<void(const std::function<void(QSqlDatabase&)>&)>;

struct DirectoryIssueRecoveryBudget
{
  int batchRows = 64;
  int maximumBatches = std::numeric_limits<int>::max();
  qint64 maximumElapsedMs = std::numeric_limits<qint64>::max();
};

struct RollingSlotResourceAdmission
{
  qint64 targetCandidatesPerSlot = 0;
  qint64 currentWalBytes = 0;
  qint64 effectiveP95WalBytesPerRow = 0;
  qint64 predictedWalGrowthBytes = 0;
  qint64 predictedWalBytes = 0;
  // Disk admission is intentionally wider than the WAL-only guard.  Staging
  // covers both Head and Prepared slots, publication covers the next Head
  // merge, and main-database growth is their saturating sum.  The projected
  // storage high-water additionally includes the WAL allocation for both
  // slots; callers add any already-allocated WAL checkpoint allowance.
  qint64 predictedStagingGrowthBytes = 0;
  qint64 predictedPublicationGrowthBytes = 0;
  qint64 predictedMainDatabaseGrowthBytes = 0;
  qint64 twoSlotStorageGrowthBytes = 0;
  qint64 projectedStorageGrowthBytes = 0;
  qint64 effectiveP95CandidateBytes = 0;
  qint64 effectiveP95PersistedCandidateBytes = 0;
  qint64 twoSlotMemoryBytes = 0;
  bool usedFallbackWalEstimate = true;
  bool usedFallbackCandidateEstimate = true;
  bool fitsWalWithoutCheckpoint = false;
  bool fitsWalAfterCheckpoint = false;
  bool fitsMemoryBudget = false;
};

enum class RollingWalPreparationStatus : std::uint8_t
{
  Ready = 0,
  PinnedReader = 1,
  Failed = 2,
};

struct RollingWalPreparationResult
{
  RollingWalPreparationStatus status = RollingWalPreparationStatus::Failed;
  RollingSlotResourceAdmission admission;
  QString errorMessage;

  [[nodiscard]] bool ready() const noexcept
  {
    return status == RollingWalPreparationStatus::Ready;
  }
};

struct WalFileSizeResult
{
  bool known = false;
  qint64 bytes = 0;
  QString errorMessage;
};

struct DiscoveryScopeSeed
{
  int scopeKind = 0;
  int ordinal = 0;
  QString locator;
  QByteArray pathKey;
  QByteArray rootVolumeSerial;
  QByteArray rootFileId;
  QByteArray volumeKey;
  bool enabled = true;
  // Persisted as reserved zero identity blobs because the schema deliberately
  // has no separate locator-only column. Such exclusions are lexical policy,
  // never evidence of a target's physical identity.
  bool locatorOnly = false;
};

struct DiscoveryVolumeSeed
{
  QByteArray volumeKey;
  QByteArray volumeSerial;
  bool journalSupported = false;
  QByteArray journalId;
  qint64 baselineUsn = 0;
};

struct DiscoverySessionSeed
{
  QByteArray configurationDigest;
  int generation = 1;
  MediaMode mediaMode = MediaMode::Both;
  quint64 authorizationEpoch = 0;
  QVector<DiscoveryScopeSeed> scopes;
  QVector<DiscoveryVolumeSeed> volumes;
  // Cache retention only; these locators never seed discovery or authorization.
  QStringList retainedCacheScopes;
};

struct DiscoverySession
{
  qint64 id = 0;
  QByteArray configurationDigest;
  int generation = 0;
  DiscoverySessionState state = DiscoverySessionState::BaselineDiscovery;
  DiscoveryCoverageState coverage = DiscoveryCoverageState::Partial;
  MediaMode mediaMode = MediaMode::Both;
  quint64 authorizationEpoch = 0;
  qint64 discoveredCandidates = 0;
  DiscoveryCandidatePlanState candidatePlanState = DiscoveryCandidatePlanState::Open;
  bool candidateCountValid = true;
  // Counts current-generation membership paths that have reached a durable
  // validation boundary.  An invalidated count stays unknown because terminal
  // frontier rows may already have been pruned and cannot be reconstructed
  // without fabricating journal history.
  qint64 uniqueCheckedCount = 0;
  bool uniqueCheckedCountValid = false;
};

// The identity of the discovery plan that a caller is prepared to close.
// Callers pass this as an optional optimistic-concurrency fence so a delayed
// closure result cannot be applied to a newer authorization/configuration
// generation that happens to reuse the same session row.
struct DiscoveryCandidatePlanIdentity
{
  int generation = 0;
  quint64 authorizationEpoch = 0;
  QByteArray configurationDigest;
};

enum class DiscoveryConfigurationCompatibility : std::uint8_t
{
  NoSession = 0,
  ResumeCompatible = 1,
  CompleteCompatible = 2,
  RestartAffected = 3,
};

struct DiscoveryConfigurationStatus
{
  DiscoveryConfigurationCompatibility compatibility =
    DiscoveryConfigurationCompatibility::NoSession;
  std::optional<DiscoverySession> session;
};

struct DiscoveryDirectory
{
  qint64 id = 0;
  qint64 sessionId = 0;
  int scopeOrdinal = 0;
  int generation = 0;
  QString relativePath;
  QByteArray relativePathKey;
  QByteArray volumeKey;
  QByteArray directoryFileId;
  QByteArray leaseToken;
  // Times this row was rejected or requeued; bounds identity-replacement
  // retries so a directory that keeps being swapped cannot loop forever.
  int retryCount = 0;
  // Automatic re-walks already scheduled after this directory's native walk
  // failed.  Kept apart from retryCount, which every returned lease (pause,
  // cancel, crash recovery) also advances.
  int traversalRetryCount = 0;
  bool cloudBacked = false;
};

// A leased directory whose path now names a different physical directory is
// requeued under the new identity at most this many times before the change
// is archived as an IdentityChanged issue.
inline constexpr int kMaximumDirectoryReplacementRequeues = 4;

// A directory whose native walk fails is re-walked automatically at most this
// many times; its next lease re-proves it, so a directory that has since been
// deleted is dropped silently.  Only a directory that still exists and still
// fails after the last retry is archived as an IncompleteTraversal issue.
inline constexpr int kMaximumDirectoryTraversalRetries = 3;

// Inline so schema maintenance can use these texts without linking the
// durable scan state implementation (helpers compile DatabaseSchema alone).
//
// Prefix of a frontier row's error once its enumeration ended partially.
[[nodiscard]] inline const QString& terminalPartialEnumerationPrefix()
{
  static const QString prefix = QStringLiteral("Terminal partial enumeration: ");
  return prefix;
}
// Internal frontier marker for a failed walk awaiting its automatic retry.  It
// is non-empty so the row keeps the candidate plan open and blocks session
// completion, and it is never archived as a directory issue.
[[nodiscard]] inline const QString& directoryTraversalRetryPendingMarker()
{
  static const QString marker = QStringLiteral("Traversal retry pending");
  return marker;
}

// How a leased directory's enumeration ended.
enum class DirectoryEnumerationOutcome : std::uint8_t
{
  Complete,
  // The walk finished but at least one child entry lacked a canonical path key
  // or durable physical identity.  Deterministic, so it is archived directly.
  InvalidEntries,
  // The native walk of the directory itself failed.  Retried automatically up
  // to kMaximumDirectoryTraversalRetries times before it is archived.
  TraversalFailed,
};

struct DirectoryEnumerationFinishResult
{
  // Clean terminal directories from the owning committed completion drain.
  QVector<qint64> completedDirectoryIds;
  // The failed walk was queued for another attempt instead of being archived.
  bool traversalRetryScheduled = false;
  // The retry had no dependent work to wait for, so the completion drain in
  // the same transaction already returned the row to Pending.
  bool requeuedImmediately = false;
  // 1-based attempt number of the scheduled retry.
  int traversalRetryAttempt = 0;
  bool issueRecorded = false;
};

struct DiscoveryChildDirectory
{
  QString relativePath;
  QByteArray relativePathKey;
  QByteArray volumeKey;
  QByteArray directoryFileId;
  bool cloudBacked = false;
};

struct DiscoveryFileCandidate
{
  qint64 id = 0;
  qint64 sessionId = 0;
  qint64 directoryId = 0;
  // These bindings are selected with the fair lease.  Consumers must not
  // re-query the directory table once per candidate merely to reconstruct
  // authorization and scheduler context.
  int scopeOrdinal = -1;
  QByteArray volumeKey;
  QString relativePath;
  QByteArray pathKey;
  QByteArray volumeSerial;
  QByteArray fileId;
  QByteArray parentVolumeSerial;
  QByteArray parentFileId;
  MediaType mediaType = MediaType::Photo;
  qint64 sizeBytes = 0;
  qint64 createdMs = 0;
  qint64 modifiedMs = 0;
  qint64 accessedMs = 0;
  quint32 attributes = 0;
  quint32 reparseTag = 0;
  bool cloudBacked = false;
  // Advisory validation hints captured inside the same transaction as the
  // lease.  A zero checked generation is a valid "not yet checked" marker,
  // so callers must use the validity flags rather than treating zero as a
  // missing membership row.  Writers remain authoritative and must still
  // verify the current membership row before publishing a result.
  int checkedGenerationAtLease = 0;
  bool checkedGenerationAtLeaseKnown = false;
  bool membershipPresentAtLease = false;
};

struct DiscoveryProgress
{
  qint64 directoriesCompleted = 0;
  qint64 directoriesPending = 0;
  qint64 directoriesRejected = 0;
  qint64 directoriesDeferred = 0;
  qint64 filesProcessed = 0;
  qint64 filesPending = 0;
  qint64 filesDeferred = 0;
  qint64 changedFilesProcessed = 0;
  qint64 changedFilesPending = 0;
  qint64 changedFilesDeferred = 0;
  // This is deliberately separate from filesProcessed/changedFilesProcessed:
  // those fields describe frontier rows and journal events, respectively,
  // while this value is one durable membership path per generation.
  qint64 uniqueCheckedCount = 0;
  bool uniqueCheckedCountValid = false;
  // Aggregate active issue count for the authoritative session.  The nested
  // scope/volume values remain available for the detailed breakdown, while
  // this value lets live status surfaces update without loading a sorted page.
  // -1 means the aggregate could not be obtained.  A failed progress query
  // must not be mistaken for a successful zero and erase the last known live
  // Scan Issues badge count.
  qint64 activeIssues = -1;
  // Session-wide candidate-plan telemetry. The membership ledger makes this
  // count stable across active/spool promotion and completed-frontier pruning.
  qint64 discoveredCandidates = 0;
  DiscoveryCandidatePlanState candidatePlanState = DiscoveryCandidatePlanState::Open;
  bool discoveredCandidatesExact = false;
  bool candidateCountValid = false;
  // Set only by the closure fence when the plan is still open solely because
  // already-enumerated directories await their automatic traversal retry.
  // The count is then a near-complete estimate suitable for an approximate
  // remaining-work display, but never for exact completion semantics.
  bool candidatePlanProvisional = false;
  // A closure response for an obsolete generation/authorization contract is
  // not an empty current plan and must never replace accepted telemetry.
  bool candidatePlanIdentityStale = false;
  DiscoveryCoverageState coverage = DiscoveryCoverageState::Partial;
  struct Scope
  {
    int ordinal = 0;
    QString locator;
    QByteArray volumeKey;
    bool enabled = false;
    bool journalSupported = false;
    int volumeState = 0;
    qint64 directoriesCompleted = 0;
    qint64 directoriesPending = 0;
    qint64 directoriesRejected = 0;
    qint64 directoriesDeferred = 0;
    qint64 filesPending = 0;
    qint64 filesDeferred = 0;
    qint64 activeIssues = 0;
    bool volumeDeferred = false;
    QString deferralReason;
  };
  struct Volume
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
    qint64 directoriesDeferred = 0;
    qint64 activeIssues = 0;
    qint64 changesProcessed = 0;
    qint64 changesPending = 0;
    qint64 changesDeferred = 0;
    qint64 filesProcessed = 0;
    qint64 filesPending = 0;
    qint64 filesDeferred = 0;
    bool deferred = false;
    QString deferralReason;
    qint64 deferredMs = 0;
    qint64 metadataP95Ms = 0;
    double metadataThroughputPerSecond = 0.0;
    int deferralRetryCount = 0;
  };
  QVector<Scope> scopes;
  QVector<Volume> volumes;
};

// The bounded in-memory admission queue is represented by durable file rows
// in Pending or Leased state.  Private spool rows are deliberately excluded:
// they are overflow storage and must not prevent another healthy volume from
// continuing directory discovery.  Deferred volumes are likewise excluded
// because their retained work is not admissible until the user retries them.
struct DiscoveryActiveCandidateCounts
{
  qint64 pending = 0;
  qint64 leased = 0;

  [[nodiscard]] qint64 total() const noexcept
  {
    return pending > std::numeric_limits<qint64>::max() - leased
             ? std::numeric_limits<qint64>::max()
             : pending + leased;
  }
};

// Current, bounded proof used when deciding whether a rolling Head has work
// beyond its sealed lease prefix. Active counters include the rows owned by
// that Head; private spool rows are tracked separately because they are not
// part of the active queue counters.
struct DiscoverySuccessorWork
{
  qint64 activePending = 0;
  qint64 activeLeased = 0;
  bool privateSpool = false;

  [[nodiscard]] qint64 activeTotal() const noexcept
  {
    return activePending > std::numeric_limits<qint64>::max() - activeLeased
             ? std::numeric_limits<qint64>::max()
             : activePending + activeLeased;
  }

  [[nodiscard]] bool hasWorkBeyondSealedHead(const qint64 sealedHeadLeasedRows) const noexcept
  {
    const qint64 excluded = sealedHeadLeasedRows > 0 ? sealedHeadLeasedRows : 0;
    // Pending rows are never owned by the sealed Head. Only leased rows need
    // the prefix subtraction; this also avoids treating unrelated pending
    // rows as part of an invalid synthetic Head lease in tests.
    return privateSpool || activePending > 0 || activeLeased > excluded;
  }
};

// A constant-cost terminal-boundary probe. Each member is populated through
// an indexed EXISTS query so deciding whether a rolling slot must continue
// never scans or recounts the complete discovery frontier.
struct DiscoveryOutstandingWork
{
  bool directories = false;
  bool completionQueue = false;
  bool files = false;
  bool privateSpool = false;
  bool changes = false;

  [[nodiscard]] bool any() const noexcept
  {
    return directories || completionQueue || files || privateSpool || changes;
  }
};

struct DiscoveryVolumeDeferral
{
  qint64 sessionId = 0;
  QByteArray volumeKey;
  QString reason;
  qint64 deferredMs = 0;
  qint64 updatedMs = 0;
  qint64 metadataP95Ms = 0;
  double metadataThroughputPerSecond = 0.0;
  int retryCount = 0;
};

struct ExcludedWorkRepairResult
{
  qint64 rowsRetired = 0;
  bool moreRemaining = false;
};

// Repair must be selected from the durable session that matches the current
// scan contract.  The directory-issue page has its own session cursor and is
// not an authority for excluded-work repair.  A result with NotApplicable is
// a normal, safe outcome when the current configuration has no durable
// session; Ambiguous is deliberately fail-closed and requires the caller to
// surface an explicit recovery decision.
enum class ExcludedWorkRepairSessionStatus : std::uint8_t
{
  NotApplicable = 0,
  Ready = 1,
  Ambiguous = 2,
  Error = 3,
};

struct ExcludedWorkRepairSessionResolution
{
  ExcludedWorkRepairSessionStatus status =
    ExcludedWorkRepairSessionStatus::NotApplicable;
  std::optional<DiscoverySession> session;
  QString detail;

  [[nodiscard]] bool ready() const noexcept
  {
    return status == ExcludedWorkRepairSessionStatus::Ready && session.has_value();
  }
};

// A superseded session keeps its compact identity/coverage row as provenance,
// while its restartable frontier is retired in bounded, resumable pages.  The
// cursor is persisted independently in scan_discovery_gc_cursor. Partial
// sessions transition to state 6; completed sessions retain state 5/coverage
// so published provenance remains readable. Neither state is treated as a
// current resumable session. Canonical files and issue history are deliberately
// not part of this result or operation. Historical issues retain their own
// evidence and do not keep a superseded frontier alive; active leases do.
struct SupersededSessionGcResult
{
  qint64 currentSessionId = 0;
  qint64 sessionId = 0;
  qint64 rowsRemoved = 0;
  qint64 rowsExamined = 0;
  // Admission diagnostics; row classes count only file and spool deletions.
  qint64 projectedWalGrowthBytes = 0;
  qint64 compactRowsRemoved = 0;
  qint64 conservativeRowsRemoved = 0;
  qint64 elapsedMs = 0;
  bool yieldedByTime = false;
  bool reachedRowLimit = false;
  qint64 sessionsRetired = 0;
  qint64 sessionsCleared = 0;
  qint64 cursor = 0;
  int phase = 0;
  bool moreRemaining = false;
  bool blockedByLease = false;
  bool blockedByUnresolvedIssues = false;
  bool blockedByWal = false;
  bool blockedByDependencies = false;
  // A bounded metadata/eligibility sweep has not reached its end. Call again
  // before interpreting a blocker as applying to every remaining session.
  bool auditMoreRemaining = false;
};

// Operation-local position in bounded session metadata sweeps. Deletion
// cursors remain durable in SQLite; resetting this object only repeats safe
// eligibility/audit probes. Retain it across maintenance slices and reset it
// when switching database identity or data epoch.
struct SupersededSessionGcContinuation
{
  qint64 currentSessionId = 0;
  qint64 afterSessionId = 0;
  qint64 auditAfterSessionId = 0;
  qint64 retirementAfterSessionId = 0;
  bool auditComplete = false;
  bool retirementComplete = false;
  bool sawBlockedByLease = false;
  bool sawBlockedByUnresolvedIssues = false;
  bool sawBlockedByDependencies = false;
  qint64 completedSessionId = 0;
  qint64 completedDirectoryCursor = 0;
  int completedPhase = 0;
  bool completedDirectorySweepProgress = false;
  QByteArray completedChangeVolumeCursor;
  bool completedChangeAuditComplete = false;
};

inline constexpr int kMaximumStorageRetentionSessions = 16;

enum class StorageRetentionReason : std::uint8_t
{
  CleanupPending = 0,
  CurrentScan = 1,
  ActiveLease = 2,
  ScanIssues = 3,
  CompletionPending = 4,
  RecoveryState = 5,
  InspectionIncomplete = 6,
};

struct StorageRetainedSession
{
  qint64 sessionId = 0;
  qint64 createdMs = 0;
  QStringList scopes;
  bool moreScopes = false;
  StorageRetentionReason reason = StorageRetentionReason::InspectionIncomplete;
};

struct StorageRetentionPage
{
  bool available = false;
  bool moreAvailable = false;
  qint64 beforeSessionId = 0;
  qint64 nextBeforeSessionId = 0;
  qint64 measuredAtMs = 0;
  QVector<StorageRetainedSession> sessions;
  QString errorMessage;
};

// One last bounded maintenance attempt before a scan pauses for disk pressure.
// It is intentionally safe-boundary only: the caller must not hold a database
// transaction or any discovery leases while this runs.
struct RollingStoragePressureReliefResult
{
  RollingWalPreparationStatus status = RollingWalPreparationStatus::Failed;
  bool checkpointCompleted = false;
  bool incrementalVacuumAttempted = false;
  qint64 incrementalVacuumPagesRequested = 0;
  qint64 incrementalVacuumPagesReclaimed = 0;
  qint64 incrementalVacuumBytesReclaimed = 0;
  SupersededSessionGcResult sessionGc;
  QString errorMessage;

  [[nodiscard]] bool ready() const noexcept
  {
    return status == RollingWalPreparationStatus::Ready;
  }
};

// Operation-local pruning position. Resetting it repeats only idempotent
// eligibility checks; directories and membership remain durable.
struct SuccessfulFilePruneCursor
{
  qint64 afterDirectoryId = 0;
  qint64 directoryId = 0;
  qint64 afterFileId = 0;
  bool complete = false;
};

struct SuccessfulFilePrunePageResult
{
  qint64 directoriesExamined = 0;
  qint64 filesExamined = 0;
  qint64 rowsRemoved = 0;
  bool moreRemaining = false;
  bool blockedByWal = false;
  bool eligible = true;
};

struct DirectoryCompletionDrainResult
{
  // Provisional until the enclosing transaction commits.
  QVector<qint64> completedDirectoryIds;
  qint64 queueRowsProcessed = 0;
  qint64 directoriesCompleted = 0;
  qint64 directoriesRepaired = 0;
  // Failed walks whose dependent work settled in this drain and that were
  // returned to Pending for their automatic retry.  They are neither
  // completed nor rejected.
  qint64 directoriesRequeuedForTraversalRetry = 0;
  bool moreRemaining = false;
  // Terminal directory transitions are grouped while the bounded completion
  // page is still materialized.  The maps are deltas for this drain, not
  // cumulative progress queries; a missing scope has a zero delta.  A row
  // carrying a partial-attention error is terminal but is reported as
  // rejected so callers can update the per-scope breakdown without scanning
  // the whole frontier.
  QHash<int, qint64> directoriesCompletedByScope;
  QHash<int, qint64> directoriesRejectedByScope;
};

struct CandidateMembershipCheckDelta
{
  qint64 newlyChecked = 0;
  qint64 uniqueCheckedCount = 0;
  bool uniqueCheckedCountValid = false;
};

struct CompactMembershipKeyParts final
{
  QString dirKey;
  QByteArray leafHash;
};

struct CompactMembershipScopeRange final
{
  QString exactDirKey;
  QString subRangeStart;
  QString subRangeEnd;
};

struct DiscoveryChange
{
  QByteArray volumeKey;
  qint64 usn = 0;
  qint64 reasonMask = 0;
  QByteArray fileId;
  QByteArray parentFileId;
  QByteArray oldPathKey;
  QByteArray newPathKey;
  int changeKind = 0;
};

// A durable queue descriptor keeps the queue row identity alongside the
// immutable journal payload.  It is intentionally distinct from
// DiscoveryChange, whose value type is also used for insertion and therefore
// must not acquire a synthetic database ID or mutable queue state.
struct JournalChangeDescriptor
{
  qint64 id = 0;
  DiscoveryChange change;
  DiscoveryChangeState state = DiscoveryChangeState::Pending;
};

// Journal materialization is deliberately separate from scan_change_queue's
// applied/rejected state.  A row can own a plan obligation before its cache
// publication and applied cursor are committed; conflating those states would
// let an early candidate-plan closure skip cache work after a crash.
enum class JournalMaterializationOperation : std::uint8_t
{
  Irrelevant = 0,
  Add = 1,
  Remove = 2,
  Modify = 3,
  Rename = 4,
};

enum class JournalMaterializationDisposition : std::uint8_t
{
  OwnedValidation = 0,
  DeferredNextGeneration = 1,
  Conflict = 2,
  Ignored = 3,
};

// Candidate IDs are allocated by independent durable tables.  In particular,
// scan_discovery_files and scan_discovery_journal_candidates can both contain
// the same numeric ID, so an OwnedValidation reference must carry its table
// kind instead of relying on an ambiguous integer namespace.  Zero is the
// default representation for normal discovery-file rows.
enum class JournalMaterializationCandidateKind : std::uint8_t
{
  NormalDiscoveryFile = 0,
  JournalCandidateLane = 1,
};

// A directoryless journal candidate is a durable validation obligation for a
// journal successor.  It deliberately does not stand in for a normal
// scan_discovery_files row: there is no synthetic directory and no cache
// publication here.  The immutable admission run identifies the operation
// that created the row; leaseRunId/leaseToken identify its current worker and
// are replaced when a pending row is adopted after recovery.
enum class JournalCandidateState : std::uint8_t
{
  Pending = 0,
  Leased = 1,
  Accepted = 2,
  Rejected = 3,
};

struct JournalCandidateRecord
{
  qint64 id = 0;
  qint64 sessionId = 0;
  int generation = 0;
  int scopeOrdinal = -1;
  QByteArray volumeKey;
  QString path;
  QByteArray pathKey;
  QString relativePath;
  QByteArray volumeSerial;
  QByteArray fileId;
  QByteArray parentVolumeSerial;
  QByteArray parentFileId;
  MediaType mediaType = MediaType::Photo;
  qint64 sizeBytes = 0;
  qint64 fileCreatedMs = 0;
  qint64 fileModifiedMs = 0;
  qint64 fileAccessedMs = 0;
  quint32 attributes = 0;
  qint64 sourceUsn = 0;
  JournalMaterializationOperation operation = JournalMaterializationOperation::Irrelevant;
  qint64 admissionScanRunId = 0;
  QString operationId;
  JournalCandidateState state = JournalCandidateState::Pending;
  qint64 leaseRunId = 0;
  QByteArray leaseToken;
  QString error;
  // Advisory validation hints captured inside the same transaction as the
  // lease.  A zero checked generation is a valid "not yet checked" marker;
  // membershipPresentAtLease distinguishes that marker from a missing row.
  int checkedGenerationAtLease = 0;
  bool checkedGenerationAtLeaseKnown = false;
  bool membershipPresentAtLease = false;
};

enum class JournalCandidateAdmissionOutcome : std::uint8_t
{
  Admitted = 0,
  IdempotentReplay = 1,
  Conflict = 2,
};

struct JournalCandidateAdmissionResult
{
  QVector<qint64> admittedIds;
  QVector<QByteArray> conflictingPathKeys;
  qint64 insertedCount = 0;
  JournalCandidateAdmissionOutcome outcome = JournalCandidateAdmissionOutcome::Admitted;
  bool idempotentReplay = false;
};

struct JournalCandidateLeaseResult
{
  QVector<JournalCandidateRecord> candidates;
  bool morePending = false;
};

struct JournalCandidateFinishResult
{
  qint64 acceptedCount = 0;
  qint64 rejectedCount = 0;
  CandidateMembershipCheckDelta membershipCheck;
};

struct JournalCandidateReturnResult
{
  qint64 returnedCount = 0;
  bool moreLeased = false;
};

struct JournalStageRunMarker
{
  qint64 scanRunId = 0;
  qint64 sessionId = 0;
  int generation = 0;
  qint64 leaseRunId = 0;
  QByteArray leaseToken;
};

// A Prepared stage run owns ordinary discovery-file leases until its staged
// rows have either crossed the canonical publication boundary or have been
// discarded and returned.  The marker is deliberately independent of
// scan_runs: deleteStagedRunBatch() must not make a crash-time ownership
// record disappear before the exact file leases are settled.
struct PreparedStageRunMarker
{
  qint64 scanRunId = 0;
  qint64 sessionId = 0;
  int generation = 0;
  qint64 leaseRunId = 0;
  QByteArray leaseToken;
  QVector<qint64> leasedFileIds;
};

// Optional typed owner supplied by the Prepared lease path.  The owner is
// stable for the slot/run and is intentionally separate from scan_discovery_
// files, whose state=1 rows have no lease-token columns.  The exact
// selected file IDs are recorded by leaseFileCandidates() in the same SQL
// transaction as its state=0 -> state=1 transition.
struct PreparedStageRunMarkerOwner
{
  qint64 scanRunId = 0;
  qint64 sessionId = 0;
  int generation = 0;
  qint64 leaseRunId = 0;
  QByteArray leaseToken;
};

// Immutable identity and J1 fence for one discovery session/volume.  The
// applied journal cursor in scan_discovery_volumes is intentionally not
// changed by the materialization APIs below.
struct JournalMaterializationWitness
{
  qint64 sessionId = 0;
  QByteArray volumeKey;
  int generation = 0;
  quint64 authorizationEpoch = 0;
  QByteArray configurationDigest;
  QByteArray volumeSerial;
  QByteArray journalId;
  qint64 fixedFenceUsn = 0;
  // The applied cursor captured when this immutable witness was reserved.
  // -1 (the column default) means no applied cursor was captured, so the
  // witness carries no proof prefix and is never eligible to close an exact
  // plan.
  qint64 initialCursorUsn = -1;
  qint64 materializedCursorUsn = 0;
  // This is a monotonic proof bit.  A fresh witness starts true because it
  // owns an empty obligation prefix; any deferred/conflicting obligation or
  // newly queued change in the materialized prefix clears it permanently.
  bool allObligationsOwned = false;
};

// Optional compare-and-reserve guard for the asynchronous J1 capture.  The
// volume snapshot is checked inside the same writer transaction as witness
// creation so a scope restart cannot race a native endpoint query and leave a
// witness attached to an ABA-equivalent volume state.
struct JournalMaterializationReservationFence
{
  int state = 0;
  qint64 cursorUsn = 0;
  qint64 fenceUsn = 0;
  bool requireTraversalDrained = false;
};

struct JournalMaterializationDispositionRecord
{
  qint64 queueId = 0;
  qint64 usn = 0;
  QByteArray pathKey;
  // Exact immutable queue payload copied by the resolver.  Empty means that
  // side of the journal event had no path key (NULL and X'' are equivalent
  // at the path-key semantic layer).
  QByteArray oldPathKey;
  QByteArray newPathKey;
  JournalMaterializationOperation operation = JournalMaterializationOperation::Irrelevant;
  JournalMaterializationDisposition disposition = JournalMaterializationDisposition::Ignored;
  // OwnedValidation requires a durable candidate row in the table selected by
  // candidateKind.  Existing rows and callers default to the normal
  // scan_discovery_files table.  DeferredNextGeneration and Conflict use this
  // as an optional diagnostic/obligation identity and may leave it zero; the
  // kind is not meaningful for those dispositions.
  JournalMaterializationCandidateKind candidateKind =
    JournalMaterializationCandidateKind::NormalDiscoveryFile;
  qint64 candidateId = 0;
  QString obligation;
};

struct JournalMaterializationPageResult
{
  JournalMaterializationWitness witness;
  qint64 queueRowsOwned = 0;
  qint64 dispositionsInserted = 0;
  bool cursorAdvanced = false;
  bool idempotentReplay = false;
};

struct JournalMaterializationPruneResult
{
  qint64 rowsPruned = 0;
  bool moreRemaining = false;
};

// A journal page changes queue rows to an applied/rejected terminal state
// before advancing the durable cursor.  Retention is intentionally separate
// from commitJournalPage so callers can prune in a short follow-up write after
// the canonical checkpoint transaction has committed.
struct JournalQueuePruneResult
{
  qint64 rowsPruned = 0;
  bool moreRemaining = false;
};

// Changed cache rows discovered by idle verification are intentionally kept
// outside the directory frontier until a foreground scan can reauthorize the
// exact locator. State 0 is pending, state 1 is a bounded scan-owned lease,
// and state 2 is a completed rejection retained for Cache health diagnostics.
struct CacheValidationRequeueItem
{
  QByteArray pathKey;
  QString path;
  int reason = 0;
  int attemptCount = 0;
};

class DurableScanState final
{
public:
  // Recovery is idempotent. It is run before actions are enabled and returns
  // abandoned directory/file leases to pending without advancing coverage.
  [[nodiscard]] static bool
    recoverInterruptedWork(QSqlDatabase& database, QString* errorMessage = nullptr);

  [[nodiscard]] static std::optional<DiscoverySession> findCompatibleSession(
    const QSqlDatabase& database,
    const QByteArray& configurationDigest,
    QString* errorMessage = nullptr);

  // The new operation must already own the writer after startup recovery and
  // scope authorization. Transfer only the newest compatible identity and its
  // matching journal witnesses; old asynchronous owners remain fenced out.
  [[nodiscard]] static bool rebindCompatibleSessionAuthorization(
    QSqlDatabase& database,
    const DiscoverySession& expectedSession,
    quint64 authorizationEpoch,
    QString* errorMessage = nullptr);

  // Resolve the one authoritative durable session for excluded-work repair.
  // Unlike findCompatibleSession(), this detects ties at the newest
  // generation instead of choosing one by id.  No matching session is a
  // successful NotApplicable result; SQL/validation failures return nullopt
  // and populate errorMessage.
  [[nodiscard]] static std::optional<ExcludedWorkRepairSessionResolution>
    resolveExcludedWorkRepairSession(
      const QSqlDatabase& database,
      const QByteArray& configurationDigest,
      QString* errorMessage = nullptr);

  [[nodiscard]] static std::optional<DiscoverySession>
    latestSession(const QSqlDatabase& database, QString* errorMessage = nullptr);

  // Read-only, bounded metadata inspection. Cleared session summaries are
  // skipped; a partial issue check is never reported as cleanup eligibility.
  [[nodiscard]] static std::optional<StorageRetentionPage> inspectStorageRetention(
    QSqlDatabase& database, qint64 beforeSessionId = 0,
    int maximumSessions = kMaximumStorageRetentionSessions,
    QString* errorMessage = nullptr);

  // Retire every older partial/fallback session around currentSessionId and
  // remove only its durable discovery frontier in bounded pages.  A session
  // with a live directory/file/volume lease is left resumable until the lease
  // is cleared.  Progress is committed with the retired row's cursor marker,
  // so closing/reopening the database resumes from the last committed page.
  // Passing zero selects the newest non-failed session.  The current session,
  // canonical files, unresolved directory issues, and Trash journal state are
  // never deleted or rewritten.  maximumWalBytes=0 uses the default cap when
  // a file-backed WAL size is observable; in-memory databases skip that cap.
  [[nodiscard]] static std::optional<SupersededSessionGcResult>
    retireSupersededSessions(
      QSqlDatabase& database,
      qint64 currentSessionId = 0,
      int maximumRows = kMaximumSupersededSessionGcRows,
      QString* errorMessage = nullptr,
      qint64 maximumWalBytes = 0,
      SupersededSessionGcContinuation* continuation = nullptr,
      qint64 walGrowthBudgetBytes = kSupersededSessionGcWalBudgetBytes);

  // Reads the authoritative mutable state for an already-established session.
  // In-process scan continuations deliberately retain expensive startup work,
  // but must not retain a stale phase or journal-coverage decision across a
  // durable commit.
  [[nodiscard]] static std::optional<DiscoverySession> sessionById(
    const QSqlDatabase& database, qint64 sessionId, QString* errorMessage = nullptr);

  // The digest format is shared by startup/controller compatibility checks and
  // ScanWorker session creation. Scope order must match authorization order:
  // included roots first, then exclusions.
  [[nodiscard]] static QByteArray configurationDigest(
    MediaMode mediaMode, const QVector<DiscoveryScopeSeed>& scopes);

  // Read-only classification of the currently authorized configuration
  // against durable discovery state. Included-root additions/removals are
  // resumable; changed root identities and unsupported configuration
  // transitions require affected-work restart.
  [[nodiscard]] static std::optional<DiscoveryConfigurationStatus> classifyConfiguration(
    const QSqlDatabase& database,
    const DiscoverySessionSeed& desired,
    QString* errorMessage = nullptr);

  // Reuses the latest session when the media mode is unchanged, remapping
  // scope ordinals and invalidating only added, removed, or identity-replaced
  // roots and exclusions.  With a locator-only exclusion on either side only
  // an exclusion add strictly inside an included root on an unfinished drive
  // (including one that swallows narrower child exclusions), on an unfinished
  // non-journal session, is reconciled.  `handled` is false when a new
  // baseline is still required for a transition this primitive cannot
  // reconcile.  Large exclusion retirements commit in bounded pages of at most
  // `retirePageRows` rows and stop cleanly between pages when `cancelled`
  // returns true (returning `std::nullopt` with `*handled = true` and an empty
  // `errorMessage`).
  [[nodiscard]] static std::optional<DiscoverySession> reconcileIncludedScopes(
    QSqlDatabase& database,
    const DiscoverySessionSeed& seed,
    bool* handled,
    bool* changed = nullptr,
    QString* errorMessage = nullptr,
    const std::function<bool()>& cancelled = {},
    int retirePageRows = 4'096);

  // Retires stale work that is exactly at or below any enabled exclusion in
  // the latest compatible discovery session. Each call changes at most
  // maximumRows frontier/candidate/spool/cache rows, is safe to repeat after a
  // crash, and deliberately preserves scan_directory_issues as history.
  [[nodiscard]] static std::optional<ExcludedWorkRepairResult> repairExcludedWork(
    QSqlDatabase& database,
    qint64 sessionId,
    int maximumRows,
    QString* errorMessage = nullptr);

  // Contract-bound overload used by scan-start coordination.  The session
  // must still be the authoritative session for expectedConfigurationDigest
  // at the time of the atomic repair transaction.
  [[nodiscard]] static std::optional<ExcludedWorkRepairResult> repairExcludedWork(
    QSqlDatabase& database,
    qint64 sessionId,
    const QByteArray& expectedConfigurationDigest,
    int maximumRows,
    QString* errorMessage = nullptr);

  [[nodiscard]] static std::optional<DiscoverySession> createBaselineSession(
    QSqlDatabase& database,
    const DiscoverySessionSeed& seed,
    QString* errorMessage = nullptr);

  // Starts a journal-only successor for a completed snapshot, including a
  // snapshot whose count was invalidated. The old
  // session and its membership ledger remain immutable;
  // only its bounded scope/volume contract and journal checkpoints are copied
  // into a new generation.  The caller owns admission of the subsequent
  // journal page and must update its operation descriptor to the returned id.
  // When supplied, capturedVolumeFences contains the caller's immutable J1
  // boundary by durable volume key. Those fences are validated and installed
  // atomically with the copied successor contract; omitted entries retain the
  // copied checkpoint for compatibility with older callers.
  [[nodiscard]] static std::optional<DiscoverySession> createJournalSuccessorSession(
    QSqlDatabase& database,
    qint64 completedSessionId,
    const QByteArray& expectedConfigurationDigest,
    QString* errorMessage = nullptr,
    const QHash<QByteArray, qint64>& capturedVolumeFences = {});

  // Cloud attempts are sparse per-item records. A postponed job remains
  // Pending and retains its committed children; only its scheduling changes.
  [[nodiscard]] static bool beginCloudAttempt(
    QSqlDatabase& database, CloudWorkKind kind, qint64 sessionId, qint64 workId,
    const QByteArray& attemptToken, QString* errorMessage = nullptr);
  [[nodiscard]] static std::optional<bool> cloudAttemptIsCurrent(
    const QSqlDatabase& database, CloudWorkKind kind, qint64 sessionId, qint64 workId,
    const QByteArray& attemptToken, QString* errorMessage = nullptr);
  [[nodiscard]] static bool postponeCloudAttempt(
    QSqlDatabase& database, CloudWorkKind kind, qint64 sessionId, qint64 workId,
    const QByteArray& attemptToken, const QString& reason,
    QString* errorMessage = nullptr, qint64 timestampMs = 0,
    bool rediscoveryRequired = false);
  [[nodiscard]] static bool finishCloudAttempt(
    QSqlDatabase& database, CloudWorkKind kind, qint64 sessionId, qint64 workId,
    const QByteArray& attemptToken, QString* errorMessage = nullptr);
  [[nodiscard]] static std::optional<CloudPendingSummary> cloudPendingSummary(
    const QSqlDatabase& database, qint64 sessionId, QString* errorMessage = nullptr);

  [[nodiscard]] static std::optional<DiscoveryDirectory> leaseNextDirectory(
    QSqlDatabase& database,
    qint64 sessionId,
    const QByteArray& leaseToken,
    QString* errorMessage = nullptr,
    bool* activeCandidateCapacityReached = nullptr,
    bool allowPrefetchBeyondActiveCapacity = false,
    qint64 maximumSpooledDiscoveryFiles = kMaximumSpooledDiscoveryFiles,
    qint64 volumeSoftSpooledFiles = kDiscoveryVolumeSoftSpooledFiles);
  // Read-only probe with exactly leaseNextDirectory's eligibility (resumable
  // session, non-deferred volume lane, state=0, no future cloud retry, parent
  // state IN(2,3) or cloud-backed parent). Ignores active-candidate capacity,
  // which leasing reports separately (NeedValidationLease, never drained).
  [[nodiscard]] static std::optional<bool> hasLeasableDirectory(
    QSqlDatabase& database, qint64 sessionId, QString* errorMessage = nullptr);

  // Huge directories are streamed in bounded chunks while the parent retains
  // its lease. Each chunk is admitted atomically under the global pending-file
  // limit. Child work is not leaseable until finishDirectoryEnumeration
  // publishes the parent. Recovery deletes any chunks belonging to an
  // abandoned lease before returning that directory to Pending.
  [[nodiscard]] static bool appendDirectoryEnumerationChunk(
    QSqlDatabase& database,
    const DiscoveryDirectory& leasedDirectory,
    const QVector<DiscoveryChildDirectory>& childDirectories,
    const QVector<DiscoveryFileCandidate>& fileCandidates,
    QString* errorMessage = nullptr,
    qint64* insertedFileCount = nullptr,
    qint64* insertedChildDirectoryCount = nullptr,
    qint64* discoveredCandidateCountAfterCommit = nullptr);

  // Journal reconciliation can add or remove a path after the directory
  // frontier has been enumerated. Keep the same session-wide membership ledger
  // in the journal transaction so a candidate plan cannot become exact while
  // its fenced change queue is missing an add/delete.
  [[nodiscard]] static bool registerDiscoveryCandidatePathKeys(
    QSqlDatabase& database,
    qint64 sessionId,
    const QVector<QByteArray>& pathKeys,
    qint64* insertedCount = nullptr,
    QString* errorMessage = nullptr);
  // Tombstones are idempotent for unknown/historical keys. A tombstone that
  // targets a key in a closed current-generation plan is rejected so the
  // frozen snapshot can only change after the caller starts a new generation.
  [[nodiscard]] static bool removeDiscoveryCandidatePathKeys(
    QSqlDatabase& database,
    qint64 sessionId,
    const QVector<QByteArray>& pathKeys,
    qint64* removedCount = nullptr,
    QString* errorMessage = nullptr);
  [[nodiscard]] static bool invalidateDiscoveryCandidatePlan(
    QSqlDatabase& database, qint64 sessionId, QString* errorMessage = nullptr);

  // Shorthand for DirectoryEnumerationOutcome::Complete.
  [[nodiscard]] static bool finishDirectoryEnumeration(
    QSqlDatabase& database,
    const DiscoveryDirectory& leasedDirectory,
    QString* errorMessage = nullptr);
  // InvalidEntries terminalizes the directory and archives it as an
  // IncompleteTraversal issue.  A TraversalFailed outcome with retry budget
  // left records no issue and leaves the session untouched: the row waits
  // (state=2, pending marker) for its child directories and file jobs to
  // settle, and the completion drain then returns it to Pending for a fresh
  // lease.  Once the budget is spent it is archived like InvalidEntries.
  [[nodiscard]] static bool finishDirectoryEnumeration(
    QSqlDatabase& database,
    const DiscoveryDirectory& leasedDirectory,
    DirectoryEnumerationOutcome outcome,
    QString* errorMessage = nullptr,
    DirectoryEnumerationFinishResult* result = nullptr);

  // Intrinsic Windows system roots are policy exclusions, not traversal
  // failures. Retire such a leased frontier row (and its cascaded child
  // work) without creating a user-visible directory issue.
  [[nodiscard]] static bool retireIntrinsicProtectedDirectory(
    QSqlDatabase& database,
    const DiscoveryDirectory& leasedDirectory,
    QString* errorMessage = nullptr);

  // A leased directory that no longer exists beneath its live scope anchor was
  // deleted or moved away since its parent was listed.  That is an ordinary
  // filesystem change, not a traversal failure: retire the row and its
  // cascaded work, wake the parent, and close any earlier issue for the path
  // as Missing.  No issue is recorded and coverage is not made partial.
  // `details` must satisfy isAuthoritativeMissingDirectoryFailure().
  [[nodiscard]] static bool retireVanishedDirectory(
    QSqlDatabase& database,
    const DiscoveryDirectory& leasedDirectory,
    const DirectoryIssueFailureDetails& details,
    QString* errorMessage = nullptr,
    DirectoryCompletionDrainResult* completionResult = nullptr);

  // The leased path now names a different physical directory (the old one was
  // moved or deleted and another took its name).  Drop the old frontier state,
  // archived issues and cached files for the path, and requeue the row under
  // the observed identity so the replacement is traversed with the normal
  // no-follow proofs.  No issue is recorded.
  [[nodiscard]] static bool requeueReplacedDirectory(
    QSqlDatabase& database,
    const DiscoveryDirectory& leasedDirectory,
    const QByteArray& observedFileId,
    QString* errorMessage = nullptr);

  // Records a directory that could not be reopened or whose identity changed
  // without aborting unrelated scopes. The session remains Partial and the
  // directory stays terminal; recoverDirectoryIssues() re-probes it before
  // later scans and requeues, drops, or keeps the issue.
  [[nodiscard]] static bool rejectLeasedDirectory(
    QSqlDatabase& database,
    const DiscoveryDirectory& leasedDirectory,
    const QString& reason,
    QString* errorMessage = nullptr);

  [[nodiscard]] static bool rejectLeasedDirectory(
    QSqlDatabase& database,
    const DiscoveryDirectory& leasedDirectory,
    const QString& reason,
    const DirectoryIssueFailureDetails& details,
    QString* errorMessage = nullptr,
    DirectoryCompletionDrainResult* completionResult = nullptr);

  // Re-probes one active issue and applies the outcome: requeue a safe-reopen
  // or identity-changed directory that exists again (dropping the issue when a
  // different folder now has the name), or drop any issue whose directory no
  // longer exists.  Returns false with a user-facing message
  // when the issue stays active (still failing, scope unreachable, or an
  // orphan awaiting its rebuilt walk).  No cached result is made actionable.
  [[nodiscard]] static bool retryDirectoryIssue(
    QSqlDatabase& database,
    qint64 issueId,
    bool manualRetry = true,
    QString* errorMessage = nullptr,
    DirectoryIssueRetryResult* outcome = nullptr);

  // One bounded recovery batch on a single connection (probing inline).
  // Retained for tests and simple callers; production callers use
  // recoverDirectoryIssues() so filesystem probes never hold the writer.
  [[nodiscard]] static std::optional<DirectoryIssueRetryResult>
    recoverSafeReopenIssues(
      QSqlDatabase& database,
      qint64 sessionId,
      int maximumRows = 64,
      QString* errorMessage = nullptr);

  [[nodiscard]] static std::optional<DirectoryIssueRetryResult>
    retryDirectoryIssuesForScope(
      QSqlDatabase& database,
      qint64 sessionId,
      const QString& scopeLocator,
      bool manualRetry = true,
      int maximumRows = 64,
      QString* errorMessage = nullptr);

  // Directory-issue recovery split so that only the load and apply steps run
  // on the writer. Recovery normalizes issue ordinals against current scopes
  // before loading. Load and apply both reject retired work, including a
  // completed session with a GC cursor; its independent history is preserved.
  [[nodiscard]] static std::optional<QVector<DirectoryIssueRecoveryCandidate>>
    loadDirectoryIssueRecoveryBatch(
      QSqlDatabase& database,
      qint64 sessionId,
      const DirectoryIssueRecoveryPass& pass,
      const DirectoryIssueRecoveryFilter& filter,
      int maximumRows,
      QString* errorMessage = nullptr);

  // Pure filesystem step; performs no database work.
  [[nodiscard]] static QVector<DirectoryIssueProbeOutcome> probeDirectoryIssueRecoveryBatch(
    const QVector<DirectoryIssueRecoveryCandidate>& candidates,
    DirectoryIssueRecoveryPass& pass,
    const std::function<bool()>& cancelled = {});

  [[nodiscard]] static std::optional<DirectoryIssueRetryResult>
    applyDirectoryIssueRecoveryOutcomes(
      QSqlDatabase& database,
      qint64 sessionId,
      const QVector<DirectoryIssueProbeOutcome>& outcomes,
      const DirectoryIssueRecoveryPass& pass,
      QString* errorMessage = nullptr);

  // Drives load -> probe -> apply batches until the pass is exhausted, the
  // budget is spent, or cancellation is requested.  moreRemaining reports
  // that the budget stopped a pass which still had candidates.
  [[nodiscard]] static std::optional<DirectoryIssueRetryResult> recoverDirectoryIssues(
    const DirectoryIssueWriterRunner& runOnWriter,
    qint64 sessionId,
    DirectoryIssueRecoveryPass& pass,
    const DirectoryIssueRecoveryFilter& filter,
    const DirectoryIssueRecoveryBudget& budget,
    const std::function<bool()>& cancelled = {},
    QString* errorMessage = nullptr);

  [[nodiscard]] static QVector<DiscoveryFileCandidate> leaseFileCandidates(
    QSqlDatabase& database,
    qint64 sessionId,
    int maximumCount = kDiscoveryFileCommitBatchSize,
    QString* errorMessage = nullptr,
    qint64 desiredActiveCount = 0,
    const PreparedStageRunMarkerOwner* preparedStageRunOwner = nullptr);

  // acceptedIds and rejectedIds must refer to the currently leased batch.
  // Directory completion is derived in the same transaction.
  [[nodiscard]] static bool finishFileCandidates(
    QSqlDatabase& database,
    qint64 sessionId,
    const QVector<qint64>& acceptedIds,
    const QVector<qint64>& rejectedIds,
    const QString& rejectionReason = {},
    QString* errorMessage = nullptr,
    bool manageTransaction = true,
    DirectoryCompletionDrainResult* completionResult = nullptr,
    CandidateMembershipCheckDelta* membershipCheck = nullptr);

  // Marks a bounded set of current-generation membership paths at a durable
  // validation boundary.  The operation is idempotent: a path whose marker
  // already equals the plan generation contributes zero to newlyChecked.
  // Callers normally invoke this inside an outer writer transaction by
  // passing manageTransaction=false.
  [[nodiscard]] static bool markCandidateMembershipsCheckedInTransaction(
    QSqlDatabase& database,
    qint64 sessionId,
    const DiscoveryCandidatePlanIdentity& expectedIdentity,
    const QVector<QByteArray>& pathKeys,
    qint64* newlyCheckedCount = nullptr,
    QString* errorMessage = nullptr,
    bool manageTransaction = true);

  // Completes at most maximumRows enumerated directories from the durable
  // completion queue and enqueues newly eligible parents in the same
  // transaction. This is safe to call repeatedly during startup recovery,
  // before leasing, and at finalization boundaries.
  [[nodiscard]] static std::optional<DirectoryCompletionDrainResult>
    drainDirectoryCompletionQueue(
      QSqlDatabase& database,
      qint64 sessionId,
      int maximumRows = kDirectoryCompletionBatchSize,
      QString* errorMessage = nullptr,
      bool manageTransaction = true);

  // Rebuilds counters and completion candidates for a bounded set of
  // enumerated directories. Callers use this fail-closed repair only after a
  // counter mismatch is reported by finishFileCandidates().
  [[nodiscard]] static std::optional<DirectoryCompletionDrainResult>
    repairDirectoryCompletionState(
      QSqlDatabase& database,
      qint64 sessionId,
      int maximumRows = kDirectoryCompletionBatchSize,
      QString* errorMessage = nullptr);

  // Returns only the named leased jobs to Pending. This is used by a rolling
  // Prepared slot so cancellation cannot reset the concurrently committing
  // Head slot's leases from the same discovery session.  When
  // manageTransaction is false, the caller must already own the transaction;
  // failures leave that transaction open for the caller to roll back.
  [[nodiscard]] static bool returnLeasedFileJobs(
    QSqlDatabase& database,
    qint64 sessionId,
    const QVector<qint64>& leasedIds,
    QString* errorMessage = nullptr,
    bool manageTransaction = true);

  [[nodiscard]] static bool returnOutstandingLeases(
    QSqlDatabase& database, qint64 sessionId, QString* errorMessage = nullptr);

  [[nodiscard]] static bool restartScope(
    QSqlDatabase& database,
    qint64 sessionId,
    int scopeOrdinal,
    int newGeneration,
    const QByteArray& rootFileId,
    const QByteArray& volumeKey,
    QString* errorMessage = nullptr,
    bool manageTransaction = true);

  // Reopens one externally repaired included root whose active issue was a
  // terminal incomplete traversal.  The operation is deliberately separate
  // from safe-reopen retry: it replaces the whole scope frontier so stale
  // partial descendants cannot be mixed with the repaired walk.  The caller
  // supplies the issue/session identity observed during UI authorization;
  // this method revalidates that identity in the same writer transaction.
  [[nodiscard]] static bool restartIncompleteTraversalScope(
    QSqlDatabase& database,
    qint64 sessionId,
    qint64 issueId,
    int scopeOrdinal,
    const QByteArray& expectedScopePathKey,
    const QByteArray& rootFileId,
    const QByteArray& volumeKey,
    QString* errorMessage = nullptr);

  // Seeds only a reauthorized directory after an ambiguous journal change.
  // The caller supplies the root-relative locator and the directory identity
  // proven through the retained authorized root.
  [[nodiscard]] static bool restartSubtree(
    QSqlDatabase& database,
    qint64 sessionId,
    int scopeOrdinal,
    int newGeneration,
    const QString& relativePath,
    const QByteArray& relativePathKey,
    const QByteArray& directoryFileId,
    const QByteArray& volumeKey,
    QString* errorMessage = nullptr,
    bool cloudBacked = false);

  // Narrowing preserves the already-enumerated frontier and removes only
  // incompatible pending work. Widening (including switching between the two
  // single-media modes) resets directory enumeration while retaining the
  // published file cache for ordinary hash reuse.
  [[nodiscard]] static bool transitionMediaMode(
    QSqlDatabase& database,
    qint64 sessionId,
    MediaMode newMode,
    const QByteArray& newConfigurationDigest,
    QString* errorMessage = nullptr);

  [[nodiscard]] static DiscoveryProgress
    progress(
      const QSqlDatabase& database,
      qint64 sessionId,
      QString* errorMessage = nullptr,
      const QStringList& configuredEnabledExclusions = {});

  // Returns the exact current admission occupancy without scanning durable
  // spool overflow. Callers use it to distinguish "frontier drained" from
  // "active candidate queue is full" and keep healthy-volume discovery fair.
  [[nodiscard]] static std::optional<DiscoveryActiveCandidateCounts> activeCandidateCounts(
    const QSqlDatabase& database, qint64 sessionId, QString* errorMessage = nullptr);
  [[nodiscard]] static std::optional<qint64> spooledCandidateCount(
    QSqlDatabase& database, qint64 sessionId, QString* errorMessage = nullptr);

  [[nodiscard]] static CompactMembershipKeyParts compactMembershipKeyParts(
    const QByteArray& pathKey);
  [[nodiscard]] static std::optional<CompactMembershipScopeRange> compactMembershipScopeRange(
    const QByteArray& scopePathKey);
  [[nodiscard]] static std::optional<int> lookupCandidateMembershipPlanGeneration(
    QSqlDatabase& database,
    qint64 sessionId,
    const QByteArray& pathKey,
    QString* errorMessage = nullptr);
  [[nodiscard]] static bool upsertCandidateMembershipKeys(
    QSqlDatabase& database,
    qint64 sessionId,
    int planGeneration,
    const QVector<QByteArray>& pathKeys,
    qint64* changedCount = nullptr,
    QString* errorMessage = nullptr,
    std::optional<int> checkedGeneration = std::nullopt,
    bool manageTransaction = true);

  // Uses maintained per-volume counters plus one indexed spool EXISTS probe.
  // It intentionally does not count the discovery frontier or scan directories.
  // Callers subtract their current sealed Head lease prefix when interpreting
  // the returned active counts.
  [[nodiscard]] static std::optional<DiscoverySuccessorWork> successorWork(
    const QSqlDatabase& database, qint64 sessionId, QString* errorMessage = nullptr);


  // Uses only indexed EXISTS probes. This is the authoritative guard before
  // a rolling Prepared slot reports terminal coverage or finalization begins.
  [[nodiscard]] static std::optional<DiscoveryOutstandingWork> outstandingWork(
    const QSqlDatabase& database, qint64 sessionId, QString* errorMessage = nullptr);

  // True when at least one volume is durably deferred and every remaining
  // frontier row belongs to a deferred volume. Those jobs are parked until an
  // explicit Retry slow scope action, so no bounded take can advance them.
  // Active and spooled files are counted through their directory's
  // pending_file_jobs, so only the per-volume directory lanes are probed.
  [[nodiscard]] static std::optional<bool> onlyDeferredVolumeWorkRemains(
    const QSqlDatabase& database, qint64 sessionId, QString* errorMessage = nullptr);

  // Close the candidate plan as soon as directory enumeration, completion
  // propagation, journal fences, and volume admission have settled. Pending
  // active/spooled file rows are intentionally ignored: they are already in
  // the plan and may continue through validation while the exact target is
  // shown. The operation is idempotent and closes from the membership
  // counter, without a second filesystem traversal. An invalidated session
  // is marked partial and is not counted.
  // A FallbackTraversal whose non-journal volume is still marked
  // Active may close only when the caller has joined discovery and
  // revalidated every included root at that barrier. A newly-created
  // BaselineDiscovery may use the same joined barrier: its subsequent
  // consistency proof does not add candidates and must not delay the exact
  // membership count while already-enumerated files validate.
  [[nodiscard]] static std::optional<DiscoveryProgress> closeCandidatePlanIfDiscoverySettled(
    QSqlDatabase& database,
    qint64 sessionId,
    QString* errorMessage = nullptr,
    bool revalidatedFallbackTraversalBarrier = false,
    const DiscoveryCandidatePlanIdentity* expectedIdentity = nullptr);

  // A deferred volume retains all frontier, spool, candidate, and journal
  // rows, but is excluded from directory/file leasing and from the global
  // active-candidate cap. The state is durable session data and therefore
  // survives cancellation, crashes, and restart without changing coverage.
  [[nodiscard]] static bool deferVolume(
    QSqlDatabase& database,
    qint64 sessionId,
    const QByteArray& volumeKey,
    const QString& reason,
    qint64 metadataP95Ms,
    double metadataThroughputPerSecond,
    QString* errorMessage = nullptr);

  // Retrying only removes the durable admission barrier. It never discards or
  // rewinds work, so the existing pending frontier resumes in place.
  [[nodiscard]] static bool retryDeferredVolume(
    QSqlDatabase& database,
    qint64 sessionId,
    const QByteArray& volumeKey,
    QString* errorMessage = nullptr);

  // Called after the scheduler has cancelled/joined the affected volume's
  // native work. Leased candidates are returned to Pending rather than being
  // rejected, so retry resumes the same durable jobs without omission.
  [[nodiscard]] static bool returnLeasedFileJobsForVolume(
    QSqlDatabase& database,
    qint64 sessionId,
    const QByteArray& volumeKey,
    QString* errorMessage = nullptr);

  [[nodiscard]] static QVector<DiscoveryVolumeDeferral> deferredVolumes(
    const QSqlDatabase& database,
    qint64 sessionId,
    QString* errorMessage = nullptr);

  [[nodiscard]] static std::optional<bool> isVolumeDeferred(
    const QSqlDatabase& database,
    qint64 sessionId,
    const QByteArray& volumeKey,
    QString* errorMessage = nullptr);

  [[nodiscard]] static bool setSessionState(
    QSqlDatabase& database,
    qint64 sessionId,
    DiscoverySessionState state,
    QString* errorMessage = nullptr);

  [[nodiscard]] static bool enqueueJournalChanges(
    QSqlDatabase& database,
    qint64 sessionId,
    const QVector<DiscoveryChange>& changes,
    QString* errorMessage = nullptr,
    bool manageTransaction = true);

  // Reserve the immutable J1/materialization identity for one journal-backed
  // session volume.  Repeating the call with the same identity is idempotent;
  // a different fence, generation, authorization epoch, digest, journal id,
  // or volume serial fails closed.  When an expected volume snapshot is
  // supplied, a state/cursor/fence mismatch or active traversal sets the
  // optional reservationDeferred flag so the caller can retry without
  // treating a moving frontier as a terminal scan error.
  [[nodiscard]] static std::optional<JournalMaterializationWitness>
    reserveJournalMaterializationWitness(
      QSqlDatabase& database,
      qint64 sessionId,
      const QByteArray& volumeKey,
      int generation,
      quint64 authorizationEpoch,
      const QByteArray& configurationDigest,
      const QByteArray& volumeSerial,
      const QByteArray& journalId,
      qint64 fixedFenceUsn,
      QString* errorMessage = nullptr,
      const JournalMaterializationReservationFence* expectedVolume = nullptr,
      bool* reservationDeferred = nullptr);

  [[nodiscard]] static std::optional<JournalMaterializationWitness>
    loadJournalMaterializationWitness(
      const QSqlDatabase& database,
      qint64 sessionId,
      const QByteArray& volumeKey,
      QString* errorMessage = nullptr);

  // Record one bounded half-open [from,to) page.  Every pending queue row in
  // the range must have at least one durable disposition before the witness
  // cursor advances.  OwnedValidation requires an existing durable candidate
  // row in the table selected by its candidate kind; deferred/conflict
  // obligations remain separate from the queue's applied state.  Replaying
  // an already committed page is idempotent.
  [[nodiscard]] static std::optional<JournalMaterializationPageResult>
    recordJournalMaterializationPage(
      QSqlDatabase& database,
      const JournalMaterializationWitness& expectedWitness,
      qint64 fromUsnInclusive,
      qint64 toUsnExclusive,
      const QVector<qint64>& queueIds,
      const QVector<JournalMaterializationDispositionRecord>& dispositions,
      QString* errorMessage = nullptr,
      bool manageTransaction = true);

  // Dispositions are retained for bounded crash/replay idempotency.  Once
  // the corresponding queue rows are terminal, callers may prune a bounded
  // prefix below an applied USN.  Replaying a pruned page is intentionally
  // not supported; recovery must resume from the durable materialization
  // cursor.  The method never removes obligations for still-pending queue
  // rows and reports whether another bounded prune is needed.
  [[nodiscard]] static std::optional<JournalMaterializationPruneResult>
    pruneJournalMaterializationDispositions(
      QSqlDatabase& database,
      qint64 sessionId,
      const QByteArray& volumeKey,
      qint64 beforeUsnExclusive,
      int maximumRows = kMaximumJournalPageRecords,
      QString* errorMessage = nullptr);

  // Returns the bounded pending queue ownership for one journal page.  USN
  // page intervals use the same convention as UsnJournal::readSince(): the
  // start is inclusive and the returned checkpoint is an exclusive end.  A
  // page containing more than kMaximumJournalPageRecords pending rows fails
  // closed instead of silently truncating the ownership set.  Terminal rows
  // are intentionally omitted; they no longer need validation ownership.
  [[nodiscard]] static std::optional<QVector<qint64>>
    loadPendingJournalChangeIdsForPage(
      const QSqlDatabase& database,
      qint64 sessionId,
      const QByteArray& volumeKey,
      qint64 fromUsnInclusive,
      qint64 toUsnExclusive,
      QString* errorMessage = nullptr);

  // Load the immutable queue descriptors for one bounded half-open USN page.
  // Pending-only is the default; includeTerminal is reserved for replay and
  // recovery, where Applied and Rejected rows are also returned.  The witness
  // supplies the session/volume identity and fixed J1 fence.  This API is
  // read-only: it never leases rows, advances a cursor, or changes queue
  // state.  An oversized range fails closed instead of truncating silently.
  [[nodiscard]] static std::optional<QVector<JournalChangeDescriptor>>
    loadJournalChangeDescriptorsForPage(
      const QSqlDatabase& database,
      const JournalMaterializationWitness& expectedWitness,
      qint64 fromUsnInclusive,
      qint64 toUsnExclusive,
      int maximumCount = kMaximumJournalPageRecords,
      bool includeTerminal = false,
      QString* errorMessage = nullptr);

  // Directoryless journal successors use this bounded lane to own resolved
  // path obligations before normal cache publication.  Admission records the
  // immutable admissionScanRunId and operationId for replay/audit only; the
  // current worker is assigned by leaseJournalCandidates().  No API here
  // creates a directory, touches scan_discovery_files, advances the journal
  // cursor, or writes cache rows.
  [[nodiscard]] static bool admitJournalCandidates(
    QSqlDatabase& database,
    qint64 sessionId,
    const DiscoveryCandidatePlanIdentity& expectedIdentity,
    qint64 admissionScanRunId,
    const QString& operationId,
    const QVector<JournalCandidateRecord>& candidates,
    JournalCandidateAdmissionResult* result = nullptr,
    QString* errorMessage = nullptr,
    bool manageTransaction = true);

  // Indexed locator probes for both full-path and compact leaf rows.
  // Membership alone is not ownership; only pending/leased normal rows and
  // private spool rows prevent admission of a fresh journal event.
  [[nodiscard]] static std::optional<bool> hasActiveNormalJournalPathOwner(
    QSqlDatabase& database,
    qint64 sessionId,
    const DiscoveryCandidatePlanIdentity& expectedIdentity,
    const JournalCandidateRecord& candidate,
    QString* errorMessage = nullptr);

  // Look up the durable descriptor for one immutable journal event before
  // re-admitting a replay.  The event key is bounded and unique within a
  // session generation; admission/operation ownership is deliberately not
  // part of the lookup so a restarted operation can adopt the same event.
  // A missing event is a successful empty result; a non-empty error means the
  // plan identity or query could not be validated.  The returned descriptor
  // is the original resolved snapshot, including its original access time;
  // callers must not replace it with incidental metadata from a later open.
  [[nodiscard]] static std::optional<JournalCandidateRecord>
    findJournalCandidateByEvent(
      QSqlDatabase& database,
      qint64 sessionId,
      const DiscoveryCandidatePlanIdentity& expectedIdentity,
      const QByteArray& volumeKey,
      qint64 sourceUsn,
      JournalMaterializationOperation operation,
      const QByteArray& pathKey,
      QString* errorMessage = nullptr);

  // Pending rows are adopted by the current worker regardless of which
  // admission run created them.  The current lease run/token are written in
  // the same transaction as the state transition and must match on finish.
  [[nodiscard]] static std::optional<JournalCandidateLeaseResult>
    leaseJournalCandidates(
      QSqlDatabase& database,
      qint64 sessionId,
      const DiscoveryCandidatePlanIdentity& expectedIdentity,
      qint64 currentLeaseRunId,
      const QByteArray& currentLeaseToken,
      int maximumCount = kMaximumJournalPageRecords,
      const QVector<qint64>& candidateIds = {},
      QString* errorMessage = nullptr);

  [[nodiscard]] static bool finishJournalCandidates(
    QSqlDatabase& database,
    qint64 sessionId,
    const DiscoveryCandidatePlanIdentity& expectedIdentity,
    qint64 currentLeaseRunId,
    const QByteArray& currentLeaseToken,
    const QVector<qint64>& acceptedIds,
    const QVector<qint64>& rejectedIds,
    const QString& rejectionReason = {},
    JournalCandidateFinishResult* result = nullptr,
    QString* errorMessage = nullptr,
    bool manageTransaction = true,
    CandidateMembershipCheckDelta* membershipCheck = nullptr);

  // Returning an obsolete lease deliberately does not reauthorize the current
  // plan.  Exact session/generation/current lease ownership is sufficient to
  // settle a crash/cancel boundary without admitting new work.  An empty ID
  // list returns one bounded page for the exact lease; callers repeat while
  // moreLeased is true.
  [[nodiscard]] static std::optional<JournalCandidateReturnResult>
    returnJournalCandidates(
      QSqlDatabase& database,
      qint64 sessionId,
      int generation,
      qint64 leaseRunId,
      const QByteArray& leaseToken,
      const QVector<qint64>& candidateIds,
      QString* errorMessage = nullptr,
      bool manageTransaction = true);

  // Marks the staged run as belonging to an active journal page.  The marker
  // is written in the same transaction as the lane lease and remains present
  // across cancellation/recovery until the page publication transaction
  // clears it.  A marker is keyed by scanRunId so recovery can reject partial
  // journal stage rows before the generic partial-run promotion path.
  [[nodiscard]] static bool markJournalStageRun(
    QSqlDatabase& database,
    qint64 scanRunId,
    qint64 sessionId,
    int generation,
    qint64 leaseRunId,
    const QByteArray& leaseToken,
    QString* errorMessage = nullptr,
    bool manageTransaction = true);

  [[nodiscard]] static std::optional<JournalStageRunMarker> loadJournalStageRunMarker(
    const QSqlDatabase& database,
    qint64 scanRunId,
    QString* errorMessage = nullptr);

  // Exact-owner clear used by the successful page publication transaction or
  // by cancellation after its staged rows have been discarded.  A stale
  // owner cannot clear a newer marker.
  [[nodiscard]] static bool clearJournalStageRunMarker(
    QSqlDatabase& database,
    qint64 scanRunId,
    qint64 sessionId,
    int generation,
    qint64 leaseRunId,
    const QByteArray& leaseToken,
    QString* errorMessage = nullptr,
    bool manageTransaction = true);

  // Prepared uses the ordinary discovery-file lane, whose rows have no
  // explicit lease owner columns.  This marker supplies the missing
  // restart-safe exact ownership without changing those hot rows.  A marker
  // is created only after a non-empty exact lease and is appended to by later
  // pages for the same owner; it is never an empty reservation marker.
  [[nodiscard]] static bool markPreparedStageRun(
    QSqlDatabase& database,
    qint64 scanRunId,
    qint64 sessionId,
    int generation,
    qint64 leaseRunId,
    const QByteArray& leaseToken,
    const QVector<qint64>& leasedFileIds,
    QString* errorMessage = nullptr,
    bool manageTransaction = true);

  [[nodiscard]] static std::optional<PreparedStageRunMarker>
    loadPreparedStageRunMarker(
      const QSqlDatabase& database,
      qint64 scanRunId,
      QString* errorMessage = nullptr);

  // Exact-owner clear is allowed only after the run has no staged rows and
  // none of the marker's exact file IDs remains state=1.  An absent marker is
  // idempotent; a mismatched owner or an incomplete cleanup fails closed.
  [[nodiscard]] static bool clearPreparedStageRunMarker(
    QSqlDatabase& database,
    qint64 scanRunId,
    qint64 sessionId,
    int generation,
    qint64 leaseRunId,
    const QByteArray& leaseToken,
    QString* errorMessage = nullptr,
    bool manageTransaction = true);

  // Applying a page and moving the volume cursor are one transaction. The
  // cursor can therefore never pass a change that was not durably handled.
  [[nodiscard]] static bool commitJournalPage(
    QSqlDatabase& database,
    qint64 sessionId,
    const QByteArray& volumeKey,
    const QVector<qint64>& appliedQueueIds,
    const QVector<qint64>& rejectedQueueIds,
    qint64 cursorUsn,
    QString* errorMessage = nullptr,
    bool manageTransaction = true);

  // Remove a bounded prefix of terminal queue rows at or before a committed
  // cursor. Pending rows are never touched, so a failed or partial page can
  // still block the checkpoint and be retried. This is safe to call
  // repeatedly after the canonical journal checkpoint has committed.
  [[nodiscard]] static std::optional<JournalQueuePruneResult> pruneJournalQueue(
    QSqlDatabase& database,
    qint64 sessionId,
    const QByteArray& volumeKey,
    qint64 cursorUsn,
    int maximumRows,
    QString* errorMessage = nullptr);

  // Lease only a bounded prefix. A crash or startup recovery returns state-1
  // rows to Pending; no cache-verifier finding is cleared by leasing alone.
  [[nodiscard]] static QVector<CacheValidationRequeueItem> leaseCacheValidationRequeue(
    QSqlDatabase& database,
    int maximumCount = kDiscoveryFileCommitBatchSize,
    QString* errorMessage = nullptr);

  // Starts one foreground scan operation. Terminal rejections from an older
  // operation become retryable, while the operation-owned coordinator calls
  // this only once so a rejected path cannot loop within the same scan.
  [[nodiscard]] static bool beginCacheValidationRequeueOperation(
    QSqlDatabase& database, QString* errorMessage = nullptr);

  // Accepted/rejected keys must be distinct state-1 leases owned by this scan
  // take. Accepted rows and their obsolete findings are removed only in the
  // same transaction that publishes the validated file. Rejections remain as
  // terminal diagnostics and cannot be redispatched indefinitely.
  [[nodiscard]] static bool finishCacheValidationRequeue(
    QSqlDatabase& database,
    const QVector<QByteArray>& acceptedPathKeys,
    const QVector<QByteArray>& rejectedPathKeys,
    const QString& rejectionReason = {},
    QString* errorMessage = nullptr,
    bool manageTransaction = true);

  [[nodiscard]] static bool returnCacheValidationRequeue(
    QSqlDatabase& database,
    const QVector<QByteArray>& leasedPathKeys,
    QString* errorMessage = nullptr);

  // Journal/traversal publication knows the authoritative exact locator.
  // Clear stale verifier artifacts for those keys atomically with the file
  // deletion or replacement; unrelated hard-link locators are untouched.
  [[nodiscard]] static bool clearCacheValidationArtifacts(
    QSqlDatabase& database,
    const QVector<QByteArray>& exactPathKeys,
    QString* errorMessage = nullptr,
    bool manageTransaction = true);

  [[nodiscard]] static bool
    completeSession(
      QSqlDatabase& database,
      qint64 sessionId,
      QString* errorMessage = nullptr,
      bool manageTransaction = true);

  // targetDirectoryId=0 performs the bounded startup/backlog sweep; a positive
  // ID handles one committed clean-directory completion notification.
  [[nodiscard]] static std::optional<SuccessfulFilePrunePageResult>
  pruneSuccessfulFileWorkPage(
    QSqlDatabase& database, qint64 sessionId, int expectedGeneration,
    qint64 targetDirectoryId, SuccessfulFilePruneCursor& cursor,
    QString* errorMessage = nullptr, int maxDirectories = 32, int maxFiles = 128);

  [[nodiscard]] static bool pruneCompletedFrontier(
    QSqlDatabase& database,
    qint64 sessionId,
    int maximumRows,
    bool* moreRemaining = nullptr,
    QString* errorMessage = nullptr);

  // Idle-only continuation for the current, completely closed session. Unlike
  // superseded GC, this retains scopes, volumes and journal checkpoint proof.
  // Active/resumable sessions are never changed. Retain continuation between
  // calls; it is advanced only after a successful transaction commit.
  [[nodiscard]] static std::optional<SupersededSessionGcResult> pruneCompletedSessionPage(
    QSqlDatabase& database,
    qint64 sessionId,
    int maximumRows,
    QString* errorMessage = nullptr,
    qint64 maximumWalBytes = 0,
    SupersededSessionGcContinuation* continuation = nullptr,
    qint64 walGrowthBudgetBytes = kSupersededSessionGcWalBudgetBytes);

  [[nodiscard]] static bool maintainStorageBounds(
    QSqlDatabase& database,
    const QString& databasePath,
    qint64 estimatedGrowthBytes,
    qint64* requiredFreeBytes = nullptr,
    QString* errorMessage = nullptr);

  [[nodiscard]] static qint64 clampDatabaseFreeSpaceReserveBytes(qint64 bytes) noexcept;
  [[nodiscard]] static qint64 databaseFreeSpaceReserveBytes() noexcept;
  static void setDatabaseFreeSpaceReserveBytes(qint64 bytes) noexcept;

  // The reserve probe is safe before each bounded growth allowance and never
  // initiates a checkpoint.
  [[nodiscard]] static bool maintainStorageReserve(
    const QString& databasePath,
    qint64 estimatedGrowthBytes,
    qint64* requiredFreeBytes = nullptr,
    QString* errorMessage = nullptr);

  // Cleanup admission: kCleanupFreeSpaceFloorBytes plus the growth estimate.
  // Reports the probed free bytes so callers can react to space pressure.
  [[nodiscard]] static bool maintainCleanupStorageReserve(
    const QString& databasePath,
    qint64 estimatedGrowthBytes,
    qint64* bytesAvailable = nullptr,
    QString* errorMessage = nullptr);

#ifdef FS_DEDUP_TESTING_STORAGE_RESERVE
  static void setStorageAvailableBytesForTesting(std::optional<qint64> bytes);
#endif

  // Pure, saturating admission calculation for a two-slot rolling pipeline.
  // The predicted Head WAL growth is max(32 MiB, 1.5 * p95 bytes/row *
  // target). A fixed conservative p95 is used until measurements exist.
  [[nodiscard]] static RollingSlotResourceAdmission evaluateRollingSlotAdmission(
    qint64 currentWalBytes,
    qint64 targetCandidatesPerSlot,
    qint64 observedP95WalBytesPerRow = 0,
    qint64 observedP95CandidateBytes = 0);

  // A WAL size is a safety input, not telemetry: existing-but-unreadable or
  // non-regular sidecars fail closed instead of being treated as zero bytes.
  [[nodiscard]] static WalFileSizeResult inspectWalFileSize(
    const QString& databasePath);

  // Reserve for Head plus Prepared. This never checkpoints and is safe to
  // call before either slot acquires leases or allocates path metadata.
  [[nodiscard]] static bool maintainRollingSlotStorageReserve(
    const QString& databasePath,
    qint64 targetCandidatesPerSlot,
    qint64 observedP95WalBytesPerRow = 0,
    qint64 observedP95CandidateBytes = 0,
    qint64 currentWalBytes = 0,
    qint64* requiredFreeBytes = nullptr,
    QString* errorMessage = nullptr);

  // At a safe pre-commit Head boundary, checkpoint only when the predicted
  // post-commit WAL would reach the warning threshold. A pinned reader is a
  // hard, explicit failure; the caller must stop before publishing the slot.
  [[nodiscard]] static bool prepareWalForRollingCommit(
    QSqlDatabase& database,
    const QString& databasePath,
    qint64 targetCandidates,
    qint64 observedP95WalBytesPerRow = 0,
    RollingSlotResourceAdmission* admission = nullptr,
    QString* errorMessage = nullptr);

  // Detailed form used by the rolling worker. A pinned WAL snapshot is a
  // retryable reader-barrier condition, not an ordinary resource rejection or
  // a scan error. The bool API above remains available for callers and
  // tests that only need the fail/continue result.
  [[nodiscard]] static RollingWalPreparationResult prepareWalForRollingCommitDetailed(
    QSqlDatabase& database,
    const QString& databasePath,
    qint64 targetCandidates,
    qint64 observedP95WalBytesPerRow = 0);

  // Force a full checkpoint, then run one bounded superseded-session GC page.
  // The caller should retry the 2,048-row disk admission once and pause with
  // durable partial results if the reserve is still unsafe.
  [[nodiscard]] static RollingStoragePressureReliefResult
    relieveRollingSlotStoragePressure(
      QSqlDatabase& database,
      const QString& databasePath,
      qint64 currentSessionId,
      int maximumGcRows = kMaximumSupersededSessionGcRows);

  // WAL work is intentionally separate so callers can invoke it only at a
  // committed Head-slot boundary after stale readers have been retired.
  [[nodiscard]] static bool maintainWalAtHeadBoundary(
    QSqlDatabase& database,
    const QString& databasePath,
    QString* errorMessage = nullptr);
};

}  // namespace dedup
