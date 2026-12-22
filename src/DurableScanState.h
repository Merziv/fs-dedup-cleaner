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
// The private spool only holds saved overflow, so don't scan it after every 256-row operation.
// Refill the active queue only once validators have drained it to this many files.
inline constexpr qint64 kDiscoverySpoolPromotionLowWatermarkFiles = 2'048;
inline constexpr qint64 kDiscoverySpoolPromotionBatchSize = 4'096;
inline constexpr int kDiscoverySpoolDuplicateCleanupBatchSize = 4'096;
inline constexpr int kMaximumJournalPageRecords = 4'096;
inline constexpr int kMaximumCandidateMembershipCheckKeys =
  kMaximumJournalPageRecords * 2;
// Superseded discovery sessions are cleaned up in the same page size as the other saved queues.
// Callers that build IN (...) lists split them below SQLITE_MAX_VARIABLE_NUMBER. The WAL budgets
// still limit each commit.
inline constexpr int kMaximumSupersededSessionGcRows = 32'768;
// Smaller than the global passive-checkpoint threshold on purpose. The default cap is the current
// WAL size plus this budget, clamped to kMaximumWalBytesBeforePassiveCheckpoint.
inline constexpr qint64 kSupersededSessionGcWalBudgetBytes = 16LL * 1024LL * 1024LL;
inline constexpr qint64 kWalCheckpointWarningBytes = 448LL * 1024LL * 1024LL;
inline constexpr qint64 kMaximumWalBytesBeforePassiveCheckpoint = 512LL * 1024LL * 1024LL;
// Admit a rolling slot against the WAL growth of the next Head publication, before the WAL has
// grown. Until there is a representative p95, assume heavy index write amplification for every
// published row.
inline constexpr qint64 kRollingWalMinimumGrowthBytes = 32LL * 1024LL * 1024LL;
inline constexpr qint64 kRollingWalFallbackBytesPerRow = 16LL * 1024LL;
inline constexpr qint64 kRollingCandidateFallbackBytes = 8LL * 1024LL;
// Samples measure live Qt/C++ objects, so disk admission charges four times that size for the
// stored row, UTF-8/UTF-16 conversion and index/page overhead.
inline constexpr qint64 kRollingPersistedCandidateSafetyMultiplier = 4;
inline constexpr qint64 kRollingTwoSlotMemoryBudgetBytes = 128LL * 1024LL * 1024LL;
// Fixed size, because a percentage of a multi-terabyte volume can lock out a healthy database with
// tens of GiB free. The growth estimate for the next batch is added on top.
inline constexpr qint64 kDatabaseFreeSpaceReserveBytes = 5LL * 1024LL * 1024LL * 1024LL;
// Cleaning up old scan data only deletes rows and returns pages, so it has to work below the scan
// reserve. Otherwise the one task that frees space would be blocked by the lack of it. It still
// stops at this lower floor plus the WAL growth of its next transaction.
inline constexpr qint64 kCleanupFreeSpaceFloorBytes = 512LL * 1024LL * 1024LL;
// Limits for the user's free-space reserve. The minimum equals kCleanupFreeSpaceFloorBytes (0.5
// GiB) so SQLite WAL/staging commits keep a safe margin. The slider covers 1 to 50 GiB, and manual
// entry goes up to 1000 GiB.
inline constexpr qint64 kMinDatabaseFreeSpaceReserveBytes = kCleanupFreeSpaceFloorBytes;
inline constexpr qint64 kMaxDatabaseFreeSpaceReserveBytes =
  1000LL * 1024LL * 1024LL * 1024LL;
inline constexpr double kDatabaseFreeSpaceSliderMinGiB = 1.0;
inline constexpr double kDatabaseFreeSpaceSliderMaxGiB = 50.0;
// Idle cleanup may use a larger WAL allowance per transaction while the volume has room for the
// cleanup floor plus this amount. Charges are upper bounds (real WAL growth is far below them), and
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

// Separate from the discovery session phase. A plan can be exact while files that were already
// enumerated are still being validated. Only the directory/journal frontier has to be closed before
// the target count is fixed.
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

// Details of a rejected directory. The UI mainly shows the short reason text. These fields let the
// issue dialog tell a missing path, an access failure, a replaced identity and a failed
// handle/metadata check apart without parsing localized text.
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
  // Directories that no longer exist are dropped from the archive and have no resolution of their
  // own.
  Resolved = 1,
};

// True when the stored failure details prove that the directory is missing under a live scope
// anchor. See isAuthoritativeMissingComponent() in FileIdentity.h.
[[nodiscard]] bool isAuthoritativeMissingDirectoryFailure(
  const DirectoryIssueFailureDetails& details) noexcept;

struct DirectoryIssueRetryResult
{
  // Directories requeued for a fresh no-follow traversal.
  qint64 retried = 0;
  // Candidates that were not requeued (every outcome below except `retried`).
  qint64 skipped = 0;
  // Issues dropped, along with the cached files below them, because the directory is gone from a
  // live scope root whose identity matches.
  qint64 missing = 0;
  // Requeued directories whose path now names a different folder; their
  // issues and cached files were dropped (also counted in `retried`).
  qint64 replaced = 0;
  // Issues closed because their frontier is gone and the scope walk finished without them.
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

// True when a single-issue retry requeued or closed the issue. Otherwise false, with the reason why
// the issue is still active.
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

// State of one recovery pass. A pass visits each candidate at most once: every applied outcome sets
// last_retry_ms to passStartMs, and the loader only picks rows stamped before the pass began. Scope
// roots are opened once per pass. If a root is unreachable or replaced, the whole scope is skipped,
// so an offline volume isn't mistaken for deleted directories.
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

// Runs a closure on the serialized writer connection and blocks until it returns. The app wraps
// DbWriteCoordinator::submit(...).get(), and tests call the closure directly on their connection.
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
  // Disk admission covers more than the WAL check. Staging is for both Head and Prepared slots,
  // publication is for the next Head merge, and main-database growth is their saturating sum. The
  // projected storage total adds the WAL of both slots. Callers add any checkpoint allowance for
  // WAL that is already allocated.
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
  // Stored as reserved zero identity blobs because the schema has no locator-only column. Such an
  // exclusion matches by path only and says nothing about the target's physical identity.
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
  // Counts current-generation membership paths that reached a saved validation boundary. Once
  // invalidated, the count stays unknown: finished frontier rows may already be pruned, so it can't
  // be rebuilt.
  qint64 uniqueCheckedCount = 0;
  bool uniqueCheckedCountValid = false;
};

// Identity of the discovery plan a caller wants to close. Callers may pass it so that a late result
// isn't applied to a newer authorization/configuration generation that reuses the same session row.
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
  // How often this row was rejected or requeued. Limits identity-replacement retries, so a
  // directory that keeps being swapped can't loop forever.
  int retryCount = 0;
  // Automatic re-walks already scheduled after a failed native walk. Separate from retryCount,
  // which also goes up whenever a lease is returned (pause, cancel, crash recovery).
  int traversalRetryCount = 0;
  bool cloudBacked = false;
};

// How often a leased directory may be requeued because its path now names a different physical
// directory. After that the change is archived as an IdentityChanged issue.
inline constexpr int kMaximumDirectoryReplacementRequeues = 4;

// How often a directory is walked again automatically after a failed native walk. The next lease
// checks the path again, so a deleted directory is dropped silently. Only one that still exists and
// still fails after the last retry is archived as an IncompleteTraversal issue.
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
// Marks a failed walk that waits for its automatic retry. It is non-empty so the row keeps the
// candidate plan open and blocks session completion. Never archived as a directory issue.
[[nodiscard]] inline const QString& directoryTraversalRetryPendingMarker()
{
  static const QString marker = QStringLiteral("Traversal retry pending");
  return marker;
}

// How a leased directory's enumeration ended.
enum class DirectoryEnumerationOutcome : std::uint8_t
{
  Complete,
  // The walk finished but at least one child had no canonical path key or stable physical identity.
  // Deterministic, so it is archived without a retry.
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
  // Selected together with the lease. Consumers must not query the directory table again for each
  // candidate to get authorization and scheduler data.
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
  // Validation hints read in the lease transaction. Zero is a valid "not yet checked" value, so use
  // the validity flags to detect a missing membership row. Writers still have to check the current
  // membership row before publishing a result.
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
  // Unlike filesProcessed (frontier rows) and changedFilesProcessed (journal events), this counts
  // each membership path once per generation.
  qint64 uniqueCheckedCount = 0;
  bool uniqueCheckedCountValid = false;
  // Active issues in the current session. Lets live views update without loading a sorted page. The
  // scope/volume values hold the breakdown. -1 means the count is unavailable, so a failed query
  // doesn't reset the Scan Issues badge to zero.
  qint64 activeIssues = -1;
  // Session-wide candidate count from the membership ledger. Promoting spool rows or pruning the
  // completed frontier doesn't change it.
  qint64 discoveredCandidates = 0;
  DiscoveryCandidatePlanState candidatePlanState = DiscoveryCandidatePlanState::Open;
  bool discoveredCandidatesExact = false;
  bool candidateCountValid = false;
  // Set only by the closure fence when nothing but the automatic traversal retry of already
  // enumerated directories keeps the plan open. The count is then good enough for an approximate
  // remaining-work display. Don't use it as an exact total.
  bool candidatePlanProvisional = false;
  // The response belongs to an old generation/authorization. It is not an empty current plan, so
  // don't replace accepted values with it.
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

// Size of the limited in-memory admission queue, stored as file rows in Pending or Leased state.
// Private spool rows don't count, so overflow can't stop another healthy volume from continuing
// directory discovery. Deferred volumes don't count either, because their work can't be admitted
// until the user retries them.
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

// Tells whether a rolling Head has work beyond its sealed lease prefix. The active counters include
// the rows owned by that Head. Private spool rows are tracked separately because those counters
// don't cover them.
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
    // Pending rows never belong to the sealed Head, so only leased rows need the subtraction. This
    // also keeps unrelated pending rows out of an invalid synthetic Head lease in tests.
    return privateSpool || activePending > 0 || activeLeased > excluded;
  }
};

// Tells whether a rolling slot has to continue. Every member comes from an indexed EXISTS query, so
// the cost is constant and nothing scans or counts the whole frontier.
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

// Repair has to use the saved session that matches the current scan contract. Don't take it from
// the directory-issue page, which has its own session cursor. NotApplicable is normal and means the
// current configuration has no saved session. On Ambiguous nothing is repaired, and the caller has
// to ask for an explicit recovery decision.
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

// A superseded session keeps its identity/coverage row, while its frontier is deleted in small
// resumable pages with a cursor in scan_discovery_gc_cursor. Partial sessions move to state 6.
// Completed ones stay in state 5 with their coverage, so published results can still be traced.
// Neither can be resumed. Canonical files and issue history are not touched. Only active leases
// keep a superseded frontier alive, old issues don't matter.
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
  // The metadata/eligibility sweep hasn't reached its end. Call again before assuming that a
  // blocker applies to every remaining session.
  bool auditMoreRemaining = false;
};

// Position in the session metadata sweeps of one operation. Deletion cursors are saved in SQLite,
// so resetting this object only repeats harmless eligibility/audit checks. Keep it across
// maintenance slices and reset it when the database identity or data epoch changes.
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

// One last limited maintenance attempt before a scan pauses for lack of disk space. The caller must
// not hold a database transaction or any discovery lease while it runs.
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

// Pruning position of one operation. Resetting it only repeats harmless eligibility checks.
// Directories and membership stay saved.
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
  // Failed walks whose dependent work finished in this drain, so they went back to Pending for
  // their automatic retry. Counted as neither completed nor rejected.
  qint64 directoriesRequeuedForTraversalRetry = 0;
  bool moreRemaining = false;
  // Directories finished in this drain, per scope. These are deltas, and a missing scope means
  // zero. A row with a partial-attention error is finished but counted as rejected. Callers can
  // update the per-scope breakdown without scanning the whole frontier.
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

// Queue row id plus the immutable journal payload. Separate from DiscoveryChange, which is also
// used for inserts and so must not carry a database ID or queue state.
struct JournalChangeDescriptor
{
  qint64 id = 0;
  DiscoveryChange change;
  DiscoveryChangeState state = DiscoveryChangeState::Pending;
};

// Separate from the applied/rejected state in scan_change_queue. A row can own a plan obligation
// before its cache publication and applied cursor are committed. Merging the two would let a plan
// that closes early skip cache work after a crash.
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

// scan_discovery_files and scan_discovery_journal_candidates allocate their IDs independently and
// can hold the same number, so an OwnedValidation reference has to name its table. Zero means a
// normal discovery-file row.
enum class JournalMaterializationCandidateKind : std::uint8_t
{
  NormalDiscoveryFile = 0,
  JournalCandidateLane = 1,
};

// A saved validation job for a journal successor that has no directory. It doesn't stand in for a
// scan_discovery_files row: no directory is made up for it and nothing is published to the cache
// here. The admission run never changes and names the operation that created the row.
// leaseRunId/leaseToken name the current worker and change when a pending row is adopted after
// recovery.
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
  // Validation hints read in the lease transaction. Zero is a valid "not yet checked" value, and
  // membershipPresentAtLease tells it apart from a missing row.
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

// A Prepared stage run owns its discovery-file leases until the staged rows are published, or
// discarded and returned. Kept apart from scan_runs so deleteStagedRunBatch() can't remove the
// ownership record needed after a crash before those leases are finished.
struct PreparedStageRunMarker
{
  qint64 scanRunId = 0;
  qint64 sessionId = 0;
  int generation = 0;
  qint64 leaseRunId = 0;
  QByteArray leaseToken;
  QVector<qint64> leasedFileIds;
};

// Optional owner passed in by the Prepared lease path. It stays the same for the slot/run and is
// kept outside scan_discovery_files, whose state=1 rows have no lease-token columns.
// leaseFileCandidates() records the selected file IDs in the same transaction that moves them from
// state=0 to state=1.
struct PreparedStageRunMarkerOwner
{
  qint64 scanRunId = 0;
  qint64 sessionId = 0;
  int generation = 0;
  qint64 leaseRunId = 0;
  QByteArray leaseToken;
};

// Immutable identity and J1 fence for one discovery session/volume. The materialization functions
// below don't move the applied journal cursor in scan_discovery_volumes.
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
  // Applied cursor when this witness was reserved. -1 (the column default) means none was captured.
  // Such a witness proves nothing and can't close an exact plan.
  qint64 initialCursorUsn = -1;
  qint64 materializedCursorUsn = 0;
  // Starts true because a fresh witness has no obligations yet. A deferred/conflicting obligation,
  // or a new change queued inside the materialized prefix, clears it for good.
  bool allObligationsOwned = false;
};

// Optional guard for the asynchronous J1 capture. The volume snapshot is checked in the writer
// transaction that creates the witness. Otherwise a scope restart could race the native endpoint
// query and leave a witness attached to a volume state that only looks the same (ABA).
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
  // Unchanged queue payload copied by the resolver. Empty means that side of the journal event had
  // no path key (NULL and X'' mean the same here).
  QByteArray oldPathKey;
  QByteArray newPathKey;
  JournalMaterializationOperation operation = JournalMaterializationOperation::Irrelevant;
  JournalMaterializationDisposition disposition = JournalMaterializationDisposition::Ignored;
  // OwnedValidation needs a saved candidate row in the table that candidateKind selects. The
  // default is scan_discovery_files. For DeferredNextGeneration and Conflict the candidate id is
  // optional diagnostics and may be zero, and the kind has no meaning.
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

// A journal page marks its queue rows applied or rejected before it advances the saved cursor.
// Pruning is separate from commitJournalPage, so callers can do it in a short write after the
// checkpoint transaction commits.
struct JournalQueuePruneResult
{
  qint64 rowsPruned = 0;
  bool moreRemaining = false;
};

// Changed cache rows found by idle verification. They stay out of the directory frontier until a
// foreground scan can authorize the locator again. State 0 is pending, 1 is leased by a scan, and 2
// is a finished rejection kept for Cache health diagnostics.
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
  // Runs before actions are enabled and is safe to repeat. Returns abandoned directory/file leases
  // to pending without advancing coverage.
  [[nodiscard]] static bool
    recoverInterruptedWork(QSqlDatabase& database, QString* errorMessage = nullptr);

  [[nodiscard]] static std::optional<DiscoverySession> findCompatibleSession(
    const QSqlDatabase& database,
    const QByteArray& configurationDigest,
    QString* errorMessage = nullptr);

  // The new operation must already own the writer, after startup recovery and scope authorization.
  // Moves only the newest compatible identity and its matching journal witnesses. Old asynchronous
  // owners stay locked out.
  [[nodiscard]] static bool rebindCompatibleSessionAuthorization(
    QSqlDatabase& database,
    const DiscoverySession& expectedSession,
    quint64 authorizationEpoch,
    QString* errorMessage = nullptr);

  // Finds the one saved session to use for excluded-work repair. Unlike findCompatibleSession(), it
  // detects a tie at the newest generation and doesn't pick one by id. No matching session is a
  // successful NotApplicable result. SQL/validation failures return nullopt and set errorMessage.
  [[nodiscard]] static std::optional<ExcludedWorkRepairSessionResolution>
    resolveExcludedWorkRepairSession(
      const QSqlDatabase& database,
      const QByteArray& configurationDigest,
      QString* errorMessage = nullptr);

  [[nodiscard]] static std::optional<DiscoverySession>
    latestSession(const QSqlDatabase& database, QString* errorMessage = nullptr);

  // Read-only look at a limited page of session metadata. Cleared session summaries are skipped. A
  // partial issue check is never reported as ready for cleanup.
  [[nodiscard]] static std::optional<StorageRetentionPage> inspectStorageRetention(
    QSqlDatabase& database, qint64 beforeSessionId = 0,
    int maximumSessions = kMaximumStorageRetentionSessions,
    QString* errorMessage = nullptr);

  // Retires every older partial/fallback session around currentSessionId and deletes only its saved
  // discovery frontier, page by page. Passing zero selects the newest non-failed session. A session
  // with a live directory/file/volume lease stays resumable until the lease is cleared.
  // The cursor marker is committed with the deleted rows, so work resumes from the last committed
  // page after the database is reopened. The current session, canonical files, unresolved directory
  // issues and Trash journal state are never deleted or rewritten.
  // maximumWalBytes=0 uses the default cap when the size of a file-backed WAL is known. In-memory
  // databases skip that cap.
  [[nodiscard]] static std::optional<SupersededSessionGcResult>
    retireSupersededSessions(
      QSqlDatabase& database,
      qint64 currentSessionId = 0,
      int maximumRows = kMaximumSupersededSessionGcRows,
      QString* errorMessage = nullptr,
      qint64 maximumWalBytes = 0,
      SupersededSessionGcContinuation* continuation = nullptr,
      qint64 walGrowthBudgetBytes = kSupersededSessionGcWalBudgetBytes);

  // Reads the current state of an existing session. Scan continuations in the same process keep
  // their expensive startup work, but they have to reload the phase and journal coverage after a
  // commit.
  [[nodiscard]] static std::optional<DiscoverySession> sessionById(
    const QSqlDatabase& database, qint64 sessionId, QString* errorMessage = nullptr);

  // Startup/controller compatibility checks and ScanWorker session creation share this digest
  // format. Scope order has to match authorization order: included roots first, then exclusions.
  [[nodiscard]] static QByteArray configurationDigest(
    MediaMode mediaMode, const QVector<DiscoveryScopeSeed>& scopes);

  // Compares the authorized configuration with the saved discovery state. Read-only. Added or
  // removed included roots can be resumed. Changed root identities and unsupported configuration
  // changes need a restart of the affected work.
  [[nodiscard]] static std::optional<DiscoveryConfigurationStatus> classifyConfiguration(
    const QSqlDatabase& database,
    const DiscoverySessionSeed& desired,
    QString* errorMessage = nullptr);

  // Reuses the latest session when the media mode is unchanged. Remaps scope ordinals and
  // invalidates only roots and exclusions that were added, removed or changed identity.
  // With a locator-only exclusion on either side, the only change handled is adding an exclusion
  // strictly inside an included root on an unfinished drive, in an unfinished non-journal session.
  // The new exclusion may swallow narrower child exclusions.
  // `handled` is false when the change still needs a new baseline.
  // Large exclusions are removed in committed pages of at most `retirePageRows` rows. When
  // `cancelled` returns true, the work stops between pages and returns `std::nullopt` with
  // `*handled = true` and an empty `errorMessage`.
  [[nodiscard]] static std::optional<DiscoverySession> reconcileIncludedScopes(
    QSqlDatabase& database,
    const DiscoverySessionSeed& seed,
    bool* handled,
    bool* changed = nullptr,
    QString* errorMessage = nullptr,
    const std::function<bool()>& cancelled = {},
    int retirePageRows = 4'096);

  // Removes stale work at or below any enabled exclusion in the latest compatible discovery
  // session. Each call changes at most maximumRows frontier/candidate/spool/cache rows and is safe
  // to repeat after a crash. scan_directory_issues is kept as history.
  [[nodiscard]] static std::optional<ExcludedWorkRepairResult> repairExcludedWork(
    QSqlDatabase& database,
    qint64 sessionId,
    int maximumRows,
    QString* errorMessage = nullptr);

  // Overload for scan start. The session still has to be the current one for
  // expectedConfigurationDigest when the repair transaction runs.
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

  // Starts a journal-only successor for a completed snapshot, even one whose count was invalidated.
  // The old session and its membership ledger don't change. Only its scopes, volumes and journal
  // checkpoints are copied into a new generation. The caller admits the next journal page and must
  // update its operation descriptor to the returned id.
  // capturedVolumeFences holds the caller's J1 fences by volume key. They are validated and
  // installed atomically with the copied rows. Volumes without an entry keep the copied checkpoint.
  [[nodiscard]] static std::optional<DiscoverySession> createJournalSuccessorSession(
    QSqlDatabase& database,
    qint64 completedSessionId,
    const QByteArray& expectedConfigurationDigest,
    QString* errorMessage = nullptr,
    const QHash<QByteArray, qint64>& capturedVolumeFences = {});

  // Only items with a cloud attempt have a record. A postponed job stays Pending and keeps its
  // committed children. Only its schedule changes.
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
  // Read-only check with the same rules as leaseNextDirectory: resumable session, volume not
  // deferred, state=0, no future cloud retry, and a parent in state IN(2,3) or cloud-backed.
  // Ignores active-candidate capacity, which leasing reports separately (NeedValidationLease, never
  // drained).
  [[nodiscard]] static std::optional<bool> hasLeasableDirectory(
    QSqlDatabase& database, qint64 sessionId, QString* errorMessage = nullptr);

  // Streams a huge directory in chunks while the parent keeps its lease. Each chunk is admitted
  // atomically under the global pending-file limit. Child work can't be leased until
  // finishDirectoryEnumeration publishes the parent. If the lease is abandoned, recovery deletes
  // its chunks before the directory goes back to Pending.
  [[nodiscard]] static bool appendDirectoryEnumerationChunk(
    QSqlDatabase& database,
    const DiscoveryDirectory& leasedDirectory,
    const QVector<DiscoveryChildDirectory>& childDirectories,
    const QVector<DiscoveryFileCandidate>& fileCandidates,
    QString* errorMessage = nullptr,
    qint64* insertedFileCount = nullptr,
    qint64* insertedChildDirectoryCount = nullptr,
    qint64* discoveredCandidateCountAfterCommit = nullptr);

  // The journal can add or remove a path after the directory frontier was enumerated. Update the
  // membership ledger in the journal transaction, so a candidate plan can't become exact while its
  // fenced change queue is missing an add/delete.
  [[nodiscard]] static bool registerDiscoveryCandidatePathKeys(
    QSqlDatabase& database,
    qint64 sessionId,
    const QVector<QByteArray>& pathKeys,
    qint64* insertedCount = nullptr,
    QString* errorMessage = nullptr);
  [[nodiscard]] static bool invalidateDiscoveryCandidatePlan(
    QSqlDatabase& database, qint64 sessionId, QString* errorMessage = nullptr);

  // Shorthand for DirectoryEnumerationOutcome::Complete.
  [[nodiscard]] static bool finishDirectoryEnumeration(
    QSqlDatabase& database,
    const DiscoveryDirectory& leasedDirectory,
    QString* errorMessage = nullptr);
  // InvalidEntries finishes the directory and archives it as an IncompleteTraversal issue.
  // TraversalFailed with retries left records no issue and leaves the session alone: the row waits
  // (state=2, pending marker) until its child directories and file jobs are done, then the
  // completion drain returns it to Pending for a fresh lease. With no retries left it is archived
  // like InvalidEntries.
  [[nodiscard]] static bool finishDirectoryEnumeration(
    QSqlDatabase& database,
    const DiscoveryDirectory& leasedDirectory,
    DirectoryEnumerationOutcome outcome,
    QString* errorMessage = nullptr,
    DirectoryEnumerationFinishResult* result = nullptr);

  // Windows system roots are excluded by policy and are not traversal failures. Removes such a
  // leased row and its child work without creating a directory issue for the user.
  [[nodiscard]] static bool retireIntrinsicProtectedDirectory(
    QSqlDatabase& database,
    const DiscoveryDirectory& leasedDirectory,
    QString* errorMessage = nullptr);

  // For a leased directory that was deleted or moved after its parent was listed. That is an
  // ordinary file system change, so no issue is recorded and coverage is not made partial. Removes
  // the row and its child work, wakes the parent and closes any earlier issue for the path as
  // Missing. `details` must satisfy isAuthoritativeMissingDirectoryFailure().
  [[nodiscard]] static bool retireVanishedDirectory(
    QSqlDatabase& database,
    const DiscoveryDirectory& leasedDirectory,
    const DirectoryIssueFailureDetails& details,
    QString* errorMessage = nullptr,
    DirectoryCompletionDrainResult* completionResult = nullptr);

  // The leased path now names a different physical directory. Drops the old frontier state,
  // archived issues and cached files for the path and requeues the row under the new identity, so
  // the replacement is walked with the normal no-follow checks. No issue is recorded.
  [[nodiscard]] static bool requeueReplacedDirectory(
    QSqlDatabase& database,
    const DiscoveryDirectory& leasedDirectory,
    const QByteArray& observedFileId,
    QString* errorMessage = nullptr);

  // Records a directory that could not be reopened or whose identity changed, without stopping
  // other scopes. The session stays Partial and the directory stays finished.
  // recoverDirectoryIssues() probes it again before later scans and requeues, drops or keeps the
  // issue.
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

  // Probes one active issue again and applies the outcome. A safe-reopen or identity-changed
  // directory that exists again is requeued, and its issue is dropped if a different folder now has
  // the name. Any issue whose directory is gone is dropped. Returns false with a message for the
  // user when the issue stays active (still failing, scope unreachable, or an orphan waiting for
  // its rebuilt walk). No cached result becomes actionable.
  [[nodiscard]] static bool retryDirectoryIssue(
    QSqlDatabase& database,
    qint64 issueId,
    bool manualRetry = true,
    QString* errorMessage = nullptr,
    DirectoryIssueRetryResult* outcome = nullptr);

  // One recovery batch on a single connection, probing inline. For tests and simple callers. The
  // app uses recoverDirectoryIssues() so file system probes don't hold the writer.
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

  // Directory-issue recovery is split so only load and apply run on the writer. Issue ordinals are
  // matched to the current scopes before loading. Load and apply both reject retired work,
  // including a completed session with a GC cursor, and leave its history alone.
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

  // Runs load -> probe -> apply batches until the pass is done, the budget is spent or the caller
  // cancels. moreRemaining means the budget stopped a pass that still had candidates.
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

  // Marks a limited set of current-generation membership paths as validated. Safe to repeat: a path
  // already marked with the plan generation adds nothing to newlyChecked. Callers usually run it
  // inside their own writer transaction with manageTransaction=false.
  [[nodiscard]] static bool markCandidateMembershipsCheckedInTransaction(
    QSqlDatabase& database,
    qint64 sessionId,
    const DiscoveryCandidatePlanIdentity& expectedIdentity,
    const QVector<QByteArray>& pathKeys,
    qint64* newlyCheckedCount = nullptr,
    QString* errorMessage = nullptr,
    bool manageTransaction = true);

  // Completes at most maximumRows enumerated directories from the saved completion queue and queues
  // newly eligible parents in the same transaction. Safe to call repeatedly during startup
  // recovery, before leasing and at finalization.
  [[nodiscard]] static std::optional<DirectoryCompletionDrainResult>
    drainDirectoryCompletionQueue(
      QSqlDatabase& database,
      qint64 sessionId,
      int maximumRows = kDirectoryCompletionBatchSize,
      QString* errorMessage = nullptr,
      bool manageTransaction = true);

  // Rebuilds counters and completion candidates for a limited set of enumerated directories. Call
  // it only after finishFileCandidates() reports a counter mismatch.
  [[nodiscard]] static std::optional<DirectoryCompletionDrainResult>
    repairDirectoryCompletionState(
      QSqlDatabase& database,
      qint64 sessionId,
      int maximumRows = kDirectoryCompletionBatchSize,
      QString* errorMessage = nullptr);

  // Returns only the named leased jobs to Pending. A rolling Prepared slot uses it so its
  // cancellation can't reset the leases of the Head slot that is committing in the same session.
  // With manageTransaction false the caller must already own the transaction, and on failure it
  // stays open for the caller to roll back.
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

  // Reopens one externally repaired included root whose active issue was a final incomplete
  // traversal. Separate from the safe-reopen retry because it replaces the whole scope frontier, so
  // stale partial descendants can't mix with the new walk. The caller passes the issue/session
  // identity seen during UI authorization, and it is checked again in the same writer transaction.
  [[nodiscard]] static bool restartIncompleteTraversalScope(
    QSqlDatabase& database,
    qint64 sessionId,
    qint64 issueId,
    int scopeOrdinal,
    const QByteArray& expectedScopePathKey,
    const QByteArray& rootFileId,
    const QByteArray& volumeKey,
    QString* errorMessage = nullptr);

  // Seeds only a reauthorized directory after an ambiguous journal change. The caller passes the
  // root-relative locator and the directory identity proven through the authorized root it still
  // holds.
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

  // Narrowing keeps the enumerated frontier and removes only pending work that no longer fits.
  // Widening, including a switch between the two single-media modes, restarts directory enumeration
  // but keeps the published file cache for hash reuse.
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

  // Returns how full the active queue is, without scanning the spool. Callers use it to tell
  // "frontier drained" from "active candidate queue is full" and to keep discovery fair across
  // healthy volumes.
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

  // Uses the per-volume counters plus one indexed spool EXISTS probe. It doesn't count the
  // discovery frontier or scan directories. Callers subtract their current sealed Head lease prefix
  // from the active counts.
  [[nodiscard]] static std::optional<DiscoverySuccessorWork> successorWork(
    const QSqlDatabase& database, qint64 sessionId, QString* errorMessage = nullptr);


  // Uses only indexed EXISTS probes. Has to be checked before a rolling Prepared slot reports
  // terminal coverage or finalization begins.
  [[nodiscard]] static std::optional<DiscoveryOutstandingWork> outstandingWork(
    const QSqlDatabase& database, qint64 sessionId, QString* errorMessage = nullptr);

  // True when at least one volume is deferred and every remaining frontier row belongs to a
  // deferred volume. Those jobs wait for an explicit Retry slow scope action, so no scan take can
  // advance them. Active and spooled files are counted in their directory's pending_file_jobs, so
  // probing the per-volume directory lanes is enough.
  [[nodiscard]] static std::optional<bool> onlyDeferredVolumeWorkRemains(
    const QSqlDatabase& database, qint64 sessionId, QString* errorMessage = nullptr);

  // Closes the candidate plan once directory enumeration, completion, journal fences and volume
  // admission are done. Pending active/spooled files don't matter: they are already in the plan and
  // can still be validated while the exact target is shown. Safe to repeat. The total comes from
  // the membership counter, without a second file system walk. An invalidated session is marked
  // partial and not counted.
  // A FallbackTraversal whose non-journal volume is still Active may close only after the caller
  // has joined discovery and revalidated every included root. A new BaselineDiscovery may use the
  // same barrier, because its later consistency check adds no candidates and shouldn't delay the
  // exact membership count.
  [[nodiscard]] static std::optional<DiscoveryProgress> closeCandidatePlanIfDiscoverySettled(
    QSqlDatabase& database,
    qint64 sessionId,
    QString* errorMessage = nullptr,
    bool revalidatedFallbackTraversalBarrier = false,
    const DiscoveryCandidatePlanIdentity* expectedIdentity = nullptr);

  // A deferred volume keeps all its frontier, spool, candidate and journal rows but is skipped by
  // directory/file leasing and by the global active-candidate cap. The state is saved with the
  // session, so it survives cancellation, crashes and restarts. Coverage doesn't change.
  [[nodiscard]] static bool deferVolume(
    QSqlDatabase& database,
    qint64 sessionId,
    const QByteArray& volumeKey,
    const QString& reason,
    qint64 metadataP95Ms,
    double metadataThroughputPerSecond,
    QString* errorMessage = nullptr);

  // Only lifts the deferral. No work is dropped or rewound, so the pending frontier resumes where
  // it was.
  [[nodiscard]] static bool retryDeferredVolume(
    QSqlDatabase& database,
    qint64 sessionId,
    const QByteArray& volumeKey,
    QString* errorMessage = nullptr);

  // Call after the scheduler has cancelled/joined the volume's native work. Leased candidates go
  // back to Pending and are not rejected, so a retry resumes the same jobs and misses none.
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

  // Reserves the immutable J1/materialization identity for one journal-backed session volume.
  // Repeating the call with the same identity is safe. A different fence, generation, authorization
  // epoch, digest, journal id or volume serial is refused. If an expected volume snapshot is
  // passed, a state/cursor/fence mismatch or an active traversal sets the optional
  // reservationDeferred flag. The caller can then retry, because a moving frontier is not a scan
  // error.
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

  // Records one half-open [from,to) page. Every pending queue row in the range needs at least one
  // saved disposition before the witness cursor advances. OwnedValidation needs an existing
  // candidate row in the table its candidate kind selects. Deferred/conflict obligations are kept
  // apart from the queue's applied state. Replaying a committed page is safe.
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

  // Returns the ids of the pending queue rows in one journal page. Ranges work as in
  // UsnJournal::readSince(): the start is inclusive and the returned checkpoint is an exclusive
  // end. A page with more than kMaximumJournalPageRecords pending rows fails, so the list is never
  // silently cut. Terminal rows are left out because they no longer need validation.
  [[nodiscard]] static std::optional<QVector<qint64>>
    loadPendingJournalChangeIdsForPage(
      const QSqlDatabase& database,
      qint64 sessionId,
      const QByteArray& volumeKey,
      qint64 fromUsnInclusive,
      qint64 toUsnExclusive,
      QString* errorMessage = nullptr);

  // Loads the queue rows of one half-open USN page. Returns only pending rows unless
  // includeTerminal is set, which is for replay and recovery and adds Applied and Rejected rows.
  // The witness supplies the session/volume identity and the fixed J1 fence. Read-only: it never
  // leases rows, advances a cursor or changes queue state. An oversized range fails and is never
  // silently cut.
  [[nodiscard]] static std::optional<QVector<JournalChangeDescriptor>>
    loadJournalChangeDescriptorsForPage(
      const QSqlDatabase& database,
      const JournalMaterializationWitness& expectedWitness,
      qint64 fromUsnInclusive,
      qint64 toUsnExclusive,
      int maximumCount = kMaximumJournalPageRecords,
      bool includeTerminal = false,
      QString* errorMessage = nullptr);

  // Journal successors without a directory use this lane to own resolved paths before normal cache
  // publication. Admission stores admissionScanRunId and operationId for replay/audit only.
  // leaseJournalCandidates() assigns the current worker. None of these functions creates a
  // directory, touches scan_discovery_files, advances the journal cursor or writes cache rows.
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

  // Indexed lookups for both full-path and compact leaf rows. Membership alone is not ownership.
  // Only pending/leased normal rows and private spool rows block a new journal event.
  [[nodiscard]] static std::optional<bool> hasActiveNormalJournalPathOwner(
    QSqlDatabase& database,
    qint64 sessionId,
    const DiscoveryCandidatePlanIdentity& expectedIdentity,
    const JournalCandidateRecord& candidate,
    QString* errorMessage = nullptr);

  // Looks up the saved record of one journal event before a replay admits it again. The event key
  // is unique within a session generation. The admission/operation owner is not part of the lookup,
  // so a restarted operation can adopt the same event. A missing event is a successful empty
  // result, while a non-empty error means the plan identity or query could not be validated. The
  // record is the original resolved snapshot, including its access time. Callers must not replace
  // it with metadata from a later open.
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

  // The current worker adopts pending rows no matter which admission run created them. The lease
  // run/token are written in the same transaction as the state change and must match on finish.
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

  // Returns an old lease without reauthorizing the current plan. Owning the session, generation and
  // current lease is enough to clean up after a crash or cancel without admitting new work. An
  // empty ID list returns one page for that lease. Repeat while moreLeased is true.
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

  // Marks the staged run as part of an active journal page. The marker is written in the lease
  // transaction and stays through cancellation/recovery until the page publication transaction
  // clears it. It is keyed by scanRunId, so recovery can reject partial journal stage rows before
  // the generic partial-run promotion.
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

  // Clears the marker for its own owner, either in the page publication transaction or on
  // cancellation after the staged rows were discarded. A stale owner can't clear a newer marker.
  [[nodiscard]] static bool clearJournalStageRunMarker(
    QSqlDatabase& database,
    qint64 scanRunId,
    qint64 sessionId,
    int generation,
    qint64 leaseRunId,
    const QByteArray& leaseToken,
    QString* errorMessage = nullptr,
    bool manageTransaction = true);

  [[nodiscard]] static std::optional<PreparedStageRunMarker>
    loadPreparedStageRunMarker(
      const QSqlDatabase& database,
      qint64 scanRunId,
      QString* errorMessage = nullptr);

  // Clears the marker for its own owner, and only after the run has no staged rows and none of the
  // marker's file IDs is still in state=1. A missing marker is fine. A different owner or an
  // incomplete cleanup is refused.
  [[nodiscard]] static bool clearPreparedStageRunMarker(
    QSqlDatabase& database,
    qint64 scanRunId,
    qint64 sessionId,
    int generation,
    qint64 leaseRunId,
    const QByteArray& leaseToken,
    QString* errorMessage = nullptr,
    bool manageTransaction = true);

  // Applies the page and moves the volume cursor in one transaction, so the cursor can't pass a
  // change that wasn't handled and saved.
  [[nodiscard]] static bool commitJournalPage(
    QSqlDatabase& database,
    qint64 sessionId,
    const QByteArray& volumeKey,
    const QVector<qint64>& appliedQueueIds,
    const QVector<qint64>& rejectedQueueIds,
    qint64 cursorUsn,
    QString* errorMessage = nullptr,
    bool manageTransaction = true);

  // Removes a limited number of terminal queue rows at or before a committed cursor. Pending rows
  // are never touched, so a failed or partial page still blocks the checkpoint and can be retried.
  // Safe to call repeatedly after the journal checkpoint has committed.
  [[nodiscard]] static std::optional<JournalQueuePruneResult> pruneJournalQueue(
    QSqlDatabase& database,
    qint64 sessionId,
    const QByteArray& volumeKey,
    qint64 cursorUsn,
    int maximumRows,
    QString* errorMessage = nullptr);

  // Leases only a limited prefix. A crash or startup recovery returns state-1 rows to Pending.
  // Leasing alone doesn't clear a cache-verifier finding.
  [[nodiscard]] static QVector<CacheValidationRequeueItem> leaseCacheValidationRequeue(
    QSqlDatabase& database,
    int maximumCount = kDiscoveryFileCommitBatchSize,
    QString* errorMessage = nullptr);

  // Starts one foreground scan operation. Final rejections from an older operation can be retried.
  // The coordinator calls this once per operation, so a rejected path can't loop within the same
  // scan.
  [[nodiscard]] static bool beginCacheValidationRequeueOperation(
    QSqlDatabase& database, QString* errorMessage = nullptr);

  // Accepted/rejected keys must be distinct state-1 leases owned by this scan take. Accepted rows
  // and their old findings are removed only in the transaction that publishes the validated file.
  // Rejections stay as diagnostics and can't be dispatched over and over.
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

  // Journal/traversal publication knows the real locator. Clear the old verifier rows for those
  // keys in the same transaction as the file deletion or replacement. Unrelated hard-link locators
  // are not touched.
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

  // targetDirectoryId=0 runs the startup/backlog sweep. A positive ID handles one committed
  // clean-directory completion.
  [[nodiscard]] static std::optional<SuccessfulFilePrunePageResult>
  pruneSuccessfulFileWorkPage(
    QSqlDatabase& database, qint64 sessionId, int expectedGeneration,
    qint64 targetDirectoryId, SuccessfulFilePruneCursor& cursor,
    QString* errorMessage = nullptr, int maxDirectories = 32, int maxFiles = 128);

  // Idle cleanup of the current, fully closed session. Unlike superseded GC it keeps scopes,
  // volumes and the journal checkpoint proof. Active/resumable sessions are never changed. Keep the
  // continuation between calls. It advances only after a successful commit.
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

  // Safe to call before each growth allowance. Never starts a checkpoint.
  [[nodiscard]] static bool maintainStorageReserve(
    const QString& databasePath,
    qint64 estimatedGrowthBytes,
    qint64* requiredFreeBytes = nullptr,
    QString* errorMessage = nullptr);

  // Requires kCleanupFreeSpaceFloorBytes plus the growth estimate. Reports the free bytes it
  // measured so callers can react to low space.
  [[nodiscard]] static bool maintainCleanupStorageReserve(
    const QString& databasePath,
    qint64 estimatedGrowthBytes,
    qint64* bytesAvailable = nullptr,
    QString* errorMessage = nullptr);

#ifdef FS_DEDUP_TESTING_STORAGE_RESERVE
  static void setStorageAvailableBytesForTesting(std::optional<qint64> bytes);
#endif

  // Pure, saturating admission estimate for the two-slot rolling pipeline. Predicted Head WAL
  // growth is max(32 MiB, 1.5 * p95 bytes/row * target). Until there are measurements, a fixed
  // conservative p95 is used.
  [[nodiscard]] static RollingSlotResourceAdmission evaluateRollingSlotAdmission(
    qint64 currentWalBytes,
    qint64 targetCandidatesPerSlot,
    qint64 observedP95WalBytesPerRow = 0,
    qint64 observedP95CandidateBytes = 0);

  // Admission depends on this size, so a WAL file that exists but can't be read, or isn't a regular
  // file, is an error and doesn't count as zero bytes.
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

  // Call at a safe point before a Head commit. Checkpoints only if the predicted WAL after the
  // commit would reach the warning threshold. A pinned reader is a hard failure, and the caller
  // must stop before publishing the slot.
  [[nodiscard]] static bool prepareWalForRollingCommit(
    QSqlDatabase& database,
    const QString& databasePath,
    qint64 targetCandidates,
    qint64 observedP95WalBytesPerRow = 0,
    RollingSlotResourceAdmission* admission = nullptr,
    QString* errorMessage = nullptr);

  // Detailed form for the rolling worker. A pinned WAL snapshot means a reader is in the way and
  // the call can be retried. It is neither an ordinary resource rejection nor a scan error. The
  // bool version above is for callers and tests that only need fail/continue.
  [[nodiscard]] static RollingWalPreparationResult prepareWalForRollingCommitDetailed(
    QSqlDatabase& database,
    const QString& databasePath,
    qint64 targetCandidates,
    qint64 observedP95WalBytesPerRow = 0);

  // Runs a full checkpoint, then one superseded-session GC page. The caller should retry the
  // 2,048-row disk admission once and, if the reserve is still unsafe, pause with the partial
  // results saved.
  [[nodiscard]] static RollingStoragePressureReliefResult
    relieveRollingSlotStoragePressure(
      QSqlDatabase& database,
      const QString& databasePath,
      qint64 currentSessionId,
      int maximumGcRows = kMaximumSupersededSessionGcRows);

  // Separate so callers can run WAL work only at a committed Head-slot boundary, after stale
  // readers are gone.
  [[nodiscard]] static bool maintainWalAtHeadBoundary(
    QSqlDatabase& database,
    const QString& databasePath,
    QString* errorMessage = nullptr);
};

}  // namespace dedup
