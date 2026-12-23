#pragma once

#include "DatabaseSchema.h"
#include "DatabaseStorageLocation.h"
#include "DurableScanState.h"
#include "FileIdentity.h"
#include "PathUtils.h"
#include "ScanTypes.h"

#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QByteArray>
#include <QtCore/QVector>
#include <QtSql/QSqlDatabase>
#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>

class DatabaseManager
{
public:
  // Larger change sets fall back to rebuilding the duplicate-group summary.
  static constexpr int kMaxSummaryPatchGroups = 1024;
  // Schema version for persisted group_summary.summary_meta (v2 adds Overview aggregates).
  static constexpr int kGroupsSummaryMetaSchemaVersion = 2;

  enum class InitializeMode : std::uint8_t
  {
    Full,
    OpenExistingSchema,
    ReadOnlyExistingSchema,
  };

  enum class CleanResetConfirmation : std::uint8_t
  {
    NotConfirmed,
    Confirmed,
  };

  struct SchemaUpgradeInfo
  {
    bool resetRequired = false;
    qint64 scanCacheBytes = 0;
    int sourceSchemaVersion = 0;
  };

  struct CleanResetResult
  {
    bool resetPerformed = false;
    qint64 removedScanCacheBytes = 0;
    int preservedTrashOperations = 0;
    int preservedTrashItems = 0;
    // Set when SQLite could not read the old cache. The file stays here, journal included.
    QString damagedDatabasePath;
    // Recycle Bin moves that only the journal in damagedDatabasePath still knows about.
    int unfinishedTrashOperations = 0;
  };

  struct StorageObjectFootprint
  {
    QString name;
    QString type;
    qint64 bytes = -1;
    qint64 rows = -1;
  };

  // Read-only snapshot of the scan cache's storage. Object sizes come from SQLite dbstat when
  // available, otherwise from limited row samples labelled "table (estimated)" or "index
  // (estimated)". Summary-only requests never count rows or read table/index pages.
  struct StorageDiagnostics
  {
    bool available = false;
    bool summaryComplete = false;
    bool detailsRequested = false;
    bool detailsComplete = false;
    bool retentionRequested = false;
    dedup::StorageRetentionPage retention;
    qint64 measuredAtMs = 0;
    QString databasePath;
    qint64 mainBytes = 0;
    qint64 walBytes = 0;
    qint64 shmBytes = 0;
    qint64 journalBytes = 0;
    qint64 pageSize = 0;
    qint64 pageCount = 0;
    qint64 freelistPages = 0;
    qint64 allocatedBytes = 0;
    qint64 reclaimableBytes = 0;
    int autoVacuumMode = 0;
    int schemaVersion = 0;
    qint64 discoverySessions = -1;
    qint64 resumableSessions = -1;
    qint64 retiredSessions = -1;
    qint64 discoverySpoolRows = -1;
    qint64 discoveryFileRows = -1;
    qint64 discoveryDirectoryRows = -1;
    qint64 validationStateRows = -1;
    qint64 canonicalFileRows = -1;
    bool objectBreakdownAvailable = false;
    QVector<StorageObjectFootprint> largestObjects;
    QString objectBreakdownError;
    QString errorMessage;
  };

  struct CompactResult
  {
    bool compacted = false;
    qint64 sourceBytes = 0;
    qint64 compactedBytes = 0;
    qint64 reclaimedBytes = 0;
    qint64 requiredFreeBytes = 0;
    qint64 availableFreeBytes = -1;
    QString errorMessage;
  };

  struct IncrementalVacuumResult;
  struct IncrementalVacuumOptions
  {
    // Zero keeps the page/byte-only budget of Optimize storage.
    qint64 maximumElapsedMs = 0;
    const std::atomic_bool* cancellationToken = nullptr;
    // Finish the checkpoint deferred by a committed vacuum, even if that one used up the last
    // freelist page.
    bool checkpointOnly = false;
    // The defaults give a slice of 4,096 pages / 16 MiB. Optimize storage raises it to 16,384 pages
    // / 64 MiB.
    int maximumPagesCap = 4096;
    qint64 maximumBytes = 16LL * 1024LL * 1024LL;
  };

  DatabaseManager();
  explicit DatabaseManager(QString databasePath);
  ~DatabaseManager();
  DatabaseManager(const DatabaseManager&) = delete;
  DatabaseManager& operator=(const DatabaseManager&) = delete;
  DatabaseManager(DatabaseManager&&) = delete;
  DatabaseManager& operator=(DatabaseManager&&) = delete;

  bool initialize(
    QString* errorMessage = nullptr,
    InitializeMode mode = InitializeMode::Full,
    const std::atomic_bool* cancelToken = nullptr);
  void close();
  [[nodiscard]] QString databasePath() const;
  [[nodiscard]] QString defaultDatabasePath() const;
  [[nodiscard]] QString databaseStorageManifestPath() const;
  [[nodiscard]] qint64 databaseFootprintBytes() const;
  [[nodiscard]] static StorageDiagnostics inspectStorageAtPath(
    const QString& databasePath, int largestObjectLimit = 12, bool includeDetails = true,
    qint64 retentionBeforeSessionId = -1);
  bool rebindDatabasePath(const QString& databasePath, QString* errorMessage = nullptr);
  [[nodiscard]] dedup::SchemaMaintenanceStatus schemaMaintenanceStatus() const;
  [[nodiscard]] SchemaUpgradeInfo schemaUpgradeInfo() const;
  [[nodiscard]] std::optional<dedup::DiscoverySession>
    latestDurableScanSession(QString* errorMessage = nullptr) const;
  [[nodiscard]] std::optional<dedup::DiscoveryConfigurationStatus> classifyDurableScanConfiguration(
    const dedup::DiscoverySessionSeed& desired, QString* errorMessage = nullptr) const;
  // Confirmed clean reset: drops scan, hash, frontier and validation state and keeps only the Trash
  // journal. Changes nothing unless the caller passes CleanResetConfirmation::Confirmed.
  bool resetScanCache(
    CleanResetConfirmation confirmation,
    CleanResetResult* result = nullptr,
    QString* errorMessage = nullptr);
  // Also true when only the leftovers of an interrupted reset exist.
  [[nodiscard]] static bool resetStateExistsAtPath(const QString& databasePath);
  // Takes the sidecars and the leftovers of an interrupted reset along. All or nothing.
  static bool renameDamagedDatabase(
    const QString& path, QString* keptPath, QString* errorMessage);
  static bool resetScanCacheAtPath(
    const QString& databasePath,
    CleanResetConfirmation confirmation,
    CleanResetResult* result = nullptr,
    QString* errorMessage = nullptr);
  // A reset or compaction keeps its rollback copy until the new main has been reopened and
  // validated. These helpers check its identity before touching it, and startup recovery and
  // failure paths use them too. They never touch the profile database.
  [[nodiscard]] static bool finalizeResetDatabaseBackupAtPath(
    const QString& databasePath,
    QString* errorMessage = nullptr,
    const dedup::PhysicalFileIdentity* expectedPublishedIdentity = nullptr,
    const dedup::PhysicalFileIdentity* expectedBackupIdentity = nullptr);
  [[nodiscard]] static bool restoreResetDatabaseBackupAtPath(
    const QString& databasePath,
    QString* errorMessage = nullptr,
    const dedup::PhysicalFileIdentity* expectedPublishedIdentity = nullptr,
    const dedup::PhysicalFileIdentity* expectedBackupIdentity = nullptr);
  [[nodiscard]] static IncrementalVacuumResult incrementalVacuumAtSafeBoundary(
    QSqlDatabase& db, int maximumPages = 4096);
  [[nodiscard]] static IncrementalVacuumResult incrementalVacuumAtSafeBoundary(
    QSqlDatabase& db, int maximumPages, const IncrementalVacuumOptions& options);
  [[nodiscard]] static CompactResult compactScanCacheAtPath(
    const QString& databasePath,
    CleanResetConfirmation confirmation,
    qint64 operatingReserveBytes = dedup::kDatabaseFreeSpaceReserveBytes);
  [[nodiscard]] bool hasCompletedScanRuns() const;
  // Empty when the results revision is unavailable.
  [[nodiscard]] QByteArray resultsLineage() const;
  [[nodiscard]] bool hasPartialResults() const;
  [[nodiscard]] static bool hasPartialResultsFromDatabase(const QSqlDatabase& db);

  struct CacheValidationRow
  {
    // Stable files.file_id. Cursors call it rowId.
    qint64 rowId = 0;
    qint64 fileId = 0;
    QString path;
    QByteArray pathKey;
    qint64 sizeBytes = 0;
    quint64 volumeSerial = 0;
    QByteArray physicalFileId;
    qint64 changeTime100ns = 0;
    quint64 linkCount = 0;
    quint32 reparseTag = 0;
    qint64 createdMs = 0;
    qint64 modifiedMs = 0;
    qint64 accessedMs = 0;
    quint32 attributes = 0;
    int mediaType = 0;
    // Cursor fields, kept after the query is finalized.
    qint64 lastAttemptMs = 0;
    qint64 lastSuccessfulMs = 0;
    qint64 firstIndexedMs = 0;
    qint64 lastSeenRun = 0;
  };

  struct CacheCleanupResult
  {
    int checkedPaths = 0;
    int removedPaths = 0;
    int changedPaths = 0;
    int unresolvedPaths = 0;
    bool moreRemaining = false;
    bool cancelled = false;
    QString resumeAfterPathKey;
    QByteArray resumeAfterPathKeyBlob;
    // The stable files.file_id as tie-breaker, despite the name. Never an implicit SQLite rowid.
    qint64 resumeAfterRowId = 0;
    qint64 resumeAfterLastAttemptMs = 0;
    qint64 resumeAfterLastSuccessfulMs = 0;
    qint64 resumeAfterFirstIndexedMs = 0;
    QString errorMessage;
    qint64 validationRunId = 0;
    qint64 targetGeneration = 0;
    QStringList stalePathKeys;
    QStringList excludedPathKeys;
    QStringList changedPathKeys;
    QStringList verifiedPathKeys;
    struct ContentRecheckProof
    {
      CacheValidationRow expected;
      dedup::DuplicateGroup group;
      QByteArray digest;
      dedup::PhysicalFileIdentity observed;
    };
    QVector<ContentRecheckProof> contentRechecks;
    // Group verification never treats metadata drift alone as changed content.
    bool groupVerification = false;
    bool preserveUncertainRows = false;
    QStringList deferredPathKeys;
    QString deferredReason;
    // Path and group keys changed by the atomic publish. Use these to refresh results. The path
    // lists above are only for display.
    QVector<QByteArray> affectedPathKeys;
    QStringList affectedDuplicateGroupKeys;
    int malformedRowsRemoved = 0;
    qint64 duplicateGroupCountDelta = 0;

    struct DuplicateGroupImpact
    {
      QString groupKey;
      QString hashHex;
      qint64 sizeBytes = 0;
      int mediaType = 0;
      int width = -1;
      int height = -1;
      qint64 occurrencesBefore = 0;
      qint64 occurrencesAfter = 0;
    };
    QVector<DuplicateGroupImpact> affectedDuplicateGroups;

    enum class FindingReason : std::uint8_t
    {
      Missing = 0,
      Unavailable = 1,
      Changed = 2,
      CloudPlaceholder = 3,
      Ambiguous = 4,
      Excluded = 5,
    };

    struct Finding
    {
      QByteArray pathKey;
      QString path;
      QByteArray scopePathKey;
      QString scopeLocator;
      FindingReason reason{FindingReason::Unavailable};
      QString detail;
    };
    QVector<Finding> unresolvedFindings;

    struct SweepProgress
    {
      QByteArray scopePathKey;
      QString scopeLocator;
      QByteArray cursorPathKey;
      qint64 cursorRowId = 0;
      qint64 checkedPaths = 0;
      qint64 removedPaths = 0;
      qint64 changedPaths = 0;
      qint64 unresolvedPaths = 0;
      bool completed = false;
      bool moreRemaining = false;
      QString lastError;
    };
    QVector<SweepProgress> sweepProgress;

    struct SweepSeed
    {
      QByteArray scopePathKey;
      QString scopeLocator;
      quint64 rootVolumeSerial = 0;
      QByteArray rootFileId;
      bool authorized = false;
      QString lastError;
    };
    QVector<SweepSeed> sweepSeeds;
  };

  // Saved sweep state per scope. Separate from the scan frontier, so an idle verifier can stop and
  // resume without checking the same cache rows again.
  enum class CacheValidationSweepState : std::uint8_t
  {
    Idle = 0,
    Running = 1,
    Complete = 2,
  };

  struct CacheValidationScopeSummary
  {
    QByteArray scopePathKey;
    QString scopeLocator;
    CacheValidationSweepState state{CacheValidationSweepState::Idle};
    QByteArray cursorPathKey;
    // files.file_id as tie-breaker, despite the name.
    qint64 cursorRowId = 0;
    qint64 lastStartedMs = 0;
    qint64 lastCompletedMs = 0;
    qint64 checkedCount = 0;
    qint64 removedCount = 0;
    qint64 changedCount = 0;
    qint64 unresolvedCount = 0;
    qint64 activeFindingCount = 0;
    QString lastError;
    bool available = false;
  };

  struct CacheValidationSummaryResult
  {
    bool schemaAvailable = false;
    QVector<CacheValidationScopeSummary> scopes;
    QString errorMessage;
  };

  // Saved state of a full verification run started by the user. cursorRowId is a files.file_id
  // (INTEGER PRIMARY KEY), never an implicit SQLite rowid.
  enum class CacheValidationRunMode : std::uint8_t
  {
    AutomaticSlice = 0,
    ManualFull = 1,
  };

  enum class CacheValidationRunState : std::uint8_t
  {
    Idle = 0,
    Preparing = 1,
    Running = 2,
    Pausing = 3,
    Paused = 4,
    Cancelling = 5,
    Interrupted = 6,
    Completed = 7,
    CompletedWithIssues = 8,
    Failed = 9,
    Superseded = 10,
  };

  enum class CacheValidationRunOrdering : std::uint8_t
  {
    Canonical = 0,
    OldestFirst = 1,
  };

  struct CacheValidationFileState
  {
    // files.file_id, the only identity saved with the state. The physical file identity is in
    // CacheValidationRow.
    qint64 fileId = 0;
    // For callers that only have a path key: leave fileId at zero and DatabaseManager looks it up
    // in files before writing. Never stored.
    QByteArray pathKey;
    quint64 volumeSerial = 0;
    qint64 firstIndexedMs = 0;
    qint64 lastAttemptMs = 0;
    qint64 lastSuccessfulMs = 0;
    qint64 lastManualRunId = 0;
  };

  struct CacheValidationRunRecord
  {
    qint64 id = 0;
    QByteArray configurationDigest;
    qint64 targetGeneration = 0;
    CacheValidationRunMode mode{CacheValidationRunMode::ManualFull};
    CacheValidationRunOrdering ordering{CacheValidationRunOrdering::OldestFirst};
    CacheValidationRunState state{CacheValidationRunState::Idle};
    qint64 createdMs = 0;
    qint64 startedMs = 0;
    qint64 updatedMs = 0;
    qint64 finishedMs = 0;
    qint64 checkedCount = 0;
    qint64 remainingCount = -1;
    qint64 removedCount = 0;
    qint64 changedCount = 0;
    qint64 unresolvedCount = 0;
    QByteArray currentScopePathKey;
    QString lastError;
  };

  enum class CacheValidationOrderingLane : std::uint8_t
  {
    Untracked = 0,
    Timestamped = 1,
  };

  enum class CacheValidationTimestampLane : std::uint8_t
  {
    NeverSuccessfullyVerified = 0,
    SuccessfullyVerified = 1,
  };

  struct CacheValidationRunScopeRecord
  {
    qint64 runId = 0;
    QByteArray scopePathKey;
    QString scopeLocator;
    quint64 rootVolumeSerial = 0;
    QByteArray rootFileId;
    CacheValidationOrderingLane orderingLane{CacheValidationOrderingLane::Untracked};
    CacheValidationTimestampLane timestampLane{
      CacheValidationTimestampLane::NeverSuccessfullyVerified};
    QByteArray cursorPathKey;
    qint64 cursorRowId = 0;
    qint64 cursorLastAttemptMs = 0;
    qint64 cursorLastSuccessfulMs = 0;
    qint64 cursorFirstIndexedMs = 0;
    CacheValidationRunState state{CacheValidationRunState::Idle};
    qint64 checkedCount = 0;
    qint64 remainingCount = -1;
    qint64 removedCount = 0;
    qint64 changedCount = 0;
    qint64 unresolvedCount = 0;
    qint64 lastAttemptMs = 0;
    qint64 completedMs = 0;
    QString lastError;
  };

  struct CacheValidationCountRequest
  {
    qint64 runId = 0;
    qint64 targetGeneration = 0;
    CacheValidationOrderingLane lane{CacheValidationOrderingLane::Untracked};
    // Selects rows with no known volume, or whose state comes from a different physical volume than
    // the authorized root.
    bool untrackedOnly = false;
    CacheValidationTimestampLane timestampLane{
      CacheValidationTimestampLane::NeverSuccessfullyVerified};
    QByteArray scopePathKeyPrefix;
    quint64 volumeSerial = 0;
    // Rows belong to the most specific scope. Counting has to use the same exclusions as paging, or
    // overlapping scopes inflate the run total and the remaining count.
    QVector<QByteArray> excludedScopePathKeyPrefixes;
  };

  struct CacheValidationCountResult
  {
    qint64 count = 0;
    bool complete = false;
    bool cancelled = false;
    QString errorMessage;
  };

  struct CacheValidationObservation
  {
    dedup::LocalFileState state = dedup::LocalFileState::Unknown;
    bool metadataMatches = false;
    CacheCleanupResult::FindingReason reason =
      CacheCleanupResult::FindingReason::Unavailable;
    QString detail;
    QByteArray scopePathKey;
    QString scopeLocator;
  };

  using CacheValidationProbe =
    std::function<CacheValidationObservation(const CacheValidationRow& row)>;

  struct CacheCleanupOptions
  {
    // A separate browsing cursor. It never takes over the scope sweep position.
    std::optional<dedup::DuplicateGroup> duplicateGroup;
    int maxCheckedPaths = -1;
    qint64 maxElapsedMs = -1;
    QString resumeAfterPathKey;
    QByteArray resumeAfterPathKeyBlob;
    // Stable files.file_id as tie-breaker, despite the name.
    qint64 resumeAfterRowId = 0;
    // When set, scan only one scope's key range, [prefix, prefix+0xff). Paging stays on
    // `(path_key,file_id)` and never falls back to text LIKE.
    QByteArray scopePathKeyPrefix;
    // Manual full verification may pick the untracked or timestamped lane. Automatic cleanup keeps
    // the defaults.
    CacheValidationOrderingLane orderingLane{CacheValidationOrderingLane::Untracked};
    CacheValidationTimestampLane timestampLane{
      CacheValidationTimestampLane::NeverSuccessfullyVerified};
    qint64 targetGeneration = 0;
    quint64 volumeSerial = 0;
    // More specific scopes are left out of a broad parent lane, so each row is verified once, by
    // its most specific scope.
    QVector<QByteArray> excludedScopePathKeyPrefixes;
    // Manual verification may ask for oldest first over the validation-state lanes. When false,
    // rows come in path-key order.
    bool prioritizeOldest = false;
    qint64 validationRunId = 0;
    qint64 resumeAfterLastAttemptMs = 0;
    qint64 resumeAfterLastSuccessfulMs = 0;
    qint64 resumeAfterFirstIndexedMs = 0;
    QVector<CacheCleanupResult::SweepSeed> sweepSeeds;
  };

  // Result of removing rows indexed below a protected Windows root. Only the SQLite cache, frontier
  // and archive change. Files on disk are never opened, moved or deleted. `moreRemaining` lets idle
  // maintenance yield between small writer transactions.
  struct IntrinsicProtectedPruneResult
  {
    int cacheRowsRemoved = 0;
    int frontierRowsRemoved = 0;
    int issueRowsRemoved = 0;
    bool moreRemaining = false;
    QString errorMessage;
  };

  struct WalCheckpointResult
  {
    qint64 walBytesBefore = 0;
    qint64 walBytesAfter = 0;
    int logFrames = 0;
    int checkpointedFrames = 0;
    bool attempted = false;
    bool escalatedToTruncate = false;
    bool busy = false;
    QString blocker;
    QString errorMessage;
  };

  struct IncrementalVacuumResult
  {
    bool attempted = false;
    bool completed = false;
    bool yielded = false;
    bool cancelled = false;
    bool checkpointPending = false;
    // First real page attempt. Checkpoints and BEGIN before it do not start the automatic
    // reclamation cooldown.
    qint64 startedAtMs = 0;
    int requestedPages = 0;
    qint64 pageSize = 0;
    qint64 freelistPagesBefore = 0;
    qint64 freelistPagesAfter = 0;
    qint64 reclaimedBytes = 0;
    WalCheckpointResult checkpoint;
    QString errorMessage;
  };

  // Called only from the writer, between batches when foreground work is safe. Runs a passive
  // checkpoint first and tries TRUNCATE only when every frame was checkpointed and the WAL is still
  // over its configured limit.
  [[nodiscard]] static WalCheckpointResult checkpointWalAtSafeBoundary(
    QSqlDatabase& db, qint64 maximumWalBytes = 512LL * 1024LL * 1024LL);

  enum class DirectoryIssueSessionFilter : std::uint8_t
  {
    Current,
    History,
  };

  enum class DirectoryIssueActivityFilter : std::uint8_t
  {
    Active,
    Excluded,
    All,
  };

  struct DirectoryIssuePageRequest
  {
    qint64 currentSessionId = 0;
    DirectoryIssueSessionFilter sessionFilter = DirectoryIssueSessionFilter::Current;
    DirectoryIssueActivityFilter activityFilter = DirectoryIssueActivityFilter::Active;
    QString searchText;
    QString scopeLocator;
    int reasonCategory = -1;
    qint64 beforeLastSeenMs = 0;
    qint64 beforeId = 0;
    int pageSize = 100;
    QStringList enabledExcludedScopes;
  };

  struct DirectoryIssueRecord
  {
    qint64 id = 0;
    qint64 sessionId = 0;
    int scopeOrdinal = 0;
    QByteArray scopePathKey;
    QByteArray directoryPathKey;
    QString scopeLocator;
    QString directoryLocator;
    dedup::DirectoryIssueReasonCategory reasonCategory = dedup::DirectoryIssueReasonCategory::Other;
    QString reason;
    qint64 firstSeenMs = 0;
    qint64 lastSeenMs = 0;
    qint64 occurrenceCount = 0;
    int failureCode = -1;
    int failureOperation = -1;
    int nativeErrorDomain = 0;
    quint32 nativeError = 0;
    qint64 retryCount = 0;
    qint64 lastRetryMs = 0;
    int resolution = static_cast<int>(dedup::DirectoryIssueResolution::Active);
    qint64 resolvedMs = 0;
    QString failureDetail;
    bool excluded = false;
  };

  struct DirectoryIssuePage
  {
    QVector<DirectoryIssueRecord> rows;
    bool hasMore = false;
    qint64 nextLastSeenMs = 0;
    qint64 nextId = 0;
    qint64 matchingCount = 0;
    qint64 activeCount = 0;
    qint64 totalHistoryCount = 0;
    QString errorMessage;
  };

  // Small aggregate for the Scan Issues badge and other live status. Unlike DirectoryIssuePage it
  // skips the archive ordering and loads no page rows. The active count covers the resolved current
  // session and leaves out excluded locations.
  struct DirectoryIssueCounts
  {
    qint64 activeCount = 0;
    qint64 totalHistoryCount = 0;
    QString errorMessage;
    // The badge needs only activeCount. The issues dialog asks for the full history total, which
    // costs more. When this is false, a zero totalHistoryCount was not measured.
    bool historyCountIncluded = true;
  };

  struct ScopeLocatorExclusion
  {
    // In-memory copy of a profile exclusion, for the issue and archive code. ProfileStateStore owns
    // the saved one.
    QString path;
    QString anchorScope;
    qint64 sourceIssueId = 0;
    qint64 createdMs = 0;
    bool enabled = true;
  };

  [[nodiscard]] static DirectoryIssuePage loadDirectoryIssuePageFromDatabase(
    const QSqlDatabase& db, const DirectoryIssuePageRequest& request);
  [[nodiscard]] static DirectoryIssuePage loadDirectoryIssuePageFromPath(
    const QString& databasePath, const DirectoryIssuePageRequest& request);
  [[nodiscard]] static DirectoryIssueCounts countDirectoryIssuesFromDatabase(
    const QSqlDatabase& db,
    qint64 currentSessionId = 0,
    const QStringList& enabledExcludedScopes = {},
    bool includeHistory = true);
  [[nodiscard]] static DirectoryIssueCounts countDirectoryIssuesFromPath(
    const QString& databasePath,
    qint64 currentSessionId = 0,
    const QStringList& enabledExcludedScopes = {},
    bool includeHistory = true);
  [[nodiscard]] static std::optional<DirectoryIssueRecord> loadDirectoryIssueByIdFromDatabase(
    const QSqlDatabase& db,
    qint64 issueId,
    QString* errorMessage = nullptr,
    const QStringList& enabledExcludedScopes = {});
  [[nodiscard]] static std::optional<DirectoryIssueRecord> loadDirectoryIssueByIdFromPath(
    const QString& databasePath,
    qint64 issueId,
    QString* errorMessage = nullptr,
    const QStringList& enabledExcludedScopes = {});
  [[nodiscard]] static qint64 countActiveDirectoryIssueDescendantsFromDatabase(
    const QSqlDatabase& db,
    const QString& parentLocator,
    qint64 currentSessionId = 0,
    QString* errorMessage = nullptr,
    const QStringList& enabledExcludedScopes = {});
  [[nodiscard]] static qint64 countActiveDirectoryIssueDescendantsFromPath(
    const QString& databasePath,
    const QString& parentLocator,
    qint64 currentSessionId = 0,
    QString* errorMessage = nullptr,
    const QStringList& enabledExcludedScopes = {});
  static bool clearDirectoryIssueHistoryFromDatabase(
    QSqlDatabase& db,
    QString* errorMessage = nullptr,
    bool manageTransaction = true,
    qint64 currentSessionId = 0,
    const QStringList& enabledExcludedScopes = {},
    const std::atomic_bool* cancelToken = nullptr);

  [[nodiscard]] static QVector<dedup::DuplicateGroup> loadDuplicateGroupsFromDatabase(
    const QSqlDatabase& db,
    dedup::MediaMode mode,
    const QStringList& scopes = {},
    const QStringList& excludedScopes = {},
    int maxGroups = -1,
    QString* errorMessage = nullptr,
    const std::atomic_bool* cancelToken = nullptr,
    int groupSort = 0,
    int offsetGroups = 0,
    qint64* totalGroupCount = nullptr,
    bool includeTotalGroupCount = true,
    int minimumCopies = 2,
    qint64* matchingGroupCount = nullptr,
    const QString& searchQuery = {});
  // One results_revision_log row: a logged writer moved the token from base to
  // end and changed only the groups in keys (nullopt = unfinished or unknown).
  struct ResultsRevisionLink
  {
    qint64 base = 0;
    std::optional<qint64> end;
    std::optional<QStringList> keys;
  };
  // Lets a later session reuse a saved summary. Read in the build or adopt snapshot. All fields are
  // empty when the results revision is unavailable.
  struct GroupsSummaryStamp
  {
    QString viewKey;
    std::optional<qint64> revision;
    // readResultsRevisionLinks() in the same snapshot.
    QVector<ResultsRevisionLink> links;
  };
  // Every log row in seq order; empty when the table is absent.
  [[nodiscard]] static QVector<ResultsRevisionLink> readResultsRevisionLinks(const QSqlDatabase& db);
  // Sorted union of the groups changed between the two tokens, or nullopt unless every token change
  // in between is one finished logged link. Empty list when stamp == current.
  [[nodiscard]] static std::optional<QStringList> chainResultsRevision(
    qint64 stamp, qint64 current, const QVector<ResultsRevisionLink>& links);
  // Appends "step1=", "step2=", "index=" and "meta=" millisecond pairs to phaseTimings as each
  // phase finishes. durableStamp() is stored beside the key. Without it the summary can never be
  // adopted.
  [[nodiscard]] static bool buildDuplicateGroupsSummaryFromDatabase(
    const QSqlDatabase& db, const QString& manifestPath, const std::function<QString()>& snapshotCacheKey,
    dedup::MediaMode mode, const QStringList& scopes, const QStringList& excludedScopes,
    QString* errorMessage, const std::atomic_bool* cancelToken, QStringList* phaseTimings = nullptr,
    int indexedSort = 0, const std::function<GroupsSummaryStamp()>& durableStamp = {});
  // Re-stamps an existing summary with snapshotCacheKey(). In session (its key equals
  // baseCacheKey()) it recomputes the listed group signatures. When logged links lead from its
  // stored stamp to durableStamp() (adopt) it also recomputes the groups of those links. The
  // durable stamp moves only along such a chain and is cleared otherwise.
  // Returns false and leaves the summary unchanged when neither applies. Appends "patch=<ms>" when
  // in session, else "adopt=<ms>".
  [[nodiscard]] static bool patchDuplicateGroupsSummaryInDatabase(
    const QSqlDatabase& db, const QString& manifestPath,
    const std::function<QString()>& baseCacheKey,
    const std::function<QString()>& snapshotCacheKey, const QStringList& groupKeys,
    dedup::MediaMode mode, const QStringList& scopes, const QStringList& excludedScopes,
    QString* errorMessage, const std::atomic_bool* cancelToken, QStringList* phaseTimings = nullptr,
    const std::function<GroupsSummaryStamp()>& durableStamp = {});
  // SHA-256 over all SQL text that shapes a saved summary: the candidate pass, the build and patch
  // aggregates, the summary DDL, the sort orders and the scope LIKE patterns the aggregates bind.
  [[nodiscard]] static QByteArray duplicateGroupsSummaryFingerprint(
    const QSqlDatabase& db, dedup::MediaMode mode, const QStringList& scopes,
    const QStringList& excludedScopes);
  [[nodiscard]] static QVector<dedup::DuplicateGroup> loadDuplicateGroupsSummaryFromDatabase(
    const QSqlDatabase& db, int maxGroups, int offsetGroups, int groupSort,
    QString* errorMessage, const std::atomic_bool* cancelToken,
    int minimumCopies = 2, qint64* matchingGroupCount = nullptr,
    dedup::MediaMode mode = dedup::MediaMode::Both,
    const QString& searchQuery = {});
  [[nodiscard]] static QVector<dedup::DuplicateFile> loadFilesForGroupFromDatabase(
    const QSqlDatabase& db,
    const dedup::DuplicateGroup& group,
    const QStringList& scopes = {},
    const QStringList& excludedScopes = {},
    int maxFiles = -1,
    QString* errorMessage = nullptr,
    const std::atomic_bool* cancelToken = nullptr);
  using DuplicateFileBatchConsumer =
    std::function<bool(QVector<dedup::DuplicateFile>&& files)>;
  // Streams one duplicate group without loading all of it into memory. Uses the same finished-run,
  // path-identity, scope and exclusion filters as the normal selected-file query.
  [[nodiscard]] static bool streamFilesForGroupFromDatabase(
    const QSqlDatabase& db,
    const dedup::DuplicateGroup& group,
    const QStringList& scopes,
    const QStringList& excludedScopes,
    int batchSize,
    const DuplicateFileBatchConsumer& consumer,
    QString* errorMessage = nullptr,
    const std::atomic_bool* cancelToken = nullptr,
    int maxFiles = -1);
  [[nodiscard]] static QStringList validateTrashCandidatesFromDatabase(
    const QSqlDatabase& db,
    const QStringList& paths,
    const std::atomic_bool* cancelToken = nullptr);
  static bool deleteFilesByPathFromDatabase(
    QSqlDatabase& db,
    const QStringList& paths,
    QString* errorMessage = nullptr,
    const std::atomic_bool* cancelToken = nullptr,
    bool manageTransaction = true,
    QStringList* deletedGroupKeys = nullptr);
  // The exact SQL the production functions prepare, for EXPLAIN QUERY PLAN tests.
  [[nodiscard]] static QString deleteFilesByPathSqlForTesting(
    int placeholderCount, bool returnGroupSignatures);
  [[nodiscard]] static QString validateTrashCandidatesSqlForTesting(
    const QSqlDatabase& db, int placeholderCount);
  [[nodiscard]] static QString validateTrashCandidateGroupCountSqlForTesting(
    const QSqlDatabase& db, int signatureCount);
  [[nodiscard]] static QString hasPartialResultsMarkerSqlForTesting();
  enum class DuplicateGroupsAggregateSource
  {
    Files,
    // Full summary build: scan every file row once and probe its candidate.
    SummaryCandidates,
    // Summary patch: drive from a few exact signatures through the group index.
    SummaryPatchSignatures,
  };
  [[nodiscard]] static QString duplicateGroupsAggregateSqlForTesting(
    const QSqlDatabase& db, dedup::MediaMode mode,
    DuplicateGroupsAggregateSource source = DuplicateGroupsAggregateSource::Files,
    const QStringList& scopes = {}, const QStringList& excludedScopes = {});
  static bool deleteFilesUnderScopesChunkFromDatabase(
    QSqlDatabase& db,
    const QStringList& scopes,
    int maxRows,
    int* deletedRows = nullptr,
    bool* moreRemaining = nullptr,
    QString* errorMessage = nullptr,
    const std::atomic_bool* cancelToken = nullptr);
  static int deleteInvalidCacheRowsFromDatabase(
    QSqlDatabase& db,
    int maxRows,
    QString* errorMessage = nullptr,
    const std::atomic_bool* cancelToken = nullptr);
  [[nodiscard]] static IntrinsicProtectedPruneResult
    pruneIntrinsicProtectedRowsFromDatabase(
      QSqlDatabase& db,
      int maxRows,
      QString* errorMessage = nullptr,
      const std::atomic_bool* cancelToken = nullptr);
  // Verifies one limited page of cache rows in path-key order. The callback runs after the row was
  // read from SQLite and has to do any secure, no-follow file check itself. A missing row may be
  // deleted only if the callback has proven the containing scope online. Unknown and
  // CloudPlaceholder rows are kept and archived.
  [[nodiscard]] static CacheCleanupResult verifyStaleCacheRowsFromDatabase(
    QSqlDatabase& db,
    const std::atomic_bool* cancelToken,
    const CacheValidationProbe& probe,
    const std::function<void(int, int)>& progressCallback,
    const CacheCleanupOptions& options);
  static bool applyCacheValidationResultToDatabase(
    QSqlDatabase& db,
    const CacheCleanupResult& result,
    QString* errorMessage = nullptr,
    const std::atomic_bool* cancelToken = nullptr,
    CacheCleanupResult* publication = nullptr,
    bool manageTransaction = true);

  [[nodiscard]] static CacheValidationSummaryResult loadCacheValidationScopeSummariesFromDatabase(
    const QSqlDatabase& db,
    const std::atomic_bool* cancelToken = nullptr);

  static bool upsertCacheValidationFileStateToDatabase(
    QSqlDatabase& db,
    const CacheValidationFileState& state,
    QString* errorMessage = nullptr,
    bool manageTransaction = true);
  // Records a finished secure validation by path key. Leaves first_indexed_ms unknown, because only
  // the scan publication helper below can tell a new or replaced row.
  static bool markCacheValidationPathsVerifiedToDatabase(
    QSqlDatabase& db,
    const QVector<QByteArray>& pathKeys,
    qint64 validationMs,
    qint64 manualRunId = 0,
    QString* errorMessage = nullptr,
    const std::atomic_bool* cancelToken = nullptr,
    bool manageTransaction = true);
  // Set-based version for scan publication. Updates every securely accepted row of one scan-stage
  // run without loading millions of path keys.
  static bool markCacheValidationScanRunVerifiedToDatabase(
    QSqlDatabase& db,
    qint64 scanRunId,
    qint64 validationMs,
    qint64 manualRunId = 0,
    QString* errorMessage = nullptr,
    const std::atomic_bool* cancelToken = nullptr,
    bool manageTransaction = true);

  static bool createCacheValidationRunToDatabase(
    QSqlDatabase& db,
    const CacheValidationRunRecord& run,
    qint64* runId = nullptr,
    QString* errorMessage = nullptr);
  static bool upsertCacheValidationRunScopeToDatabase(
    QSqlDatabase& db,
    const CacheValidationRunScopeRecord& scope,
    QString* errorMessage = nullptr,
    bool manageTransaction = true);
  static bool updateCacheValidationRunToDatabase(
    QSqlDatabase& db,
    const CacheValidationRunRecord& run,
    QString* errorMessage = nullptr,
    bool manageTransaction = true);
  static bool updateCacheValidationRunScopeToDatabase(
    QSqlDatabase& db,
    const CacheValidationRunScopeRecord& scope,
    QString* errorMessage = nullptr,
    bool manageTransaction = true);
  [[nodiscard]] static std::optional<CacheValidationRunRecord>
    loadCacheValidationRunFromDatabase(
      const QSqlDatabase& db,
      qint64 runId,
      QString* errorMessage = nullptr);
  [[nodiscard]] static QVector<CacheValidationRunScopeRecord>
    loadCacheValidationRunScopesFromDatabase(
      const QSqlDatabase& db,
      qint64 runId,
      QString* errorMessage = nullptr);
  static bool markAbandonedCacheValidationRunsInterrupted(
    QSqlDatabase& db,
    QString* errorMessage = nullptr);
  [[nodiscard]] static CacheValidationCountResult countCacheValidationEligibleRowsFromDatabase(
    const QSqlDatabase& db,
    const CacheValidationCountRequest& request,
    const std::atomic_bool* cancelToken = nullptr);

private:
  void initializeConnection();
  [[nodiscard]] bool acquireDatabaseLeases(QString* errorMessage);
  void releaseDatabaseLeases() noexcept;

  QString m_connectionName;
  QString m_databasePath;
  QString m_defaultDatabasePath;
  QString m_databaseStorageManifestPath;
  QString m_pathConfigurationError;
  QSqlDatabase m_db;
  // QSQLITE cannot adopt an open Windows HANDLE, so hold an ancestor namespace lease and a lease on
  // the file for as long as the connection lives. They deny delete/rename sharing, so the path
  // given to SQLite stays the file we inspected.
  std::optional<dedup::InspectedFile> m_databaseNamespaceLease;
  std::optional<dedup::InspectedFile> m_databaseLeafLease;
  dedup::SchemaMaintenanceStatus m_schemaMaintenanceStatus;
};
