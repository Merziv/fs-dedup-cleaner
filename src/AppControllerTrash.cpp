#include "AppController.h"
#include "AppControllerInternal.h"

#include "AppVariantListModel.h"
#include "BoundedTrashCapability.h"
#include "DatabaseQueryHelperClient.h"
#include "DbWriteCoordinator.h"
#include "Diagnostics.h"
#include "DuplicateQueryService.h"
#include "DuplicateSelection.h"
#include "PathUtils.h"
#include "ResourceGovernor.h"

#include <QtConcurrent/QtConcurrent>
#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonObject>
#include <QtCore/QMetaObject>
#include <QtCore/QPointer>
#include <QtCore/QScopeGuard>
#include <QtCore/QSettings>
#include <QtCore/QThread>
#include <QtCore/QUuid>
#include <QtCore/QVariantMap>
#include <algorithm>
#include <limits>
#include <utility>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using app_controller_internal::kMaxVisibleFilesPerGroup;
using app_controller_internal::loadFilesWithDatabaseQueryHelper;
using app_controller_internal::logDuplicateGroupsDiagnostic;
using app_controller_internal::clearContainer;
using app_controller_internal::pruneGroupCacheToActiveSelection;
using app_controller_internal::fileNameFromPath;
using app_controller_internal::parentPathFromPath;
using app_controller_internal::boundedIntFromSize;
using app_controller_internal::countPhraseForStatus;

namespace {

constexpr int kMaxBulkMarkFilesPerGroup = 10000;

constexpr int kMaxBulkMarkProbeFiles = kMaxBulkMarkFilesPerGroup + 1;

#ifdef Q_OS_WIN
bool processIsElevated()
{
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
  {
    return true;
  }

  TOKEN_ELEVATION elevation{};
  DWORD returnedBytes = 0;
  const BOOL queried =
    GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &returnedBytes);
  CloseHandle(token);
  return queried == FALSE || elevation.TokenIsElevated != 0;
}
#else
bool processIsElevated()
{
  return false;
}
#endif

// Bounded capability probe; nullopt when it did not complete. The native classifier answers per
// drive letter (GetDriveTypeW on the root), so a completed answer serves the rest of a bulk call.
// Unparseable and UNC locators, and an injected resolver, are probed per path as before.
std::optional<dedup::TrashCapability> boundedTrashCapability(
  const QString& path,
  const dedup::TrashCapabilityResolver& resolver,
  QHash<QString, dedup::TrashCapability>* memo)
{
  const auto probe = [&]() -> std::optional<dedup::TrashCapability> {
    const dedup::BoundedTrashCapabilityResult capability =
      dedup::boundedTrashCapabilityForLocator(path, resolver);
    return capability.completed() ? std::optional(capability.capability) : std::nullopt;
  };
  if (memo == nullptr || resolver)
  {
    return probe();
  }
  const auto locator = dedup::parseWindowsAbsoluteLocator(QStringView(path));
  if (!locator || locator->isNetwork())
  {
    return probe();
  }
  const QString drive = locator->lexical().left(2);
  if (const auto cached = memo->constFind(drive); cached != memo->cend())
  {
    return *cached;
  }
  const std::optional<dedup::TrashCapability> probed = probe();
  if (probed.has_value())
  {
    memo->insert(drive, *probed);
  }
  return probed;
}

}  // namespace

bool AppController::canEditTrashMarks() const
{
  return computeCanEditTrashMarks();
}

QString AppController::trashActionBlockReason() const
{
  if (m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending)
  {
    return QStringLiteral(
      "Recycle actions are temporarily disabled while the confirmed scan-cache reset is "
      "finishing.");
  }
  if (m_scanIndexResetRequired || m_scanIndexResetInProgress)
  {
    return QStringLiteral(
      "Recycle actions are disabled until the required one-time scan-cache reset is confirmed.");
  }
  if (storageMaintenanceInProgress())
  {
    return QStringLiteral(
      "Recycle actions are temporarily disabled while storage maintenance is running.");
  }
  if (m_trashRecoveryInProgress)
  {
    return QStringLiteral(
      "Recycle recovery is still running. Marking and moving files are temporarily disabled.");
  }
  if (!m_trashRecoveryHealthy)
  {
    return QStringLiteral(
      "You can mark files, but moving them is blocked by unresolved historical Recycle Bin "
      "records. Review and acknowledge them to continue cleanup.");
  }
  if (!m_scopeAuthorizationHealthy)
  {
    if (m_quarantinedScopes.size() == 1)
    {
      return QStringLiteral(
               "You can mark eligible files, but moving them is blocked until configured location "
               "or exclusion %1 can be safely authorized.")
        .arg(m_quarantinedScopes.constFirst());
    }
    if (m_quarantinedScopes.size() > 1)
    {
      return QStringLiteral(
               "You can mark eligible files, but moving them is blocked until %1 configured "
               "locations or exclusions (including %2) can be safely authorized.")
        .arg(m_quarantinedScopes.size())
        .arg(m_quarantinedScopes.constFirst());
    }
    return QStringLiteral(
      "You can mark eligible files, but moving them is blocked until every configured location "
      "and exclusion can be safely authorized.");
  }
  if (processElevatedForTrash())
  {
    return QStringLiteral(
      "You can mark eligible files, but moving them is blocked while the app is running "
      "elevated. Restart it normally to use the Recycle Bin.");
  }
  return {};
}

qint64 AppController::unresolvedTrashHistoryCount() const
{
  return m_unresolvedTrashHistoryCount;
}

bool AppController::canAcknowledgeUnresolvedTrashHistory() const
{
  return m_databaseReady && !m_databaseInitializing && !m_trashRecoveryHealthy
         && m_unresolvedTrashHistoryCount > 0 && !m_scanning && !m_scanFinishing
         && !m_partialPersistenceInProgress && !m_trashOperationInProgress
         && !m_trashRecoveryInProgress && !m_scanIndexResetInProgress
         && !storageMaintenanceInProgress() && !m_scanCacheResetDrainActive
         && !m_scanCacheResetReinitializationPending;
}

bool AppController::trashHistoryAcknowledgementInProgress() const
{
  return m_trashHistoryAcknowledgementInProgress;
}

int AppController::markedForTrashCount() const
{
  return boundedIntFromSize(m_markedForTrash.size());
}

qint64 AppController::markedForTrashBytes() const
{
  qint64 totalBytes = 0;
  constexpr qint64 maximum = std::numeric_limits<qint64>::max();
  for (auto iterator = m_markedForTrash.cbegin(); iterator != m_markedForTrash.cend(); ++iterator)
  {
    const auto size = m_markedForTrashBytesByKey.constFind(iterator.key());
    if (size == m_markedForTrashBytesByKey.cend() || size.value() <= 0)
    {
      continue;
    }
    if (totalBytes > maximum - size.value())
    {
      return maximum;
    }
    totalBytes += size.value();
  }
  return totalBytes;
}

bool AppController::bulkMarkInProgress() const
{
  return !m_bulkMarkPendingGroupKey.isEmpty();
}

QString AppController::bulkMarkPendingGroupKey() const
{
  return m_bulkMarkPendingGroupKey;
}

bool AppController::canMoveMarkedToTrash() const
{
  return m_canMoveMarkedToTrash;
}

bool AppController::computeCanMoveMarkedToTrash() const
{
  const bool scanStartPreparationPending =
    m_scanStartRequestPending || m_scanStartPendingAfterCleanup
    || (m_scanStartPhase != ScanStartPhase::Idle
        && m_scanStartPhase != ScanStartPhase::Blocked);
  if (
    !m_databaseReady || !m_resultsReadyForTrash || m_scanPhase != ScanPhase::Idle
    || m_scanning || m_scanFinishing || m_partialPersistenceInProgress
    || scanStartPreparationPending || groupVerificationInProgress()
    || !m_durableScanRecoveryHealthy || m_markedForTrash.isEmpty() || processElevatedForTrash()
    || !m_trashRecoveryHealthy || !m_scopeAuthorizationHealthy || m_trashOperationInProgress
    || m_trashRecoveryInProgress || storageMaintenanceInProgress()
    || m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending)
  {
    return false;
  }
  // Every mark passed canTrashPath on admission, moveMarkedToTrash re-probes
  // each mark at click time and TrashService repeats the full preflight, so
  // probing all marks here (one thread spawn each, per notify) only froze the GUI.
  return true;
}

bool AppController::trashOperationInProgress() const
{
  return m_trashOperationInProgress;
}

double AppController::trashMoveProgress() const
{
  return m_trashMoveProgress;
}

int AppController::trashMoveProcessed() const
{
  return m_trashMoveProcessed;
}

int AppController::trashMoveTotal() const
{
  return m_trashMoveTotal;
}

QString AppController::trashMoveStage() const
{
  return m_trashMoveStage;
}

bool AppController::trashMoveCancellationRequested() const
{
  return m_trashMoveCancellationRequested;
}

bool AppController::recycleCompletionSoundEnabled() const
{
  return m_recycleCompletionSoundEnabled;
}

void AppController::setRecycleCompletionSoundEnabled(const bool enabled)
{
  if (m_recycleCompletionSoundEnabled == enabled)
  {
    return;
  }
  m_recycleCompletionSoundEnabled = enabled;
  QSettings().setValue(QStringLiteral("Notifications/RecycleCompletionSound"), enabled);
  emit recycleCompletionSoundEnabledChanged();
}

void AppController::setFileMarkedForTrash(const QString& path, bool marked)
{
  const GuiHandlerTimer guiHandlerTimer("setFileMarkedForTrash");
  if (m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending)
  {
    setStatus(trashActionBlockReason());
    return;
  }
  if (!computeCanEditTrashMarks())
  {
    setStatus(QStringLiteral("Wait for results to finish loading."));
    return;
  }
  if (m_trashOperationInProgress)
  {
    setStatus(QStringLiteral("Wait for the Recycle Bin move to finish."));
    return;
  }
  if (path.isEmpty())
  {
    return;
  }
  if (m_scanning)
  {
    setStatus(QStringLiteral("Finish or cancel the scan before marking files."));
    return;
  }

  const QString markKey = markKeyForPath(path);
  if (markKey.isEmpty())
  {
    return;
  }

  if (!marked)
  {
    cancelReconciledMarks(m_selectedGroupKey);
  }
  // Marking is an explicit preparation for recycling and remains available
  // while scope health is stale. Let it recover a reconnected scope without
  // making regular scan completion reopen excluded folders.
  if (marked && !m_scopeAuthorizationHealthy)
  {
    refreshScopeAuthorizationHealth();
  }
  if (marked && deferMarkForReconciliation(m_selectedGroupKey, ReconciledMarkKind::File, path))
    return;
  const bool alreadyMarked = m_markedForTrash.contains(markKey);
  if (marked)
  {
    if (!canTrashPath(path))
    {
      setStatus(QStringLiteral("This file can't be safely moved to the Recycle Bin right now."));
      return;
    }
    // Normal UI marking always originates from a loaded selected-file row.
    // Keep the invokable's historical path-only behavior for internal callers,
    // while treating absent metadata as a zero-byte estimate until the mark is
    // refreshed from a loaded row.
    const qint64 sizeBytes = cachedFileSizeForMark(path).value_or(0);
    if (!upsertMarkedForTrash(path, sizeBytes))
    {
      return;
    }
    if (!alreadyMarked)
    {
      adjustSelectedLocationMarkedCount(path, 1);
    }
  }
  else
  {
    if (!alreadyMarked || !removeMarkedForTrashByKey(markKey))
    {
      return;
    }
    adjustSelectedLocationMarkedCount(path, -1);
  }

  notifyMarkedForTrashChanged();
  refreshMarkedStateInSelectedVariants();
  if (!m_selectedGroupKey.isEmpty())
  {
    refreshMarkedStateForGroup(m_selectedGroupKey);
    refreshGroupVariantForKey(m_selectedGroupKey);
  }
}

void AppController::setGroupMarkedForTrash(const QString& groupKey, bool marked)
{
  if (m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending)
  {
    setStatus(trashActionBlockReason());
    return;
  }
  if (!computeCanEditTrashMarks())
  {
    setStatus(QStringLiteral("Wait for results to finish loading."));
    return;
  }
  if (m_trashOperationInProgress)
  {
    setStatus(QStringLiteral("Wait for the Recycle Bin move to finish."));
    return;
  }
  if (m_scanning)
  {
    setStatus(QStringLiteral("Finish or cancel the scan before marking files."));
    return;
  }
  if (groupKey.isEmpty())
  {
    return;
  }

  const dedup::DuplicateGroup* group = findGroupByKey(groupKey);
  if (group == nullptr)
  {
    setStatus(QStringLiteral("That duplicate group is no longer available."));
    return;
  }
  if (!marked) cancelReconciledMarks(groupKey);
  if (marked && deferMarkForReconciliation(groupKey, ReconciledMarkKind::Group))
    return;
  if (marked)
  {
    requestBulkMarkLoad(*group, BulkMarkMode::AutoKeepOldest, true);
    return;
  }
  if (!m_scanning)
  {
    requestBulkMarkLoad(*group, BulkMarkMode::SetGroupMarked, marked);
    return;
  }

  const QStringList groupPaths = loadGroupPathsByKey(groupKey);
  if (groupPaths.isEmpty())
  {
    if (m_selectedGroupKey != groupKey)
    {
      selectGroup(groupKey);
    }
    setStatus(QStringLiteral("Loading files. Try again when the list appears."));
    return;
  }
  if (groupPaths.size() < 2)
  {
    setStatus(QStringLiteral("This group has fewer than 2 files. Nothing to mark."));
    return;
  }
  if (group != nullptr && groupPaths.size() < group->occurrences)
  {
    if (!m_scanning && groupPaths.size() < qMin(group->occurrences, kMaxVisibleFilesPerGroup))
    {
      requestSelectedFilesLoadFromDatabase(*group);
      setStatus(QStringLiteral("Refreshing files. Try again when the list appears."));
    }
    else
    {
      setStatus(QStringLiteral("This group is too large to mark at once. Mark files in the list."));
    }
    return;
  }

  int changed = 0;
  for (const QString& path : groupPaths)
  {
    const QString markKey = markKeyForPath(path);
    if (markKey.isEmpty())
    {
      continue;
    }

    if (marked)
    {
      if (!canTrashPath(path))
      {
        continue;
      }
      if (upsertMarkedForTrash(path, group->sizeBytes))
      {
        changed += 1;
      }
    }
    else if (removeMarkedForTrashByKey(markKey))
    {
      changed += 1;
    }
  }

  if (changed == 0)
  {
    if (marked)
    {
      setStatus(QStringLiteral("All files in this group are already marked."));
    }
    else
    {
      setStatus(QStringLiteral("No marked files in this group."));
    }
    return;
  }

  refreshMarkedStateForGroup(groupKey);
  refreshGroupVariantForKey(groupKey);

  notifyMarkedForTrashChanged();
  if (groupKey == m_selectedGroupKey)
  {
    refreshMarkedStateInSelectedVariants();
  }

  if (marked)
  {
    setStatus(QStringLiteral("Marked %1 for the Recycle Bin.")
                .arg(countPhraseForStatus(changed, QStringLiteral("file"), QStringLiteral("files"))));
  }
  else
  {
    setStatus(QStringLiteral("Unmarked %1.").arg(countPhraseForStatus(changed, QStringLiteral("file"), QStringLiteral("files"))));
  }
}

void AppController::clearMarkedForTrashEverywhere()
{
  if (!computeCanEditTrashMarks())
  {
    setStatus(QStringLiteral("Wait for results to finish loading."));
    return;
  }

  const int removed = m_markedForTrash.size();
  ++m_trashMarksResetGeneration;
  // Cancel intents while they still identify their reconciliation cursors.
  // Ordinary bulk loads also need invalidation even without a reconciled intent.
  cancelReconciledMarks();
  if (m_bulkMarkCancelToken)
    m_bulkMarkCancelToken->store(true, std::memory_order_release);
  ++m_bulkMarkGeneration;
  setBulkMarkPendingGroupKey({});
  clearAllMarkedForTrash();
  m_groupMarkStateByKey.clear();

  bool groupsChanged = false;
  for (int row = 0; row < m_duplicateGroupModel->count(); ++row)
  {
    QVariantMap group = m_duplicateGroupModel->rowAt(row);
    if (group.value(QStringLiteral("groupMarkState")).toInt() == Qt::Unchecked)
      continue;
    group.insert(QStringLiteral("groupMarkState"), static_cast<int>(Qt::Unchecked));
    groupsChanged = m_duplicateGroupModel->replaceRow(row, std::move(group)) || groupsChanged;
  }
  for (auto& [key, bucket] : m_selectedLocationBuckets)
  {
    Q_UNUSED(key);
    bucket->summary.markedCount = 0;
  }
  refreshMarkedStateInSelectedVariants();
  rebuildSelectedLocationBucketRows();
  if (groupsChanged)
    emit duplicateGroupsChanged();
  notifyMarkedForTrashChanged();
  setStatus(removed > 0
              ? QStringLiteral("Unmarked %1 in all groups.")
                  .arg(countPhraseForStatus(removed, QStringLiteral("file"), QStringLiteral("files")))
              : QStringLiteral("Marking cancelled. No files are marked."));
}

void AppController::clearMarkedForTrashInSelection()
{
  const bool cancelledVerification = std::any_of(
    m_pendingReconciledMarks.cbegin(), m_pendingReconciledMarks.cend(),
    [this](const ReconciledMark& request) { return request.groupKey == m_selectedGroupKey; });
  cancelReconciledMarks(m_selectedGroupKey);
  if (cancelledVerification)
    setStatus(QStringLiteral("Check cancelled. No new files were marked."));
  if (m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending)
  {
    setStatus(trashActionBlockReason());
    return;
  }
  if (!computeCanEditTrashMarks())
  {
    setStatus(QStringLiteral("Wait for results to finish loading."));
    return;
  }
  if (m_trashOperationInProgress)
  {
    setStatus(QStringLiteral("Wait for the Recycle Bin move to finish."));
    return;
  }
  if (m_selectedGroupKey.isEmpty())
  {
    setStatus(QStringLiteral("Select a duplicate group first."));
    return;
  }
  if (m_markedForTrash.isEmpty())
  {
    return;
  }

  // A selected-file page is intentionally capped at 300 rows. Bulk marking,
  // however, authoritatively loads the whole group (up to the 10,000-file
  // safety limit) and caches all of its paths. Clear against that full cache
  // so marks outside the visible page cannot remain hidden and actionable.
  QStringList selectedPaths = loadGroupPathsByKey(m_selectedGroupKey);
  if (selectedPaths.isEmpty())
  {
    const QVector<dedup::DuplicateFile> selectedFiles = selectedGroupFilesFromCache();
    selectedPaths.reserve(selectedFiles.size());
    for (const dedup::DuplicateFile& file : selectedFiles)
    {
      if (!file.path.isEmpty())
      {
        selectedPaths.push_back(file.path);
      }
    }
    if (selectedPaths.isEmpty())
    {
      setStatus(QStringLiteral("This group has no files to unmark."));
      return;
    }
  }

  int removed = 0;
  for (const QString& path : std::as_const(selectedPaths))
  {
    const QString markKey = markKeyForPath(path);
    if (markKey.isEmpty())
    {
      continue;
    }

    if (removeMarkedForTrashByKey(markKey))
    {
      adjustSelectedLocationMarkedCount(path, -1);
      removed += 1;
    }
  }

  if (removed == 0)
  {
    setStatus(QStringLiteral("No marked files in this group."));
    return;
  }

  notifyMarkedForTrashChanged();
  refreshMarkedStateInSelectedVariants();
  refreshMarkedStateForGroup(m_selectedGroupKey);
  refreshGroupVariantForKey(m_selectedGroupKey);
  setStatus(
    QStringLiteral("Unmarked %1 in this group.").arg(countPhraseForStatus(removed, QStringLiteral("file"), QStringLiteral("files"))));
}

void AppController::autoMarkTrashCandidatesForSelectedGroup()
{
  if (m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending)
  {
    setStatus(trashActionBlockReason());
    return;
  }
  if (!computeCanEditTrashMarks())
  {
    setStatus(QStringLiteral("Wait for results to finish loading."));
    return;
  }
  if (m_trashOperationInProgress)
  {
    setStatus(QStringLiteral("Wait for the Recycle Bin move to finish."));
    return;
  }
  if (m_scanning)
  {
    setStatus(QStringLiteral("Finish or cancel the scan before marking files."));
    return;
  }
  if (m_selectedGroupKey.isEmpty())
  {
    setStatus(QStringLiteral("Select a duplicate group first."));
    return;
  }

  const dedup::DuplicateGroup* selectedGroup = findGroupByKey(m_selectedGroupKey);
  if (selectedGroup == nullptr)
  {
    setStatus(QStringLiteral("That duplicate group is no longer available."));
    return;
  }
  if (deferMarkForReconciliation(m_selectedGroupKey, ReconciledMarkKind::AutoKeep))
    return;
  requestBulkMarkLoad(*selectedGroup, BulkMarkMode::AutoKeepOldest, true);
}

void AppController::markAllFilesInSelectedGroup()
{
  if (m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending)
  {
    setStatus(trashActionBlockReason());
    return;
  }
  if (m_trashOperationInProgress)
  {
    setStatus(QStringLiteral("Wait for the Recycle Bin move to finish."));
    return;
  }
  if (m_scanning)
  {
    setStatus(QStringLiteral("Finish or cancel the scan before marking files."));
    return;
  }
  if (m_selectedGroupKey.isEmpty())
  {
    setStatus(QStringLiteral("Select a duplicate group first."));
    return;
  }

  const dedup::DuplicateGroup* selectedGroup = findGroupByKey(m_selectedGroupKey);
  if (selectedGroup == nullptr)
  {
    setStatus(QStringLiteral("That duplicate group is no longer available."));
    return;
  }
  setStatus(QStringLiteral("At least one copy must stay. Use Mark Others (Keep Best Oldest)."));
}

void AppController::moveMarkedToTrash()
{
  const GuiHandlerTimer guiHandlerTimer("moveMarkedToTrash");
  if (m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending)
  {
    setStatus(trashActionBlockReason());
    notifyCanMoveMarkedToTrashDependencyChanged();
    return;
  }
  if (storageMaintenanceInProgress())
  {
    setStatus(
      QStringLiteral("Wait for Free up space to finish before moving files."));
    notifyCanMoveMarkedToTrashDependencyChanged();
    return;
  }
  // Manual full verification owns the low-priority validation lane.  Never
  // let destructive work race an in-flight helper or writer boundary: request
  // a durable pause and make the user retry after the boundary is settled.
  if (m_manualCacheVerification
      && (m_cacheVerificationState == CacheVerificationState::Preparing
          || m_cacheVerificationState == CacheVerificationState::Running))
  {
    m_manualCacheVerificationPauseRequested = true;
    setCacheVerificationState(
      CacheVerificationState::Pausing,
      QStringLiteral("Pausing full cache verification before recycling files..."));
    if (m_backgroundCleanupCancelToken)
    {
      m_backgroundCleanupCancelToken->store(true, std::memory_order_release);
    }
    setStatus(QStringLiteral("Pausing the saved results check. Try again in a moment."));
    setBackgroundCleanupInfo(QStringLiteral(
      "Pausing full cache verification before recycling files..."));
    emit cacheHealthChanged();
    return;
  }
  if (m_manualCacheVerification
      && (m_cacheVerificationState == CacheVerificationState::Pausing
          || m_cacheVerificationState == CacheVerificationState::Cancelling))
  {
    setStatus(QStringLiteral("Wait for the saved results check to pause, then try again."));
    return;
  }
  if (!ensureDatabaseReady(QStringLiteral("Wait for saved scan data to load first.")))
  {
    return;
  }
  if (processElevatedForTrash())
  {
    setStatus(QStringLiteral("Files can't be moved while running as administrator. Restart the app normally."));
    return;
  }
  if (!m_trashRecoveryHealthy)
  {
    setStatus(QStringLiteral("An earlier Recycle Bin move needs checking first."));
    return;
  }
  // A selected-file query may be running for a newly clicked group while the
  // application-wide marked set still contains fully validated candidates
  // from another group. That browse blocks new mark edits, but it must not hide
  // the marked candidates' exact capability/preflight result.
  if (
    !m_resultsReadyForTrash || m_scanPhase != ScanPhase::Idle || m_scanning || m_scanFinishing
    || m_partialPersistenceInProgress || !m_durableScanRecoveryHealthy)
  {
    setStatus(QStringLiteral("Wait for results to finish loading before moving files."));
    return;
  }
  if (!m_resultsReadyForTrash || m_scanFinishing || m_partialPersistenceInProgress)
  {
    setStatus(QStringLiteral("Wait for results to finish loading before moving files."));
    return;
  }
  if (m_scanning)
  {
    setStatus(QStringLiteral("Finish the scan before moving files to the Recycle Bin."));
    return;
  }
  if (m_trashOperationInProgress)
  {
    setStatus(QStringLiteral("Already moving files to the Recycle Bin."));
    return;
  }
  if (m_markedForTrash.isEmpty())
  {
    setStatus(QStringLiteral("No files are marked."));
    return;
  }

  // GUI-thread preflight split for every Move press: counts and ms only.
  QElapsedTimer preflightTimer;
  preflightTimer.start();
  qint64 scopeHealthMs = 0;
  const auto logPreflight = [&]() {
    qCInfo(dedup::diagnostics::trash).noquote()
      << QStringLiteral("gui_preflight scope_health_ms=%1 capability_ms=%2 files=%3")
           .arg(scopeHealthMs)
           .arg(preflightTimer.elapsed())
           .arg(m_markedForTrash.size());
  };

  // Scanning never reopens excluded sources. Refresh the independent,
  // physical destructive authority only when recycling is explicitly requested.
  refreshScopeAuthorizationHealth();
  scopeHealthMs = preflightTimer.restart();
  if (!m_scopeAuthorizationHealthy)
  {
    logPreflight();
    setStatus(
      m_quarantinedScopes.size() == 1
        ? QStringLiteral("Some folders need attention before files can be moved (%1).")
            .arg(m_quarantinedScopes.constFirst())
        : QStringLiteral("Some folders need attention before files can be moved."));
    return;
  }

  const QStringList candidates = m_markedForTrash.values();
  TrashCapabilityMemo trashCapabilityMemo;
  for (const QString& path : candidates)
  {
    if (!canTrashPath(path, &trashCapabilityMemo))
    {
      logPreflight();
      notifyCanMoveMarkedToTrashDependencyChanged();
      setStatus(QStringLiteral("Some marked files are in scan-only folders and can't be moved."));
      return;
    }
  }
  logPreflight();

  // Selected-file and bulk-mark reads may have been requested before the user
  // pressed Move. Candidate validation and this invalidation are one synchronous
  // UI-thread transaction, so queued completions cannot run between them. Delay
  // invalidation until validation succeeds so a rejected launch cannot strand the
  // selected-file view with no terminal callback available to reload it.
  invalidateTrashConflictingLoads();
  auto cancelToken = std::make_shared<std::atomic_bool>(false);
  m_trashMoveCancelToken = cancelToken;
  m_activeTrashOperationId = QUuid::createUuid().toString(QUuid::Id128);

  QPointer<AppController> controller(this);
  auto callbackGate = m_asyncCallbackGate;
  const auto progressCallback =
    [controller, callbackGate, cancelToken](int processed, int total, const QString& stage) {
      if (cancelToken->load() || callbackGate->closed.load(std::memory_order_acquire))
      {
        return;
      }
      QCoreApplication* app = QCoreApplication::instance();
      if (app == nullptr)
      {
        return;
      }
      QMetaObject::invokeMethod(
        app,
        [controller, callbackGate, cancelToken, processed, total, stage]() {
          if (
            controller && !cancelToken->load()
            && !callbackGate->closed.load(std::memory_order_acquire))
          {
            controller->updateTrashMoveProgress(processed, total, stage);
          }
        },
        Qt::QueuedConnection);
    };

  TrashService::Request request;
  request.databasePath = m_database.databasePath();
  request.writeCoordinator = m_dbWriteCoordinator;
  request.resourceGovernor = m_resourceGovernor;
  request.candidatePaths = candidates;
  request.includedScopes = resultScopes();
  // TrashService treats these fields as user-owned configuration and rejects
  // any intrinsic protected locator supplied through them.  The process
  // policy is enforced independently against every candidate, so pass only
  // the persisted user exclusions here; otherwise the hidden executable
  // directory would make every otherwise-safe Trash request fail closed.
  request.excludedScopes = m_enabledExcludedScopes;
  request.locatorOnlyExcludedScopes = activeLocatorOnlyExcludedScopes();
  request.context = dedup::OperationContext{m_activeTrashOperationId, m_dataEpoch, cancelToken};
  request.progressCallback = progressCallback;
  request.scopeCapabilityResolver = m_trashCapabilityResolver;

  m_trashOperationInProgress = true;
  if (m_trashMoveCancellationRequested)
  {
    m_trashMoveCancellationRequested = false;
    emit trashMoveCancellationRequestedChanged();
  }
  emit trashOperationInProgressChanged();
  notifyCanMoveMarkedToTrashDependencyChanged();
  // Indeterminate until TrashService reports its own stages, so a queued move looks queued.
  updateTrashMoveProgress(0, 0, QStringLiteral("Waiting to start"));
  setStatus(QStringLiteral("Checking marked files..."));

  const TrashExecutor trashExecutor = m_trashExecutor;
  QFuture<TrashMoveResult> future = QtConcurrent::run(
    [request = std::move(request), trashExecutor]() { return trashExecutor(request); });
  m_trashMoveWatcher.setFuture(future);
}

void AppController::cancelMoveMarkedToTrash()
{
  if (!m_trashOperationInProgress || !m_trashMoveCancelToken)
  {
    return;
  }
  if (!m_trashMoveCancellationRequested)
  {
    m_trashMoveCancellationRequested = true;
    emit trashMoveCancellationRequestedChanged();
  }
  if (m_trashMoveCancelToken)
  {
    m_trashMoveCancelToken->store(true);
  }
  // Indeterminate: the counters can be byte totals, which read wrong under a cancel label.
  updateTrashMoveProgress(0, 0, QStringLiteral("Cancelling recycle operation"));
  setStatus(QStringLiteral("Cancelling the Recycle Bin move..."));
}

void AppController::onMoveMarkedToTrashFinished()
{
  const TrashMoveResult operationResult = m_trashMoveWatcher.result();
  m_trashMoveCancelToken.reset();
  if (m_shuttingDown)
  {
    return;
  }
  {
    const dedup::diagnostics::OperationScope operation(operationResult.operationId);
    qCInfo(dedup::diagnostics::trash).noquote()
      << QStringLiteral(
           "verification_result moved=%1 failed=%2 strict_unsafe=%3 stale=%4 "
           "changed_candidates=%5 unstable_candidates=%6 no_verified_survivor=%7 "
           "changed_survivors=%8 unstable_survivors=%9 authorization_invalid=%10 "
           "handle_budget_exceeded=%11 cancelled=%12")
           .arg(operationResult.movedPaths.size())
           .arg(operationResult.failedPaths.size())
           .arg(operationResult.strictUnsafePaths.size())
           .arg(operationResult.staleCachePaths.size())
           .arg(operationResult.changedCandidatePaths.size())
           .arg(operationResult.unstableCandidatePaths.size())
           .arg(operationResult.noVerifiedSurvivorPaths.size())
           .arg(operationResult.changedSurvivorPaths.size())
           .arg(operationResult.unstableSurvivorPaths.size())
           .arg(operationResult.authorizationInvalid)
           .arg(operationResult.handleBudgetExceeded)
           .arg(operationResult.cancelled);
  }

  const auto publishTrashOperationTerminalState = [this]() {
    if (!m_trashOperationInProgress)
    {
      return;
    }
    m_trashOperationInProgress = false;
    emit trashOperationInProgressChanged();
    notifyCanMoveMarkedToTrashDependencyChanged();
  };
  const bool matchingOperation = operationResult.operationId == m_activeTrashOperationId
                                 && operationResult.dataEpoch == m_dataEpoch;
  m_activeTrashOperationId.clear();
  if (!operationResult.journalComplete)
  {
    setTrashRecoveryHealthy(false);
  }
  if (m_trashMoveCancellationRequested)
  {
    m_trashMoveCancellationRequested = false;
    emit trashMoveCancellationRequestedChanged();
  }
  resetTrashMoveProgress();

  QString status;
  const auto firstFailureSummary = [&operationResult]() {
    QString summary;
    if (!operationResult.firstFailurePath.isEmpty())
    {
      summary =
        QStringLiteral(" for \"%1\"").arg(fileNameFromPath(operationResult.firstFailurePath));
    }
    if (!operationResult.firstFailureError.isEmpty())
    {
      summary += QStringLiteral(": %1").arg(operationResult.firstFailureError);
    }
    return summary;
  };
  const auto firstStrictVerificationSummary = [&operationResult]() {
    if (operationResult.strictVerificationFailures.isEmpty())
    {
      return QString();
    }
    using Failure = TrashService::Result::StrictVerificationFailure;
    const Failure& failure = operationResult.strictVerificationFailures.constFirst();
    const QString role = failure.role == Failure::Role::MarkedFile
                           ? QStringLiteral("marked file")
                           : QStringLiteral("surviving peer");
    QString reason;
    switch (failure.reason)
    {
    case Failure::Reason::Missing:
      reason = QStringLiteral("the file is missing");
      break;
    case Failure::Reason::CachedRecordInvalid:
      reason = QStringLiteral("its cached verification record is invalid");
      break;
    case Failure::Reason::AuthorizationFailed:
      reason = QStringLiteral("the file could not be reauthorized for a safe read");
      break;
    case Failure::Reason::MetadataChanged:
      reason = QStringLiteral("its identity or metadata changed after scanning");
      break;
    case Failure::Reason::HashMismatch:
      reason = QStringLiteral("its SHA-256 hash no longer matches the scanned hash");
      break;
    case Failure::Reason::ReadFailed:
      reason = QStringLiteral("a complete SHA-256 read failed");
      break;
    case Failure::Reason::UnstableSnapshot:
      reason = QStringLiteral("the file changed while its SHA-256 hash was being read");
      break;
    case Failure::Reason::NoIndependentPeer:
      reason = QStringLiteral("no independent verified copy would remain");
      break;
    }
    return QStringLiteral("%1 \"%2\": %3")
      .arg(role, fileNameFromPath(failure.path), reason);
  };

  QStringList cachePathsToPrune = operationResult.movedPaths;
  QSet<QString> seenCachePaths;
  seenCachePaths.reserve(cachePathsToPrune.size());
  for (const QString& existingPath : cachePathsToPrune)
  {
    seenCachePaths.insert(existingPath);
  }
  for (const QString& stalePath : operationResult.staleCachePaths)
  {
    if (stalePath.isEmpty() || seenCachePaths.contains(stalePath))
    {
      continue;
    }
    seenCachePaths.insert(stalePath);
    cachePathsToPrune.push_back(stalePath);
  }

  bool cachePruned = false;
  if (!cachePathsToPrune.isEmpty())
  {
    if (!operationResult.cachePruneError.isEmpty())
    {
      if (!operationResult.movedPaths.isEmpty())
      {
        status = QStringLiteral("Moved %1 file(s) to trash, but cache cleanup failed: %2")
                   .arg(operationResult.movedPaths.size())
                   .arg(operationResult.cachePruneError);
      }
      else
      {
        status = QStringLiteral("No files moved. Stale cache cleanup failed: %1")
                   .arg(operationResult.cachePruneError);
      }
    }
    else
    {
      cachePruned = operationResult.cachePruned;
    }

    bool marksChanged = false;
    QSet<QString> movedPaths;
    movedPaths.reserve(operationResult.movedPaths.size());
    for (const QString& movedPath : operationResult.movedPaths)
    {
      movedPaths.insert(movedPath);
    }
    for (const QString& path : cachePathsToPrune)
    {
      if (!cachePruned || (!operationResult.journalComplete && movedPaths.contains(path)))
      {
        continue;
      }
      const QString pathKey = markKeyForPath(path);
      if (!pathKey.isEmpty())
      {
        if (removeMarkedForTrashByKey(pathKey))
        {
          marksChanged = true;
        }
      }
    }
    if (marksChanged)
    {
      notifyMarkedForTrashChanged();
    }

    if (cachePruned)
    {
      clearGroupFileCaches(true);
      clearGroupMarkStateCache(true);
      const quint64 groupsLoadGenerationBeforeRefresh = m_duplicateGroupsLoadGeneration;
      if (!operationResult.prunedGroupKeys.isEmpty())
      {
        invalidateGroupsSummaryForGroups(operationResult.prunedGroupKeys);
        refreshGroupsFromDatabase(false, false, false, true);
      }
      else
      {
        refreshGroupsFromDatabase();
      }
      // A dispatched refresh (generation advanced) already cleared every mark and rebuilt the rows.
      // The caches cleared above hold no group paths, so the group mark state stays unchecked.
      if (!m_selectedGroupKey.isEmpty()
          && m_duplicateGroupsLoadGeneration == groupsLoadGenerationBeforeRefresh)
      {
        rebuildGroupVariantsFromData();
      }
      rebuildSelectedFiles();
      if (!m_selectedGroupKey.isEmpty())
      {
        cancelSelectedLocationQueries(true);
        requestSelectedLocationIndex();
      }
    }
    else if (!operationResult.movedPaths.isEmpty())
    {
      clearGroupFileCaches(true);
      clearGroupMarkStateCache(true);
      rebuildGroupVariantsFromData();
      rebuildSelectedFiles();
      scheduleBackgroundMaintenance();
    }
  }

  if (status.isEmpty())
  {
    QSet<QString> explicitlyClassifiedStrictPaths;
    for (const QString& path : operationResult.changedCandidatePaths)
    {
      explicitlyClassifiedStrictPaths.insert(path);
    }
    for (const QString& path : operationResult.unstableCandidatePaths)
    {
      explicitlyClassifiedStrictPaths.insert(path);
    }
    for (const QString& path : operationResult.noVerifiedSurvivorPaths)
    {
      explicitlyClassifiedStrictPaths.insert(path);
    }

    if (!matchingOperation)
    {
      status = QStringLiteral(
        "Recycle operation completed for an obsolete data epoch; results were reconciled from the "
        "database.");
    }
    else if (!operationResult.journalComplete)
    {
      status = QStringLiteral(
        "Recycle operation requires recovery before another destructive operation can run");
      if (!operationResult.journalError.isEmpty())
      {
        status += QStringLiteral(": %1").arg(operationResult.journalError);
      }
    }
    else if (operationResult.cancelled)
    {
      status = operationResult.movedPaths.isEmpty()
                 ? QStringLiteral("Recycle operation cancelled.")
                 : QStringLiteral("Recycle operation cancelled after moving %1 file(s).")
                     .arg(operationResult.movedPaths.size());
    }
    else if (operationResult.verificationDbUnavailable)
    {
      status = QStringLiteral("Aborted. Background verification database access failed");
    }
    else if (operationResult.authorizationInvalid)
    {
      status = QStringLiteral(
        "Aborted. The candidate scope or an enabled exclusion could not be reauthorized. "
        "No files were moved; retry after the affected location is available");
    }
    else if (operationResult.handleBudgetExceeded)
    {
      status = QStringLiteral(
        "Aborted. Strict verification could not reserve enough file handles. "
        "No files were moved; close other file-heavy operations and retry");
    }
    else if (operationResult.movedPaths.isEmpty() && operationResult.failedPaths.isEmpty())
    {
      if (
        operationResult.strictUnsafePaths.isEmpty() && !operationResult.staleCachePaths.isEmpty()
        && operationResult.unsafeDuplicateCount == 0)
      {
        status = QStringLiteral(
          "No files moved. Marked files are missing on disk and were pruned from cache");
      }
      else if (
        operationResult.strictUnsafePaths.isEmpty() && operationResult.unsafeDuplicateCount > 0)
      {
        status = QStringLiteral("Aborted. Marked files no longer have confirmed exact duplicates");
      }
      else if (!operationResult.noVerifiedSurvivorPaths.isEmpty())
      {
        if (!operationResult.changedSurvivorPaths.isEmpty())
        {
          status = QStringLiteral(
            "Aborted. No independent surviving copy still matches the saved duplicate. "
            "A peer changed on disk; run Scan changes before retrying");
        }
        else if (!operationResult.unstableSurvivorPaths.isEmpty())
        {
          status = QStringLiteral(
            "Aborted. No independent surviving copy could be read and verified consistently. "
            "No files were moved; retry after the peer is available");
        }
        else
        {
          status = QStringLiteral(
            "Aborted. No independent surviving copy could be verified. No files were moved");
        }
      }
      else if (!operationResult.changedCandidatePaths.isEmpty())
      {
        status = QStringLiteral(
          "Aborted. A marked file changed on disk after it was scanned. "
          "Run Scan changes before retrying");
      }
      else if (!operationResult.unstableCandidatePaths.isEmpty())
      {
        status = QStringLiteral(
          "Aborted. A marked file could not be read and verified consistently. "
          "No files were moved; retry after the file is available");
      }
      else
      {
        status =
          QStringLiteral("Aborted. Strict pre-delete verification failed for all marked files");
      }
    }
    else if (operationResult.movedPaths.isEmpty() && !operationResult.failedPaths.isEmpty())
    {
      status = QStringLiteral("No files moved. Recycle failed%1").arg(firstFailureSummary());
    }
    else
    {
      status = QStringLiteral("Moved %1 file(s) to trash").arg(operationResult.movedPaths.size());
      if (!operationResult.failedPaths.isEmpty())
      {
        status += QStringLiteral(", %1 failed to move").arg(operationResult.failedPaths.size());
        const QString failureSummary = firstFailureSummary();
        if (!failureSummary.isEmpty())
        {
          status += QStringLiteral(" (first failure%1)").arg(failureSummary);
        }
      }
    }

    if (operationResult.unsafeDuplicateCount > 0 && !operationResult.authorizationInvalid)
    {
      status += QStringLiteral(", %1 skipped (no longer have confirmed exact duplicates)")
                  .arg(operationResult.unsafeDuplicateCount);
    }
    if (
      !operationResult.strictUnsafePaths.isEmpty()
      && !operationResult.authorizationInvalid)
    {
      const qsizetype unclassifiedStrictCount =
        std::ranges::count_if(operationResult.strictUnsafePaths, [&](const QString& path) {
          return !explicitlyClassifiedStrictPaths.contains(path);
        });
      if (unclassifiedStrictCount > 0)
      {
        status += QStringLiteral(", %1 skipped (strict verification reason unavailable)")
                    .arg(unclassifiedStrictCount);
      }
    }
    if (!operationResult.changedCandidatePaths.isEmpty())
    {
      status += QStringLiteral(", %1 skipped (marked file changed on disk)")
                  .arg(operationResult.changedCandidatePaths.size());
    }
    if (!operationResult.unstableCandidatePaths.isEmpty())
    {
      status += QStringLiteral(", %1 skipped (marked file was not stable and readable)")
                  .arg(operationResult.unstableCandidatePaths.size());
    }
    if (!operationResult.noVerifiedSurvivorPaths.isEmpty())
    {
      status += QStringLiteral(", %1 skipped (no independently verified surviving copy)")
                  .arg(operationResult.noVerifiedSurvivorPaths.size());
    }
    if (!operationResult.staleCachePaths.isEmpty())
    {
      status += QStringLiteral(", %1 stale cache row(s) pruned")
                  .arg(operationResult.staleCachePaths.size());
    }
    const QString strictVerificationSummary = firstStrictVerificationSummary();
    if (
      !strictVerificationSummary.isEmpty() && !operationResult.authorizationInvalid
      && !operationResult.handleBudgetExceeded && !operationResult.verificationDbUnavailable)
    {
      status += QStringLiteral(". First strict rejection: %1")
                  .arg(strictVerificationSummary);
      if (operationResult.strictVerificationFailures.size() > 1)
      {
        status += QStringLiteral(" (%1 strict rejection(s) total)")
                    .arg(operationResult.strictVerificationFailures.size());
      }
    }
    status += QLatin1Char('.');
  }
  setStatus(status);
  if (m_recycleCompletionSoundEnabled && m_recycleCompletionSoundPlayer)
  {
    m_recycleCompletionSoundPlayer();
  }

  if (!operationResult.journalComplete)
  {
    startTrashRecoveryAfterIncompleteOperation();
    publishTrashOperationTerminalState();
    return;
  }

  publishTrashOperationTerminalState();
  scheduleSelectedFilesReloadAfterTrashTerminal();
  if (m_pendingBackgroundMaintenance)
  {
    startBackgroundMaintenance();
  }
  else
  {
    scheduleBackgroundMaintenance();
  }
}

void AppController::startTrashRecoveryAfterIncompleteOperation()
{
  startTrashRecovery(false);
}

void AppController::acknowledgeUnresolvedTrashHistory()
{
  if (m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending)
  {
    setStatus(trashActionBlockReason());
    return;
  }
  if (!canAcknowledgeUnresolvedTrashHistory())
  {
    setStatus(
      QStringLiteral("Finish the scan and cleanup first."));
    return;
  }
  startTrashRecovery(true);
}

void AppController::startTrashRecovery(const bool acknowledgeAbsentHistory)
{
  if (m_shuttingDown || m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending
      || m_trashRecoveryInProgress || m_trashRecoveryWatcher.isRunning())
  {
    return;
  }
  if (
    !(acknowledgeAbsentHistory ? static_cast<bool>(m_trashAcknowledgementResolver)
                              : static_cast<bool>(m_trashRecoveryResolver))
    || !m_dbWriteCoordinator || !m_dbWriteCoordinator->ready()
    || m_database.databasePath().isEmpty())
  {
    setTrashRecoveryHealthy(false);
    setStatus(
      QStringLiteral("Couldn't check an earlier Recycle Bin move. Restart the app."));
    return;
  }

  auto cancellationToken = std::make_shared<std::atomic_bool>(false);
  m_trashRecoveryCancelToken = cancellationToken;
  const QString databasePath = m_database.databasePath();
  const std::shared_ptr<DbWriteCoordinator> writeCoordinator = m_dbWriteCoordinator;
  const TrashRecoveryResolver recoveryResolver =
    acknowledgeAbsentHistory ? m_trashAcknowledgementResolver : m_trashRecoveryResolver;
  m_trashRecoveryInProgress = true;
  m_trashHistoryAcknowledgementInProgress = acknowledgeAbsentHistory;
  notifyCanMoveMarkedToTrashDependencyChanged();
  emit trashRecoveryStateChanged();
  setStatus(
    acknowledgeAbsentHistory
      ? QStringLiteral("Checking earlier Recycle Bin moves...")
      : QStringLiteral("Checking the interrupted Recycle Bin move..."));

  QFuture<TrashService::RecoveryResult> future =
    QtConcurrent::run([databasePath, writeCoordinator, cancellationToken, recoveryResolver]() {
      return recoveryResolver(databasePath, cancellationToken.get(), writeCoordinator);
    });
  m_trashRecoveryWatcher.setFuture(future);
}

void AppController::onTrashRecoveryFinished()
{
  const TrashService::RecoveryResult recovery = m_trashRecoveryWatcher.result();
  const bool wasAcknowledgement = m_trashHistoryAcknowledgementInProgress;
  m_trashRecoveryCancelToken.reset();
  m_trashRecoveryInProgress = false;
  m_trashHistoryAcknowledgementInProgress = false;
  if (m_shuttingDown)
  {
    return;
  }

  if (recovery.success && !recovery.cancelled && recovery.failedItems == 0)
  {
    m_unresolvedTrashHistoryCount = 0;
    if (!m_markedForTrash.isEmpty())
    {
      clearAllMarkedForTrash();
      notifyMarkedForTrashChanged();
    }
    clearGroupFileCaches(true);
    clearGroupMarkStateCache(true);
    if (m_sessionResultsAvailable)
    {
      refreshGroupsFromDatabase();
    }
    rebuildGroupVariantsFromData();
    rebuildSelectedFiles();
    setTrashRecoveryHealthy(true);
    setStatus(
      wasAcknowledgement
        ? QStringLiteral("Recycle Bin history checked. Cleanup is available again.")
        : QStringLiteral("The interrupted Recycle Bin move was checked. Your files are safe."));
    setBackgroundCleanupInfo(
      wasAcknowledgement
        ? QStringLiteral(
            "Historical Recycle Bin records acknowledged; no file was moved or restored.")
        : QStringLiteral("Trash recovery completed."));
  }
  else
  {
    m_unresolvedTrashHistoryCount = qMax<qint64>(recovery.failedItems, 1);
    setTrashRecoveryHealthy(false);
    const QString detail = recovery.cancelled
                             ? QStringLiteral("Recovery was cancelled before reconciliation.")
                             : (recovery.errorMessage.isEmpty()
                                  ? QStringLiteral("One or more journal items remain ambiguous.")
                                  : recovery.errorMessage);
    qCWarning(dedup::diagnostics::trash).noquote()
      << (wasAcknowledgement
            ? QStringLiteral("Historical Recycle Bin record acknowledgement blocked:")
            : QStringLiteral("Trash recovery requires attention:"))
      << detail;
    setStatus(
      wasAcknowledgement
        ? QStringLiteral("Cleanup is still blocked. An old record couldn't be checked.")
        : QStringLiteral("An earlier Recycle Bin move needs attention."));
    setBackgroundCleanupInfo(
      QStringLiteral("Trash recovery requires attention: %1").arg(detail));
  }
  emit trashRecoveryStateChanged();

  if (m_pendingBackgroundMaintenance)
  {
    startBackgroundMaintenance();
  }
  else
  {
    scheduleBackgroundMaintenance();
  }
}

void AppController::invalidateTrashConflictingLoads()
{
  // The duplicate-group summary is not discarded here: the only cache rows a
  // recycle operation removes are reported by its prune, and its completion
  // patches exactly those groups (or rebuilds when they are unknown).
  m_preserveStatusForTrashSelectedFilesReload = !m_selectedGroupKey.isEmpty();
  if (m_selectedFilesLoadCancelToken)
  {
    m_selectedFilesLoadCancelToken->store(true);
  }
  ++m_selectedFilesLoadGeneration;
  m_activeSelectedFilesLoadGroupKey.clear();
  m_pendingSelectedFilesLoad = SelectedFilesLoadRequest();

  if (m_bulkMarkCancelToken)
  {
    m_bulkMarkCancelToken->store(true);
  }
  ++m_bulkMarkGeneration;
}

void AppController::updateTrashMoveProgress(int processed, int total, const QString& stage)
{
  Q_ASSERT(QThread::currentThread() == thread());
  const int normalizedTotal = qMax(0, total);
  const int normalizedProcessed =
    normalizedTotal > 0 ? qBound(0, processed, normalizedTotal) : qMax(0, processed);

  double normalizedProgress = 0.0;
  if (normalizedTotal > 0)
  {
    normalizedProgress = static_cast<double>(normalizedProcessed) / normalizedTotal;
  }
  else if (normalizedProcessed > 0)
  {
    normalizedProgress = 1.0;
  }

  if (normalizedProgress < 0.0)
  {
    normalizedProgress = 0.0;
  }
  else if (normalizedProgress > 1.0)
  {
    normalizedProgress = 1.0;
  }

  if (
    m_trashMoveProcessed == normalizedProcessed && m_trashMoveTotal == normalizedTotal
    && qFuzzyCompare(m_trashMoveProgress, normalizedProgress) && m_trashMoveStage == stage)
  {
    return;
  }

  m_trashMoveProcessed = normalizedProcessed;
  m_trashMoveTotal = normalizedTotal;
  m_trashMoveProgress = normalizedProgress;
  m_trashMoveStage = stage;
  emit trashMoveProgressChanged();
}

void AppController::resetTrashMoveProgress()
{
  updateTrashMoveProgress(0, 0, QString());
}

void AppController::setTrashRecoveryHealthy(const bool healthy)
{
  if (m_trashRecoveryHealthy == healthy)
  {
    return;
  }
  m_trashRecoveryHealthy = healthy;
  notifyCanMoveMarkedToTrashDependencyChanged();
  emit trashRecoveryStateChanged();
}

QString AppController::markKeyForPath(const QString& path) const
{
  return dedup::pathKeyForDatabase(path);
}

dedup::TrashCapability AppController::trashCapabilityForPath(
  const QString& path, TrashCapabilityMemo* memo) const
{
  if (path.isEmpty())
  {
    return dedup::TrashCapability::ScanOnly;
  }
  return boundedTrashCapability(path, m_trashCapabilityResolver, memo)
    .value_or(dedup::TrashCapability::ScanOnly);
}

bool AppController::canTrashPath(const QString& path, TrashCapabilityMemo* memo) const
{
  if (processElevatedForTrash())
  {
    return false;
  }
  const std::optional<dedup::TrashCapability> capability =
    boundedTrashCapability(path, m_trashCapabilityResolver, memo);
  if (capability.has_value())
  {
    return *capability == dedup::TrashCapability::RecycleBin;
  }

  // Capability probes are globally bounded and can transiently report that
  // another probe owns the worker.  Do not strand an already-marked file in
  // a permanently disabled UI state solely because that internal admission
  // was busy.  The mark was accepted only after an eligible result, and the
  // destructive Trash pipeline independently repeats the bounded capability,
  // authorization, identity and SHA-256 preflight before moving anything.
  const QString pathKey = markKeyForPath(path);
  return !pathKey.isEmpty() && m_markedForTrash.contains(pathKey);
}

bool AppController::processElevatedForTrash() const
{
  return m_elevationResolver ? m_elevationResolver() : processIsElevated();
}

bool AppController::computeCanEditTrashMarks() const
{
  const bool scanStartPreparationPending =
    m_scanStartRequestPending || m_scanStartPendingAfterCleanup
    || (m_scanStartPhase != ScanStartPhase::Idle
        && m_scanStartPhase != ScanStartPhase::Blocked);
  const bool selectedFilesUnavailable =
    m_selectedGroupLoadPhase == SelectedGroupLoadPhase::WaitingForMaintenance
    || m_selectedGroupLoadPhase == SelectedGroupLoadPhase::LoadingVisibleFiles
    || m_selectedGroupLoadPhase == SelectedGroupLoadPhase::Refreshing;
  return m_databaseReady && m_resultsReadyForTrash && m_scanPhase == ScanPhase::Idle
         && !m_scanning && !m_scanFinishing
         && !scanStartPreparationPending
         && !m_partialPersistenceInProgress && !m_trashOperationInProgress
         && !m_trashRecoveryInProgress && !storageMaintenanceInProgress()
         && !m_scanCacheResetDrainActive && !m_scanCacheResetReinitializationPending
         && !m_selectedGroupDetailsLoading
         // Automatic location counting starts only after the visible file page
         // has been securely validated.  It is cancellable presentation work
         // and must not make those already-validated files non-actionable.
         && !selectedFilesUnavailable
         && m_durableScanRecoveryHealthy;
}

void AppController::notifyCanMoveMarkedToTrashDependencyChanged()
{
  m_canMoveMarkedToTrash = computeCanMoveMarkedToTrash();
  emit canMoveMarkedToTrashChanged();
  emit canEditTrashMarksChanged();
  emit trashRecoveryStateChanged();
}

void AppController::refreshCanMoveMarkedToTrashCapability()
{
  const bool canMove = computeCanMoveMarkedToTrash();
  if (m_canMoveMarkedToTrash == canMove)
  {
    return;
  }
  m_canMoveMarkedToTrash = canMove;
  emit canMoveMarkedToTrashChanged();
}

void AppController::notifyMarkedForTrashChanged()
{
  emit markedForTrashCountChanged();
  notifyCanMoveMarkedToTrashDependencyChanged();
}

std::optional<qint64> AppController::cachedFileSizeForMark(const QString& path) const
{
  const QString requestedKey = markKeyForPath(path);
  if (requestedKey.isEmpty())
  {
    return std::nullopt;
  }

  for (int row = 0; row < m_selectedFileModel->count(); ++row)
  {
    const QVariantMap file = m_selectedFileModel->rowAt(row);
    if (markKeyForPath(file.value(QStringLiteral("path")).toString()) != requestedKey)
    {
      continue;
    }
    bool valid = false;
    const qint64 sizeBytes = file.value(QStringLiteral("size")).toLongLong(&valid);
    if (valid && sizeBytes >= 0)
    {
      return sizeBytes;
    }
  }

  for (const auto& [locationKey, bucket] : m_selectedLocationBuckets)
  {
    Q_UNUSED(locationKey);
    if (bucket == nullptr)
    {
      continue;
    }
    for (const DuplicateQueryService::LocationPageFile& entry : bucket->loadedFiles)
    {
      if (markKeyForPath(entry.file.path) == requestedKey && entry.file.sizeBytes >= 0)
      {
        return entry.file.sizeBytes;
      }
    }
  }

  const auto findInCache = [&](const QHash<QString, QVector<dedup::DuplicateFile>>& cache)
    -> std::optional<qint64> {
    const auto findInFiles = [&](const QVector<dedup::DuplicateFile>& files)
      -> std::optional<qint64> {
      for (const dedup::DuplicateFile& file : files)
      {
        if (markKeyForPath(file.path) == requestedKey && file.sizeBytes >= 0)
        {
          return file.sizeBytes;
        }
      }
      return std::nullopt;
    };

    const auto selectedFiles = cache.constFind(m_selectedGroupKey);
    if (selectedFiles != cache.cend())
    {
      if (const auto size = findInFiles(selectedFiles.value()))
      {
        return size;
      }
    }
    for (auto files = cache.cbegin(); files != cache.cend(); ++files)
    {
      if (files.key() == m_selectedGroupKey)
      {
        continue;
      }
      if (const auto size = findInFiles(files.value()))
      {
        return size;
      }
    }
    return std::nullopt;
  };

  if (const auto size = findInCache(m_finalFilesByGroup))
  {
    return size;
  }
  return findInCache(m_fullFilesByGroup);
}

bool AppController::upsertMarkedForTrash(const QString& path, const qint64 sizeBytes)
{
  const QString markKey = markKeyForPath(path);
  if (markKey.isEmpty() || sizeBytes < 0)
  {
    return false;
  }

  const auto existingPath = m_markedForTrash.constFind(markKey);
  const auto existingSize = m_markedForTrashBytesByKey.constFind(markKey);
  const bool changed = existingPath == m_markedForTrash.cend() || existingPath.value() != path
                       || existingSize == m_markedForTrashBytesByKey.cend()
                       || existingSize.value() != sizeBytes;
  m_markedForTrash.insert(markKey, path);
  m_markedForTrashBytesByKey.insert(markKey, sizeBytes);
  return changed;
}

bool AppController::removeMarkedForTrashByKey(const QString& markKey)
{
  if (markKey.isEmpty())
  {
    return false;
  }
  const bool removed = m_markedForTrash.remove(markKey);
  m_markedForTrashBytesByKey.remove(markKey);
  return removed;
}

bool AppController::removeMarkedForTrashPath(const QString& path)
{
  return removeMarkedForTrashByKey(markKeyForPath(path));
}

void AppController::clearAllMarkedForTrash()
{
  m_pendingReconciledMarks.clear();
  m_markedForTrash.clear();
  m_markedForTrashBytesByKey.clear();
}

bool AppController::pruneNonTrashableMarks(
  const QStringList& paths, TrashCapabilityMemo* capabilityMemo)
{
  refreshCanMoveMarkedToTrashCapability();
  TrashCapabilityMemo localMemo;
  TrashCapabilityMemo* activeMemo = capabilityMemo != nullptr ? capabilityMemo : &localMemo;
  int removed = 0;
  for (const QString& path : paths)
  {
    const QString markKey = markKeyForPath(path);
    // Each probe spawns a thread; only marked rows can be pruned.
    if (markKey.isEmpty() || !m_markedForTrash.contains(markKey) || canTrashPath(path, activeMemo))
    {
      continue;
    }
    if (removeMarkedForTrashByKey(markKey))
    {
      ++removed;
    }
  }
  if (removed > 0)
  {
    m_groupMarkStateByKey.clear();
    notifyMarkedForTrashChanged();
  }
  return removed > 0;
}

bool AppController::isPathMarkedForTrash(const QString& path) const
{
  const QString markKey = markKeyForPath(path);
  return !markKey.isEmpty() && m_markedForTrash.contains(markKey);
}

QStringList AppController::loadGroupPathsByKey(const QString& groupKey)
{
  if (groupKey.isEmpty())
  {
    return {};
  }

  auto cached = m_groupPathsByKey.constFind(groupKey);
  if (cached != m_groupPathsByKey.cend())
  {
    return cached.value();
  }

  const QVector<dedup::DuplicateFile>* files = nullptr;
  const auto fullIt = m_fullFilesByGroup.constFind(groupKey);
  if (fullIt != m_fullFilesByGroup.cend())
  {
    files = &fullIt.value();
  }
  else
  {
    const auto finalIt = m_finalFilesByGroup.constFind(groupKey);
    if (finalIt != m_finalFilesByGroup.cend())
    {
      files = &finalIt.value();
    }
    else
    {
      return {};
    }
  }

  QStringList paths;
  paths.reserve(files->size());
  for (const dedup::DuplicateFile& file : *files)
  {
    if (!file.path.isEmpty())
    {
      paths.push_back(file.path);
    }
  }

  m_groupPathsByKey.insert(groupKey, paths);
  return paths;
}

int AppController::groupMarkStateForKey(
  const QString& groupKey, TrashCapabilityMemo* capabilityMemo)
{
  if (groupKey.isEmpty())
  {
    return static_cast<int>(Qt::Unchecked);
  }

  const QStringList groupPaths = loadGroupPathsByKey(groupKey);
  if (groupPaths.isEmpty())
  {
    m_groupMarkStateByKey.remove(groupKey);
    return static_cast<int>(Qt::Unchecked);
  }

  if (m_markedForTrash.isEmpty())
  {
    return static_cast<int>(Qt::Unchecked);
  }
  TrashCapabilityMemo localMemo;
  TrashCapabilityMemo* activeMemo = capabilityMemo != nullptr ? capabilityMemo : &localMemo;
  pruneNonTrashableMarks(groupPaths, activeMemo);

  int markedCount = 0;
  int trashableCount = 0;
  for (const QString& path : groupPaths)
  {
    if (!canTrashPath(path, activeMemo))
    {
      continue;
    }
    ++trashableCount;
    if (isPathMarkedForTrash(path))
    {
      markedCount += 1;
    }
  }

  int state = static_cast<int>(Qt::Unchecked);
  if (markedCount > 0)
  {
    const bool autoKeepSurvivorPresent = m_recommendedKeepPathByGroupKey.contains(groupKey);
    state = markedCount == trashableCount && !autoKeepSurvivorPresent
              ? static_cast<int>(Qt::Checked)
              : static_cast<int>(Qt::PartiallyChecked);
  }

  if (state == static_cast<int>(Qt::Unchecked))
  {
    m_groupMarkStateByKey.remove(groupKey);
  }
  else
  {
    m_groupMarkStateByKey.insert(groupKey, state);
  }
  return state;
}

void AppController::refreshMarkedStateInSelectedVariants()
{
  QStringList visiblePaths;
  visiblePaths.reserve(m_selectedFileModel->count());
  for (int row = 0; row < m_selectedFileModel->count(); ++row)
  {
    const QString path = m_selectedFileModel->rowAt(row).value(QStringLiteral("path")).toString();
    if (!path.isEmpty())
    {
      visiblePaths.push_back(path);
    }
  }
  TrashCapabilityMemo trashCapabilityMemo;
  const bool marksPruned = pruneNonTrashableMarks(visiblePaths, &trashCapabilityMemo);

  bool changed = false;
  for (int row = 0; row < m_selectedFileModel->count(); ++row)
  {
    QVariantMap map = m_selectedFileModel->rowAt(row);
    const QString path = map.value(QStringLiteral("path")).toString();
    if (path.isEmpty())
    {
      continue;
    }

    const bool marked = isPathMarkedForTrash(path) && canTrashPath(path, &trashCapabilityMemo);
    if (map.value(QStringLiteral("markedForTrash")).toBool() == marked)
    {
      continue;
    }

    map.insert(QStringLiteral("markedForTrash"), marked);
    changed = m_selectedFileModel->replaceRow(row, std::move(map)) || changed;
  }

  if (changed)
  {
    emit selectedFilesChanged();
  }
  for (auto& [key, bucket] : m_selectedLocationBuckets)
  {
    Q_UNUSED(key);
    rebuildSelectedLocationFileRows(*bucket);
  }
  if (marksPruned && !m_selectedGroupKey.isEmpty())
  {
    refreshMarkedStateForGroup(m_selectedGroupKey, &trashCapabilityMemo);
    refreshGroupVariantForKey(m_selectedGroupKey);
  }
}

void AppController::refreshMarkedStateForGroup(
  const QString& groupKey, TrashCapabilityMemo* capabilityMemo)
{
  if (groupKey.isEmpty())
  {
    return;
  }

  m_groupMarkStateByKey.remove(groupKey);
  groupMarkStateForKey(groupKey, capabilityMemo);
}

void AppController::clearGroupMarkStateCache(bool releaseMemory)
{
  clearContainer(m_groupPathsByKey, releaseMemory);
  clearContainer(m_groupMarkStateByKey, releaseMemory);
  clearContainer(m_recommendedKeepPathByGroupKey, releaseMemory);
}

void AppController::requestBulkMarkLoad(
  const dedup::DuplicateGroup& group, BulkMarkMode mode, bool marked)
{
  if (m_scanCacheResetDrainActive)
  {
    return;
  }
  // The request can outlive the originating control event.  Re-check the
  // centralized permission here so a scan transition cannot enqueue marks
  // while saved results are being replaced.
  if (!computeCanEditTrashMarks())
  {
    return;
  }
  if (!ensureDatabaseReady(
        QStringLiteral("Wait for saved scan data to load before marking.")))
  {
    return;
  }

  if (group.key.isEmpty())
  {
    return;
  }
  if (m_manualCacheVerification
      && (m_cacheVerificationState == CacheVerificationState::Running
          || m_cacheVerificationState == CacheVerificationState::Preparing))
  {
    m_manualCacheVerificationResumeAfterForeground = true;
    if (m_backgroundCleanupWatcher.isRunning() || m_backgroundCleanupInProgress)
    {
      m_manualCacheVerificationYieldForForeground = true;
      setCacheVerificationState(
        CacheVerificationState::Pausing,
        QStringLiteral("Saving this verification slice for bulk marking..."));
      if (m_backgroundCleanupCancelToken)
      {
        m_backgroundCleanupCancelToken->store(true, std::memory_order_release);
      }
    }
  }
  if (m_bulkMarkWatcher.isRunning())
  {
    setStatus(QStringLiteral("Still loading files. Please wait."));
    return;
  }

  if (marked && !m_scopeAuthorizationHealthy)
  {
    refreshScopeAuthorizationHealth();
  }

  if (tryApplyBulkMarkFromCachedGroup(group, mode, marked))
  {
    resumeManualCacheVerificationAfterForeground();
    return;
  }

  BulkMarkRequest request;
  request.group = group;
  request.databasePath = m_database.databasePath();
  request.scopes = resultScopes();
  request.excludedScopes = resultExcludedScopes();
  request.mode = mode;
  request.marked = marked;
  request.generation = ++m_bulkMarkGeneration;
  request.dataEpoch = m_dataEpoch;
  const auto reconciliation = m_duplicateReconciliationCursors.constFind(group.key);
  if (m_applyingReconciledMark && reconciliation != m_duplicateReconciliationCursors.cend())
  {
    request.reconciliationGeneration = reconciliation->generation;
    request.operationId = reconciliation->operationId;
  }
  else request.operationId = dedup::diagnostics::createOperationId(QStringLiteral("bulk-mark-load"));
  request.valid = true;

  if (request.databasePath.isEmpty())
  {
    setStatus(QStringLiteral("Saved scan data isn't available. Try again later."));
    return;
  }

  switch (mode)
  {
    case BulkMarkMode::SetGroupMarked:
      setStatus(
        marked ? QStringLiteral("Loading files before marking...")
               : QStringLiteral("Loading files before unmarking..."));
      break;
    case BulkMarkMode::MarkAllFiles:
      setStatus(QStringLiteral("Loading files before marking..."));
      break;
    case BulkMarkMode::AutoKeepOldest:
      setStatus(QStringLiteral("Loading files before marking..."));
      break;
  }
  request.statusRevision = m_statusRevision;

  startBulkMarkLoad(std::move(request));
}

bool AppController::tryApplyBulkMarkFromCachedGroup(
  const dedup::DuplicateGroup& group, BulkMarkMode mode, bool marked)
{
  if (m_applyingReconciledMark || m_groupVerificationErrors.contains(group.key)
      || (group.key == m_selectedGroupKey && !m_selectedGroupDetailsError.isEmpty())) return false;
  if (
    group.key.isEmpty() || group.occurrences <= 0 || group.occurrences > kMaxBulkMarkFilesPerGroup)
  {
    return false;
  }

  const auto applyCachedFiles = [&](const QVector<dedup::DuplicateFile>& files) {
    if (files.size() != group.occurrences)
    {
      return false;
    }

    BulkMarkResult result;
    result.groupKey = group.key;
    result.files = files;
    result.mode = mode;
    result.marked = marked;
    result.generation = ++m_bulkMarkGeneration;
    result.dataEpoch = m_dataEpoch;
    applyBulkMarkResult(result);
    return true;
  };

  const auto fullIt = m_fullFilesByGroup.constFind(group.key);
  if (fullIt != m_fullFilesByGroup.cend() && applyCachedFiles(fullIt.value()))
  {
    return true;
  }

  const auto finalIt = m_finalFilesByGroup.constFind(group.key);
  return finalIt != m_finalFilesByGroup.cend() && applyCachedFiles(finalIt.value());
}

void AppController::startBulkMarkLoad(BulkMarkRequest request)
{
  if (m_scanCacheResetDrainActive || !request.valid)
  {
    return;
  }
  request.valid = false;
  setBulkMarkPendingGroupKey(request.group.key);
  auto cancelToken = std::make_shared<std::atomic_bool>(false);
  m_bulkMarkCancelToken = cancelToken;
  const dedup::OperationContext context{
    request.operationId,
    request.dataEpoch,
    cancelToken};
  const DuplicateFilesResolver duplicateFilesResolver = m_duplicateFilesResolver;
  const bool useQueryHelper = !m_duplicateFilesResolverOverridden;
  const std::shared_ptr<DatabaseReadCoordinator> readCoordinator = m_databaseReadCoordinator;
  QFuture<BulkMarkResult> future =
    QtConcurrent::run([request = std::move(request),
                       context,
                       duplicateFilesResolver,
                       useQueryHelper,
                       readCoordinator]() mutable {
      BulkMarkResult result;
      result.groupKey = request.group.key;
      result.reconciliationGeneration = request.reconciliationGeneration;
      result.operationId = request.operationId;
      result.mode = request.mode;
      result.marked = request.marked;
      result.generation = request.generation;
      result.dataEpoch = request.dataEpoch;
      result.statusRevision = request.statusRevision;
      const DuplicateQueryService::FilesRequest filesRequest{
        request.databasePath,
        request.group,
        request.scopes,
        request.excludedScopes,
        kMaxBulkMarkProbeFiles,
        context};
      DuplicateQueryService::FilesResult loaded =
        useQueryHelper
          ? loadFilesWithDatabaseQueryHelper(
              filesRequest, DatabaseReadKind::BulkMark, readCoordinator)
          : duplicateFilesResolver(filesRequest);
      result.cancelled = loaded.cancelled;
      if (loaded.error.has_value())
      {
        result.errorMessage = loaded.error->message;
      }
      result.files = std::move(loaded.files);
      if (result.errorMessage.isEmpty() && result.files.size() > kMaxBulkMarkFilesPerGroup)
      {
        result.files.clear();
        result.errorMessage = QStringLiteral("Group exceeds the safe bulk mark limit of %1 files.")
                                .arg(kMaxBulkMarkFilesPerGroup);
      }
      return result;
    });
  m_bulkMarkWatcher.setFuture(future);
}

void AppController::onBulkMarkLoadFinished()
{
  BulkMarkResult result = m_bulkMarkWatcher.result();
  const bool reconciledIntent = result.reconciliationGeneration != 0
    && std::any_of(m_pendingReconciledMarks.cbegin(), m_pendingReconciledMarks.cend(),
      [&](const ReconciledMark& request) {
        return request.groupKey == result.groupKey
          && request.generation == result.reconciliationGeneration && request.bulkStarted;
      });
  logDuplicateGroupsDiagnostic(result.operationId, QStringLiteral("bulk_mark_load_finished"),
    {{QStringLiteral("group_key"), result.groupKey},
     {QStringLiteral("returned_count"), result.files.size()},
     {QStringLiteral("failed"), !result.errorMessage.isEmpty()},
     {QStringLiteral("cancelled"), result.cancelled},
     {QStringLiteral("generation"), static_cast<qint64>(result.generation)},
     {QStringLiteral("reconciliation_generation"), static_cast<qint64>(result.reconciliationGeneration)}});
  m_bulkMarkCancelToken.reset();
  const auto resumeVerification = qScopeGuard(
    [this]() {
      resumeManualCacheVerificationAfterForeground();
      if (!m_shuttingDown)
      {
        QTimer::singleShot(0, this, &AppController::applyReconciledMarks);
        QTimer::singleShot(0, this, &AppController::dispatchDuplicateReconciliation);
        if (m_scanStartDeferredForDatabaseReader)
        {
          QTimer::singleShot(0, this, &AppController::resumeDeferredScanStartAfterDatabaseReader);
        }
      }
    });
  const bool currentRequest = bulkMarkInProgress()
                              && result.groupKey == m_bulkMarkPendingGroupKey;
  setBulkMarkPendingGroupKey({});
  if (m_shuttingDown || result.cancelled)
  {
    if (!m_shuttingDown && reconciledIntent)
      finishReconciledMarks(result.groupKey, result.reconciliationGeneration,
        QStringLiteral("Loading the verified group was interrupted. No new files were marked. Retry Keep best."));
    return;
  }
  if (result.reconciliationGeneration != 0 && !reconciledIntent) return;
  const bool bulkResultStillActionable =
    m_databaseReady && m_resultsReadyForTrash && m_scanPhase == ScanPhase::Idle
    && !m_scanning && !m_scanFinishing && !m_partialPersistenceInProgress
    && !m_trashOperationInProgress && !m_trashRecoveryInProgress
    && m_durableScanRecoveryHealthy;
  if (
    !currentRequest || !bulkResultStillActionable || result.generation != m_bulkMarkGeneration
    || result.dataEpoch != m_dataEpoch || m_scanning || m_scanFinishing
    || findGroupByKey(result.groupKey) == nullptr)
  {
    if (reconciledIntent)
      finishReconciledMarks(result.groupKey, result.reconciliationGeneration,
        QStringLiteral("The group changed. Try Keep best again."));
    return;
  }
  applyBulkMarkResult(result, result.statusRevision == m_statusRevision);
  if (reconciledIntent)
  {
    const QString failure = !result.errorMessage.isEmpty()
      ? QStringLiteral("Couldn't load this group. No files were marked. Try Keep best again.")
      : result.files.size() < 2
        ? QStringLiteral("This group no longer has duplicates. Nothing was marked.")
        : QString{};
    if (!result.errorMessage.isEmpty())
    {
      qCWarning(dedup::diagnostics::database).noquote()
        << "Could not load the verified group:" << result.errorMessage;
    }
    const auto cursor = m_duplicateReconciliationCursors.constFind(result.groupKey);
    if (failure.isEmpty() && cursor != m_duplicateReconciliationCursors.cend()
        && (cursor->changedFilesRemoved > 0 || cursor->missingFilesRemoved > 0
            || cursor->excludedFilesRemoved > 0))
    {
      const bool hadChangedOrMissing =
        cursor->changedFilesRemoved > 0 || cursor->missingFilesRemoved > 0;
      const QString prefix =
        hadChangedOrMissing && cursor->excludedFilesRemoved > 0
          ? QStringLiteral("Some files changed, went missing, or were in a skipped folder.")
          : (hadChangedOrMissing
               ? QStringLiteral("Some files changed or went missing.")
               : QStringLiteral("Some files were in a skipped folder."));
      setStatus(QStringLiteral("%1 Marked %2 of %3.")
        .arg(prefix)
        .arg(std::count_if(result.files.cbegin(), result.files.cend(),
          [this](const auto& file) { return isPathMarkedForTrash(file.path); }))
        .arg(countPhraseForStatus(result.files.size(), QStringLiteral("file"),
                                  QStringLiteral("files"))));
    }
    finishReconciledMarks(result.groupKey, result.reconciliationGeneration, failure);
  }
}

void AppController::setBulkMarkPendingGroupKey(QString groupKey)
{
  if (m_bulkMarkPendingGroupKey == groupKey)
  {
    return;
  }
  m_bulkMarkPendingGroupKey = std::move(groupKey);
  emit bulkMarkStateChanged();
}

void AppController::applyBulkMarkResult(const BulkMarkResult& result, const bool publishStatus)
{
  const auto publish = [this, publishStatus](const QString& message) {
    if (publishStatus)
    {
      setStatus(message);
    }
  };
  if (!result.errorMessage.isEmpty())
  {
    publish(QStringLiteral("Bulk mark failed: %1").arg(result.errorMessage));
    return;
  }
  // The helper request includes one overflow sentinel so a group with more
  // than the safe actionable limit can be rejected without truncating it.
  // Keep this final guard at the mutation boundary as well: tests and future
  // resolver implementations may bypass the disposable helper, but must
  // never bypass the 10,000-file safety limit.
  if (result.files.size() > kMaxBulkMarkFilesPerGroup)
  {
    publish(QStringLiteral("Bulk mark failed: Group exceeds the safe bulk mark limit of %1 files.")
              .arg(kMaxBulkMarkFilesPerGroup));
    return;
  }
  if (result.files.isEmpty())
  {
    publish(QStringLiteral("Selected duplicate group has no files to mark."));
    return;
  }

  QStringList groupPaths;
  groupPaths.reserve(result.files.size());
  for (const dedup::DuplicateFile& file : result.files)
  {
    if (!file.path.isEmpty())
    {
      groupPaths.push_back(file.path);
    }
  }
  pruneGroupCacheToActiveSelection(m_finalFilesByGroup, m_selectedGroupKey, result.groupKey);
  pruneGroupCacheToActiveSelection(m_fullFilesByGroup, m_selectedGroupKey, result.groupKey);
  pruneGroupCacheToActiveSelection(
    m_groupPathsByKey, m_selectedGroupKey, result.groupKey, m_groupMarkStateByKey);
  pruneGroupCacheToActiveSelection(
    m_recommendedKeepPathByGroupKey, m_selectedGroupKey, result.groupKey, m_groupMarkStateByKey);
  m_groupPathsByKey.insert(result.groupKey, groupPaths);

  auto setMarked = [&](const dedup::DuplicateFile& file, bool shouldMark) {
    const QString& path = file.path;
    const QString pathKey = markKeyForPath(path);
    if (pathKey.isEmpty())
    {
      return 0;
    }

    if (shouldMark)
    {
      // Both callers probe canTrashPath before asking to mark; do not probe twice.
      return upsertMarkedForTrash(path, file.sizeBytes) ? 1 : 0;
    }

    return removeMarkedForTrashByKey(pathKey) ? 1 : 0;
  };

  int changed = 0;
  int affectedFiles = 0;
  QString status;
  TrashCapabilityMemo trashCapabilityMemo;

  switch (result.mode)
  {
    case BulkMarkMode::SetGroupMarked: {
      for (const dedup::DuplicateFile& file : result.files)
      {
        if (!file.path.isEmpty())
        {
          if (result.marked && !canTrashPath(file.path, &trashCapabilityMemo))
          {
            continue;
          }
          affectedFiles += 1;
          changed += setMarked(file, result.marked);
        }
      }
      if (result.marked)
      {
        status =
          affectedFiles == 0
            ? QStringLiteral("This group contains no files eligible for Recycle Bin actions.")
          : changed == 0
            ? QStringLiteral("All trashable files in the group are already marked.")
            : QStringLiteral("Marked %1 trashable file(s) in group.").arg(affectedFiles);
      }
      else
      {
        status = changed == 0
                   ? QStringLiteral("No marked files in this group.")
                   : QStringLiteral("Cleared trash marks for %1 file(s) in group.").arg(changed);
      }
      break;
    }
    case BulkMarkMode::MarkAllFiles: {
      status = QStringLiteral("At least one copy must stay. Use Mark Others (Keep Best Oldest).");
      break;
    }
    case BulkMarkMode::AutoKeepOldest: {
      if (result.files.size() < 2)
      {
        publish(QStringLiteral("Selected group has fewer than 2 files. Nothing to auto-mark."));
        return;
      }

      QVector<dedup::DuplicateFile> trashableFiles;
      trashableFiles.reserve(result.files.size());
      QSet<QString> trashableKeys; // Probe each file once; the marking loop reuses it.
      for (const dedup::DuplicateFile& file : result.files)
      {
        if (canTrashPath(file.path, &trashCapabilityMemo))
        {
          trashableFiles.push_back(file);
          trashableKeys.insert(markKeyForPath(file.path));
        }
      }
      if (trashableFiles.isEmpty())
      {
        publish(QStringLiteral(
          "Auto-mark skipped because this group contains no trashable local files."));
        return;
      }

      const QString keepPath = dedup::recommendedKeepPath(trashableFiles);
      const QString keepKey = markKeyForPath(keepPath);
      if (keepKey.isEmpty())
      {
        publish(QStringLiteral("Auto-mark failed because no keep candidate was available."));
        return;
      }

      const dedup::DuplicateFile* keepFile = nullptr;
      for (const dedup::DuplicateFile& file : result.files)
      {
        if (markKeyForPath(file.path) == keepKey)
        {
          keepFile = &file;
          break;
        }
      }
      if (keepFile == nullptr)
      {
        publish(QStringLiteral(
          "Auto-mark failed because the keep candidate is not in the loaded group."));
        return;
      }

      const QVector<dedup::DuplicateFileRank> ranking = dedup::rankOldestCandidates(result.files);
      int keepIndex = -1;
      for (int index = 0; index < result.files.size(); ++index)
      {
        if (markKeyForPath(result.files.at(index).path) == keepKey)
        {
          keepIndex = index;
          break;
        }
      }
      const dedup::DuplicateFileRank keepMeta =
        keepIndex >= 0 ? ranking.at(keepIndex) : dedup::DuplicateFileRank{};

      m_recommendedKeepPathByGroupKey.insert(result.groupKey, keepKey);

      int markedFiles = 0;
      for (const dedup::DuplicateFile& file : result.files)
      {
        const QString pathKey = markKeyForPath(file.path);
        if (pathKey.isEmpty())
        {
          continue;
        }
        const bool shouldMark = pathKey != keepKey && trashableKeys.contains(pathKey);
        changed += setMarked(file, shouldMark);
        if (shouldMark)
        {
          markedFiles += 1;
        }
      }

      if (changed == 0)
      {
        status = QStringLiteral("Auto-mark is already up to date. Keeping \"%1\" unmarked.")
                   .arg(fileNameFromPath(keepFile->path));
      }
      else if (keepMeta.confidence.compare(QStringLiteral("High"), Qt::CaseInsensitive) == 0)
      {
        status = QStringLiteral("Auto-marked %1 file(s). Kept \"%2\" as the oldest file.")
                   .arg(markedFiles)
                   .arg(fileNameFromPath(keepFile->path));
      }
      else
      {
        status = QStringLiteral(
                   "Auto-marked %1 file(s). Kept \"%2\" "
                   "(oldest confidence: %3).")
                   .arg(markedFiles)
                   .arg(fileNameFromPath(keepFile->path))
                   .arg(keepMeta.confidence);
      }
      break;
    }
  }

  if (changed > 0)
  {
    notifyMarkedForTrashChanged();
  }
  if (result.groupKey == m_selectedGroupKey)
  {
    for (auto& [key, bucket] : m_selectedLocationBuckets)
    {
      Q_UNUSED(key);
      bucket->summary.markedCount = 0;
    }
    for (const dedup::DuplicateFile& file : result.files)
    {
      if (!isPathMarkedForTrash(file.path))
      {
        continue;
      }
      const auto locationKey =
        dedup::binaryPathKeyForDatabase(QStringView(parentPathFromPath(file.path)));
      if (!locationKey)
      {
        continue;
      }
      auto bucket = m_selectedLocationBuckets.find(QString::fromLatin1(locationKey->toHex()));
      if (bucket != m_selectedLocationBuckets.end() && bucket->second != nullptr)
      {
        bucket->second->summary.markedCount += 1;
      }
    }
    for (auto& [key, bucket] : m_selectedLocationBuckets)
    {
      Q_UNUSED(key);
      rebuildSelectedLocationFileRows(*bucket);
    }
    rebuildSelectedLocationBucketRows();
    if (result.mode == BulkMarkMode::AutoKeepOldest)
    {
      rebuildSelectedFiles();
    }
    else
    {
      refreshMarkedStateInSelectedVariants();
    }
  }
  refreshMarkedStateForGroup(result.groupKey, &trashCapabilityMemo);
  refreshGroupVariantForKey(result.groupKey);
  publish(status);
}
