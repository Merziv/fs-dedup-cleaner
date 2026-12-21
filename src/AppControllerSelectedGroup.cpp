#include "AppController.h"
#include "AppControllerInternal.h"

#include "AppVariantListModel.h"
#include "DatabaseQueryHelperClient.h"
#include "DatabaseQueryHelperProtocol.h"
#include "Diagnostics.h"
#include "DuplicateQueryService.h"
#include "DuplicateSelection.h"
#include "PathUtils.h"

#include <QtConcurrent/QtConcurrent>
#include <QtCore/QByteArray>
#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QHash>
#include <QtCore/QJsonObject>
#include <QtCore/QMetaObject>
#include <QtCore/QSet>
#include <QtCore/QSettings>
#include <QtCore/QUuid>
#include <QtCore/QVariantMap>
#include <QtGui/QDesktopServices>
#include <QtSql/QSqlDatabase>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <algorithm>
#include <limits>
#include <tuple>
#include <utility>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <objbase.h>
#include <shlobj_core.h>
#include <shobjidl_core.h>
#include <windows.h>
#include <shellapi.h>
#endif

using app_controller_internal::kMaxVisibleFilesPerGroup;
using app_controller_internal::databaseQueryHelperError;
using app_controller_internal::runDatabaseQueryHelper;
using app_controller_internal::loadFilesWithDatabaseQueryHelper;
using app_controller_internal::logDuplicateGroupsDiagnostic;
using app_controller_internal::clearContainer;
using app_controller_internal::pruneGroupCacheToActiveSelection;
using app_controller_internal::formatBytes;
using app_controller_internal::fileNameFromPath;
using app_controller_internal::parentPathFromPath;
using app_controller_internal::boundedIntFromSize;
using app_controller_internal::thumbnailIdFromPath;

namespace {

DuplicateQueryService::LocationIndexResult buildLocationIndexWithDatabaseQueryHelper(
  const DuplicateQueryService::LocationIndexRequest& request,
  const std::shared_ptr<DatabaseReadCoordinator>& coordinator)
{
  dedup::DatabaseQueryHelperRequest helperRequest;
  helperRequest.operation = dedup::DatabaseQueryHelperOperation::BuildLocationIndex;
  helperRequest.databasePath = request.databasePath;
  helperRequest.scopes = request.scopes;
  helperRequest.excludedScopes = request.excludedScopes;
  helperRequest.group = request.group;
  helperRequest.markedPaths = request.markedPaths;
  const auto helper = runDatabaseQueryHelper(
    std::move(helperRequest), DatabaseReadKind::LocationIndex, request.context, coordinator);
  DuplicateQueryService::LocationIndexResult result;
  result.cancelled = helper.cancelled;
  result.groupKey = helper.groupKey;
  result.manifestPath = helper.manifestPath;
  result.locations = helper.locations;
  result.totalFileCount = helper.totalFileCount;
  result.recommendedKeepPath = helper.recommendedKeepPath;
  if (!helper.success && !helper.cancelled)
  {
    result.error = databaseQueryHelperError(request.context, helper.errorMessage);
  }
  return result;
}

bool applyOverflowMarksToLocationIndex(
  DuplicateQueryService::LocationIndexResult& index,
  const QStringList& overflowMarks,
  const dedup::OperationContext& context)
{
  const auto abortManifest = [&index](
                               const bool cancelled,
                               const QString& errorMessage,
                               const dedup::OperationContext& ctx) {
    DuplicateQueryService::removeLocationManifest(index.manifestPath);
    index.manifestPath.clear();
    index.locations.clear();
    if (cancelled)
    {
      index.cancelled = true;
    }
    else
    {
      index.error = databaseQueryHelperError(ctx, errorMessage);
    }
    return false;
  };
  if (context.cancellationRequested())
  {
    return abortManifest(true, {}, context);
  }
  QSet<QByteArray> markedPathKeys;
  markedPathKeys.reserve(overflowMarks.size());
  for (qsizetype i = 0; i < overflowMarks.size(); ++i)
  {
    if ((i & 1023) == 0 && context.cancellationRequested())
    {
      return abortManifest(true, {}, context);
    }
    const auto key = dedup::binaryPathKeyForDatabase(QStringView(overflowMarks.at(i)));
    if (key && !key->isEmpty())
    {
      markedPathKeys.insert(*key);
    }
  }
  if (markedPathKeys.isEmpty() || index.locations.isEmpty())
  {
    return true;
  }

  QHash<QByteArray, qint64> markedByLocation;
  markedByLocation.reserve(index.locations.size());
  QString failure;
  bool cancelled = false;
  const QString connectionName =
    QStringLiteral("selected_location_overflow_marks_%1")
      .arg(QUuid::createUuid().toString(QUuid::Id128));
  {
    QSqlDatabase manifest = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
    manifest.setDatabaseName(index.manifestPath);
    manifest.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
    if (!manifest.open())
    {
      failure = manifest.lastError().text();
    }
    else
    {
      QSqlQuery query(manifest);
      query.setForwardOnly(true);
      if (!query.exec(QStringLiteral("SELECT location_key, path_key FROM location_files")))
      {
        failure = query.lastError().text();
      }
      else
      {
        qint64 rowsRead = 0;
        while (query.next())
        {
          if ((rowsRead++ & 255) == 0 && context.cancellationRequested())
          {
            cancelled = true;
            break;
          }
          if (markedPathKeys.contains(query.value(1).toByteArray()))
          {
            markedByLocation[query.value(0).toByteArray()] += 1;
          }
        }
        if (!cancelled && query.lastError().isValid())
        {
          failure = query.lastError().text();
        }
      }
      manifest.close();
    }
  }
  QSqlDatabase::removeDatabase(connectionName);
  if (cancelled)
  {
    return abortManifest(true, {}, context);
  }
  if (!failure.isEmpty())
  {
    return abortManifest(false, failure, context);
  }
  for (DuplicateQueryService::LocationSummary& summary : index.locations)
  {
    summary.markedCount = markedByLocation.value(summary.locationKey, 0);
  }
  return true;
}

QVector<QByteArray> selectedFileModelRoles()
{
  return {
    QByteArrayLiteral("path"), QByteArrayLiteral("name"), QByteArrayLiteral("directory"),
    QByteArrayLiteral("previewUrl"), QByteArrayLiteral("thumbnailId"),
    QByteArrayLiteral("thumbnailVersion"), QByteArrayLiteral("size"),
    QByteArrayLiteral("sizeHuman"), QByteArrayLiteral("mediaType"),
    QByteArrayLiteral("mediaLabel"), QByteArrayLiteral("width"), QByteArrayLiteral("height"),
    QByteArrayLiteral("dimensions"), QByteArrayLiteral("created"), QByteArrayLiteral("modified"),
    QByteArrayLiteral("accessed"), QByteArrayLiteral("oldest"), QByteArrayLiteral("newest"),
    QByteArrayLiteral("createdHuman"), QByteArrayLiteral("modifiedHuman"),
    QByteArrayLiteral("accessedHuman"), QByteArrayLiteral("oldestHuman"),
    QByteArrayLiteral("newestHuman"), QByteArrayLiteral("isOldestOccurrence"),
    QByteArrayLiteral("isNewestOccurrence"), QByteArrayLiteral("oldestRank"),
    QByteArrayLiteral("oldestConfidence"), QByteArrayLiteral("oldestReasons"),
    QByteArrayLiteral("oldestReasonSummary"), QByteArrayLiteral("recommendedKeepCandidate"),
    QByteArrayLiteral("exactDuplicateVerified"), QByteArrayLiteral("canTrash"),
    QByteArrayLiteral("trashCapability"), QByteArrayLiteral("trashEligibilityLabel"),
    QByteArrayLiteral("trashEligibilityReason"), QByteArrayLiteral("markedForTrash")};
}

#ifdef Q_OS_WIN
class ScopedComInitialization
{
public:
  ScopedComInitialization()
    : m_result(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))
    , m_needsUninitialize(SUCCEEDED(m_result))
  {}

  ~ScopedComInitialization()
  {
    if (m_needsUninitialize)
    {
      CoUninitialize();
    }
  }

  bool available() const
  {
    return SUCCEEDED(m_result) || m_result == RPC_E_CHANGED_MODE;
  }

private:
  HRESULT m_result = E_FAIL;
  bool m_needsUninitialize = false;
};

const wchar_t* widePathData(const QString& path)
{
  return reinterpret_cast<const wchar_t*>(path.utf16());
}

bool revealFileInExplorer(const QString& absoluteFilePath)
{
  const QString nativePath = QDir::toNativeSeparators(absoluteFilePath);
  if (nativePath.isEmpty())
  {
    return false;
  }

  const ScopedComInitialization comInitialization;
  if (!comInitialization.available())
  {
    return false;
  }

  PIDLIST_ABSOLUTE itemIdList = ILCreateFromPathW(widePathData(nativePath));
  if (itemIdList == nullptr)
  {
    return false;
  }

  const HRESULT result = SHOpenFolderAndSelectItems(itemIdList, 0, nullptr, 0);
  ILFree(itemIdList);
  return SUCCEEDED(result);
}
#endif

// Opens a local path with its default shell verb. Called on a worker thread, so it calls the
// shell directly instead of QDesktopServices.
void shellOpenPath(
  const QString& absolutePath, const std::function<void(const QString&)>& shellOpenForTesting)
{
  if (shellOpenForTesting)
  {
    shellOpenForTesting(absolutePath);
    return;
  }
#ifdef Q_OS_WIN
  const ScopedComInitialization comInitialization;
  const QString nativePath = QDir::toNativeSeparators(absolutePath);
  SHELLEXECUTEINFOW info{};
  info.cbSize = sizeof(info);
  // NOASYNC: this pool thread has no message loop to finish the launch; NO_UI: no ownerless
  // error boxes from a worker.
  info.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
  info.lpFile = widePathData(nativePath); // Null lpVerb: the default action.
  info.nShow = SW_SHOWNORMAL;
  static_cast<void>(ShellExecuteExW(&info));
#else
  QMetaObject::invokeMethod(
    QCoreApplication::instance(),
    [url = QUrl::fromLocalFile(absolutePath)]() { QDesktopServices::openUrl(url); },
    Qt::QueuedConnection);
#endif
}

}  // namespace

QVariantList AppController::selectedFiles() const
{
  return m_selectedFileModel->toVariantList();
}

QAbstractItemModel* AppController::selectedFileModel() const
{
  return m_selectedFileModel.get();
}

int AppController::selectedFileCount() const
{
  return m_selectedFileModel->count();
}

int AppController::selectedGroupFileCount() const
{
  if (m_selectedGroupKey.isEmpty())
  {
    return 0;
  }

  const dedup::DuplicateGroup* selectedGroup = findGroupByKey(m_selectedGroupKey);
  if (selectedGroup != nullptr)
  {
    return selectedGroup->occurrences;
  }

  const auto fullIt = m_fullFilesByGroup.constFind(m_selectedGroupKey);
  if (fullIt != m_fullFilesByGroup.cend())
  {
    return boundedIntFromSize(fullIt.value().size());
  }

  const auto finalIt = m_finalFilesByGroup.constFind(m_selectedGroupKey);
  if (finalIt != m_finalFilesByGroup.cend())
  {
    return boundedIntFromSize(finalIt.value().size());
  }

  return 0;
}

bool AppController::selectedFilesPartial() const
{
  const int totalFiles = selectedGroupFileCount();
  return totalFiles > 0 && m_selectedFileModel->count() < totalFiles;
}

bool AppController::selectedGroupByLocationEnabled() const
{
  return !m_selectedGroupKey.isEmpty()
         && m_locationGroupingStateByGroup.value(m_selectedGroupKey).enabled;
}

qint64 AppController::selectedGroupLocationCount() const
{
  return m_selectedGroupLocationCount;
}

bool AppController::selectedGroupLocationsLoading() const
{
  return m_selectedGroupLocationsLoading;
}

QString AppController::selectedGroupLocationsError() const
{
  return m_selectedGroupLocationsError;
}

QAbstractItemModel* AppController::selectedLocationBucketModel() const
{
  return m_selectedLocationBucketModel.get();
}

int AppController::fileSort() const
{
  return m_fileSort;
}

QString AppController::selectedGroupKey() const
{
  return m_selectedGroupKey;
}

bool AppController::selectedGroupDetailsLoading() const
{
  return m_selectedGroupDetailsLoading;
}

QString AppController::selectedGroupDetailsError() const
{
  return m_selectedGroupDetailsError;
}

int AppController::selectedGroupLoadPhase() const
{
  return static_cast<int>(m_selectedGroupLoadPhase);
}

bool AppController::selectedGroupLoadInProgress() const
{
  return m_selectedGroupLoadPhase != SelectedGroupLoadPhase::Idle
         && m_selectedGroupLoadPhase != SelectedGroupLoadPhase::Failed;
}

QString AppController::selectedGroupLoadStatus() const
{
  return m_selectedGroupLoadStatus;
}

void AppController::selectGroup(const QString& groupKey)
{
  if (m_selectedGroupKey == groupKey)
  {
    return;
  }

  cancelReconciledMarks(m_selectedGroupKey, true);
  ++m_selectedGroupSelectionRevision;
  if (m_selectedFilesLoadCancelToken)
  {
    m_selectedFilesLoadCancelToken->store(true, std::memory_order_release);
  }
  m_pendingSelectedFilesLoad = SelectedFilesLoadRequest();
  cancelSelectedLocationQueries(true);
  m_preserveStatusForTrashSelectedFilesReload = false;
  m_selectedGroupDetailsLoading = false;
  m_selectedGroupDetailsError.clear();
  m_selectedFilesWaitingForMaintenance = false;
  setSelectedGroupLoadState(SelectedGroupLoadPhase::Idle);
  const bool cancellingScan = scanCancellationRequested();
  m_selectedGroupKey = groupKey;
  scheduleDuplicateReconciliation();
  emit selectedGroupChanged();
  emit selectedGroupDetailsStateChanged();
  notifyCanMoveMarkedToTrashDependencyChanged();
  if (!m_selectedFileModel->isEmpty())
  {
    m_selectedFileModel->clear(false);
    emit selectedFilesChanged();
  }
  if (!m_selectedGroupKey.isEmpty())
  {
    if (cancellingScan)
    {
      setStatus(QStringLiteral("Cancelling scan. Showing saved results for now..."));
    }
    else
    {
      refreshMarkedStateForGroup(m_selectedGroupKey);
      if (!m_markedForTrash.isEmpty())
      {
        refreshGroupVariantForKey(m_selectedGroupKey);
      }
    }
  }
  rebuildSelectedFiles(false);
  if (
    !m_selectedGroupKey.isEmpty()
    && (m_scanning || m_finalFilesByGroup.contains(m_selectedGroupKey)))
  {
    requestSelectedLocationIndex();
  }

  QJsonObject fields;
  fields.insert(QStringLiteral("selection_revision"), static_cast<qint64>(m_selectedGroupSelectionRevision));
  fields.insert(QStringLiteral("group_key"), m_selectedGroupKey);
  fields.insert(QStringLiteral("groups_load_phase"), duplicateGroupsLoadPhase());
  logDuplicateGroupsDiagnostic(
    dedup::diagnostics::createOperationId(QStringLiteral("group-selection")),
    QStringLiteral("duplicate_group_selection_changed"),
    std::move(fields));
}

void AppController::retrySelectedGroupDetails()
{
  if (m_selectedGroupKey.isEmpty() || m_selectedGroupDetailsLoading || m_shuttingDown)
  {
    return;
  }
  const dedup::DuplicateGroup* group = findGroupByKey(m_selectedGroupKey);
  if (group == nullptr)
  {
    m_selectedGroupDetailsError = QStringLiteral(
      "The selected group is not on the current page and cannot be retried yet.");
    emit selectedGroupDetailsStateChanged();
    return;
  }
  requestSelectedFilesLoadFromDatabase(*group);
}

void AppController::setSelectedGroupByLocationEnabled(const bool enabled)
{
  if (m_selectedGroupKey.isEmpty())
  {
    return;
  }
  LocationGroupingState& state = m_locationGroupingStateByGroup[m_selectedGroupKey];
  if (enabled && !state.initialized)
  {
    state.initialized = true;
    state.expandedLocationKeys.clear();
  }
  if (state.enabled == enabled)
  {
    return;
  }
  state.enabled = enabled;
  emit selectedGroupLocationsChanged();
}

void AppController::setSelectedLocationExpanded(const QString& locationKey, const bool expanded)
{
  if (m_selectedGroupKey.isEmpty())
  {
    return;
  }
  const QByteArray key = QByteArray::fromHex(locationKey.toLatin1());
  if (key.isEmpty() || QString::fromLatin1(key.toHex()) != locationKey.toLower())
  {
    return;
  }
  auto bucketIt = m_selectedLocationBuckets.find(locationKey.toLower());
  if (bucketIt == m_selectedLocationBuckets.end() || bucketIt->second == nullptr)
  {
    return;
  }
  LocationGroupingState& state = m_locationGroupingStateByGroup[m_selectedGroupKey];
  state.initialized = true;
  if (expanded)
  {
    state.expandedLocationKeys.insert(key);
  }
  else
  {
    state.expandedLocationKeys.remove(key);
  }
  SelectedLocationBucketRuntime& bucket = *bucketIt->second;
  if (bucket.expanded == expanded)
  {
    return;
  }
  bucket.expanded = expanded;
  rebuildSelectedLocationBucketRows();
  if (expanded && bucket.loadedFiles.isEmpty() && !bucket.loading)
  {
    loadNextSelectedLocationPage(locationKey);
  }
}

void AppController::loadNextSelectedLocationPage(const QString& locationKey)
{
  auto bucketIt = m_selectedLocationBuckets.find(locationKey.toLower());
  if (
    bucketIt == m_selectedLocationBuckets.end() || bucketIt->second == nullptr
    || m_selectedLocationManifestPath.isEmpty())
  {
    return;
  }
  SelectedLocationBucketRuntime& bucket = *bucketIt->second;
  if (bucket.loading || !bucket.hasMore)
  {
    return;
  }
  SelectedLocationPageRequest request;
  request.groupKey = m_selectedGroupKey;
  request.manifestPath = m_selectedLocationManifestPath;
  request.locationKey = bucket.summary.locationKey;
  request.after = bucket.cursor;
  request.fileSort = m_fileSort;
  request.generation = m_selectedLocationGeneration;
  request.dataEpoch = m_dataEpoch;
  bucket.loading = true;
  bucket.error.clear();
  rebuildSelectedLocationBucketRows();
  // isRunning() becomes false before the queued finished callback applies the
  // previous page. Keep one authoritative future until that callback runs so
  // a second expanded bucket cannot replace and orphan its result.
  if (m_selectedLocationPageCompletionPending)
  {
    m_pendingSelectedLocationPages.enqueue(std::move(request));
    return;
  }
  startSelectedLocationPage(std::move(request));
}

void AppController::retrySelectedGroupLocations()
{
  if (m_selectedGroupKey.isEmpty())
  {
    return;
  }
  cancelSelectedLocationQueries(true);
  requestSelectedLocationIndex();
}

void AppController::openFile(const QString& path) const
{
  const GuiHandlerTimer guiHandlerTimer("openFile");
  if (path.isEmpty())
  {
    return;
  }

  // Stat and shell calls can block for seconds on slow or offline volumes.
  // Run on a dedicated shell-open pool so a saturated global pool cannot delay opens.
  static_cast<void>(
    QtConcurrent::run(&m_shellOpenThreadPool, [path, shellOpenForTesting = m_shellOpenForTesting]() {
      const QFileInfo fileInfo(path);
      if (!fileInfo.exists() || !fileInfo.isFile())
      {
        return;
      }

      shellOpenPath(fileInfo.absoluteFilePath(), shellOpenForTesting);
    }));
}

void AppController::openContainingFolder(const QString& path) const
{
  const GuiHandlerTimer guiHandlerTimer("openContainingFolder");
  if (path.isEmpty())
  {
    return;
  }

  // Stat and shell calls can block for seconds on slow or offline volumes.
  static_cast<void>(
    QtConcurrent::run(&m_shellOpenThreadPool, [path, shellOpenForTesting = m_shellOpenForTesting]() {
      const QFileInfo fileInfo(path);
      if (!fileInfo.exists())
      {
        return;
      }

      const QString absoluteFilePath = QDir::cleanPath(fileInfo.absoluteFilePath());
      const QString absoluteFolderPath =
        fileInfo.isDir() ? absoluteFilePath : QDir::cleanPath(fileInfo.absolutePath());

#ifdef Q_OS_WIN
      if (fileInfo.isFile() && !absoluteFilePath.isEmpty() && revealFileInExplorer(absoluteFilePath))
      {
        return;
      }
#endif

      if (!absoluteFolderPath.isEmpty() && QFileInfo(absoluteFolderPath).isDir())
      {
        shellOpenPath(absoluteFolderPath, shellOpenForTesting);
      }
    }));
}

void AppController::setFileSort(int sortMode)
{
  if (sortMode == m_fileSort || sortMode < 0 || sortMode > 4)
  {
    return;
  }
  m_fileSort = sortMode;
  emit fileSortChanged();
  rebuildSelectedFiles();
  resetSelectedLocationPagesForSort();
}

void AppController::scheduleSelectedFilesReloadAfterTrashTerminal()
{
  QTimer::singleShot(0, this, [this]() {
    if (
      m_shuttingDown || m_trashOperationInProgress || m_trashRecoveryInProgress || m_scanning
      || m_selectedGroupKey.isEmpty())
    {
      return;
    }
    if (!m_selectedFileModel->isEmpty())
    {
      // The visible rows can outlive their backing cache entry while a
      // pre-Trash bulk/selection request is being cancelled.  Keep the
      // one-shot terminal-status guard armed until the next authoritative
      // selected-file request consumes it (or the user changes selection).
      // Clearing it here allowed a queued rebuild to start just after this
      // callback and replace the Recycle Bin result with "Selected group
      // details ready.".
      return;
    }

    if (m_finalFilesByGroup.contains(m_selectedGroupKey))
    {
      rebuildSelectedFiles();
      m_preserveStatusForTrashSelectedFilesReload = false;
      return;
    }
    const dedup::DuplicateGroup* selected = findGroupByKey(m_selectedGroupKey);
    if (selected != nullptr)
    {
      // selectGroup() disarms the guard, so a group clicked while the move was
      // running would announce its own removal over the Recycle Bin result.
      m_preserveStatusForTrashSelectedFilesReload = true;
      requestSelectedFilesLoadFromDatabase(*selected, true);
      return;
    }
    m_preserveStatusForTrashSelectedFilesReload = false;
  });
}

QVector<dedup::DuplicateFile> AppController::selectedGroupFilesFromCache() const
{
  if (m_selectedGroupKey.isEmpty())
  {
    return {};
  }

  const auto finalIt = m_finalFilesByGroup.constFind(m_selectedGroupKey);
  if (finalIt != m_finalFilesByGroup.cend())
  {
    return finalIt.value();
  }

  return {};
}

void AppController::clearGroupFileCaches(bool releaseMemory)
{
  clearContainer(m_finalFilesByGroup, releaseMemory);
  clearContainer(m_fullFilesByGroup, releaseMemory);
}

void AppController::setSelectedGroupLoadState(
  const SelectedGroupLoadPhase phase, const QString& status)
{
  if (m_selectedGroupLoadPhase == phase && m_selectedGroupLoadStatus == status)
  {
    return;
  }
  m_selectedGroupLoadPhase = phase;
  m_selectedGroupLoadStatus = status;
  emit selectedGroupLoadStateChanged();
}

void AppController::requestSelectedFilesLoadFromDatabase(
  const dedup::DuplicateGroup& group, const bool preserveStatus)
{
  if (m_scanCacheResetDrainActive || m_trashOperationInProgress)
  {
    return;
  }
  if (!ensureDatabaseReady(QStringLiteral("Saved scan data is still loading.")))
  {
    m_selectedGroupDetailsLoading = false;
    m_selectedGroupDetailsError = QStringLiteral(
      "Selected group verification is waiting for the database to become available.");
    setSelectedGroupLoadState(
      SelectedGroupLoadPhase::Failed, m_selectedGroupDetailsError);
    emit selectedGroupDetailsStateChanged();
    notifyCanMoveMarkedToTrashDependencyChanged();
    return;
  }

  if (group.key.isEmpty() || group.key != m_selectedGroupKey)
  {
    return;
  }

  // QFutureWatcher::isRunning() becomes false before its queued finished callback is delivered.
  // Keep the group key authoritative until onSelectedFilesLoadFinished() applies that result;
  // otherwise an overlapping group refresh can enqueue the same load in that delivery window and
  // overwrite a newer user-facing status with "Loading selected group details...".
  if (
    m_selectedFilesLoadCompletionPending && m_activeSelectedFilesLoadGroupKey == group.key
    && m_activeSelectedFilesLoadSelectionRevision == m_selectedGroupSelectionRevision)
  {
    return;
  }
  if (
    m_pendingSelectedFilesLoad.valid && m_pendingSelectedFilesLoad.group.key == group.key
    && m_pendingSelectedFilesLoad.selectionRevision == m_selectedGroupSelectionRevision)
  {
    return;
  }

  SelectedFilesLoadRequest request;
  request.group = group;
  request.databasePath = m_database.databasePath();
  request.scopes = resultScopes();
  request.excludedScopes = resultExcludedScopes();
  request.generation = ++m_selectedFilesLoadGeneration;
  request.dataEpoch = m_dataEpoch;
  request.selectionRevision = m_selectedGroupSelectionRevision;
  request.preserveStatus = preserveStatus || m_preserveStatusForTrashSelectedFilesReload;
  request.valid = true;

  if (request.databasePath.isEmpty())
  {
    return;
  }

  m_selectedGroupDetailsLoading = true;
  m_selectedGroupDetailsError.clear();
  emit selectedGroupDetailsStateChanged();
  notifyCanMoveMarkedToTrashDependencyChanged();

  // Cache verification is deliberately lower priority than direct browsing.
  // Keep the current model visible while the verifier drains; replacing it with
  // an empty model here caused a brief flash followed by a second load whenever
  // maintenance completed near a selection request.
  if (m_backgroundCleanupWatcher.isRunning() || m_backgroundCleanupInProgress)
  {
    m_selectedFilesWaitingForMaintenance = true;
    if (m_manualCacheVerification
        && (m_cacheVerificationState == CacheVerificationState::Running
            || m_cacheVerificationState == CacheVerificationState::Preparing))
    {
      // Foreground browsing yields at a completed helper/writer boundary. It
      // is not a user cancellation and must not turn the saved run into
      // Interrupted state.
      m_manualCacheVerificationYieldForForeground = true;
      m_manualCacheVerificationResumeAfterForeground = true;
      setCacheVerificationState(
        CacheVerificationState::Pausing,
        QStringLiteral("Saving this verification slice for foreground browsing..."));
    }
    if (m_backgroundCleanupCancelToken)
    {
      m_backgroundCleanupCancelToken->store(true, std::memory_order_release);
    }
    m_pendingSelectedFilesLoad = request;
    setSelectedGroupLoadState(
      SelectedGroupLoadPhase::WaitingForMaintenance,
      QStringLiteral("Waiting for cache verification to stop safely..."));
    return;
  }

  if (!request.preserveStatus && !duplicateGroupsLoadInProgress())
  {
    setStatus(QStringLiteral("Loading files..."));
  }
  request.statusRevision = m_statusRevision;

  if (duplicateGroupsLoadInProgress())
  {
    if (m_selectedFilesLoadCancelToken)
    {
      m_selectedFilesLoadCancelToken->store(true, std::memory_order_release);
    }
    m_pendingSelectedFilesLoad = request;
    setSelectedGroupLoadState(
      SelectedGroupLoadPhase::WaitingForMaintenance,
      QStringLiteral("Waiting for committed results to finish loading..."));
    return;
  }

  if (m_selectedFilesLoadCompletionPending)
  {
    if (m_selectedFilesLoadCancelToken)
    {
      m_selectedFilesLoadCancelToken->store(true, std::memory_order_release);
    }
    m_pendingSelectedFilesLoad = request;
    setSelectedGroupLoadState(
      SelectedGroupLoadPhase::WaitingForMaintenance,
      QStringLiteral("Waiting for the previous group request to settle..."));
    return;
  }

  setSelectedGroupLoadState(
    m_finalFilesByGroup.contains(request.group.key)
      ? SelectedGroupLoadPhase::Refreshing
      : SelectedGroupLoadPhase::LoadingVisibleFiles,
    m_finalFilesByGroup.contains(request.group.key)
      ? QStringLiteral("Refreshing verified files...")
      : QStringLiteral("Loading selected group files..."));
  startSelectedFilesLoad(std::move(request));
}

void AppController::startSelectedFilesLoad(SelectedFilesLoadRequest request)
{
  if (m_scanCacheResetDrainActive || !request.valid)
  {
    return;
  }
  m_selectedFilesWaitingForMaintenance = false;
  m_activeSelectedFilesLoadGroupKey = request.group.key;
  m_activeSelectedFilesLoadSelectionRevision = request.selectionRevision;
  m_selectedFilesLoadCompletionPending = true;
  request.valid = false;
  auto cancelToken = std::make_shared<std::atomic_bool>(false);
  m_selectedFilesLoadCancelToken = cancelToken;
  const auto reconciliation = m_duplicateReconciliationCursors.constFind(request.group.key);
  const QString operationId = reconciliation != m_duplicateReconciliationCursors.cend()
      && reconciliation->foreground && groupVerificationInProgress()
    ? reconciliation->operationId
    : dedup::diagnostics::createOperationId(QStringLiteral("selected-files-load"));
  const dedup::OperationContext context{
    operationId,
    request.dataEpoch,
    cancelToken};
  const DuplicateFilesResolver duplicateFilesResolver = m_duplicateFilesResolver;
  const bool useQueryHelper = !m_duplicateFilesResolverOverridden;
  const std::shared_ptr<DatabaseReadCoordinator> readCoordinator = m_databaseReadCoordinator;
  QFuture<SelectedFilesLoadResult> future =
    QtConcurrent::run([request = std::move(request),
                       context,
                       duplicateFilesResolver,
                       useQueryHelper,
                       readCoordinator]() mutable {
      SelectedFilesLoadResult result;
      result.groupKey = request.group.key;
      result.operationId = context.operationId;
      result.generation = request.generation;
      result.dataEpoch = request.dataEpoch;
      result.selectionRevision = request.selectionRevision;
      result.statusRevision = request.statusRevision;
      result.preserveStatus = request.preserveStatus;

      const auto loadFiles = [&](const int limit) {
        const DuplicateQueryService::FilesRequest filesRequest{
          request.databasePath,
          request.group,
          request.scopes,
          request.excludedScopes,
          limit,
          context};
        return useQueryHelper
                 ? loadFilesWithDatabaseQueryHelper(
                     filesRequest, DatabaseReadKind::SelectedFiles, readCoordinator)
                 : duplicateFilesResolver(filesRequest);
      };
      DuplicateQueryService::FilesResult visible = loadFiles(kMaxVisibleFilesPerGroup);
      result.cancelled = visible.cancelled;
      if (visible.error.has_value())
      {
        result.errorMessage = visible.error->message;
      }
      result.files = std::move(visible.files);
      if (result.cancelled || !result.errorMessage.isEmpty())
      {
        return result;
      }

      // Publish the visible page immediately.  Loading an entire 10,000-file
      // group here used to block the UI even though bulk marking already owns
      // a dedicated full-group, fail-closed query.  A global survivor is
      // recorded only when this bounded result is known to be complete; the
      // location manifest supplies it later for larger groups.
      if (request.group.occurrences <= result.files.size())
      {
        result.fullFiles = result.files;
        result.recommendedKeepPath = dedup::recommendedKeepPath(result.fullFiles);
        result.files = dedup::ensureRecommendedKeepVisible(
          std::move(result.files),
          result.fullFiles,
          result.recommendedKeepPath,
          kMaxVisibleFilesPerGroup);
      }
      return result;
    });
  m_selectedFilesLoadWatcher.setFuture(future);
}

void AppController::onSelectedFilesLoadFinished()
{
  const GuiHandlerTimer guiHandlerTimer("onSelectedFilesLoadFinished");
  SelectedFilesLoadResult result = m_selectedFilesLoadWatcher.result();
  const qsizetype returnedFileCount = result.files.size();
  logDuplicateGroupsDiagnostic(result.operationId, QStringLiteral("selected_files_load_finished"),
    {{QStringLiteral("group_key"), result.groupKey},
     {QStringLiteral("returned_count"), returnedFileCount},
     {QStringLiteral("failed"), !result.errorMessage.isEmpty()},
     {QStringLiteral("cancelled"), result.cancelled},
     {QStringLiteral("generation"), static_cast<qint64>(result.generation)},
     {QStringLiteral("selection_revision"), static_cast<qint64>(result.selectionRevision)},
     {QStringLiteral("data_epoch"), static_cast<qint64>(result.dataEpoch)}});
  m_selectedFilesLoadCompletionPending = false;
  m_selectedFilesLoadCancelToken.reset();
  m_activeSelectedFilesLoadGroupKey.clear();
  m_activeSelectedFilesLoadSelectionRevision = 0;
  if (m_shuttingDown)
  {
    return;
  }

  const bool currentResult = !m_trashOperationInProgress && !result.cancelled
                             && result.generation == m_selectedFilesLoadGeneration
                             && result.dataEpoch == m_dataEpoch
                             && result.selectionRevision == m_selectedGroupSelectionRevision
                             && result.groupKey == m_selectedGroupKey;
  const bool currentSelection = !m_trashOperationInProgress
                                && result.generation == m_selectedFilesLoadGeneration
                                && result.dataEpoch == m_dataEpoch
                                && result.selectionRevision == m_selectedGroupSelectionRevision
                                && result.groupKey == m_selectedGroupKey;
  logDuplicateGroupsDiagnostic(result.operationId, QStringLiteral("selected_files_load_disposition"),
    {{QStringLiteral("group_key"), result.groupKey},
     {QStringLiteral("current"), currentResult},
     {QStringLiteral("returned_count"), returnedFileCount},
     {QStringLiteral("previous_count"), findGroupByKey(result.groupKey)
        ? findGroupByKey(result.groupKey)->occurrences : 0}});
  if (currentResult)
  {
    if (result.errorMessage.isEmpty())
    {
      if (result.files.size() < 2)
      {
        const auto reconciliation = m_duplicateReconciliationCursors.constFind(result.groupKey);
        // A finished Keep best leaves its foreground cursor behind; only a
        // still-pending verification has marks to finish and explain.
        if (reconciliation != m_duplicateReconciliationCursors.cend() && reconciliation->foreground
            && groupVerificationInProgress())
          finishReconciledMarks(result.groupKey, reconciliation->generation,
            QStringLiteral("Verification found fewer than two current duplicate files. The group was removed and no new files were marked."));
        clearSelectedGroupAfterAuthoritativeRemoval(
          result.groupKey, m_preserveStatusForTrashSelectedFilesReload, result.operationId);
        m_preserveStatusForTrashSelectedFilesReload = false;
      }
      else
      {
        pruneGroupCacheToActiveSelection(
          m_finalFilesByGroup, m_selectedGroupKey, result.groupKey);
        pruneGroupCacheToActiveSelection(
          m_fullFilesByGroup, m_selectedGroupKey, result.groupKey);
        // Marked groups keep their paths and keeper so their list checkmark
        // can still be recomputed when the user comes back to them.
        pruneGroupCacheToActiveSelection(
          m_groupPathsByKey, m_selectedGroupKey, result.groupKey, m_groupMarkStateByKey);
        pruneGroupCacheToActiveSelection(
          m_recommendedKeepPathByGroupKey, m_selectedGroupKey, result.groupKey,
          m_groupMarkStateByKey);
        m_finalFilesByGroup.insert(result.groupKey, std::move(result.files));
        if (!result.fullFiles.isEmpty())
        {
          m_fullFilesByGroup.insert(result.groupKey, std::move(result.fullFiles));
        }
        if (!result.recommendedKeepPath.isEmpty())
        {
          const QString keepKey = markKeyForPath(result.recommendedKeepPath);
          if (!keepKey.isEmpty())
          {
            m_recommendedKeepPathByGroupKey.insert(result.groupKey, keepKey);
          }
        }
        // Republish the row's checkmark for the group whose files just loaded;
        // selectGroup() may have computed it before any paths were available.
        refreshMarkedStateForGroup(result.groupKey);
        refreshGroupVariantForKey(result.groupKey);
        rebuildSelectedFiles();
        m_selectedGroupDetailsLoading = false;
        m_selectedGroupDetailsError.clear();
        setSelectedGroupLoadState(SelectedGroupLoadPhase::Idle);
        emit selectedGroupDetailsStateChanged();
        notifyCanMoveMarkedToTrashDependencyChanged();
        requestSelectedLocationIndex();
        if (!result.preserveStatus && result.statusRevision == m_statusRevision)
        {
          setStatus(QStringLiteral("Files loaded."));
        }
      }
    }
    else
    {
      // A maintenance-triggered revalidation must not blank an already visible
      // group while its replacement query fails.  Keep the old rows read-only
      // and expose the failure in the selected-group state instead.
      if (!m_finalFilesByGroup.contains(result.groupKey) && !m_selectedFileModel->isEmpty())
      {
        m_selectedFileModel->clear(false);
        emit selectedFilesChanged();
      }
      m_selectedGroupDetailsLoading = false;
      m_selectedGroupDetailsError = result.errorMessage;
      setSelectedGroupLoadState(
        SelectedGroupLoadPhase::Failed,
        QStringLiteral("Selected group details are temporarily unavailable: %1")
          .arg(result.errorMessage));
      emit selectedGroupDetailsStateChanged();
      notifyCanMoveMarkedToTrashDependencyChanged();
      if (!result.preserveStatus && result.statusRevision == m_statusRevision)
      {
        qCWarning(dedup::diagnostics::database).noquote()
          << "Selected group details are temporarily unavailable:" << result.errorMessage;
        setStatus(QStringLiteral("Couldn't load files for this group. Try again."));
      }
    }
    m_preserveStatusForTrashSelectedFilesReload = false;
  }

  dispatchPendingSelectedFilesAfterGroupsLoad();

  if (
    currentSelection && result.cancelled && !m_pendingSelectedFilesLoad.valid
    && !duplicateGroupsLoadInProgress())
  {
    m_selectedGroupDetailsLoading = false;
    m_selectedGroupDetailsError = QStringLiteral(
      "Selected group verification was interrupted. Retry the group details.");
    setSelectedGroupLoadState(
      SelectedGroupLoadPhase::Failed,
      m_selectedGroupDetailsError);
    emit selectedGroupDetailsStateChanged();
    notifyCanMoveMarkedToTrashDependencyChanged();
  }

  if (
    !currentResult && !m_selectedFilesLoadCompletionPending && !m_pendingSelectedFilesLoad.valid
    && m_selectedGroupDetailsLoading && !duplicateGroupsLoadInProgress())
  {
    m_selectedGroupDetailsLoading = false;
    setSelectedGroupLoadState(SelectedGroupLoadPhase::Idle);
    emit selectedGroupDetailsStateChanged();
    notifyCanMoveMarkedToTrashDependencyChanged();
  }

  auto reconciliation = m_duplicateReconciliationCursors.find(result.groupKey);
  if (currentSelection && result.groupKey == m_selectedGroupKey
      && reconciliation != m_duplicateReconciliationCursors.end()
      && reconciliation->foreground && reconciliation->refreshRequested
      && result.generation == reconciliation->refreshLoadGeneration)
  {
    if (!result.cancelled && result.errorMessage.isEmpty() && returnedFileCount >= 2)
      reconciliation->refreshComplete = true;
    else
      finishReconciledMarks(result.groupKey, reconciliation->generation,
        result.errorMessage.isEmpty()
          ? QStringLiteral("The group no longer contains two verified copies, or verification was interrupted. Nothing was marked.")
          : QStringLiteral("Could not reload the verified group: %1 No new files were marked. Retry Keep best.").arg(result.errorMessage));
  }
  QTimer::singleShot(0, this, &AppController::applyReconciledMarks);
  QTimer::singleShot(0, this, &AppController::dispatchDuplicateReconciliation);
  if (!m_selectedGroupDetailsLoading && !m_selectedFilesLoadCompletionPending)
  {
    resumeManualCacheVerificationAfterForeground();
    scheduleBackgroundMaintenance();
  }
}

void AppController::dispatchPendingSelectedFilesAfterGroupsLoad()
{
  if (
    duplicateGroupsLoadInProgress() || m_selectedFilesLoadCompletionPending
    || m_backgroundCleanupInProgress || m_backgroundCleanupWatcher.isRunning()
    || !m_pendingSelectedFilesLoad.valid)
  {
    if (
      m_pendingSelectedFilesLoad.valid
      && (m_backgroundCleanupInProgress || m_backgroundCleanupWatcher.isRunning()))
    {
      m_selectedFilesWaitingForMaintenance = true;
      setSelectedGroupLoadState(
        SelectedGroupLoadPhase::WaitingForMaintenance,
        QStringLiteral("Waiting for cache verification to stop safely..."));
    }
    return;
  }

  SelectedFilesLoadRequest pending = std::move(m_pendingSelectedFilesLoad);
  m_pendingSelectedFilesLoad = SelectedFilesLoadRequest();
  if (
    pending.generation == m_selectedFilesLoadGeneration && pending.dataEpoch == m_dataEpoch
    && pending.selectionRevision == m_selectedGroupSelectionRevision
    && pending.group.key == m_selectedGroupKey)
  {
    setSelectedGroupLoadState(
      m_finalFilesByGroup.contains(pending.group.key)
        ? SelectedGroupLoadPhase::Refreshing
        : SelectedGroupLoadPhase::LoadingVisibleFiles,
      m_finalFilesByGroup.contains(pending.group.key)
        ? QStringLiteral("Refreshing verified files...")
        : QStringLiteral("Loading selected group files..."));
    startSelectedFilesLoad(std::move(pending));
    return;
  }

  if (m_selectedGroupDetailsLoading)
  {
    m_selectedGroupDetailsLoading = false;
    setSelectedGroupLoadState(SelectedGroupLoadPhase::Idle);
    emit selectedGroupDetailsStateChanged();
  }
}

void AppController::dispatchPendingSelectedFilesAfterMaintenance()
{
  if (
    !m_selectedFilesWaitingForMaintenance || !m_pendingSelectedFilesLoad.valid
    || m_backgroundCleanupInProgress || m_backgroundCleanupWatcher.isRunning()
    || m_shuttingDown || m_scanning || m_trashOperationInProgress
    || duplicateGroupsLoadInProgress() || m_selectedFilesLoadCompletionPending)
  {
    return;
  }

  SelectedFilesLoadRequest pending = std::move(m_pendingSelectedFilesLoad);
  m_pendingSelectedFilesLoad = SelectedFilesLoadRequest();
  m_selectedFilesWaitingForMaintenance = false;
  if (
    pending.generation != m_selectedFilesLoadGeneration
    || pending.dataEpoch != m_dataEpoch
    || pending.selectionRevision != m_selectedGroupSelectionRevision
    || pending.group.key != m_selectedGroupKey)
  {
    return;
  }
  setSelectedGroupLoadState(
    m_finalFilesByGroup.contains(pending.group.key)
      ? SelectedGroupLoadPhase::Refreshing
      : SelectedGroupLoadPhase::LoadingVisibleFiles,
    m_finalFilesByGroup.contains(pending.group.key)
      ? QStringLiteral("Refreshing verified files...")
      : QStringLiteral("Loading selected group files..."));
  startSelectedFilesLoad(std::move(pending));
}

void AppController::clearSelectedGroupAfterAuthoritativeRemoval(
  const QString& groupKey, bool silent, const QString& operationId)
{
  if (groupKey.isEmpty() || groupKey != m_selectedGroupKey)
  {
    return;
  }

  ++m_selectedGroupSelectionRevision;
  cancelSelectedLocationQueries(true);
  removeLocationGroupingStateForGroup(groupKey);
  m_finalFilesByGroup.remove(groupKey);
  m_fullFilesByGroup.remove(groupKey);
  m_groupPathsByKey.remove(groupKey);
  m_groupMarkStateByKey.remove(groupKey);
  m_recommendedKeepPathByGroupKey.remove(groupKey);
  m_duplicateGroupData.erase(
    std::remove_if(
      m_duplicateGroupData.begin(),
      m_duplicateGroupData.end(),
      [&](const dedup::DuplicateGroup& group) { return group.key == groupKey; }),
    m_duplicateGroupData.end());
  m_selectedGroupKey.clear();
  m_selectedGroupDetailsLoading = false;
  m_selectedGroupDetailsError.clear();
  m_selectedFilesWaitingForMaintenance = false;
  setSelectedGroupLoadState(SelectedGroupLoadPhase::Idle);
  if (!m_selectedFileModel->isEmpty())
  {
    m_selectedFileModel->clear(true);
    emit selectedFilesChanged();
  }
  rebuildGroupVariantsFromData();
  emit selectedGroupChanged();
  emit selectedGroupDetailsStateChanged();
  notifyCanMoveMarkedToTrashDependencyChanged();
  // Losing the selected group is significant even during a passive refresh.
  // Only the reload that follows a Recycle Bin operation is silent: its
  // result already explains why the group is gone and must stay visible.
  if (!silent)
  {
    setStatus(QStringLiteral("This group no longer has duplicates. Nothing was marked."));
  }

  QJsonObject fields;
  fields.insert(QStringLiteral("group_key"), groupKey);
  fields.insert(QStringLiteral("selection_revision"), static_cast<qint64>(m_selectedGroupSelectionRevision));
  logDuplicateGroupsDiagnostic(
    operationId.isEmpty() ? dedup::diagnostics::createOperationId(QStringLiteral("group-removal"))
                          : operationId,
    QStringLiteral("duplicate_group_authoritatively_removed"),
    std::move(fields));
}

void AppController::requestSelectedLocationIndex()
{
  if (
    m_scanCacheResetDrainActive || m_selectedGroupKey.isEmpty() || !m_databaseReady
    || m_database.databasePath().isEmpty()
    || m_shuttingDown || m_selectedGroupDetailsLoading || duplicateGroupsLoadInProgress())
  {
    return;
  }
  const dedup::DuplicateGroup* group = findGroupByKey(m_selectedGroupKey);
  if (group == nullptr)
  {
    return;
  }
  if (
    m_selectedGroupLocationsLoading && m_selectedLocationIndexGroupKey == m_selectedGroupKey
    && m_selectedLocationIndexCompletionPending)
  {
    return;
  }
  m_selectedGroupLocationsLoading = true;
  m_selectedGroupLocationsError.clear();
  m_selectedGroupLocationCount = 0;
  m_selectedLocationIndexGroupKey = m_selectedGroupKey;
  ++m_selectedLocationGeneration;
  setSelectedGroupLoadState(
    SelectedGroupLoadPhase::LoadingLocations,
    QStringLiteral("Counting locations...") );
  emit selectedGroupLocationsChanged();
  if (m_selectedLocationIndexCompletionPending)
  {
    if (m_selectedLocationIndexCancelToken)
    {
      m_selectedLocationIndexCancelToken->store(true);
    }
    m_pendingSelectedLocationIndexGroup = *group;
    m_pendingSelectedLocationIndexGeneration = m_selectedLocationGeneration;
    m_pendingSelectedLocationIndexDataEpoch = m_dataEpoch;
    return;
  }
  startSelectedLocationIndex(*group, m_selectedLocationGeneration, m_dataEpoch);
}

void AppController::startSelectedLocationIndex(
  dedup::DuplicateGroup group, const quint64 generation, const quint64 dataEpoch)
{
  if (m_scanCacheResetDrainActive)
  {
    return;
  }
  m_selectedLocationIndexCompletionPending = true;
  auto cancelToken = std::make_shared<std::atomic_bool>(false);
  m_selectedLocationIndexCancelToken = cancelToken;
  // The helper only flags this group's files and they all have the group's
  // size, so a mark recorded with another size cannot match.  A size <= 0
  // means "not recorded" (path-only marking) and must stay.
  // When same-size marks exceed the helper wire count or byte budget, leave
  // markedPaths empty on the wire and count exact matches against the returned
  // manifest's covering (location_key, path_key) index on this worker thread.
  constexpr qsizetype kInlineMarkedPathsWireBudgetBytes =
    dedup::kDatabaseQueryHelperMaxRequestBytes / 2;
  QStringList groupMarks;
  qsizetype estimatedMarkWireBytes = 0;
  for (auto mark = m_markedForTrash.cbegin(); mark != m_markedForTrash.cend(); ++mark)
  {
    const qint64 recordedSize = m_markedForTrashBytesByKey.value(mark.key());
    if (recordedSize <= 0 || recordedSize == group.sizeBytes)
    {
      const QString& path = mark.value();
      groupMarks.push_back(path);
      if (estimatedMarkWireBytes <= kInlineMarkedPathsWireBudgetBytes)
      {
        estimatedMarkWireBytes += path.size() * 4 + 4;
      }
    }
  }
  QStringList overflowMarks;
  if (groupMarks.size() > dedup::kDatabaseQueryHelperMaxMarkedPaths
      || estimatedMarkWireBytes > kInlineMarkedPathsWireBudgetBytes)
  {
    overflowMarks = std::move(groupMarks);
    groupMarks.clear();
  }
  const DuplicateQueryService::LocationIndexRequest request{
    m_database.databasePath(),
    std::move(group),
    resultScopes(),
    resultExcludedScopes(),
    std::move(groupMarks),
    dedup::OperationContext{
      dedup::diagnostics::createOperationId(QStringLiteral("selected-location-index")),
      dataEpoch,
      cancelToken}};
  const std::shared_ptr<DatabaseReadCoordinator> readCoordinator = m_databaseReadCoordinator;
  QFuture<SelectedLocationIndexResult> future = QtConcurrent::run(
    [request, overflowMarks = std::move(overflowMarks), generation, dataEpoch, readCoordinator,
     trashMarksResetGeneration = m_trashMarksResetGeneration]() mutable {
      SelectedLocationIndexResult result;
      result.groupKey = request.group.key;
      result.generation = generation;
      result.dataEpoch = dataEpoch;
      result.trashMarksResetGeneration = trashMarksResetGeneration;
      result.index = buildLocationIndexWithDatabaseQueryHelper(request, readCoordinator);
      if (!overflowMarks.isEmpty() && !result.index.cancelled
          && !result.index.error.has_value() && !result.index.manifestPath.isEmpty())
      {
        static_cast<void>(
          applyOverflowMarksToLocationIndex(result.index, overflowMarks, request.context));
      }
      return result;
    });
  m_selectedLocationIndexWatcher.setFuture(future);
}

void AppController::onSelectedLocationIndexFinished()
{
  const GuiHandlerTimer guiHandlerTimer("onSelectedLocationIndexFinished");
  SelectedLocationIndexResult result = m_selectedLocationIndexWatcher.result();
  m_selectedLocationIndexCompletionPending = false;
  m_selectedLocationIndexCancelToken.reset();
  const bool current = !m_shuttingDown && result.generation == m_selectedLocationGeneration
                       && result.dataEpoch == m_dataEpoch
                       && result.groupKey == m_selectedGroupKey && !result.index.cancelled;
  if (!current)
  {
    DuplicateQueryService::removeLocationManifest(result.index.manifestPath);
    drainPendingLocationManifestRemovals();
    if (m_pendingSelectedLocationIndexGroup.has_value())
    {
      dedup::DuplicateGroup pending = std::move(*m_pendingSelectedLocationIndexGroup);
      m_pendingSelectedLocationIndexGroup.reset();
      startSelectedLocationIndex(
        std::move(pending),
        m_pendingSelectedLocationIndexGeneration,
        m_pendingSelectedLocationIndexDataEpoch);
    }
    return;
  }

  if (result.trashMarksResetGeneration != m_trashMarksResetGeneration
      && !m_markedForTrash.isEmpty() && !result.index.error.has_value())
  {
    // The query captured marks before Unmark all, and new marks now exist.
    // Requery the same group; location alone cannot establish group membership.
    // Keep the current selection generation, buckets and expansion state while
    // the replacement query obtains exact counts for the new mark snapshot.
    if (const dedup::DuplicateGroup* group = findGroupByKey(m_selectedGroupKey))
    {
      DuplicateQueryService::removeLocationManifest(result.index.manifestPath);
      drainPendingLocationManifestRemovals();
      startSelectedLocationIndex(*group, result.generation, result.dataEpoch);
      return;
    }
  }

  removeLocationManifestWhenSafe(m_selectedLocationManifestPath);
  m_selectedLocationBuckets.clear();
  m_selectedLocationOrder.clear();
  if (result.index.error.has_value())
  {
    m_selectedLocationManifestPath.clear();
    m_selectedGroupLocationsLoading = false;
    m_selectedGroupLocationsError = result.index.error->message;
    m_selectedGroupLocationCount = 0;
    setSelectedGroupLoadState(
      SelectedGroupLoadPhase::Failed,
      QStringLiteral("Location details are temporarily unavailable: %1")
        .arg(result.index.error->message));
    m_selectedLocationBucketModel->clear(true);
    emit selectedGroupLocationsChanged();
    drainPendingLocationManifestRemovals();
    scheduleBackgroundMaintenance();
    return;
  }

  m_selectedLocationManifestPath = result.index.manifestPath;
  m_selectedGroupLocationCount = result.index.locations.size();
  m_selectedGroupLocationsLoading = false;
  m_selectedGroupLocationsError.clear();
  setSelectedGroupLoadState(SelectedGroupLoadPhase::Idle);
  if (!result.index.recommendedKeepPath.isEmpty())
  {
    const QString keepKey = markKeyForPath(result.index.recommendedKeepPath);
    if (!keepKey.isEmpty())
    {
      m_recommendedKeepPathByGroupKey.insert(m_selectedGroupKey, keepKey);
    }
  }
  rebuildSelectedFiles();
  const LocationGroupingState state = m_locationGroupingStateByGroup.value(m_selectedGroupKey);
  for (DuplicateQueryService::LocationSummary& summary : result.index.locations)
  {
    // A location query may have captured marks before Unmark all was pressed.
    if (m_markedForTrash.isEmpty())
      summary.markedCount = 0;
    const QString keyHex = QString::fromLatin1(summary.locationKey.toHex());
    auto runtime = std::make_unique<SelectedLocationBucketRuntime>();
    runtime->summary = std::move(summary);
    runtime->expanded = state.expandedLocationKeys.contains(runtime->summary.locationKey);
    runtime->filePageModel =
      std::make_unique<AppVariantListModel>(selectedFileModelRoles(), this);
    m_selectedLocationOrder.push_back(keyHex);
    m_selectedLocationBuckets.emplace(keyHex, std::move(runtime));
  }
  rebuildSelectedLocationBucketRows();
  emit selectedGroupLocationsChanged();
  const QVector<QString> expandedKeys = m_selectedLocationOrder;
  for (const QString& key : expandedKeys)
  {
    const auto bucket = m_selectedLocationBuckets.find(key);
    if (bucket != m_selectedLocationBuckets.end() && bucket->second->expanded)
    {
      loadNextSelectedLocationPage(key);
    }
  }
  drainPendingLocationManifestRemovals();
  resumeManualCacheVerificationAfterForeground();
  scheduleBackgroundMaintenance();
}

void AppController::startSelectedLocationPage(SelectedLocationPageRequest request)
{
  if (m_scanCacheResetDrainActive)
  {
    return;
  }
  m_selectedLocationPageCompletionPending = true;
  auto cancelToken = std::make_shared<std::atomic_bool>(false);
  m_selectedLocationPageCancelToken = cancelToken;
  const DuplicateQueryService::LocationPageRequest serviceRequest{
    request.manifestPath,
    request.locationKey,
    request.fileSort,
    48,
    request.after,
    dedup::OperationContext{
      dedup::diagnostics::createOperationId(QStringLiteral("selected-location-page")),
      request.dataEpoch,
      cancelToken}};
  QFuture<SelectedLocationPageResult> future = QtConcurrent::run(
    [request = std::move(request), serviceRequest]() mutable {
      SelectedLocationPageResult result;
      result.request = std::move(request);
      result.page = DuplicateQueryService::loadLocationPage(serviceRequest);
      return result;
    });
  m_selectedLocationPageWatcher.setFuture(future);
}

void AppController::onSelectedLocationPageFinished()
{
  SelectedLocationPageResult result = m_selectedLocationPageWatcher.result();
  m_selectedLocationPageCompletionPending = false;
  m_selectedLocationPageCancelToken.reset();
  const QString keyHex = QString::fromLatin1(result.request.locationKey.toHex());
  auto bucketIt = m_selectedLocationBuckets.find(keyHex);
  const bool current = !m_shuttingDown && result.request.groupKey == m_selectedGroupKey
                       && result.request.manifestPath == m_selectedLocationManifestPath
                       && result.request.generation == m_selectedLocationGeneration
                       && result.request.dataEpoch == m_dataEpoch
                       && result.request.fileSort == m_fileSort
                       && bucketIt != m_selectedLocationBuckets.end()
                       && bucketIt->second != nullptr;
  if (current)
  {
    SelectedLocationBucketRuntime& bucket = *bucketIt->second;
    bucket.loading = false;
    if (result.page.cancelled)
    {
      bucket.error = QStringLiteral("Location page loading was interrupted.");
    }
    else if (result.page.error.has_value())
    {
      bucket.error = result.page.error->message;
    }
    else
    {
      bucket.error.clear();
      bucket.loadedFiles += std::move(result.page.files);
      bucket.cursor = result.page.next;
      bucket.hasMore = result.page.hasMore;
      rebuildSelectedLocationFileRows(bucket);
    }
    rebuildSelectedLocationBucketRows();
  }

  while (!m_pendingSelectedLocationPages.isEmpty())
  {
    SelectedLocationPageRequest pending = m_pendingSelectedLocationPages.dequeue();
    const QString pendingKey = QString::fromLatin1(pending.locationKey.toHex());
    auto pendingBucket = m_selectedLocationBuckets.find(pendingKey);
    if (
      pending.groupKey == m_selectedGroupKey
      && pending.manifestPath == m_selectedLocationManifestPath
      && pending.generation == m_selectedLocationGeneration && pending.dataEpoch == m_dataEpoch
      && pending.fileSort == m_fileSort && pendingBucket != m_selectedLocationBuckets.end())
    {
      startSelectedLocationPage(std::move(pending));
      break;
    }
  }
  drainPendingLocationManifestRemovals();
  resumeManualCacheVerificationAfterForeground();
}

void AppController::rebuildSelectedLocationFileRows(SelectedLocationBucketRuntime& bucket)
{
  QVector<QVariantMap> rows;
  rows.reserve(bucket.loadedFiles.size());
  TrashCapabilityMemo trashCapabilityMemo;
  for (const DuplicateQueryService::LocationPageFile& entry : std::as_const(bucket.loadedFiles))
  {
    rows.push_back(fileToVariant(
      entry.file,
      entry.isOldestOccurrence,
      entry.isNewestOccurrence,
      entry.oldestRank,
      entry.oldestConfidence,
      entry.oldestReasons,
      entry.recommendedKeep,
      isPathMarkedForTrash(entry.file.path),
      &trashCapabilityMemo));
  }
  bucket.filePageModel->setRows(std::move(rows));
}

void AppController::rebuildSelectedLocationBucketRows()
{
  QVector<QVariantMap> rows;
  rows.reserve(m_selectedLocationOrder.size());
  for (const QString& key : std::as_const(m_selectedLocationOrder))
  {
    const auto it = m_selectedLocationBuckets.find(key);
    if (it == m_selectedLocationBuckets.end() || it->second == nullptr)
    {
      continue;
    }
    const SelectedLocationBucketRuntime& bucket = *it->second;
    QVariantMap row;
    // "key" is the model's diff identity, so page appends and mark toggles update rows in place.
    row.insert(QStringLiteral("key"), key);
    row.insert(QStringLiteral("locationKey"), key);
    row.insert(QStringLiteral("displayPath"), bucket.summary.displayPath);
    row.insert(QStringLiteral("totalCount"), bucket.summary.totalCount);
    row.insert(QStringLiteral("markedCount"), bucket.summary.markedCount);
    row.insert(QStringLiteral("expanded"), bucket.expanded);
    row.insert(QStringLiteral("loading"), bucket.loading);
    row.insert(QStringLiteral("error"), bucket.error);
    row.insert(QStringLiteral("loadedCount"), bucket.loadedFiles.size());
    row.insert(QStringLiteral("hasMore"), bucket.hasMore);
    row.insert(
      QStringLiteral("filePageModel"),
      QVariant::fromValue(static_cast<QAbstractItemModel*>(bucket.filePageModel.get())));
    rows.push_back(std::move(row));
  }
  if (m_selectedLocationBucketModel->setRows(std::move(rows)))
  {
    emit selectedGroupLocationsChanged();
  }
}

void AppController::resetSelectedLocationPagesForSort()
{
  m_pendingSelectedLocationPages.clear();
  if (m_selectedLocationPageCancelToken)
  {
    m_selectedLocationPageCancelToken->store(true);
  }
  for (auto& [key, bucket] : m_selectedLocationBuckets)
  {
    Q_UNUSED(key);
    bucket->loadedFiles.clear();
    bucket->cursor = {};
    bucket->hasMore = true;
    bucket->loading = false;
    bucket->error.clear();
    bucket->filePageModel->clear(false);
  }
  rebuildSelectedLocationBucketRows();
  const QVector<QString> keys = m_selectedLocationOrder;
  for (const QString& key : keys)
  {
    const auto bucket = m_selectedLocationBuckets.find(key);
    if (bucket != m_selectedLocationBuckets.end() && bucket->second->expanded)
    {
      loadNextSelectedLocationPage(key);
    }
  }
}

void AppController::cancelSelectedLocationQueries(const bool removeCurrentManifest)
{
  ++m_selectedLocationGeneration;
  if (m_selectedLocationIndexCancelToken)
  {
    m_selectedLocationIndexCancelToken->store(true);
  }
  if (m_selectedLocationPageCancelToken)
  {
    m_selectedLocationPageCancelToken->store(true);
  }
  m_pendingSelectedLocationPages.clear();
  m_pendingSelectedLocationIndexGroup.reset();
  if (removeCurrentManifest)
  {
    removeLocationManifestWhenSafe(m_selectedLocationManifestPath);
    m_selectedLocationManifestPath.clear();
  }
  m_selectedLocationIndexGroupKey.clear();
  m_selectedLocationBuckets.clear();
  m_selectedLocationOrder.clear();
  m_selectedGroupLocationCount = 0;
  m_selectedGroupLocationsLoading = false;
  m_selectedGroupLocationsError.clear();
  m_selectedLocationBucketModel->clear(true);
  emit selectedGroupLocationsChanged();
}

void AppController::resetLocationGroupingSessionState()
{
  cancelSelectedLocationQueries(true);
  m_locationGroupingStateByGroup.clear();
}

void AppController::removeLocationGroupingStateForGroup(const QString& groupKey)
{
  if (!groupKey.isEmpty())
  {
    m_locationGroupingStateByGroup.remove(groupKey);
  }
}

void AppController::removeLocationManifestWhenSafe(const QString& path)
{
  if (path.isEmpty())
  {
    return;
  }
  const bool pageUsesPath = m_selectedLocationPageWatcher.isRunning()
                            && path == m_selectedLocationManifestPath;
  if (pageUsesPath)
  {
    m_pendingLocationManifestRemovals.insert(path);
    return;
  }
  DuplicateQueryService::removeLocationManifest(path);
}

void AppController::drainPendingLocationManifestRemovals()
{
  if (m_selectedLocationPageWatcher.isRunning())
  {
    return;
  }
  const QSet<QString> paths = std::exchange(m_pendingLocationManifestRemovals, {});
  for (const QString& path : paths)
  {
    if (path != m_selectedLocationManifestPath)
    {
      DuplicateQueryService::removeLocationManifest(path);
    }
  }
}

void AppController::adjustSelectedLocationMarkedCount(const QString& path, const int delta)
{
  if (delta == 0 || m_selectedLocationManifestPath.isEmpty())
  {
    return;
  }
  const QString parent = parentPathFromPath(path);
  const auto locationKey = dedup::binaryPathKeyForDatabase(QStringView(parent));
  if (!locationKey)
  {
    return;
  }
  auto bucket = m_selectedLocationBuckets.find(QString::fromLatin1(locationKey->toHex()));
  if (bucket == m_selectedLocationBuckets.end() || bucket->second == nullptr)
  {
    return;
  }
  bucket->second->summary.markedCount =
    qBound<qint64>(0, bucket->second->summary.markedCount + delta, bucket->second->summary.totalCount);
  rebuildSelectedLocationFileRows(*bucket->second);
  rebuildSelectedLocationBucketRows();
}

void AppController::rebuildSelectedFiles(const bool preserveLoadStatus)
{
  const GuiHandlerTimer guiHandlerTimer("rebuildSelectedFiles");
  QVector<dedup::DuplicateFile> files;
  if (m_selectedGroupKey.isEmpty())
  {
    // Avoid emitting unchanged empty selections on every live snapshot update.
    // This prevents unnecessary QML model churn while scanning.
    if (!m_selectedFileModel->isEmpty())
    {
      m_selectedFileModel->clear(false);
      emit selectedFilesChanged();
    }
    return;
  }

  if (m_scanning)
  {
    const auto finalIt = m_finalFilesByGroup.constFind(m_selectedGroupKey);
    if (finalIt != m_finalFilesByGroup.cend())
    {
      files = finalIt.value();
    }
    else
    {
      // A committed group can remain visible while a scan is producing
      // newer results, so do not leave a valid selection stuck at "0 of N"
      // during the scan.  Start the same bounded authoritative database load
      // used after a scan; its generation/selection checks make a late
      // completion harmless if the user changes groups.
      const dedup::DuplicateGroup* selected = findGroupByKey(m_selectedGroupKey);
      if (selected != nullptr && !m_selectedGroupDetailsLoading)
      {
        requestSelectedFilesLoadFromDatabase(*selected, preserveLoadStatus);
      }
      return;
    }
  }
  else
  {
    auto it = m_finalFilesByGroup.find(m_selectedGroupKey);
    if (it != m_finalFilesByGroup.end())
    {
      files = it.value();
    }
    else
    {
      const dedup::DuplicateGroup* selected = findGroupByKey(m_selectedGroupKey);
      if (selected != nullptr)
      {
        // This path is an automatic cache/model rebuild (for example after
        // location indexing or mark-state refresh), not a new user selection.
        // Preserve any newer user-facing status while the replacement rows
        // load; explicit selection/retry actions still request their own
        // status updates directly.
        requestSelectedFilesLoadFromDatabase(*selected, preserveLoadStatus);
      }
      // Keep a previously published group visible while an authorized refresh
      // is in flight.  Selection changes clear the model explicitly in
      // selectGroup(); maintenance revalidation must not flash an empty pane.
      if (!m_selectedGroupDetailsLoading && !m_selectedFileModel->isEmpty())
      {
        m_selectedFileModel->clear(false);
        emit selectedFilesChanged();
      }
      return;
    }
  }

  struct SortableFile
  {
    dedup::DuplicateFile file;
    QString name;
  };

  QVector<SortableFile> sortableFiles;
  sortableFiles.reserve(files.size());
  for (const dedup::DuplicateFile& file : files)
  {
    sortableFiles.push_back(SortableFile{.file = file, .name = fileNameFromPath(file.path)});
  }

  std::sort(
    sortableFiles.begin(),
    sortableFiles.end(),
    [&](const SortableFile& lhs, const SortableFile& rhs) {
      const int nameComparison = lhs.name.compare(rhs.name, Qt::CaseInsensitive);

      switch (m_fileSort)
      {
        case 0:
          if (lhs.file.newestMs != rhs.file.newestMs)
          {
            return lhs.file.newestMs > rhs.file.newestMs;
          }
          return nameComparison < 0;
        case 1:
          if (lhs.file.oldestMs != rhs.file.oldestMs)
          {
            if (lhs.file.oldestMs <= 0)
            {
              return false;
            }
            if (rhs.file.oldestMs <= 0)
            {
              return true;
            }
            return lhs.file.oldestMs < rhs.file.oldestMs;
          }
          return nameComparison < 0;
        case 2:
          return nameComparison < 0;
        case 3:
          return nameComparison > 0;
        case 4:
          if (lhs.file.sizeBytes != rhs.file.sizeBytes)
          {
            return lhs.file.sizeBytes > rhs.file.sizeBytes;
          }
          return nameComparison < 0;
        default:
          return lhs.file.path < rhs.file.path;
      }
    });

  files.clear();
  files.reserve(sortableFiles.size());
  for (const SortableFile& entry : sortableFiles)
  {
    files.push_back(entry.file);
  }

  QStringList selectedPaths;
  selectedPaths.reserve(files.size());
  for (const dedup::DuplicateFile& file : files)
  {
    selectedPaths.push_back(file.path);
  }
  const bool marksPruned = pruneNonTrashableMarks(selectedPaths);

  const QVector<dedup::DuplicateFileRank> ranking = dedup::rankOldestCandidates(files);

  qint64 oldestOccurrence = 0;
  qint64 newestOccurrence = 0;
  for (const dedup::DuplicateFile& file : files)
  {
    if (file.oldestMs > 0 && (oldestOccurrence == 0 || file.oldestMs < oldestOccurrence))
    {
      oldestOccurrence = file.oldestMs;
    }
    newestOccurrence = std::max(newestOccurrence, file.newestMs);
  }

  QVector<QVariantMap> nextSelectedFileVariants;
  nextSelectedFileVariants.reserve(files.size());
  const QString cachedKeepKey = m_recommendedKeepPathByGroupKey.value(m_selectedGroupKey);
  const dedup::DuplicateGroup* selectedGroup = findGroupByKey(m_selectedGroupKey);
  const bool completeSelectedGroup =
    selectedGroup != nullptr && selectedGroup->occurrences <= files.size();
  TrashCapabilityMemo trashCapabilityMemo;
  for (int index = 0; index < files.size(); ++index)
  {
    const dedup::DuplicateFile& file = files.at(index);
    const dedup::DuplicateFileRank meta = ranking.value(index);
    const bool isOldest = oldestOccurrence > 0 && file.oldestMs == oldestOccurrence;
    const bool isNewest = newestOccurrence > 0 && file.newestMs == newestOccurrence;
    const bool recommendedKeep =
      !cachedKeepKey.isEmpty()
        ? markKeyForPath(file.path) == cachedKeepKey
        : (completeSelectedGroup && meta.recommendedKeep);
    nextSelectedFileVariants.push_back(fileToVariant(
      file,
      isOldest,
      isNewest,
      meta.rank,
      meta.confidence,
      meta.reasons,
      recommendedKeep,
      isPathMarkedForTrash(file.path),
      &trashCapabilityMemo));
  }
  if (m_selectedFileModel->setRows(std::move(nextSelectedFileVariants)))
  {
    emit selectedFilesChanged();
  }
  if (marksPruned && !m_selectedGroupKey.isEmpty())
  {
    refreshMarkedStateForGroup(m_selectedGroupKey);
    refreshGroupVariantForKey(m_selectedGroupKey);
  }
}

QVariantMap AppController::fileToVariant(
  const dedup::DuplicateFile& file,
  bool isOldestOccurrence,
  bool isNewestOccurrence,
  int oldestRank,
  const QString& oldestConfidence,
  const QStringList& oldestReasons,
  bool recommendedKeep,
  bool markedForTrash,
  TrashCapabilityMemo* trashCapabilityMemo) const
{
  QVariantMap map;

  map.insert(QStringLiteral("path"), file.path);
  map.insert(QStringLiteral("name"), fileNameFromPath(file.path));
  map.insert(QStringLiteral("directory"), parentPathFromPath(file.path));
  map.insert(QStringLiteral("previewUrl"), QUrl::fromLocalFile(file.path).toString());
  const QString thumbnailId = thumbnailIdFromPath(file.path);
  map.insert(QStringLiteral("thumbnailId"), thumbnailId);
  qint64 thumbnailVersion = 0;
  if (!thumbnailId.isEmpty())
  {
    thumbnailVersion = file.modifiedMs > 0 ? file.modifiedMs : file.newestMs;
  }
  map.insert(QStringLiteral("thumbnailVersion"), thumbnailVersion);
  map.insert(QStringLiteral("thumbnailGeneration"), QVariant::fromValue<qulonglong>(m_dataEpoch));
  map.insert(QStringLiteral("size"), file.sizeBytes);
  map.insert(QStringLiteral("sizeHuman"), formatBytes(file.sizeBytes));
  map.insert(QStringLiteral("mediaType"), static_cast<int>(file.mediaType));
  map.insert(QStringLiteral("mediaLabel"), dedup::mediaTypeLabel(file.mediaType));
  map.insert(QStringLiteral("width"), file.width);
  map.insert(QStringLiteral("height"), file.height);
  map.insert(
    QStringLiteral("dimensions"),
    (file.width > 0 && file.height > 0) ? QStringLiteral("%1 x %2").arg(file.width).arg(file.height)
                                        : QStringLiteral("-"));
  map.insert(QStringLiteral("created"), file.createdMs);
  map.insert(QStringLiteral("modified"), file.modifiedMs);
  map.insert(QStringLiteral("accessed"), file.accessedMs);
  map.insert(QStringLiteral("oldest"), file.oldestMs);
  map.insert(QStringLiteral("newest"), file.newestMs);
  map.insert(QStringLiteral("createdHuman"), dedup::formatTimestamp(file.createdMs));
  map.insert(QStringLiteral("modifiedHuman"), dedup::formatTimestamp(file.modifiedMs));
  map.insert(QStringLiteral("accessedHuman"), dedup::formatTimestamp(file.accessedMs));
  map.insert(QStringLiteral("oldestHuman"), dedup::formatTimestamp(file.oldestMs));
  map.insert(QStringLiteral("newestHuman"), dedup::formatTimestamp(file.newestMs));
  map.insert(QStringLiteral("isOldestOccurrence"), isOldestOccurrence);
  map.insert(QStringLiteral("isNewestOccurrence"), isNewestOccurrence);
  map.insert(QStringLiteral("oldestRank"), oldestRank);
  map.insert(QStringLiteral("oldestConfidence"), oldestConfidence);
  map.insert(QStringLiteral("oldestReasons"), oldestReasons);
  map.insert(QStringLiteral("oldestReasonSummary"), oldestReasons.join(QStringLiteral("  |  ")));
  map.insert(QStringLiteral("recommendedKeepCandidate"), recommendedKeep);
  const dedup::DuplicateGroup* selectedGroup = findGroupByKey(m_selectedGroupKey);
  Q_UNUSED(selectedGroup);
  // Every displayed row originates from a finished scan run and has a valid
  // SHA-256. Partial provenance records incomplete coverage only; the Trash
  // pipeline independently reopens and rehashes selected files and a peer.
  const bool exactDuplicateVerified = true;
  map.insert(QStringLiteral("exactDuplicateVerified"), exactDuplicateVerified);
  const dedup::TrashCapability trashCapability =
    trashCapabilityForPath(file.path, trashCapabilityMemo);
  const bool canTrash = exactDuplicateVerified && m_resultsReadyForTrash
                        && trashCapability == dedup::TrashCapability::RecycleBin;
  map.insert(QStringLiteral("canTrash"), canTrash);
  map.insert(
    QStringLiteral("trashCapability"),
    trashCapability == dedup::TrashCapability::RecycleBin ? QStringLiteral("Recycle Bin")
                                                          : QStringLiteral("Scan only"));
  QString trashEligibilityLabel;
  QString trashEligibilityReason;
  if (!m_resultsReadyForTrash)
  {
    trashEligibilityLabel = QStringLiteral("Results updating");
    trashEligibilityReason =
      QStringLiteral("Wait for the current scan or saved-results reload to finish.");
  }
  else if (trashCapability != dedup::TrashCapability::RecycleBin)
  {
    trashEligibilityLabel = QStringLiteral("Recycle unavailable - location not safely verified");
    trashEligibilityReason = QStringLiteral(
      "This file's location cannot currently be verified for a safe Recycle Bin move.");
  }
  else if (file.belongsToPartialResult
           || (selectedGroup != nullptr && selectedGroup->containsPartialResult))
  {
    trashEligibilityLabel = QStringLiteral("Recycle Bin");
    trashEligibilityReason = QStringLiteral(
      "This match was fully hashed. Unvisited files are not represented, and both this file "
      "and a surviving copy are rechecked immediately before recycling.");
  }
  else
  {
    trashEligibilityLabel = QStringLiteral("Recycle Bin");
  }
  map.insert(QStringLiteral("trashEligibilityLabel"), trashEligibilityLabel);
  map.insert(QStringLiteral("trashEligibilityReason"), trashEligibilityReason);
  map.insert(QStringLiteral("markedForTrash"), canTrash && markedForTrash);

  return map;
}
