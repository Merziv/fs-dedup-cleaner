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

// The query helper has its own protocol. It gets no relocation operations and is not a general
// database pipe. Version 1 (the 1.0 baseline) carries complete duplicate-group scope discovery per
// generation. A helper with another version has to be refused, because it could return an
// unfiltered page.
inline constexpr int kDatabaseQueryHelperProtocolVersion = 1;
// 1 MiB failed near 7,000 marks. 4 MiB fits kDatabaseQueryHelperMaxMarkedPaths paths of ~400 bytes.
inline constexpr qsizetype kDatabaseQueryHelperMaxRequestBytes = 4 * 1024 * 1024;
inline constexpr qsizetype kDatabaseQueryHelperMaxEventBytes = 4 * 1024 * 1024;
inline constexpr int kDatabaseQueryHelperMaxGroups = 1000;
inline constexpr int kDatabaseQueryHelperMaxFiles = 10000;
// Bulk marking asks for one row over the limit, so the controller can tell a group that fits from a
// larger one. More than 10,000 files are never accepted.
inline constexpr int kDatabaseQueryHelperMaxBulkProbeFiles =
  kDatabaseQueryHelperMaxFiles + 1;
inline constexpr int kDatabaseQueryHelperMaxScopes = 512;
// Skipped-folder lists longer than kDatabaseQueryHelperMaxScopes are split into stdin continuation
// chunks, so each frame stays within kDatabaseQueryHelperMaxRequestBytes.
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
// Issue-list reads are read-only UI work and must not hold up a shutdown or an issue refresh for
// the general 15-minute deadline. The parent kills the helper as soon as it sees a cancel.
inline constexpr qint64 kDatabaseQueryHelperDirectoryIssueTimeoutMs = 5'000;
// Storage diagnostics are a short read. Callers may ask for fewer objects than the maximum, never
// for more.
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

// Manual verification goes through three indexed lanes: untracked rows without usable state, rows
// never verified successfully, then older successful ones. A UNION would make SQLite sort the whole
// cache. These wire enums mirror DatabaseManager's types so the helper does not depend on
// controller state.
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
  // The user's skipped folders, for the cache-verification operations. The helper refuses a cached
  // row under one of them by path text before opening the file, because the key ranges built from
  // excludedScopes are exact-case (and the cache-cleanup sender lists no skipped folder there).
  // Send all enabled skipped folders. Do not narrow this to activeLocatorOnlyExcludedScopes(): the
  // helper has no identity check, so folders added in the dialog would lose their only match.
  // Never add nested scan locations here. The outer lane still has to verify their rows when the
  // key range misses them.
  QStringList lexicalExcludedScopes;
  // Number of stdin continuation frames for lexicalExcludedScopes when the list does not fit in one
  // request frame. 0 when sent inline.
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
  // Only a foreground group action may hash files whose metadata changed.
  bool recheckChangedContent = false;
  quint64 verificationGeneration = 0;
  // Only the first targeted page of a generation asks for discovery. The limited scope list hints
  // at membership and never authorizes file access.
  bool discoverGroupScopes = false;
  // Automatic maintenance leaves uncertain rows for a foreground group action. Manual verification
  // keeps its own policy.
  bool preserveUncertainRows = false;
  // Directory-issue reads are a separate, limited, read-only request. They run in the helper so a
  // slow SQLite snapshot cannot hold up GUI shutdown.
  DatabaseManager::DirectoryIssuePageRequest directoryIssuePage;
  qint64 directoryIssueId = 0;
  QString directoryIssuePath;
  qint64 directoryIssueSessionId = 0;
  QStringList directoryIssueExcludedScopes;
  // CountDirectoryIssues always returns the badge count. The history total is optional because it
  // walks a much larger table and only the open issues dialog needs it.
  bool directoryIssueIncludeHistory = true;
  int storageLargestObjectLimit = kDatabaseQueryHelperDefaultStorageObjectLimit;
  bool storageIncludeDetails = true;
  qint64 storageRetentionBeforeSessionId = -1;
  QString operationId;
  quint64 dataEpoch = 0;
  // Both identities are required on the wire. The client fills them from the path when the caller
  // did not set them.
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
  // Sort key of the cache row being opened. Sent with progress, so if the helper is killed during a
  // native open, the timestamped cursor can still move past that row without guessing its age.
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
  // Diagnostic "name=ms" pairs. Decoding keeps at most 512 characters.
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
