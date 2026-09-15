#pragma once

#include "AppController.h"
#include "DatabaseQueryHelperClient.h"
#include "DurableScanState.h"

#include <QtCore/QJsonObject>
#include <QtCore/QSemaphore>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <memory>
#include <optional>
#include <stop_token>

namespace app_controller_internal {

inline constexpr int kMaxVisibleFilesPerGroup = 300;
inline constexpr int kBackgroundMaintenanceIdleDelayMs = 3000;
inline constexpr int kBackgroundMaintenanceCompletedPassDelayMs = 5 * 60 * 1000;

[[nodiscard]] qint64 checkedCountWithBaseline(qint64 processed, qint64 baseline) noexcept;

[[nodiscard]] bool isPauseAcknowledgementStage(const QString& stage);

[[nodiscard]] QSemaphore& databaseQueryHelperSemaphore();

[[nodiscard]] std::optional<dedup::OperationError> databaseQueryHelperError(
  const dedup::OperationContext& context,
  const QString& message,
  bool retryable = true);

[[nodiscard]] std::optional<DatabaseReadLease> acquireDatabaseQueryReadLease(
  const std::shared_ptr<DatabaseReadCoordinator>& coordinator,
  DatabaseReadKind kind,
  const dedup::OperationContext& context);

[[nodiscard]] dedup::DatabaseQueryHelperClient::Result runDatabaseQueryHelper(
  dedup::DatabaseQueryHelperRequest request,
  DatabaseReadKind kind,
  const dedup::OperationContext& context,
  const std::shared_ptr<DatabaseReadCoordinator>& coordinator);

[[nodiscard]] DuplicateQueryService::FilesResult loadFilesWithDatabaseQueryHelper(
  const DuplicateQueryService::FilesRequest& request,
  DatabaseReadKind kind,
  const std::shared_ptr<DatabaseReadCoordinator>& coordinator);

void releaseDatabaseReadBarrierSession(
  const std::shared_ptr<AppController::DatabaseReadBarrierSession>& session);

[[nodiscard]] QString scanTerminationReasonName(dedup::ScanTerminationReason reason);

[[nodiscard]] QString scanCancellationOriginName(dedup::ScanCancellationOrigin origin);

[[nodiscard]] bool storagePathsEqual(const QString& lhs, const QString& rhs);

[[nodiscard]] QString scanSchedulingModeName(dedup::ScanSchedulingMode mode);

void logScanDiagnosticEvent(
  const QString& operationId,
  dedup::ScanSchedulingMode mode,
  const QString& eventName,
  QJsonObject fields = {});

void logDuplicateGroupsDiagnostic(
  const QString& operationId, const QString& eventName, QJsonObject fields = {});

[[nodiscard]] dedup::DirectoryIssueWriterRunner directoryIssueWriterRunner(
  std::shared_ptr<DbWriteCoordinator> coordinator, std::stop_token stopToken = {});

void logDirectoryIssueRecovery(
  const QString& trigger, const dedup::DirectoryIssueRetryResult& result);

template<typename Container>
void clearContainer(Container& container, const bool releaseMemory)
{
  if (releaseMemory)
  {
    Container empty;
    container.swap(empty);
    return;
  }

  container.clear();
}

template<typename Cache>
void pruneGroupCacheToActiveSelection(
  Cache& cache, const QString& selectedGroupKey, const QString& resultGroupKey)
{
  for (auto it = cache.begin(); it != cache.end();)
  {
    const QString key = it.key();
    if (key == selectedGroupKey || key == resultGroupKey)
    {
      ++it;
    }
    else
    {
      it = cache.erase(it);
    }
  }
}

// Also keeps every key in retainedKeys, e.g. groups whose list checkmark must
// stay recomputable after another group's files load.
template<typename Cache, typename RetainedKeys>
void pruneGroupCacheToActiveSelection(
  Cache& cache, const QString& selectedGroupKey, const QString& resultGroupKey,
  const RetainedKeys& retainedKeys)
{
  for (auto it = cache.begin(); it != cache.end();)
  {
    const QString key = it.key();
    if (key == selectedGroupKey || key == resultGroupKey || retainedKeys.contains(key))
    {
      ++it;
    }
    else
    {
      it = cache.erase(it);
    }
  }
}

[[nodiscard]] QString formatBytes(qint64 bytes);

[[nodiscard]] QString fileNameFromPath(const QString& path);

[[nodiscard]] QString parentPathFromPath(const QString& path);

[[nodiscard]] int boundedIntFromSize(qsizetype size) noexcept;

[[nodiscard]] QString thumbnailIdFromPath(const QString& path);

void appendApplicationDirectoryProtection(
  const QStringList& includedScopes, QStringList* excludedScopes);

[[nodiscard]] std::optional<dedup::DiscoverySessionSeed> discoveryConfigurationForAuthorization(
  const dedup::ScopeAuthorizationResult& authorization,
  const QStringList& excludedScopes,
  dedup::MediaMode mediaMode,
  quint64 authorizationEpoch);

[[nodiscard]] std::optional<dedup::DiscoveryConfigurationStatus> classifyApplicationScanConfiguration(
  DatabaseManager& database,
  const dedup::DiscoverySessionSeed& desired,
  QString* errorMessage);

[[nodiscard]] QString countPhraseForStatus(
  qint64 count, const QString& singular, const QString& plural);

}  // namespace app_controller_internal
