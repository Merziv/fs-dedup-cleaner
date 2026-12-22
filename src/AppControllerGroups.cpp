#include "AppController.h"
#include "AppControllerInternal.h"

#include "AppVariantListModel.h"
#include "DatabaseQueryHelperClient.h"
#include "Diagnostics.h"
#include "DuplicateQueryService.h"
#include "DuplicateSelection.h"

#include <QtConcurrent/QtConcurrent>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonObject>
#include <QtCore/QScopeGuard>
#include <QtCore/QSettings>
#include <QtCore/QUuid>
#include <QtCore/QVariantMap>
#include <QtSql/QSqlDatabase>
#include <algorithm>
#include <limits>
#include <utility>

using app_controller_internal::databaseQueryHelperError;
using app_controller_internal::acquireDatabaseQueryReadLease;
using app_controller_internal::runDatabaseQueryHelper;
using app_controller_internal::logDuplicateGroupsDiagnostic;
using app_controller_internal::clearContainer;
using app_controller_internal::formatBytes;
using app_controller_internal::fileNameFromPath;
using app_controller_internal::thumbnailIdFromPath;
using app_controller_internal::countPhraseForStatus;

namespace {

// Keep persisted-result loading bounded while allowing a useful amount of
// scrolling before the user has to change pages. QML ListView delegates remain
// viewport-lazy; this is the maximum number of group records held by the
// controller for one page.
constexpr int kMaxVisibleDuplicateGroups = 200;

constexpr qsizetype kMaxGroupSearchQueryLength = 1024;

constexpr int kDuplicateGroupQueryLookahead = 1;

// Idle patch keys trigger a page-preserving reload at half the helper's patch limit, before
// invalidateGroupsSummaryForGroups() would retire the summary for a multi-minute rebuild.
constexpr qsizetype kGroupsSummaryPatchReloadKeys =
  dedup::kDatabaseQueryHelperMaxSummaryPatchGroups / 2;

DuplicateQueryService::GroupsResult loadGroupsWithDatabaseQueryHelper(
  const DuplicateQueryService::GroupsRequest& request,
  const std::shared_ptr<DatabaseReadCoordinator>& coordinator)
{
  dedup::DatabaseQueryHelperRequest helperRequest;
  helperRequest.operation = dedup::DatabaseQueryHelperOperation::LoadGroups;
  helperRequest.databasePath = request.databasePath;
  helperRequest.scopes = request.scopes;
  helperRequest.excludedScopes = request.excludedScopes;
  helperRequest.mediaMode = request.mediaMode;
  helperRequest.maxGroups = request.maxGroups;
  helperRequest.offsetGroups = request.offsetGroups;
  helperRequest.groupSort = request.groupSort;
  helperRequest.minimumCopies = request.minimumCopies;
  helperRequest.searchQuery = request.searchQuery;
  helperRequest.includeTotalGroupCount = request.includeTotalGroupCount;
  helperRequest.groupsSummaryPath = request.groupsSummaryPath;
  helperRequest.groupsSummaryRevision = request.groupsSummaryRevision;
  helperRequest.committedResultsGeneration = request.committedResultsGeneration;
  helperRequest.groupsSummaryPatchBaseRevision = request.groupsSummaryPatchBaseRevision;
  helperRequest.groupsSummaryPatchGroupKeys = request.groupsSummaryPatchGroupKeys;
  const auto helper = runDatabaseQueryHelper(
    std::move(helperRequest), DatabaseReadKind::ProgressiveGroups, request.context, coordinator);
  for (const QString& line : QString::fromUtf8(helper.standardError).split(QLatin1Char('\n')))
  {
    if (line.contains(QStringLiteral("Duplicate group summary ")))
      qCInfo(dedup::diagnostics::database) << line.trimmed();
  }
  DuplicateQueryService::GroupsResult result;
  result.cancelled = helper.cancelled;
  result.groups = helper.groups;
  result.totalGroupCount = helper.totalGroupCount;
  result.matchingGroupCount = helper.matchingGroupCount;
  result.totalGroupCountKnown = helper.totalGroupCountKnown;
  result.overviewMetrics = helper.overviewMetrics;
  result.groupsSummaryPath = helper.manifestPath;
  result.groupsSummaryCacheHit = helper.groupsSummaryCacheHit;
  result.groupsLoadPhaseTimings = helper.groupsLoadPhaseTimings;
  if (!helper.success && !helper.cancelled)
  {
    result.error = databaseQueryHelperError(request.context, helper.errorMessage);
  }
  return result;
}

QString duplicateGroupsLoadPhaseStatus(const AppController::DuplicateGroupsLoadPhase phase)
{
  switch (phase)
  {
    case AppController::DuplicateGroupsLoadPhase::LoadingTerminalResults:
      return QStringLiteral("Loading saved results...");
    case AppController::DuplicateGroupsLoadPhase::LoadingPage:
      return QStringLiteral("Loading duplicate groups...");
    case AppController::DuplicateGroupsLoadPhase::Refreshing:
      return QStringLiteral("Updating duplicate groups...");
    case AppController::DuplicateGroupsLoadPhase::Failed:
      return QStringLiteral("Duplicate groups could not be loaded.");
    case AppController::DuplicateGroupsLoadPhase::Deferred:
      return QStringLiteral("Results will appear after the scan.");
    case AppController::DuplicateGroupsLoadPhase::Idle:
      return {};
  }
  return {};
}

std::optional<bool> queryPartialResultsFlagOffThread(
  const QString& databasePath,
  const QString& operationId,
  const quint64 dataEpoch,
  const std::shared_ptr<DatabaseReadCoordinator>& readCoordinator,
  const std::shared_ptr<std::atomic_bool>& cancelToken = {})
{
  if (databasePath.isEmpty())
  {
    return std::nullopt;
  }
  const auto token = cancelToken ? cancelToken : std::make_shared<std::atomic_bool>(false);
  if (token->load(std::memory_order_acquire))
  {
    return std::nullopt;
  }
  // Own lease, token and connection, all released before any groups reader takes
  // its own: a barrier during this short read must not cancel that reader.
  const auto readLease = acquireDatabaseQueryReadLease(
    readCoordinator,
    DatabaseReadKind::Other,
    dedup::OperationContext{operationId, dataEpoch, token});
  if (readCoordinator && !readLease.has_value())
  {
    return std::nullopt;
  }
  if (token->load(std::memory_order_acquire))
  {
    return std::nullopt;
  }
  std::optional<bool> hasPartial;
  const QString connectionName =
    QStringLiteral("partial_results_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  {
    QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
    database.setDatabaseName(databasePath);
    database.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
    if (database.open())
    {
      hasPartial = DatabaseManager::hasPartialResultsFromDatabase(database);
      database.close();
    }
  }
  QSqlDatabase::removeDatabase(connectionName);
  return hasPartial;
}

QVariantMap overviewMetricsToVariantMap(const DuplicateQueryService::OverviewMetrics& metrics)
{
  QVariantMap map;
  map.insert(QStringLiteral("totalGroupCount"), metrics.totalGroupCount);
  map.insert(QStringLiteral("totalReclaimableBytes"), metrics.totalReclaimableBytes);
  map.insert(QStringLiteral("photoGroupCount"), metrics.photoGroupCount);
  map.insert(QStringLiteral("photoReclaimableBytes"), metrics.photoReclaimableBytes);
  map.insert(QStringLiteral("videoGroupCount"), metrics.videoGroupCount);
  map.insert(QStringLiteral("videoReclaimableBytes"), metrics.videoReclaimableBytes);
  map.insert(QStringLiteral("highCopyGroupCount"), metrics.highCopyGroupCount);
  map.insert(QStringLiteral("highCopyReclaimableBytes"), metrics.highCopyReclaimableBytes);
  map.insert(QStringLiteral("valid"), metrics.valid);
  return map;
}

}  // namespace

bool AppController::showingPreviousResults() const
{
  return m_showingPreviousResults;
}

bool AppController::partialResultsAvailable() const
{
  return m_partialResultsAvailable;
}

bool AppController::partialResultsReadOnly() const
{
  // Kept for binary/QML compatibility with older packaged UI resources. A partial scan is an
  // incomplete-coverage condition, not an unverified-results condition.
  return false;
}

QVariantList AppController::duplicateGroups() const
{
  return m_duplicateGroupModel->toVariantList();
}

QAbstractItemModel* AppController::duplicateGroupModel() const
{
  return m_duplicateGroupModel.get();
}

int AppController::duplicateGroupCount() const
{
  return m_duplicateGroupModel->count();
}

qint64 AppController::duplicateGroupTotalCount() const
{
  return m_duplicateGroupTotalCount;
}

int AppController::minimumDuplicateCopies() const
{
  return m_minimumDuplicateCopies;
}

qint64 AppController::matchingDuplicateGroupTotalCount() const
{
  return m_matchingDuplicateGroupTotalCount;
}

bool AppController::matchingDuplicateGroupTotalCountKnown() const
{
  return m_matchingDuplicateGroupTotalCountKnown;
}

void AppController::setMinimumDuplicateCopies(const int minimumCopies)
{
  if (minimumCopies < 0 || minimumCopies == 1 || minimumCopies == m_minimumDuplicateCopies)
    return;
  m_minimumDuplicateCopies = minimumCopies;
  m_matchingDuplicateGroupTotalCountKnown = false;
  m_duplicateGroupPageOffset = 0;
  m_duplicateGroupsCanLoadMore = false;
  m_duplicateGroupsCanLoadPrevious = false;
  m_duplicateGroupsLoadingMore = false;
  ++m_duplicateGroupsLoadGeneration;
  m_pendingDuplicateGroupsLoad = DuplicateGroupsLoadRequest();
  // refreshGroupsFromDatabase() below cancels the active load unless it reads the same summary.
  // QML resets its saved scroll offset before the following model publication.
  emit minimumDuplicateCopiesChanged();
  emit duplicateGroupPaginationChanged();
  rebuildGroupVariantsFromData();
  emit duplicateGroupsChanged();
  if (m_databaseReady)
    refreshGroupsFromDatabase(true);
}

QVariantMap AppController::overviewMetrics() const
{
  return overviewMetricsToVariantMap(m_overviewMetrics);
}

void AppController::setOverviewMetrics(const DuplicateQueryService::OverviewMetrics& metrics)
{
  if (m_overviewMetrics == metrics)
    return;
  m_overviewMetrics = metrics;
  emit overviewMetricsChanged();
}

QString AppController::groupSearchQuery() const
{
  return m_groupSearchQuery;
}

void AppController::setGroupSearchQuery(const QString& query)
{
  QString normalized = query.trimmed();
  if (normalized.size() > kMaxGroupSearchQueryLength)
  {
    normalized.truncate(kMaxGroupSearchQueryLength);
    normalized = normalized.trimmed();
  }
  if (normalized == m_groupSearchQuery)
    return;
  m_groupSearchQuery = normalized;
  m_matchingDuplicateGroupTotalCountKnown = false;
  m_duplicateGroupPageOffset = 0;
  m_duplicateGroupsCanLoadMore = false;
  m_duplicateGroupsCanLoadPrevious = false;
  m_duplicateGroupsLoadingMore = false;
  ++m_duplicateGroupsLoadGeneration;
  m_pendingDuplicateGroupsLoad = DuplicateGroupsLoadRequest();
  emit groupSearchQueryChanged();
  emit duplicateGroupPaginationChanged();
  rebuildGroupVariantsFromData();
  emit duplicateGroupsChanged();
  if (m_databaseReady)
    refreshGroupsFromDatabase(true);
}

int AppController::duplicateGroupPageStart() const
{
  return m_duplicateGroupModel->isEmpty() ? 0 : m_duplicateGroupPageOffset + 1;
}

QString AppController::lastScanCommitSummary() const
{
  return m_lastScanCommitSummary;
}

bool AppController::duplicateGroupsCanLoadMore() const
{
  return m_duplicateGroupsCanLoadMore;
}

bool AppController::duplicateGroupsCanLoadPrevious() const
{
  return m_duplicateGroupsCanLoadPrevious;
}

bool AppController::duplicateGroupsLoadingMore() const
{
  return m_duplicateGroupsLoadingMore;
}

int AppController::duplicateGroupsLoadPhase() const
{
  return static_cast<int>(m_duplicateGroupsLoadPhase);
}

bool AppController::duplicateGroupsLoadInProgress() const
{
  return m_duplicateGroupsLoadPhase == DuplicateGroupsLoadPhase::LoadingTerminalResults
         || m_duplicateGroupsLoadPhase == DuplicateGroupsLoadPhase::LoadingPage
         || m_duplicateGroupsLoadPhase == DuplicateGroupsLoadPhase::Refreshing;
}

QString AppController::duplicateGroupsLoadStatus() const
{
  return m_duplicateGroupsLoadStatus;
}

int AppController::mediaMode() const
{
  return static_cast<int>(m_mediaMode);
}

bool AppController::cleanupModeEnabled() const
{
  return m_cleanupModeEnabled;
}

int AppController::groupSort() const
{
  return m_groupSort;
}

void AppController::loadMoreDuplicateGroups()
{
  if (
    !m_duplicateGroupsCanLoadMore || m_duplicateGroupsLoadingMore
    || m_duplicateGroupsLoadWatcher.isRunning())
  {
    return;
  }
  m_duplicateGroupPageOffset += kMaxVisibleDuplicateGroups;
  m_duplicateGroupsLoadingMore = true;
  emit duplicateGroupPaginationChanged();
  refreshGroupsFromDatabase(true);
}

void AppController::loadPreviousDuplicateGroups()
{
  if (
    m_duplicateGroupPageOffset <= 0 || m_duplicateGroupsLoadingMore
    || m_duplicateGroupsLoadWatcher.isRunning())
  {
    return;
  }
  m_duplicateGroupPageOffset =
    qMax(0, m_duplicateGroupPageOffset - kMaxVisibleDuplicateGroups);
  m_duplicateGroupsLoadingMore = true;
  emit duplicateGroupPaginationChanged();
  refreshGroupsFromDatabase(true);
}

void AppController::retryDuplicateGroupsLoad()
{
  if (duplicateGroupsLoadInProgress() || m_shuttingDown)
  {
    return;
  }
  refreshGroupsFromDatabase(true);
}

void AppController::setMediaMode(int mode)
{
  const auto newMode = static_cast<dedup::MediaMode>(mode);
  if (mode < 0 || mode > 2 || newMode == m_mediaMode)
  {
    return;
  }

  if (m_scanStartRequestPending)
  {
    setStatus(QStringLiteral("Wait for the scan to start before changing the filter."));
    return;
  }

  if (
    m_scanning || m_scanFinishing || m_partialPersistenceInProgress
    || m_scanIndexResetRequired || m_scanIndexResetInProgress)
  {
    setStatus(QStringLiteral("The file type filter can't be changed right now."));
    return;
  }
  if (m_trashOperationInProgress)
  {
    setStatus(
      QStringLiteral("Wait for the Recycle Bin move before changing the filter."));
    return;
  }
  if (m_directoryIssueRetryInProgress || m_directoryIssueRetryWatcher.isRunning())
  {
    setStatus(QStringLiteral("Wait for folder repair to finish before changing the filter."));
    return;
  }

  // Preserve the unified Both group_summary cache across media-mode switches;
  // media_type filters at query time instead of discarding or rebuilding it.
  if (!advanceDataEpoch(/*preserveGroupsSummary=*/true))
  {
    return;
  }
  // Retain completed marks across view filters, but abandon marking work from
  // the previous epoch before its results can add or remove marks.
  cancelReconciledMarks();
  m_mediaMode = newMode;
  m_duplicateGroupPageOffset = 0;
  emit mediaModeChanged();
  if (m_sessionResultsAvailable)
  {
    refreshGroupsFromDatabase(false, false, true, /*groupsSummaryAlreadyInvalidated=*/true);
  }
  else
  {
    if (m_duplicateGroupsLoadCancelToken)
    {
      m_duplicateGroupsLoadCancelToken->store(true);
    }
    clearContainer(m_duplicateGroupData, true);
    m_duplicateGroupProvenance = DuplicateGroupProvenance::None;
    setOverviewMetrics({});
    rebuildGroupVariantsFromData();
  }
  rebuildSelectedFiles();
}

void AppController::setCleanupModeEnabled(const bool enabled)
{
  if (enabled == m_cleanupModeEnabled)
  {
    return;
  }

  if (
    m_scanning || m_scanFinishing || m_partialPersistenceInProgress
    || m_scanWatcher.isRunning() || m_scanIndexResetRequired
    || m_scanIndexResetInProgress)
  {
    setStatus(QStringLiteral("Cleanup mode can only be changed before a scan starts."));
    return;
  }
  if (m_directoryIssueRetryInProgress || m_directoryIssueRetryWatcher.isRunning())
  {
    setStatus(QStringLiteral("Wait for folder repair to finish before changing the mode."));
    return;
  }

  m_cleanupModeEnabled = enabled;
  emit cleanupModeEnabledChanged();
  setStatus(
    enabled ? QStringLiteral("Cleanup mode: bigger duplicates are found first.")
            : QStringLiteral("Deduplicate mode: all files are scanned evenly."));
}

void AppController::setGroupSort(int sortMode)
{
  if (sortMode == m_groupSort || sortMode < 0 || sortMode > 7)
  {
    return;
  }
  m_groupSort = sortMode;
  m_duplicateGroupPageOffset = 0;
  emit groupSortChanged();
  if (m_sessionResultsAvailable && !m_scanning)
  {
    // Sorting must be applied by SQLite before OFFSET/LIMIT. Preserve the selected group and
    // marks while replacing only the fixed-size page.
    refreshGroupsFromDatabase(true);
    return;
  }
  rebuildGroupVariantsFromData();
}

void AppController::markDuplicateGroupsLoadPreemptedByScan()
{
  if (
    !m_activeDuplicateGroupsLoadRequest.valid
    || m_activeDuplicateGroupsLoadRequest.generation == 0)
  {
    return;
  }

  // Keep the intent outside the request itself.  startDuplicateGroupsLoad()
  // moves its local request into the worker and the controller clears its
  // active copy as soon as the watcher completes, so a generation-scoped
  // marker is the only reliable way to classify a cancellation that was
  // requested by scan admission.
  m_duplicateGroupsLoadCancellationMarker.generation =
    m_activeDuplicateGroupsLoadRequest.generation;
  m_duplicateGroupsLoadCancellationMarker.reason =
    DuplicateGroupsLoadCancellationReason::ScanPreemption;
}

void AppController::setShowingPreviousResults(const bool showing)
{
  if (showing == m_showingPreviousResults)
  {
    return;
  }
  m_showingPreviousResults = showing;
  emit showingPreviousResultsChanged();
  notifyCanMoveMarkedToTrashDependencyChanged();
}

void AppController::setPartialResultsAvailable(const bool available)
{
  if (available == m_partialResultsAvailable)
  {
    return;
  }
  m_partialResultsAvailable = available;
  emit partialResultsAvailableChanged();
  // Compatibility notification: consumers that still bind this property need to re-evaluate it.
  emit partialResultsReadOnlyChanged();
  notifyCanMoveMarkedToTrashDependencyChanged();
}

void AppController::setDuplicateGroupsLoadState(
  const DuplicateGroupsLoadPhase phase, const QString& status)
{
  const bool changed = m_duplicateGroupsLoadPhase != phase || m_duplicateGroupsLoadStatus != status;
  m_duplicateGroupsLoadPhase = phase;
  m_duplicateGroupsLoadStatus = status;
  if (changed)
  {
    emit duplicateGroupsLoadStateChanged();
  }
}

void AppController::verifyDuplicateGroupsLoadInvariant()
{
  if (!duplicateGroupsLoadInProgress())
  {
    return;
  }
  if (
    m_duplicateGroupsLoadWatcher.isRunning() || m_activeDuplicateGroupsLoadRequest.valid
    || m_pendingDuplicateGroupsLoad.valid)
  {
    return;
  }

  const QString error = QStringLiteral("Couldn't load results. Try again.");
  setDuplicateGroupsLoadState(DuplicateGroupsLoadPhase::Failed, error);
  if (
    m_statusMessage.startsWith(QStringLiteral("Loading duplicate groups"))
    || m_statusMessage.startsWith(QStringLiteral("Finalizing scan results")))
  {
    setStatus(error);
  }
}

void AppController::startDuplicateGroupsLoad(DuplicateGroupsLoadRequest request)
{
  if (m_scanCacheResetDrainActive || !request.valid)
  {
    return;
  }
  // A queued load may still point at a summary path that the previous load
  // retired (direct-query fallback or unremovable leftovers). Re-point it to a
  // fresh non-retired path before resolving its revision and patch state.
  if (!request.groupsSummaryPath.isEmpty()
      && m_retiredGroupsSummaryPaths.contains(request.groupsSummaryPath))
  {
    if (m_groupsSummaryPath.isEmpty()
        || m_retiredGroupsSummaryPaths.contains(m_groupsSummaryPath))
    {
      m_groupsSummaryPath =
        m_groupsSummaryCacheTag.isEmpty()
          ? DuplicateQueryService::newGroupsSummaryPath()
          : DuplicateQueryService::groupsSummaryPathForView(
              m_groupsSummaryCacheTag,
              DuplicateQueryService::groupsSummaryViewTag(
                request.mediaMode, request.scopes, request.excludedScopes),
              m_retiredGroupsSummaryPaths);
    }
    request.groupsSummaryPath = m_groupsSummaryPath;
  }
  // A request queued before a full invalidation must not read the kept file by its old key.
  if (!request.groupsSummaryPath.isEmpty()
      && request.groupsSummaryRevision < m_groupsSummaryInvalidatedRevision)
    request.groupsSummaryRevision = m_groupsSummaryRevision;
  // Resolve the patch against the summary state at start time: a queued
  // request may have waited for a load that already advanced the base.
  request.groupsSummaryPatchBaseRevision = 0;
  request.groupsSummaryPatchGroupKeys.clear();
  if (!request.groupsSummaryPath.isEmpty() && request.groupsSummaryPath == m_groupsSummaryPath
      && m_groupsSummaryPatchBaseRevision != 0
      && m_groupsSummaryPatchBaseRevision < request.groupsSummaryRevision)
  {
    // Send every pending key, including ones changed again after this request
    // was queued: an overwritten revision must not hide an earlier change, and
    // recomputing a group from the current snapshot is idempotent.
    for (auto it = m_groupsSummaryPatchGroupRevisions.cbegin();
         it != m_groupsSummaryPatchGroupRevisions.cend(); ++it)
    {
      request.groupsSummaryPatchGroupKeys.push_back(it.key());
    }
    if (!request.groupsSummaryPatchGroupKeys.isEmpty())
    {
      request.groupsSummaryPatchGroupKeys.sort();
      request.groupsSummaryPatchBaseRevision = m_groupsSummaryPatchBaseRevision;
    }
  }
  m_duplicateGroupsLoadCompletionPending = true;
  m_activeDuplicateGroupsLoadRequest = request;
  setDuplicateGroupsLoadState(request.loadPhase, duplicateGroupsLoadPhaseStatus(request.loadPhase));
  QJsonObject startFields;
  startFields.insert(QStringLiteral("generation"), static_cast<qint64>(request.generation));
  startFields.insert(QStringLiteral("data_epoch"), static_cast<qint64>(request.dataEpoch));
  startFields.insert(QStringLiteral("summary_revision"), static_cast<qint64>(request.groupsSummaryRevision));
  startFields.insert(QStringLiteral("committed_results_generation"), static_cast<qint64>(request.committedResultsGeneration));
  startFields.insert(QStringLiteral("selection_revision"), static_cast<qint64>(request.selectionRevision));
  startFields.insert(QStringLiteral("selected_group_key"), request.selectedGroupKeyAtStart);
  startFields.insert(QStringLiteral("phase"), static_cast<int>(request.loadPhase));
  logDuplicateGroupsDiagnostic(
    request.operationId, QStringLiteral("duplicate_groups_load_started"), std::move(startFields));
  request.valid = false;
  auto cancelToken = std::make_shared<std::atomic_bool>(false);
  m_duplicateGroupsLoadCancelToken = cancelToken;
  const dedup::OperationContext context{
    request.operationId,
    request.dataEpoch,
    cancelToken};
  const DuplicateGroupsResolver groupsResolver = m_duplicateGroupsResolver;
  const bool useQueryHelper = !m_duplicateGroupsResolverOverridden;
  const std::shared_ptr<DatabaseReadCoordinator> readCoordinator = m_databaseReadCoordinator;
  const bool refreshPartialResults = std::exchange(m_partialResultsRefreshPending, false);
  QFuture<DuplicateGroupsLoadResult> future =
    QtConcurrent::run([request = std::move(request),
                       context,
                       groupsResolver,
                       useQueryHelper,
                       readCoordinator,
                       refreshPartialResults]() mutable {
      QElapsedTimer timer;
      timer.start();
      DuplicateGroupsLoadResult result;
      result.generation = request.generation;
      result.dataEpoch = request.dataEpoch;
      result.operationId = request.operationId;
      result.partialResultsRequested = refreshPartialResults;
      if (refreshPartialResults)
      {
        result.hasPartialResults = queryPartialResultsFlagOffThread(
          request.databasePath, request.operationId, request.dataEpoch, readCoordinator);
      }
      DuplicateQueryService::GroupsRequest groupsRequest{
        request.databasePath,
        request.mediaMode,
        request.scopes,
        request.excludedScopes,
        request.maxGroups,
        request.offsetGroups,
        request.groupSort,
        request.includeTotalGroupCount,
        context,
        request.groupsSummaryPath,
        request.groupsSummaryRevision,
        request.committedResultsGeneration};
      groupsRequest.minimumCopies = request.minimumCopies;
      groupsRequest.searchQuery = request.searchQuery;
      groupsRequest.groupsSummaryPatchBaseRevision = request.groupsSummaryPatchBaseRevision;
      groupsRequest.groupsSummaryPatchGroupKeys = request.groupsSummaryPatchGroupKeys;
      DuplicateQueryService::GroupsResult loaded =
        useQueryHelper ? loadGroupsWithDatabaseQueryHelper(groupsRequest, readCoordinator)
                       : groupsResolver(groupsRequest);
      result.cancelled = loaded.cancelled;
      if (loaded.error.has_value())
      {
        result.errorMessage = loaded.error->message;
      }
      result.groups = std::move(loaded.groups);
      result.totalGroupCount = loaded.totalGroupCount;
      result.matchingGroupCount = loaded.matchingGroupCount;
      result.totalGroupCountKnown = loaded.totalGroupCountKnown;
      result.overviewMetrics = loaded.overviewMetrics;
      result.groupsSummaryCacheHit = loaded.groupsSummaryCacheHit;
      result.groupsLoadPhaseTimings = loaded.groupsLoadPhaseTimings;
      result.groupsSummaryValid = !request.groupsSummaryPath.isEmpty()
                                  && loaded.groupsSummaryPath == request.groupsSummaryPath;
      result.elapsedMs = timer.elapsed();
      return result;
    });
  m_duplicateGroupsLoadWatcher.setFuture(future);
}

void AppController::refreshPartialResultsFlagIfPending()
{
  if (
    !m_partialResultsRefreshPending || m_duplicateGroupsLoadCompletionPending
    || m_pendingDuplicateGroupsLoad.valid || m_partialResultsRefreshWatcher.isRunning()
    || m_partialResultsRefreshCompletionPending
    || m_scanning || m_shuttingDown || m_controlledShutdownRequested
    || m_scanCacheResetDrainActive || m_scanIndexResetRequired || !m_databaseReady
    || m_database.databasePath().isEmpty())
  {
    return;
  }
  m_partialResultsRefreshPending = false;
  m_partialResultsRefreshCompletionPending = true;
  const quint64 generation = ++m_partialResultsRefreshGeneration;
  const quint64 dataEpoch = m_dataEpoch;
  const QString databasePath = m_database.databasePath();
  const QString operationId =
    dedup::diagnostics::createOperationId(QStringLiteral("partial-results-refresh"));
  const std::shared_ptr<DatabaseReadCoordinator> readCoordinator = m_databaseReadCoordinator;
  auto cancelToken = std::make_shared<std::atomic_bool>(false);
  m_partialResultsRefreshCancelToken = cancelToken;
  QFuture<PartialResultsRefreshResult> future = QtConcurrent::run(
    [generation, dataEpoch, databasePath, operationId, readCoordinator, cancelToken]() {
      PartialResultsRefreshResult result;
      result.generation = generation;
      result.dataEpoch = dataEpoch;
      result.hasPartialResults = queryPartialResultsFlagOffThread(
        databasePath, operationId, dataEpoch, readCoordinator, cancelToken);
      return result;
    });
  m_partialResultsRefreshWatcher.setFuture(future);
}

void AppController::onPartialResultsRefreshFinished()
{
  const PartialResultsRefreshResult result = m_partialResultsRefreshWatcher.result();
  m_partialResultsRefreshCompletionPending = false;
  m_partialResultsRefreshCancelToken.reset();
  const auto resumeDeferredScan = qScopeGuard([this]() {
    if (m_scanStartDeferredForDatabaseReader)
    {
      QTimer::singleShot(0, this, &AppController::resumeDeferredScanStartAfterDatabaseReader);
    }
  });
  if (m_shuttingDown)
  {
    return;
  }
  const bool current =
    result.generation == m_partialResultsRefreshGeneration && result.dataEpoch == m_dataEpoch;
  if (current)
  {
    if (result.hasPartialResults.has_value())
    {
      setPartialResultsAvailable(*result.hasPartialResults);
      if (m_partialResultsRefreshPending)
      {
        refreshPartialResultsFlagIfPending();
      }
    }
    else if (!m_scanCacheResetDrainActive)
    {
      // Read lease was denied (for example a scan barrier) or open failed; keep armed for a
      // later groups load without spinning here.
      m_partialResultsRefreshPending = true;
    }
  }
  else if (m_partialResultsRefreshPending)
  {
    refreshPartialResultsFlagIfPending();
  }
}

void AppController::settleScanResultsReloadWithoutDispatch(const QString& reason)
{
  if (!m_scanResultsReloadPending)
  {
    return;
  }

  m_scanResultsReloadPending = false;
  const QString primaryStatus =
    std::exchange(m_scanResultsReloadCompletionStatus, QString());
  m_scanFinishing = false;
  emit scanStartStateChanged();
  emit storageDiagnosticsChanged();
  refreshIdleScanContract();
  maybeStartDeferredStorageDiagnostics();
  requestDirectoryIssueCountRefresh();

  m_resultsReadyForTrash = false;
  const QString boundedReason = reason.trimmed().isEmpty()
                                  ? QStringLiteral("Couldn't load the new results. Showing previous results.")
                                  : reason.trimmed();
  if (!primaryStatus.isEmpty())
  {
    setStatus(primaryStatus + QLatin1Char(' ') + boundedReason);
  }
  else
  {
    setStatus(boundedReason);
  }
  resetScanProgressState();
  notifyCanMoveMarkedToTrashDependencyChanged();
  scheduleBackgroundMaintenance();
}

void AppController::refreshGroupsAfterUserCancellation()
{
  // Saving is complete. This is ordinary presentation work, so the next scan
  // may cancel/drain its reader without reopening the cancellation boundary.
  // Keep the terminal status revision distinct from the reader's revision:
  // its success/error callback must not replace the cancellation diagnosis.
  const QString cancellationStatus = m_statusMessage;
  // Force a new generation after the persistence boundary instead of reusing
  // an equivalent reader whose snapshot may predate the saved rows. With the
  // scan idle, committedGenerationChanged still creates an ordinary page load.
  refreshGroupsFromDatabase(false, true);
  if (!cancellationStatus.isEmpty())
  {
    setStatus(cancellationStatus);
  }
}

void AppController::onDuplicateGroupsLoadFinished()
{
  const GuiHandlerTimer guiHandlerTimer("onDuplicateGroupsLoadFinished");
  DuplicateGroupsLoadResult result = m_duplicateGroupsLoadWatcher.result();
  const qsizetype returnedGroupCount = result.groups.size();
  m_duplicateGroupsLoadCompletionPending = false;
  m_duplicateGroupsLoadCancelToken.reset();
  const auto resumeDeferredScan = qScopeGuard([this]() {
    if (m_scanStartDeferredForDatabaseReader)
    {
      QTimer::singleShot(0, this, &AppController::resumeDeferredScanStartAfterDatabaseReader);
    }
  });
  const DuplicateGroupsLoadRequest completedRequest = m_activeDuplicateGroupsLoadRequest;
  removeRetiredGroupsSummaries();
  if (!result.errorMessage.isEmpty())
  {
    // Only a failed load may have left a file that does not match its key.
    // A cancelled load leaves either the previous summary or a file that the
    // key check rejects, so the base revision stays valid.
    if (!DuplicateQueryService::removeGroupsSummary(completedRequest.groupsSummaryPath)
        && !completedRequest.groupsSummaryPath.isEmpty()
        && completedRequest.groupsSummaryPath == m_groupsSummaryPath)
    {
      // Leftovers (for example a hot journal) must not meet a new build.
      m_retiredGroupsSummaryPaths.insert(m_groupsSummaryPath);
      m_groupsSummaryPath.clear();
    }
    if (!completedRequest.groupsSummaryPath.isEmpty()
        && (completedRequest.groupsSummaryPath == m_groupsSummaryPath
            || m_groupsSummaryPath.isEmpty()))
    {
      // The next load rebuilds this file from scratch; nothing to patch.
      m_groupsSummaryPatchBaseRevision = 0;
      m_groupsSummaryPatchGroupRevisions.clear();
    }
  }
  else if (result.groupsSummaryValid && completedRequest.groupsSummaryPath == m_groupsSummaryPath
           && completedRequest.groupsSummaryRevision >= m_groupsSummaryPatchBaseRevision
           && completedRequest.groupsSummaryRevision >= m_groupsSummaryInvalidatedRevision)
  {
    // The file now matches this revision; only later changes remain pending.
    m_groupsSummaryPatchBaseRevision = completedRequest.groupsSummaryRevision;
    m_groupsSummaryPatchGroupRevisions.removeIf([&](QHash<QString, quint64>::iterator entry) {
      return entry.value() <= completedRequest.groupsSummaryRevision;
    });
  }
  else if (!result.groupsSummaryValid && !result.cancelled
           && !completedRequest.groupsSummaryPath.isEmpty()
           && completedRequest.groupsSummaryPath == m_groupsSummaryPath)
  {
    // Direct-query fallback (delete-pending file, surviving sidecar): never offer this name again.
    // Any queued load still naming this path is re-pointed in startDuplicateGroupsLoad().
    m_retiredGroupsSummaryPaths.insert(m_groupsSummaryPath);
    m_groupsSummaryPath.clear();
    m_groupsSummaryPatchBaseRevision = 0;
    m_groupsSummaryPatchGroupRevisions.clear();
  }
  if (result.groupsSummaryValid && !m_groupsSummaryCacheTag.isEmpty())
  {
    DuplicateQueryService::pruneGroupsSummaries(
      m_groupsSummaryCacheTag,
      {completedRequest.groupsSummaryPath, m_groupsSummaryPath,
       m_pendingDuplicateGroupsLoad.groupsSummaryPath},
      2);
  }

  m_activeDuplicateGroupsLoadRequest = DuplicateGroupsLoadRequest();
  const bool currentEpochResult =
    result.generation == m_duplicateGroupsLoadGeneration && result.dataEpoch == m_dataEpoch
    && completedRequest.minimumCopies == qMax(2, m_minimumDuplicateCopies)
    && completedRequest.searchQuery == m_groupSearchQuery;
  const bool scanPreemptionMarkerMatches =
    completedRequest.generation != 0 && completedRequest.generation == result.generation
    && m_duplicateGroupsLoadCancellationMarker.generation == result.generation
    && m_duplicateGroupsLoadCancellationMarker.reason
         == DuplicateGroupsLoadCancellationReason::ScanPreemption;
  // A scan-preemption marker records controller intent, not only the helper's
  // eventual cancellation flag.  A reader can observe cancellation too late
  // and still return a success/error result.  Preserve the normal current-
  // epoch cancellation handoff, neutralize a stale completion regardless of
  // its return flag, and keep a non-cancelled current-epoch result
  // authoritative (including a genuine current-epoch error).
  const bool scanPreempted =
    scanPreemptionMarkerMatches && (result.cancelled || !currentEpochResult);
  // A current-epoch reader can also be cancelled by the writer's WAL/reader
  // boundary without the controller having recorded an explicit
  // ScanPreemption marker.  While a scan is active, keep that cancellation a
  // neutral, retryable handoff: the visible committed model remains useful
  // and the user can load it again after the scan.  Restrict this to a
  // current-epoch result so stale generations and genuine current errors keep
  // their existing handling.
  const bool activeScanCancellation =
    result.cancelled && currentEpochResult && completedRequest.valid
    && completedRequest.generation == result.generation
    && completedRequest.dataEpoch == result.dataEpoch && m_scanning && !m_scanFinishing;
  if (m_duplicateGroupsLoadCancellationMarker.generation == result.generation)
  {
    m_duplicateGroupsLoadCancellationMarker = DuplicateGroupsLoadCancellationMarker();
  }
  bool appliedSuccessfulResult = false;
  if (m_shuttingDown)
  {
    return;
  }
  if (result.partialResultsRequested)
  {
    if (result.hasPartialResults.has_value() && currentEpochResult && !scanPreempted)
    {
      ++m_partialResultsRefreshGeneration;
      setPartialResultsAvailable(*result.hasPartialResults);
    }
    else
    {
      m_partialResultsRefreshPending = true;
    }
  }
  bool loadedPageHasMore = false;
  if (!result.cancelled && !scanPreempted && currentEpochResult)
  {
    if (result.errorMessage.isEmpty())
    {
      const bool hasSubFilter =
        completedRequest.minimumCopies > 2 || !completedRequest.searchQuery.isEmpty();
      if (
        result.totalGroupCountKnown && result.groups.isEmpty()
        && completedRequest.offsetGroups > 0)
      {
        const qint64 matchingCount =
          hasSubFilter ? result.matchingGroupCount : result.totalGroupCount;
        m_duplicateGroupPageOffset = static_cast<int>(qMin<qint64>(
          std::numeric_limits<int>::max() - kMaxVisibleDuplicateGroups,
          (qMax<qint64>(0, matchingCount - 1) / kMaxVisibleDuplicateGroups)
            * kMaxVisibleDuplicateGroups));
        refreshGroupsFromDatabase(true);
        if (
          m_scanResultsReloadPending && !m_duplicateGroupsLoadCompletionPending
          && !m_duplicateGroupsLoadWatcher.isRunning()
          && !m_activeDuplicateGroupsLoadRequest.valid && !m_pendingDuplicateGroupsLoad.valid)
        {
          settleScanResultsReloadWithoutDispatch(
            QStringLiteral(
              "Couldn't load the new results. Showing previous results."));
        }
        return;
      }
      std::optional<dedup::DuplicateGroup> pinnedSelection;
      const QString selectedGroupKeyAtApply = m_selectedGroupKey;
      const quint64 selectionRevisionAtApply = m_selectedGroupSelectionRevision;
      if (!selectedGroupKeyAtApply.isEmpty())
      {
        const dedup::DuplicateGroup* selected = findGroupByKey(selectedGroupKeyAtApply);
        if (selected != nullptr)
        {
          pinnedSelection = *selected;
        }
      }
      loadedPageHasMore = result.groups.size() > kMaxVisibleDuplicateGroups;
      if (loadedPageHasMore)
      {
        result.groups.resize(kMaxVisibleDuplicateGroups);
      }
      m_duplicateGroupCompanionKey.clear();
      if (
        pinnedSelection.has_value() && m_selectedGroupKey == selectedGroupKeyAtApply
        && m_selectedGroupSelectionRevision == selectionRevisionAtApply)
      {
        const bool selectionOnPage =
          std::ranges::any_of(result.groups, [&](const dedup::DuplicateGroup& group) {
            return group.key == pinnedSelection->key;
          });
        if (!selectionOnPage)
        {
          // Keep at most one fixed-size-page companion so file details and marks do not vanish
          // merely because the user navigated to the adjacent page.
          m_duplicateGroupCompanionKey = pinnedSelection->key;
          result.groups.push_back(std::move(*pinnedSelection));
          QJsonObject fields;
          fields.insert(QStringLiteral("group_key"), selectedGroupKeyAtApply);
          fields.insert(
            QStringLiteral("selection_revision"),
            static_cast<qint64>(selectionRevisionAtApply));
          fields.insert(QStringLiteral("visible_page_rows"), result.groups.size());
          logDuplicateGroupsDiagnostic(
            result.operationId,
            QStringLiteral("duplicate_group_selection_pinned"),
            std::move(fields));
        }
      }
      m_duplicateGroupData = std::move(result.groups);
      const qint64 previousDuplicateGroupTotalCount = m_duplicateGroupTotalCount;
      const qint64 previousMatchingCount = m_matchingDuplicateGroupTotalCount;
      const bool previousMatchingKnown = m_matchingDuplicateGroupTotalCountKnown;
      if (result.totalGroupCountKnown)
      {
        m_duplicateGroupTotalCount = qMax<qint64>(0, result.totalGroupCount);
        m_duplicateGroupTotalCountKnown = true;
        m_matchingDuplicateGroupTotalCount = qMax<qint64>(
          0, hasSubFilter ? result.matchingGroupCount : result.totalGroupCount);
        m_matchingDuplicateGroupTotalCountKnown = true;
      }
      if (result.overviewMetrics.valid)
      {
        setOverviewMetrics(result.overviewMetrics);
      }
      else if (!completedRequest.progressiveResultsRefresh)
      {
        setOverviewMetrics({});
      }
      m_duplicateGroupProvenance = m_partialResultsAvailable ? DuplicateGroupProvenance::Partial
                                                              : DuplicateGroupProvenance::Committed;
      rebuildGroupVariantsFromData();
      // The visible page can remain byte-for-byte identical while progressive
      // commits change the exact total. In that case the model emits no row
      // notification, so explicitly wake bindings such as the header badge.
      if (result.totalGroupCountKnown
          && (previousDuplicateGroupTotalCount != m_duplicateGroupTotalCount
              || previousMatchingCount != m_matchingDuplicateGroupTotalCount || !previousMatchingKnown))
      {
        emit duplicateGroupsChanged();
      }
      const bool resultsReadyForTrash =
        !m_scanning && (!m_scanFinishing || m_scanResultsReloadPending)
        && !m_partialPersistenceInProgress;
      const bool refreshSelectedLocations =
        completedRequest.progressiveResultsRefresh && !m_selectedGroupKey.isEmpty();
      // The readiness branch below rebuilds again; the location request still needs this
      // rebuild's selected-files load state first.
      if (!resultsReadyForTrash || refreshSelectedLocations)
      {
        rebuildSelectedFiles();
      }
      if (refreshSelectedLocations)
      {
        cancelSelectedLocationQueries(true);
        requestSelectedLocationIndex();
      }
      if (resultsReadyForTrash)
      {
        m_resultsReadyForTrash = true;
        // A cached selection may have been rebuilt above while saved results
        // were still gated. Rebuild once more after the atomic readiness flip
        // so its canTrash/eligibility fields cannot remain stale and read-only.
        rebuildSelectedFiles();
        if (!m_scanResultsReloadPending)
        {
          resetScanProgressState();
        }
        notifyCanMoveMarkedToTrashDependencyChanged();
      }
      appliedSuccessfulResult = true;
    }
    else
    {
      if (
        completedRequest.generation == result.generation
        && completedRequest.dataEpoch == result.dataEpoch
        && completedRequest.statusRevision == m_statusRevision && !m_scanResultsReloadPending)
      {
        qCWarning(dedup::diagnostics::database).noquote()
          << "Duplicate groups are temporarily unavailable:" << result.errorMessage;
        setStatus(QStringLiteral("Couldn't load results. Try again."));
      }
    }
  }

  bool startedPendingLoad = false;
  if (m_pendingDuplicateGroupsLoad.valid)
  {
    DuplicateGroupsLoadRequest pending = std::move(m_pendingDuplicateGroupsLoad);
    m_pendingDuplicateGroupsLoad = DuplicateGroupsLoadRequest();
    // A progressive reader queued during an active scan is dropped; the terminal reload replaces it.
    const bool dropProgressiveReader =
      pending.progressiveResultsRefresh && m_scanning && !m_scanFinishing;
    if (
      !dropProgressiveReader && pending.generation == m_duplicateGroupsLoadGeneration
      && pending.dataEpoch == m_dataEpoch
      && pending.minimumCopies == qMax(2, m_minimumDuplicateCopies)
      && pending.searchQuery == m_groupSearchQuery)
    {
      startDuplicateGroupsLoad(std::move(pending));
      startedPendingLoad = true;
    }
  }
  if (!startedPendingLoad && m_partialResultsRefreshPending && !result.partialResultsRequested)
  {
    refreshPartialResultsFlagIfPending();
  }

  if (
    appliedSuccessfulResult && !startedPendingLoad
    && completedRequest.generation == result.generation
    && completedRequest.dataEpoch == result.dataEpoch
    && completedRequest.statusRevision == m_statusRevision
    && !completedRequest.progressiveResultsRefresh
    && m_scanResultsReloadCompletionStatus.isEmpty())
  {
    const QString groupCount = countPhraseForStatus(
      duplicateGroupCount(), QStringLiteral("duplicate group"), QStringLiteral("duplicate groups"));
    if (loadedPageHasMore)
    {
      setStatus(
        m_partialResultsAvailable
          ? QStringLiteral("Partial results ready. Showing %1.").arg(groupCount)
          : QStringLiteral("Results ready. Showing %1.").arg(groupCount));
    }
    else
    {
      setStatus(
        m_partialResultsAvailable
          ? QStringLiteral("Partial results ready. %1 so far.").arg(groupCount)
          : QStringLiteral("Results ready. %1 found.").arg(groupCount));
    }
  }

  if (!startedPendingLoad)
  {
    const bool canLoadMore = appliedSuccessfulResult && loadedPageHasMore;
    const bool canLoadPrevious =
      appliedSuccessfulResult && completedRequest.offsetGroups > 0;
    if (
      m_duplicateGroupsCanLoadMore != canLoadMore
      || m_duplicateGroupsCanLoadPrevious != canLoadPrevious
      || m_duplicateGroupsLoadingMore)
    {
      m_duplicateGroupsCanLoadMore = canLoadMore;
      m_duplicateGroupsCanLoadPrevious = canLoadPrevious;
      m_duplicateGroupsLoadingMore = false;
      emit duplicateGroupPaginationChanged();
    }
  }

  if (
    appliedSuccessfulResult && !startedPendingLoad
    && (m_scanCommitSummaryPending || !m_lastScanCommitSummary.isEmpty()))
  {
    // Seal a new scan summary only after the terminal request has drained any
    // older/pending query. Later authoritative reloads (for example after
    // maintenance repairs cache identities) update only the current-total
    // portion while preserving the scan's transactionally attributed row count.
    refreshLastScanCommitSummary();
    m_scanCommitSummaryPending = false;
  }

  if (m_scanResultsReloadPending && !startedPendingLoad)
  {
    // This foreground reload is the terminal scan-finalization boundary.
    // Best-effort stale-cache cleanup must not compete with it for the global
    // worker pool or database I/O.
    m_scanResultsReloadPending = false;
    const QString preservedTerminalStatus =
      std::exchange(m_scanResultsReloadCompletionStatus, QString());
    const bool terminalReloadStatusIsCurrent =
      completedRequest.statusRevision == m_statusRevision;
    const bool terminalWaitDetailOwned =
      !m_scanTerminalWaitDetail.isEmpty()
      && m_scanTerminalWaitDetailStatusRevision == m_statusRevision;
    emit scanStartStateChanged();
    m_scanFinishing = false;
    emit storageDiagnosticsChanged();
    refreshIdleScanContract();
    maybeStartDeferredStorageDiagnostics();
    requestDirectoryIssueCountRefresh();
    if (!appliedSuccessfulResult && !scanPreempted)
    {
      m_resultsReadyForTrash = false;
      if (!result.cancelled && !result.errorMessage.isEmpty())
      {
        qCWarning(dedup::diagnostics::database).noquote()
          << "Committed scan results could not be reloaded:" << result.errorMessage;
      }
      const QString reloadError =
        QStringLiteral("Couldn't load the new results. Showing previous results.");
      if (!preservedTerminalStatus.isEmpty() && terminalReloadStatusIsCurrent)
      {
        setStatus(preservedTerminalStatus + QLatin1Char(' ') + reloadError);
      }
      else if (preservedTerminalStatus.isEmpty())
      {
        setStatus(reloadError);
      }
    }
    else if (!preservedTerminalStatus.isEmpty() && terminalReloadStatusIsCurrent)
    {
      setStatus(preservedTerminalStatus);
    }
    if (terminalWaitDetailOwned && terminalReloadStatusIsCurrent
        && (appliedSuccessfulResult || scanPreempted))
    {
      markScanTerminalWaitDetailStatusCurrent();
    }
    resetScanProgressState();
    notifyCanMoveMarkedToTrashDependencyChanged();
    scheduleBackgroundMaintenance();
  }
  else if (
    !startedPendingLoad && m_pendingBackgroundMaintenance && !m_scanning && !m_scanFinishing
    && !m_partialPersistenceInProgress)
  {
    // A maintenance slice that removed rows reloads the visible groups before
    // continuing from its saved cursor. Resume after the idle window once
    // that foreground query has released worker/database resources.
    scheduleBackgroundMaintenance();
  }

  if (!startedPendingLoad)
  {
    if (appliedSuccessfulResult)
    {
      setDuplicateGroupsLoadState(DuplicateGroupsLoadPhase::Idle);
    }
    else if (scanPreempted || activeScanCancellation)
    {
      // Scan admission or a later writer boundary cancelled this reader to
      // keep its snapshot from pinning the WAL. Keep any current model and
      // expose a neutral settled state; an automatic reload must wait until
      // the scan has finished instead of flashing an error or empty pane.
      setDuplicateGroupsLoadState(
        DuplicateGroupsLoadPhase::Deferred,
        QStringLiteral("Results will appear after the scan."));
    }
    else if (
      completedRequest.progressiveResultsRefresh
      || (result.cancelled && m_scanning && !m_scanFinishing))
    {
      // Preserve the existing settlement for older progressive requests.
      // Only a current request cancelled by the active scan gains Deferred.
      setDuplicateGroupsLoadState(DuplicateGroupsLoadPhase::Idle);
    }
    else
    {
      const QString error =
        !result.errorMessage.isEmpty()
          ? QStringLiteral("Duplicate groups could not be loaded: %1").arg(result.errorMessage)
          : result.cancelled
              ? QStringLiteral("Duplicate-group loading was interrupted. Retry results.")
              : QStringLiteral("Duplicate-group loading did not produce a current result. Retry results.");
      setDuplicateGroupsLoadState(DuplicateGroupsLoadPhase::Failed, error);
    }

    dispatchPendingSelectedFilesAfterGroupsLoad();
    if (
      !m_selectedGroupKey.isEmpty() && !m_selectedGroupDetailsLoading
      && m_finalFilesByGroup.contains(m_selectedGroupKey))
    {
      requestSelectedLocationIndex();
    }
  }

  // A terminal results reload can outlive a cancelled controlled-shutdown
  // request.  The shutdown path intentionally clears the pending scan request
  // before it asks the current scan/query to settle, while the user is still
  // allowed to keep the application open.  In that case the old preparation
  // phase (usually WaitingForResults) must not remain visible after the final
  // group callback has settled: there is no request left that could make
  // progress.  Keep an actual rejection visible, and never disturb a newer
  // request or repair continuation.
  if (
    !startedPendingLoad && !m_scanStartRequestPending && !m_scanStartPendingAfterCleanup
    && !m_scanStartDeferredForDatabaseReader && !m_scanning && !m_scanFinishing
    && !m_partialPersistenceInProgress && !m_excludedWorkRepairWatcher.isRunning()
    && m_scanStartPhase != ScanStartPhase::Idle && m_scanStartPhase != ScanStartPhase::Blocked)
  {
    setScanStartState(ScanStartPhase::Idle);
  }

  QJsonObject finishedFields;
  finishedFields.insert(QStringLiteral("generation"), static_cast<qint64>(result.generation));
  finishedFields.insert(QStringLiteral("elapsed_ms"), result.elapsedMs);
  finishedFields.insert(QStringLiteral("summary_cache_hit"), result.groupsSummaryCacheHit);
  finishedFields.insert(QStringLiteral("phase_ms"), result.groupsLoadPhaseTimings);
  finishedFields.insert(QStringLiteral("group_sort"), completedRequest.groupSort);
  finishedFields.insert(QStringLiteral("offset_groups"), completedRequest.offsetGroups);
  finishedFields.insert(QStringLiteral("group_count"), returnedGroupCount);
  finishedFields.insert(QStringLiteral("applied"), appliedSuccessfulResult);
  finishedFields.insert(QStringLiteral("cancelled"), result.cancelled);
  finishedFields.insert(QStringLiteral("scan_preemption_marker"), scanPreemptionMarkerMatches);
  finishedFields.insert(QStringLiteral("scan_preempted"), scanPreempted);
  finishedFields.insert(QStringLiteral("current_epoch"), currentEpochResult);
  finishedFields.insert(QStringLiteral("started_pending"), startedPendingLoad);
  finishedFields.insert(QStringLiteral("selection_revision"), static_cast<qint64>(m_selectedGroupSelectionRevision));
  finishedFields.insert(QStringLiteral("selected_group_key"), m_selectedGroupKey);
  finishedFields.insert(QStringLiteral("settled_phase"), duplicateGroupsLoadPhase());
  logDuplicateGroupsDiagnostic(
    result.operationId, QStringLiteral("duplicate_groups_load_finished"), std::move(finishedFields));

  QTimer::singleShot(0, this, &AppController::verifyDuplicateGroupsLoadInvariant);
}

void AppController::refreshLastScanCommitSummary()
{
  if (!m_duplicateGroupTotalCountKnown)
  {
    return;
  }

  const QString commitText =
    m_pendingScanCommittedFileResults == 0
      ? QStringLiteral("Scan commit: no new validated file results.")
      : QStringLiteral("Scan commit: %1 validated file result(s).")
          .arg(m_pendingScanCommittedFileResults);
  QString nextSummary;
  if (m_scanStartingDuplicateGroupTotalCountKnown)
  {
    const qint64 displayedDelta =
      m_duplicateGroupTotalCount - m_scanStartingDuplicateGroupTotalCount;
    const QString deltaText =
      displayedDelta > 0 ? QStringLiteral("+%1").arg(displayedDelta)
                         : QString::number(displayedDelta);
    nextSummary =
      QStringLiteral(
        "%1 Current duplicate groups: %2 (%3 versus the displayed total when the scan started).")
        .arg(commitText)
        .arg(m_duplicateGroupTotalCount)
        .arg(deltaText);
  }
  else
  {
    nextSummary =
      QStringLiteral("%1 Current duplicate groups: %2; the starting total was not loaded.")
        .arg(commitText)
        .arg(m_duplicateGroupTotalCount);
  }

  if (nextSummary == m_lastScanCommitSummary)
  {
    return;
  }
  m_lastScanCommitSummary = std::move(nextSummary);
  emit scanCommitSummaryChanged();
}

bool AppController::duplicateGroupsLoadRequestsEquivalent(
  const DuplicateGroupsLoadRequest& lhs, const DuplicateGroupsLoadRequest& rhs)
{
  return lhs.valid == rhs.valid && lhs.databasePath == rhs.databasePath && lhs.scopes == rhs.scopes
         && lhs.excludedScopes == rhs.excludedScopes && lhs.mediaMode == rhs.mediaMode
         && lhs.maxGroups == rhs.maxGroups && lhs.offsetGroups == rhs.offsetGroups
         && lhs.groupSort == rhs.groupSort
         && lhs.minimumCopies == rhs.minimumCopies
         && lhs.searchQuery == rhs.searchQuery
         && lhs.groupsSummaryRevision == rhs.groupsSummaryRevision
         && lhs.committedResultsGeneration == rhs.committedResultsGeneration
         && lhs.dataEpoch == rhs.dataEpoch
         && lhs.progressiveResultsRefresh == rhs.progressiveResultsRefresh
         && lhs.includeTotalGroupCount == rhs.includeTotalGroupCount;
}

void AppController::invalidateGroupsSummary()
{
  ++m_groupsSummaryRevision;
  m_groupsSummaryInvalidatedRevision = m_groupsSummaryRevision;
  m_groupsSummaryPatchBaseRevision = 0;
  m_groupsSummaryPatchGroupRevisions.clear();
  // Forget the path but keep the file: its durable stamp decides whether a later load adopts it.
  m_groupsSummaryPath.clear();
  if (!m_duplicateGroupsLoadCompletionPending)
    removeRetiredGroupsSummaries();
}

void AppController::removeRetiredGroupsSummaries()
{
  // A file that could not be removed stays retired: it is never offered again and is retried later.
  m_retiredGroupsSummaryPaths.removeIf(
    [](const QString& path) { return DuplicateQueryService::removeGroupsSummary(path); });
  if (m_retiredGroupsSummaryPaths.isEmpty())
    m_retiredGroupsSummaryRemovalFailureLogged = false;
  else if (!std::exchange(m_retiredGroupsSummaryRemovalFailureLogged, true))
    qCWarning(dedup::diagnostics::database).noquote()
      << QStringLiteral("Retired duplicate-group summaries could not be removed yet; retrying later (%1 file(s))")
           .arg(m_retiredGroupsSummaryPaths.size());
}

void AppController::invalidateGroupsSummaryForGroups(const QStringList& groupKeys)
{
  if (groupKeys.isEmpty())
  {
    return;
  }
  // Rebuilding the summary scans every cached file (minutes on large caches).
  // A small, exactly known change set is recomputed in place instead; the
  // query helper verifies the base revision and otherwise rebuilds.
  qsizetype pendingGroups = m_groupsSummaryPatchGroupRevisions.size();
  for (const QString& key : groupKeys)
  {
    if (!m_groupsSummaryPatchGroupRevisions.contains(key))
      ++pendingGroups;
  }
  if (m_groupsSummaryPatchBaseRevision == 0 && !m_groupsSummaryPath.isEmpty()
      && m_duplicateGroupsLoadCompletionPending
      && m_activeDuplicateGroupsLoadRequest.groupsSummaryPath == m_groupsSummaryPath
      && m_activeDuplicateGroupsLoadRequest.groupsSummaryRevision
           >= m_groupsSummaryInvalidatedRevision)
  {
    // The summary is still being built for the in-flight revision. Treat that
    // revision as the base; if the build fails, the file is removed and the
    // next load rebuilds it, ignoring the patch.
    m_groupsSummaryPatchBaseRevision = m_activeDuplicateGroupsLoadRequest.groupsSummaryRevision;
  }
  if (m_groupsSummaryPath.isEmpty() || m_groupsSummaryPatchBaseRevision == 0
      || pendingGroups > dedup::kDatabaseQueryHelperMaxSummaryPatchGroups
      || std::ranges::any_of(groupKeys, [](const QString& key) {
           return !dedup::parseGroupKey(key).has_value();
         }))
  {
    invalidateGroupsSummary();
    return;
  }
  ++m_groupsSummaryRevision;
  for (const QString& key : groupKeys)
  {
    m_groupsSummaryPatchGroupRevisions.insert(key, m_groupsSummaryRevision);
  }
}

void AppController::reloadGroupsForPendingSummaryPatches()
{
  // A completed load prunes the keys it patched. Defer like the idle reconciliation reader:
  // scans, trash, storage, relocation, resets, cache repairs, selection work, a queued Keep best
  // and shutdown own the reader slot.
  // A reload that did not prune its keys is not repeated until new keys arrive.
  if (m_groupsSummaryPatchGroupRevisions.size() < kGroupsSummaryPatchReloadKeys
      || m_groupsSummaryRevision == m_groupsSummaryPatchReloadRevision
      || m_duplicateGroupsLoadCompletionPending || m_shuttingDown || m_controlledShutdownRequested
      || !m_databaseReady || m_scanning || m_scanFinishing || m_scanStartRequestPending
      || m_scanStartPendingAfterCleanup || m_partialPersistenceInProgress
      || m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending
      || m_scanCacheResetRequested || m_scanIndexResetInProgress || m_scanIndexResetRequired
      || m_trashOperationInProgress || m_trashRecoveryInProgress
      || databaseStorageOperationInProgress() || storageMaintenanceInProgress()
      || m_storageMaintenanceWaitingForAutomaticCleanup || m_databaseCandidateWatcher.isRunning()
      || !m_candidateDatabasePath.isEmpty()
      || m_excludedScopePruneWatcher.isRunning() || m_excludedWorkRepairWatcher.isRunning()
      || m_manualCacheVerificationRunWatcher.isRunning()
      || m_selectedGroupDetailsLoading || m_selectedFilesLoadCompletionPending
      || m_bulkMarkWatcher.isRunning() || bulkMarkInProgress() || groupVerificationInProgress())
  {
    return;
  }
  // Background upkeep: keep the user's last status (for example a Recycle Bin result) and the
  // settled banner. The restored status revision also keeps the completion from replacing it.
  const QString status = m_statusMessage;
  const bool terminalWaitDetailOwned = !m_scanTerminalWaitDetail.isEmpty()
    && m_scanTerminalWaitDetailStatusRevision == m_statusRevision;
  const DuplicateGroupsLoadPhase loadPhase = m_duplicateGroupsLoadPhase;
  const QString loadStatus = m_duplicateGroupsLoadStatus;
  refreshGroupsFromDatabase(true);
  if (m_duplicateGroupsLoadCompletionPending)
    m_groupsSummaryPatchReloadRevision = m_groupsSummaryRevision;
  setDuplicateGroupsLoadState(loadPhase, loadStatus);
  setStatus(status);
  if (terminalWaitDetailOwned)
    markScanTerminalWaitDetailStatusCurrent();
}

void AppController::refreshGroupsFromDatabase(
  const bool preservePageState, const bool committedGenerationChanged,
  const bool preserveMarks, const bool groupsSummaryAlreadyInvalidated)
{
  // An incompatible cache awaiting its confirmed reset has an unvalidated
  // layout; group queries against it could fail or report wrong results.
  if (m_scanCacheResetDrainActive || m_scanIndexResetRequired)
  {
    return;
  }
  if (!ensureDatabaseReady(
        QStringLiteral("Saved scan data is still loading. Try again shortly.")))
  {
    return;
  }
  if (resultScopes().isEmpty())
  {
    clearDuplicateResultsForNoConfiguredScopes();
    return;
  }

  const bool progressiveResultsRefresh =
    committedGenerationChanged && m_scanning && !m_scanFinishing;
  if (!preservePageState || committedGenerationChanged)
  {
    if (!groupsSummaryAlreadyInvalidated || committedGenerationChanged)
      invalidateGroupsSummary();
    // As with the unfiltered total, retain the last authoritative count for
    // this threshold during progressive paging. Recounting on every commit
    // would turn each bounded page refresh into a full aggregate scan.
    if (!progressiveResultsRefresh && m_matchingDuplicateGroupTotalCountKnown)
    {
      m_matchingDuplicateGroupTotalCountKnown = false;
      emit duplicateGroupsChanged();
    }
  }
  DuplicateGroupsLoadRequest request;
  request.databasePath = m_database.databasePath();
  request.scopes = resultScopes();
  request.excludedScopes = resultExcludedScopes();
  request.mediaMode = m_mediaMode;
  request.maxGroups = kMaxVisibleDuplicateGroups + kDuplicateGroupQueryLookahead;
  request.offsetGroups = m_duplicateGroupPageOffset;
  request.groupSort = m_groupSort;
  request.minimumCopies = qMax(2, m_minimumDuplicateCopies);
  request.searchQuery = m_groupSearchQuery;
  request.generation = m_duplicateGroupsLoadGeneration + 1;
  request.dataEpoch = m_dataEpoch;
  request.preservePageState = preservePageState;
  request.progressiveResultsRefresh = progressiveResultsRefresh;
  request.includeTotalGroupCount =
    !request.progressiveResultsRefresh || !m_duplicateGroupTotalCountKnown
    || !m_matchingDuplicateGroupTotalCountKnown;
  if (!m_scanning && !request.progressiveResultsRefresh)
  {
    // The newest persisted file of this view is reused; an empty tag means no database init yet.
    if (m_groupsSummaryPath.isEmpty())
      m_groupsSummaryPath =
        m_groupsSummaryCacheTag.isEmpty()
          ? DuplicateQueryService::newGroupsSummaryPath()
          : DuplicateQueryService::groupsSummaryPathForView(
              m_groupsSummaryCacheTag,
              DuplicateQueryService::groupsSummaryViewTag(
                request.mediaMode, request.scopes, request.excludedScopes),
              m_retiredGroupsSummaryPaths);
    request.groupsSummaryPath = m_groupsSummaryPath;
    request.groupsSummaryRevision = m_groupsSummaryRevision;
    request.committedResultsGeneration = m_latestCommittedResultsGenerationObserved;
  }
  request.selectionRevision = m_selectedGroupSelectionRevision;
  request.selectedGroupKeyAtStart = m_selectedGroupKey;
  request.operationId =
    dedup::diagnostics::createOperationId(QStringLiteral("duplicate-groups-load"));
  request.loadPhase =
    m_scanResultsReloadPending || m_scanFinishing
      ? DuplicateGroupsLoadPhase::LoadingTerminalResults
      : (request.progressiveResultsRefresh ? DuplicateGroupsLoadPhase::Refreshing
                                           : DuplicateGroupsLoadPhase::LoadingPage);
  request.valid = true;

  if (request.databasePath.isEmpty())
  {
    return;
  }

  if (m_duplicateGroupsLoadCompletionPending)
  {
    const bool identicalPending =
      m_pendingDuplicateGroupsLoad.valid
      && duplicateGroupsLoadRequestsEquivalent(m_pendingDuplicateGroupsLoad, request);
    const bool identicalActive =
      !m_pendingDuplicateGroupsLoad.valid
      && m_activeDuplicateGroupsLoadRequest.generation == m_duplicateGroupsLoadGeneration
      && duplicateGroupsLoadRequestsEquivalent(m_activeDuplicateGroupsLoadRequest, request);
    if (!committedGenerationChanged && (identicalPending || identicalActive))
    {
      return;
    }
  }

  if (!preservePageState)
  {
    m_activeSelectedFilesLoadGroupKey.clear();
    m_pendingSelectedFilesLoad = SelectedFilesLoadRequest();
    m_selectedFilesLoadGeneration += 1;
    if (m_selectedFilesLoadCancelToken)
    {
      m_selectedFilesLoadCancelToken->store(true);
    }
    if (m_bulkMarkCancelToken)
    {
      m_bulkMarkCancelToken->store(true);
    }
    m_bulkMarkGeneration += 1;
  }
  m_pendingDuplicateGroupsLoad = DuplicateGroupsLoadRequest();
  if (!preservePageState)
  {
    if (!preserveMarks)
    {
      clearGroupMarkStateCache(true);
    }
    clearGroupFileCaches(true);
    if (!preserveMarks && !m_markedForTrash.isEmpty())
    {
      clearAllMarkedForTrash();
      notifyMarkedForTrashChanged();
    }
    if (!m_selectedFileModel->isEmpty())
    {
      m_selectedFileModel->clear(true);
      emit selectedFilesChanged();
    }
    if (!m_duplicateGroupModel->isEmpty())
    {
      rebuildGroupVariantsFromData();
    }
  }

  request.generation = ++m_duplicateGroupsLoadGeneration;
  setDuplicateGroupsLoadState(request.loadPhase, duplicateGroupsLoadPhaseStatus(request.loadPhase));

  if (!m_scanResultsReloadPending && !request.progressiveResultsRefresh)
  {
    setStatus(QStringLiteral("Loading duplicate groups..."));
  }
  request.statusRevision = m_statusRevision;

  if (m_duplicateGroupsLoadCompletionPending)
  {
    // A summary build can take minutes on a large cache. Let it finish when the
    // next request reuses the same summary file (sort, page, or a patchable
    // change); that request then reads or patches it instead of starting over.
    // A build from before a full invalidation is stale even when the same file is chosen again.
    const bool reusesActiveSummary =
      !request.groupsSummaryPath.isEmpty()
      && request.groupsSummaryPath == m_activeDuplicateGroupsLoadRequest.groupsSummaryPath
      && m_activeDuplicateGroupsLoadRequest.groupsSummaryRevision
           >= m_groupsSummaryInvalidatedRevision
      && QFileInfo::exists(request.groupsSummaryPath);
    if (!request.progressiveResultsRefresh && !reusesActiveSummary
        && m_duplicateGroupsLoadCancelToken)
    {
      m_duplicateGroupsLoadCancelToken->store(true);
    }
    m_pendingDuplicateGroupsLoad = request;
    return;
  }

  startDuplicateGroupsLoad(std::move(request));
}

void AppController::rebuildGroupVariantsFromData()
{
  // Mirrors duplicateGroupOrderByClause() in DatabaseManager.cpp, including its signature
  // tie-break, so equal rows keep the SQL page order (lowercase hex sorts like the hash BLOB).
  std::sort(
    m_duplicateGroupData.begin(),
    m_duplicateGroupData.end(),
    [&](const dedup::DuplicateGroup& lhs, const dedup::DuplicateGroup& rhs) {
      switch (m_groupSort)
      {
        case 1:
          if (lhs.totalBytes != rhs.totalBytes)
          {
            return lhs.totalBytes > rhs.totalBytes;
          }
          break;
        case 2:
          if (lhs.totalBytes != rhs.totalBytes)
          {
            return lhs.totalBytes < rhs.totalBytes;
          }
          break;
        case 3:
          if (lhs.sizeBytes != rhs.sizeBytes)
          {
            return lhs.sizeBytes > rhs.sizeBytes;
          }
          break;
        case 4:
          if ((lhs.oldestMs <= 0) != (rhs.oldestMs <= 0))
          {
            return rhs.oldestMs <= 0;
          }
          if (lhs.oldestMs != rhs.oldestMs)
          {
            return lhs.oldestMs < rhs.oldestMs;
          }
          break;
        case 5:
          if (lhs.newestMs != rhs.newestMs)
          {
            return lhs.newestMs > rhs.newestMs;
          }
          break;
        case 6:
        case 7:
        {
          const qint64 lhsReclaimable = lhs.totalBytes - lhs.sizeBytes;
          const qint64 rhsReclaimable = rhs.totalBytes - rhs.sizeBytes;
          if (lhsReclaimable != rhsReclaimable)
          {
            return m_groupSort == 6 ? lhsReclaimable > rhsReclaimable
                                    : lhsReclaimable < rhsReclaimable;
          }
          break;
        }
        default:
          if (lhs.occurrences != rhs.occurrences)
          {
            return lhs.occurrences > rhs.occurrences;
          }
          if (lhs.totalBytes != rhs.totalBytes)
          {
            return lhs.totalBytes > rhs.totalBytes;
          }
          break;
      }
      if (lhs.occurrences != rhs.occurrences)
      {
        return lhs.occurrences > rhs.occurrences;
      }
      return std::tie(lhs.hashHex, lhs.sizeBytes, lhs.mediaType, lhs.width, lhs.height)
             < std::tie(rhs.hashHex, rhs.sizeBytes, rhs.mediaType, rhs.width, rhs.height);
    });

  QVector<QVariantMap> nextDuplicateGroupVariants;
  nextDuplicateGroupVariants.reserve(m_duplicateGroupData.size());
  for (const dedup::DuplicateGroup& group : m_duplicateGroupData)
  {
    if (group.key == m_duplicateGroupCompanionKey
        || group.occurrences < qMax(2, m_minimumDuplicateCopies)
        || (!m_groupSearchQuery.isEmpty()
            && !group.samplePath.contains(m_groupSearchQuery, Qt::CaseInsensitive)))
      continue;
    if (nextDuplicateGroupVariants.size() >= kMaxVisibleDuplicateGroups)
      break;
    if (
      !m_markedForTrash.isEmpty() && group.key == m_selectedGroupKey
      && !m_groupMarkStateByKey.contains(group.key))
    {
      groupMarkStateForKey(group.key);
    }
    nextDuplicateGroupVariants.push_back(groupToVariant(group));
  }
  if (m_duplicateGroupModel->setRows(std::move(nextDuplicateGroupVariants)))
  {
    emit duplicateGroupsChanged();
  }

  // A bounded page is not an authoritative inventory. The selected group may
  // remain pinned just outside the current page and is cleared only after the
  // selected-files query proves that fewer than two current occurrences remain.
}

void AppController::refreshGroupVariantForKey(const QString& groupKey)
{
  if (groupKey.isEmpty())
  {
    return;
  }

  const dedup::DuplicateGroup* group = findGroupByKey(groupKey);
  if (group == nullptr)
  {
    rebuildGroupVariantsFromData();
    return;
  }

  const int groupRow = m_duplicateGroupModel->rowForStringRole(QByteArrayLiteral("key"), groupKey);
  if (group->key == m_duplicateGroupCompanionKey
      || group->occurrences < qMax(2, m_minimumDuplicateCopies)
      || (!m_groupSearchQuery.isEmpty()
          && !group->samplePath.contains(m_groupSearchQuery, Qt::CaseInsensitive)))
  {
    if (groupRow >= 0) rebuildGroupVariantsFromData();
    return;
  }
  if (groupRow >= 0)
  {
    const QVariantMap map = m_duplicateGroupModel->rowAt(groupRow);
    const QVariantMap nextMap = groupToVariant(*group);
    if (map == nextMap)
    {
      return;
    }

    m_duplicateGroupModel->replaceRow(groupRow, nextMap);
    emit duplicateGroupsChanged();
    return;
  }

  rebuildGroupVariantsFromData();
}

QVariantMap AppController::groupToVariant(const dedup::DuplicateGroup& group) const
{
  QVariantMap map;
  map.insert(QStringLiteral("key"), group.key);
  map.insert(QStringLiteral("hash"), group.hashHex);
  map.insert(QStringLiteral("hashShort"), group.hashHex.left(12));
  map.insert(QStringLiteral("occurrences"), group.occurrences);
  map.insert(QStringLiteral("fileSize"), group.sizeBytes);
  map.insert(QStringLiteral("fileSizeHuman"), formatBytes(group.sizeBytes));
  map.insert(QStringLiteral("totalSize"), group.totalBytes);
  map.insert(QStringLiteral("totalSizeHuman"), formatBytes(group.totalBytes));
  const qint64 reclaimableSize = group.totalBytes - group.sizeBytes;
  map.insert(QStringLiteral("reclaimableSize"), reclaimableSize);
  map.insert(QStringLiteral("reclaimableSizeHuman"), formatBytes(reclaimableSize));
  map.insert(QStringLiteral("mediaType"), static_cast<int>(group.mediaType));
  map.insert(QStringLiteral("mediaLabel"), dedup::mediaTypeLabel(group.mediaType));
  map.insert(
    QStringLiteral("dimensions"),
    (group.width > 0 && group.height > 0)
      ? QStringLiteral("%1 x %2").arg(group.width).arg(group.height)
      : QStringLiteral("-"));
  map.insert(QStringLiteral("oldest"), group.oldestMs);
  map.insert(QStringLiteral("newest"), group.newestMs);
  map.insert(QStringLiteral("oldestHuman"), dedup::formatTimestamp(group.oldestMs));
  map.insert(QStringLiteral("newestHuman"), dedup::formatTimestamp(group.newestMs));
  map.insert(QStringLiteral("samplePath"), group.samplePath);
  map.insert(QStringLiteral("sampleName"), fileNameFromPath(group.samplePath));
  // Previews stay available while a scan runs. The durable scanner opens files
  // read-only with full sharing and validates each read with before/after
  // snapshots, so a preview read cannot corrupt it; the preview helper runs at
  // background priority during scans so it yields I/O to scan reads.
  const QString sampleThumbnailId = thumbnailIdFromPath(group.samplePath);
  map.insert(QStringLiteral("sampleThumbnailId"), sampleThumbnailId);
  map.insert(QStringLiteral("groupMarkState"), m_groupMarkStateByKey.value(group.key, 0));
  // Avoid per-group QFileInfo stat calls during large list rebuilds (cancel/scan snapshots).
  // newestMs is already persisted metadata and is sufficient for cache versioning.
  const qint64 sampleThumbnailVersion = sampleThumbnailId.isEmpty() ? 0 : group.newestMs;
  map.insert(QStringLiteral("sampleThumbnailVersion"), sampleThumbnailVersion);
  map.insert(
    QStringLiteral("sampleThumbnailGeneration"), QVariant::fromValue<qulonglong>(m_dataEpoch));
  map.insert(QStringLiteral("exactDuplicateVerified"), true);
  return map;
}

const dedup::DuplicateGroup* AppController::findGroupByKey(const QString& key) const
{
  for (const dedup::DuplicateGroup& group : m_duplicateGroupData)
  {
    if (group.key == key)
    {
      return &group;
    }
  }
  return nullptr;
}
