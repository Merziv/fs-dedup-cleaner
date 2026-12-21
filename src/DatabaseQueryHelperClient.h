#pragma once

#include "DatabaseQueryHelperProtocol.h"

#include <QtCore/QByteArray>
#include <QtCore/QString>
#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>

namespace dedup {

class DatabaseQueryHelperClient final
{
public:
  enum class ErrorCode : std::uint8_t
  {
    None,
    Cancelled,
    InvalidRequest,
    HelperMissing,
    ProcessLaunch,
    JobPolicy,
    InputWrite,
    OutputRead,
    Protocol,
    TimedOut,
    ProcessCrashed,
    UnexpectedExit,
    OperationFailed,
  };

  struct Options final
  {
    QString helperPath;
    qint64 startTimeoutMs = kDatabaseQueryHelperStartTimeoutMs;
    qint64 cancellationGraceMs = kDatabaseQueryHelperCancellationGraceMs;
    qint64 wallTimeoutMs = kDatabaseQueryHelperWallTimeoutMs;
  };

  struct Result final
  {
    bool success = false;
    bool cancelled = false;
    bool helperFailed = false;
    ErrorCode errorCode = ErrorCode::None;
    int exitCode = -1;
    qint64 helperProcessId = 0;
    QString errorMessage;
    QByteArray standardError;
    QVector<DuplicateGroup> groups;
    QVector<DuplicateFile> files;
    QVector<DuplicateQueryService::LocationSummary> locations;
    qint64 totalGroupCount = 0;
    qint64 matchingGroupCount = 0;
    bool totalGroupCountKnown = true;
    DuplicateQueryService::OverviewMetrics overviewMetrics;
    QString groupKey;
    QString manifestPath;
    bool groupsSummaryCacheHit = false;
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
    // VerifyCachePage data frames are retained individually so the parent
    // can publish streamed proofs in bounded writer transactions.  The
    // aggregate above remains for status and diagnostics; callers
    // must not assume it represents one atomic page.
    QVector<DatabaseManager::CacheCleanupResult> cacheCleanupChunks;
  };

  DatabaseQueryHelperClient() = default;
  explicit DatabaseQueryHelperClient(Options options) : m_options(std::move(options)) {}

  [[nodiscard]] Result run(
    const DatabaseQueryHelperRequest& request,
    const std::atomic_bool* cancellationToken = nullptr,
    const std::function<void(const DatabaseQueryHelperEvent&)>& progressCallback = {},
    const std::function<void(qint64)>& processStartedCallback = {}) const;

private:
  Options m_options;
};

}  // namespace dedup
