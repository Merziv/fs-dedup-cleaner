#include "AppController.h"

#include "DatabaseQueryHelperClient.h"
#include "DatabaseSchema.h"
#include "DbWriteCoordinator.h"
#include "Diagnostics.h"
#include "PathUtils.h"

#include <QtCore/QDateTime>
#include <QtCore/QScopeGuard>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QPointer>
#include <QtGui/QGuiApplication>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <QtConcurrent/QtConcurrentRun>
#include <algorithm>

namespace
{
void logReconciliation(const QString& operationId, const QString& event,
                       const QString& groupKey, quint64 generation, QJsonObject fields = {})
{
  fields.insert(QStringLiteral("event"), event);
  fields.insert(QStringLiteral("group_key"), groupKey);
  fields.insert(QStringLiteral("generation"), static_cast<qint64>(generation));
  const dedup::diagnostics::OperationScope scope(operationId);
  qCInfo(dedup::diagnostics::database).noquote()
    << QString::fromUtf8(QJsonDocument(fields).toJson(QJsonDocument::Compact));
}
}

bool AppController::groupVerificationInProgress() const
{
  return !m_pendingReconciledMarks.isEmpty();
}

QString AppController::groupVerificationStatus() const
{
  return m_groupVerificationStatus;
}

void AppController::cancelGroupVerification()
{
  if (!groupVerificationInProgress()) return;
  cancelReconciledMarks();
  setStatus(QStringLiteral("Check cancelled. No new files were marked."));
}

void AppController::cancelReconciledMarks(const QString& groupKey, bool selectionOnly)
{
  QSet<QString> cancelledGroups;
  m_pendingReconciledMarks.removeIf([&](const ReconciledMark& request) {
    const bool remove = (groupKey.isEmpty() || request.groupKey == groupKey)
                        && (!selectionOnly || request.kind != ReconciledMarkKind::Group);
    if (remove) cancelledGroups.insert(request.groupKey);
    return remove;
  });
  for (const QString& key : cancelledGroups)
  {
    // A still-pending group-row action owns its pass independently of selection.
    if (std::any_of(m_pendingReconciledMarks.cbegin(), m_pendingReconciledMarks.cend(),
                    [&](const ReconciledMark& request) { return request.groupKey == key; })) continue;
    const auto cursor = m_duplicateReconciliationCursors.value(key);
    logReconciliation(cursor.operationId, QStringLiteral("group_verification_cancelled"), key,
                      cursor.generation);
    m_duplicateReconciliationCursors.remove(key);
    m_duplicateReconciliationQueue.removeAll(key);
    if (m_activeDuplicateReconciliationGroupKey == key && m_duplicateReconciliationCancelToken)
      m_duplicateReconciliationCancelToken->store(true, std::memory_order_release);
    if (m_bulkMarkPendingGroupKey == key)
    {
      ++m_bulkMarkGeneration;
      if (m_bulkMarkCancelToken) m_bulkMarkCancelToken->store(true, std::memory_order_release);
    }
  }
  if (!cancelledGroups.isEmpty())
  {
    m_groupVerificationStatus.clear();
    emit groupVerificationStateChanged();
    notifyCanMoveMarkedToTrashDependencyChanged();
    resumeManualCacheVerificationAfterForeground();
    scheduleBackgroundMaintenance();
  }
}

void AppController::finishReconciledMarks(const QString& groupKey, quint64 generation,
                                         const QString& explanation)
{
  const auto cursor = m_duplicateReconciliationCursors.value(groupKey);
  m_pendingReconciledMarks.removeIf([&](const ReconciledMark& request) {
    return request.groupKey == groupKey && request.generation == generation;
  });
  if (!explanation.isEmpty())
  {
    m_groupVerificationErrors.insert(groupKey, explanation);
    setStatus(explanation);
  }
  logReconciliation(cursor.operationId, QStringLiteral("group_verification_finished"), groupKey,
                    generation, {{QStringLiteral("success"), explanation.isEmpty()}});
  m_groupVerificationStatus.clear();
  emit groupVerificationStateChanged();
  notifyCanMoveMarkedToTrashDependencyChanged();
  resumeManualCacheVerificationAfterForeground();
  scheduleBackgroundMaintenance();
}

void AppController::invalidateReconciledGroupActions(const QString& groupKey)
{
  bool changed = false;
  for (const QString& path : markablePathsForGroup(groupKey))
    changed = removeMarkedForTrashByKey(markKeyForPath(path)) || changed;
  m_fullFilesByGroup.remove(groupKey);
  m_groupPathsByKey.remove(groupKey);
  m_groupMarkStateByKey.remove(groupKey);
  m_recommendedKeepPathByGroupKey.remove(groupKey);
  if (changed)
  {
    notifyMarkedForTrashChanged();
    refreshMarkedStateInSelectedVariants();
    refreshGroupVariantForKey(groupKey);
  }
}

void AppController::initializeDuplicateReconciliation()
{
  m_duplicateReconciliationTimer.setInterval(5000);
  connect(&m_duplicateReconciliationTimer, &QTimer::timeout, this,
          &AppController::scheduleDuplicateReconciliation);
  connect(&m_duplicateReconciliationWatcher,
          &QFutureWatcher<DuplicateReconciliationResult>::finished, this,
          &AppController::onDuplicateReconciliationFinished);
  connect(this, &AppController::selectedGroupChanged, this,
          &AppController::scheduleDuplicateReconciliation);
  connect(this, &AppController::scanningChanged, this, [this]() {
    if (m_scanning) cancelDuplicateReconciliation();
    else scheduleDuplicateReconciliation();
  });
  const auto scopesChanged = [this]() {
    cancelDuplicateReconciliation();
    QTimer::singleShot(0, this, &AppController::scheduleDuplicateReconciliation);
  };
  connect(this, &AppController::enabledScopesChanged, this, scopesChanged);
  connect(this, &AppController::scopesChanged, this, scopesChanged);
  connect(this, &AppController::enabledExcludedScopesChanged, this, scopesChanged);
  if (auto* application = qobject_cast<QGuiApplication*>(QCoreApplication::instance()))
    connect(application, &QGuiApplication::applicationStateChanged, this,
            [this](Qt::ApplicationState) { scheduleDuplicateReconciliation(); });
}

void AppController::cancelDuplicateReconciliation()
{
  cancelReconciledMarks();
  m_duplicateReconciliationTimer.stop();
  if (m_duplicateReconciliationCancelToken)
    m_duplicateReconciliationCancelToken->store(true, std::memory_order_release);
  m_duplicateReconciliationCursors.clear();
  m_duplicateReconciliationQueue.clear();
  m_pendingReconciledMarks.clear();
  m_groupVerificationErrors.clear();
}

void AppController::setVisibleDuplicateGroupKeys(const QStringList& groupKeys, bool visible)
{
  m_duplicateResultsVisible = visible;
  m_visibleDuplicateGroupKeys.clear();
  for (const QString& key : groupKeys)
    if (findGroupByKey(key) && !m_visibleDuplicateGroupKeys.contains(key))
      m_visibleDuplicateGroupKeys.push_back(key);
  scheduleDuplicateReconciliation();
}

void AppController::scheduleDuplicateReconciliation()
{
  if (m_shuttingDown || m_controlledShutdownRequested || m_shutdownIrreversible) return;
  if (m_duplicateReconciliationEpoch != m_dataEpoch)
  {
    cancelDuplicateReconciliation();
    m_duplicateReconciliationEpoch = m_dataEpoch;
  }
  const bool active = QGuiApplication::applicationState() == Qt::ApplicationActive;
  if (!m_duplicateResultsVisible || !active)
  {
    m_duplicateReconciliationTimer.stop();
    return;
  }
  if (!m_duplicateReconciliationTimer.isActive()) m_duplicateReconciliationTimer.start();
  QStringList wanted = m_visibleDuplicateGroupKeys;
  if (!m_selectedGroupKey.isEmpty()) wanted.prepend(m_selectedGroupKey);
  for (const auto& mark : m_pendingReconciledMarks) wanted.prepend(mark.groupKey);
  wanted.removeDuplicates();
  m_duplicateReconciliationQueue.removeIf( [&](const QString& key) {
    return !wanted.contains(key) || !findGroupByKey(key);
  });
  for (auto it = m_duplicateReconciliationCursors.begin();
       it != m_duplicateReconciliationCursors.end();)
  {
    if (!wanted.contains(it.key())) it = m_duplicateReconciliationCursors.erase(it);
    else ++it;
  }
  const qint64 now = QDateTime::currentMSecsSinceEpoch();
  for (const QString& key : wanted)
  {
    if (!findGroupByKey(key)) continue;
    auto& cursor = m_duplicateReconciliationCursors[key];
    const bool pending = std::any_of(m_pendingReconciledMarks.cbegin(), m_pendingReconciledMarks.cend(),
      [&](const ReconciledMark& request) { return request.groupKey == key; });
    // Re-verify a visible group every five minutes, not every pump tick: each
    // page spawns a query helper and writes a checkpoint transaction.
    if (!pending && cursor.completedAtMs != 0 && now - cursor.completedAtMs >= 5 * 60 * 1000)
      cursor = DuplicateReconciliationCursor{};
    if (cursor.generation == 0)
    {
      cursor.generation = ++m_duplicateReconciliationGeneration;
      cursor.operationId = dedup::diagnostics::createOperationId(QStringLiteral("group-reconciliation"));
    }
    if (cursor.scopes.isEmpty()) cursor.scopes = resultScopes();
    if (cursor.completedAtMs == 0 && !m_duplicateReconciliationQueue.contains(key))
      m_duplicateReconciliationQueue.push_back(key);
  }
  // Newly selected work goes first. After that, unfinished background work takes turns every 64
  // rows and doesn't start over at each tick.
  if (m_duplicateReconciliationQueue.contains(m_selectedGroupKey))
  {
    m_duplicateReconciliationQueue.removeAll(m_selectedGroupKey);
    m_duplicateReconciliationQueue.prepend(m_selectedGroupKey);
  }
  dispatchDuplicateReconciliation();
}

bool AppController::deferMarkForReconciliation(const QString& groupKey,
                                              ReconciledMarkKind kind, const QString& path)
{
  if (m_applyingReconciledMark || groupKey.isEmpty() || !findGroupByKey(groupKey)) return false;
  if (m_duplicateReconciliationEpoch != m_dataEpoch)
  {
    // Finish work from the old data epoch before registering this click. Otherwise the next
    // scheduling pass sees the old epoch and cancels the click too.
    cancelDuplicateReconciliation();
    m_duplicateReconciliationEpoch = m_dataEpoch;
  }
  const auto same = [&](const ReconciledMark& request) {
    return request.groupKey == groupKey && request.kind == kind && request.path == path;
  };
  if (std::any_of(m_pendingReconciledMarks.cbegin(), m_pendingReconciledMarks.cend(), same)) return true;
  auto& cursor = m_duplicateReconciliationCursors[groupKey];
  const bool pending = std::any_of(m_pendingReconciledMarks.cbegin(), m_pendingReconciledMarks.cend(),
    [&](const ReconciledMark& request) { return request.groupKey == groupKey; });
  if (!pending)
  {
    // A passive pass cannot authorize a click, including already-visited pages.
    if (m_activeDuplicateReconciliationGroupKey == groupKey && m_duplicateReconciliationCancelToken)
      m_duplicateReconciliationCancelToken->store(true, std::memory_order_release);
    cursor = DuplicateReconciliationCursor{};
    cursor.scopes = resultScopes();
    cursor.foreground = true;
    cursor.generation = ++m_duplicateReconciliationGeneration;
    cursor.operationId = dedup::diagnostics::createOperationId(QStringLiteral("keep-best-verification"));
  }
  // The location rows reload while the group is checked, so look before that.
  const QString markKey = markKeyForPath(path);
  const bool shownByLocation = kind == ReconciledMarkKind::File
    && std::ranges::any_of(m_selectedLocationBuckets, [&](const auto& entry) {
      return std::ranges::any_of(entry.second->loadedFiles, [&](const auto& row) {
        return markKeyForPath(row.file.path) == markKey;
      });
    });
  m_pendingReconciledMarks.push_back({groupKey, path, kind, cursor.generation,
                                     m_selectedGroupSelectionRevision, false,
                                     shownByLocation});
  m_groupVerificationStatus = QStringLiteral("Checking files before marking...");
  setStatus(m_groupVerificationStatus);
  emit groupVerificationStateChanged();
  notifyCanMoveMarkedToTrashDependencyChanged();
  logReconciliation(cursor.operationId, QStringLiteral("group_mark_requested"), groupKey,
                    cursor.generation);
  if (m_backgroundCleanupCancelToken)
  {
    if (m_manualCacheVerification)
    {
      m_manualCacheVerificationResumeAfterForeground = true;
      m_manualCacheVerificationYieldForForeground = true;
    }
    m_backgroundCleanupCancelToken->store(true, std::memory_order_release);
  }
  m_duplicateReconciliationQueue.removeAll(groupKey);
  m_duplicateReconciliationQueue.prepend(groupKey);
  dispatchDuplicateReconciliation();
  return true;
}

void AppController::dispatchDuplicateReconciliation()
{
  if (m_duplicateReconciliationCompletionPending || m_duplicateReconciliationQueue.isEmpty()
      || !m_duplicateResultsVisible
      || QGuiApplication::applicationState() != Qt::ApplicationActive
      || m_shuttingDown || m_controlledShutdownRequested || !m_databaseReady
      || m_scanning || m_scanFinishing || m_scanStartRequestPending
      || m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending
      || m_scanIndexResetInProgress || m_scanIndexResetRequired || m_scanCacheResetRequested
      || m_partialPersistenceInProgress || m_trashOperationInProgress || m_trashRecoveryInProgress
      || databaseStorageOperationInProgress() || storageMaintenanceInProgress()
      // Keep the relocation decision clickable after the candidate is validated. A new reader could
      // disable its button between press and release.
      || m_databaseCandidateWatcher.isRunning() || !m_candidateDatabasePath.isEmpty()
      || m_excludedScopePruneWatcher.isRunning()
      || m_excludedWorkRepairWatcher.isRunning()
      || m_backgroundCleanupWatcher.isRunning() || m_backgroundCleanupInProgress
      || m_manualCacheVerificationRunWatcher.isRunning()
      || m_selectedGroupDetailsLoading || m_selectedFilesLoadCompletionPending
      || m_duplicateGroupsLoadWatcher.isRunning() || m_duplicateGroupsLoadCompletionPending
      || m_bulkMarkWatcher.isRunning() || bulkMarkInProgress()
      || !m_dbWriteCoordinator || !m_dbWriteCoordinator->ready()) return;
  if (!m_pendingReconciledMarks.isEmpty())
  {
    const QString priority = m_pendingReconciledMarks.first().groupKey;
    if (m_duplicateReconciliationQueue.contains(priority))
    {
      m_duplicateReconciliationQueue.removeAll(priority);
      m_duplicateReconciliationQueue.prepend(priority);
    }
  }
  const QString key = m_duplicateReconciliationQueue.takeFirst();
  const auto* group = findGroupByKey(key);
  auto cursor = m_duplicateReconciliationCursors.find(key);
  if (!group || cursor == m_duplicateReconciliationCursors.end()) return;
  if (cursor->scopeIndex >= cursor->scopes.size())
  {
    cursor->completedAtMs = QDateTime::currentMSecsSinceEpoch();
    applyReconciledMarks();
    QTimer::singleShot(0, this, &AppController::dispatchDuplicateReconciliation);
    return;
  }
  dedup::DatabaseQueryHelperRequest request;
  request.operation = dedup::DatabaseQueryHelperOperation::VerifyDuplicateGroupPage;
  request.recheckChangedContent = cursor->foreground;
  request.verificationGeneration = cursor->generation;
  request.databasePath = m_database.databasePath();
  request.group = *group;
  request.discoverGroupScopes = !cursor->scopeDiscoveryRequested;
  if (request.discoverGroupScopes) request.scopes = cursor->scopes;
  cursor->scopeDiscoveryRequested = true;
  request.cacheScope = cursor->scopes.at(cursor->scopeIndex);
  request.cacheScopePathKey = dedup::binaryPathKeyForDatabase(QStringView(request.cacheScope))
                                .value_or(QByteArray{});
  request.cacheCursorPathKey = cursor->pathKey;
  request.cacheCursorRowId = cursor->fileId;
  request.excludedScopes = m_enabledExcludedScopes;
  // All enabled skipped folders, on purpose. Do not narrow this to
  // activeLocatorOnlyExcludedScopes(): the helper has no identity check, so
  // dialog-added folders would lose their only match. Never the nested scan
  // locations appended to excludedScopes below.
  request.lexicalExcludedScopes = m_enabledExcludedScopes;
  // With overlapping scopes, the more specific root owns its files, so each is handled once.
  // Exclusions and authorization use the usual path-key rules.
  for (const QString& scope : cursor->scopes)
    if (scope != request.cacheScope
        && dedup::normalizePathForCompare(scope).startsWith(
             dedup::normalizePathForCompare(request.cacheScope) + QLatin1Char('/')))
      request.excludedScopes.push_back(scope);
  request.operationId = cursor->operationId;
  request.dataEpoch = m_dataEpoch;
  auto token = std::make_shared<std::atomic_bool>(false);
  m_duplicateReconciliationCancelToken = token;
  m_duplicateReconciliationCompletionPending = true;
  m_activeDuplicateReconciliationGroupKey = key;
  m_activeDuplicateReconciliationForeground = cursor->foreground;
  const quint64 generation = cursor->generation;
  const QPointer<AppController> controller(this);
  const auto reads = m_databaseReadCoordinator;
  const auto writes = m_dbWriteCoordinator;
  m_duplicateReconciliationWatcher.setFuture(QtConcurrent::run(
    [request = std::move(request), token, reads, writes, generation, controller]() {
      DuplicateReconciliationResult result;
      result.groupKey = request.group.key;
      result.databasePath = request.databasePath;
      result.dataEpoch = request.dataEpoch;
      result.generation = generation;
      result.foreground = request.recheckChangedContent;
      result.operationId = request.operationId;
      auto lease = reads->tryAcquire(DatabaseReadKind::Other, request.operationId,
                                    static_cast<qint64>(request.dataEpoch), [token]() {
        token->store(true, std::memory_order_release);
      });
      if (!lease) { result.cancelled = true; return result; }
      dedup::DatabaseQueryHelperClient::Options options;
      options.wallTimeoutMs = request.recheckChangedContent
        ? dedup::kDatabaseQueryHelperWallTimeoutMs : 2500;
      const auto progress = [controller, key = request.group.key, generation,
                             foreground = request.recheckChangedContent](
                             const dedup::DatabaseQueryHelperEvent& event) {
        if (!foreground || event.stage.isEmpty() || !controller) return;
        QMetaObject::invokeMethod(controller, [controller, key, generation, stage = event.stage]() {
          if (!controller || controller->m_shuttingDown) return;
          const auto cursor = controller->m_duplicateReconciliationCursors.constFind(key);
          if (cursor == controller->m_duplicateReconciliationCursors.cend()
              || cursor->generation != generation || !controller->groupVerificationInProgress()) return;
          controller->m_groupVerificationStatus = stage;
          controller->setStatus(stage);
          emit controller->groupVerificationStateChanged();
        }, Qt::QueuedConnection);
      };
      const auto verified = dedup::DatabaseQueryHelperClient(options).run(
        request, token.get(), progress, [&lease](qint64 pid) { (void)lease->updateProcessIdentity(pid); });
      lease->release();
      // The helper never got its slot before the time ran out. That is a scheduling miss, so
      // requeue and keep the marks.
      const bool neverAdmitted = verified.helperProcessId == 0
        && verified.errorCode == dedup::DatabaseQueryHelperClient::ErrorCode::TimedOut;
      if (token->load(std::memory_order_acquire) || verified.cancelled || neverAdmitted)
      { result.cancelled = true; return result; }
      if (!verified.success) { result.error = verified.errorMessage; return result; }
      result.scopeDiscoveryComplete = verified.groupScopeDiscoveryComplete;
      result.memberScopes = verified.groupMemberScopes;
      result.cleanup = verified.cacheCleanup;
      for (const auto& seed : result.cleanup.sweepSeeds)
        if (!seed.authorized) { result.unavailable = true; result.error = seed.lastError; }
      if (result.cleanup.unresolvedPaths > 0) result.unavailable = true;
      if (!result.cleanup.deferredPathKeys.isEmpty()) result.unavailable = true;
      if (result.unavailable && result.error.isEmpty()) result.error = result.cleanup.deferredReason;
      // Group cursors are temporary. Never let them overwrite the automatic sweep, a paused manual
      // run or their coverage counters.
      result.cleanup.sweepSeeds.clear();
      result.cleanup.sweepProgress.clear();
      if (result.cleanup.checkedPaths == 0 || result.cancelled) return result;
      try
      {
        const auto committed = writes->execute([cleanup = result.cleanup, token](QSqlDatabase& db) {
          DatabaseManager::CacheCleanupResult publication;
          QString error;
          if (!DatabaseManager::applyCacheValidationResultToDatabase(
                db, cleanup, &error, token.get(), &publication))
            throw std::runtime_error(error.toStdString());
          DuplicateReconciliationResult committed;
          committed.cleanup = std::move(publication);
          for (const auto& impact : committed.cleanup.affectedDuplicateGroups)
          {
            if (impact.occurrencesAfter >= 2) continue;
            // The remaining copy can no longer be recycled. Read its cached path on the writer
            // thread, including rows the UI hasn't cached.
            QSqlQuery remaining(db);
            QString groupIndexError;
            const QString groupIndex = dedup::activePublicationIndexName(
              db, QStringLiteral("idx_files_group_active"), &groupIndexError);
            const bool prepared = !groupIndex.isEmpty() && remaining.prepare(QStringLiteral(
              "SELECT dir.dir_path || files.leaf_name FROM files INDEXED BY %1 "
              "JOIN file_directories AS dir ON dir.dir_id=files.dir_id "
              "WHERE typeof(files.hash)='blob' AND length(files.hash)=32 AND files.hash=? "
              "AND files.size_bytes=? AND files.media_type=? "
              "AND files.width=? AND files.height=?").arg(groupIndex));
            remaining.addBindValue(QByteArray::fromHex(impact.hashHex.toLatin1()));
            remaining.addBindValue(impact.sizeBytes);
            remaining.addBindValue(impact.mediaType);
            remaining.addBindValue(impact.width);
            remaining.addBindValue(impact.height);
            if (prepared && remaining.exec())
            {
              while (remaining.next()) committed.obsoleteMarkPaths.push_back(remaining.value(0).toString());
            }
            else
            {
              // The mark on the last copy stays; TrashService still refuses to move it (no peer).
              qCWarning(dedup::diagnostics::database).noquote()
                << "Obsolete-mark lookup failed:" << remaining.lastError().text();
            }
          }
          return committed;
        }, token);
        result.cleanup.affectedPathKeys = committed.cleanup.affectedPathKeys;
        result.cleanup.affectedDuplicateGroupKeys = committed.cleanup.affectedDuplicateGroupKeys;
        result.cleanup.affectedDuplicateGroups = committed.cleanup.affectedDuplicateGroups;
        result.cleanup.duplicateGroupCountDelta = committed.cleanup.duplicateGroupCountDelta;
        result.obsoleteMarkPaths = committed.obsoleteMarkPaths;
      }
      catch (const DbWriteCoordinator::Cancelled&) { result.cancelled = true; }
      catch (const std::exception& error) { result.error = QString::fromUtf8(error.what()); }
      return result;
    }));
}

void AppController::onDuplicateReconciliationFinished()
{
  const GuiHandlerTimer guiHandlerTimer("onDuplicateReconciliationFinished");
  const auto result = m_duplicateReconciliationWatcher.result();
  m_duplicateReconciliationCompletionPending = false;
  m_duplicateReconciliationCancelToken.reset();
  m_activeDuplicateReconciliationGroupKey.clear();
  m_activeDuplicateReconciliationForeground = false;
  const auto resumeDeferredScan = qScopeGuard([this]() {
    if (m_scanStartDeferredForDatabaseReader)
    {
      QTimer::singleShot(0, this, &AppController::resumeDeferredScanStartAfterDatabaseReader);
    }
  });
  // Idle maintenance that ran into this page was left queued without a timer. Start it again, or
  // checks of visible rows would starve cleanup.
  if (m_pendingBackgroundMaintenance) scheduleBackgroundMaintenance();
  if (m_shuttingDown || result.dataEpoch != m_dataEpoch
      || result.databasePath != m_database.databasePath()) return;
  logReconciliation(result.operationId, QStringLiteral("group_verification_page_finished"),
    result.groupKey, result.generation,
    {{QStringLiteral("foreground"), result.foreground},
     {QStringLiteral("cancelled"), result.cancelled},
     {QStringLiteral("failed"), !result.error.isEmpty()},
     {QStringLiteral("checked"), result.cleanup.checkedPaths},
     {QStringLiteral("content_rechecks"), result.cleanup.contentRechecks.size()},
     {QStringLiteral("deferred"), result.cleanup.deferredPathKeys.size()},
     {QStringLiteral("missing"), result.cleanup.stalePathKeys.size()},
     {QStringLiteral("excluded"), result.cleanup.excludedPathKeys.size()},
     {QStringLiteral("changed"), result.cleanup.changedPathKeys.size()}});

  // A committed page counts even if its request was cancelled after the commit. Only a matching
  // generation may advance a pass.
  if (!result.cancelled && (result.error.isEmpty() || result.unavailable))
  {
    bool marksChanged = false;
    for (const QString& path : result.obsoleteMarkPaths)
      marksChanged = removeMarkedForTrashByKey(markKeyForPath(path)) || marksChanged;
    if (marksChanged)
    {
      notifyMarkedForTrashChanged();
      refreshMarkedStateInSelectedVariants();
    }
    if (!result.cleanup.affectedDuplicateGroupKeys.isEmpty())
      invalidateGroupsSummaryForGroups(result.cleanup.affectedDuplicateGroupKeys);
    applyCacheValidationGroupChanges(result.cleanup, true);
    reloadGroupsForPendingSummaryPatches();
  }
  auto cursor = m_duplicateReconciliationCursors.find(result.groupKey);
  if (cursor == m_duplicateReconciliationCursors.end() || cursor->generation != result.generation)
  {
    QTimer::singleShot(0, this, &AppController::dispatchDuplicateReconciliation);
    return;
  }
  if (result.cancelled)
  {
    if (result.foreground)
    {
      cursor->blocked = true;
      cursor->completedAtMs = QDateTime::currentMSecsSinceEpoch();
      finishReconciledMarks(result.groupKey, result.generation,
        QStringLiteral("Check interrupted. No files were marked. Try Keep best again."));
    }
    else m_duplicateReconciliationQueue.push_back(result.groupKey);
    QTimer::singleShot(100, this, &AppController::dispatchDuplicateReconciliation);
    return;
  }
  if (result.error.isEmpty() || result.unavailable)
  {
    if (result.scopeDiscoveryComplete)
    {
      cursor->scopeDiscoveryComplete = true;
      cursor->memberScopes = result.memberScopes;
    }
    cursor->changedFilesRemoved += result.cleanup.changedPathKeys.size();
    cursor->missingFilesRemoved += result.cleanup.stalePathKeys.size();
    cursor->excludedFilesRemoved += result.cleanup.excludedPathKeys.size();
  }
  if (result.unavailable || !result.error.isEmpty())
  {
    cursor->blocked = true;
    cursor->blockedReason = result.error.isEmpty()
      ? QStringLiteral("Some files need checking. Try Keep best again.") : result.error;
    m_groupVerificationErrors.insert(result.groupKey, cursor->blockedReason);
    invalidateReconciledGroupActions(result.groupKey);
    if (!result.error.isEmpty())
    {
      logReconciliation(cursor->operationId, QStringLiteral("group_verification_blocked"),
        result.groupKey, result.generation,
        QJsonObject{{QStringLiteral("error"), result.error}});
    }
    if (result.foreground)
    {
      cursor->completedAtMs = QDateTime::currentMSecsSinceEpoch();
      finishReconciledMarks(result.groupKey, result.generation,
        QStringLiteral("Couldn't check this group. No files were marked. Try Keep best again."));
      QTimer::singleShot(100, this, &AppController::dispatchDuplicateReconciliation);
      return;
    }
    if (result.groupKey == m_selectedGroupKey)
      setStatus(QStringLiteral("This group needs checking. Use Keep best to check it again."));
  }
  if (!result.error.isEmpty() || !result.cleanup.moreRemaining)
  {
    ++cursor->scopeIndex;
    cursor->pathKey.clear();
    cursor->fileId = 0;
  }
  else
  {
    cursor->pathKey = result.cleanup.resumeAfterPathKeyBlob;
    cursor->fileId = result.cleanup.resumeAfterRowId;
  }
  while (cursor->scopeDiscoveryComplete && cursor->scopeIndex < cursor->scopes.size()
         && !cursor->memberScopes.contains(cursor->scopes.at(cursor->scopeIndex)))
  {
    ++cursor->scopeIndex;
    cursor->pathKey.clear();
    cursor->fileId = 0;
  }
  if (cursor->scopeIndex >= cursor->scopes.size())
  {
    cursor->completedAtMs = QDateTime::currentMSecsSinceEpoch();
    if (cursor->foreground && !cursor->blocked)
    {
      m_groupVerificationErrors.remove(result.groupKey);
      // The visible rows are for display only. Marking has to read the committed group again and
      // may not use an action cache from before verification.
      m_fullFilesByGroup.remove(result.groupKey);
      m_groupPathsByKey.remove(result.groupKey);
      m_recommendedKeepPathByGroupKey.remove(result.groupKey);
    }
  }
  else if (findGroupByKey(result.groupKey))
    m_duplicateReconciliationQueue.push_back(result.groupKey);
  applyReconciledMarks();
  QTimer::singleShot(100, this, &AppController::dispatchDuplicateReconciliation);
}

void AppController::applyReconciledMarks()
{
  if (m_pendingReconciledMarks.isEmpty()) return;
  for (qsizetype index = 0; index < m_pendingReconciledMarks.size();)
  {
    const auto request = m_pendingReconciledMarks.at(index);
    auto cursor = m_duplicateReconciliationCursors.find(request.groupKey);
    if (request.kind != ReconciledMarkKind::Group
        && (request.selectionRevision != m_selectedGroupSelectionRevision
            || request.groupKey != m_selectedGroupKey))
    {
      cancelReconciledMarks(request.groupKey, true);
      index = 0;
      continue;
    }
    const auto* group = findGroupByKey(request.groupKey);
    if (!group)
    {
      finishReconciledMarks(request.groupKey, request.generation,
        QStringLiteral("This group no longer has duplicates. Nothing was marked."));
      index = 0;
      continue;
    }
    if (cursor == m_duplicateReconciliationCursors.end() || cursor->generation != request.generation)
    {
      finishReconciledMarks(request.groupKey, request.generation,
        QStringLiteral("The group changed while checking. Try Keep best again."));
      index = 0;
      continue;
    }
    if (cursor->completedAtMs == 0) { ++index; continue; }
    if (!cursor->foreground || cursor->blocked)
    {
      finishReconciledMarks(request.groupKey, request.generation,
        QStringLiteral("Couldn't check this group. Try Keep best again."));
      index = 0;
      continue;
    }
    if (request.groupKey == m_selectedGroupKey && !cursor->refreshRequested)
    {
      cursor->refreshRequested = true;
      requestSelectedFilesLoadFromDatabase(*group, true);
      cursor->refreshLoadGeneration = m_selectedFilesLoadGeneration;
      return;
    }
    if (request.groupKey == m_selectedGroupKey && !cursor->refreshComplete) return;
    if (!computeCanEditTrashMarks() || m_selectedFilesLoadCompletionPending
        || m_bulkMarkWatcher.isRunning() || bulkMarkInProgress())
    {
      QTimer::singleShot(100, this, &AppController::applyReconciledMarks);
      return;
    }
    if (request.bulkStarted) { ++index; continue; }
    m_applyingReconciledMark = true;
    const auto reset = qScopeGuard([this]() { m_applyingReconciledMark = false; });
    if (request.kind == ReconciledMarkKind::File)
    {
      const auto files = selectedGroupFilesFromCache();
      const bool present = request.shownByLocation
        || std::any_of(files.cbegin(), files.cend(), [&](const dedup::DuplicateFile& file) {
          return markKeyForPath(file.path) == markKeyForPath(request.path);
        });
      if (present) setFileMarkedForTrash(request.path, true);
      m_pendingReconciledMarks.removeAt(index);
      if (!present)
        setStatus(QStringLiteral("That file is no longer a duplicate. Nothing was marked."));
      emit groupVerificationStateChanged();
      notifyCanMoveMarkedToTrashDependencyChanged();
      continue;
    }
    m_pendingReconciledMarks[index].bulkStarted = true;
    requestBulkMarkLoad(*group, BulkMarkMode::AutoKeepOldest, true);
    if (!bulkMarkInProgress())
      finishReconciledMarks(request.groupKey, request.generation,
        QStringLiteral("Marking could not start. Retry Keep best."));
    return;
  }
  if (m_pendingReconciledMarks.isEmpty())
  {
    m_groupVerificationStatus.clear();
    emit groupVerificationStateChanged();
    resumeManualCacheVerificationAfterForeground();
    scheduleBackgroundMaintenance();
  }
}
