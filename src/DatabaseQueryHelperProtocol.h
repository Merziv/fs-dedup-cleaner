#pragma once

#include "DatabaseStorageLocation.h"
#include "DatabaseManager.h"
#include "DuplicateQueryService.h"

#include <QtCore/QByteArray>
#include <QtCore/QJsonObject>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QVector>
#include <QtCore/QtTypes>
#include <atomic>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>

namespace dedup {

// The query helper deliberately has its own protocol.  It must not inherit
// relocation operations or become a general purpose database pipe.
// Version 1 (the 1.0 baseline) carries complete per-generation duplicate-group
// scope discovery.
// A mismatched helper must fail closed rather than return an unfiltered page.
inline constexpr int kDatabaseQueryHelperProtocolVersion = 1;
// 1 MiB failed near 7,000 marks; 4 MiB fits kDatabaseQueryHelperMaxMarkedPaths paths of ~400 bytes.
inline constexpr qsizetype kDatabaseQueryHelperMaxRequestBytes = 4 * 1024 * 1024;
inline constexpr qsizetype kDatabaseQueryHelperMaxEventBytes = 4 * 1024 * 1024;
inline constexpr int kDatabaseQueryHelperMaxGroups = 1000;
inline constexpr int kDatabaseQueryHelperMaxFiles = 10000;
// Bulk marking requests use one extra row as an overflow sentinel.  The
// sentinel lets the controller distinguish a group that fits the actionable
// limit from a larger group without ever accepting more than the safe
// 10,000-file marking boundary.
inline constexpr int kDatabaseQueryHelperMaxBulkProbeFiles =
  kDatabaseQueryHelperMaxFiles + 1;
inline constexpr int kDatabaseQueryHelperMaxScopes = 512;
// Skipped-folder lists larger than kDatabaseQueryHelperMaxScopes are split across
// bounded stdin continuation chunks so each frame stays within kDatabaseQueryHelperMaxRequestBytes.
inline constexpr int kDatabaseQueryHelperMaxLexicalExcludedScopeChunks = 128;
inline constexpr int kDatabaseQueryHelperMaxLexicalExcludedScopes =
  kDatabaseQueryHelperMaxScopes * kDatabaseQueryHelperMaxLexicalExcludedScopeChunks;
inline constexpr int kDatabaseQueryHelperMaxMarkedPaths = 10000;
inline constexpr int kDatabaseQueryHelperMaxCacheRows = 4096;
// Larger change sets fall back to rebuilding the duplicate-group summary.
inline constexpr int kDatabaseQueryHelperMaxSummaryPatchGroups =
  DatabaseManager::kMaxSummaryPatchGroups;
inline constexpr qint64 kDatabaseQueryHelperStartTimeoutMs = 5000;
inline constexpr qint64 kDatabaseQueryHelperWallTimeoutMs = 15LL * 60LL * 1000LL;
// A full duplicate-group summary build took 730 s on 15M cached files; keep 3x headroom so a
// slow build is never killed and restarted from zero. Also the clamp for every other caller.
inline constexpr qint64 kDatabaseQueryHelperGroupsLoadWallTimeoutMs = 45LL * 60LL * 1000LL;
inline constexpr qint64 kDatabaseQueryHelperCancellationGraceMs = 250;
// Issue-list reads are read-only UI work and must not keep a shutdown or a
// scan-issue refresh blocked for the general-purpose helper's 15-minute
// deadline.  The parent kills the helper as soon as cancellation is seen.
inline constexpr qint64 kDatabaseQueryHelperDirectoryIssueTimeoutMs = 5'000;
// Storage diagnostics are intentionally a short-lived, disposable read.  A
// caller may request fewer objects, but never more than this bounded result.
inline constexpr int kDatabaseQueryHelperDefaultStorageObjectLimit = 12;
inline constexpr int kDatabaseQueryHelperMaxStorageObjectLimit = 64;
inline constexpr qint64 kDatabaseQueryHelperStorageDiagnosticsTimeoutMs = 5'000;

enum class DatabaseQueryHelperOperation : std::uint8_t
{
  LoadGroups,
  LoadFiles,
  LoadBulkFiles,
  BuildLocationIndex,
  VerifyCachePage,
  LoadDirectoryIssuePage,
  CountDirectoryIssues,
  LoadDirectoryIssuePreview,
  InspectStorage,
  VerifyDuplicateGroupPage,
};

[[nodiscard]] inline bool isCacheVerificationOperation(DatabaseQueryHelperOperation operation)
{
  return operation == DatabaseQueryHelperOperation::VerifyCachePage
         || operation == DatabaseQueryHelperOperation::VerifyDuplicateGroupPage;
}

enum class DatabaseQueryHelperEventType : std::uint8_t
{
  Progress,
  Data,
  Result,
};

enum class DatabaseQueryHelperCacheVerificationMode : std::uint8_t
{
  AutomaticSlice = 0,
  ManualFull = 1,
};

enum class DatabaseQueryHelperCacheVerificationOrder : std::uint8_t
{
  Canonical = 0,
  OldestFirst = 1,
};

// Manual verification advances through three indexed lanes rather than
// UNIONing them (which would force SQLite to sort the whole cache): untracked
// rows without usable state, never-successfully-verified rows, then older
// successful validations.  These wire enums intentionally mirror
// DatabaseManager's types without making the helper depend on controller state.
enum class DatabaseQueryHelperCacheOrderingLane : std::uint8_t
{
  Untracked = 0,
  Timestamped = 1,
};

enum class DatabaseQueryHelperCacheTimestampLane : std::uint8_t
{
  NeverSuccessfullyVerified = 0,
  SuccessfullyVerified = 1,
};

struct DatabaseQueryHelperRequest final
{
  DatabaseQueryHelperOperation operation = DatabaseQueryHelperOperation::LoadGroups;
  QString databasePath;
  QStringList scopes;
  QStringList excludedScopes;
  // The user's skipped folders, for the cache-verification operations. The
  // helper refuses a cached row under one of them by path text before the
  // file is opened, because the key ranges built from excludedScopes are
  // exact-case (and the cache-cleanup sender lists no skipped folder there).
  // All enabled skipped folders, on purpose. Do not narrow this to
  // activeLocatorOnlyExcludedScopes(): the helper has no identity check, so
  // dialog-added folders would lose their only match.
  // Never add nested scan locations here: their rows still have to be
  // verified by the outer lane when the key range misses them.
  QStringList lexicalExcludedScopes;
  // Number of stdin continuation frames carrying lexicalExcludedScopes when the
  // list does not fit in a single request frame; 0 when sent inline.
  int lexicalExcludedScopeChunks = 0;
  MediaMode mediaMode = MediaMode::Both;
  int maxGroups = 300;
  int offsetGroups = 0;
  int groupSort = 0;
  int minimumCopies = 2;
  QString searchQuery;
  bool includeTotalGroupCount = true;
  QString groupsSummaryPath;
  quint64 groupsSummaryRevision = 0;
  quint64 committedResultsGeneration = 0;
  quint64 groupsSummaryPatchBaseRevision = 0;
  QStringList groupsSummaryPatchGroupKeys;
  int maxFiles = 300;
  DuplicateGroup group;
  QStringList markedPaths;
  QString cacheScope;
  QByteArray cacheScopePathKey;
  QByteArray cacheCursorPathKey;
  qint64 cacheCursorRowId = 0;
  qint64 cacheCursorLastAttemptMs = 0;
  qint64 cacheCursorLastSuccessfulMs = 0;
  qint64 cacheCursorFirstIndexedMs = 0;
  int cacheMaxRows = 64;
  qint64 cacheMaxElapsedMs = 1500;
  DatabaseQueryHelperCacheVerificationMode cacheVerificationMode =
    DatabaseQueryHelperCacheVerificationMode::AutomaticSlice;
  DatabaseQueryHelperCacheVerificationOrder cacheVerificationOrder =
    DatabaseQueryHelperCacheVerificationOrder::Canonical;
  DatabaseQueryHelperCacheOrderingLane cacheOrderingLane =
    DatabaseQueryHelperCacheOrderingLane::Untracked;
  DatabaseQueryHelperCacheTimestampLane cacheTimestampLane =
    DatabaseQueryHelperCacheTimestampLane::NeverSuccessfullyVerified;
  qint64 cacheRunId = 0;
  quint64 cacheTargetGeneration = 0;
  bool cachePreferOldest = false;
  // Only an explicit foreground group action may hash metadata-drifted files.
  bool recheckChangedContent = false;
  quint64 verificationGeneration = 0;
  // Only the first targeted page in a generation requests discovery. The
  // bounded scopes list is advisory membership, never filesystem authority.
  bool discoverGroupScopes = false;
  // Production automatic maintenance retains uncertainty for a foreground
  // group action. Explicit manual verification keeps its existing policy.
  bool preserveUncertainRows = false;
  // Directory-issue reads are deliberately carried as a separate, bounded
  // request shape.  They are read-only and run in the disposable query helper
  // so a slow SQLite snapshot cannot keep the GUI shutdown path alive.
  DatabaseManager::DirectoryIssuePageRequest directoryIssuePage;
  qint64 directoryIssueId = 0;
  QString directoryIssuePath;
  qint64 directoryIssueSessionId = 0;
  QStringList directoryIssueExcludedScopes;
  // CountDirectoryIssues always returns the active badge count. The history
  // archive total is opt-in because it walks a much larger relation and is
  // only needed while the issues dialog is open.
  bool directoryIssueIncludeHistory = true;
  int storageLargestObjectLimit = kDatabaseQueryHelperDefaultStorageObjectLimit;
  bool storageIncludeDetails = true;
  qint64 storageRetentionBeforeSessionId = -1;
  QString operationId;
  quint64 dataEpoch = 0;
  // Both identities are required on the wire.  The client fills them from
  // the locator when the caller did not provide them explicitly.
  std::optional<DatabaseStoragePhysicalIdentity> sourceDatabaseIdentity;
  std::optional<DatabaseStoragePhysicalIdentity> sourceParentIdentity;
};

struct DatabaseQueryHelperEvent final
{
  DatabaseQueryHelperEventType type = DatabaseQueryHelperEventType::Result;
  DatabaseQueryHelperOperation operation = DatabaseQueryHelperOperation::LoadGroups;
  bool success = false;
  bool cancelled = false;
  bool finalChunk = false;
  int sequence = 0;
  qint64 totalGroupCount = 0;
  qint64 matchingGroupCount = 0;
  bool totalGroupCountKnown = true;
  DuplicateQueryService::OverviewMetrics overviewMetrics;
  QString stage;
  QString errorMessage;
  QString cachePath;
  QByteArray cachePathKey;
  qint64 cacheRowId = 0;
  // Ordering tuple for the currently opened cache row.  It is emitted with
  // progress so a helper killed during a native open can advance a durable
  // timestamped cursor past that unresolved row without guessing its age.
  qint64 cacheLastAttemptMs = 0;
  qint64 cacheLastSuccessfulMs = 0;
  qint64 cacheFirstIndexedMs = 0;
  QString cacheScope;
  QVector<DuplicateGroup> groups;
  QVector<DuplicateFile> files;
  QVector<DuplicateQueryService::LocationSummary> locations;
  QString groupKey;
  QString manifestPath;
  bool groupsSummaryCacheHit = false;
  // Diagnostic "name=ms" pairs; decoding keeps at most 512 characters.
  QString groupsLoadPhaseTimings;
  qint64 totalFileCount = 0;
  QString recommendedKeepPath;
  DatabaseManager::CacheCleanupResult cacheCleanup;
  bool groupScopeDiscoveryComplete = false;
  QStringList groupMemberScopes;
  DatabaseManager::DirectoryIssuePage directoryIssuePage;
  DatabaseManager::DirectoryIssueCounts directoryIssueCounts;
  bool directoryIssueFound = false;
  DatabaseManager::DirectoryIssueRecord directoryIssueRecord;
  qint64 directoryIssueDescendantCount = 0;
  DatabaseManager::StorageDiagnostics storageDiagnostics;
};

struct DatabaseQueryHelperLexicalExcludedChunk final
{
  QString operationId;
  int sequence = 0;
  bool finalChunk = false;
  QStringList scopes;
};

[[nodiscard]] std::expected<QByteArray, QString>
  encodeDatabaseQueryHelperRequest(const DatabaseQueryHelperRequest& request);
[[nodiscard]] std::expected<QVector<QByteArray>, QString>
  encodeDatabaseQueryHelperRequestFrames(const DatabaseQueryHelperRequest& request);
[[nodiscard]] std::expected<DatabaseQueryHelperRequest, QString>
  decodeDatabaseQueryHelperRequest(const QByteArray& json);
[[nodiscard]] std::expected<QByteArray, QString>
  encodeDatabaseQueryHelperLexicalExcludedChunk(
    const DatabaseQueryHelperLexicalExcludedChunk& chunk);
[[nodiscard]] std::expected<DatabaseQueryHelperLexicalExcludedChunk, QString>
  decodeDatabaseQueryHelperLexicalExcludedChunk(const QByteArray& json);
[[nodiscard]] std::expected<QByteArray, QString>
  encodeDatabaseQueryHelperEvent(const DatabaseQueryHelperEvent& event);
[[nodiscard]] std::expected<DatabaseQueryHelperEvent, QString>
  decodeDatabaseQueryHelperEvent(const QByteArray& json);

}  // namespace dedup
