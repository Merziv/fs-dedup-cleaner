#include "AppController.h"
#include "AppControllerInternal.h"

#include "AppVariantListModel.h"
#include "DatabaseQueryHelperClient.h"
#include "DbWriteCoordinator.h"
#include "Diagnostics.h"
#include "DurableScanState.h"
#include "FileIdentityQt.h"
#include "PathUtils.h"

#include <QtConcurrent/QtConcurrent>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonObject>
#include <QtCore/QMetaObject>
#include <QtCore/QScopeGuard>
#include <QtCore/QVariantMap>
#include <QtSql/QSqlDatabase>
#include <algorithm>
#include <utility>

using app_controller_internal::runDatabaseQueryHelper;
using app_controller_internal::directoryIssueWriterRunner;
using app_controller_internal::logDirectoryIssueRecovery;
using app_controller_internal::countPhraseForStatus;

namespace {

QString directoryIssueCategoryLabel(const dedup::DirectoryIssueReasonCategory category)
{
  switch (category)
  {
    case dedup::DirectoryIssueReasonCategory::SafeReopenFailure:
      return QStringLiteral("Safe reopen failure");
    case dedup::DirectoryIssueReasonCategory::IdentityChanged:
      return QStringLiteral("Identity changed");
    case dedup::DirectoryIssueReasonCategory::IncompleteTraversal:
      return QStringLiteral("Incomplete traversal");
    case dedup::DirectoryIssueReasonCategory::Other:
      return QStringLiteral("Other");
  }
  return QStringLiteral("Other");
}

QString directoryIssueTimestamp(const qint64 timestampMs)
{
  return timestampMs > 0
           ? QDateTime::fromMSecsSinceEpoch(timestampMs).toLocalTime().toString(
               QStringLiteral("yyyy-MM-dd HH:mm:ss"))
           : QStringLiteral("Unknown");
}

constexpr qint64 kManualDirectoryIssueRecoveryBudgetMs = 5'000;

}  // namespace

qint64 AppController::directoryIssueActiveCount() const
{
  return m_directoryIssueActiveCount;
}

qint64 AppController::directoryIssueHistoryCount() const
{
  return m_directoryIssueHistoryCount;
}

qint64 AppController::directoryIssueMatchingCount() const
{
  return m_directoryIssueMatchingCount;
}

int AppController::directoryIssuePageStart() const
{
  return m_directoryIssuePageStart;
}

int AppController::directoryIssuePageEnd() const
{
  return m_directoryIssuePageStart + (m_directoryIssueModel ? m_directoryIssueModel->count() : 0);
}

bool AppController::directoryIssueCanLoadPrevious() const
{
  return !m_directoryIssueCursorHistory.isEmpty() && !m_directoryIssueLoading;
}

bool AppController::directoryIssueCanLoadNext() const
{
  return m_directoryIssueHasMore && !m_directoryIssueLoading;
}

bool AppController::directoryIssueLoading() const
{
  return m_directoryIssueLoading;
}

QString AppController::directoryIssueError() const
{
  return m_directoryIssueError;
}

QAbstractItemModel* AppController::directoryIssueModel() const
{
  return m_directoryIssueModel.get();
}

bool AppController::directoryIssueActionsAllowed() const
{
  return m_databaseReady && !m_databaseInitializing && !m_scanIndexResetRequired
         && !storageMaintenanceInProgress()
         && !m_scanIndexResetInProgress && !m_scanCacheResetDrainActive && !m_scanning
         && !m_scanFinishing
         && !m_partialPersistenceInProgress && !m_scanWatcher.isRunning()
         && !m_shuttingDown && !m_controlledShutdownRequested
         && !m_scanStartRequestPending && !m_scanStartPendingAfterCleanup
         && !m_scanStartDeferredForDatabaseReader
         && (m_scanStartPhase == ScanStartPhase::Idle
             || m_scanStartPhase == ScanStartPhase::Blocked)
         && !m_trashOperationInProgress
         && !m_trashRecoveryInProgress && !m_directoryIssueClearInProgress
         && !m_directoryIssueRetryInProgress && !m_directoryIssueRetryWatcher.isRunning();
}

bool AppController::directoryIssueRetryInProgress() const
{
  return m_directoryIssueRetryInProgress;
}

QString AppController::directoryIssueRetryError() const
{
  return m_directoryIssueRetryError;
}

QString AppController::pendingDirectoryIssueExclusionPath() const
{
  return m_pendingDirectoryIssueExclusionPath;
}

qint64 AppController::pendingDirectoryIssueExclusionImpact() const
{
  return m_pendingDirectoryIssueExclusionImpact;
}

bool AppController::directoryIssueExclusionPreviewLoading() const
{
  return m_directoryIssueExclusionPreviewLoading;
}

QString AppController::directoryIssueExclusionPreviewError() const
{
  return m_directoryIssueExclusionPreviewError;
}

void AppController::openDirectoryIssues(const bool includeHistory, const QString& scopeLocator)
{
  m_directoryIssuesDialogOpen = true;
  m_directoryIssuePageRequest.sessionFilter = includeHistory
    ? DatabaseManager::DirectoryIssueSessionFilter::History
    : DatabaseManager::DirectoryIssueSessionFilter::Current;
  m_directoryIssuePageRequest.activityFilter = includeHistory
    ? DatabaseManager::DirectoryIssueActivityFilter::All
    : DatabaseManager::DirectoryIssueActivityFilter::Active;
  m_directoryIssuePageRequest.searchText.clear();
  m_directoryIssuePageRequest.scopeLocator = scopeLocator;
  m_directoryIssuePageRequest.reasonCategory = -1;
  if (m_directoryIssuesLoadWatcher.isRunning())
  {
    m_directoryIssueDialogLoadPending = true;
    return;
  }
  refreshDirectoryIssues(
    static_cast<int>(m_directoryIssuePageRequest.sessionFilter),
    static_cast<int>(m_directoryIssuePageRequest.activityFilter),
    {},
    scopeLocator,
    -1);
}

void AppController::closeDirectoryIssues()
{
  m_directoryIssuesDialogOpen = false;
  m_directoryIssueDialogLoadPending = false;
  if (m_directoryIssuesLoadCancelToken)
  {
    m_directoryIssuesLoadCancelToken->store(true, std::memory_order_release);
  }
  if (m_directoryIssueExclusionPreviewCancelToken)
  {
    m_directoryIssueExclusionPreviewCancelToken->store(true, std::memory_order_release);
  }
  ++m_directoryIssueExclusionPreviewGeneration;
  m_directoryIssueExclusionPreviewLoading = false;
  m_pendingDirectoryIssueExclusionId = 0;
  m_pendingDirectoryIssueExclusionPath.clear();
  m_pendingDirectoryIssueExclusionAnchorScope.clear();
  m_pendingDirectoryIssueExclusionImpact = 0;
  m_pendingDirectoryIssueExclusionLocatorOnly = false;
  m_directoryIssueCursorHistory.clear();
  m_directoryIssuePageStart = 0;
  m_directoryIssueHasMore = false;
  if (m_directoryIssueModel && m_directoryIssueModel->clear(true))
  {
    emit directoryIssuesChanged();
  }
}

void AppController::refreshDirectoryIssues(
  const int sessionFilter,
  const int activityFilter,
  const QString& searchText,
  const QString& scopeLocator,
  const int reasonCategory)
{
  if (
    m_scanCacheResetDrainActive || !m_databaseReady || m_database.databasePath().isEmpty()
    || m_directoryIssuesLoadWatcher.isRunning())
  {
    if (m_directoryIssuesDialogOpen && m_directoryIssuesLoadWatcher.isRunning())
    {
      m_directoryIssueDialogLoadPending = true;
    }
    return;
  }

  DirectoryIssuesLoadRequest request;
  request.databasePath = m_database.databasePath();
  request.generation = ++m_directoryIssueLoadGeneration;
  request.dataEpoch = m_dataEpoch;
  request.retainRows = m_directoryIssuesDialogOpen;
  request.pageStart = 0;
  request.page.currentSessionId = m_directoryIssueSessionId;
  request.page.sessionFilter =
    sessionFilter == static_cast<int>(DatabaseManager::DirectoryIssueSessionFilter::History)
      ? DatabaseManager::DirectoryIssueSessionFilter::History
      : DatabaseManager::DirectoryIssueSessionFilter::Current;
  if (activityFilter == static_cast<int>(DatabaseManager::DirectoryIssueActivityFilter::Excluded))
  {
    request.page.activityFilter = DatabaseManager::DirectoryIssueActivityFilter::Excluded;
  }
  else if (activityFilter == static_cast<int>(DatabaseManager::DirectoryIssueActivityFilter::All))
  {
    request.page.activityFilter = DatabaseManager::DirectoryIssueActivityFilter::All;
  }
  else
  {
    request.page.activityFilter = DatabaseManager::DirectoryIssueActivityFilter::Active;
  }
  request.page.searchText = searchText.trimmed();
  request.page.scopeLocator = scopeLocator.trimmed();
  request.page.reasonCategory =
    reasonCategory >= static_cast<int>(dedup::DirectoryIssueReasonCategory::SafeReopenFailure)
        && reasonCategory <= static_cast<int>(dedup::DirectoryIssueReasonCategory::Other)
      ? reasonCategory
      : -1;
  request.page.pageSize = request.retainRows ? 100 : 1;
  request.page.enabledExcludedScopes = m_enabledExcludedScopes;
  m_directoryIssuePageRequest = request.page;
  m_directoryIssueCursorHistory.clear();
  startDirectoryIssuesLoad(std::move(request));
}

void AppController::loadNextDirectoryIssues()
{
  if (
    !m_directoryIssuesDialogOpen || m_directoryIssueLoading || !m_directoryIssueHasMore
    || m_directoryIssueNextLastSeenMs <= 0 || m_directoryIssueNextId <= 0)
  {
    return;
  }
  m_directoryIssueCursorHistory.push_back(
    {m_directoryIssuePageRequest.beforeLastSeenMs, m_directoryIssuePageRequest.beforeId});
  DirectoryIssuesLoadRequest request;
  request.databasePath = m_database.databasePath();
  request.generation = ++m_directoryIssueLoadGeneration;
  request.dataEpoch = m_dataEpoch;
  request.retainRows = true;
  request.pageStart =
    m_directoryIssuePageStart + (m_directoryIssueModel ? m_directoryIssueModel->count() : 0);
  request.page = m_directoryIssuePageRequest;
  request.page.beforeLastSeenMs = m_directoryIssueNextLastSeenMs;
  request.page.beforeId = m_directoryIssueNextId;
  m_directoryIssuePageRequest = request.page;
  startDirectoryIssuesLoad(std::move(request));
}

void AppController::loadPreviousDirectoryIssues()
{
  if (
    !m_directoryIssuesDialogOpen || m_directoryIssueLoading
    || m_directoryIssueCursorHistory.isEmpty())
  {
    return;
  }
  const QPair<qint64, qint64> cursor = m_directoryIssueCursorHistory.takeLast();
  DirectoryIssuesLoadRequest request;
  request.databasePath = m_database.databasePath();
  request.generation = ++m_directoryIssueLoadGeneration;
  request.dataEpoch = m_dataEpoch;
  request.retainRows = true;
  request.pageStart = qMax(0, m_directoryIssuePageStart - 100);
  request.page = m_directoryIssuePageRequest;
  request.page.beforeLastSeenMs = cursor.first;
  request.page.beforeId = cursor.second;
  m_directoryIssuePageRequest = request.page;
  startDirectoryIssuesLoad(std::move(request));
}

void AppController::requestDirectoryIssueExclusionPreview(
  const qint64 issueId, const QString& path)
{
  const QString normalized = canonicalScopePath(path);
  if (
    m_scanCacheResetDrainActive || issueId <= 0 || normalized.isEmpty()
    || !directoryIssueActionsAllowed()
    || m_directoryIssueExclusionPreviewWatcher.isRunning())
  {
    return;
  }

  m_pendingDirectoryIssueExclusionId = 0;
  m_pendingDirectoryIssueExclusionPath = normalized;
  m_pendingDirectoryIssueExclusionAnchorScope.clear();
  m_pendingDirectoryIssueExclusionImpact = 0;
  m_pendingDirectoryIssueExclusionLocatorOnly = false;
  m_directoryIssueExclusionPreviewError.clear();
  m_directoryIssueExclusionPreviewLoading = true;
  const quint64 generation = ++m_directoryIssueExclusionPreviewGeneration;
  emit directoryIssueExclusionPreviewChanged();

  const QString databasePath = m_database.databasePath();
  const qint64 currentSessionId = m_directoryIssueSessionId;
  const quint64 dataEpoch = m_dataEpoch;
  const QStringList enabledExcludedScopes = m_enabledExcludedScopes;
  const auto cancellationToken = std::make_shared<std::atomic_bool>(false);
  m_directoryIssueExclusionPreviewCancelToken = cancellationToken;
  const std::shared_ptr<DatabaseReadCoordinator> readCoordinator = m_databaseReadCoordinator;
  m_directoryIssueExclusionPreviewWatcher.setFuture(QtConcurrent::run(
    [databasePath,
     issueId,
     normalized,
     generation,
     dataEpoch,
     currentSessionId,
     enabledExcludedScopes,
     cancellationToken,
     readCoordinator]() {
      DirectoryIssueExclusionPreviewResult result;
      result.issueId = issueId;
      result.path = normalized;
      result.generation = generation;
      result.dataEpoch = dataEpoch;
      if (cancellationToken->load(std::memory_order_acquire))
      {
        result.cancelled = true;
        result.errorMessage = QStringLiteral("Directory-issue preview was cancelled.");
        return result;
      }
      dedup::DatabaseQueryHelperRequest helperRequest;
      helperRequest.operation = dedup::DatabaseQueryHelperOperation::LoadDirectoryIssuePreview;
      helperRequest.databasePath = databasePath;
      helperRequest.directoryIssueId = issueId;
      helperRequest.directoryIssuePath = normalized;
      helperRequest.directoryIssueSessionId = currentSessionId;
      helperRequest.directoryIssueExcludedScopes = enabledExcludedScopes;
      const dedup::OperationContext context{
        dedup::diagnostics::createOperationId(QStringLiteral("directory-issue-preview")),
        dataEpoch,
        cancellationToken};
      const auto helper = runDatabaseQueryHelper(
        std::move(helperRequest), DatabaseReadKind::Other, context, readCoordinator);
      if (cancellationToken->load(std::memory_order_acquire))
      {
        result.cancelled = true;
        result.errorMessage = QStringLiteral("Directory-issue preview was cancelled.");
        return result;
      }
      if (helper.cancelled)
      {
        result.cancelled = true;
        result.errorMessage = QStringLiteral("Directory-issue preview was cancelled.");
        return result;
      }
      if (!helper.success)
      {
        result.errorMessage = helper.errorMessage;
        return result;
      }
      if (!helper.directoryIssueFound)
      {
        result.errorMessage = QStringLiteral("The selected directory issue no longer exists.");
        return result;
      }
      const auto issue = helper.directoryIssueRecord;
      const auto issuePath =
        dedup::parseWindowsAbsoluteLocator(QStringView(issue.directoryLocator));
      const auto requestedPath =
        dedup::parseWindowsAbsoluteLocator(QStringView(normalized));
      if (
        !issuePath || !requestedPath
        || dedup::normalizePathForCompare(issuePath->lexical())
             != dedup::normalizePathForCompare(requestedPath->lexical()))
      {
        result.errorMessage =
          QStringLiteral("The selected directory issue changed before it could be excluded.");
        return result;
      }
      result.path = issuePath->lexical();
      result.anchorScope = issue.scopeLocator;
      if (cancellationToken->load(std::memory_order_acquire))
      {
        result.cancelled = true;
        result.errorMessage = QStringLiteral("Directory-issue preview was cancelled.");
        return result;
      }
      result.impact = helper.directoryIssueDescendantCount;
      if (cancellationToken->load(std::memory_order_acquire))
      {
        result.cancelled = true;
        result.errorMessage = QStringLiteral("Directory-issue preview was cancelled.");
      }
      return result;
    }));
}

void AppController::confirmDirectoryIssueExclusion()
{
  auto fail = [this](const QString& message) {
    m_directoryIssueExclusionPreviewError =
      message.isEmpty() ? QStringLiteral("The directory exclusion could not be applied.")
                        : message;
    emit directoryIssueExclusionPreviewChanged();
  };

  if (
    !directoryIssueActionsAllowed() || m_pendingDirectoryIssueExclusionId <= 0
    || m_pendingDirectoryIssueExclusionPath.isEmpty()
    || m_pendingDirectoryIssueExclusionAnchorScope.isEmpty())
  {
    fail(QStringLiteral(
      "The exclusion is no longer ready. Refresh the issue and try again."));
    return;
  }

  QString issueError;
  const auto issue = DatabaseManager::loadDirectoryIssueByIdFromPath(
    m_database.databasePath(),
    m_pendingDirectoryIssueExclusionId,
    &issueError,
    m_enabledExcludedScopes);
  if (!issue.has_value())
  {
    fail(
      issueError.isEmpty() ? QStringLiteral("The source directory issue no longer exists.")
                           : issueError);
    return;
  }

  const QString issuePath = canonicalScopePath(issue->directoryLocator);
  const QString issueAnchor = canonicalScopePath(issue->scopeLocator);
  if (
    issuePath.isEmpty() || issueAnchor.isEmpty()
    || dedup::normalizePathForCompare(issuePath)
         != dedup::normalizePathForCompare(m_pendingDirectoryIssueExclusionPath)
    || dedup::normalizePathForCompare(issueAnchor)
         != dedup::normalizePathForCompare(m_pendingDirectoryIssueExclusionAnchorScope)
    || !m_enabledScopes.contains(issueAnchor, Qt::CaseSensitive)
    || !dedup::pathContains(issueAnchor, issuePath) || issueAnchor == issuePath)
  {
    fail(QStringLiteral(
      "The issue is no longer inside its enabled scan location. Refresh and try again."));
    return;
  }

  const dedup::ScopeAuthorizationResult anchorAuthorization = authorizeScopes(
    QVector<dedup::PersistedScope>{
      {dedup::PersistedScopeKind::Included, issueAnchor}},
    m_dataEpoch);
  if (
    !anchorAuthorization.allAuthorized()
    || anchorAuthorization.authorizedScopes().size() != 1)
  {
    fail(QStringLiteral(
      "The containing scan location could not be safely reauthorized."));
    return;
  }

  const dedup::ScopeAuthorizationResult targetAuthorization = authorizeScopes(
    QVector<dedup::PersistedScope>{
      {dedup::PersistedScopeKind::Excluded, issuePath}},
    m_dataEpoch);
  if (
    targetAuthorization.allAuthorized()
    && targetAuthorization.authorizedScopes().size() == 1)
  {
    if (
      !dedup::authorizedScopePhysicallyContains(
        anchorAuthorization.authorizedScopes().front(),
        targetAuthorization.authorizedScopes().front()))
    {
      fail(QStringLiteral(
        "The directory no longer belongs to its recorded scan location."));
      return;
    }
    m_directoryIssueExclusionPreviewError.clear();
    emit directoryIssueExclusionPreviewChanged();
    addExcludedScope(issuePath);
    if (!m_excludedScopes.contains(issuePath, Qt::CaseSensitive))
    {
      fail(
        m_statusMessage.isEmpty()
          ? QStringLiteral("The directory exclusion could not be applied.")
          : m_statusMessage);
    }
    return;
  }

  if (!advanceDataEpoch())
  {
    fail(QStringLiteral("The previous operation is still finishing."));
    return;
  }

  DatabaseManager::ScopeLocatorExclusion exclusion{
    .path = issuePath,
    .anchorScope = issueAnchor,
    .sourceIssueId = issue->id,
    .createdMs = QDateTime::currentMSecsSinceEpoch(),
    .enabled = true,
  };
  QString writeError;
  dedup::ProfileStateStore profileState(m_profileStatePath);
  if (!profileState.open(&writeError))
  {
    fail(writeError);
    return;
  }
  auto snapshot = profileState.loadSnapshot();
  if (!snapshot)
  {
    fail(snapshot.error());
    return;
  }
  const QString exclusionKey = dedup::normalizePathForCompare(issuePath);
  bool configured = false;
  for (dedup::ProfileScopeRecord& record : snapshot->excludedScopes)
  {
    if (dedup::normalizePathForCompare(record.path) == exclusionKey)
    {
      record.path = issuePath;
      record.enabled = true;
      configured = true;
      break;
    }
  }
  if (!configured)
  {
    snapshot->excludedScopes.push_back(
      dedup::ProfileScopeRecord{.path = issuePath, .enabled = true});
  }
  QByteArray sourceCacheIdentity;
  const auto physicalIdentity = dedup::DatabaseStorageManifest::capturePhysicalIdentity(
    m_database.databasePath(), false);
  if (physicalIdentity)
  {
    sourceCacheIdentity =
      QByteArray::number(physicalIdentity->volumeSerial, 16) + QByteArrayLiteral(":")
      + physicalIdentity->fileId.toHex();
  }
  dedup::ProfileLocatorExclusionRecord profileExclusion{
    .path = issuePath,
    .anchorScope = issueAnchor,
    .sourceCacheIdentity = sourceCacheIdentity,
    .sourceIssueId = issue->id,
    .sourceIssueOperation = QString::number(issue->failureOperation),
    .sourceIssueTimestampMs = issue->lastSeenMs,
    .createdMs = exclusion.createdMs,
  };
  bool locatorReplaced = false;
  for (dedup::ProfileLocatorExclusionRecord& record : snapshot->locatorExclusions)
  {
    if (dedup::normalizePathForCompare(record.path) == exclusionKey)
    {
      record = profileExclusion;
      locatorReplaced = true;
      break;
    }
  }
  if (!locatorReplaced)
  {
    snapshot->locatorExclusions.push_back(std::move(profileExclusion));
  }
  if (!profileState.replaceConfiguration(
        snapshot->includedScopes,
        snapshot->excludedScopes,
        snapshot->locatorExclusions,
        &writeError))
  {
    fail(
      writeError.isEmpty()
        ? QStringLiteral("The issue-derived directory exclusion could not be saved.")
        : writeError);
    return;
  }

  bool replaced = false;
  for (DatabaseManager::ScopeLocatorExclusion& existing : m_scopeLocatorExclusions)
  {
    if (
      dedup::normalizePathForCompare(existing.path)
      == dedup::normalizePathForCompare(exclusion.path))
    {
      existing = exclusion;
      replaced = true;
      break;
    }
  }
  if (!replaced)
  {
    m_scopeLocatorExclusions.push_back(exclusion);
  }
  refreshProfileStateMetrics();
  emit databaseStorageChanged();
  if (!m_excludedScopes.contains(issuePath, Qt::CaseSensitive))
  {
    m_excludedScopes.push_back(issuePath);
    std::sort(m_excludedScopes.begin(), m_excludedScopes.end());
  }
  if (!m_enabledExcludedScopes.contains(issuePath, Qt::CaseSensitive))
  {
    m_enabledExcludedScopes.push_back(issuePath);
    std::sort(m_enabledExcludedScopes.begin(), m_enabledExcludedScopes.end());
  }

  m_directoryIssueExclusionPreviewError.clear();
  emit directoryIssueExclusionPreviewChanged();
  refreshScopeAuthorizationHealth();
  emit excludedScopesChanged();
  emit enabledExcludedScopesChanged();
  clearGroupFileCaches(true);
  clearGroupMarkStateCache(true);
  refreshGroupsAfterEffectiveScopeMutation();
  startExcludedScopeCachePrune({issuePath});
  setStatus(QStringLiteral("Folder skipped. It won't be scanned."));
  scheduleBackgroundMaintenance();
}

void AppController::retryDirectoryIssue(const qint64 issueId)
{
  if (
    issueId <= 0 || !directoryIssueActionsAllowed() || m_dbWriteCoordinator == nullptr
    || m_directoryIssueRetryWatcher.isRunning())
  {
    return;
  }
  QString lookupError;
  const auto issue = DatabaseManager::loadDirectoryIssueByIdFromPath(
    m_database.databasePath(), issueId, &lookupError, m_enabledExcludedScopes);
  if (!issue.has_value())
  {
    m_directoryIssueRetryError = lookupError.isEmpty()
                                    ? QStringLiteral("The directory issue no longer exists.")
                                    : lookupError;
    emit directoryIssueRetryStateChanged();
    return;
  }
  if (issue->sessionId != m_directoryIssueSessionId)
  {
    m_directoryIssueRetryError = QStringLiteral(
      "This issue is historical. Use the scan controls with your current locations and exclusions "
      "to check the location again.");
    emit directoryIssueRetryStateChanged();
    return;
  }
  const QString scope = canonicalScopePath(issue->scopeLocator);
  const QString path = canonicalScopePath(issue->directoryLocator);
  if (
    scope.isEmpty() || path.isEmpty() || !m_enabledScopes.contains(scope, Qt::CaseSensitive)
    || !dedup::pathContains(scope, path))
  {
    m_directoryIssueRetryError = QStringLiteral(
      "The issue is no longer inside an enabled scan location.");
    emit directoryIssueRetryStateChanged();
    return;
  }
  const auto authorization = authorizeScopes(
    QVector<dedup::PersistedScope>{{dedup::PersistedScopeKind::Included, scope}}, m_dataEpoch);
  if (!authorization.allAuthorized())
  {
    m_directoryIssueRetryError = QStringLiteral(
      "The containing scan location could not be safely reauthorized.");
    emit directoryIssueRetryStateChanged();
    return;
  }
  const std::shared_ptr<DbWriteCoordinator> coordinator = m_dbWriteCoordinator;
  const quint64 dataEpoch = m_dataEpoch;
  const auto cancellationToken = std::make_shared<std::atomic_bool>(false);
  m_directoryIssueRetryCancelToken = cancellationToken;
  m_directoryIssueRetryInProgress = true;
  m_directoryIssueRetryError.clear();
  emit directoryIssueRetryStateChanged();
  emit scanStartStateChanged();
  notifyDirectoryIssueActionsAllowedChanged();
  const qint64 issueSessionId = issue->sessionId;
  m_directoryIssueRetryWatcher.setFuture(QtConcurrent::run(
    [coordinator, issueId, issueSessionId, dataEpoch, cancellationToken]() {
    DirectoryIssueRetryControllerResult result;
    result.dataEpoch = dataEpoch;
    if (cancellationToken->load(std::memory_order_acquire))
    {
      result.cancelled = true;
      result.errorMessage = QStringLiteral("Directory-issue retry was cancelled.");
      return result;
    }
    try
    {
      // Probe on this worker thread; only the load/apply steps use the writer.
      dedup::DirectoryIssueRecoveryPass pass;
      pass.manualRetry = true;
      dedup::DirectoryIssueRecoveryFilter filter;
      filter.issueId = issueId;
      QString error;
      const auto recovered = dedup::DurableScanState::recoverDirectoryIssues(
        directoryIssueWriterRunner(coordinator),
        issueSessionId,
        pass,
        filter,
        dedup::DirectoryIssueRecoveryBudget{.batchRows = 1, .maximumBatches = 1},
        [cancellationToken]() { return cancellationToken->load(std::memory_order_acquire); },
        &error);
      if (recovered.has_value())
        result.cachedRowsPruned = recovered->missing + recovered->replaced > 0;
      if (cancellationToken->load(std::memory_order_acquire))
      {
        result.cancelled = true;
        result.errorMessage = QStringLiteral("Directory-issue retry was cancelled.");
        return result;
      }
      if (!recovered.has_value())
      {
        result.errorMessage = error;
        return result;
      }
      result.retried = recovered->retried;
      result.missing = recovered->missing;
      result.superseded = recovered->superseded;
      QString explanation;
      result.success = dedup::directoryIssueRetryHandled(*recovered, &explanation);
      if (!result.success)
      {
        result.errorMessage = explanation;
      }
    }
    catch (const std::exception& error)
    {
      result.errorMessage = QString::fromUtf8(error.what());
    }
    return result;
  }));
}

void AppController::retryDirectoryIssuesForScope(const QString& scopeLocator)
{
  if (
    !directoryIssueActionsAllowed() || m_dbWriteCoordinator == nullptr
    || m_directoryIssueRetryWatcher.isRunning() || m_directoryIssueSessionId <= 0)
  {
    return;
  }
  const QString scope = canonicalScopePath(scopeLocator);
  if (scope.isEmpty() || !m_enabledScopes.contains(scope, Qt::CaseSensitive))
  {
    m_directoryIssueRetryError = QStringLiteral(
      "The requested scope is not enabled.");
    emit directoryIssueRetryStateChanged();
    return;
  }
  const auto authorization = authorizeScopes(
    QVector<dedup::PersistedScope>{{dedup::PersistedScopeKind::Included, scope}}, m_dataEpoch);
  if (!authorization.allAuthorized())
  {
    m_directoryIssueRetryError = QStringLiteral(
      "The scan location could not be safely reauthorized.");
    emit directoryIssueRetryStateChanged();
    return;
  }
  const std::shared_ptr<DbWriteCoordinator> coordinator = m_dbWriteCoordinator;
  const qint64 sessionId = m_directoryIssueSessionId;
  const quint64 dataEpoch = m_dataEpoch;
  const auto cancellationToken = std::make_shared<std::atomic_bool>(false);
  m_directoryIssueRetryCancelToken = cancellationToken;
  m_directoryIssueRetryInProgress = true;
  m_directoryIssueRetryError.clear();
  emit directoryIssueRetryStateChanged();
  emit scanStartStateChanged();
  notifyDirectoryIssueActionsAllowedChanged();
  m_directoryIssueRetryWatcher.setFuture(QtConcurrent::run(
    [coordinator, sessionId, scope, dataEpoch, cancellationToken]() {
    DirectoryIssueRetryControllerResult result;
    result.dataEpoch = dataEpoch;
    if (cancellationToken->load(std::memory_order_acquire))
    {
      result.cancelled = true;
      result.errorMessage = QStringLiteral("Directory-issue retry was cancelled.");
      return result;
    }
    try
    {
      dedup::DirectoryIssueRecoveryPass pass;
      pass.manualRetry = true;
      dedup::DirectoryIssueRecoveryFilter filter;
      filter.scopeLocator = scope;
      QString error;
      const auto recovered = dedup::DurableScanState::recoverDirectoryIssues(
        directoryIssueWriterRunner(coordinator),
        sessionId,
        pass,
        filter,
        dedup::DirectoryIssueRecoveryBudget{
          .batchRows = 64, .maximumElapsedMs = kManualDirectoryIssueRecoveryBudgetMs},
        [cancellationToken]() { return cancellationToken->load(std::memory_order_acquire); },
        &error);
      if (!recovered.has_value())
      {
        // An earlier batch may have committed (and pruned rows) before the
        // failure; the per-batch totals are not returned on error.
        result.cachedRowsPruned = true;
        result.errorMessage = error;
      }
      else
      {
        logDirectoryIssueRecovery(QStringLiteral("manual_scope"), *recovered);
        result.cachedRowsPruned = recovered->missing + recovered->replaced > 0;
        result.success = true;
        result.retried = recovered->retried;
        result.missing = recovered->missing;
        result.superseded = recovered->superseded;
        result.stillActive = recovered->failed + recovered->pending;
        result.moreRemaining = recovered->moreRemaining;
        if (!recovered->unavailableScopes.isEmpty())
        {
          result.success = result.retried + result.missing + result.superseded > 0;
          result.errorMessage = QStringLiteral(
            "The scan location is not reachable or was replaced; its issues remain active.");
        }
      }
      if (cancellationToken->load(std::memory_order_acquire))
      {
        result.cancelled = true;
        result.success = false;
        result.errorMessage = QStringLiteral("Directory-issue retry was cancelled.");
      }
    }
    catch (const std::exception& error)
    {
      result.errorMessage = QString::fromUtf8(error.what());
    }
    return result;
  }));
}

void AppController::restartDirectoryIssueLocation(const qint64 issueId)
{
  if (
    issueId <= 0 || !directoryIssueActionsAllowed() || m_dbWriteCoordinator == nullptr
    || m_directoryIssueRetryWatcher.isRunning() || m_directoryIssueSessionId <= 0)
  {
    return;
  }
  const QString databasePath = m_database.databasePath();
  const QStringList enabledScopes = m_enabledScopes;
  const QStringList enabledExcludedScopes = m_enabledExcludedScopes;
  const ScopeAuthorizationResolver scopeAuthorizationResolver = m_scopeAuthorizationResolver;
  const qint64 expectedSessionId = m_directoryIssueSessionId;
  const std::shared_ptr<DbWriteCoordinator> coordinator = m_dbWriteCoordinator;
  const std::stop_token writerStopToken = coordinator->stopToken();
  const quint64 dataEpoch = m_dataEpoch;
  const auto cancellationToken = std::make_shared<std::atomic_bool>(false);
  m_directoryIssueRetryCancelToken = cancellationToken;
  m_directoryIssueRetryInProgress = true;
  m_directoryIssueRetryError.clear();
  emit directoryIssueRetryStateChanged();
  emit scanStartStateChanged();
  notifyDirectoryIssueActionsAllowedChanged();
  m_directoryIssueRetryWatcher.setFuture(QtConcurrent::run(
    [databasePath,
     enabledScopes,
     enabledExcludedScopes,
     scopeAuthorizationResolver,
     expectedSessionId,
     coordinator,
     writerStopToken,
     issueId,
     dataEpoch,
     cancellationToken]() {
    DirectoryIssueRetryControllerResult result;
    result.dataEpoch = dataEpoch;
    const auto cancellationRequested = [&]() {
      return cancellationToken->load(std::memory_order_acquire) || writerStopToken.stop_requested();
    };
    if (cancellationRequested())
    {
      result.cancelled = true;
      result.errorMessage = QStringLiteral("Location restart was cancelled.");
      return result;
    }
    try
    {
      QString lookupError;
      const auto issue = DatabaseManager::loadDirectoryIssueByIdFromPath(
        databasePath, issueId, &lookupError, enabledExcludedScopes);
      if (!issue.has_value())
      {
        result.errorMessage = lookupError.isEmpty()
                                ? QStringLiteral("The directory issue no longer exists.")
                                : lookupError;
        return result;
      }
      if (
        issue->sessionId != expectedSessionId || issue->excluded
        || issue->reasonCategory != dedup::DirectoryIssueReasonCategory::IncompleteTraversal
        || issue->resolution != static_cast<int>(dedup::DirectoryIssueResolution::Active))
      {
        result.errorMessage = QStringLiteral(
          "Only an active incomplete-traversal issue in the current scan can restart a location.");
        return result;
      }
      const auto scopeLocator = dedup::parseWindowsAbsoluteLocator(QStringView(issue->scopeLocator));
      const auto directoryLocator = dedup::parseWindowsAbsoluteLocator(QStringView(issue->directoryLocator));
      const QString scope = scopeLocator ? scopeLocator->lexical() : QString();
      const QString path = directoryLocator ? directoryLocator->lexical() : QString();
      if (
        scope.isEmpty() || path.isEmpty() || !enabledScopes.contains(scope, Qt::CaseSensitive)
        || !dedup::pathContains(scope, path) || issue->scopePathKey.isEmpty())
      {
        result.errorMessage = QStringLiteral(
          "The issue is no longer inside an enabled scan location.");
        return result;
      }
      const auto canonicalScopePathKey =
        dedup::binaryPathKeyForDatabase(QStringView(scope));
      if (!canonicalScopePathKey.has_value() || *canonicalScopePathKey != issue->scopePathKey)
      {
        result.errorMessage = QStringLiteral(
          "The issue's recorded scan-location identity no longer matches its path.");
        return result;
      }
      if (cancellationRequested())
      {
        result.cancelled = true;
        result.errorMessage = QStringLiteral("Location restart was cancelled.");
        return result;
      }

      const QVector<dedup::PersistedScope> persistedScopes{
        dedup::PersistedScope{dedup::PersistedScopeKind::Included, scope}};
      dedup::ScopeAuthorizationResult authorization;
      if (scopeAuthorizationResolver)
      {
        authorization = scopeAuthorizationResolver(persistedScopes, dataEpoch);
      }
      else
      {
        dedup::ScopeAuthorizationOptions options;
        options.stopToken = writerStopToken;
        options.cancellationToken = cancellationToken;
        authorization = dedup::authorizePersistedScopes(
          std::move(options), persistedScopes, dataEpoch);
      }
      if (cancellationRequested()
          || authorization.completion == dedup::ScopeAuthorizationCompletion::Cancelled)
      {
        result.cancelled = true;
        result.errorMessage = QStringLiteral("Location restart was cancelled.");
        return result;
      }
      if (!authorization.allAuthorized() || authorization.authorizedScopes().size() != 1)
      {
        result.errorMessage = QStringLiteral(
          "The scan location could not be safely reauthorized.");
        return result;
      }

      const dedup::AuthorizedScope& authorizedScope = authorization.authorizedScopes().front();
      const auto authorizedScopePathKey =
        dedup::binaryPathKeyForDatabase(QStringView(authorizedScope.locator()));
      if (!authorizedScopePathKey.has_value() || *authorizedScopePathKey != issue->scopePathKey)
      {
        result.errorMessage = QStringLiteral(
          "The authorized scan location identity no longer matches the issue.");
        return result;
      }
      const QByteArray rootFileId = dedup::fileIdBytes(authorizedScope.identity().fileId);
      const QByteArray volumeKey = dedup::volumeSerialBytes(authorizedScope.identity().volumeSerial);
      const qint64 sessionId = issue->sessionId;
      const int scopeOrdinal = issue->scopeOrdinal;
      const qint64 issueIdCopy = issue->id;
      const QByteArray expectedScopePathKey = issue->scopePathKey;
      const QString error = coordinator
                              ->submitCancellable([sessionId,
                                                   issueIdCopy,
                                                   scopeOrdinal,
                                                   expectedScopePathKey,
                                                   rootFileId,
                                                   volumeKey,
                                                   cancellationToken](QSqlDatabase& database) {
                                if (cancellationToken->load(std::memory_order_acquire))
                                {
                                  return QStringLiteral("Location restart was cancelled.");
                                }
                                QString detail;
                                return dedup::DurableScanState::restartIncompleteTraversalScope(
                                         database,
                                         sessionId,
                                         issueIdCopy,
                                         scopeOrdinal,
                                         expectedScopePathKey,
                                         rootFileId,
                                         volumeKey,
                                         &detail)
                                         ? QString()
                                         : detail;
                              },
                              writerStopToken,
                              DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
                              .get();
      if (!error.isEmpty())
      {
        result.errorMessage = error;
        if (cancellationRequested())
        {
          result.cancelled = true;
          result.errorMessage = QStringLiteral("Location restart was cancelled.");
        }
        return result;
      }

      // A cancellation observed after this point cannot undo the committed
      // atomic frontier replacement. Report the durable success so the
      // controller refreshes its contract and issue count instead of hiding a
      // completed mutation behind a cancellation result.
      result.success = true;
      result.locationRestarted = true;
    }
    catch (const std::exception& error)
    {
      if (cancellationRequested())
      {
        result.cancelled = true;
        result.errorMessage = QStringLiteral("Location restart was cancelled.");
        return result;
      }
      result.errorMessage = QString::fromUtf8(error.what());
    }
    return result;
  }));
}

void AppController::onDirectoryIssueRetryFinished()
{
  m_directoryIssueRetryCancelToken.reset();
  const DirectoryIssueRetryControllerResult result = m_directoryIssueRetryWatcher.result();
  m_directoryIssueRetryInProgress = false;
  const auto resumeDeferredScan = qScopeGuard([this]() {
    if (m_scanStartDeferredForDatabaseReader)
    {
      QTimer::singleShot(0, this, &AppController::resumeDeferredScanStartAfterDatabaseReader);
    }
  });
  // Both the issue-action controls and the scan-start gate depend on this
  // shared lifecycle flag. Notify them before handling stale/cancelled
  // results so a completed watcher never leaves either side disabled.
  emit scanStartStateChanged();
  notifyDirectoryIssueActionsAllowedChanged();
  if (result.dataEpoch != m_dataEpoch)
  {
    emit directoryIssueRetryStateChanged();
    return;
  }
  m_directoryIssueRetryError = result.errorMessage;
  emit directoryIssueRetryStateChanged();
  if (m_shuttingDown)
  {
    return;
  }
  if (result.cachedRowsPruned)
  {
    // Pruned rows are not reported per group, so only a full rebuild of the
    // summary can drop them from the duplicate list; cached per-group file
    // lists may still name the pruned files.
    clearGroupFileCaches(true);
    invalidateGroupsSummary();
    refreshGroupsFromDatabase(true, false, true, true);
  }
  if (!result.success)
  {
    if (result.cancelled)
    {
      return;
    }
    if (m_directoryIssueRetryError.isEmpty())
    {
      m_directoryIssueRetryError = QStringLiteral(
        "The directory issue could not be queued for retry.");
      emit directoryIssueRetryStateChanged();
    }
    return;
  }
  if (result.locationRestarted)
  {
    setStatus(QStringLiteral("Location reset. Start a scan to check it again."));
  }
  else
  {
    QStringList parts;
    if (result.retried > 0)
    {
      parts.push_back(
        result.retried == 1
          ? QStringLiteral("One directory issue queued for retry")
          : QStringLiteral("%1 directory issues queued for retry")
              .arg(formatCountForUi(result.retried)));
    }
    if (result.missing > 0)
    {
      parts.push_back(
        result.missing == 1
          ? QStringLiteral("The directory no longer exists; its issue was dropped")
          : QStringLiteral("%1 directories no longer exist; their issues were dropped")
              .arg(formatCountForUi(result.missing)));
    }
    if (result.superseded > 0)
    {
      parts.push_back(QStringLiteral("%1 outdated issue(s) closed")
                        .arg(formatCountForUi(result.superseded)));
    }
    if (result.stillActive > 0)
    {
      parts.push_back(QStringLiteral("%1 issue(s) still cannot be opened and remain active")
                        .arg(formatCountForUi(result.stillActive)));
    }
    if (result.moreRemaining)
    {
      parts.push_back(QStringLiteral("retry again to check the remaining issues"));
    }
    setStatus(
      parts.isEmpty() ? QStringLiteral("No problems needed a retry.")
                      : parts.join(QStringLiteral("; ")) + QLatin1Char('.'));
  }
  requestDirectoryIssueCountRefresh();
  refreshIdleScanContract();
}

void AppController::clearDirectoryIssueHistory()
{
  if (
    !directoryIssueActionsAllowed() || m_directoryIssueClearWatcher.isRunning()
    || m_dbWriteCoordinator == nullptr)
  {
    return;
  }
  m_directoryIssueClearInProgress = true;
  notifyDirectoryIssueActionsAllowedChanged();
  const std::shared_ptr<DbWriteCoordinator> coordinator = m_dbWriteCoordinator;
  const qint64 currentSessionId = m_directoryIssueSessionId;
  const quint64 dataEpoch = m_dataEpoch;
  const QStringList enabledExcludedScopes = m_enabledExcludedScopes;
  const auto cancellationToken = std::make_shared<std::atomic_bool>(false);
  m_directoryIssueClearCancelToken = cancellationToken;
  m_directoryIssueClearWatcher.setFuture(QtConcurrent::run(
    [coordinator, currentSessionId, dataEpoch, enabledExcludedScopes, cancellationToken]() {
    if (cancellationToken->load(std::memory_order_acquire))
    {
      DirectoryIssueClearResult result;
      result.dataEpoch = dataEpoch;
      result.cancelled = true;
      result.errorMessage = QStringLiteral("Directory-issue history clear was cancelled.");
      return result;
    }
    try
    {
      DirectoryIssueClearResult result = coordinator
        ->submit(
          [currentSessionId, dataEpoch, enabledExcludedScopes, cancellationToken](QSqlDatabase& database) {
          DirectoryIssueClearResult result;
          result.dataEpoch = dataEpoch;
          if (cancellationToken->load(std::memory_order_acquire))
          {
            result.cancelled = true;
            result.errorMessage = QStringLiteral("Directory-issue history clear was cancelled.");
            return result;
          }
          result.success = DatabaseManager::clearDirectoryIssueHistoryFromDatabase(
            database,
            &result.errorMessage,
            true,
            currentSessionId,
            enabledExcludedScopes,
            cancellationToken.get());
          if (result.success && !cancellationToken->load(std::memory_order_acquire))
          {
            DatabaseManager::DirectoryIssuePageRequest pageRequest;
            pageRequest.currentSessionId = currentSessionId;
            pageRequest.pageSize = 1;
            pageRequest.enabledExcludedScopes = enabledExcludedScopes;
            const DatabaseManager::DirectoryIssuePage page =
              DatabaseManager::loadDirectoryIssuePageFromDatabase(database, pageRequest);
            if (!page.errorMessage.isEmpty())
            {
              result.success = false;
              result.errorMessage = page.errorMessage;
            }
            else
            {
              result.activeCount = page.activeCount;
              result.historyCount = page.totalHistoryCount;
            }
          }
          if (cancellationToken->load(std::memory_order_acquire))
          {
            result.cancelled = true;
            result.success = false;
            result.errorMessage = QStringLiteral("Directory-issue history clear was cancelled.");
          }
          return result;
        },
        cancellationToken)
        .get();
      if (cancellationToken->load(std::memory_order_acquire))
      {
        result.cancelled = true;
        result.success = false;
        result.errorMessage = QStringLiteral("Directory-issue history clear was cancelled.");
      }
      return result;
    }
    catch (const std::exception& error)
    {
      DirectoryIssueClearResult result;
      result.dataEpoch = dataEpoch;
      result.cancelled = cancellationToken->load(std::memory_order_acquire);
      result.errorMessage = result.cancelled
                              ? QStringLiteral("Directory-issue history clear was cancelled.")
                              : QString::fromUtf8(error.what());
      return result;
    }
    }));
}

void AppController::requestDirectoryIssueCountRefresh()
{
  if (m_scanCacheResetDrainActive || !m_databaseReady || m_shuttingDown)
  {
    return;
  }
  // The aggregate reader must not race the paged issue reader.  Keep only a
  // single coalesced request; the completion handler dispatches it after the
  // active reader has released its SQLite snapshot.
  if (m_directoryIssuesLoadWatcher.isRunning() || m_directoryIssueCountWatcher.isRunning())
  {
    // Advance the request generation even while the single reader is busy.
    // The in-flight result may have captured an older session/exclusion
    // configuration; it must be settled as stale before the coalesced request
    // is dispatched.
    ++m_directoryIssueCountGeneration;
    m_directoryIssueCountRefreshPending = true;
    return;
  }
  m_directoryIssueCountRefreshPending = false;
  DirectoryIssueCountLoadRequest request;
  request.databasePath = m_database.databasePath();
  request.sessionId = m_directoryIssueSessionId;
  request.enabledExcludedScopes = m_enabledExcludedScopes;
  // Keep the live Scan Issues badge cheap while scans are running and while
  // the dialog is closed. The archive total is loaded by the dialog's page
  // query (or by an explicit refresh while the dialog is visible).
  request.includeHistory = m_directoryIssuesDialogOpen;
  request.generation = ++m_directoryIssueCountGeneration;
  request.scanGeneration = m_scanGeneration;
  request.dataEpoch = m_dataEpoch;
  request.progressRevision = m_directoryIssueCountProgressRevision;
  startDirectoryIssueCountLoad(std::move(request));
}

void AppController::startDirectoryIssueCountLoad(DirectoryIssueCountLoadRequest request)
{
  if (m_scanCacheResetDrainActive || request.databasePath.isEmpty()
      || m_directoryIssueCountWatcher.isRunning())
  {
    return;
  }
  const auto cancellationToken = std::make_shared<std::atomic_bool>(false);
  m_directoryIssueCountCancelToken = cancellationToken;
  const std::shared_ptr<DatabaseReadCoordinator> readCoordinator = m_databaseReadCoordinator;
  m_directoryIssueCountWatcher.setFuture(
    QtConcurrent::run([request = std::move(request), cancellationToken, readCoordinator]() {
      DirectoryIssueCountLoadResult result;
      result.sessionId = request.sessionId;
      result.generation = request.generation;
      result.dataEpoch = request.dataEpoch;
      result.scanGeneration = request.scanGeneration;
      result.progressRevision = request.progressRevision;
      if (cancellationToken->load(std::memory_order_acquire))
      {
        result.cancelled = true;
        result.counts.errorMessage =
          QStringLiteral("Directory-issue count refresh was cancelled.");
        return result;
      }
      dedup::DatabaseQueryHelperRequest helperRequest;
      helperRequest.operation = dedup::DatabaseQueryHelperOperation::CountDirectoryIssues;
      helperRequest.databasePath = request.databasePath;
      helperRequest.directoryIssueSessionId = request.sessionId;
      helperRequest.directoryIssueExcludedScopes = request.enabledExcludedScopes;
      helperRequest.directoryIssueIncludeHistory = request.includeHistory;
      const dedup::OperationContext context{
        dedup::diagnostics::createOperationId(QStringLiteral("directory-issue-count")),
        request.dataEpoch,
        cancellationToken};
      const auto helper = runDatabaseQueryHelper(
        std::move(helperRequest), DatabaseReadKind::Other, context, readCoordinator);
      if (helper.cancelled)
      {
        result.cancelled = true;
        result.counts.errorMessage =
          QStringLiteral("Directory-issue count refresh was cancelled.");
        return result;
      }
      if (!helper.success)
      {
        result.counts.errorMessage = helper.errorMessage;
        return result;
      }
      result.counts = helper.directoryIssueCounts;
      if (cancellationToken->load(std::memory_order_acquire))
      {
        result.cancelled = true;
        result.counts.errorMessage =
          QStringLiteral("Directory-issue count refresh was cancelled.");
      }
      return result;
    }));
}

void AppController::onDirectoryIssueCountFinished()
{
  m_directoryIssueCountCancelToken.reset();
  const DirectoryIssueCountLoadResult result = m_directoryIssueCountWatcher.result();
  const auto resumeDeferredScan = qScopeGuard([this]() {
    if (m_scanStartDeferredForDatabaseReader)
    {
      QTimer::singleShot(0, this, &AppController::resumeDeferredScanStartAfterDatabaseReader);
    }
  });
  if (
    result.generation != m_directoryIssueCountGeneration
    || result.sessionId != m_directoryIssueSessionId
    || result.dataEpoch != m_dataEpoch
    || result.scanGeneration != m_scanGeneration
    || result.progressRevision != m_directoryIssueCountProgressRevision)
  {
    if (m_directoryIssueCountRefreshPending)
    {
      QMetaObject::invokeMethod(
        this, [this]() { requestDirectoryIssueCountRefresh(); }, Qt::QueuedConnection);
    }
    return;
  }

  if (result.cancelled)
  {
    if (std::exchange(m_directoryIssueCountRefreshPending, false))
    {
      QMetaObject::invokeMethod(
        this, [this]() { requestDirectoryIssueCountRefresh(); }, Qt::QueuedConnection);
    }
    return;
  }

  if (result.counts.errorMessage.isEmpty())
  {
    const qint64 activeCount = qMax<qint64>(0, result.counts.activeCount);
    const bool historyIncluded = result.counts.historyCountIncluded;
    const qint64 historyCount = qMax<qint64>(0, result.counts.totalHistoryCount);
    const bool changed =
      m_directoryIssueActiveCount != activeCount
      || (historyIncluded && m_directoryIssueHistoryCount != historyCount);
    m_directoryIssueActiveCount = activeCount;
    if (historyIncluded)
    {
      m_directoryIssueHistoryCount = historyCount;
    }
    if (!m_directoryIssuesDialogOpen)
    {
      m_directoryIssueError.clear();
    }
    if (changed || !m_directoryIssuesDialogOpen)
    {
      emit directoryIssuesChanged();
    }
  }
  else if (!m_directoryIssuesDialogOpen)
  {
    // Keep the last known badge count on a transient read failure, but expose
    // the exact error to diagnostics instead of presenting a false zero.
    m_directoryIssueError = result.counts.errorMessage;
    emit directoryIssuesChanged();
  }

  if (std::exchange(m_directoryIssueCountRefreshPending, false))
  {
    QMetaObject::invokeMethod(
      this, [this]() { requestDirectoryIssueCountRefresh(); }, Qt::QueuedConnection);
  }
  if (m_directoryIssuesDialogOpen && m_directoryIssueDialogLoadPending)
  {
    m_directoryIssueDialogLoadPending = false;
    QMetaObject::invokeMethod(
      this,
      [this]() {
        refreshDirectoryIssues(
          static_cast<int>(m_directoryIssuePageRequest.sessionFilter),
          static_cast<int>(m_directoryIssuePageRequest.activityFilter),
          m_directoryIssuePageRequest.searchText,
          m_directoryIssuePageRequest.scopeLocator,
          m_directoryIssuePageRequest.reasonCategory);
      },
      Qt::QueuedConnection);
  }
}

void AppController::startDirectoryIssuesLoad(DirectoryIssuesLoadRequest request)
{
  if (m_scanCacheResetDrainActive || request.databasePath.isEmpty()
      || m_directoryIssuesLoadWatcher.isRunning())
  {
    return;
  }
  if (m_directoryIssueCountWatcher.isRunning())
  {
    if (m_directoryIssuesDialogOpen)
    {
      m_directoryIssueDialogLoadPending = true;
    }
    return;
  }
  m_directoryIssueLoading = true;
  m_directoryIssueError.clear();
  emit directoryIssuesChanged();
  const auto cancellationToken = std::make_shared<std::atomic_bool>(false);
  m_directoryIssuesLoadCancelToken = cancellationToken;
  const std::shared_ptr<DatabaseReadCoordinator> readCoordinator = m_databaseReadCoordinator;
  m_directoryIssuesLoadWatcher.setFuture(
    QtConcurrent::run([request = std::move(request), cancellationToken, readCoordinator]() {
    DirectoryIssuesLoadResult result;
    result.generation = request.generation;
    result.dataEpoch = request.dataEpoch;
    result.retainRows = request.retainRows;
    result.pageStart = request.pageStart;
    if (cancellationToken->load(std::memory_order_acquire))
    {
      result.cancelled = true;
      result.page.errorMessage = QStringLiteral("Directory-issue page load was cancelled.");
      return result;
    }
    dedup::DatabaseQueryHelperRequest helperRequest;
    helperRequest.operation = dedup::DatabaseQueryHelperOperation::LoadDirectoryIssuePage;
    helperRequest.databasePath = request.databasePath;
    helperRequest.directoryIssuePage = request.page;
    const dedup::OperationContext context{
      dedup::diagnostics::createOperationId(QStringLiteral("directory-issue-page")),
      request.dataEpoch,
      cancellationToken};
    const auto helper = runDatabaseQueryHelper(
      std::move(helperRequest), DatabaseReadKind::Other, context, readCoordinator);
    if (helper.cancelled)
    {
      result.cancelled = true;
      result.page.errorMessage = QStringLiteral("Directory-issue page load was cancelled.");
      return result;
    }
    if (!helper.success)
    {
      result.page.errorMessage = helper.errorMessage;
      return result;
    }
    result.page = helper.directoryIssuePage;
    if (cancellationToken->load(std::memory_order_acquire))
    {
      result.cancelled = true;
      result.page.errorMessage = QStringLiteral("Directory-issue page load was cancelled.");
    }
    return result;
  }));
}

void AppController::onDirectoryIssuesLoadFinished()
{
  m_directoryIssuesLoadCancelToken.reset();
  const DirectoryIssuesLoadResult result = m_directoryIssuesLoadWatcher.result();
  const auto resumeDeferredScan = qScopeGuard([this]() {
    if (m_scanStartDeferredForDatabaseReader)
    {
      QTimer::singleShot(0, this, &AppController::resumeDeferredScanStartAfterDatabaseReader);
    }
  });
  if (result.generation != m_directoryIssueLoadGeneration
      || result.dataEpoch != m_dataEpoch)
  {
    if (m_directoryIssueLoading)
    {
      m_directoryIssueLoading = false;
      emit directoryIssuesChanged();
    }
    return;
  }
  m_directoryIssueLoading = false;
  if (result.cancelled)
  {
    if (!m_shuttingDown)
    {
      m_directoryIssueError =
        QStringLiteral("Directory-issue page load was cancelled before completion.");
      emit directoryIssuesChanged();
    }
    return;
  }
  const bool countRefreshPending = std::exchange(m_directoryIssueCountRefreshPending, false);
  m_directoryIssueError = result.page.errorMessage;
  if (m_directoryIssueError.isEmpty())
  {
    m_directoryIssueActiveCount = qMax<qint64>(0, result.page.activeCount);
    m_directoryIssueHistoryCount = qMax<qint64>(0, result.page.totalHistoryCount);
    m_directoryIssueMatchingCount = qMax<qint64>(0, result.page.matchingCount);
    if (result.retainRows && m_directoryIssuesDialogOpen)
    {
      QVector<QVariantMap> rows;
      rows.reserve(result.page.rows.size());
      for (const DatabaseManager::DirectoryIssueRecord& issue : result.page.rows)
      {
        QVariantMap row;
        row.insert(QStringLiteral("id"), issue.id);
        row.insert(QStringLiteral("key"), issue.id);
        row.insert(QStringLiteral("sessionId"), issue.sessionId);
        row.insert(QStringLiteral("scope"), issue.scopeLocator);
        row.insert(QStringLiteral("path"), issue.directoryLocator);
        row.insert(
          QStringLiteral("category"), static_cast<int>(issue.reasonCategory));
        row.insert(
          QStringLiteral("categoryLabel"), directoryIssueCategoryLabel(issue.reasonCategory));
        row.insert(QStringLiteral("reason"), issue.reason);
        row.insert(QStringLiteral("firstSeen"), directoryIssueTimestamp(issue.firstSeenMs));
        row.insert(QStringLiteral("lastSeen"), directoryIssueTimestamp(issue.lastSeenMs));
        row.insert(QStringLiteral("occurrenceCount"), issue.occurrenceCount);
        row.insert(QStringLiteral("failureCode"), issue.failureCode);
        row.insert(QStringLiteral("failureOperation"), issue.failureOperation);
        row.insert(QStringLiteral("nativeErrorDomain"), issue.nativeErrorDomain);
        row.insert(QStringLiteral("nativeError"), issue.nativeError);
        row.insert(QStringLiteral("retryCount"), issue.retryCount);
        row.insert(QStringLiteral("lastRetryMs"), issue.lastRetryMs);
        row.insert(QStringLiteral("lastRetry"), directoryIssueTimestamp(issue.lastRetryMs));
        row.insert(QStringLiteral("resolvedMs"), issue.resolvedMs);
        row.insert(QStringLiteral("failureDetail"), issue.failureDetail);
        row.insert(
          QStringLiteral("resolution"), issue.resolution);
        const bool active =
          issue.resolution == static_cast<int>(dedup::DirectoryIssueResolution::Active);
        const bool historical = issue.sessionId != m_directoryIssueSessionId;
        row.insert(QStringLiteral("historical"), historical);
        // Retry re-probes the folder: an existing one is requeued, a replaced
        // one is re-scanned under its new identity, and a gone one is dropped.
        row.insert(
          QStringLiteral("retryAvailable"),
          !issue.excluded && active && issue.sessionId == m_directoryIssueSessionId
            && (issue.reasonCategory == dedup::DirectoryIssueReasonCategory::SafeReopenFailure
                || issue.reasonCategory == dedup::DirectoryIssueReasonCategory::IdentityChanged));
        row.insert(
          QStringLiteral("restartAvailable"),
          !issue.excluded
            && issue.sessionId == m_directoryIssueSessionId
            && active
            && issue.reasonCategory == dedup::DirectoryIssueReasonCategory::IncompleteTraversal);
        row.insert(QStringLiteral("excluded"), issue.excluded);
        row.insert(QStringLiteral("resolved"), !active);
        row.insert(
          QStringLiteral("resolutionLabel"), active ? QString() : QStringLiteral("Resolved"));
        row.insert(
          QStringLiteral("resolutionTimestamp"),
          !active && issue.resolvedMs > 0 ? directoryIssueTimestamp(issue.resolvedMs) : QString());
        row.insert(
          QStringLiteral("statusLabel"),
          historical
            ? QStringLiteral("Historical")
            : issue.excluded
            ? QStringLiteral("Excluded")
            : (active ? QStringLiteral("Active, blocks the scan from finishing")
                      : QStringLiteral("Resolved")));
        rows.push_back(std::move(row));
      }
      m_directoryIssueModel->setRows(std::move(rows));
      m_directoryIssuePageStart = result.pageStart;
      m_directoryIssueHasMore = result.page.hasMore;
      m_directoryIssueNextLastSeenMs = result.page.nextLastSeenMs;
      m_directoryIssueNextId = result.page.nextId;
    }
  }
  emit directoryIssuesChanged();
  if (m_directoryIssuesDialogOpen && (m_directoryIssueDialogLoadPending || !result.retainRows))
  {
    m_directoryIssueDialogLoadPending = false;
    QMetaObject::invokeMethod(
      this,
      [this]() {
        refreshDirectoryIssues(
          static_cast<int>(m_directoryIssuePageRequest.sessionFilter),
          static_cast<int>(m_directoryIssuePageRequest.activityFilter),
          m_directoryIssuePageRequest.searchText,
          m_directoryIssuePageRequest.scopeLocator,
          m_directoryIssuePageRequest.reasonCategory);
      },
      Qt::QueuedConnection);
  }
  else if (countRefreshPending)
  {
    QMetaObject::invokeMethod(
      this, [this]() { requestDirectoryIssueCountRefresh(); }, Qt::QueuedConnection);
  }
}

void AppController::onDirectoryIssueExclusionPreviewFinished()
{
  m_directoryIssueExclusionPreviewCancelToken.reset();
  const DirectoryIssueExclusionPreviewResult result =
    m_directoryIssueExclusionPreviewWatcher.result();
  const auto resumeDeferredScan = qScopeGuard([this]() {
    if (m_scanStartDeferredForDatabaseReader)
    {
      QTimer::singleShot(0, this, &AppController::resumeDeferredScanStartAfterDatabaseReader);
    }
  });
  if (result.generation != m_directoryIssueExclusionPreviewGeneration
      || result.dataEpoch != m_dataEpoch)
  {
    if (m_directoryIssueExclusionPreviewLoading)
    {
      m_directoryIssueExclusionPreviewLoading = false;
      emit directoryIssueExclusionPreviewChanged();
    }
    return;
  }
  m_directoryIssueExclusionPreviewLoading = false;
  m_pendingDirectoryIssueExclusionId = 0;
  m_pendingDirectoryIssueExclusionPath = result.path;
  m_pendingDirectoryIssueExclusionAnchorScope.clear();
  m_pendingDirectoryIssueExclusionImpact = 0;
  m_pendingDirectoryIssueExclusionLocatorOnly = false;
  m_directoryIssueExclusionPreviewError = result.errorMessage;
  if (result.cancelled)
  {
    m_directoryIssueExclusionPreviewError =
      QStringLiteral("Directory-issue preview was cancelled before it completed.");
    emit directoryIssueExclusionPreviewChanged();
    return;
  }
  if (m_directoryIssueExclusionPreviewError.isEmpty())
  {
    const QString anchor = canonicalScopePath(result.anchorScope);
    const QString path = canonicalScopePath(result.path);
    if (
      anchor.isEmpty() || path.isEmpty()
      || !m_enabledScopes.contains(anchor, Qt::CaseSensitive)
      || !dedup::pathContains(anchor, path) || anchor == path)
    {
      m_directoryIssueExclusionPreviewError = QStringLiteral(
        "The issue is not inside a currently enabled scan location.");
    }
    else
    {
      const dedup::ScopeAuthorizationResult anchorAuthorization = authorizeScopes(
        QVector<dedup::PersistedScope>{
          {dedup::PersistedScopeKind::Included, anchor}},
        m_dataEpoch);
      if (
        !anchorAuthorization.allAuthorized()
        || anchorAuthorization.authorizedScopes().size() != 1)
      {
        m_directoryIssueExclusionPreviewError = QStringLiteral(
          "The containing scan location could not be safely reauthorized.");
      }
      else
      {
        const dedup::ScopeAuthorizationResult targetAuthorization = authorizeScopes(
          QVector<dedup::PersistedScope>{
            {dedup::PersistedScopeKind::Excluded, path}},
          m_dataEpoch);
        if (
          targetAuthorization.allAuthorized()
          && targetAuthorization.authorizedScopes().size() == 1
          && !dedup::authorizedScopePhysicallyContains(
            anchorAuthorization.authorizedScopes().front(),
            targetAuthorization.authorizedScopes().front()))
        {
          m_directoryIssueExclusionPreviewError = QStringLiteral(
            "The directory no longer belongs to its recorded scan location.");
        }
        else
        {
          m_pendingDirectoryIssueExclusionId = result.issueId;
          m_pendingDirectoryIssueExclusionPath = path;
          m_pendingDirectoryIssueExclusionAnchorScope = anchor;
          m_pendingDirectoryIssueExclusionImpact = qMax<qint64>(0, result.impact);
          m_pendingDirectoryIssueExclusionLocatorOnly =
            !targetAuthorization.allAuthorized()
            || targetAuthorization.authorizedScopes().size() != 1;
        }
      }
    }
  }
  emit directoryIssueExclusionPreviewChanged();
  if (m_directoryIssueExclusionPreviewError.isEmpty())
  {
    emit directoryIssueExclusionPreviewReady();
  }
}

void AppController::onDirectoryIssueClearFinished()
{
  m_directoryIssueClearCancelToken.reset();
  const DirectoryIssueClearResult result = m_directoryIssueClearWatcher.result();
  m_directoryIssueClearInProgress = false;
  const auto resumeDeferredScan = qScopeGuard([this]() {
    if (m_scanStartDeferredForDatabaseReader)
    {
      QTimer::singleShot(0, this, &AppController::resumeDeferredScanStartAfterDatabaseReader);
    }
  });
  notifyDirectoryIssueActionsAllowedChanged();
  if (result.dataEpoch != m_dataEpoch)
  {
    return;
  }
  if (result.cancelled)
  {
    if (!m_shuttingDown)
    {
      m_directoryIssueError =
        QStringLiteral("Directory-issue history clear was cancelled before completion.");
      emit directoryIssuesChanged();
    }
    return;
  }
  if (!result.success)
  {
    m_directoryIssueError =
      result.errorMessage.isEmpty() ? QStringLiteral("Failed to clear scan-issue history.")
                                    : result.errorMessage;
    emit directoryIssuesChanged();
    return;
  }
  m_directoryIssueActiveCount = qMax<qint64>(0, result.activeCount);
  m_directoryIssueHistoryCount = qMax<qint64>(0, result.historyCount);
  m_directoryIssueMatchingCount = m_directoryIssueActiveCount;
  m_directoryIssuePageStart = 0;
  m_directoryIssueHasMore = false;
  m_directoryIssueCursorHistory.clear();
  m_directoryIssueModel->clear(true);
  setStatus(QStringLiteral("Old problems cleared. %1 still open.")
              .arg(countPhraseForStatus(m_directoryIssueActiveCount, QStringLiteral("problem"),
                                        QStringLiteral("problems"))));
  emit directoryIssuesChanged();
  if (m_directoryIssuesDialogOpen)
  {
    QMetaObject::invokeMethod(
      this,
      [this]() {
        refreshDirectoryIssues(
          static_cast<int>(DatabaseManager::DirectoryIssueSessionFilter::Current),
          static_cast<int>(DatabaseManager::DirectoryIssueActivityFilter::Active),
          {},
          {},
          -1);
      },
      Qt::QueuedConnection);
  }
}

void AppController::notifyDirectoryIssueActionsAllowedChanged()
{
  emit directoryIssueActionsAllowedChanged();
}

void AppController::setDirectoryIssueSessionId(const qint64 sessionId)
{
  const qint64 boundedSessionId = qMax<qint64>(0, sessionId);
  if (m_directoryIssueSessionId == boundedSessionId)
  {
    return;
  }
  m_directoryIssueSessionId = boundedSessionId;
  m_directoryIssueRecoveryReadySessionId = 0;
  requestDirectoryIssueCountRefresh();
}
