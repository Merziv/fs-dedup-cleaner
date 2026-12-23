#include "AppController.h"
#include "AppControllerInternal.h"

#include "DatabaseRelocationHelperClient.h"
#include "DatabaseSchema.h"
#include "DbWriteCoordinator.h"
#include "Diagnostics.h"
#include "DurableScanState.h"
#include "FileIdentityQt.h"
#include "MaintenanceService.h"
#include "PathUtils.h"

#include <QtConcurrent/QtConcurrent>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QMetaObject>
#include <QtCore/QPointer>
#include <QtCore/QPromise>
#include <QtCore/QSaveFile>
#include <QtCore/QScopeGuard>
#include <QtCore/QSettings>
#include <QtCore/QStorageInfo>
#include <QtCore/QTimeZone>
#include <QtCore/QUuid>
#include <QtCore/QVariantMap>
#include <QtGui/QDesktopServices>
#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

using app_controller_internal::kBackgroundMaintenanceCompletedPassDelayMs;
using app_controller_internal::releaseDatabaseReadBarrierSession;
using app_controller_internal::storagePathsEqual;

namespace {

constexpr int kScanCacheResetWriterCloseBudgetMs = 50;

constexpr int kScanCacheResetReaderRetryDelayMs = 250;

constexpr int kScanCacheResetReviewMarkerVersion = 1;

QString scanCacheResetReviewMarkerDirectoryPath(const QString& profileStatePath)
{
  return QDir(QFileInfo(profileStatePath).absolutePath())
    .filePath(QStringLiteral(".fs-dedup-cleaner-profile-state"));
}

QString scanCacheResetReviewMarkerPath(const QString& profileStatePath)
{
  const QFileInfo profileInfo(profileStatePath);
  return QDir(scanCacheResetReviewMarkerDirectoryPath(profileStatePath))
    .filePath(profileInfo.fileName() + QStringLiteral(".scan-cache-reset-review"));
}

QString normalizedReviewPath(const QString& path)
{
  return QDir::cleanPath(QFileInfo(path).absoluteFilePath());
}

bool checkpointDatabaseForRelocation(
  const QString& databasePath,
  QString* errorMessage,
  const std::atomic_bool* cancellationToken = nullptr)
{
  auto parentLease = dedup::inspectPhysicalDirectoryForNamespaceLease(
    dedup::nativePath(QFileInfo(databasePath).absolutePath()));
  if (!parentLease)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("Cannot retain the source database namespace for checkpointing.");
    }
    return false;
  }
  auto sourceLease = dedup::inspectPhysicalFile(
    dedup::nativePath(databasePath), {}, dedup::FileContentLeaseMode::NoDeleteSharing);
  if (!sourceLease)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("Cannot bind the source database for checkpointing.");
    }
    return false;
  }
  const auto sourceIdentity = dedup::DatabaseStorageManifest::capturePhysicalIdentity(
    databasePath, false);
  const auto parentIdentity = dedup::DatabaseStorageManifest::capturePhysicalIdentity(
    QFileInfo(databasePath).absolutePath(), true);
  if (!sourceIdentity || !parentIdentity)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("Cannot bind the source database identity for checkpointing.");
    }
    return false;
  }

  dedup::DatabaseRelocationHelperRequest request;
  request.operation = dedup::DatabaseRelocationHelperOperation::Checkpoint;
  request.sourceDatabasePath = databasePath;
  request.identityAuthorization.sourceDatabaseIdentity = *sourceIdentity;
  request.identityAuthorization.sourceParentIdentity = *parentIdentity;
  const auto result = dedup::DatabaseRelocationHelperClient().run(request, cancellationToken);
  if (!result.success && errorMessage != nullptr)
  {
    *errorMessage = result.errorMessage;
  }
  return result.success;
}

}  // namespace

bool AppController::scanIndexResetRequired() const
{
  return m_scanIndexResetRequired;
}

bool AppController::scanIndexResetInProgress() const
{
  return m_scanIndexResetInProgress;
}

bool AppController::scanCacheResetReviewRequired() const
{
  return m_scanCacheResetReviewRequired;
}

qint64 AppController::scanIndexCacheBytes() const
{
  return m_scanIndexCacheBytes;
}

int AppController::scanIndexSourceSchemaVersion() const
{
  return m_scanIndexSourceSchemaVersion;
}

void AppController::loadScanCacheResetReviewState()
{
  const QString markerPath = scanCacheResetReviewMarkerPath(m_profileStatePath);
  QFile marker(markerPath);
  if (!marker.exists())
  {
    return;
  }

  // A crash can leave this marker before or during the cache replacement. If it is malformed or
  // unreadable, still require the review, because the cache may have moved.
  if (!marker.open(QIODevice::ReadOnly))
  {
    m_scanCacheResetReviewRequired = true;
    return;
  }
  QJsonParseError parseError;
  const QJsonDocument document = QJsonDocument::fromJson(marker.readAll(), &parseError);
  if (parseError.error != QJsonParseError::NoError || !document.isObject())
  {
    m_scanCacheResetReviewRequired = true;
    return;
  }
  const QJsonObject object = document.object();
  const QString markerProfilePath = object.value(QStringLiteral("profile_state_path")).toString();
  if (object.value(QStringLiteral("version")).toInt() != kScanCacheResetReviewMarkerVersion
      || !object.value(QStringLiteral("required")).toBool()
      || markerProfilePath.isEmpty()
      || normalizedReviewPath(markerProfilePath)
           != normalizedReviewPath(m_profileStatePath))
  {
    m_scanCacheResetReviewRequired = true;
    return;
  }
  m_scanCacheResetReviewRequired = true;
}

bool AppController::persistScanCacheResetReviewState(
  const bool required,
  QString* errorMessage) const
{
  const QString markerPath = scanCacheResetReviewMarkerPath(m_profileStatePath);
  auto setError = [errorMessage](const QString& detail) {
    if (errorMessage != nullptr)
    {
      *errorMessage = detail;
    }
  };

  if (!required)
  {
    if (!QFileInfo::exists(markerPath))
    {
      return true;
    }
    if (!QFile::remove(markerPath))
    {
      setError(QStringLiteral("The scan-cache review marker could not be removed."));
      return false;
    }
    return true;
  }

  const QString markerDirectory = scanCacheResetReviewMarkerDirectoryPath(m_profileStatePath);
  if (!QDir().mkpath(markerDirectory))
  {
    setError(
      QStringLiteral("The scan-cache review marker directory could not be created: %1")
        .arg(QDir::toNativeSeparators(markerDirectory)));
    return false;
  }
  QSaveFile marker(markerPath);
  if (!marker.open(QIODevice::WriteOnly))
  {
    setError(
      QStringLiteral("The scan-cache review marker could not be opened: %1")
        .arg(marker.errorString()));
    return false;
  }
  QJsonObject object;
  object.insert(QStringLiteral("version"), kScanCacheResetReviewMarkerVersion);
  object.insert(QStringLiteral("required"), true);
  object.insert(QStringLiteral("profile_state_path"), normalizedReviewPath(m_profileStatePath));
  object.insert(QStringLiteral("database_path"), normalizedReviewPath(m_database.databasePath()));
  object.insert(
    QStringLiteral("written_ms"), QDateTime::currentDateTimeUtc().toMSecsSinceEpoch());
  const QByteArray payload = QJsonDocument(object).toJson(QJsonDocument::Compact);
  if (marker.write(payload) != payload.size() || !marker.commit())
  {
    const QString detail = marker.errorString();
    setError(
      detail.isEmpty()
        ? QStringLiteral("The scan-cache review marker could not be committed.")
        : QStringLiteral("The scan-cache review marker could not be committed: %1").arg(detail));
    return false;
  }
  return true;
}

QString AppController::databasePath() const
{
  return m_database.databasePath();
}

QString AppController::databaseDirectory() const
{
  return m_database.databasePath().isEmpty() ? QString()
                                              : QFileInfo(m_database.databasePath()).absolutePath();
}

bool AppController::databaseLocationIsDefault() const
{
  return !m_defaultDatabasePath.isEmpty()
         && storagePathsEqual(m_database.databasePath(), m_defaultDatabasePath);
}

qint64 AppController::databaseFootprintBytes() const
{
  return dedup::DatabaseStorageManifest::databaseFootprintBytes(m_database.databasePath());
}

qint64 AppController::databaseWalBytes() const
{
  const dedup::WalFileSizeResult wal =
    dedup::DurableScanState::inspectWalFileSize(m_database.databasePath());
  return wal.known ? wal.bytes : qint64{-1};
}

QString AppController::databaseWalCheckpointStatus() const
{
  return m_databaseWalCheckpointStatus;
}

QString AppController::databaseFilesystem() const
{
  return m_databaseFilesystem;
}

qint64 AppController::databaseFreeBytes() const
{
  return m_databaseFreeBytes;
}

bool AppController::databaseFreeBytesValid() const
{
  return m_databaseFreeBytes >= 0;
}

qint64 AppController::minimumFreeDiskSpaceBytes() const
{
  return m_minimumFreeDiskSpaceBytes;
}

double AppController::minimumFreeDiskSpaceGiB() const
{
  constexpr double kBytesPerGiB = 1024.0 * 1024.0 * 1024.0;
  return static_cast<double>(m_minimumFreeDiskSpaceBytes) / kBytesPerGiB;
}

double AppController::minimumFreeDiskSpaceMinGiB() const
{
  constexpr double kBytesPerGiB = 1024.0 * 1024.0 * 1024.0;
  return static_cast<double>(dedup::kMinDatabaseFreeSpaceReserveBytes) / kBytesPerGiB;
}

double AppController::minimumFreeDiskSpaceMaxGiB() const
{
  constexpr double kBytesPerGiB = 1024.0 * 1024.0 * 1024.0;
  return static_cast<double>(dedup::kMaxDatabaseFreeSpaceReserveBytes) / kBytesPerGiB;
}

double AppController::minimumFreeDiskSpaceSliderMinGiB() const
{
  return dedup::kDatabaseFreeSpaceSliderMinGiB;
}

double AppController::minimumFreeDiskSpaceSliderMaxGiB() const
{
  return dedup::kDatabaseFreeSpaceSliderMaxGiB;
}

bool AppController::databaseFreeSpaceBelowMinimum() const
{
  return databaseFreeBytesValid() && m_databaseFreeBytes < m_minimumFreeDiskSpaceBytes;
}

QString AppController::lowFreeDiskSpaceScanBlockReason() const
{
  if (!databaseFreeSpaceBelowMinimum())
  {
    return {};
  }
  return QStringLiteral(
           "Not enough free disk space on the database drive (%1 free; at least %2 required). "
           "Free up space or lower the limit in Settings.")
    .arg(formatBytesForUi(m_databaseFreeBytes), formatBytesForUi(m_minimumFreeDiskSpaceBytes));
}

void AppController::setMinimumFreeDiskSpaceGiB(const double gib)
{
  if (!std::isfinite(gib))
  {
    return;
  }
  constexpr qint64 kBytesPerMiB = 1024LL * 1024LL;
  constexpr double kMiBPerGiB = 1024.0;
  const double boundedGiB =
    std::clamp(gib, minimumFreeDiskSpaceMinGiB(), minimumFreeDiskSpaceMaxGiB());
  const qint64 mebibytes = static_cast<qint64>(std::llround(boundedGiB * kMiBPerGiB));
  const qint64 bytes =
    dedup::DurableScanState::clampDatabaseFreeSpaceReserveBytes(mebibytes * kBytesPerMiB);
  if (bytes == m_minimumFreeDiskSpaceBytes)
  {
    return;
  }

  m_minimumFreeDiskSpaceBytes = bytes;
  dedup::DurableScanState::setDatabaseFreeSpaceReserveBytes(bytes);
  QSettings settings;
  settings.setValue(QStringLiteral("Storage/MinimumFreeDiskSpaceBytes"), bytes);
  settings.sync();

  if (!databaseFreeSpaceBelowMinimum())
  {
    if (m_scanStartPhase == ScanStartPhase::Blocked && m_scanStartBlockedByLowDiskSpace)
    {
      m_scanStartBlockedByLowDiskSpace = false;
      setScanStartState(ScanStartPhase::Idle);
    }
    if (m_statusMessage.startsWith(QStringLiteral("Not enough free disk space")))
    {
      if (!m_scanning)
      {
        setStatus(QStringLiteral("Ready"));
      }
      else if (
        m_scanPauseState == ScanPauseState::Paused
        || m_scanPauseState == ScanPauseState::Pausing)
      {
        setStatus(
          m_scanPauseState == ScanPauseState::Pausing
            ? QStringLiteral("Pausing...")
            : QStringLiteral("Scan paused. Resume to continue."));
      }
    }
  }
  emit minimumFreeDiskSpaceChanged();
  if (!m_database.databasePath().isEmpty())
  {
    scheduleDatabaseStorageMetricsRefresh(true);
  }
}

QString AppController::profileStatePath() const
{
  return m_profileStatePath;
}

QString AppController::profileStateDirectory() const
{
  return m_profileStatePath.isEmpty() ? QString()
                                      : QFileInfo(m_profileStatePath).absolutePath();
}

qint64 AppController::profileStateFootprintBytes() const
{
  qint64 bytes = 0;
  for (const QString& path : {
         m_profileStatePath,
         m_profileStatePath + QStringLiteral("-wal"),
         m_profileStatePath + QStringLiteral("-shm"),
       })
  {
    const QFileInfo info(path);
    if (info.isFile() && info.size() > 0 && bytes <= std::numeric_limits<qint64>::max() - info.size())
    {
      bytes += info.size();
    }
  }
  return bytes;
}

bool AppController::profileStateReady() const
{
  return m_profileStateHealth.ready;
}

QString AppController::profileStateError() const
{
  return m_profileStateHealth.errorMessage;
}

QString AppController::inactiveDatabaseBackupPath() const
{
  return m_inactiveDatabaseBackupPath;
}

QString AppController::databaseStorageNotice() const
{
  return m_databaseStorageNotice;
}

void AppController::dismissDatabaseStorageNotice()
{
  // Dismiss the notice for this backup only. A later activation that keeps another database shows
  // it again.
  m_databaseStorageNoticeDismissedBackupPath = m_inactiveDatabaseBackupPath;
  updateDatabaseStorageNotice();
}

void AppController::updateDatabaseStorageNotice()
{
  // Comes from the backup record in the manifest, which survives restarts. backgroundCleanupInfo
  // can be replaced by maintenance at any time.
  const bool dismissed =
    !m_databaseStorageNoticeDismissedBackupPath.isEmpty()
    && storagePathsEqual(m_inactiveDatabaseBackupPath, m_databaseStorageNoticeDismissedBackupPath);
  const QString notice =
    m_inactiveDatabaseBackupPath.isEmpty() || dismissed
      ? QString()
      : QStringLiteral("Previous database retained as an inactive backup at '%1'.")
          .arg(m_inactiveDatabaseBackupPath);
  if (notice == m_databaseStorageNotice)
  {
    return;
  }
  m_databaseStorageNotice = notice;
  emit databaseStorageNoticeChanged();
}

bool AppController::databaseLocationAvailable() const
{
  return !m_scanCacheResetDrainActive && !m_scanCacheResetReinitializationPending
         && (m_databaseReady || m_databaseInitializing || databaseStorageOperationInProgress());
}

bool AppController::databaseStorageOperationInProgress() const
{
  return m_databaseStorageWatcher.isRunning()
         || m_pendingDatabaseStorageActivation.has_value()
         || m_databaseStoragePhase != DatabaseStoragePhase::Idle;
}

int AppController::databaseStoragePhase() const
{
  return static_cast<int>(m_databaseStoragePhase);
}

QString AppController::databaseStorageStage() const
{
  return m_databaseStorageStage;
}

double AppController::databaseStorageProgress() const
{
  return m_databaseStorageProgress;
}

QString AppController::databaseStorageError() const
{
  return m_databaseStorageError;
}

bool AppController::databaseStorageCancellable() const
{
  return databaseStorageOperationInProgress() && m_databaseStorageCancellable;
}

bool AppController::canChangeDatabaseLocation() const
{
  return databaseLocationBlockReason().isEmpty();
}

QString AppController::databaseLocationBlockReason() const
{
  if (m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending)
  {
    return QStringLiteral("Wait for the confirmed scan-cache reset to finish.");
  }
  if (databaseStorageOperationInProgress() || m_databaseCandidateWatcher.isRunning())
  {
    return QStringLiteral("Wait for the current database storage operation to finish.");
  }
  if (storageMaintenanceInProgress())
  {
    return QStringLiteral("Wait for storage maintenance to finish.");
  }
  if (m_directoryIssueRetryInProgress || m_directoryIssueRetryWatcher.isRunning())
  {
    return QStringLiteral("Wait for directory issue repair to finish.");
  }
  if (!m_databaseReady || m_databaseInitializing)
  {
    if (!m_databaseInitializing && !m_databaseStorageError.isEmpty())
    {
      return {};
    }
    return QStringLiteral("Wait for database initialization or recovery to finish.");
  }
  if (m_scanIndexResetRequired || m_scanIndexResetInProgress)
  {
    return QStringLiteral("Complete the required scan-index reset first.");
  }
  if (m_manualCacheVerification
      && (m_cacheVerificationState == CacheVerificationState::Preparing
          || m_cacheVerificationState == CacheVerificationState::Running
          || m_cacheVerificationState == CacheVerificationState::Pausing
          || m_cacheVerificationState == CacheVerificationState::Paused
          || m_cacheVerificationState == CacheVerificationState::Cancelling))
  {
    return QStringLiteral(
      "Cancel full cache verification and wait for its durable boundary before changing the database location.");
  }
  if (
    m_scanning || m_scanFinishing || m_partialPersistenceInProgress || m_scanWatcher.isRunning()
    || m_scanStartPendingAfterCleanup || m_excludedWorkRepairWatcher.isRunning())
  {
    return QStringLiteral(
      "Stop the scan or scan preparation and wait for committed results to reload first.");
  }
  if (
    m_trashOperationInProgress || m_trashRecoveryInProgress
    || m_trashHistoryAcknowledgementInProgress)
  {
    return QStringLiteral("Wait for Recycle Bin work and recovery to finish.");
  }
  if (!m_trashRecoveryHealthy || m_unresolvedTrashHistoryCount > 0)
  {
    return QStringLiteral(
      "Resolve or acknowledge unfinished Recycle Bin recovery history before moving the database.");
  }
  if (m_backgroundCleanupInProgress || m_backgroundCleanupWatcher.isRunning())
  {
    return QStringLiteral("Wait for database maintenance to finish.");
  }
  if (storageMaintenanceInProgress())
  {
    return QStringLiteral("Wait for storage maintenance to finish.");
  }
  if (!databaseReadersIdle())
  {
    return QStringLiteral("Wait for the current database query to finish.");
  }
  return {};
}

bool AppController::storageDiagnosticsLoading() const
{
  return m_storageDiagnosticsLoading || m_storageDiagnosticsWatcher.isRunning();
}

bool AppController::canRefreshStorageDiagnostics() const
{
  // Storage diagnostics open a reader and can hold the WAL barrier long enough to starve a scan.
  // Keep them out of scanning, its preparation and the final reload. A request made then is kept
  // and started after the scan.
  return !m_shuttingDown && !m_shutdownIrreversible && !m_controlledShutdownRequested
         && !m_databaseInitializing && !m_scanCacheResetDrainActive
         && !m_scanCacheResetReinitializationPending && !m_scanning && !m_scanFinishing
         && !m_scanWatcher.isRunning() && !m_partialPersistenceInProgress
         && !m_scanResultsReloadPending && !m_scanStartRequestPending
         && !m_scanStartPendingAfterCleanup && !m_excludedWorkRepairWatcher.isRunning()
         && !m_excludedWorkRepairCompletionPending && !databaseStorageOperationInProgress()
         && !storageMaintenanceInProgress() && !m_storageDiagnosticsLoading
         && !m_storageDiagnosticsWatcher.isRunning();
}

bool AppController::storageDiagnosticsAvailable() const
{
  return m_storageDiagnostics.available;
}

bool AppController::storageSummaryComplete() const
{
  return m_storageDiagnostics.summaryComplete;
}

bool AppController::storageDetailsRequested() const
{
  return m_storageDiagnostics.detailsRequested;
}

bool AppController::storageDetailsComplete() const
{
  return m_storageDiagnostics.detailsComplete;
}

qint64 AppController::storageMeasuredAtMs() const
{
  return m_storageDiagnostics.measuredAtMs;
}

bool AppController::storageCleanupSnapshotCurrent() const
{
  return m_storageCleanupObserved && m_storageCleanupDataEpoch == m_dataEpoch
    && m_storageCleanupScanGeneration == m_scanGeneration
    && m_storageCleanupPath == m_database.databasePath();
}

QString AppController::storageCleanupSummary() const
{
  if (storageMaintenanceInProgress()
      || (m_backgroundCleanupActiveStorageOnly
          && (m_backgroundCleanupInProgress || m_backgroundCleanupWatcher.isRunning())))
    return QStringLiteral("Running");
  if (!m_trashRecoveryHealthy || m_unresolvedTrashHistoryCount > 0)
    return QStringLiteral("Retaining recovery data");
  if (!storageMaintenanceCommonBlockReason(true).isEmpty())
    return QStringLiteral("Waiting for foreground work");
  if (storageCleanupSnapshotCurrent()
      && (!m_storageCleanupRetainedBlocker.isEmpty()
          || m_storageCleanupLastGc.blockedByLease
          || m_storageCleanupLastGc.blockedByUnresolvedIssues
          || m_storageCleanupLastGc.blockedByDependencies))
    return QStringLiteral("Retaining recovery data");
  if (m_storageDiagnosticsPath == m_database.databasePath()
      && m_storageDiagnosticsDataEpoch == m_dataEpoch
      && m_storageDiagnostics.retention.available)
  {
    for (const auto& session : m_storageDiagnostics.retention.sessions)
      if (session.reason != dedup::StorageRetentionReason::CleanupPending
          && session.reason != dedup::StorageRetentionReason::InspectionIncomplete)
        return QStringLiteral("Retaining recovery data");
  }
  if (storageCleanupSnapshotCurrent() && m_storageCleanupLastGc.blockedByWal)
    return QStringLiteral("Waiting for storage");
  return QStringLiteral("Ready");
}

QString AppController::storageCleanupDetail() const
{
  if (storageMaintenanceInProgress())
    return storageMaintenanceStage();
  if (m_backgroundCleanupActiveStorageOnly
      && (m_backgroundCleanupInProgress || m_backgroundCleanupWatcher.isRunning()))
    return QStringLiteral("Removing old scan data while the app is idle.");
  if (!m_trashRecoveryHealthy || m_unresolvedTrashHistoryCount > 0)
    return QStringLiteral("Unfinished Recycle Bin recovery is preserved.");
  const QString foreground = storageMaintenanceCommonBlockReason(true);
  if (!foreground.isEmpty())
    return foreground;
  if (storageCleanupSnapshotCurrent())
  {
    if (!m_storageCleanupRetainedBlocker.isEmpty())
      return m_storageCleanupRetainedBlocker;
    if (m_storageCleanupLastGc.blockedByUnresolvedIssues)
      return QStringLiteral("Old scan data is kept until Problems are resolved.");
    if (m_storageCleanupLastGc.blockedByLease)
      return QStringLiteral("A scan or recovery operation still owns this work.");
    if (m_storageCleanupLastGc.blockedByDependencies)
      return QStringLiteral("Related directory work must finish before cleanup can continue.");
    if (m_storageCleanupLastGc.blockedByWal)
      return QStringLiteral("Waiting for a safe database write boundary.");
    if (m_storageCleanupLastGc.completed)
      return QStringLiteral("Eligible old scan data has been cleared. Saved scans and recovery data are kept.");
  }
  return QStringLiteral("Old scan data is removed while idle. Inspect retained work for the current reasons.");
}

QVariantMap AppController::storageRetention() const
{
  const auto& page = m_storageDiagnostics.retention;
  const bool current = m_storageDiagnosticsPath == m_database.databasePath()
    && m_storageDiagnosticsDataEpoch == m_dataEpoch;
  const bool available = current && page.available
    && !(storageDiagnosticsLoading() && m_storageDiagnosticsActiveRetentionBeforeId >= 0);
  QVariantList rows;
  if (current)
  {
    for (const auto& session : page.sessions)
    {
      QString reason;
      switch (session.reason)
      {
        case dedup::StorageRetentionReason::CleanupPending:
          reason = QStringLiteral("Waiting for idle cleanup"); break;
        case dedup::StorageRetentionReason::CurrentScan:
          reason = QStringLiteral("Saved scan can be continued"); break;
        case dedup::StorageRetentionReason::ActiveLease:
          reason = QStringLiteral("Work is still owned by a scan or recovery operation"); break;
        case dedup::StorageRetentionReason::ScanIssues:
          reason = QStringLiteral("Unresolved Problems need this data"); break;
        case dedup::StorageRetentionReason::CompletionPending:
          reason = QStringLiteral("Scan completion or related work is not settled"); break;
        case dedup::StorageRetentionReason::RecoveryState:
          reason = QStringLiteral("Recovery state is preserved"); break;
        case dedup::StorageRetentionReason::InspectionIncomplete:
          reason = QStringLiteral("The bounded check could not establish a complete reason"); break;
      }
      rows.push_back(QVariantMap{
        {QStringLiteral("sessionId"), session.sessionId},
        {QStringLiteral("createdMs"), session.createdMs},
        {QStringLiteral("scopes"), session.scopes.join(QStringLiteral("\n"))},
        {QStringLiteral("moreScopes"), session.moreScopes},
        {QStringLiteral("reason"), reason},
        {QStringLiteral("hasIssues"), available && session.reason == dedup::StorageRetentionReason::ScanIssues},
        {QStringLiteral("issueScope"), session.scopes.value(0)},
        {QStringLiteral("canResume"), available && session.reason == dedup::StorageRetentionReason::CurrentScan
          && session.sessionId == m_directoryIssueSessionId
          && m_scanKind == ScanKind::ResumeBaseline && canRequestScanStart()}
      });
    }
  }
  return {{QStringLiteral("requested"), m_storageDiagnostics.retentionRequested},
          {QStringLiteral("available"), available},
          {QStringLiteral("loading"), storageDiagnosticsLoading()
            && m_storageDiagnosticsActiveRetentionBeforeId >= 0},
          {QStringLiteral("measuredAtMs"), page.measuredAtMs},
          {QStringLiteral("error"), current ? page.errorMessage
            : QStringLiteral("The cache changed. Refresh retained work.")},
          {QStringLiteral("moreAvailable"), available && page.moreAvailable},
          {QStringLiteral("nextBeforeSessionId"), page.nextBeforeSessionId},
          {QStringLiteral("rows"), rows}};
}

void AppController::invalidateStorageRetention()
{
  ++m_storageRetentionRevision;
  if (!m_storageDiagnostics.retentionRequested)
    return;
  m_storageDiagnostics.retention.available = false;
  m_storageDiagnostics.retention.errorMessage =
    QStringLiteral("This explanation is outdated. Refresh retained work.");
}

void AppController::recordStorageCleanupOutcome(
  const dedup::MaintenanceService::StorageSessionGcResult& result, const QString& retainedBlocker)
{
  if (!result.attempted)
    return;
  m_storageCleanupLastGc = result;
  m_storageCleanupRetainedBlocker = retainedBlocker.isEmpty() ? result.errorMessage : retainedBlocker;
  m_storageCleanupObserved = true;
  m_storageCleanupDataEpoch = m_dataEpoch;
  m_storageCleanupScanGeneration = m_scanGeneration;
  m_storageCleanupPath = m_database.databasePath();
  if (result.rowsRemoved > 0 || result.sessionsRetired > 0 || result.sessionsCleared > 0)
    invalidateStorageRetention();
  emit storageDiagnosticsChanged();
}

QString AppController::storageDiagnosticsUnavailableReason() const
{
  if (m_storageDiagnostics.available)
  {
    return {};
  }
  return m_storageDiagnostics.errorMessage.isEmpty()
           ? QStringLiteral("Storage diagnostics are unavailable.")
           : m_storageDiagnostics.errorMessage;
}

qint64 AppController::storageMainBytes() const
{
  return m_storageDiagnostics.mainBytes;
}

qint64 AppController::storageWalBytes() const
{
  return m_storageDiagnostics.walBytes;
}

qint64 AppController::storageShmBytes() const
{
  return m_storageDiagnostics.shmBytes;
}

qint64 AppController::storageJournalBytes() const
{
  return m_storageDiagnostics.journalBytes;
}

qint64 AppController::storagePageSize() const
{
  return m_storageDiagnostics.pageSize;
}

qint64 AppController::storagePageCount() const
{
  return m_storageDiagnostics.pageCount;
}

qint64 AppController::storageFreelistPages() const
{
  return m_storageDiagnostics.freelistPages;
}

qint64 AppController::storageAllocatedBytes() const
{
  return m_storageDiagnostics.allocatedBytes;
}

qint64 AppController::storageReclaimableBytes() const
{
  return m_storageDiagnostics.reclaimableBytes;
}

qint64 AppController::storageDiscoverySessions() const
{
  return m_storageDiagnostics.discoverySessions;
}

qint64 AppController::storageResumableSessions() const
{
  return m_storageDiagnostics.resumableSessions;
}

qint64 AppController::storageRetiredSessions() const
{
  return m_storageDiagnostics.retiredSessions;
}

qint64 AppController::storageDiscoverySpoolRows() const
{
  return m_storageDiagnostics.discoverySpoolRows;
}

qint64 AppController::storageDiscoveryFileRows() const
{
  return m_storageDiagnostics.discoveryFileRows;
}

qint64 AppController::storageDiscoveryDirectoryRows() const
{
  return m_storageDiagnostics.discoveryDirectoryRows;
}

qint64 AppController::storageValidationStateRows() const
{
  return m_storageDiagnostics.validationStateRows;
}

qint64 AppController::storageCanonicalFileRows() const
{
  return m_storageDiagnostics.canonicalFileRows;
}

QVariantList AppController::storageLargestObjects() const
{
  QVariantList rows;
  rows.reserve(m_storageDiagnostics.largestObjects.size());
  for (const DatabaseManager::StorageObjectFootprint& object :
       m_storageDiagnostics.largestObjects)
  {
    QVariantMap row;
    row.insert(QStringLiteral("name"), object.name);
    row.insert(QStringLiteral("type"), object.type);
    row.insert(QStringLiteral("bytes"), object.bytes);
    row.insert(QStringLiteral("rows"), object.rows);
    rows.push_back(row);
  }
  return rows;
}

QString AppController::storageObjectBreakdownError() const
{
  return m_storageDiagnostics.objectBreakdownError;
}

QString AppController::storageDiagnosticsError() const
{
  return m_storageDiagnostics.errorMessage;
}

bool AppController::storageMaintenanceInProgress() const
{
  return m_storageMaintenanceInProgress || m_storageMaintenanceWatcher.isRunning();
}

bool AppController::canCancelStorageOptimization() const
{
  return m_storageMaintenanceInProgress && !m_storageMaintenanceReinitializationPending
         && m_storageMaintenanceCancelToken
         && !m_storageMaintenanceCancelToken->load(std::memory_order_acquire);
}

void AppController::cancelStorageOptimization()
{
  if (!canCancelStorageOptimization())
    return;
  m_storageMaintenanceCancelToken->store(true, std::memory_order_release);
  m_storageMaintenanceStage = QStringLiteral("Stopping after the current safe boundary");
  emit storageMaintenanceChanged();
}

QString AppController::storageMaintenanceStage() const
{
  return m_storageMaintenanceStage;
}

QString AppController::storageMaintenanceError() const
{
  return m_storageMaintenanceError;
}

QString AppController::storageLastMaintenanceOutcome() const
{
  return m_storageLastMaintenanceOutcome;
}

QString AppController::storageMaintenanceTrashBlockReason() const
{
  if (m_trashOperationInProgress || m_trashMoveWatcher.isRunning()
      || m_trashRecoveryInProgress || m_trashRecoveryWatcher.isRunning()
      || m_trashHistoryAcknowledgementInProgress)
  {
    return QStringLiteral("Wait for Recycle Bin recovery or Trash work to finish.");
  }
  if (!m_trashRecoveryHealthy || m_unresolvedTrashHistoryCount > 0)
  {
    return QStringLiteral(
      "Resolve or acknowledge unfinished Recycle Bin recovery before changing storage.");
  }
  return {};
}

QString AppController::storageMaintenanceCommonBlockReason(
  const bool allowAutomaticCleanup, const bool ignoreOwnStorageMaintenance) const
{
  if (m_controlledShutdownRequested || m_shuttingDown || m_shutdownIrreversible)
    return QStringLiteral("The app is closing.");
  const bool automaticCleanup = allowAutomaticCleanup && !m_manualCacheVerification
    && !m_backgroundCleanupActiveManualSlice
    && (m_backgroundCleanupInProgress || m_backgroundCleanupWatcher.isRunning());
  if (databaseStorageOperationInProgress() || m_databaseCandidateWatcher.isRunning())
  {
    return QStringLiteral("Wait for the current database relocation to finish.");
  }
  if (!ignoreOwnStorageMaintenance && storageMaintenanceInProgress())
  {
    return QStringLiteral("Wait for storage maintenance to finish.");
  }
  if (m_directoryIssueRetryInProgress || m_directoryIssueRetryWatcher.isRunning())
  {
    return QStringLiteral("Wait for directory issue repair to finish.");
  }
  if (!m_databaseReady || m_databaseInitializing)
  {
    return QStringLiteral("Wait for database initialization or recovery to finish.");
  }
  if (m_scanIndexResetInProgress)
  {
    return QStringLiteral("Wait for the scan-cache reset to finish.");
  }
  if (
    m_manualCacheVerification
    && (m_cacheVerificationState == CacheVerificationState::Preparing
        || m_cacheVerificationState == CacheVerificationState::Running
        || m_cacheVerificationState == CacheVerificationState::Pausing
        || m_cacheVerificationState == CacheVerificationState::Paused
        || m_cacheVerificationState == CacheVerificationState::Cancelling))
  {
    return QStringLiteral("Wait for cache verification to finish.");
  }
  if ((m_cacheHealthVerificationInProgress && !automaticCleanup)
      || m_cacheHealthSummaryWatcher.isRunning())
  {
    return QStringLiteral("Wait for cache verification to finish.");
  }
  if (
    m_scanning || m_scanFinishing || m_partialPersistenceInProgress || m_scanWatcher.isRunning()
    || m_scanStartRequestPending || m_scanStartPendingAfterCleanup
    || m_excludedWorkRepairWatcher.isRunning() || m_excludedWorkRepairCompletionPending)
  {
    return QStringLiteral("Wait for the active scan or scan preparation to finish.");
  }
  const QString trashBlockReason = storageMaintenanceTrashBlockReason();
  if (!trashBlockReason.isEmpty())
  {
    return trashBlockReason;
  }
  if (!automaticCleanup
      && (m_backgroundCleanupInProgress || m_backgroundCleanupWatcher.isRunning()))
  {
    return QStringLiteral("Wait for database maintenance to finish.");
  }
  if (m_selectedFilesWaitingForMaintenance || m_pendingSelectedFilesLoad.valid
      || !databaseReadersIdle(automaticCleanup ? m_backgroundCleanupOperationId : QString{}))
  {
    return QStringLiteral("Wait for active database readers to finish.");
  }
  return {};
}

bool AppController::canResetScanCache() const
{
  return resetScanCacheBlockReason().isEmpty();
}

QString AppController::resetScanCacheBlockReason() const
{
  if (m_scanCacheResetReinitializationPending)
  {
    return QStringLiteral("Wait for the confirmed scan-cache reset to finish.");
  }
  const QString common = storageMaintenanceCommonBlockReason();
  if (!common.isEmpty())
  {
    // Candidate inspection can be cancelled and is drained once the user accepts the reset. A real
    // relocation/activation still blocks. The common gate returns the same reason for both, so tell
    // them apart here.
    if (m_databaseCandidateWatcher.isRunning() && !databaseStorageOperationInProgress()
        && common == QStringLiteral("Wait for the current database relocation to finish."))
    {
      return {};
    }
    // Reset stops active scans, verification, idle maintenance and readers itself, but only after
    // the user confirms. Relocation, Trash recovery, initialization and other exclusive operations
    // still block with their own reason.
    if (
      common == QStringLiteral("Wait for the active scan or scan preparation to finish.")
      || common == QStringLiteral("Wait for cache verification to finish.")
      || common == QStringLiteral("Wait for database maintenance to finish.")
      || common == QStringLiteral("Wait for active database readers to finish.")
      || (m_cacheOpenFailed
          && common == QStringLiteral("Wait for database initialization or recovery to finish.")))
    {
      return {};
    }
    return common;
  }
  if (m_scanIndexResetRequired)
  {
    // A required reset is the fix itself, so allow it once all other work is at a safe point.
    return {};
  }
  return {};
}

bool AppController::canOptimizeStorage() const
{
  return optimizeStorageBlockReason().isEmpty();
}

QString AppController::optimizeStorageBlockReason() const
{
  if (m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending)
  {
    return QStringLiteral("Wait for the confirmed scan-cache reset to finish.");
  }
  const QString common = storageMaintenanceCommonBlockReason(true);
  if (!common.isEmpty())
  {
    return common;
  }
  if (m_scanIndexResetRequired)
  {
    return QStringLiteral("Complete the required scan-cache reset first.");
  }
  if (!databaseFreeBytesValid())
  {
    return QStringLiteral(
      "Free-space information is unavailable; storage optimization is disabled until it can be measured.");
  }
  if (m_databaseFreeBytes < m_minimumFreeDiskSpaceBytes)
  {
    return QStringLiteral("At least %1 of free space is required for storage optimization.")
      .arg(formatBytesForUi(m_minimumFreeDiskSpaceBytes));
  }
  return {};
}

QString AppController::candidateDatabasePath() const
{
  return m_candidateDatabasePath;
}

bool AppController::candidateDatabaseExists() const
{
  return m_candidateDatabaseExists;
}

bool AppController::candidateDatabaseValid() const
{
  return m_candidateDatabaseValid;
}

QString AppController::candidateDatabaseWarning() const
{
  return m_candidateDatabaseWarning;
}

qint64 AppController::candidateDatabaseRequiredBytes() const
{
  return m_candidateDatabaseRequiredBytes;
}

bool AppController::candidateDatabaseMigrationAllowed() const
{
  return m_candidateDatabaseMigrationAllowed;
}

bool AppController::candidateDatabaseFreshAllowed() const
{
  return m_candidateDatabaseFreshAllowed;
}

qint64 AppController::candidateDatabaseMigrationRequiredBytes() const
{
  return m_candidateDatabaseMigrationRequiredBytes;
}

qint64 AppController::candidateDatabaseFreshRequiredBytes() const
{
  return m_candidateDatabaseFreshRequiredBytes;
}

void AppController::refreshDatabaseStorageMetrics()
{
  if (m_controlledShutdownRequested || m_scanCacheResetDrainActive
      || m_scanCacheResetReinitializationPending)
  {
    m_databaseStorageMetricsRefreshPending = false;
    m_databaseStorageMetricsTimer.stop();
    m_databaseStorageMetricsStaleTimer.stop();
    return;
  }
  const QString path = m_database.databasePath();
  if (path != m_databaseStorageMetricsPath)
  {
    m_databaseStorageMetricsPath = path;
    m_databaseFilesystem.clear();
    m_databaseFreeBytes = -1;
  }
  const auto location = dedup::DatabaseStorageManifest::resolve();
  m_inactiveDatabaseBackupPath =
    location ? location->inactiveBackupDatabasePath : QString();
  updateDatabaseStorageNotice();
  if (location)
    m_defaultDatabasePath = location->defaultDatabasePath;
  refreshProfileStateMetrics();
  emit databaseStorageChanged();
  scheduleDatabaseStorageMetricsRefresh(true);
}

void AppController::scheduleDatabaseStorageMetricsRefresh(const bool immediate)
{
  if (m_shuttingDown || m_shutdownIrreversible || m_controlledShutdownRequested
      || m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending)
  {
    m_databaseStorageMetricsRefreshPending = false;
    m_databaseStorageMetricsTimer.stop();
    m_databaseStorageMetricsStaleTimer.stop();
    return;
  }
  if (m_databaseStorageMetricsWatcher.isRunning()
      || m_databaseStorageMetricsCompletionPending)
  {
    m_databaseStorageMetricsRefreshPending = true;
    return;
  }
  if (immediate)
  {
    constexpr qint64 kMinimumProbeSpacingMs = 1000;
    if (m_databaseStorageMetricsLastProbeClock.isValid()
        && m_databaseStorageMetricsLastProbeClock.elapsed() < kMinimumProbeSpacingMs)
    {
      const int delayMs = static_cast<int>(qMax<qint64>(
        1, kMinimumProbeSpacingMs - m_databaseStorageMetricsLastProbeClock.elapsed()));
      if (!m_databaseStorageMetricsTimer.isActive()
          || m_databaseStorageMetricsTimer.remainingTime() > delayMs)
      {
        m_databaseStorageMetricsTimer.start(delayMs);
      }
      return;
    }
    m_databaseStorageMetricsTimer.stop();
    startDatabaseStorageMetricsProbe();
    return;
  }
  updateDatabaseStorageMetricsTimer();
}

void AppController::startDatabaseStorageMetricsProbe()
{
  if (m_shuttingDown || m_shutdownIrreversible || m_controlledShutdownRequested
      || m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending)
  {
    m_databaseStorageMetricsRefreshPending = false;
    m_databaseStorageMetricsTimer.stop();
    m_databaseStorageMetricsStaleTimer.stop();
    return;
  }
  if (m_databaseStorageMetricsWatcher.isRunning()
      || m_databaseStorageMetricsCompletionPending)
  {
    m_databaseStorageMetricsRefreshPending = true;
    return;
  }

  const QString databasePath = m_database.databasePath();
  const quint64 generation = ++m_databaseStorageMetricsGeneration;
  const quint64 dataEpoch = m_dataEpoch;
  m_databaseStorageMetricsLastProbeClock.restart();
  const bool active = m_scanning
                      || (m_backgroundCleanupInProgress && m_backgroundCleanupActiveManualSlice)
                      || databaseStorageOperationInProgress()
                      || m_databaseStorageMetricsVisible;
  m_databaseStorageMetricsStaleTimer.start(active ? 3000 : 35000);
  const DatabaseStorageMetricsResolver resolver = m_databaseStorageMetricsResolver;
  m_databaseStorageMetricsRefreshPending = false;
  m_databaseStorageMetricsCompletionPending = true;
  m_databaseStorageMetricsWatcher.setFuture(QtConcurrent::run(
    [databasePath, generation, dataEpoch, resolver]() {
      DatabaseStorageMetricsProbeResult result;
      result.generation = generation;
      result.dataEpoch = dataEpoch;
      result.databasePath = databasePath;
      if (resolver)
      {
        try
        {
          result.snapshot = resolver(databasePath);
        }
        catch (...)
        {
          result.snapshot = DatabaseStorageMetricsSnapshot{};
        }
      }
      return result;
    }));
}

void AppController::onDatabaseStorageMetricsProbeFinished()
{
  m_databaseStorageMetricsStaleTimer.stop();
  const DatabaseStorageMetricsProbeResult result = m_databaseStorageMetricsWatcher.result();
  m_databaseStorageMetricsCompletionPending = false;
  if (m_controlledShutdownRequested || m_scanCacheResetDrainActive
      || m_scanCacheResetReinitializationPending)
  {
    m_databaseStorageMetricsRefreshPending = false;
    m_databaseStorageMetricsTimer.stop();
    return;
  }
  const QString currentPath = m_database.databasePath();
  const bool accepted = result.generation == m_databaseStorageMetricsGeneration
                        && result.dataEpoch == m_dataEpoch
                        && result.databasePath == currentPath;
  if (accepted)
  {
    m_databaseStorageMetricsPath = currentPath;
    m_databaseFilesystem = result.snapshot.filesystem;
    m_databaseFreeBytes = result.snapshot.available
                            ? qMax<qint64>(0, result.snapshot.freeBytes)
                            : -1;
    if (!databaseFreeSpaceBelowMinimum())
    {
      if (m_scanStartPhase == ScanStartPhase::Blocked && m_scanStartBlockedByLowDiskSpace)
      {
        m_scanStartBlockedByLowDiskSpace = false;
        setScanStartState(ScanStartPhase::Idle);
      }
      if (m_statusMessage.startsWith(QStringLiteral("Not enough free disk space")))
      {
        if (!m_scanning)
        {
          setStatus(QStringLiteral("Ready"));
        }
        else if (
          m_scanPauseState == ScanPauseState::Paused
          || m_scanPauseState == ScanPauseState::Pausing)
        {
          setStatus(
            m_scanPauseState == ScanPauseState::Pausing
              ? QStringLiteral("Pausing...")
              : QStringLiteral("Scan paused. Resume to continue."));
        }
      }
    }
    emit databaseStorageChanged();
  }
  else if (!m_shuttingDown && !m_shutdownIrreversible)
  {
    // A probe for an older database path or data epoch says nothing about the current volume. Clear
    // the display now instead of showing an old free-space value while the next probe runs.
    m_databaseStorageMetricsPath = currentPath;
    m_databaseFilesystem.clear();
    m_databaseFreeBytes = -1;
    emit databaseStorageChanged();
    m_databaseStorageMetricsRefreshPending = true;
  }

  if (m_databaseStorageMetricsRefreshPending)
  {
    m_databaseStorageMetricsRefreshPending = false;
    QMetaObject::invokeMethod(
      this, &AppController::startDatabaseStorageMetricsProbe, Qt::QueuedConnection);
    return;
  }
  updateDatabaseStorageMetricsTimer();
}

void AppController::updateDatabaseStorageMetricsTimer()
{
  if (m_shuttingDown || m_shutdownIrreversible || m_controlledShutdownRequested
      || m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending)
  {
    m_databaseStorageMetricsTimer.stop();
    m_databaseStorageMetricsStaleTimer.stop();
    return;
  }
  constexpr int kActiveRefreshMs = 2000;
  constexpr int kIdleRefreshMs = 30000;
  const bool active = m_scanning
                      || (m_backgroundCleanupInProgress && m_backgroundCleanupActiveManualSlice)
                      || databaseStorageOperationInProgress()
                      || m_databaseStorageMetricsVisible;
  m_databaseStorageMetricsTimer.start(active ? kActiveRefreshMs : kIdleRefreshMs);
}

void AppController::setDatabaseStorageMetricsVisible(const bool visible)
{
  if (m_databaseStorageMetricsVisible == visible)
  {
    return;
  }
  m_databaseStorageMetricsVisible = visible;
  scheduleDatabaseStorageMetricsRefresh(visible);
  updateDatabaseStorageMetricsTimer();
}

void AppController::refreshStorageDiagnostics()
{
  requestStorageDiagnostics(true);
}

void AppController::refreshStorageSummary()
{
  requestStorageDiagnostics(false);
}

void AppController::inspectStorageRetention(const qint64 beforeSessionId)
{
  if (beforeSessionId >= 0)
    requestStorageDiagnostics(false, beforeSessionId);
}

void AppController::requestStorageDiagnostics(
  const bool includeDetails, const qint64 retentionBeforeSessionId)
{
  if (m_shuttingDown || m_shutdownIrreversible || m_controlledShutdownRequested
      || m_scanCacheResetDrainActive
      || m_scanCacheResetReinitializationPending)
  {
    return;
  }
  const bool explicitRequest = includeDetails || retentionBeforeSessionId >= 0;
  if (m_storageDiagnosticsWatcher.isRunning())
  {
    if (explicitRequest
        && (includeDetails != m_storageDiagnosticsActiveDetails
            || retentionBeforeSessionId != m_storageDiagnosticsActiveRetentionBeforeId))
    {
      m_storageDiagnosticsRefreshPending = true;
      m_storageDiagnosticsPendingDetails = includeDetails;
      m_storageDiagnosticsPendingRetentionBeforeId = retentionBeforeSessionId;
    }
    return;
  }
  if (!canRefreshStorageDiagnostics())
  {
    const bool scanBusy =
      m_scanning || m_scanFinishing || m_scanWatcher.isRunning()
      || m_partialPersistenceInProgress || m_scanResultsReloadPending
      || m_scanStartRequestPending || m_scanStartPendingAfterCleanup
      || m_excludedWorkRepairWatcher.isRunning() || m_excludedWorkRepairCompletionPending;
    const bool storageBusy =
      m_databaseInitializing || databaseStorageOperationInProgress()
      || storageMaintenanceInProgress();
    if (scanBusy || storageBusy)
    {
      m_storageDiagnosticsRefreshPending = true;
      if (explicitRequest)
      {
        m_storageDiagnosticsPendingDetails = includeDetails;
        m_storageDiagnosticsPendingRetentionBeforeId = retentionBeforeSessionId;
      }
      ++m_storageDiagnosticsGeneration;
      if (m_storageDiagnosticsCancelToken != nullptr)
      {
        m_storageDiagnosticsCancelToken->store(true, std::memory_order_release);
      }
      m_storageDiagnostics = dedup::MaintenanceService::StorageDiagnostics{};
      m_storageDiagnosticsPath = m_database.databasePath();
      m_storageDiagnosticsDataEpoch = m_dataEpoch;
      m_storageDiagnosticsLoading = m_storageDiagnosticsWatcher.isRunning();
      m_storageDiagnostics.errorMessage = scanBusy
                                           ? QStringLiteral(
                                               "Storage diagnostics will refresh when scanning is complete.")
                                           : QStringLiteral(
                                               "Storage diagnostics will refresh when the current cache operation is complete.");
      emit storageDiagnosticsChanged();
    }
    return;
  }
  // The latest explicit request wins; an automatic summary never replaces it.
  const bool usePending = m_storageDiagnosticsRefreshPending && !explicitRequest;
  const bool requestedDetails = usePending ? m_storageDiagnosticsPendingDetails : includeDetails;
  const qint64 requestedRetention = usePending
    ? m_storageDiagnosticsPendingRetentionBeforeId : retentionBeforeSessionId;
  m_storageDiagnosticsRefreshPending = false;
  m_storageDiagnosticsPendingDetails = false;
  m_storageDiagnosticsPendingRetentionBeforeId = -1;
  startStorageDiagnosticsLoad(requestedDetails, requestedRetention);
}

void AppController::beginScanCacheResetDrain()
{
  if (!m_scanCacheResetDrainActive)
  {
    m_scanCacheResetDrainActive = true;

    // A reset starts a new database. Advance the shared epoch once so every result that carries it,
    // maintenance and foreground queries included, is stale as soon as the user confirms.
    ++m_dataEpoch;
    invalidateGroupsSummary();
    ++m_selectedFilesLoadGeneration;
    ++m_duplicateGroupsLoadGeneration;
    ++m_partialResultsRefreshGeneration;
    ++m_bulkMarkGeneration;
    ++m_cacheHealthSummaryGeneration;
    ++m_directoryIssueLoadGeneration;
    ++m_directoryIssueCountGeneration;
    ++m_directoryIssueExclusionPreviewGeneration;
    ++m_directoryIssueCountProgressRevision;
    ++m_databaseCandidateGeneration;
    ++m_databaseStorageMetricsGeneration;
    ++m_sourceVolumeHealthGeneration;
    invalidateStorageDiagnosticsForDatabaseTransition();
    emit scanStartStateChanged();
    notifyDirectoryIssueActionsAllowedChanged();
    notifyCanMoveMarkedToTrashDependencyChanged();
    emit cacheHealthChanged();
    emit cacheVerificationChanged();
    emit databaseStorageChanged();
  }

  const auto cancel = [](const std::shared_ptr<std::atomic_bool>& token) {
    if (token)
    {
      token->store(true, std::memory_order_release);
    }
  };
  cancel(m_storageDiagnosticsCancelToken);
  cancel(m_selectedFilesLoadCancelToken);
  cancel(m_selectedLocationIndexCancelToken);
  cancel(m_selectedLocationPageCancelToken);
  cancel(m_duplicateGroupsLoadCancelToken);
  cancel(m_partialResultsRefreshCancelToken);
  cancel(m_excludedScopePruneCancelToken);
  cancel(m_bulkMarkCancelToken);
  cancel(m_duplicateReconciliationCancelToken);
  cancel(m_backgroundCleanupCancelToken);
  cancel(m_cacheHealthSummaryCancelToken);
  cancel(m_excludedWorkRepairCancelToken);
  cancel(m_databaseCandidateCancelToken);
  cancel(m_sourceVolumeHealthCancelToken);
  cancel(m_directoryIssuesLoadCancelToken);
  cancel(m_directoryIssueCountCancelToken);
  cancel(m_directoryIssueExclusionPreviewCancelToken);
  cancel(m_directoryIssueClearCancelToken);
  cancel(m_directoryIssueRetryCancelToken);

  cancelSelectedLocationQueries(true);
  m_pendingSelectedFilesLoad = SelectedFilesLoadRequest();
  m_pendingDuplicateGroupsLoad = DuplicateGroupsLoadRequest();
  m_partialResultsRefreshPending = false;
  m_pendingExcludedScopePruneScopes.clear();
  m_pendingSourceVolumeHealthLocators.clear();
  m_storageDiagnosticsRefreshPending = false;
  m_databaseStorageMetricsRefreshPending = false;
  m_databaseStorageMetricsTimer.stop();
  m_databaseStorageMetricsStaleTimer.stop();
  m_cacheHealthSummaryRefreshPending = false;
  m_directoryIssueDialogLoadPending = false;
  m_directoryIssueCountRefreshPending = false;
  m_directoryIssueLoading = false;
  m_directoryIssueExclusionPreviewLoading = false;
  m_pendingDirectoryIssueExclusionId = 0;
  m_pendingDirectoryIssueExclusionPath.clear();
  m_pendingDirectoryIssueExclusionAnchorScope.clear();
  m_pendingDirectoryIssueExclusionImpact = 0;
  m_pendingDirectoryIssueExclusionLocatorOnly = false;
  m_manualCacheVerificationYieldForForeground = false;
  m_manualCacheVerificationResumeAfterForeground = false;
  m_manualCacheVerificationResumeAfterAutomaticCleanup = false;
  m_manualCacheVerificationStartAfterSummary = false;
  m_manualCacheVerificationStartAfterRecovery = false;
  emit directoryIssuesChanged();
  emit directoryIssueExclusionPreviewChanged();
}

bool AppController::scanCacheResetDrainIdle() const
{
  return !m_storageDiagnosticsWatcher.isRunning() && !m_storageDiagnosticsLoading
         && !m_databaseCandidateWatcher.isRunning()
         && !m_databaseStorageMetricsWatcher.isRunning()
         && !m_databaseStorageMetricsCompletionPending
         && !m_databaseStorageMetricsRefreshPending
         && !m_sourceVolumeHealthWatcher.isRunning()
         && !m_sourceVolumeHealthCompletionPending
         && m_pendingSourceVolumeHealthLocators.isEmpty()
         && !m_excludedWorkRepairWatcher.isRunning()
         && !m_excludedWorkRepairCompletionPending
         && !m_selectedFilesLoadWatcher.isRunning()
         && !m_selectedFilesLoadCompletionPending
         && !m_selectedLocationIndexWatcher.isRunning()
         && !m_selectedLocationIndexCompletionPending
         && !m_selectedLocationPageWatcher.isRunning()
         && !m_selectedLocationPageCompletionPending
         && !m_duplicateGroupsLoadWatcher.isRunning()
         && !m_duplicateGroupsLoadCompletionPending
         && !m_partialResultsRefreshWatcher.isRunning()
         && !m_partialResultsRefreshCompletionPending
         && !m_excludedScopePruneWatcher.isRunning() && !m_bulkMarkWatcher.isRunning()
         && !m_cacheHealthSummaryWatcher.isRunning()
         && !m_duplicateReconciliationWatcher.isRunning()
         && !m_duplicateReconciliationCompletionPending
         && !m_directoryIssuesLoadWatcher.isRunning()
         && !m_directoryIssueCountWatcher.isRunning()
         && !m_directoryIssueExclusionPreviewWatcher.isRunning()
         && !m_directoryIssueClearWatcher.isRunning() && !m_directoryIssueClearInProgress
         && !m_directoryIssueRetryWatcher.isRunning() && !m_directoryIssueRetryInProgress;
}

void AppController::invalidateStorageDiagnosticsForDatabaseTransition()
{
  ++m_storageDiagnosticsGeneration;
  m_storageDiagnosticsPendingDetails = false;
  m_storageDiagnosticsPendingRetentionBeforeId = -1;
  m_storageCleanupObserved = false;
  if (m_storageDiagnosticsCancelToken != nullptr)
  {
    m_storageDiagnosticsCancelToken->store(true, std::memory_order_release);
  }
  m_storageDiagnostics = dedup::MaintenanceService::StorageDiagnostics{};
  m_storageDiagnosticsPath.clear();
  m_storageDiagnosticsDataEpoch = m_dataEpoch;
  m_storageDiagnosticsLoading = m_storageDiagnosticsWatcher.isRunning();
  emit storageDiagnosticsChanged();
}

void AppController::maybeStartDeferredStorageDiagnostics()
{
  if (!m_storageDiagnosticsRefreshPending || !canRefreshStorageDiagnostics())
  {
    return;
  }

  // Called only after the scan and reload have gone idle. Start directly, or an automatic
  // maintenance slice scheduled just now could take the reader lease first and leave the user's
  // refresh waiting.
  const bool includeDetails = m_storageDiagnosticsPendingDetails;
  const qint64 retentionBeforeSessionId = m_storageDiagnosticsPendingRetentionBeforeId;
  m_storageDiagnosticsRefreshPending = false;
  m_storageDiagnosticsPendingDetails = false;
  m_storageDiagnosticsPendingRetentionBeforeId = -1;
  requestStorageDiagnostics(includeDetails, retentionBeforeSessionId);
}

void AppController::startStorageDiagnosticsLoad(
  const bool includeDetails, const qint64 retentionBeforeSessionId)
{
  if (!canRefreshStorageDiagnostics())
  {
    return;
  }
  const QString path = m_database.databasePath();
  const quint64 generation = ++m_storageDiagnosticsGeneration;
  const quint64 dataEpoch = m_dataEpoch;
  m_storageDiagnosticsPath = path;
  m_storageDiagnosticsDataEpoch = dataEpoch;
  m_storageDiagnosticsLoading = true;
  m_storageDiagnosticsActiveDetails = includeDetails;
  m_storageDiagnosticsActiveRetentionBeforeId = retentionBeforeSessionId;
  if (retentionBeforeSessionId >= 0)
    m_storageDiagnostics.retentionRequested = true;
  m_storageDiagnostics.errorMessage.clear();
  emit storageDiagnosticsChanged();

  const auto cancellationToken = std::make_shared<std::atomic_bool>(false);
  dedup::MaintenanceService::StorageDiagnosticsRequest request;
  request.databasePath = path;
  request.largestObjectLimit = 12;
  request.includeDetails = includeDetails;
  request.retentionBeforeSessionId = retentionBeforeSessionId;
  const quint64 retentionRevision = m_storageRetentionRevision;
  request.context.operationId =
    QStringLiteral("storage-diagnostics-%1").arg(generation);
  request.context.dataEpoch = dataEpoch;
  request.context.cancellationToken = cancellationToken;
  if (!m_databaseReadCoordinator)
  {
    m_storageDiagnostics = dedup::MaintenanceService::StorageDiagnostics{};
    m_storageDiagnostics.databasePath = path;
    m_storageDiagnostics.errorMessage =
      QStringLiteral("Storage diagnostics are unavailable because the database reader coordinator is unavailable.");
    m_storageDiagnostics.retentionRequested = retentionBeforeSessionId >= 0;
    m_storageDiagnostics.retention.errorMessage = m_storageDiagnostics.errorMessage;
    m_storageDiagnosticsLoading = false;
    emit storageDiagnosticsChanged();
    return;
  }
  const auto readLease = std::make_shared<std::optional<DatabaseReadLease>>(
    m_databaseReadCoordinator->tryAcquire(
      DatabaseReadKind::Other,
      request.context.operationId,
      static_cast<qint64>(dataEpoch),
      [cancellationToken]() {
        cancellationToken->store(true, std::memory_order_release);
      }));
  if (!readLease->has_value())
  {
    m_storageDiagnostics = dedup::MaintenanceService::StorageDiagnostics{};
    m_storageDiagnostics.databasePath = path;
    m_storageDiagnostics.errorMessage =
      QStringLiteral("Storage diagnostics were deferred while an exclusive storage operation is active.");
    m_storageDiagnostics.retentionRequested = retentionBeforeSessionId >= 0;
    m_storageDiagnostics.retention.errorMessage = m_storageDiagnostics.errorMessage;
    m_storageDiagnosticsLoading = false;
    emit storageDiagnosticsChanged();
    return;
  }
  m_storageDiagnosticsCancelToken = cancellationToken;
  m_storageDiagnosticsCancelGeneration = generation;
  qCInfo(dedup::diagnostics::database).noquote()
    << "storage_inspection_started generation=" << generation
    << "epoch=" << dataEpoch << "mode="
    << (retentionBeforeSessionId >= 0 ? "retained_work" : includeDetails ? "detail" : "summary");
  m_storageDiagnosticsWatcher.setFuture(QtConcurrent::run(
    [request = std::move(request), generation, dataEpoch, path, readLease, retentionRevision]() mutable {
      StorageDiagnosticsLoadResult result;
      result.generation = generation;
      result.dataEpoch = dataEpoch;
      result.databasePath = path;
      result.includeDetails = request.includeDetails;
      result.retentionBeforeSessionId = request.retentionBeforeSessionId;
      result.retentionRevision = retentionRevision;
      const auto releaseLease = qScopeGuard([readLease]() { readLease->reset(); });
      result.diagnostics = dedup::MaintenanceService::inspectStorage(std::move(request));
      return result;
    }));
}

void AppController::onStorageDiagnosticsFinished()
{
  const StorageDiagnosticsLoadResult result = m_storageDiagnosticsWatcher.result();
  if (result.generation == m_storageDiagnosticsCancelGeneration)
  {
    m_storageDiagnosticsCancelToken.reset();
  }
  const auto resumeDeferredScan = qScopeGuard([this]() {
    if (m_scanStartDeferredForDatabaseReader)
    {
      QTimer::singleShot(0, this, &AppController::resumeDeferredScanStartAfterDatabaseReader);
    }
  });
  const QString currentPath = m_database.databasePath();
  const bool accepted = result.generation == m_storageDiagnosticsGeneration
                        && result.dataEpoch == m_storageDiagnosticsDataEpoch
                        && result.dataEpoch == m_dataEpoch
                        && result.databasePath == currentPath
                        && result.databasePath == m_storageDiagnosticsPath;
  const bool shutdownActive =
    m_controlledShutdownRequested || m_shuttingDown || m_shutdownIrreversible;
  if (accepted && shutdownActive)
  {
    // Shutdown drains the readers itself. Even a successful result that arrives now is not for the
    // user, and the shutdown poll must not think this reader still has work.
    m_storageDiagnosticsRefreshPending = false;
    m_storageDiagnosticsLoading = false;
    m_storageDiagnostics = dedup::MaintenanceService::StorageDiagnostics{};
    m_storageDiagnostics.databasePath = currentPath;
    m_storageDiagnosticsPath = currentPath;
    m_storageDiagnostics.errorMessage =
      QStringLiteral("Storage diagnostics were stopped because application shutdown is in progress.");
    emit storageDiagnosticsChanged();
    return;
  }
  const bool scanBusy =
    m_scanning || m_scanFinishing || m_scanWatcher.isRunning()
    || m_partialPersistenceInProgress || m_scanResultsReloadPending
    || m_scanStartRequestPending || m_scanStartPendingAfterCleanup
    || m_excludedWorkRepairWatcher.isRunning() || m_excludedWorkRepairCompletionPending;
  if (accepted && scanBusy)
  {
    // A diagnostic that ran into a scan start isn't a valid snapshot. Drop it. The request is
    // restarted after the scan's readers have finished.
    if (!m_storageDiagnosticsRefreshPending)
    {
      m_storageDiagnosticsPendingDetails = result.includeDetails;
      m_storageDiagnosticsPendingRetentionBeforeId = result.retentionBeforeSessionId;
    }
    m_storageDiagnosticsRefreshPending = true;
    ++m_storageDiagnosticsGeneration;
    m_storageDiagnostics = dedup::MaintenanceService::StorageDiagnostics{};
    m_storageDiagnostics.databasePath = currentPath;
    m_storageDiagnosticsPath = currentPath;
    m_storageDiagnosticsDataEpoch = m_dataEpoch;
    m_storageDiagnosticsLoading = false;
    m_storageDiagnostics.errorMessage =
      QStringLiteral("Storage diagnostics will refresh when scanning is complete.");
    emit storageDiagnosticsChanged();
    return;
  }
  if (accepted)
  {
    qCInfo(dedup::diagnostics::database).noquote()
      << "storage_inspection_finished generation=" << result.generation
      << "summary_complete=" << result.diagnostics.summaryComplete
      << "details_complete=" << result.diagnostics.detailsComplete
      << "measured_ms=" << result.diagnostics.measuredAtMs;
    const auto retainedPage = m_storageDiagnostics.retention;
    const bool retentionRequested = m_storageDiagnostics.retentionRequested;
    if ((result.includeDetails || result.retentionBeforeSessionId >= 0)
        && !result.diagnostics.available && m_storageDiagnostics.summaryComplete)
    {
      // A failed optional analysis does not erase the earlier cheap snapshot.
      if (result.includeDetails)
      {
        m_storageDiagnostics.detailsRequested = true;
        m_storageDiagnostics.detailsComplete = false;
      }
      m_storageDiagnostics.errorMessage = result.diagnostics.errorMessage;
    }
    else
    {
      m_storageDiagnostics = result.diagnostics;
    }
    if (result.retentionBeforeSessionId >= 0)
    {
      m_storageDiagnostics.retentionRequested = true;
      m_storageDiagnostics.retention = result.diagnostics.retention;
      if (result.retentionRevision != m_storageRetentionRevision)
        invalidateStorageRetention();
      if (!m_storageDiagnostics.retention.available
          && m_storageDiagnostics.retention.errorMessage.isEmpty())
        m_storageDiagnostics.retention.errorMessage = result.diagnostics.errorMessage;
    }
    else
    {
      m_storageDiagnostics.retentionRequested = retentionRequested;
      m_storageDiagnostics.retention = retainedPage;
    }
    m_storageDiagnosticsLoading = false;
    emit storageDiagnosticsChanged();
    maybeStartDeferredStorageDiagnostics();
    return;
  }

  m_storageDiagnosticsLoading = false;
  if (!m_shuttingDown && !m_shutdownIrreversible)
  {
    if (m_storageDiagnosticsPath != currentPath || m_storageDiagnosticsDataEpoch != m_dataEpoch)
    {
      m_storageDiagnostics = dedup::MaintenanceService::StorageDiagnostics{};
      m_storageDiagnosticsPath = currentPath;
      m_storageDiagnosticsDataEpoch = m_dataEpoch;
    }
    m_storageDiagnostics.databasePath = currentPath;
    emit storageDiagnosticsChanged();
    maybeStartDeferredStorageDiagnostics();
  }
}

void AppController::resetScanCache()
{
  const QString reason = resetScanCacheBlockReason();
  if (!reason.isEmpty())
  {
    setStatus(reason);
    return;
  }
  if (m_scanIndexResetInProgress || m_scanIndexResetWatcher.isRunning())
  {
    return;
  }
  m_scanCacheResetRequested = true;
  confirmScanIndexReset();
}

void AppController::optimizeStorage()
{
  const QString reason = optimizeStorageBlockReason();
  if (!reason.isEmpty())
  {
    setStatus(reason);
    return;
  }
  if (m_storageMaintenanceWatcher.isRunning())
  {
    return;
  }
  startStorageOptimization();
}

void AppController::startStorageOptimization()
{
  if (m_dbWriteCoordinator == nullptr || !m_dbWriteCoordinator->ready())
  {
    m_storageMaintenanceError = QStringLiteral("The database writer is unavailable.");
    m_storageLastMaintenanceOutcome = m_storageMaintenanceError;
    emit storageMaintenanceChanged();
    return;
  }

  m_storageMaintenanceInProgress = true;
  notifyCanMoveMarkedToTrashDependencyChanged();
  ++m_storageMaintenanceGeneration;
  m_storageMaintenanceDataEpoch = m_dataEpoch;
  m_storageMaintenanceDatabasePath = m_database.databasePath();
  m_storageMaintenanceContinuation = {};
  m_storageMaintenanceAllowCompaction = true;
  m_storageMaintenanceIncrementalAfterReopen = false;
  m_storageMaintenanceRowsRemoved = 0;
  m_storageMaintenanceSessionsCleared = 0;
  m_storageMaintenanceReclaimedBytes = 0;
  m_storageMaintenanceInitialBytes = 0;
  m_storageMaintenanceStage = QStringLiteral("Removing old scan data");
  m_storageMaintenanceError.clear();
  m_storageMaintenanceCancelToken = std::make_shared<std::atomic_bool>(false);
  m_backgroundMaintenanceIdleTimer.stop();
  m_pendingBackgroundMaintenance = false;
  static_cast<void>(reconcileIdleBackgroundCleanup());
  m_storageMaintenanceWaitingForAutomaticCleanup =
    m_backgroundCleanupInProgress || m_backgroundCleanupWatcher.isRunning();
  if (m_storageMaintenanceWaitingForAutomaticCleanup)
  {
    if (m_backgroundCleanupCancelToken)
      m_backgroundCleanupCancelToken->store(true, std::memory_order_release);
    m_storageMaintenanceStage = QStringLiteral("Waiting for background maintenance to stop");
    emit storageMaintenanceChanged();
    return;
  }
  emit storageMaintenanceChanged();
  dispatchStorageOptimizationSlice();
}

void AppController::dispatchStorageOptimizationSlice()
{
  if (!m_storageMaintenanceInProgress || m_storageMaintenanceWatcher.isRunning())
    return;
  if (m_storageMaintenanceWaitingForAutomaticCleanup)
  {
    if (m_backgroundCleanupInProgress || m_backgroundCleanupWatcher.isRunning())
      return;
    m_storageMaintenanceWaitingForAutomaticCleanup = false;
    const bool cancelled = m_storageMaintenanceCancelToken
      && m_storageMaintenanceCancelToken->load(std::memory_order_acquire);
    QString reason = cancelled ? QStringLiteral("Storage optimization was cancelled.")
                              : storageMaintenanceCommonBlockReason(false, true);
    if (reason.isEmpty()
        && (m_storageMaintenanceDataEpoch != m_dataEpoch
            || normalizePathForCompare(m_storageMaintenanceDatabasePath)
                 != normalizePathForCompare(m_database.databasePath())))
      reason = QStringLiteral("Storage maintenance stopped because the database changed.");
    if (!reason.isEmpty())
    {
      m_storageMaintenanceInProgress = false;
      m_storageMaintenanceCancelToken.reset();
      m_storageMaintenanceStage.clear();
      m_storageMaintenanceError = reason;
      m_storageLastMaintenanceOutcome = reason;
      emit storageMaintenanceChanged();
      notifyCanMoveMarkedToTrashDependencyChanged();
      if (!m_controlledShutdownRequested && !m_shuttingDown && !m_shutdownIrreversible)
      {
        setStatus(reason);
        dispatchPendingSelectedFilesAfterMaintenance();
        scheduleBackgroundMaintenance();
      }
      else if (m_controlledShutdownRequested && !m_shuttingDown)
      {
        advanceControlledShutdown();
      }
      return;
    }
    m_storageMaintenanceStage = QStringLiteral("Removing old scan data");
  }
  const auto cancellationToken = m_storageMaintenanceCancelToken;
  const auto writeCoordinator = m_dbWriteCoordinator;
  const QString databasePath = m_storageMaintenanceDatabasePath;
  const quint64 generation = m_storageMaintenanceGeneration;
  dedup::MaintenanceService::StorageOptimizationRequest request;
  request.databasePath = databasePath;
  request.writeCoordinator = writeCoordinator;
  request.incrementalVacuumPages = 16384;
  request.sessionGcRows = dedup::kMaximumSupersededSessionGcRows;
  request.continuation = m_storageMaintenanceContinuation;
  request.allowCompaction = m_storageMaintenanceAllowCompaction;
  request.context.operationId =
    QStringLiteral("storage-optimize-%1").arg(generation);
  request.context.dataEpoch = m_storageMaintenanceDataEpoch;
  request.context.cancellationToken = cancellationToken;
  emit storageMaintenanceChanged();

  m_storageMaintenanceWatcher.setFuture(QtConcurrent::run(
    [request = std::move(request), generation]() mutable {
      StorageMaintenanceOperationResult result;
      result.generation = generation;
      result.operationId = request.context.operationId;
      result.result = dedup::MaintenanceService::optimizeStorage(std::move(request));
      result.success = result.result.success;
      result.cancelled = result.result.cancelled;
      result.errorMessage = result.result.errorMessage;
      return result;
    }));
}

void AppController::startStorageCompaction(
  const dedup::MaintenanceService::StorageOptimizationResult& initialResult)
{
  if (m_shuttingDown || m_shutdownIrreversible)
  {
    m_storageMaintenanceError = QStringLiteral(
      "Storage compaction was cancelled because application shutdown has started.");
    m_storageLastMaintenanceOutcome = m_storageMaintenanceError;
    m_storageMaintenanceInProgress = false;
    notifyCanMoveMarkedToTrashDependencyChanged();
    m_storageMaintenanceStage.clear();
    m_storageMaintenanceCancelToken.reset();
    emit storageMaintenanceChanged();
    return;
  }
  if (!m_dbWriteCoordinator || !m_dbWriteCoordinator->ready())
  {
    m_storageMaintenanceError = QStringLiteral(
      "Storage compaction could not start because the database writer is unavailable.");
    m_storageLastMaintenanceOutcome = m_storageMaintenanceError;
    m_storageMaintenanceInProgress = false;
    notifyCanMoveMarkedToTrashDependencyChanged();
    m_storageMaintenanceStage.clear();
    m_storageMaintenanceCancelToken.reset();
    emit storageMaintenanceChanged();
    return;
  }

  const auto abortCompaction = [this](const QString& reason) {
    m_storageMaintenanceError = QStringLiteral("Storage compaction was deferred: %1").arg(reason);
    m_storageLastMaintenanceOutcome = m_storageMaintenanceError;
    m_storageMaintenanceInProgress = false;
    notifyCanMoveMarkedToTrashDependencyChanged();
    m_storageMaintenanceStage.clear();
    m_storageMaintenanceCancelToken.reset();
    m_storageMaintenancePendingOutcome.clear();
    m_storageMaintenancePendingOutcomeSuccess = false;
    emit storageMaintenanceChanged();
    setStatus(m_storageMaintenanceError);
  };
  if (const QString trashBlockReason = storageMaintenanceTrashBlockReason();
      !trashBlockReason.isEmpty())
  {
    abortCompaction(trashBlockReason);
    return;
  }

  invalidateStorageDiagnosticsForDatabaseTransition();

  // Block new readers before detaching the writer, and give existing ones the usual time to cancel
  // or finish. On timeout the database is untouched and the user gets the reason.
  releaseDatabaseReadBarrierSession(m_databaseReadBarrierSession);
  m_databaseReadBarrierSession = std::make_shared<DatabaseReadBarrierSession>();
  if (m_databaseReadCoordinator)
  {
    const std::shared_ptr<DatabaseReadBarrierSession> barrierSession =
      m_databaseReadBarrierSession;
    barrierSession->barrier = std::make_shared<DatabaseReadBarrier>(
      m_databaseReadCoordinator->beginBarrier(QStringLiteral("storage compaction")));
    const DatabaseReadBarrierResult drained =
      barrierSession->barrier->cancelAndWait(DatabaseReadCoordinator::kDefaultDrainTimeout);
    if (!drained.drained)
    {
      releaseDatabaseReadBarrierSession(barrierSession);
      m_storageMaintenanceError = QStringLiteral(
        "Wait for active database readers to finish before full storage compaction.");
      m_storageLastMaintenanceOutcome = m_storageMaintenanceError;
      m_storageMaintenanceInProgress = false;
      notifyCanMoveMarkedToTrashDependencyChanged();
      m_storageMaintenanceStage.clear();
      m_storageMaintenanceCancelToken.reset();
      emit storageMaintenanceChanged();
      setStatus(m_storageMaintenanceError);
      return;
    }
  }

  // Draining readers can run cancellation callbacks, so check the Trash state again right before
  // detaching the writer. Publication is never allowed during a recovery or a journaled move.
  if (const QString trashBlockReason = storageMaintenanceTrashBlockReason();
      !trashBlockReason.isEmpty())
  {
    releaseDatabaseReadBarrierSession(m_databaseReadBarrierSession);
    abortCompaction(trashBlockReason);
    return;
  }

  m_storageMaintenanceStage = QStringLiteral(
    "Compacting");
  m_storageMaintenanceError.clear();
  m_storageMaintenanceReinitializationPending = true;
  m_storageMaintenancePendingOutcomeSuccess = false;
  m_storageMaintenancePendingOutcome.clear();
  m_databaseReady = false;
  emit scanStartStateChanged();
  emit cacheVerificationChanged();
  emit databaseStorageChanged();
  emit storageMaintenanceChanged();

  const QString databasePath = m_database.databasePath();
  std::shared_ptr<DbWriteCoordinator> writeCoordinator = std::move(m_dbWriteCoordinator);
  // Close the controller's connection before the worker publishes a replacement. The worker joins
  // the writer, so no SQLite handle is open on the source while VACUUM INTO runs.
  m_database.close();
  const auto cancellationToken = m_storageMaintenanceCancelToken;
  const quint64 generation = m_storageMaintenanceGeneration;
  m_storageMaintenanceWatcher.setFuture(QtConcurrent::run(
    [databasePath,
     initialResult,
     generation,
     writeCoordinator = std::move(writeCoordinator),
     cancellationToken]() mutable {
      StorageMaintenanceOperationResult result;
      result.generation = generation;
      result.operationId = initialResult.operationId;
      result.result = initialResult;
      result.compactionAttempted = true;
      result.reinitializeRequired = true;
      if (cancellationToken && cancellationToken->load(std::memory_order_acquire))
      {
        result.cancelled = true;
        result.errorMessage = QStringLiteral("Storage compaction was cancelled.");
        return result;
      }
      if (writeCoordinator != nullptr && !writeCoordinator->stopAndJoin())
      {
        result.errorMessage = QStringLiteral("The database writer did not stop.");
        return result;
      }
      writeCoordinator.reset();
      if (cancellationToken && cancellationToken->load(std::memory_order_acquire))
      {
        result.cancelled = true;
        result.errorMessage = QStringLiteral("Storage compaction was cancelled.");
        return result;
      }

      result.compact = DatabaseManager::compactScanCacheAtPath(
        databasePath,
        DatabaseManager::CleanResetConfirmation::Confirmed,
        dedup::DurableScanState::databaseFreeSpaceReserveBytes());
      result.success = result.compact.compacted;
      result.errorMessage = result.compact.errorMessage;
      return result;
    }));
}

void AppController::settleStorageMaintenanceAfterReinitialize(
  const bool initializationSucceeded, const QString& detail)
{
  if (!m_storageMaintenanceReinitializationPending)
  {
    return;
  }
  releaseDatabaseReadBarrierSession(m_databaseReadBarrierSession);
  m_storageMaintenanceReinitializationPending = false;
  if (initializationSucceeded && m_storageMaintenanceIncrementalAfterReopen
      && !m_shuttingDown && !m_shutdownIrreversible)
  {
    m_storageMaintenanceIncrementalAfterReopen = false;
    m_storageMaintenanceAllowCompaction = false;
    m_storageMaintenanceDataEpoch = m_dataEpoch;
    m_storageMaintenanceDatabasePath = m_database.databasePath();
    m_storageMaintenanceStage = QStringLiteral("Reclaiming space");
    emit storageMaintenanceChanged();
    QTimer::singleShot(0, this, &AppController::dispatchStorageOptimizationSlice);
    return;
  }
  if (!initializationSucceeded)
  {
    const QString reason = detail.trimmed().isEmpty()
                             ? QStringLiteral("The database could not be reopened safely.")
                             : detail.trimmed();
    m_storageMaintenanceError = QStringLiteral(
      "Storage maintenance completed its exclusive phase, but database reinitialization failed: %1")
                                  .arg(reason);
    m_storageLastMaintenanceOutcome = m_storageMaintenanceError;
    setStatus(m_storageMaintenanceError);
  }
  else
  {
    m_storageMaintenanceError = m_storageMaintenancePendingOutcomeSuccess
                                   ? QString()
                                   : m_storageMaintenanceError;
    m_storageLastMaintenanceOutcome = m_storageMaintenancePendingOutcome;
    setStatus(m_storageMaintenancePendingOutcome);
  }
  m_storageMaintenancePendingOutcome.clear();
  m_storageMaintenancePendingOutcomeSuccess = false;
  m_storageMaintenanceInProgress = false;
  notifyCanMoveMarkedToTrashDependencyChanged();
  m_storageMaintenanceStage.clear();
  m_storageMaintenanceCancelToken.reset();
  emit storageMaintenanceChanged();
  emit scanStartStateChanged();
  emit cacheVerificationChanged();
  emit databaseStorageChanged();
  if (initializationSucceeded)
  {
    refreshDatabaseStorageMetrics();
    refreshStorageSummary();
  }
}

void AppController::settleScanCacheResetAfterReinitialize()
{
  if (!m_scanCacheResetReinitializationPending)
  {
    return;
  }

  // Keep the barrier until normal initialization has reopened the cache. Releasing the session here
  // also covers a failed reinitialization: the reset worker has stopped, and a retry must not
  // inherit a closed reader gate.
  m_scanCacheResetReinitializationPending = false;
  m_scanCacheResetDrainActive = false;
  releaseDatabaseReadBarrierSession(m_databaseReadBarrierSession);
  notifyCanMoveMarkedToTrashDependencyChanged();
  emit cacheHealthChanged();
  emit cacheVerificationChanged();
  emit databaseStorageChanged();
  emit scanStartStateChanged();
  notifyDirectoryIssueActionsAllowedChanged();
}

void AppController::onStorageOptimizationFinished()
{
  StorageMaintenanceOperationResult result = m_storageMaintenanceWatcher.result();
  if (result.generation != m_storageMaintenanceGeneration)
    return;
  if (!result.compactionAttempted && m_storageMaintenanceCancelToken
      && m_storageMaintenanceCancelToken->load(std::memory_order_acquire))
  {
    result.cancelled = true;
    result.success = false;
    result.errorMessage = QStringLiteral("Storage optimization was cancelled.");
  }
  if (!result.result.databasePath.isEmpty()
      && (normalizePathForCompare(result.result.databasePath)
            != normalizePathForCompare(m_storageMaintenanceDatabasePath)
          || result.result.dataEpoch != m_storageMaintenanceDataEpoch
          || (!result.compactionAttempted && result.result.dataEpoch != m_dataEpoch)))
  {
    m_storageMaintenanceInProgress = false;
    m_storageMaintenanceCancelToken.reset();
    m_storageMaintenanceStage.clear();
    m_storageMaintenanceError = QStringLiteral("Storage maintenance stopped because the database changed.");
    emit storageMaintenanceChanged();
    notifyCanMoveMarkedToTrashDependencyChanged();
    return;
  }
  if (!result.compactionAttempted)
  {
    recordStorageCleanupOutcome(result.result.sessionGc, result.result.continuation.retainedBlocker);
    m_storageMaintenanceContinuation = result.result.continuation;
    m_storageMaintenanceRowsRemoved += result.result.sessionGc.rowsRemoved;
    m_storageMaintenanceSessionsCleared += result.result.sessionGc.sessionsCleared;
    if (m_storageMaintenanceInitialBytes == 0 && result.result.before.available)
      m_storageMaintenanceInitialBytes = result.result.before.mainBytes + result.result.before.walBytes;
    if (result.result.after.available)
    {
      m_storageMaintenanceReclaimedBytes = qMax<qint64>(0, m_storageMaintenanceInitialBytes
        - result.result.after.mainBytes - result.result.after.walBytes);
      const auto& metrics = result.result.after;
      const bool metricsChanged = m_storageDiagnostics.mainBytes != metrics.mainBytes
        || m_storageDiagnostics.walBytes != metrics.walBytes
        || m_storageDiagnostics.pageSize != metrics.pageSize
        || m_storageDiagnostics.pageCount != metrics.pageCount
        || m_storageDiagnostics.freelistPages != metrics.freelistPages
        || m_storageDiagnostics.allocatedBytes != metrics.allocatedBytes
        || m_storageDiagnostics.reclaimableBytes != metrics.reclaimableBytes
        || m_storageDiagnostics.autoVacuumMode != metrics.autoVacuumMode
        || m_storageDiagnostics.summaryComplete != metrics.summaryComplete
        || m_storageDiagnostics.measuredAtMs != metrics.measuredAtMs
        || m_storageDiagnostics.detailsComplete;
      // This writer snapshot does not refresh object sizes or row counts.
      m_storageDiagnostics.summaryComplete = metrics.summaryComplete;
      m_storageDiagnostics.detailsComplete = false;
      m_storageDiagnostics.measuredAtMs = metrics.measuredAtMs;
      if (metrics.summaryComplete)
      {
        m_storageDiagnostics.shmBytes = metrics.shmBytes;
        m_storageDiagnostics.journalBytes = metrics.journalBytes;
      }
      m_storageDiagnostics.mainBytes = metrics.mainBytes;
      m_storageDiagnostics.walBytes = metrics.walBytes;
      m_storageDiagnostics.pageSize = metrics.pageSize;
      m_storageDiagnostics.pageCount = metrics.pageCount;
      m_storageDiagnostics.freelistPages = metrics.freelistPages;
      m_storageDiagnostics.allocatedBytes = metrics.allocatedBytes;
      m_storageDiagnostics.reclaimableBytes = metrics.reclaimableBytes;
      m_storageDiagnostics.autoVacuumMode = metrics.autoVacuumMode;
      if (metricsChanged)
        emit storageDiagnosticsChanged();
    }
  }
  if (result.success && !result.cancelled && !result.compactionAttempted
      && result.result.moreRemaining && !result.result.deferred
      && !result.result.compactionRecommended && !m_shuttingDown && !m_shutdownIrreversible)
  {
    m_storageMaintenanceStage = (m_storageMaintenanceContinuation.gcComplete
      || m_storageMaintenanceContinuation.eligibleSweepExhausted)
      ? QStringLiteral("Reclaiming space") : QStringLiteral("Removing old scan data");
    emit storageMaintenanceChanged();
    const quint64 generation = m_storageMaintenanceGeneration;
    QTimer::singleShot(0, this, [this, generation]() {
      if (generation == m_storageMaintenanceGeneration)
        dispatchStorageOptimizationSlice();
    });
    return;
  }
  const auto retiredSessionFollowUp = [&result]() {
    if (result.result.sessionGc.blockedByUnresolvedIssues)
    {
      return QStringLiteral(
        " Retired-session cleanup is blocked by unresolved directory issues. Resolve or dismiss "
        "those issues before retrying Optimize storage; full compaction remains deferred.");
    }
    if (result.result.sessionGc.moreRemaining || result.result.sessionGc.blockedByLease
        || result.result.sessionGc.blockedByWal)
    {
      return QStringLiteral(
        " Old scan data remains safely retained; cleanup will retry when its blocker clears.");
    }
    return QString{};
  };

  // With a large freelist, rebuilding the cache is cheaper than an incremental vacuum. The writer
  // stage is still useful for session GC and checkpoint telemetry. Full compaction is a separate
  // step the user confirms.
  if (result.success && !result.cancelled && !m_shuttingDown && result.result.compactionRecommended
      && !result.compactionAttempted)
  {
    if (!result.result.compactionRecommendation.isEmpty())
    {
      m_storageMaintenanceStage = result.result.compactionRecommendation;
    }
    startStorageCompaction(result.result);
    return;
  }

  if (result.reinitializeRequired)
  {
    m_storageMaintenanceIncrementalAfterReopen = !result.cancelled && !result.success
      && result.result.after.autoVacuumMode == 2
      && result.compact.requiredFreeBytes > 0
      && result.compact.availableFreeBytes < result.compact.requiredFreeBytes;
    m_storageMaintenanceStage = QStringLiteral("Reopening the scan cache...");
    m_storageMaintenanceError = result.success ? QString() : result.errorMessage;
    if (result.success)
    {
      const qint64 currentBytes = qMax<qint64>(0, QFileInfo(m_storageMaintenanceDatabasePath).size())
        + qMax<qint64>(0, QFileInfo(m_storageMaintenanceDatabasePath + QStringLiteral("-wal")).size());
      m_storageMaintenanceReclaimedBytes = qMax<qint64>(0, m_storageMaintenanceInitialBytes - currentBytes);
      const qint64 reclaimed = m_storageMaintenanceReclaimedBytes;
      m_storageMaintenancePendingOutcome =
        reclaimed > 0
          ? QStringLiteral("Storage optimization completed; reclaimed %1. The cache was "
                           "reopened safely and no scan was started.")
              .arg(formatBytesForUi(reclaimed))
          : QStringLiteral("Storage optimization completed with no additional reclaim. The "
                           "cache was reopened safely and no scan was started.");
      m_storageMaintenancePendingOutcomeSuccess = true;
    }
    else
    {
      const QString exact = result.errorMessage.isEmpty()
                              ? QStringLiteral("The full compaction was not applied safely.")
                              : result.errorMessage;
      m_storageMaintenancePendingOutcome = QStringLiteral(
        "Storage optimization did not compact the cache: %1 The cache was reopened safely; "
        "no scan was started.")
                                             .arg(exact);
      m_storageMaintenancePendingOutcomeSuccess = false;
    }
    emit storageMaintenanceChanged();
    startDatabaseInitialization();
    return;
  }

  m_storageMaintenanceInProgress = false;
  notifyCanMoveMarkedToTrashDependencyChanged();
  m_storageMaintenanceStage.clear();
  m_storageMaintenanceCancelToken.reset();
  if (result.cancelled)
  {
    m_storageMaintenanceError = result.errorMessage.isEmpty()
                                   ? QStringLiteral("Storage optimization was cancelled.")
                                   : result.errorMessage;
    m_storageLastMaintenanceOutcome = m_storageMaintenanceError;
    setStatus(m_storageMaintenanceError);
  }
  else if (!result.success)
  {
    m_storageMaintenanceError = result.errorMessage.isEmpty()
                                  ? QStringLiteral("Storage optimization failed safely.")
                                  : result.errorMessage;
    m_storageMaintenanceError += retiredSessionFollowUp();
    m_storageLastMaintenanceOutcome = m_storageMaintenanceError;
    setStatus(m_storageMaintenanceError);
  }
  else
  {
    m_storageMaintenanceError.clear();
    const qint64 reclaimed = m_storageMaintenanceReclaimedBytes;
    const QString gcSummary = retiredSessionFollowUp();
    m_storageLastMaintenanceOutcome =
      reclaimed > 0
        ? QStringLiteral("Storage optimization completed; reclaimed %1.%2")
            .arg(formatBytesForUi(reclaimed), gcSummary)
        : QStringLiteral("Storage optimization completed; no reclaimable pages were available.%1")
            .arg(gcSummary);
    setStatus(m_storageLastMaintenanceOutcome);
  }
  emit storageMaintenanceChanged();
  refreshDatabaseStorageMetrics();
  m_idleStorageContinuation = {};
  m_idleStoragePending = true;
  m_idleStorageRetryAfterMs = QDateTime::currentMSecsSinceEpoch()
                            + kBackgroundMaintenanceCompletedPassDelayMs;
  scheduleBackgroundMaintenance(kBackgroundMaintenanceCompletedPassDelayMs);
}

void AppController::copyStorageDiagnostics() const
{
  QStringList lines;
  lines.reserve(24);
  lines.append(QStringLiteral("FS Dedup Cleaner storage diagnostics"));
  lines.append(QStringLiteral("Available: %1").arg(storageDiagnosticsAvailable() ? "yes" : "no"));
  lines.append(QStringLiteral("Summary complete: %1; details requested: %2; details complete: %3")
    .arg(storageSummaryComplete()).arg(storageDetailsRequested()).arg(storageDetailsComplete()));
  lines.append(QStringLiteral("Measured at (UTC): %1").arg(storageMeasuredAtMs() > 0
    ? QDateTime::fromMSecsSinceEpoch(storageMeasuredAtMs(), QTimeZone::UTC).toString(Qt::ISODateWithMs)
    : QStringLiteral("unavailable")));
  if (!storageDiagnosticsAvailable())
  {
    lines.append(QStringLiteral("Unavailable reason: %1").arg(storageDiagnosticsUnavailableReason()));
  }
  lines.append(QStringLiteral("Main: %1").arg(formatBytesForUi(storageMainBytes())));
  lines.append(QStringLiteral("WAL: %1").arg(formatBytesForUi(storageWalBytes())));
  lines.append(QStringLiteral("SHM: %1").arg(formatBytesForUi(storageShmBytes())));
  lines.append(QStringLiteral("Journal: %1").arg(formatBytesForUi(storageJournalBytes())));
  lines.append(QStringLiteral("Pages: %1; page size: %2; freelist: %3")
                 .arg(formatCountForUi(storagePageCount()))
                 .arg(formatBytesForUi(storagePageSize()))
                 .arg(formatCountForUi(storageFreelistPages())));
  lines.append(QStringLiteral("Allocated: %1; reclaimable: %2")
                 .arg(formatBytesForUi(storageAllocatedBytes()))
                 .arg(formatBytesForUi(storageReclaimableBytes())));
  lines.append(QStringLiteral("Discovery sessions: %1; resumable: %2; retired: %3")
                 .arg(formatCountForUi(storageDiscoverySessions()))
                 .arg(formatCountForUi(storageResumableSessions()))
                 .arg(formatCountForUi(storageRetiredSessions())));
  lines.append(QStringLiteral("Rows: spool %1; files %2; directories %3; validation %4; canonical %5")
                 .arg(formatCountForUi(storageDiscoverySpoolRows()))
                 .arg(formatCountForUi(storageDiscoveryFileRows()))
                 .arg(formatCountForUi(storageDiscoveryDirectoryRows()))
                 .arg(formatCountForUi(storageValidationStateRows()))
                 .arg(formatCountForUi(storageCanonicalFileRows())));
  if (!m_storageDiagnostics.objectBreakdownAvailable)
  {
    lines.append(QStringLiteral("Largest objects: %1")
                   .arg(storageObjectBreakdownError().isEmpty()
                          ? QStringLiteral("unavailable")
                          : storageObjectBreakdownError()));
  }
  else
  {
    for (const DatabaseManager::StorageObjectFootprint& object :
         m_storageDiagnostics.largestObjects)
    {
      const QString rowCount = object.rows < 0
                                 ? QStringLiteral("unknown")
                                 : formatCountForUi(object.rows);
      lines.append(QStringLiteral("Object %1 (%2): %3; rows %4")
                     .arg(object.name)
                     .arg(object.type)
                     .arg(formatBytesForUi(object.bytes))
                     .arg(rowCount));
    }
  }
  lines.append(QStringLiteral("Last maintenance: %1").arg(storageLastMaintenanceOutcome()));
  copyTextToClipboard(lines.join(QLatin1Char('\n')));
}

void AppController::refreshProfileStateMetrics()
{
  dedup::ProfileStateStore store(m_profileStatePath);
  QString error;
  if (!store.open(&error))
  {
    m_profileStateHealth = dedup::ProfileStateHealth{
      .ready = false,
      .exists = QFileInfo::exists(m_profileStatePath),
      .databasePath = m_profileStatePath,
      .errorMessage = error.isEmpty()
                        ? QStringLiteral("The profile-state database could not be opened.")
                        : error,
    };
    return;
  }
  m_profileStateHealth = store.health();
  const auto snapshot = store.loadSnapshot();
  if (!snapshot)
  {
    m_profileStateHealth.ready = false;
    m_profileStateHealth.errorMessage = snapshot.error();
    return;
  }
  m_profileStateRevision = snapshot->revision;
  m_profileConfigurationDigest = snapshot->configurationDigest;
}

void AppController::validateDatabaseDirectoryUrl(const QUrl& folderUrl)
{
  if (m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending)
  {
    setStatus(QStringLiteral("Wait for saved scan data to finish clearing."));
    return;
  }
  if (m_databaseCandidateCancelToken)
  {
    m_databaseCandidateCancelToken->store(true, std::memory_order_release);
  }
  const QString directory =
    QDir::cleanPath(folderUrl.isLocalFile() ? folderUrl.toLocalFile() : folderUrl.toString());
  ++m_databaseCandidateGeneration;
  const quint64 generation = m_databaseCandidateGeneration;
  auto cancellation = std::make_shared<std::atomic_bool>(false);
  m_databaseCandidateCancelToken = cancellation;
  m_candidateDatabasePath =
    directory.isEmpty() ? QString()
                        : QDir(directory).filePath(QStringLiteral("dedup_cache_safe.sqlite"));
  // Show whether the file exists right away while the helper does the real, identity-bound
  // validation. Otherwise a caller could see the previous candidate before the watcher starts.
  m_candidateDatabaseExists = QFileInfo::exists(m_candidateDatabasePath);
  m_candidateDatabaseValid = false;
  m_candidateDatabaseRequiredBytes = 0;
  m_candidateDatabaseMigrationAllowed = false;
  m_candidateDatabaseFreshAllowed = false;
  m_candidateDatabaseMigrationRequiredBytes = 0;
  m_candidateDatabaseFreshRequiredBytes = 0;
  m_candidateDatabaseGuardIdentity.reset();
  m_candidateDatabaseWarning = QStringLiteral("Validating the selected database location...");

  const QString sourcePath = m_database.databasePath();
  const bool sourceMissing = !QFileInfo::exists(sourcePath);
  const auto location = dedup::DatabaseStorageManifest::resolve();
  const bool canonicalRestore = location && !location->pendingRelocation
    && storagePathsEqual(location->databasePath, sourcePath)
    && !storagePathsEqual(sourcePath, m_candidateDatabasePath)
    && (storagePathsEqual(m_candidateDatabasePath, location->defaultDatabasePath)
        || storagePathsEqual(m_candidateDatabasePath, location->roamingDatabasePath));
  auto promise = std::make_shared<QPromise<DatabaseCandidateResult>>();
  promise->start();
  m_databaseCandidateWatcher.setFuture(promise->future());
  // QFutureWatcher already delivers finished() on the GUI thread. A queued hop to qApp would hang
  // ~AppController, which blocks that thread in waitForFinished().
  const auto deliverResult = [promise](DatabaseCandidateResult result) {
    promise->addResult(std::move(result));
    promise->finish();
  };
  const auto candidateTask = QtConcurrent::run(
    [generation,
     directory,
     sourcePath,
     sourceMissing,
     canonicalRestore,
     cancellation,
     deliverResult]() {
      DatabaseCandidateResult result;
      result.generation = generation;
      result.databasePath =
        directory.isEmpty() ? QString()
                            : QDir(directory).filePath(QStringLiteral("dedup_cache_safe.sqlite"));
      if (cancellation->load(std::memory_order_acquire))
      {
        result.warning = QStringLiteral("Candidate validation was superseded.");
        deliverResult(std::move(result));
        return;
      }
      const QFileInfo directoryInfo(directory);
      if (directory.isEmpty() || !directoryInfo.exists() || !directoryInfo.isDir())
      {
        result.warning = QStringLiteral("Select an existing database storage directory.");
        deliverResult(std::move(result));
        return;
      }
      dedup::DatabaseRelocationHelperRequest request;
      request.operation = dedup::DatabaseRelocationHelperOperation::InspectCandidate;
      request.mode = dedup::DatabaseRelocationService::PrepareMode::ExistingDatabaseSnapshot;
      if (!sourceMissing)
      {
        request.sourceDatabasePath = sourcePath;
      }
      request.destinationDatabasePath = result.databasePath;
      if (canonicalRestore && QFileInfo::exists(result.databasePath))
      {
        const auto identity = dedup::DatabaseStorageManifest::capturePhysicalIdentity(result.databasePath, false);
        if (identity) request.identityAuthorization.destinationGuardIdentity = *identity;
      }
#ifdef FS_DEDUP_TESTING_STORAGE_RESERVE
      request.operatingReserveBytes = FS_DEDUP_TESTING_STORAGE_RESERVE;
#else
      request.operatingReserveBytes = dedup::DurableScanState::databaseFreeSpaceReserveBytes();
#endif
      const auto helperResult =
        dedup::DatabaseRelocationHelperClient().run(request, cancellation.get());
      if (cancellation->load(std::memory_order_acquire))
      {
        result.warning = QStringLiteral("Candidate validation was superseded.");
        deliverResult(std::move(result));
        return;
      }
      if (helperResult.finalEvent.has_value())
      {
        const auto& event = *helperResult.finalEvent;
        result.exists = event.candidateExists;
        result.valid = helperResult.success;
        if (result.valid && !result.exists)
          result.guardIdentity = request.identityAuthorization.destinationGuardIdentity;
        result.requiredBytes = event.requiredBytes;
        result.freshAllowed = result.valid && !result.exists;
        result.freshRequiredBytes = event.requiredBytes;
        result.inspection.acceptable = event.candidateAcceptable;
        result.inspection.sourceDatabasePath = event.sourceDatabasePath;
        result.inspection.destinationDirectory = event.destinationDirectory;
        result.inspection.destinationDatabasePath = event.destinationDatabasePath;
        result.inspection.fileSystem = event.fileSystem;
        result.inspection.sourceBytes = event.sourceBytes;
        result.inspection.requiredBytes = event.requiredBytes;
        result.inspection.availableBytes = event.availableBytes;
        result.inspection.warningMessage = event.warningMessage;
        result.inspection.errorMessage = event.errorMessage;
        result.validation.valid = event.success;
        result.validation.schemaVersion = event.schemaVersion;
        result.validation.rowCounts = event.rowCounts;
        result.validation.errorMessage = event.errorMessage;
        result.warning =
          result.valid && result.exists
            ? (sourceMissing
                 ? QStringLiteral("A valid existing database was found. %1")
                 : QStringLiteral(
                     "A valid existing database was found. It will be activated without merging; "
                     "the current database will be retained as an inactive backup. %1"))
                .arg(event.warningMessage)
                .trimmed()
            : (result.valid ? event.warningMessage : event.errorMessage);
      }
      else
      {
        result.warning = helperResult.errorMessage;
      }
      if (sourceMissing)
      {
        // Nothing can be moved, so the migration keeps its defaults: not allowed, 0 bytes.
        deliverResult(std::move(result));
        return;
      }
      const auto sourceFootprint =
        dedup::DatabaseRelocationService::databaseFootprintBytesForAdmission(sourcePath);
      const qint64 sourceBytes = sourceFootprint.value_or(std::numeric_limits<qint64>::max());
      const qint64 reserve = qMax<qint64>(0, request.operatingReserveBytes);
      result.migrationRequiredBytes =
        sourceBytes <= std::numeric_limits<qint64>::max() - reserve
          ? sourceBytes + reserve
          : std::numeric_limits<qint64>::max();
      result.migrationAllowed =
        sourceFootprint.has_value() && result.valid && !result.exists
        && result.inspection.availableBytes >= result.migrationRequiredBytes;
      if (result.valid && !result.exists && !result.migrationAllowed)
      {
        result.warning = QStringLiteral(
                           "%1 Start fresh has enough space; migration needs %2 bytes and is "
                           "disabled.")
                           .arg(
                             result.warning,
                             QString::number(result.migrationRequiredBytes))
                           .trimmed();
      }
      deliverResult(std::move(result));
    });
  Q_UNUSED(candidateTask);
}

void AppController::onDatabaseCandidateValidationFinished()
{
  QFuture<DatabaseCandidateResult> future = m_databaseCandidateWatcher.future();
  DatabaseCandidateResult result = future.takeResult();
  if (result.generation != m_databaseCandidateGeneration || m_shuttingDown
      || m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending)
  {
    if (m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending)
    {
      m_databaseCandidateCancelToken.reset();
    }
    return;
  }
  m_databaseCandidateCancelToken.reset();
  m_candidateDatabasePath = result.databasePath;
  m_candidateDatabaseExists = result.exists;
  m_candidateDatabaseValid = result.valid;
  m_candidateDatabaseRequiredBytes = result.requiredBytes;
  m_candidateDatabaseMigrationAllowed = result.migrationAllowed;
  m_candidateDatabaseFreshAllowed = result.freshAllowed;
  m_candidateDatabaseMigrationRequiredBytes = result.migrationRequiredBytes;
  m_candidateDatabaseFreshRequiredBytes = result.freshRequiredBytes;
  m_candidateDatabaseWarning =
    result.warning.isEmpty() && result.valid
      ? QStringLiteral("The selected local database location is ready.")
      : result.warning;
  m_candidateDatabaseGuardIdentity = result.guardIdentity;
  emit databaseCandidateChanged();
  emit databaseStorageChanged();
}

void AppController::dismissDatabaseCandidate()
{
  if (m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending)
  {
    setStatus(QStringLiteral("Wait for saved scan data to finish clearing."));
    return;
  }
  if (m_databaseCandidateCancelToken)
  {
    m_databaseCandidateCancelToken->store(true, std::memory_order_release);
    m_databaseCandidateCancelToken.reset();
  }
  ++m_databaseCandidateGeneration;
  m_candidateDatabasePath.clear();
  m_candidateDatabaseExists = false;
  m_candidateDatabaseValid = false;
  m_candidateDatabaseRequiredBytes = 0;
  m_candidateDatabaseMigrationAllowed = false;
  m_candidateDatabaseFreshAllowed = false;
  m_candidateDatabaseMigrationRequiredBytes = 0;
  m_candidateDatabaseFreshRequiredBytes = 0;
  m_candidateDatabaseWarning.clear();
  m_candidateDatabaseGuardIdentity.reset();
  emit databaseCandidateChanged();
}

void AppController::migrateDatabaseToCandidate()
{
  beginDatabaseStorageOperation(DatabaseStorageAction::Migrate);
}

void AppController::createFreshDatabaseAtCandidate()
{
  beginDatabaseStorageOperation(DatabaseStorageAction::Fresh);
}

void AppController::activateExistingDatabaseCandidate()
{
  beginDatabaseStorageOperation(DatabaseStorageAction::UseExisting);
}

void AppController::beginDatabaseStorageOperation(const DatabaseStorageAction action)
{
  // This action closes the dialog even when a preflight check rejects it. A leftover candidate
  // would keep background work paused.
  auto dismissCandidateOnExit = qScopeGuard([this]() { dismissDatabaseCandidate(); });
  if (!canChangeDatabaseLocation())
  {
    m_databaseStorageError = databaseLocationBlockReason();
    emit databaseStorageChanged();
    return;
  }
  if (
    m_candidateDatabasePath.isEmpty() || !m_candidateDatabaseValid
    || (action == DatabaseStorageAction::UseExisting) != m_candidateDatabaseExists)
  {
    m_databaseStorageError = QStringLiteral(
      "The selected database candidate is not valid for the requested action.");
    emit databaseStorageChanged();
    return;
  }
  if (
    !m_candidateDatabaseExists
    && ((action == DatabaseStorageAction::Migrate && !m_candidateDatabaseMigrationAllowed)
        || (action == DatabaseStorageAction::Fresh && !m_candidateDatabaseFreshAllowed)))
  {
    m_databaseStorageError =
      action == DatabaseStorageAction::Migrate
        ? QStringLiteral("The destination does not have enough free space to migrate the database.")
        : QStringLiteral("The destination does not have enough free space to start fresh.");
    emit databaseStorageChanged();
    return;
  }

  if (
    action == DatabaseStorageAction::Fresh && !m_databaseReady
    && !QFileInfo::exists(m_database.databasePath()))
  {
    switchDatabaseWithoutMoving(m_candidateDatabasePath);
    return;
  }

  if (action == DatabaseStorageAction::UseExisting)
  {
    const auto currentLocation = dedup::DatabaseStorageManifest::resolve();
    if (!currentLocation || !QFileInfo::exists(m_database.databasePath()))
    {
      dedup::DatabaseRelocationHelperRequest request;
      request.operation = dedup::DatabaseRelocationHelperOperation::ValidateExisting;
      request.mode = dedup::DatabaseRelocationService::PrepareMode::ExistingDatabaseSnapshot;
      request.sourceDatabasePath = m_database.databasePath();
      request.destinationDatabasePath = m_candidateDatabasePath;
      m_backgroundMaintenanceIdleTimer.stop();
      m_databaseStorageError.clear();
      m_databaseStoragePhase = DatabaseStoragePhase::Validating;
      m_databaseStorageStage = QStringLiteral("Validating the selected existing database...");
      m_databaseStorageProgress = -1.0;
      m_databaseStorageCancellable = true;
      auto cancellation = std::make_shared<std::atomic_bool>(false);
      m_databaseStorageCancelToken = cancellation;
      m_databaseStorageWatcher.setFuture(QtConcurrent::run([request, cancellation]() {
        const auto validation =
          dedup::DatabaseRelocationHelperClient().run(request, cancellation.get());
        DatabaseStorageOperationResult result;
        result.recoverySelection = true;
        result.action = DatabaseStorageAction::UseExisting;
        result.destinationDatabasePath = request.destinationDatabasePath;
        result.cancelled = cancellation->load(std::memory_order_acquire);
        result.success = validation.success && !result.cancelled;
        result.errorMessage = result.cancelled
                                ? QStringLiteral("Database relocation was cancelled.")
                                : validation.errorMessage;
        return result;
      }));
      emit databaseStorageChanged();
      return;
    }
  }

  m_backgroundMaintenanceIdleTimer.stop();
  m_databaseStorageError.clear();
  m_databaseStoragePhase = DatabaseStoragePhase::Preparing;
  m_databaseStorageStage = QStringLiteral("Preparing exclusive database access...");
  m_databaseStorageProgress = -1.0;
  m_databaseStorageCancellable = true;
  auto cancellation = std::make_shared<std::atomic_bool>(false);
  m_databaseStorageCancelToken = cancellation;
  emit databaseStorageChanged();
  notifyCanMoveMarkedToTrashDependencyChanged();

  const QString sourcePath = m_database.databasePath();
  const bool sourceWasReady = m_databaseReady;
  const QString destinationPath = m_candidateDatabasePath;
  const auto destinationGuardIdentity = m_candidateDatabaseGuardIdentity;
  // From here Preparing keeps background work paused. The asynchronous operation has its own copies
  // of the destination values, including the inspected guard identity.
  dismissDatabaseCandidate();
  dismissCandidateOnExit.dismiss();
  auto writer = std::exchange(m_dbWriteCoordinator, {});
  m_databaseReady = false;
  m_resultsReadyForTrash = false;
  m_database.close();

  QPointer<AppController> controller(this);
  const auto report =
    [controller](
      const DatabaseStoragePhase phase,
      const QString& stage,
      const double progress,
      const bool cancellable) {
      QMetaObject::invokeMethod(
        controller,
        [controller, phase, stage, progress, cancellable]() {
          if (controller.isNull() || controller->m_shuttingDown)
          {
            return;
          }
          controller->m_databaseStoragePhase = phase;
          controller->m_databaseStorageStage = stage;
          controller->m_databaseStorageProgress = progress;
          controller->m_databaseStorageCancellable = cancellable;
          emit controller->databaseStorageChanged();
        },
        Qt::QueuedConnection);
    };

  QFuture<DatabaseStorageOperationResult> future = QtConcurrent::run(
    [action,
     sourcePath,
     sourceWasReady,
     destinationPath,
     destinationGuardIdentity,
     writer = std::move(writer),
     cancellation,
     report]() mutable {
      DatabaseStorageOperationResult result;
      result.action = action;
      result.sourceDatabasePath = sourcePath;
      result.destinationDatabasePath = destinationPath;
      result.operationId = QUuid::createUuid().toString(QUuid::WithoutBraces);
      const auto cancelled = [&]() {
        return cancellation->load(std::memory_order_acquire);
      };
      const auto fail = [&](QString message) {
        result.cancelled = cancelled();
        result.errorMessage =
          result.cancelled ? QStringLiteral("Database relocation was cancelled.")
                           : std::move(message);
        return result;
      };

      report(
        DatabaseStoragePhase::Preparing,
        QStringLiteral("Stopping database writers..."),
        -1.0,
        true);
      if (writer != nullptr && !writer->stopAndJoin())
      {
        return fail(QStringLiteral("The database writer did not stop safely."));
      }
      writer.reset();
      if (cancelled())
      {
        return fail({});
      }

      QString operationError;
      if (!sourceWasReady && action != DatabaseStorageAction::UseExisting)
      {
        return fail(QStringLiteral(
          "The current database must be available to migrate it or preserve its configuration "
          "in a fresh database. Retry the current location or select a valid existing database."));
      }
      if (sourceWasReady)
      {
        report(
          DatabaseStoragePhase::Checkpointing,
          QStringLiteral("Checkpointing the current database..."),
          -1.0,
          true);
        if (!checkpointDatabaseForRelocation(sourcePath, &operationError, cancellation.get()))
        {
          return fail(operationError);
        }
        if (cancelled())
        {
          return fail({});
        }
      }

      auto location = dedup::DatabaseStorageManifest::resolve();
      if (!location)
      {
        return fail(location.error());
      }
      if (!storagePathsEqual(location->databasePath, sourcePath))
      {
        return fail(QStringLiteral(
          "The storage manifest changed while relocation was being prepared."));
      }

      const QString temporaryPath =
        destinationPath
        + QStringLiteral(".relocation-%1.tmp")
            .arg(result.operationId);
      dedup::PendingDatabaseRelocation pending;
      pending.operationId = result.operationId;
      pending.sourceDatabasePath = sourcePath;
      pending.destinationDatabasePath = destinationPath;
      pending.temporaryDatabasePath = temporaryPath;
      pending.destinationGuardIdentity = destinationGuardIdentity;
      pending.intentRecorded = true;
      switch (action)
      {
        case DatabaseStorageAction::Migrate:
          pending.intent = dedup::DatabaseRelocationIntent::Migrate;
          break;
        case DatabaseStorageAction::Fresh:
          pending.intent = dedup::DatabaseRelocationIntent::Fresh;
          break;
        case DatabaseStorageAction::UseExisting:
          pending.intent = dedup::DatabaseRelocationIntent::UseExisting;
          break;
      }
      location = dedup::DatabaseStorageManifest::beginRelocation(*location, pending);
      if (!location)
      {
        return fail(location.error());
      }

      if (action == DatabaseStorageAction::UseExisting)
      {
        report(
          DatabaseStoragePhase::Validating,
          QStringLiteral("Validating the selected existing database..."),
          -1.0,
          true);
        dedup::DatabaseRelocationHelperRequest validationRequest;
        validationRequest.operation =
          dedup::DatabaseRelocationHelperOperation::ValidateExisting;
        validationRequest.mode =
          dedup::DatabaseRelocationService::PrepareMode::ExistingDatabaseSnapshot;
        validationRequest.sourceDatabasePath = sourcePath;
        validationRequest.destinationDatabasePath = destinationPath;
        if (location->pendingRelocation.has_value())
        {
          const auto& pendingValidation = *location->pendingRelocation;
          validationRequest.identityAuthorization.sourceDatabaseIdentity =
            pendingValidation.sourceDatabaseIdentity;
          validationRequest.identityAuthorization.sourceParentIdentity =
            pendingValidation.sourceParentIdentity;
          validationRequest.identityAuthorization.destinationParentIdentity =
            pendingValidation.destinationParentIdentity;
          validationRequest.identityAuthorization.destinationDatabaseIdentity =
            pendingValidation.preparedDatabaseIdentity;
        }
        const dedup::DatabaseRelocationHelperClient helper;
        const auto validation = helper.run(validationRequest, cancellation.get());
        if (!validation.success)
        {
          static_cast<void>(
            dedup::DatabaseStorageManifest::clearPendingRelocation(*location, result.operationId));
          return fail(validation.errorMessage);
        }
        if (cancelled())
        {
          static_cast<void>(
            dedup::DatabaseStorageManifest::clearPendingRelocation(*location, result.operationId));
          return fail({});
        }
        location = dedup::DatabaseStorageManifest::markCopyReady(*location, result.operationId);
        if (!location)
        {
          return fail(location.error());
        }
      }
      else
      {
        report(
          action == DatabaseStorageAction::Fresh ? DatabaseStoragePhase::Creating
                                                 : DatabaseStoragePhase::Copying,
          action == DatabaseStorageAction::Fresh
            ? QStringLiteral(
                "Creating a fresh scan cache; profile configuration remains separate...")
            : QStringLiteral("Copying the current database..."),
          0.0,
          true);
        dedup::DatabaseRelocationHelperRequest request;
        request.operation = dedup::DatabaseRelocationHelperOperation::Prepare;
        request.sourceDatabasePath = sourcePath;
        request.destinationDatabasePath = destinationPath;
        if (!location->pendingRelocation.has_value())
        {
          return fail(QStringLiteral("The relocation manifest is missing its identity authorization."));
        }
        const auto& pendingAuthorization = *location->pendingRelocation;
        request.identityAuthorization.sourceDatabaseIdentity =
          pendingAuthorization.sourceDatabaseIdentity;
        request.identityAuthorization.sourceParentIdentity =
          pendingAuthorization.sourceParentIdentity;
        request.identityAuthorization.destinationParentIdentity =
          pendingAuthorization.destinationParentIdentity;
        request.identityAuthorization.destinationGuardIdentity = pendingAuthorization.destinationGuardIdentity;
#ifdef FS_DEDUP_TESTING_STORAGE_RESERVE
        request.operatingReserveBytes = FS_DEDUP_TESTING_STORAGE_RESERVE;
#else
        request.operatingReserveBytes = dedup::DurableScanState::databaseFreeSpaceReserveBytes();
#endif
        request.mode =
          action == DatabaseStorageAction::Fresh
            ? dedup::DatabaseRelocationService::PrepareMode::FreshPreservingTrash
            : dedup::DatabaseRelocationService::PrepareMode::ExistingDatabaseSnapshot;
        if (action == DatabaseStorageAction::Fresh)
        {
          dedup::DatabaseRelocationHelperRequest estimateRequest;
          estimateRequest.operation =
            dedup::DatabaseRelocationHelperOperation::EstimateFreshSize;
          estimateRequest.sourceDatabasePath = sourcePath;
          if (location->pendingRelocation.has_value())
          {
            const auto& pendingEstimate = *location->pendingRelocation;
            estimateRequest.identityAuthorization.sourceDatabaseIdentity =
              pendingEstimate.sourceDatabaseIdentity;
            estimateRequest.identityAuthorization.sourceParentIdentity =
              pendingEstimate.sourceParentIdentity;
          }
          const auto estimated =
            dedup::DatabaseRelocationHelperClient().run(estimateRequest, cancellation.get());
          if (!estimated.success || !estimated.finalEvent.has_value()
              || estimated.finalEvent->estimatedSnapshotBytes < 0)
          {
            return fail(
              estimated.errorMessage.isEmpty()
                ? QStringLiteral("The fresh database size estimate was unavailable.")
                : estimated.errorMessage);
          }
          request.estimatedSnapshotBytes = estimated.finalEvent->estimatedSnapshotBytes;
        }
        request.temporaryDatabasePath = temporaryPath;
        const dedup::DatabaseRelocationHelperClient helper;
        const auto prepared = helper.run(
          request,
          cancellation.get(),
          [report, action](const dedup::DatabaseRelocationHelperEvent& event) {
            if (event.type != dedup::DatabaseRelocationHelperEventType::Progress)
            {
              return;
            }
            report(
              action == DatabaseStorageAction::Fresh ? DatabaseStoragePhase::Creating
                                                     : DatabaseStoragePhase::Copying,
              event.stage,
              event.totalBytes > 0
                ? static_cast<double>(event.completedBytes)
                    / static_cast<double>(event.totalBytes)
                : -1.0,
              true);
          });
        if (!prepared.success)
        {
          const auto cleanupAuthorization =
            dedup::DatabaseStorageManifest::validateTemporaryCleanup(
              *location, result.operationId);
          QString cleanupError;
          bool removed = false;
          if (!cleanupAuthorization)
          {
            cleanupError = cleanupAuthorization.error();
          }
          else if (!QFileInfo::exists(temporaryPath))
          {
            removed = true;
          }
          else
          {
            auto expected = dedup::DatabaseStorageManifest::capturePhysicalIdentity(
              temporaryPath, false);
            if (!expected)
            {
              cleanupError = QStringLiteral(
                               "The interrupted temporary database identity could not be bound: %1")
                               .arg(expected.error());
            }
            else
            {
              removed = dedup::DatabaseRelocationService::removeDatabaseAndSidecars(
                temporaryPath, *expected, &cleanupError);
            }
          }
          if (!removed)
          {
            return fail(
              QStringLiteral(
                "%1 The interrupted temporary database was retained with its recovery manifest: "
                "%2")
                .arg(
                  prepared.errorMessage,
                  cleanupAuthorization ? cleanupError : cleanupAuthorization.error()));
          }
          const auto cleared =
            dedup::DatabaseStorageManifest::clearPendingRelocation(*location, result.operationId);
          if (!cleared)
          {
            return fail(
              QStringLiteral("%1 Recovery state could not be cleared: %2")
                .arg(prepared.errorMessage, cleared.error()));
          }
          return fail(prepared.errorMessage);
        }
        location = dedup::DatabaseStorageManifest::markCopyReady(*location, result.operationId);
        if (!location)
        {
          return fail(location.error());
        }
        if (cancelled())
        {
          const auto cleanupAuthorization =
            dedup::DatabaseStorageManifest::validateTemporaryCleanup(
              *location, result.operationId);
          QString cleanupError;
          if (
            cleanupAuthorization
            && location->pendingRelocation.has_value()
            && location->pendingRelocation->preparedDatabaseIdentity.has_value()
            && dedup::DatabaseRelocationService::removeDatabaseAndSidecars(
              temporaryPath,
              *location->pendingRelocation->preparedDatabaseIdentity,
              &cleanupError))
          {
            static_cast<void>(
              dedup::DatabaseStorageManifest::clearPendingRelocation(
                *location, result.operationId));
          }
          return fail({});
        }
        report(
          DatabaseStoragePhase::Publishing,
          QStringLiteral("Publishing the validated destination database..."),
          1.0,
          false);
        request.operation = dedup::DatabaseRelocationHelperOperation::Publish;
        if (location->pendingRelocation.has_value())
        {
          const auto& pendingPublication = *location->pendingRelocation;
          request.identityAuthorization.sourceDatabaseIdentity =
            pendingPublication.sourceDatabaseIdentity;
          request.identityAuthorization.sourceParentIdentity =
            pendingPublication.sourceParentIdentity;
          request.identityAuthorization.destinationParentIdentity =
            pendingPublication.destinationParentIdentity;
          request.identityAuthorization.temporaryDatabaseIdentity =
            pendingPublication.preparedDatabaseIdentity;
        }
        const auto published = helper.run(request);
        if (!published.success)
        {
          // Publication can fail after the rename has succeeded, for example while binding or
          // revalidating the final file. Keep the CopyReady manifest so startup can tell the
          // temporary copy from the published one and recover it.
          return fail(published.errorMessage);
        }
        location =
          dedup::DatabaseStorageManifest::markDestinationPublished(*location, result.operationId);
        if (!location)
        {
          return fail(location.error());
        }
      }

      if (action == DatabaseStorageAction::UseExisting)
      {
        report(
          DatabaseStoragePhase::Publishing,
          QStringLiteral("Recording the selected existing database..."),
          1.0,
          false);
        location =
          dedup::DatabaseStorageManifest::markDestinationPublished(*location, result.operationId);
        if (!location)
        {
          return fail(location.error());
        }
      }

      report(
        DatabaseStoragePhase::Activating,
        QStringLiteral("Activating the destination database..."),
        1.0,
        false);
      location = dedup::DatabaseStorageManifest::activateDestination(*location, result.operationId);
      if (!location)
      {
        return fail(location.error());
      }
      result.location = *location;
      result.destinationActivated = true;
      result.success = true;
      return result;
    });
  m_databaseStorageWatcher.setFuture(future);
}

void AppController::cancelDatabaseStorageOperation()
{
  if (m_databaseStorageCancelToken && m_databaseStorageCancellable)
  {
    m_databaseStorageCancelToken->store(true, std::memory_order_release);
    m_databaseStorageStage = QStringLiteral("Cancelling database storage operation...");
    m_databaseStorageCancellable = false;
    emit databaseStorageChanged();
  }
}

void AppController::onDatabaseStorageOperationFinished()
{
  QFuture<DatabaseStorageOperationResult> future = m_databaseStorageWatcher.future();
  DatabaseStorageOperationResult result = future.takeResult();
  m_databaseStorageCancelToken.reset();
  if (m_shuttingDown)
  {
    return;
  }

  if (result.recoverySelection)
  {
    m_databaseStoragePhase = DatabaseStoragePhase::Idle;
    m_databaseStorageStage.clear();
    m_databaseStorageCancellable = false;
    if (result.success)
    {
      switchDatabaseWithoutMoving(result.destinationDatabasePath);
      return;
    }
    m_databaseStorageError = result.errorMessage.isEmpty()
                               ? QStringLiteral("Database relocation failed.")
                               : result.errorMessage;
    emit databaseStorageChanged();
    return;
  }
  QString rebindError;
  if (!result.success)
  {
    m_databaseStoragePhase = DatabaseStoragePhase::Idle;
    m_databaseStorageStage.clear();
    m_databaseStorageProgress = -1.0;
    m_databaseStorageCancellable = false;
    m_databaseStorageError =
      result.errorMessage.isEmpty() ? QStringLiteral("Database relocation failed.")
                                    : result.errorMessage;
    if (!m_database.rebindDatabasePath(result.sourceDatabasePath, &rebindError))
    {
      m_databaseStorageError +=
        QStringLiteral(" The original database could not be reopened: %1").arg(rebindError);
    }
    emit databaseStorageChanged();
    if (result.startupRecovery)
    {
      // The manifest is left for the next start; re-running recovery here would loop.
      setStatus(m_databaseStorageError);
      if (m_scanStartRequestPending)
      {
        settlePendingScanStartAfterDatabaseFailure(
          QStringLiteral("Database storage recovery failed: %1").arg(m_databaseStorageError));
      }
      return;
    }
    if (!recoverPendingDatabaseRelocationAtStartup() || m_databaseStorageCancelToken)
    {
      return;
    }
    startDatabaseInitialization();
    return;
  }

  m_pendingDatabaseStorageActivation = result;
  m_databaseStoragePhase = DatabaseStoragePhase::Activating;
  m_databaseStorageStage = QStringLiteral("Reloading services from the new database...");
  m_databaseStorageProgress = -1.0;
  m_databaseStorageCancellable = false;
  if (!m_database.rebindDatabasePath(result.destinationDatabasePath, &rebindError))
  {
    const auto rollback = dedup::DatabaseStorageManifest::reactivateSourceAfterActivationFailure(
      result.location, result.operationId);
    m_pendingDatabaseStorageActivation.reset();
    m_databaseStoragePhase = DatabaseStoragePhase::Idle;
    m_databaseStorageStage.clear();
    m_databaseStorageError =
      QStringLiteral("The destination could not be opened: %1").arg(rebindError);
    if (rollback)
    {
      static_cast<void>(m_database.rebindDatabasePath(result.sourceDatabasePath));
      if (result.location.pendingRelocation
          && result.location.pendingRelocation->destinationGuardIdentity
          && !recoverPendingDatabaseRelocationAtStartup())
        return;
    }
    emit databaseStorageChanged();
    startDatabaseInitialization();
    return;
  }
  dismissDatabaseCandidate();
  emit databaseStorageChanged();
  startDatabaseInitialization();
}

void AppController::switchDatabaseWithoutMoving(const QString& databasePath)
{
  const auto selected = dedup::DatabaseStorageManifest::selectActiveForRecovery(databasePath);
  QString rebindError;
  if (!selected || !m_database.rebindDatabasePath(databasePath, &rebindError))
  {
    m_databaseStorageError = selected ? rebindError : selected.error();
    emit databaseStorageChanged();
    return;
  }
  // An earlier move away left the guard, and startup would ask to clear it like an old database.
  dedup::DatabaseRelocationService::removeCompatibilityGuard(databasePath);
  m_databaseStorageError.clear();
  emit databaseStorageChanged();
  startDatabaseInitialization();
}

void AppController::retryDatabaseLocation()
{
  if (m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending)
  {
    setStatus(QStringLiteral("Wait for saved scan data to finish clearing."));
    return;
  }
  if (!m_databaseReady && !m_databaseInitializing && !databaseStorageOperationInProgress())
  {
    m_databaseStorageError.clear();
    emit databaseStorageChanged();
    startDatabaseInitialization();
  }
}

void AppController::resetSavedSettings()
{
  if (
    m_databaseReady || !canChangeDatabaseLocation()
    || m_profileStateHealth.errorMessage.isEmpty())
  {
    return;
  }
  QString keptPath;
  if (!DatabaseManager::renameDamagedDatabase(
        m_profileStatePath, &keptPath, &m_databaseStorageError))
  {
    setStatus(m_databaseStorageError);
    emit databaseStorageChanged();
    return;
  }
  m_pendingResetStatus =
    QStringLiteral("Saved settings were damaged and are now empty. The damaged file is kept here: %1")
      .arg(QDir::toNativeSeparators(keptPath));
  retryDatabaseLocation();
}

void AppController::returnDatabaseToDefault()
{
  if (m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending)
  {
    setStatus(QStringLiteral("Wait for saved scan data to finish clearing."));
    return;
  }
  if (m_databaseReady && databaseLocationIsDefault())
  {
    setStatus(QStringLiteral("Saved scan data already uses the default location."));
    return;
  }
  const auto location = dedup::DatabaseStorageManifest::resolve();
  if (
    !location
    || (!m_databaseReady && !m_databaseInitializing && !m_databaseStorageError.isEmpty()))
  {
    switchDatabaseWithoutMoving(
      QDir(dedup::DatabaseStorageManifest::systemRoots().localAppDataDirectory)
        .filePath(QStringLiteral("dedup_cache_safe.sqlite")));
    return;
  }
  validateDatabaseDirectoryUrl(QUrl::fromLocalFile(QFileInfo(location->defaultDatabasePath).absolutePath()));
}

void AppController::openDatabaseDirectory() const
{
  if (!databaseDirectory().isEmpty())
  {
    QDesktopServices::openUrl(QUrl::fromLocalFile(databaseDirectory()));
  }
}

void AppController::copyDatabasePath() const
{
  copyTextToClipboard(databasePath());
}

void AppController::confirmScanIndexReset()
{
  const auto abortPreResetDrain = [this]() {
    if (!m_scanCacheResetDrainActive || m_scanCacheResetReinitializationPending
        || m_scanIndexResetInProgress)
    {
      return;
    }
    // Keep the accepted reset request, but don't leave readers and diagnostics disabled after a
    // failure before the reset.
    m_scanCacheResetDrainActive = false;
    emit scanStartStateChanged();
    notifyDirectoryIssueActionsAllowedChanged();
    notifyCanMoveMarkedToTrashDependencyChanged();
    emit cacheHealthChanged();
    emit cacheVerificationChanged();
    emit databaseStorageChanged();
  };
  const bool explicitResetRequest = m_scanCacheResetRequested;
  if (
    (!m_scanIndexResetRequired && !explicitResetRequest) || m_scanIndexResetInProgress
    || m_databaseInitializing || m_shuttingDown)
  {
    abortPreResetDrain();
    return;
  }
  const QString storageBlockReason = storageMaintenanceCommonBlockReason();
  const auto isTransientStorageBlock = [this](const QString& reason) {
    return reason == QStringLiteral("Wait for active database readers to finish.")
           || reason == QStringLiteral("Wait for the active scan or scan preparation to finish.")
           || reason == QStringLiteral("Wait for cache verification to finish.")
           || reason == QStringLiteral("Wait for database maintenance to finish.")
           || (m_cacheOpenFailed
               && reason
                    == QStringLiteral("Wait for database initialization or recovery to finish."));
  };
  const bool candidateValidationOnly =
    m_databaseCandidateWatcher.isRunning() && !databaseStorageOperationInProgress();
  if (!storageBlockReason.isEmpty()
      && !(candidateValidationOnly
           && storageBlockReason
                == QStringLiteral("Wait for the current database relocation to finish."))
      && !isTransientStorageBlock(storageBlockReason))
  {
    abortPreResetDrain();
    setStatus(storageBlockReason);
    return;
  }
  beginScanCacheResetDrain();
  // A reader can appear after the user confirms, for example the storage-diagnostics snapshot.
  // Don't throw the confirmation away for that. The reset cancels diagnostics below, and the
  // coordinator barrier drains every other reader within its time limit.
  if (m_scanning)
  {
    cancelScan();
    setStatus(QStringLiteral("Stopping the scan before clearing saved scan data..."));
    QTimer::singleShot(50, this, &AppController::confirmScanIndexReset);
    return;
  }
  if (m_scanFinishing || m_partialPersistenceInProgress || m_scanWatcher.isRunning())
  {
    setStatus(QStringLiteral("Stopping the scan before clearing saved scan data..."));
    QTimer::singleShot(50, this, &AppController::confirmScanIndexReset);
    return;
  }
  if (m_scanStartPendingAfterCleanup || m_excludedWorkRepairWatcher.isRunning())
  {
    if (m_excludedWorkRepairCancelToken)
    {
      m_excludedWorkRepairCancelToken->store(true, std::memory_order_release);
    }
    rejectScanStart(QStringLiteral(
      "Pending scan preparation was cancelled for the confirmed scan-cache reset."));
    setStatus(QStringLiteral("Waiting for the scan to stop before clearing saved scan data..."));
    QTimer::singleShot(50, this, &AppController::confirmScanIndexReset);
    return;
  }
  if (m_trashOperationInProgress || m_trashRecoveryInProgress)
  {
    abortPreResetDrain();
    setStatus(QStringLiteral("Wait for the current task to finish, then try again."));
    return;
  }
  if (m_manualCacheVerification
      && (m_cacheVerificationState == CacheVerificationState::Preparing
          || m_cacheVerificationState == CacheVerificationState::Running
          || m_cacheVerificationState == CacheVerificationState::Pausing
          || m_cacheVerificationState == CacheVerificationState::Paused
          || m_cacheVerificationState == CacheVerificationState::Cancelling))
  {
    cancelFullCacheVerification();
    setStatus(QStringLiteral("Stopping the saved results check before clearing..."));
    QTimer::singleShot(50, this, &AppController::confirmScanIndexReset);
    return;
  }
  if (
    m_cacheHealthVerificationInProgress || m_manualCacheVerificationRunWatcher.isRunning()
    || m_backgroundCleanupInProgress || m_backgroundCleanupWatcher.isRunning())
  {
    if (m_backgroundCleanupCancelToken)
    {
      m_backgroundCleanupCancelToken->store(true, std::memory_order_release);
    }
    setStatus(QStringLiteral("Waiting for background tasks to stop before clearing..."));
    QTimer::singleShot(50, this, &AppController::confirmScanIndexReset);
    return;
  }

  if (!scanCacheResetDrainIdle())
  {
    setStatus(QStringLiteral("Preparing to clear saved scan data..."));
    QTimer::singleShot(50, this, &AppController::confirmScanIndexReset);
    return;
  }

  // Take the reader barrier before changing reset state or detaching the writer. It rejects new
  // readers and gives existing ones the same time to cancel and finish as full compaction does.
  std::shared_ptr<DatabaseReadBarrierSession> resetBarrierSession =
    m_databaseReadBarrierSession;
  if (!resetBarrierSession || !resetBarrierSession->barrier
      || !resetBarrierSession->barrier->isActive())
  {
    releaseDatabaseReadBarrierSession(m_databaseReadBarrierSession);
    m_databaseReadBarrierSession = std::make_shared<DatabaseReadBarrierSession>();
    resetBarrierSession = m_databaseReadBarrierSession;
  }
  if (!m_databaseReadCoordinator)
  {
    releaseDatabaseReadBarrierSession(resetBarrierSession);
    abortPreResetDrain();
    setStatus(QStringLiteral("Couldn't clear saved scan data. Try again."));
    return;
  }
  if (!resetBarrierSession->barrier)
  {
    resetBarrierSession->barrier = std::make_shared<DatabaseReadBarrier>(
      m_databaseReadCoordinator->beginBarrier(QStringLiteral("scan-cache reset")));
  }
  // Zero wait: this is the GUI thread, and the 250 ms retry below is the wait.
  const DatabaseReadBarrierResult drained =
    resetBarrierSession->barrier->cancelAndWait(std::chrono::milliseconds::zero());
  if (!drained.drained)
  {
    if (!drained.remainingOwners.isEmpty())
    {
      const DatabaseReadOwner& owner = drained.remainingOwners.constFirst();
      const QString operationId = owner.operationId.isEmpty()
                                    ? QStringLiteral("unknown operation")
                                    : owner.operationId;
      qCInfo(dedup::diagnostics::database).noquote()
        << QStringLiteral(
             "Scan-cache reset waiting for active database reader: %1 (%2), age %3 ms.")
             .arg(operationId, databaseReadKindName(owner.kind))
             .arg(qMax<qint64>(0, owner.ageMs));
    }
    setStatus(QStringLiteral("Waiting to clear saved scan data..."));
    QTimer::singleShot(
      kScanCacheResetReaderRetryDelayMs, this, &AppController::confirmScanIndexReset);
    return;
  }

  // Save the review marker before detaching the writer. If the process crashes during the
  // replacement, the next start stays blocked until the user has reviewed the cache location.
  m_scanCacheResetReviewWasRequired = m_scanCacheResetReviewRequired;
  QString reviewPersistenceError;
  if (!persistScanCacheResetReviewState(true, &reviewPersistenceError))
  {
    m_scanCacheResetReviewRequired = true;
    emit scanCacheResetReviewChanged();
    qCWarning(dedup::diagnostics::database).noquote()
      << "The scan-cache reset was not started because the location-review state could not be "
         "saved:"
      << reviewPersistenceError;
    setStatus(QStringLiteral("Couldn't clear saved scan data. Try again."));
    releaseDatabaseReadBarrierSession(resetBarrierSession);
    abortPreResetDrain();
    return;
  }

  // Close the writer while the controller still owns it. On timeout the original database and the
  // writer stay in place for the next retry. Inside a future, the writer's destructor could block
  // without a limit. The reader barrier and drain stay active while retrying, because the writer
  // has been told to stop and no new scan may replace it.
  if (m_dbWriteCoordinator != nullptr
      && !m_dbWriteCoordinator->close(
        std::chrono::milliseconds(kScanCacheResetWriterCloseBudgetMs)))
  {
    setStatus(QStringLiteral("Clearing saved scan data..."));
    QTimer::singleShot(50, this, &AppController::confirmScanIndexReset);
    return;
  }

  m_scanIndexResetInProgress = true;
  m_scanIndexResetDeclined = false;
  m_scanCacheResetReinitializationPending = true;
  m_databaseReady = false;
  m_resultsReadyForTrash = false;
  // The recovery dialog shows this error and would stay open during the reset.
  m_databaseStorageError.clear();
  emit databaseStorageChanged();
  emit scanIndexResetStateChanged();
  notifyCanMoveMarkedToTrashDependencyChanged();
  setScanPhase(ScanPhase::Finalizing);
  setStatus(QStringLiteral("Clearing saved scan data. Your settings are kept..."));

  const QString databasePath = m_database.databasePath();
  // close() above has joined the writer, so destroying it here on the controller thread can't
  // block. Do it before the database is detached.
  m_dbWriteCoordinator.reset();
  m_database.close();

  QFuture<ScanIndexResetResult> future = QtConcurrent::run([databasePath]() {
    ScanIndexResetResult result;
    result.success = DatabaseManager::resetScanCacheAtPath(
      databasePath,
      DatabaseManager::CleanResetConfirmation::Confirmed,
      &result.resetResult,
      &result.errorMessage);
    return result;
  });
  m_scanIndexResetWatcher.setFuture(future);
}

void AppController::declineScanIndexReset()
{
  if (!m_scanIndexResetRequired || m_scanIndexResetInProgress)
  {
    return;
  }
  m_scanIndexResetDeclined = true;
  // The cache is older than the 1.0 baseline or fails its layout check. Nothing in it can be
  // queried or recycled safely, so it stays unused.
  setStatus(
    QStringLiteral("Saved scan data is from an older version. Confirm the reset to scan again."));
}

void AppController::acknowledgeScanCacheResetReview()
{
  if (!m_scanCacheResetReviewRequired)
  {
    return;
  }
  QString persistenceError;
  if (!persistScanCacheResetReviewState(false, &persistenceError))
  {
    qCWarning(dedup::diagnostics::database).noquote()
      << "Scan-cache location review acknowledgement could not be saved:" << persistenceError;
    setStatus(QStringLiteral("Couldn't save your choice. Try again."));
    return;
  }
  m_scanCacheResetReviewRequired = false;
  emit scanCacheResetReviewChanged();
  emit scanStartStateChanged();
  // Only this message says where a damaged file was kept.
  if (!m_statusMessage.contains(QStringLiteral(".damaged-")))
  {
    setStatus(QStringLiteral("Done. Start a scan when you're ready."));
  }
}

void AppController::onScanIndexResetFinished()
{
  const ScanIndexResetResult result = m_scanIndexResetWatcher.result();
  m_scanIndexResetInProgress = false;
  // If an optional Cache Health reset fails to publish, the original cache is still valid, so don't
  // force a schema reset. A reset that was already required stays required until one succeeds.
  if (result.success)
  {
    m_scanIndexResetRequired = false;
  }
  m_scanIndexResetDeclined = false;
  if (result.success)
  {
    m_scanIndexCacheBytes = 0;
    m_scanIndexSourceSchemaVersion = dedup::kCurrentDatabaseSchemaVersion;
    const int unfinishedTrashOperations = result.resetResult.unfinishedTrashOperations;
    m_pendingResetStatus = !result.resetResult.damagedDatabasePath.isEmpty()
                                      ? QStringLiteral(
                                        "Saved scan data was damaged and is now empty. The "
                                        "damaged file is kept here: %1")
                                          .arg(QDir::toNativeSeparators(
                                            result.resetResult.damagedDatabasePath))
                                          + (unfinishedTrashOperations == 0
                                               ? QString()
                                               : QStringLiteral(
                                                   ". It lists %1 unfinished move(s) to the "
                                                   "Recycle Bin, so look for those files there")
                                                   .arg(unfinishedTrashOperations))
                                      : m_scanCacheResetRequested
                                      ? QStringLiteral(
                                        "Scan cache reset completed. Review the storage location "
                                        "in Settings; no scan was started. The separate profile "
                                        "configuration was unchanged and %1 Recycle Bin journal "
                                        "item(s) were preserved.")
                                          .arg(result.resetResult.preservedTrashItems)
                                          : QStringLiteral(
                                        "Scan cache reset completed. The separate profile "
                                        "configuration was unchanged; %1 Recycle Bin journal "
                                        "item(s) were preserved.")
                                          .arg(result.resetResult.preservedTrashItems);
    const bool reviewChanged = !m_scanCacheResetReviewRequired;
    m_scanCacheResetReviewRequired = true;
    if (reviewChanged)
    {
      emit scanCacheResetReviewChanged();
    }
    // The marker was written before detaching. Write it again after success, so a direct or
    // recovered completion can't set the in-memory flag without a saved one.
    QString reviewPersistenceError;
    if (!persistScanCacheResetReviewState(true, &reviewPersistenceError))
    {
      m_pendingResetStatus.append(
        QStringLiteral(" Location-review persistence warning: %1").arg(reviewPersistenceError));
    }
  }
  else
  {
    m_pendingResetStatus =
      QStringLiteral("Scan-index reset failed safely: %1").arg(result.errorMessage);
    QString reviewPersistenceError;
    if (m_scanCacheResetReviewWasRequired)
    {
      // A failed retry must not count as acknowledging the review left by an earlier successful
      // reset. Save the marker again so a retry and a crash recovery both stay blocked.
      if (!persistScanCacheResetReviewState(true, &reviewPersistenceError))
      {
        m_pendingResetStatus.append(
          QStringLiteral(" Location-review marker could not be preserved: %1")
            .arg(reviewPersistenceError));
      }
      m_scanCacheResetReviewRequired = true;
    }
    else
    {
      if (persistScanCacheResetReviewState(false, &reviewPersistenceError))
      {
        if (m_scanCacheResetReviewRequired)
        {
          m_scanCacheResetReviewRequired = false;
          emit scanCacheResetReviewChanged();
        }
      }
      else
      {
        // If the marker from before the reset can't be cleared, keep the review required. The user
        // can acknowledge again once storage works.
        m_scanCacheResetReviewRequired = true;
        m_pendingResetStatus.append(
          QStringLiteral(" Location-review marker could not be cleared: %1")
            .arg(reviewPersistenceError));
      }
    }
  }
  m_scanCacheResetReviewWasRequired = false;
  m_scanCacheResetRequested = false;
  emit scanIndexResetStateChanged();
  // No scan starts here. After a successful reset the user has to acknowledge the location review
  // first.
  resetScanProgressState();
  m_databaseReady = false;
  startDatabaseInitialization();
}
