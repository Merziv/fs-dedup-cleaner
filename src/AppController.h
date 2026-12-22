#pragma once

#include "DatabaseManager.h"
#include "DatabaseReadCoordinator.h"
#include "DatabaseRelocationService.h"
#include "DatabaseStorageLocation.h"
#include "DuplicateQueryService.h"
#include "MaintenanceService.h"
#include "ProgressMailbox.h"
#include "ProfileStateStore.h"
#include "ScanTypes.h"
#include "ScanUniqueCheckedSnapshot.h"
#include "ScanWorker.h"
#include "ScopeAuthorization.h"
#include "SourceVolumeHealth.h"
#include "SourceVolumeHealthHelperClient.h"
#include "TrashService.h"

#include <QtCore/QAbstractItemModel>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFutureWatcher>
#include <QtCore/QHash>
#include <QtCore/QMutex>
#include <QtCore/QObject>
#include <QtCore/QQueue>
#include <QtCore/QRandomGenerator>
#include <QtCore/QSet>
#include <QtCore/QStringList>
#include <QtCore/QThreadPool>
#include <QtCore/QTimer>
#include <QtCore/QUrl>
#include <QtCore/QVariantList>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <map>
#include <mutex>
#include <optional>
#include <stop_token>

class AppVariantListModel;
class DbWriteCoordinator;
namespace dedup {
class ResourceGovernor;
class WorkScheduler;
}  // namespace dedup

class AppController : public QObject
{
  Q_OBJECT
  Q_DISABLE_COPY_MOVE(AppController)

  Q_PROPERTY(QStringList scopes READ scopes NOTIFY scopesChanged)
  Q_PROPERTY(QStringList excludedScopes READ excludedScopes NOTIFY excludedScopesChanged)
  Q_PROPERTY(QStringList enabledScopes READ enabledScopes NOTIFY enabledScopesChanged)
  Q_PROPERTY(
    QStringList enabledExcludedScopes READ enabledExcludedScopes NOTIFY
      enabledExcludedScopesChanged)
  Q_PROPERTY(
    QStringList quarantinedScopes READ quarantinedScopes NOTIFY quarantinedScopesChanged)
  Q_PROPERTY(QVariantMap scopeStorageInfo READ scopeStorageInfo NOTIFY scopeStorageInfoChanged)
  Q_PROPERTY(bool scanning READ scanning NOTIFY scanningChanged)
  Q_PROPERTY(bool databaseInitializing READ databaseInitializing NOTIFY databaseInitializingChanged)
  Q_PROPERTY(bool closeGuardRequired READ closeGuardRequired NOTIFY shutdownStateChanged)
  Q_PROPERTY(QStringList closeGuardReasons READ closeGuardReasons NOTIFY shutdownStateChanged)
  Q_PROPERTY(int shutdownPhase READ shutdownPhase NOTIFY shutdownStateChanged)
  Q_PROPERTY(QString shutdownStatus READ shutdownStatus NOTIFY shutdownStateChanged)
  Q_PROPERTY(bool shutdownReady READ shutdownReady NOTIFY shutdownStateChanged)
  Q_PROPERTY(int shutdownWaitOwner READ shutdownWaitOwner NOTIFY shutdownStateChanged)
  Q_PROPERTY(QString shutdownWaitOwnerLabel READ shutdownWaitOwnerLabel NOTIFY shutdownStateChanged)
  Q_PROPERTY(QStringList shutdownBlockerDetails READ shutdownBlockerDetails NOTIFY shutdownStateChanged)
  Q_PROPERTY(qint64 shutdownElapsedMs READ shutdownElapsedMs NOTIFY shutdownStateChanged)
  Q_PROPERTY(bool shutdownCancelAvailable READ shutdownCancelAvailable NOTIFY shutdownStateChanged)
  Q_PROPERTY(bool shutdownForceExitAvailable READ shutdownForceExitAvailable NOTIFY shutdownStateChanged)
  Q_PROPERTY(int scanPhase READ scanPhase NOTIFY scanStateChanged)
  Q_PROPERTY(bool canRequestScanStart READ canRequestScanStart NOTIFY scanStartStateChanged)
  Q_PROPERTY(int scanStartPhase READ scanStartPhase NOTIFY scanStartStateChanged)
  Q_PROPERTY(QString scanStartBlockReason READ scanStartBlockReason NOTIFY scanStartStateChanged)
  Q_PROPERTY(int scanKind READ scanKind NOTIFY scanStateChanged)
  Q_PROPERTY(bool baselineCoverageComplete READ baselineCoverageComplete NOTIFY scanStateChanged)
  Q_PROPERTY(
    qint64 directoriesCompleted READ directoriesCompleted NOTIFY scanFrontierProgressChanged)
  Q_PROPERTY(qint64 directoriesPending READ directoriesPending NOTIFY scanFrontierProgressChanged)
  Q_PROPERTY(
    QString currentScanDirectory READ currentScanDirectory NOTIFY scanFrontierProgressChanged)
  Q_PROPERTY(
    qint64 currentDirectoryEntriesProcessed READ currentDirectoryEntriesProcessed NOTIFY
      scanFrontierProgressChanged)
  Q_PROPERTY(
    qint64 currentDirectoryFilesDiscovered READ currentDirectoryFilesDiscovered NOTIFY
      scanFrontierProgressChanged)
  Q_PROPERTY(
    qint64 changedFilesProcessed READ changedFilesProcessed NOTIFY scanFrontierProgressChanged)
  Q_PROPERTY(
    qint64 changedFilesPending READ changedFilesPending NOTIFY scanFrontierProgressChanged)
  Q_PROPERTY(QVariantList scanScopeProgress READ scanScopeProgress NOTIFY scanFrontierProgressChanged)
  Q_PROPERTY(
    QVariantList scanVolumeProgress READ scanVolumeProgress NOTIFY scanFrontierProgressChanged)
  Q_PROPERTY(
    bool hasDeferredScanVolumes READ hasDeferredScanVolumes NOTIFY scanFrontierProgressChanged)
  Q_PROPERTY(
    QString deferredScanSummary READ deferredScanSummary NOTIFY scanFrontierProgressChanged)
  Q_PROPERTY(
    bool scanIndexResetRequired READ scanIndexResetRequired NOTIFY scanIndexResetStateChanged)
  Q_PROPERTY(
    bool scanIndexResetInProgress READ scanIndexResetInProgress NOTIFY scanIndexResetStateChanged)
  Q_PROPERTY(
    bool scanCacheResetReviewRequired READ scanCacheResetReviewRequired NOTIFY
      scanCacheResetReviewChanged)
  Q_PROPERTY(qint64 scanIndexCacheBytes READ scanIndexCacheBytes NOTIFY scanIndexResetStateChanged)
  Q_PROPERTY(
    int scanIndexSourceSchemaVersion READ scanIndexSourceSchemaVersion NOTIFY
      scanIndexResetStateChanged)
  Q_PROPERTY(double progress READ progress NOTIFY progressChanged)
  Q_PROPERTY(int scanProcessed READ scanProcessed NOTIFY scanProgressCountsChanged)
  // scanChecked remains the operation-local validation-event counter for
  // compatibility.  The user-facing count uses the generation-scoped
  // unique snapshot when it is authoritative and known.
  Q_PROPERTY(qint64 scanChecked READ scanChecked NOTIFY scanProgressCountsChanged)
  Q_PROPERTY(qint64 scanDisplayChecked READ scanDisplayChecked NOTIFY scanProgressCountsChanged)
  Q_PROPERTY(bool scanDisplayCheckedKnown READ scanDisplayCheckedKnown NOTIFY scanProgressCountsChanged)
  Q_PROPERTY(bool scanRecheckPass READ scanRecheckPass NOTIFY scanProgressCountsChanged)
  Q_PROPERTY(qint64 scanProvisionalCheckedCount READ scanProvisionalCheckedCount NOTIFY
               scanProgressCountsChanged)
  Q_PROPERTY(qint64 scanUniqueCheckedCount READ scanUniqueCheckedCount NOTIFY scanProgressCountsChanged)
  Q_PROPERTY(bool scanUniqueCheckedCountKnown READ scanUniqueCheckedCountKnown NOTIFY scanProgressCountsChanged)
  Q_PROPERTY(int scanTotal READ scanTotal NOTIFY scanProgressCountsChanged)
  Q_PROPERTY(
    qint64 scanDiscoveredCandidates READ scanDiscoveredCandidates NOTIFY
      scanProgressCountsChanged)
  Q_PROPERTY(qint64 scanPlannedTotal READ scanPlannedTotal NOTIFY scanProgressCountsChanged)
  Q_PROPERTY(
    bool scanPlannedTotalFinal READ scanPlannedTotalFinal NOTIFY scanProgressCountsChanged)
  Q_PROPERTY(
    bool scanPlannedTotalProvisional READ scanPlannedTotalProvisional NOTIFY scanProgressCountsChanged)
  Q_PROPERTY(qint64 scanRemainingKnown READ scanRemainingKnown NOTIFY scanProgressCountsChanged)
  Q_PROPERTY(qint64 scanElapsedMs READ scanElapsedMs NOTIFY scanProgressCountsChanged)
  Q_PROPERTY(bool scanDiscoveryRecentlyMoved READ scanDiscoveryRecentlyMoved NOTIFY
               scanTelemetryChanged)
  Q_PROPERTY(
    qint64 scanEstimatedRemainingMs READ scanEstimatedRemainingMs NOTIFY
      scanProgressCountsChanged)
  Q_PROPERTY(bool scanEtaStable READ scanEtaStable NOTIFY scanProgressCountsChanged)
  Q_PROPERTY(
    qint64 scanValidatedCandidates READ scanValidatedCandidates NOTIFY scanTelemetryChanged)
  Q_PROPERTY(qint64 scanReusedHashes READ scanReusedHashes NOTIFY scanTelemetryChanged)
  Q_PROPERTY(qint64 scanContentHashedFiles READ scanContentHashedFiles NOTIFY scanTelemetryChanged)
  Q_PROPERTY(qint64 scanContentHashedBytes READ scanContentHashedBytes NOTIFY scanTelemetryChanged)
  Q_PROPERTY(
    double scanValidationFilesPerSecond READ scanValidationFilesPerSecond NOTIFY
      scanTelemetryChanged)
  Q_PROPERTY(double scanHashMiBPerSecond READ scanHashMiBPerSecond NOTIFY scanTelemetryChanged)
  Q_PROPERTY(
    int scanActiveValidationWorkers READ scanActiveValidationWorkers NOTIFY scanTelemetryChanged)
  Q_PROPERTY(int scanContentReaderLimit READ scanContentReaderLimit NOTIFY scanTelemetryChanged)
  Q_PROPERTY(QVariantMap scanMetadataUtilization READ scanMetadataUtilization NOTIFY scanTelemetryChanged)
  Q_PROPERTY(qint64 scanDatabaseWaitMs READ scanDatabaseWaitMs NOTIFY scanTelemetryChanged)
  Q_PROPERTY(qint64 scanStageRowsPending READ scanStageRowsPending NOTIFY scanTelemetryChanged)
  Q_PROPERTY(qint64 scanStageRowsCommitted READ scanStageRowsCommitted NOTIFY scanTelemetryChanged)
  Q_PROPERTY(
    double scanDeviceReadMiBPerSecond READ scanDeviceReadMiBPerSecond NOTIFY
      scanTelemetryChanged)
  Q_PROPERTY(quint64 scanRollingHeadSlotSequence READ scanRollingHeadSlotSequence NOTIFY
               scanTelemetryChanged)
  Q_PROPERTY(quint64 scanRollingPreparedSlotSequence READ scanRollingPreparedSlotSequence NOTIFY
               scanTelemetryChanged)
  Q_PROPERTY(QString scanRollingHeadSlotState READ scanRollingHeadSlotState NOTIFY
               scanTelemetryChanged)
  Q_PROPERTY(QString scanRollingPreparedSlotState READ scanRollingPreparedSlotState NOTIFY
               scanTelemetryChanged)
  Q_PROPERTY(qint64 scanRollingActiveCandidates READ scanRollingActiveCandidates NOTIFY
               scanTelemetryChanged)
  Q_PROPERTY(qint64 scanRollingPreparedCandidates READ scanRollingPreparedCandidates NOTIFY
               scanTelemetryChanged)
  Q_PROPERTY(qint64 scanRollingSealedCandidates READ scanRollingSealedCandidates NOTIFY
               scanTelemetryChanged)
  Q_PROPERTY(qint64 scanRollingValidatedUncommitted READ scanRollingValidatedUncommitted NOTIFY
               scanTelemetryChanged)
  Q_PROPERTY(qint64 scanRollingWriterQueueDelayMs READ scanRollingWriterQueueDelayMs NOTIFY
               scanTelemetryChanged)
  Q_PROPERTY(qint64 scanRollingStageWriteDurationMs READ scanRollingStageWriteDurationMs NOTIFY
               scanTelemetryChanged)
  Q_PROPERTY(qint64 scanRollingCommitDurationMs READ scanRollingCommitDurationMs NOTIFY
               scanTelemetryChanged)
  Q_PROPERTY(bool scanRollingCommitMetricsValid READ scanRollingCommitMetricsValid NOTIFY
               scanTelemetryChanged)
  Q_PROPERTY(quint64 scanRollingLastCompletedHeadSlotSequence
               READ scanRollingLastCompletedHeadSlotSequence NOTIFY scanTelemetryChanged)
  Q_PROPERTY(qint64 scanRollingValidatorIdleMs READ scanRollingValidatorIdleMs NOTIFY
               scanTelemetryChanged)
  Q_PROPERTY(int scanRollingCommitQueueDepth READ scanRollingCommitQueueDepth NOTIFY
               scanTelemetryChanged)
  Q_PROPERTY(qint64 scanRollingProducerWaitMs READ scanRollingProducerWaitMs NOTIFY
               scanTelemetryChanged)
  Q_PROPERTY(double scanRollingCommitOverlapPercent READ scanRollingCommitOverlapPercent NOTIFY
               scanTelemetryChanged)
  Q_PROPERTY(qint64 scanRollingPreparedCapacity READ scanRollingPreparedCapacity NOTIFY
               scanTelemetryChanged)
  Q_PROPERTY(qint64 scanRollingAdaptiveTargetCandidates READ scanRollingAdaptiveTargetCandidates NOTIFY
               scanTelemetryChanged)
  Q_PROPERTY(qint64 scanRollingHeadReservedCandidates READ scanRollingHeadReservedCandidates NOTIFY
               scanTelemetryChanged)
  Q_PROPERTY(qint64 scanRollingPreparedReservedCandidates READ scanRollingPreparedReservedCandidates NOTIFY
               scanTelemetryChanged)
  Q_PROPERTY(double scanRollingCommittedFilesPerSecond READ scanRollingCommittedFilesPerSecond NOTIFY
               scanTelemetryChanged)
  Q_PROPERTY(qint64 scanRollingPredictedWalBytes READ scanRollingPredictedWalBytes NOTIFY
               scanTelemetryChanged)
  Q_PROPERTY(qint64 scanRollingPredictedCandidateMemoryBytes READ
               scanRollingPredictedCandidateMemoryBytes NOTIFY scanTelemetryChanged)
  Q_PROPERTY(QString scanRollingAdaptiveDecisionReason READ scanRollingAdaptiveDecisionReason NOTIFY
               scanTelemetryChanged)
  Q_PROPERTY(int scanRollingHeadSlotStateCode READ scanRollingHeadSlotStateCode NOTIFY
               scanTelemetryChanged)
  Q_PROPERTY(int scanRollingPreparedSlotStateCode READ scanRollingPreparedSlotStateCode NOTIFY
               scanTelemetryChanged)
  Q_PROPERTY(int scanWaitReason READ scanWaitReason NOTIFY scanTelemetryChanged)
  Q_PROPERTY(QString scanWaitDetail READ scanWaitDetail NOTIFY scanTelemetryChanged)
  Q_PROPERTY(int scanCancellationStep READ scanCancellationStep NOTIFY scanTelemetryChanged)
  Q_PROPERTY(int scanTerminationReason READ scanTerminationReason NOTIFY scanTerminationChanged)
  Q_PROPERTY(QString scanCancellationOrigin READ scanCancellationOrigin NOTIFY scanTerminationChanged)
  Q_PROPERTY(QString scanTerminationDescription READ scanTerminationDescription NOTIFY scanTerminationChanged)
  Q_PROPERTY(QString scanTerminalWaitDetail READ scanTerminalWaitDetail NOTIFY scanTerminationChanged)
  Q_PROPERTY(quint64 scanTelemetryRevision READ scanTelemetryRevision NOTIFY scanTelemetryChanged)
  Q_PROPERTY(
    QString scanPlateauReason READ scanPlateauReason NOTIFY scanPlateauDiagnosticsChanged)
  Q_PROPERTY(
    qint64 scanProgressSecondsSinceUpdate READ scanProgressSecondsSinceUpdate NOTIFY
      scanPlateauDiagnosticsChanged)
  Q_PROPERTY(QString statusMessage READ statusMessage NOTIFY statusMessageChanged)
  Q_PROPERTY(
    bool showingPreviousResults READ showingPreviousResults NOTIFY showingPreviousResultsChanged)
  Q_PROPERTY(
    bool partialResultsAvailable READ partialResultsAvailable NOTIFY partialResultsAvailableChanged)
  Q_PROPERTY(
    bool canEditTrashMarks READ canEditTrashMarks NOTIFY canEditTrashMarksChanged)
  Q_PROPERTY(
    QString trashActionBlockReason READ trashActionBlockReason NOTIFY
      canMoveMarkedToTrashChanged)
  Q_PROPERTY(
    qint64 unresolvedTrashHistoryCount READ unresolvedTrashHistoryCount NOTIFY
      trashRecoveryStateChanged)
  Q_PROPERTY(
    bool canAcknowledgeUnresolvedTrashHistory READ canAcknowledgeUnresolvedTrashHistory NOTIFY
      trashRecoveryStateChanged)
  Q_PROPERTY(
    bool trashHistoryAcknowledgementInProgress READ trashHistoryAcknowledgementInProgress NOTIFY
      trashRecoveryStateChanged)
  // Compatibility surface for older QML bundles. Partial results are no longer globally read-only.
  Q_PROPERTY(
    bool partialResultsReadOnly READ partialResultsReadOnly NOTIFY partialResultsReadOnlyChanged)
  Q_PROPERTY(QVariantList duplicateGroups READ duplicateGroups NOTIFY duplicateGroupsChanged)
  Q_PROPERTY(QAbstractItemModel* duplicateGroupModel READ duplicateGroupModel CONSTANT)
  Q_PROPERTY(int duplicateGroupCount READ duplicateGroupCount NOTIFY duplicateGroupsChanged)
  Q_PROPERTY(
    qint64 duplicateGroupTotalCount READ duplicateGroupTotalCount NOTIFY duplicateGroupsChanged)
  Q_PROPERTY(int minimumDuplicateCopies READ minimumDuplicateCopies WRITE setMinimumDuplicateCopies
               NOTIFY minimumDuplicateCopiesChanged)
  Q_PROPERTY(QVariantMap overviewMetrics READ overviewMetrics NOTIFY overviewMetricsChanged)
  Q_PROPERTY(QString groupSearchQuery READ groupSearchQuery WRITE setGroupSearchQuery
               NOTIFY groupSearchQueryChanged)
  Q_PROPERTY(qint64 matchingDuplicateGroupTotalCount READ matchingDuplicateGroupTotalCount
               NOTIFY duplicateGroupsChanged)
  Q_PROPERTY(bool matchingDuplicateGroupTotalCountKnown READ matchingDuplicateGroupTotalCountKnown
               NOTIFY duplicateGroupsChanged)
  Q_PROPERTY(int duplicateGroupPageStart READ duplicateGroupPageStart NOTIFY duplicateGroupsChanged)
  Q_PROPERTY(
    QString lastScanCommitSummary READ lastScanCommitSummary NOTIFY scanCommitSummaryChanged)
  Q_PROPERTY(
    bool duplicateGroupsCanLoadMore READ duplicateGroupsCanLoadMore NOTIFY
      duplicateGroupPaginationChanged)
  Q_PROPERTY(
    bool duplicateGroupsCanLoadPrevious READ duplicateGroupsCanLoadPrevious NOTIFY
      duplicateGroupPaginationChanged)
  Q_PROPERTY(
    bool duplicateGroupsLoadingMore READ duplicateGroupsLoadingMore NOTIFY
      duplicateGroupPaginationChanged)
  Q_PROPERTY(
    int duplicateGroupsLoadPhase READ duplicateGroupsLoadPhase NOTIFY duplicateGroupsLoadStateChanged)
  Q_PROPERTY(
    bool duplicateGroupsLoadInProgress READ duplicateGroupsLoadInProgress NOTIFY
      duplicateGroupsLoadStateChanged)
  Q_PROPERTY(
    QString duplicateGroupsLoadStatus READ duplicateGroupsLoadStatus NOTIFY
      duplicateGroupsLoadStateChanged)
  Q_PROPERTY(QVariantList selectedFiles READ selectedFiles NOTIFY selectedFilesChanged)
  Q_PROPERTY(QAbstractItemModel* selectedFileModel READ selectedFileModel CONSTANT)
  Q_PROPERTY(int selectedFileCount READ selectedFileCount NOTIFY selectedFilesChanged)
  Q_PROPERTY(int selectedGroupFileCount READ selectedGroupFileCount NOTIFY selectedGroupChanged)
  Q_PROPERTY(bool selectedFilesPartial READ selectedFilesPartial NOTIFY selectedFilesChanged)
  Q_PROPERTY(
    bool selectedGroupByLocationEnabled READ selectedGroupByLocationEnabled NOTIFY
      selectedGroupLocationsChanged)
  Q_PROPERTY(
    qint64 selectedGroupLocationCount READ selectedGroupLocationCount NOTIFY
      selectedGroupLocationsChanged)
  Q_PROPERTY(
    bool selectedGroupLocationsLoading READ selectedGroupLocationsLoading NOTIFY
      selectedGroupLocationsChanged)
  Q_PROPERTY(
    QString selectedGroupLocationsError READ selectedGroupLocationsError NOTIFY
      selectedGroupLocationsChanged)
  Q_PROPERTY(
    QAbstractItemModel* selectedLocationBucketModel READ selectedLocationBucketModel CONSTANT)
  Q_PROPERTY(int mediaMode READ mediaMode WRITE setMediaMode NOTIFY mediaModeChanged)
  Q_PROPERTY(
    bool cleanupModeEnabled READ cleanupModeEnabled WRITE setCleanupModeEnabled NOTIFY
      cleanupModeEnabledChanged)
  Q_PROPERTY(
    bool hashDuringDiscoveryEnabled READ hashDuringDiscoveryEnabled WRITE
      setHashDuringDiscoveryEnabled NOTIFY hashDuringDiscoveryEnabledChanged)
  Q_PROPERTY(int groupSort READ groupSort WRITE setGroupSort NOTIFY groupSortChanged)
  Q_PROPERTY(int fileSort READ fileSort WRITE setFileSort NOTIFY fileSortChanged)
  Q_PROPERTY(QString selectedGroupKey READ selectedGroupKey NOTIFY selectedGroupChanged)
  Q_PROPERTY(
    bool selectedGroupDetailsLoading READ selectedGroupDetailsLoading NOTIFY
      selectedGroupDetailsStateChanged)
  Q_PROPERTY(
    QString selectedGroupDetailsError READ selectedGroupDetailsError NOTIFY
      selectedGroupDetailsStateChanged)
  Q_PROPERTY(
    int selectedGroupLoadPhase READ selectedGroupLoadPhase NOTIFY selectedGroupLoadStateChanged)
  Q_PROPERTY(
    bool selectedGroupLoadInProgress READ selectedGroupLoadInProgress NOTIFY
      selectedGroupLoadStateChanged)
  Q_PROPERTY(
    QString selectedGroupLoadStatus READ selectedGroupLoadStatus NOTIFY
      selectedGroupLoadStateChanged)
  Q_PROPERTY(bool scanPaused READ scanPaused NOTIFY scanPausedChanged)
  // scanPaused drives the QML pause affordances.  Logic that must distinguish
  // a pause request from its acknowledgement uses the typed scanPauseState.
  Q_PROPERTY(int scanPauseState READ scanPauseState NOTIFY scanPauseStateChanged)
  Q_PROPERTY(bool canResumePausedScan READ canResumePausedScan NOTIFY scanPauseStateChanged)
  Q_PROPERTY(
    QString resumePausedScanBlockReason READ resumePausedScanBlockReason NOTIFY
      scanPauseStateChanged)
  Q_PROPERTY(int markedForTrashCount READ markedForTrashCount NOTIFY markedForTrashCountChanged)
  Q_PROPERTY(
    qint64 markedForTrashBytes READ markedForTrashBytes NOTIFY markedForTrashCountChanged)
  Q_PROPERTY(bool bulkMarkInProgress READ bulkMarkInProgress NOTIFY bulkMarkStateChanged)
  Q_PROPERTY(bool groupVerificationInProgress READ groupVerificationInProgress NOTIFY groupVerificationStateChanged)
  Q_PROPERTY(QString groupVerificationStatus READ groupVerificationStatus NOTIFY groupVerificationStateChanged)
  Q_PROPERTY(
    QString bulkMarkPendingGroupKey READ bulkMarkPendingGroupKey NOTIFY bulkMarkStateChanged)
  Q_PROPERTY(bool canMoveMarkedToTrash READ canMoveMarkedToTrash NOTIFY canMoveMarkedToTrashChanged)
  Q_PROPERTY(
    bool trashOperationInProgress READ trashOperationInProgress NOTIFY
      trashOperationInProgressChanged)
  Q_PROPERTY(double trashMoveProgress READ trashMoveProgress NOTIFY trashMoveProgressChanged)
  Q_PROPERTY(int trashMoveProcessed READ trashMoveProcessed NOTIFY trashMoveProgressChanged)
  Q_PROPERTY(int trashMoveTotal READ trashMoveTotal NOTIFY trashMoveProgressChanged)
  Q_PROPERTY(QString trashMoveStage READ trashMoveStage NOTIFY trashMoveProgressChanged)
  Q_PROPERTY(
    bool trashMoveCancellationRequested READ trashMoveCancellationRequested NOTIFY
      trashMoveCancellationRequestedChanged)
  Q_PROPERTY(
    QString backgroundCleanupInfo READ backgroundCleanupInfo NOTIFY backgroundCleanupInfoChanged)
  Q_PROPERTY(
    bool backgroundCleanupNeedsAttention READ backgroundCleanupNeedsAttention NOTIFY
      cacheHealthChanged)
  Q_PROPERTY(
    bool backgroundCleanupInProgress READ backgroundCleanupInProgress NOTIFY
      backgroundCleanupInProgressChanged)
  Q_PROPERTY(
    QVariantList cacheHealthScopeRows READ cacheHealthScopeRows NOTIFY cacheHealthChanged)
  Q_PROPERTY(
    qint64 cacheHealthConfirmedStaleCount READ cacheHealthConfirmedStaleCount NOTIFY
      cacheHealthChanged)
  Q_PROPERTY(
    qint64 cacheHealthChangedCount READ cacheHealthChangedCount NOTIFY cacheHealthChanged)
  Q_PROPERTY(
    qint64 cacheHealthUnavailableCount READ cacheHealthUnavailableCount NOTIFY
      cacheHealthChanged)
  Q_PROPERTY(
    qint64 cacheHealthUnresolvedCount READ cacheHealthUnresolvedCount NOTIFY
      cacheHealthChanged)
  Q_PROPERTY(
    bool cacheHealthVerificationInProgress READ cacheHealthVerificationInProgress NOTIFY
      cacheHealthChanged)
  Q_PROPERTY(int cacheHealthPhase READ cacheHealthPhase NOTIFY cacheHealthChanged)
  Q_PROPERTY(QString cacheHealthPhaseLabel READ cacheHealthPhaseLabel NOTIFY cacheHealthChanged)
  Q_PROPERTY(QString cacheHealthCurrentScope READ cacheHealthCurrentScope NOTIFY cacheHealthChanged)
  Q_PROPERTY(qint64 cacheHealthCheckedThisRun READ cacheHealthCheckedThisRun NOTIFY cacheHealthChanged)
  Q_PROPERTY(QString cacheHealthWaitReason READ cacheHealthWaitReason NOTIFY cacheHealthChanged)
  Q_PROPERTY(qint64 cacheHealthProgressAgeMs READ cacheHealthProgressAgeMs NOTIFY cacheHealthChanged)
  Q_PROPERTY(QString cacheHealthLastStarted READ cacheHealthLastStarted NOTIFY cacheHealthChanged)
  Q_PROPERTY(QString cacheHealthStatus READ cacheHealthStatus NOTIFY cacheHealthChanged)
  Q_PROPERTY(QString cacheHealthLastRun READ cacheHealthLastRun NOTIFY cacheHealthChanged)
  Q_PROPERTY(bool cacheHealthCanVerify READ cacheHealthCanVerify NOTIFY cacheHealthChanged)
  Q_PROPERTY(QString cacheVerificationRunId READ cacheVerificationRunId NOTIFY cacheVerificationChanged)
  Q_PROPERTY(int cacheVerificationMode READ cacheVerificationMode NOTIFY cacheVerificationChanged)
  Q_PROPERTY(int cacheVerificationState READ cacheVerificationState NOTIFY cacheVerificationChanged)
  Q_PROPERTY(int cacheVerificationOrder READ cacheVerificationOrder WRITE setCacheVerificationOrder NOTIFY cacheVerificationChanged)
  Q_PROPERTY(bool cacheVerificationPrioritizeOldest READ cacheVerificationPrioritizeOldest WRITE setCacheVerificationPrioritizeOldest NOTIFY cacheVerificationChanged)
  Q_PROPERTY(bool recycleCompletionSoundEnabled READ recycleCompletionSoundEnabled WRITE setRecycleCompletionSoundEnabled NOTIFY recycleCompletionSoundEnabledChanged)
  Q_PROPERTY(QString themeMode READ themeMode WRITE setThemeMode NOTIFY themeModeChanged)
  Q_PROPERTY(qint64 cacheVerificationTotal READ cacheVerificationTotal NOTIFY cacheVerificationChanged)
  Q_PROPERTY(qint64 cacheVerificationChecked READ cacheVerificationChecked NOTIFY cacheVerificationChanged)
  Q_PROPERTY(qint64 cacheVerificationRemaining READ cacheVerificationRemaining NOTIFY cacheVerificationChanged)
  Q_PROPERTY(qint64 cacheVerificationRemoved READ cacheVerificationRemoved NOTIFY cacheVerificationChanged)
  Q_PROPERTY(qint64 cacheVerificationChanged READ cacheVerificationChangedCount NOTIFY cacheVerificationChanged)
  Q_PROPERTY(qint64 cacheVerificationUnresolved READ cacheVerificationUnresolved NOTIFY cacheVerificationChanged)
  Q_PROPERTY(qint64 cacheVerificationElapsedMs READ cacheVerificationElapsedMs NOTIFY cacheVerificationChanged)
  Q_PROPERTY(QString cacheVerificationCurrentScope READ cacheVerificationCurrentScope NOTIFY cacheVerificationChanged)
  Q_PROPERTY(QString cacheVerificationWaitReason READ cacheVerificationWaitReason NOTIFY cacheVerificationChanged)
  Q_PROPERTY(bool cacheVerificationSavedRunCompatible READ cacheVerificationSavedRunCompatible NOTIFY cacheVerificationChanged)
  Q_PROPERTY(bool cacheVerificationCanStart READ cacheVerificationCanStart NOTIFY cacheVerificationChanged)
  Q_PROPERTY(bool cacheVerificationCanPause READ cacheVerificationCanPause NOTIFY cacheVerificationChanged)
  Q_PROPERTY(bool cacheVerificationCanResume READ cacheVerificationCanResume NOTIFY cacheVerificationChanged)
  Q_PROPERTY(bool cacheVerificationCanCancel READ cacheVerificationCanCancel NOTIFY cacheVerificationChanged)
  Q_PROPERTY(bool cacheVerificationCanRestart READ cacheVerificationCanRestart NOTIFY cacheVerificationChanged)
  Q_PROPERTY(
    qint64 directoryIssueActiveCount READ directoryIssueActiveCount NOTIFY
      directoryIssuesChanged)
  Q_PROPERTY(
    qint64 directoryIssueHistoryCount READ directoryIssueHistoryCount NOTIFY
      directoryIssuesChanged)
  Q_PROPERTY(
    qint64 directoryIssueMatchingCount READ directoryIssueMatchingCount NOTIFY
      directoryIssuesChanged)
  Q_PROPERTY(
    int directoryIssuePageStart READ directoryIssuePageStart NOTIFY directoryIssuesChanged)
  Q_PROPERTY(int directoryIssuePageEnd READ directoryIssuePageEnd NOTIFY directoryIssuesChanged)
  Q_PROPERTY(
    bool directoryIssueCanLoadPrevious READ directoryIssueCanLoadPrevious NOTIFY
      directoryIssuesChanged)
  Q_PROPERTY(
    bool directoryIssueCanLoadNext READ directoryIssueCanLoadNext NOTIFY directoryIssuesChanged)
  Q_PROPERTY(
    bool directoryIssueLoading READ directoryIssueLoading NOTIFY directoryIssuesChanged)
  Q_PROPERTY(QString directoryIssueError READ directoryIssueError NOTIFY directoryIssuesChanged)
  Q_PROPERTY(
    QAbstractItemModel* directoryIssueModel READ directoryIssueModel CONSTANT)
  Q_PROPERTY(
    bool directoryIssueActionsAllowed READ directoryIssueActionsAllowed NOTIFY
      directoryIssueActionsAllowedChanged)
  Q_PROPERTY(
    bool directoryIssueRetryInProgress READ directoryIssueRetryInProgress NOTIFY
      directoryIssueRetryStateChanged)
  Q_PROPERTY(
    QString directoryIssueRetryError READ directoryIssueRetryError NOTIFY
      directoryIssueRetryStateChanged)
  Q_PROPERTY(
    QString pendingDirectoryIssueExclusionPath READ pendingDirectoryIssueExclusionPath NOTIFY
      directoryIssueExclusionPreviewChanged)
  Q_PROPERTY(
    qint64 pendingDirectoryIssueExclusionImpact READ pendingDirectoryIssueExclusionImpact NOTIFY
      directoryIssueExclusionPreviewChanged)
  Q_PROPERTY(
    bool directoryIssueExclusionPreviewLoading READ directoryIssueExclusionPreviewLoading NOTIFY
      directoryIssueExclusionPreviewChanged)
  Q_PROPERTY(
    QString directoryIssueExclusionPreviewError READ directoryIssueExclusionPreviewError NOTIFY
      directoryIssueExclusionPreviewChanged)
  Q_PROPERTY(QString databasePath READ databasePath NOTIFY databaseStorageChanged)
  Q_PROPERTY(QString databaseDirectory READ databaseDirectory NOTIFY databaseStorageChanged)
  Q_PROPERTY(bool databaseLocationIsDefault READ databaseLocationIsDefault NOTIFY databaseStorageChanged)
  Q_PROPERTY(qint64 databaseFootprintBytes READ databaseFootprintBytes NOTIFY databaseStorageChanged)
  Q_PROPERTY(qint64 databaseWalBytes READ databaseWalBytes NOTIFY databaseStorageChanged)
  Q_PROPERTY(
    QString databaseWalCheckpointStatus READ databaseWalCheckpointStatus NOTIFY
      databaseStorageChanged)
  Q_PROPERTY(QString databaseFilesystem READ databaseFilesystem NOTIFY databaseStorageChanged)
  Q_PROPERTY(qint64 databaseFreeBytes READ databaseFreeBytes NOTIFY databaseStorageChanged)
  Q_PROPERTY(bool databaseFreeBytesValid READ databaseFreeBytesValid NOTIFY databaseStorageChanged)
  Q_PROPERTY(
    qint64 minimumFreeDiskSpaceBytes READ minimumFreeDiskSpaceBytes NOTIFY
      minimumFreeDiskSpaceChanged)
  Q_PROPERTY(
    double minimumFreeDiskSpaceGiB READ minimumFreeDiskSpaceGiB WRITE setMinimumFreeDiskSpaceGiB
      NOTIFY minimumFreeDiskSpaceChanged)
  Q_PROPERTY(double minimumFreeDiskSpaceMinGiB READ minimumFreeDiskSpaceMinGiB CONSTANT)
  Q_PROPERTY(double minimumFreeDiskSpaceMaxGiB READ minimumFreeDiskSpaceMaxGiB CONSTANT)
  Q_PROPERTY(double minimumFreeDiskSpaceSliderMinGiB READ minimumFreeDiskSpaceSliderMinGiB CONSTANT)
  Q_PROPERTY(double minimumFreeDiskSpaceSliderMaxGiB READ minimumFreeDiskSpaceSliderMaxGiB CONSTANT)
  Q_PROPERTY(
    bool databaseFreeSpaceBelowMinimum READ databaseFreeSpaceBelowMinimum NOTIFY
      databaseStorageChanged)
  Q_PROPERTY(QString profileStatePath READ profileStatePath NOTIFY databaseStorageChanged)
  Q_PROPERTY(QString profileStateDirectory READ profileStateDirectory NOTIFY databaseStorageChanged)
  Q_PROPERTY(
    qint64 profileStateFootprintBytes READ profileStateFootprintBytes NOTIFY databaseStorageChanged)
  Q_PROPERTY(bool profileStateReady READ profileStateReady NOTIFY databaseStorageChanged)
  Q_PROPERTY(QString profileStateError READ profileStateError NOTIFY databaseStorageChanged)
  Q_PROPERTY(
    QString inactiveDatabaseBackupPath READ inactiveDatabaseBackupPath NOTIFY
      databaseStorageChanged)
  Q_PROPERTY(
    QString databaseStorageNotice READ databaseStorageNotice NOTIFY databaseStorageNoticeChanged)
  Q_PROPERTY(
    bool databaseLocationAvailable READ databaseLocationAvailable NOTIFY databaseStorageChanged)
  Q_PROPERTY(
    bool databaseStorageOperationInProgress READ databaseStorageOperationInProgress NOTIFY
      databaseStorageChanged)
  Q_PROPERTY(int databaseStoragePhase READ databaseStoragePhase NOTIFY databaseStorageChanged)
  Q_PROPERTY(QString databaseStorageStage READ databaseStorageStage NOTIFY databaseStorageChanged)
  Q_PROPERTY(double databaseStorageProgress READ databaseStorageProgress NOTIFY databaseStorageChanged)
  Q_PROPERTY(QString databaseStorageError READ databaseStorageError NOTIFY databaseStorageChanged)
  Q_PROPERTY(
    bool databaseStorageCancellable READ databaseStorageCancellable NOTIFY databaseStorageChanged)
  Q_PROPERTY(
    bool canChangeDatabaseLocation READ canChangeDatabaseLocation NOTIFY databaseStorageChanged)
  Q_PROPERTY(
    QString databaseLocationBlockReason READ databaseLocationBlockReason NOTIFY
      databaseStorageChanged)
  Q_PROPERTY(bool storageDiagnosticsLoading READ storageDiagnosticsLoading NOTIFY
      storageDiagnosticsChanged)
  Q_PROPERTY(bool canRefreshStorageDiagnostics READ canRefreshStorageDiagnostics NOTIFY
      storageDiagnosticsChanged)
  Q_PROPERTY(bool storageDiagnosticsAvailable READ storageDiagnosticsAvailable NOTIFY
      storageDiagnosticsChanged)
  Q_PROPERTY(bool storageSummaryComplete READ storageSummaryComplete NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(bool storageDetailsRequested READ storageDetailsRequested NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(bool storageDetailsComplete READ storageDetailsComplete NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageMeasuredAtMs READ storageMeasuredAtMs NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(QString storageCleanupSummary READ storageCleanupSummary NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(QString storageCleanupDetail READ storageCleanupDetail NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(QVariantMap storageRetention READ storageRetention NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(QString storageDiagnosticsUnavailableReason READ storageDiagnosticsUnavailableReason
      NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageMainBytes READ storageMainBytes NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageWalBytes READ storageWalBytes NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageShmBytes READ storageShmBytes NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageJournalBytes READ storageJournalBytes NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storagePageSize READ storagePageSize NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storagePageCount READ storagePageCount NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageFreelistPages READ storageFreelistPages NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageAllocatedBytes READ storageAllocatedBytes NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageReclaimableBytes READ storageReclaimableBytes NOTIFY
      storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageDiscoverySessions READ storageDiscoverySessions NOTIFY
      storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageResumableSessions READ storageResumableSessions NOTIFY
      storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageRetiredSessions READ storageRetiredSessions NOTIFY
      storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageDiscoverySpoolRows READ storageDiscoverySpoolRows NOTIFY
      storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageDiscoveryFileRows READ storageDiscoveryFileRows NOTIFY
      storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageDiscoveryDirectoryRows READ storageDiscoveryDirectoryRows NOTIFY
      storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageValidationStateRows READ storageValidationStateRows NOTIFY
      storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageCanonicalFileRows READ storageCanonicalFileRows NOTIFY
      storageDiagnosticsChanged)
  Q_PROPERTY(QVariantList storageLargestObjects READ storageLargestObjects NOTIFY
      storageDiagnosticsChanged)
  Q_PROPERTY(QString storageObjectBreakdownError READ storageObjectBreakdownError NOTIFY
      storageDiagnosticsChanged)
  Q_PROPERTY(QString storageDiagnosticsError READ storageDiagnosticsError NOTIFY
      storageDiagnosticsChanged)
  Q_PROPERTY(bool storageMaintenanceInProgress READ storageMaintenanceInProgress NOTIFY
             storageMaintenanceChanged)
  Q_PROPERTY(bool canCancelStorageOptimization READ canCancelStorageOptimization NOTIFY
             storageMaintenanceChanged)
  Q_PROPERTY(qint64 storageMaintenanceRowsRemoved READ storageMaintenanceRowsRemoved NOTIFY
             storageMaintenanceChanged)
  Q_PROPERTY(qint64 storageMaintenanceSessionsCleared READ storageMaintenanceSessionsCleared NOTIFY
             storageMaintenanceChanged)
  Q_PROPERTY(qint64 storageMaintenanceReclaimedBytes READ storageMaintenanceReclaimedBytes NOTIFY
             storageMaintenanceChanged)
  Q_PROPERTY(QString storageMaintenanceStage READ storageMaintenanceStage NOTIFY
      storageMaintenanceChanged)
  Q_PROPERTY(QString storageMaintenanceError READ storageMaintenanceError NOTIFY
      storageMaintenanceChanged)
  Q_PROPERTY(QString storageLastMaintenanceOutcome READ storageLastMaintenanceOutcome NOTIFY
      storageMaintenanceChanged)
  Q_PROPERTY(bool canResetScanCache READ canResetScanCache NOTIFY storageMaintenanceChanged)
  Q_PROPERTY(QString resetScanCacheBlockReason READ resetScanCacheBlockReason NOTIFY
      storageMaintenanceChanged)
  Q_PROPERTY(bool canOptimizeStorage READ canOptimizeStorage NOTIFY storageMaintenanceChanged)
  Q_PROPERTY(QString optimizeStorageBlockReason READ optimizeStorageBlockReason NOTIFY
      storageMaintenanceChanged)
  Q_PROPERTY(QString candidateDatabasePath READ candidateDatabasePath NOTIFY databaseCandidateChanged)
  Q_PROPERTY(
    bool candidateDatabaseExists READ candidateDatabaseExists NOTIFY databaseCandidateChanged)
  Q_PROPERTY(bool candidateDatabaseValid READ candidateDatabaseValid NOTIFY databaseCandidateChanged)
  Q_PROPERTY(
    QString candidateDatabaseWarning READ candidateDatabaseWarning NOTIFY databaseCandidateChanged)
  Q_PROPERTY(
    qint64 candidateDatabaseRequiredBytes READ candidateDatabaseRequiredBytes NOTIFY
      databaseCandidateChanged)
  Q_PROPERTY(
    bool candidateDatabaseMigrationAllowed READ candidateDatabaseMigrationAllowed NOTIFY
      databaseCandidateChanged)
  Q_PROPERTY(
    bool candidateDatabaseFreshAllowed READ candidateDatabaseFreshAllowed NOTIFY
      databaseCandidateChanged)
  Q_PROPERTY(
    qint64 candidateDatabaseMigrationRequiredBytes READ
      candidateDatabaseMigrationRequiredBytes NOTIFY databaseCandidateChanged)
  Q_PROPERTY(
    qint64 candidateDatabaseFreshRequiredBytes READ candidateDatabaseFreshRequiredBytes NOTIFY
      databaseCandidateChanged)

public:
  enum class ScanPhase : std::uint8_t
  {
    Idle = 0,
    BaselineDiscovery = 1,
    BaselineHashing = 2,
    JournalReconciliation = 3,
    DeltaApplying = 4,
    FallbackTraversal = 5,
    Finalizing = 6,
    Cancelling = 7,
  };
  Q_ENUM(ScanPhase)

  enum class ScanPauseState : std::uint8_t
  {
    Running = 0,
    Pausing = 1,
    Paused = 2,
    Resuming = 3,
  };
  Q_ENUM(ScanPauseState)

  enum class ScanStartPhase : std::uint8_t
  {
    Idle = 0,
    Requested = 1,
    StoppingMaintenance = 2,
    Repairing = 3,
    WaitingForResults = 4,
    Dispatching = 5,
    Blocked = 6,
  };
  Q_ENUM(ScanStartPhase)

  enum class ScanKind : std::uint8_t
  {
    NewBaseline = 0,
    ResumeBaseline = 1,
    JournalDelta = 2,
    FallbackTraversal = 3,
  };
  Q_ENUM(ScanKind)

  enum class RollingSlotState : std::uint8_t
  {
    Empty = 0,
    Reserving = 1,
    Preparing = 2,
    Validating = 3,
    Sealed = 4,
    CommitQueued = 5,
    Committing = 6,
    Committed = 7,
    Returning = 8,
    Aborted = 9,
  };
  Q_ENUM(RollingSlotState)

  enum class ScanWaitReason : std::uint8_t
  {
    None = 0,
    DatabaseCommit = 1,
    WriterBackpressure = 2,
    CandidateBackpressure = 3,
    NativeFilesystem = 4,
    SlowVolumeDeferred = 5,
    Finalization = 6,
    CancellationPersistence = 7,
    AppDatabaseReaderDrain = 8,
    ExternalDatabaseReaderRetry = 9,
  };
  Q_ENUM(ScanWaitReason)

  enum class ScanCancellationStep : std::uint8_t
  {
    None = 0,
    Requested = 1,
    StoppingAdmissions = 2,
    WaitingForNativeCalls = 3,
    SavingHead = 4,
    ReturningPrepared = 5,
    ReloadingCommittedResults = 6,
    Complete = 7,
  };
  Q_ENUM(ScanCancellationStep)

  enum class DatabaseStoragePhase : std::uint8_t
  {
    Idle = 0,
    Preparing,
    Checkpointing,
    Copying,
    Creating,
    Validating,
    Publishing,
    Activating,
    CleaningSource,
    RollingBack,
  };
  Q_ENUM(DatabaseStoragePhase)

  enum class ShutdownPhase : std::uint8_t
  {
    Idle = 0,
    Stopping = 1,
    WaitingForAtomicBoundary = 2,
    Ready = 3,
    // The callback gate, scheduler, or writer has started closing.  At this
    // point aborting would leave ownership ambiguous, so only the guarded
    // force-exit path can remain available after its timeout.
    IrreversibleClosing = 4,
  };
  Q_ENUM(ShutdownPhase)

  enum class ShutdownWaitOwner : std::uint8_t
  {
    None = 0,
    Scan,
    ScanFinalization,
    Trash,
    TrashRecovery,
    DatabaseInitialization,
    DatabaseStorage,
    ScanIndexReset,
    CacheVerification,
    BackgroundMaintenance,
    SelectedFiles,
    SelectedLocation,
    DuplicateGroups,
    BulkMark,
    DirectoryIssues,
    ScopeRepair,
    SourceVolumeHealth,
    Scheduler,
    DatabaseWriter,
  };
  Q_ENUM(ShutdownWaitOwner)

  // Cache-health verification has an explicit dispatch/worker state.  A
  // rejected request must never leave the UI in an apparently active state.
  enum class CacheHealthPhase : std::uint8_t
  {
    Idle = 0,
    Queued = 1,
    AuthorizingScope = 2,
    OpeningDatabase = 3,
    CheckingFiles = 4,
    SavingResults = 5,
    WaitingForFilesystem = 6,
    Complete = 7,
    Interrupted = 8,
    Error = 9,
  };
  Q_ENUM(CacheHealthPhase)

  enum class CacheVerificationMode : std::uint8_t
  {
    AutomaticSlice = 0,
    ManualFull = 1,
  };
  Q_ENUM(CacheVerificationMode)

  enum class CacheVerificationState : std::uint8_t
  {
    Idle = 0,
    Preparing = 1,
    Running = 2,
    Pausing = 3,
    Paused = 4,
    Cancelling = 5,
    Interrupted = 6,
    Completed = 7,
    CompletedWithIssues = 8,
    Failed = 9,
    Superseded = 10,
  };
  Q_ENUM(CacheVerificationState)

  enum class CacheVerificationOrder : std::uint8_t
  {
    Canonical = 0,
    OldestFirst = 1,
  };
  Q_ENUM(CacheVerificationOrder)

  enum class DuplicateGroupsLoadPhase : std::uint8_t
  {
    Idle = 0,
    LoadingTerminalResults = 1,
    LoadingPage = 2,
    Refreshing = 3,
    Failed = 4,
    // A scan intentionally preempted an otherwise valid reader.  This is a
    // neutral, settled state: the existing model remains usable and the
    // automatic reader is not retried until the scan has finished.
    Deferred = 5,
  };
  Q_ENUM(DuplicateGroupsLoadPhase)

  enum class SelectedGroupLoadPhase : std::uint8_t
  {
    Idle = 0,
    WaitingForMaintenance = 1,
    LoadingVisibleFiles = 2,
    Refreshing = 3,
    LoadingLocations = 4,
    Failed = 5,
  };
  Q_ENUM(SelectedGroupLoadPhase)

  using TrashCapabilityResolver = std::function<dedup::TrashCapability(const QString& path)>;
  using ScopeAuthorizationResolver = std::function<dedup::ScopeAuthorizationResult(
    const QVector<dedup::PersistedScope>& scopes, quint64 authorizationEpoch)>;
  using TrashExecutor = std::function<TrashService::Result(const TrashService::Request& request)>;
  using TrashRecoveryResolver = std::function<TrashService::RecoveryResult(
    const QString& databasePath,
    const std::atomic_bool* cancellationToken,
    std::shared_ptr<DbWriteCoordinator> writeCoordinator)>;
  using TrashAcknowledgementResolver = TrashRecoveryResolver;
  using DuplicateGroupsResolver =
    std::function<DuplicateQueryService::GroupsResult(const DuplicateQueryService::GroupsRequest&)>;
  using DuplicateFilesResolver =
    std::function<DuplicateQueryService::FilesResult(const DuplicateQueryService::FilesRequest&)>;
  using ElevationResolver = std::function<bool()>;
  using SourceVolumeHealthResolver =
    std::function<dedup::SourceVolumeHealthProbeResult(const QStringList&)>;

  struct DatabaseStorageMetricsSnapshot
  {
    bool available = false;
    QString filesystem;
    qint64 freeBytes = -1;
  };
  using DatabaseStorageMetricsResolver =
    std::function<DatabaseStorageMetricsSnapshot(const QString& databasePath)>;
  using DatabaseRebindResolver = std::function<bool(
    DatabaseManager& database, const QString& databasePath, QString* errorMessage)>;
  using CompletionSoundPlayer = std::function<void()>;

  struct ServiceOverrides
  {
    TrashCapabilityResolver trashCapabilityResolver;
    ScopeAuthorizationResolver scopeAuthorizationResolver;
    TrashExecutor trashExecutor;
    TrashRecoveryResolver trashRecoveryResolver;
    TrashAcknowledgementResolver trashAcknowledgementResolver;
    DuplicateFilesResolver duplicateFilesResolver;
    DuplicateGroupsResolver duplicateGroupsResolver;
    ElevationResolver elevationResolver;
    SourceVolumeHealthResolver sourceVolumeHealthResolver;
    QString profileStatePath;
    DatabaseStorageMetricsResolver databaseStorageMetricsResolver;
    DatabaseRebindResolver databaseRebindResolver;
    CompletionSoundPlayer recycleCompletionSoundPlayer;
    QString databaseRelocationHelperPath;
  };

  struct DatabaseReadBarrierSession final
  {
    std::mutex mutex;
    std::shared_ptr<DatabaseReadBarrier> barrier;
    bool appReadersDrained = false;
    RollingReaderBarrierRequest request;
  };

  explicit AppController(QObject* parent = nullptr);
  AppController(QObject* parent, TrashCapabilityResolver trashCapabilityResolver);
  AppController(QObject* parent, ServiceOverrides services);
  ~AppController() override;

  QStringList scopes() const;
  QStringList excludedScopes() const;
  QStringList enabledScopes() const;
  QStringList enabledExcludedScopes() const;
  QStringList quarantinedScopes() const;
  QVariantMap scopeStorageInfo() const;
  bool scanning() const;
  bool databaseInitializing() const;
  bool closeGuardRequired() const;
  QStringList closeGuardReasons() const;
  int shutdownPhase() const;
  QString shutdownStatus() const;
  bool shutdownReady() const;
  int shutdownWaitOwner() const;
  QString shutdownWaitOwnerLabel() const;
  QStringList shutdownBlockerDetails() const;
  qint64 shutdownElapsedMs() const;
  bool shutdownCancelAvailable() const;
  bool shutdownForceExitAvailable() const;
  int scanPhase() const;
  bool canRequestScanStart() const;
  int scanStartPhase() const;
  QString scanStartBlockReason() const;
  int scanKind() const;
  bool baselineCoverageComplete() const;
  qint64 directoriesCompleted() const;
  qint64 directoriesPending() const;
  QString currentScanDirectory() const;
  qint64 currentDirectoryEntriesProcessed() const;
  qint64 currentDirectoryFilesDiscovered() const;
  qint64 changedFilesProcessed() const;
  qint64 changedFilesPending() const;
  QVariantList scanScopeProgress() const;
  QVariantList scanVolumeProgress() const;
  bool hasDeferredScanVolumes() const;
  QString deferredScanSummary() const;
  bool scanIndexResetRequired() const;
  bool scanIndexResetInProgress() const;
  bool scanCacheResetReviewRequired() const;
  qint64 scanIndexCacheBytes() const;
  int scanIndexSourceSchemaVersion() const;
  double progress() const;
  int scanProcessed() const;
  qint64 scanChecked() const;
  qint64 scanDisplayChecked() const;
  bool scanDisplayCheckedKnown() const;
  bool scanRecheckPass() const;
  qint64 scanProvisionalCheckedCount() const;
  qint64 scanUniqueCheckedCount() const;
  bool scanUniqueCheckedCountKnown() const;
  int scanTotal() const;
  qint64 scanDiscoveredCandidates() const;
  qint64 scanPlannedTotal() const;
  bool scanPlannedTotalFinal() const;
  bool scanPlannedTotalProvisional() const;
  qint64 scanRemainingKnown() const;
  qint64 scanElapsedMs() const;
  bool scanDiscoveryRecentlyMoved() const;
  qint64 scanEstimatedRemainingMs() const;
  bool scanEtaStable() const;
  qint64 scanValidatedCandidates() const;
  qint64 scanReusedHashes() const;
  qint64 scanContentHashedFiles() const;
  qint64 scanContentHashedBytes() const;
  double scanValidationFilesPerSecond() const;
  double scanHashMiBPerSecond() const;
  int scanActiveValidationWorkers() const;
  int scanContentReaderLimit() const;
  QVariantMap scanMetadataUtilization() const;
  qint64 scanDatabaseWaitMs() const;
  qint64 scanStageRowsPending() const;
  qint64 scanStageRowsCommitted() const;
  double scanDeviceReadMiBPerSecond() const;
  quint64 scanRollingHeadSlotSequence() const;
  quint64 scanRollingPreparedSlotSequence() const;
  QString scanRollingHeadSlotState() const;
  QString scanRollingPreparedSlotState() const;
  qint64 scanRollingActiveCandidates() const;
  qint64 scanRollingPreparedCandidates() const;
  qint64 scanRollingSealedCandidates() const;
  qint64 scanRollingValidatedUncommitted() const;
  qint64 scanRollingWriterQueueDelayMs() const;
  qint64 scanRollingStageWriteDurationMs() const;
  qint64 scanRollingCommitDurationMs() const;
  bool scanRollingCommitMetricsValid() const;
  quint64 scanRollingLastCompletedHeadSlotSequence() const;
  qint64 scanRollingValidatorIdleMs() const;
  int scanRollingCommitQueueDepth() const;
  qint64 scanRollingProducerWaitMs() const;
  double scanRollingCommitOverlapPercent() const;
  qint64 scanRollingPreparedCapacity() const;
  qint64 scanRollingAdaptiveTargetCandidates() const;
  qint64 scanRollingHeadReservedCandidates() const;
  qint64 scanRollingPreparedReservedCandidates() const;
  double scanRollingCommittedFilesPerSecond() const;
  qint64 scanRollingPredictedWalBytes() const;
  qint64 scanRollingPredictedCandidateMemoryBytes() const;
  QString scanRollingAdaptiveDecisionReason() const;
  int scanRollingHeadSlotStateCode() const;
  int scanRollingPreparedSlotStateCode() const;
  int scanWaitReason() const;
  QString scanWaitDetail() const;
  int scanCancellationStep() const;
  int scanTerminationReason() const;
  QString scanCancellationOrigin() const;
  QString scanTerminationDescription() const;
  QString scanTerminalWaitDetail() const;
  quint64 scanTelemetryRevision() const;
  QString scanPlateauReason() const;
  qint64 scanProgressSecondsSinceUpdate() const;
  QString statusMessage() const;
  bool showingPreviousResults() const;
  bool partialResultsAvailable() const;
  bool canEditTrashMarks() const;
  QString trashActionBlockReason() const;
  qint64 unresolvedTrashHistoryCount() const;
  bool canAcknowledgeUnresolvedTrashHistory() const;
  bool trashHistoryAcknowledgementInProgress() const;
  bool partialResultsReadOnly() const;
  QVariantList duplicateGroups() const;
  QAbstractItemModel* duplicateGroupModel() const;
  int duplicateGroupCount() const;
  qint64 duplicateGroupTotalCount() const;
  int minimumDuplicateCopies() const;
  void setMinimumDuplicateCopies(int minimumCopies);
  QVariantMap overviewMetrics() const;
  QString groupSearchQuery() const;
  void setGroupSearchQuery(const QString& query);
  qint64 matchingDuplicateGroupTotalCount() const;
  bool matchingDuplicateGroupTotalCountKnown() const;
  int duplicateGroupPageStart() const;
  QString lastScanCommitSummary() const;
  bool duplicateGroupsCanLoadMore() const;
  bool duplicateGroupsCanLoadPrevious() const;
  bool duplicateGroupsLoadingMore() const;
  int duplicateGroupsLoadPhase() const;
  bool duplicateGroupsLoadInProgress() const;
  QString duplicateGroupsLoadStatus() const;
  QVariantList selectedFiles() const;
  QAbstractItemModel* selectedFileModel() const;
  int selectedFileCount() const;
  int selectedGroupFileCount() const;
  bool selectedFilesPartial() const;
  bool selectedGroupByLocationEnabled() const;
  qint64 selectedGroupLocationCount() const;
  bool selectedGroupLocationsLoading() const;
  QString selectedGroupLocationsError() const;
  QAbstractItemModel* selectedLocationBucketModel() const;
  int mediaMode() const;
  bool cleanupModeEnabled() const;
  bool hashDuringDiscoveryEnabled() const;
  int groupSort() const;
  int fileSort() const;
  QString selectedGroupKey() const;
  bool selectedGroupDetailsLoading() const;
  QString selectedGroupDetailsError() const;
  int selectedGroupLoadPhase() const;
  bool selectedGroupLoadInProgress() const;
  QString selectedGroupLoadStatus() const;
  bool scanPaused() const;
  int scanPauseState() const;
  bool canResumePausedScan() const;
  QString resumePausedScanBlockReason() const;
  int markedForTrashCount() const;
  qint64 markedForTrashBytes() const;
  bool bulkMarkInProgress() const;
  bool groupVerificationInProgress() const;
  QString groupVerificationStatus() const;
  Q_INVOKABLE void cancelGroupVerification();
  QString bulkMarkPendingGroupKey() const;
  bool canMoveMarkedToTrash() const;
  bool trashOperationInProgress() const;
  double trashMoveProgress() const;
  int trashMoveProcessed() const;
  int trashMoveTotal() const;
  QString trashMoveStage() const;
  bool trashMoveCancellationRequested() const;
  QString backgroundCleanupInfo() const;
  bool backgroundCleanupNeedsAttention() const;
  bool backgroundCleanupInProgress() const;
  QVariantList cacheHealthScopeRows() const;
  qint64 cacheHealthConfirmedStaleCount() const;
  qint64 cacheHealthChangedCount() const;
  qint64 cacheHealthUnavailableCount() const;
  qint64 cacheHealthUnresolvedCount() const;
  bool cacheHealthVerificationInProgress() const;
  int cacheHealthPhase() const;
  QString cacheHealthPhaseLabel() const;
  QString cacheHealthCurrentScope() const;
  qint64 cacheHealthCheckedThisRun() const;
  QString cacheHealthWaitReason() const;
  qint64 cacheHealthProgressAgeMs() const;
  QString cacheHealthLastStarted() const;
  QString cacheHealthStatus() const;
  QString cacheHealthLastRun() const;
  bool cacheHealthCanVerify() const;
  QString cacheVerificationRunId() const;
  int cacheVerificationMode() const;
  int cacheVerificationState() const;
  int cacheVerificationOrder() const;
  bool cacheVerificationPrioritizeOldest() const;
  bool recycleCompletionSoundEnabled() const;
  QString themeMode() const;
  static QString normalizeThemeMode(const QString& raw);
  static QString applySavedThemeModeFromSettings();
  qint64 cacheVerificationTotal() const;
  qint64 cacheVerificationChecked() const;
  qint64 cacheVerificationRemaining() const;
  qint64 cacheVerificationRemoved() const;
  qint64 cacheVerificationChangedCount() const;
  qint64 cacheVerificationUnresolved() const;
  qint64 cacheVerificationElapsedMs() const;
  QString cacheVerificationCurrentScope() const;
  QString cacheVerificationWaitReason() const;
  bool cacheVerificationSavedRunCompatible() const;
  bool cacheVerificationCanStart() const;
  bool cacheVerificationCanPause() const;
  bool cacheVerificationCanResume() const;
  bool cacheVerificationCanCancel() const;
  bool cacheVerificationCanRestart() const;
  qint64 directoryIssueActiveCount() const;
  qint64 directoryIssueHistoryCount() const;
  qint64 directoryIssueMatchingCount() const;
  int directoryIssuePageStart() const;
  int directoryIssuePageEnd() const;
  bool directoryIssueCanLoadPrevious() const;
  bool directoryIssueCanLoadNext() const;
  bool directoryIssueLoading() const;
  QString directoryIssueError() const;
  QAbstractItemModel* directoryIssueModel() const;
  bool directoryIssueActionsAllowed() const;
  bool directoryIssueRetryInProgress() const;
  QString directoryIssueRetryError() const;
  QString pendingDirectoryIssueExclusionPath() const;
  qint64 pendingDirectoryIssueExclusionImpact() const;
  bool directoryIssueExclusionPreviewLoading() const;
  QString directoryIssueExclusionPreviewError() const;
  QString databasePath() const;
  QString databaseDirectory() const;
  bool databaseLocationIsDefault() const;
  qint64 databaseFootprintBytes() const;
  qint64 databaseWalBytes() const;
  QString databaseWalCheckpointStatus() const;
  QString databaseFilesystem() const;
  qint64 databaseFreeBytes() const;
  bool databaseFreeBytesValid() const;
  qint64 minimumFreeDiskSpaceBytes() const;
  double minimumFreeDiskSpaceGiB() const;
  double minimumFreeDiskSpaceMinGiB() const;
  double minimumFreeDiskSpaceMaxGiB() const;
  double minimumFreeDiskSpaceSliderMinGiB() const;
  double minimumFreeDiskSpaceSliderMaxGiB() const;
  bool databaseFreeSpaceBelowMinimum() const;
  QString profileStatePath() const;
  QString profileStateDirectory() const;
  qint64 profileStateFootprintBytes() const;
  bool profileStateReady() const;
  QString profileStateError() const;
  QString inactiveDatabaseBackupPath() const;
  QString databaseStorageNotice() const;
  bool databaseLocationAvailable() const;
  bool databaseStorageOperationInProgress() const;
  int databaseStoragePhase() const;
  QString databaseStorageStage() const;
  double databaseStorageProgress() const;
  QString databaseStorageError() const;
  bool databaseStorageCancellable() const;
  bool canChangeDatabaseLocation() const;
  QString databaseLocationBlockReason() const;
  bool storageDiagnosticsLoading() const;
  bool canRefreshStorageDiagnostics() const;
  bool storageDiagnosticsAvailable() const;
  bool storageSummaryComplete() const;
  bool storageDetailsRequested() const;
  bool storageDetailsComplete() const;
  qint64 storageMeasuredAtMs() const;
  QString storageCleanupSummary() const;
  QString storageCleanupDetail() const;
  QVariantMap storageRetention() const;
  QString storageDiagnosticsUnavailableReason() const;
  qint64 storageMainBytes() const;
  qint64 storageWalBytes() const;
  qint64 storageShmBytes() const;
  qint64 storageJournalBytes() const;
  qint64 storagePageSize() const;
  qint64 storagePageCount() const;
  qint64 storageFreelistPages() const;
  qint64 storageAllocatedBytes() const;
  qint64 storageReclaimableBytes() const;
  qint64 storageDiscoverySessions() const;
  qint64 storageResumableSessions() const;
  qint64 storageRetiredSessions() const;
  qint64 storageDiscoverySpoolRows() const;
  qint64 storageDiscoveryFileRows() const;
  qint64 storageDiscoveryDirectoryRows() const;
  qint64 storageValidationStateRows() const;
  qint64 storageCanonicalFileRows() const;
  QVariantList storageLargestObjects() const;
  QString storageObjectBreakdownError() const;
  QString storageDiagnosticsError() const;
  bool storageMaintenanceInProgress() const;
  bool canCancelStorageOptimization() const;
  qint64 storageMaintenanceRowsRemoved() const { return m_storageMaintenanceRowsRemoved; }
  qint64 storageMaintenanceSessionsCleared() const { return m_storageMaintenanceSessionsCleared; }
  qint64 storageMaintenanceReclaimedBytes() const { return m_storageMaintenanceReclaimedBytes; }
  QString storageMaintenanceStage() const;
  QString storageMaintenanceError() const;
  QString storageLastMaintenanceOutcome() const;
  bool canResetScanCache() const;
  QString resetScanCacheBlockReason() const;
  bool canOptimizeStorage() const;
  QString optimizeStorageBlockReason() const;
  QString candidateDatabasePath() const;
  bool candidateDatabaseExists() const;
  bool candidateDatabaseValid() const;
  QString candidateDatabaseWarning() const;
  qint64 candidateDatabaseRequiredBytes() const;
  bool candidateDatabaseMigrationAllowed() const;
  bool candidateDatabaseFreshAllowed() const;
  qint64 candidateDatabaseMigrationRequiredBytes() const;
  qint64 candidateDatabaseFreshRequiredBytes() const;

  Q_INVOKABLE void addScope(const QString& path);
  Q_INVOKABLE void addScopeUrl(const QUrl& folderUrl);
  Q_INVOKABLE void addExcludedScope(const QString& path);
  Q_INVOKABLE void addExcludedScopeUrl(const QUrl& folderUrl);
  Q_INVOKABLE void removeScope(const QString& path);
  Q_INVOKABLE void removeExcludedScope(const QString& path);
  Q_INVOKABLE void setScopeEnabled(const QString& path, bool enabled);
  Q_INVOKABLE void setExcludedScopeEnabled(const QString& path, bool enabled);
  Q_INVOKABLE void refreshScopeStorageInfo();
  Q_INVOKABLE void startScan();
  Q_INVOKABLE void restartScan();
  Q_INVOKABLE void confirmScanIndexReset();
  Q_INVOKABLE void declineScanIndexReset();
  Q_INVOKABLE void acknowledgeScanCacheResetReview();
  Q_INVOKABLE void cancelScan();
  Q_INVOKABLE void pauseScan();
  Q_INVOKABLE void resumeScan();
  Q_INVOKABLE void retrySlowScope(const QString& volumeKeyHex);
  Q_INVOKABLE void setVisibleDuplicateGroupKeys(const QStringList& groupKeys, bool visible);
  Q_INVOKABLE void selectGroup(const QString& groupKey);
  Q_INVOKABLE void retryDuplicateGroupsLoad();
  Q_INVOKABLE void retrySelectedGroupDetails();
  Q_INVOKABLE void setSelectedGroupByLocationEnabled(bool enabled);
  Q_INVOKABLE void setSelectedLocationExpanded(const QString& locationKey, bool expanded);
  Q_INVOKABLE void loadNextSelectedLocationPage(const QString& locationKey);
  Q_INVOKABLE void retrySelectedGroupLocations();
  Q_INVOKABLE void loadMoreDuplicateGroups();
  Q_INVOKABLE void loadPreviousDuplicateGroups();
  Q_INVOKABLE void openFile(const QString& path) const;
  Q_INVOKABLE void openContainingFolder(const QString& path) const;
  Q_INVOKABLE void setFileMarkedForTrash(const QString& path, bool marked);
  Q_INVOKABLE void setGroupMarkedForTrash(const QString& groupKey, bool marked);
  Q_INVOKABLE void clearMarkedForTrashInSelection();
  Q_INVOKABLE void clearMarkedForTrashEverywhere();
  Q_INVOKABLE void autoMarkTrashCandidatesForSelectedGroup();
  Q_INVOKABLE void markAllFilesInSelectedGroup();
  Q_INVOKABLE void moveMarkedToTrash();
  Q_INVOKABLE void cancelMoveMarkedToTrash();
  Q_INVOKABLE void acknowledgeUnresolvedTrashHistory();
  Q_INVOKABLE QString formatBytesForUi(qint64 bytes) const;
  Q_INVOKABLE QString formatCountForUi(qint64 value) const;
  Q_INVOKABLE void startBackgroundMaintenance();
  Q_INVOKABLE void verifyCacheHealth();
  Q_INVOKABLE void startFullCacheVerification();
  Q_INVOKABLE void pauseFullCacheVerification();
  Q_INVOKABLE void resumeFullCacheVerification();
  Q_INVOKABLE void cancelFullCacheVerification();
  Q_INVOKABLE void restartFullCacheVerification();
  Q_INVOKABLE void setCacheVerificationOrder(int order);
  Q_INVOKABLE void setCacheVerificationPrioritizeOldest(bool enabled);
  Q_INVOKABLE void setRecycleCompletionSoundEnabled(bool enabled);
  Q_INVOKABLE void setThemeMode(const QString& mode);
  Q_INVOKABLE void refreshCacheHealth();
  Q_INVOKABLE void copyCacheHealthSummary() const;
  Q_INVOKABLE void openCacheHealthScope(const QString& scope) const;
  Q_INVOKABLE void startApplicationServices();
  Q_INVOKABLE void setDatabaseStorageMetricsVisible(bool visible);
  Q_INVOKABLE void refreshStorageDiagnostics();
  Q_INVOKABLE void refreshStorageSummary();
  Q_INVOKABLE void inspectStorageRetention(qint64 beforeSessionId = 0);
  Q_INVOKABLE void resetScanCache();
  Q_INVOKABLE void optimizeStorage();
  Q_INVOKABLE void cancelStorageOptimization();
  Q_INVOKABLE void copyStorageDiagnostics() const;
  Q_INVOKABLE void openDirectoryIssues(
    bool includeHistory = false, const QString& scopeLocator = QString());
  Q_INVOKABLE void closeDirectoryIssues();
  Q_INVOKABLE void refreshDirectoryIssues(
    int sessionFilter,
    int activityFilter,
    const QString& searchText,
    const QString& scopeLocator,
    int reasonCategory);
  Q_INVOKABLE void loadNextDirectoryIssues();
  Q_INVOKABLE void loadPreviousDirectoryIssues();
  Q_INVOKABLE void requestDirectoryIssueExclusionPreview(qint64 issueId, const QString& path);
  Q_INVOKABLE void confirmDirectoryIssueExclusion();
  Q_INVOKABLE void retryDirectoryIssue(qint64 issueId);
  Q_INVOKABLE void retryDirectoryIssuesForScope(const QString& scopeLocator);
  Q_INVOKABLE void restartDirectoryIssueLocation(qint64 issueId);
  Q_INVOKABLE void clearDirectoryIssueHistory();
  Q_INVOKABLE void copyTextToClipboard(const QString& text) const;
  Q_INVOKABLE void validateDatabaseDirectoryUrl(const QUrl& folderUrl);
  Q_INVOKABLE void migrateDatabaseToCandidate();
  Q_INVOKABLE void createFreshDatabaseAtCandidate();
  Q_INVOKABLE void activateExistingDatabaseCandidate();
  Q_INVOKABLE void cancelDatabaseStorageOperation();
  Q_INVOKABLE void dismissDatabaseCandidate();
  Q_INVOKABLE void retryDatabaseLocation();
  Q_INVOKABLE void returnDatabaseToDefault();
  // Hides the inactive-backup notice for this session; the backup file and
  // the manifest record are unchanged.
  Q_INVOKABLE void dismissDatabaseStorageNotice();
  Q_INVOKABLE void openDatabaseDirectory() const;
  Q_INVOKABLE void copyDatabasePath() const;
  // Requests the QML-owned exit decision. The UI must call
  // beginControlledShutdown() only after any required acknowledgement.
  Q_INVOKABLE void requestApplicationExit();
  Q_INVOKABLE void beginControlledShutdown();
  Q_INVOKABLE void cancelControlledShutdown();
  Q_INVOKABLE void forceControlledShutdown();
  // Compatibility alias for older UI integrations that used the broader
  // application-exit verb.  It remains subject to the same 30-second guard.
  Q_INVOKABLE void forceApplicationExit();

  void setMediaMode(int mode);
  void setCleanupModeEnabled(bool enabled);
  void setHashDuringDiscoveryEnabled(bool enabled);
  void setMinimumFreeDiskSpaceGiB(double gib);
  void setGroupSort(int sortMode);
  void setFileSort(int sortMode);

signals:
  void scopesChanged();
  void excludedScopesChanged();
  void enabledScopesChanged();
  void enabledExcludedScopesChanged();
  void quarantinedScopesChanged();
  void scopeStorageInfoChanged();
  void scanningChanged();
  void databaseInitializingChanged();
  void scanStateChanged();
  void scanFrontierProgressChanged();
  void scanIndexResetStateChanged();
  void scanCacheResetReviewChanged();
  void progressChanged();
  void statusMessageChanged();
  void showingPreviousResultsChanged();
  void partialResultsAvailableChanged();
  void canEditTrashMarksChanged();
  void partialResultsReadOnlyChanged();
  void duplicateGroupsChanged();
  void scanCommitSummaryChanged();
  void duplicateGroupPaginationChanged();
  void duplicateGroupsLoadStateChanged();
  void minimumDuplicateCopiesChanged();
  void overviewMetricsChanged();
  void groupSearchQueryChanged();
  void selectedFilesChanged();
  void selectedGroupDetailsStateChanged();
  void selectedGroupLoadStateChanged();
  void selectedGroupLocationsChanged();
  void mediaModeChanged();
  void cleanupModeEnabledChanged();
  void hashDuringDiscoveryEnabledChanged();
  void groupSortChanged();
  void fileSortChanged();
  void selectedGroupChanged();
  void scanPausedChanged();
  void scanPauseStateChanged();
  void scanProgressCountsChanged();
  void scanTelemetryChanged();
  void scanTerminationChanged();
  void scanPlateauDiagnosticsChanged();
  void markedForTrashCountChanged();
  void bulkMarkStateChanged();
  void groupVerificationStateChanged();
  void canMoveMarkedToTrashChanged();
  void trashRecoveryStateChanged();
  void trashOperationInProgressChanged();
  void trashMoveProgressChanged();
  void trashMoveCancellationRequestedChanged();
  void backgroundCleanupInfoChanged();
  void backgroundCleanupInProgressChanged();
  void scanStartStateChanged();
  void cacheHealthChanged();
  void cacheVerificationChanged();
  void recycleCompletionSoundEnabledChanged();
  void themeModeChanged();
  void directoryIssuesChanged();
  void directoryIssueActionsAllowedChanged();
  void directoryIssueRetryStateChanged();
  void directoryIssueExclusionPreviewChanged();
  void directoryIssueExclusionPreviewReady();
  void databaseStorageChanged();
  void minimumFreeDiskSpaceChanged();
  void databaseStorageNoticeChanged();
  void storageDiagnosticsChanged();
  void storageMaintenanceChanged();
  void databaseCandidateChanged();
  void exitRequested();
  void shutdownStateChanged();
  void controlledShutdownReady();

private:
  friend class AppControllerStartupTests;

  using BackgroundCleanupResult = dedup::MaintenanceService::CleanupResult;

  struct AsyncCallbackGate
  {
    std::atomic_bool closed = false;
  };

  // Logs one gui_handler_slow line (name, ms) when a GUI-thread handler runs past 100 ms.
  class GuiHandlerTimer final
  {
  public:
    explicit GuiHandlerTimer(const char* name);
    ~GuiHandlerTimer();
    Q_DISABLE_COPY_MOVE(GuiHandlerTimer)

  private:
    const char* m_name;
    qint64 m_startMs;
  };

  // Drive letter -> completed bounded capability probe, shared within one bulk call.
  using TrashCapabilityMemo = QHash<QString, dedup::TrashCapability>;

  struct DatabaseInitResult
  {
    bool success = false;
    bool cancelled = false;
    QString initErrorMessage;
    dedup::ProfileStateHealth profileStateHealth;
    qint64 profileStateRevision = 0;
    QByteArray profileConfigurationDigest;
    QStringList scopes;
    QStringList excludedScopes;
    QStringList enabledScopes;
    QStringList enabledExcludedScopes;
    QVector<DatabaseManager::ScopeLocatorExclusion> scopeLocatorExclusions;
    QStringList quarantinedScopeMessages;
    QStringList quarantinedScopes;
    QString trashRecoveryWarning;
    qint64 unresolvedTrashHistoryCount = 0;
    QString partialScanRecoveryWarning;
    std::optional<dedup::DirectoryIssueRetryResult> directoryIssueRecovery;
    bool trashRecoveryHealthy = true;
    bool durableScanRecoveryHealthy = true;
    bool scopeAuthorizationHealthy = true;
    std::shared_ptr<DbWriteCoordinator> writeCoordinator;
    qint64 recoveredPartialRows = 0;
    bool hasCompletedScanRuns = false;
    QByteArray resultsLineage;
    bool hasPartialResults = false;
    DatabaseManager::SchemaUpgradeInfo schemaUpgradeInfo;
    std::optional<dedup::DiscoveryConfigurationStatus> durableConfigurationStatus;
    qint64 excludedWorkRepairSessionId = 0;
    qint64 excludedWorkRowsRetired = 0;
    bool excludedWorkMoreRemaining = false;
    QString excludedWorkRepairError;
    // A scan cache can outlive the profile configuration.  In that
    // case startup records an intentional empty profile rather than guessing
    // configuration from content tables, and surfaces this warning after the
    // database is ready.
    QString profileRecoveryWarning;
  };

  struct ScanIndexResetResult
  {
    bool success = false;
    QString errorMessage;
    DatabaseManager::CleanResetResult resetResult;
  };

  struct DatabaseCandidateResult
  {
    quint64 generation = 0;
    QString databasePath;
    bool exists = false;
    bool valid = false;
    qint64 requiredBytes = 0;
    bool migrationAllowed = false;
    bool freshAllowed = false;
    qint64 migrationRequiredBytes = 0;
    qint64 freshRequiredBytes = 0;
    QString warning;
    dedup::DatabaseRelocationService::CandidateInspection inspection;
    dedup::DatabaseRelocationService::ValidationResult validation;
    std::optional<dedup::DatabaseStoragePhysicalIdentity> guardIdentity;
  };

  enum class DatabaseStorageAction : std::uint8_t
  {
    Migrate,
    Fresh,
    UseExisting,
  };

  struct DatabaseStorageOperationResult
  {
    bool success = false;
    bool cancelled = false;
    bool destinationActivated = false;
    bool startupRecovery = false;
    DatabaseStorageAction action = DatabaseStorageAction::Migrate;
    QString operationId;
    QString sourceDatabasePath;
    QString destinationDatabasePath;
    QString errorMessage;
    QString warningMessage;
    dedup::DatabaseStorageLocation location;
  };

  struct DatabaseStorageMetricsProbeResult
  {
    quint64 generation = 0;
    quint64 dataEpoch = 0;
    QString databasePath;
    DatabaseStorageMetricsSnapshot snapshot;
  };

  struct SourceVolumeHealthProbeControllerResult
  {
    quint64 generation = 0;
    dedup::SourceVolumeHealthProbeResult probe;
    // QStorageInfo fields per normalized root; merged into the status rows the
    // synchronous refresh already created.
    QHash<QString, QVariantMap> storageByRoot;
  };

  struct StorageDiagnosticsLoadResult
  {
    quint64 generation = 0;
    quint64 dataEpoch = 0;
    QString databasePath;
    bool includeDetails = true;
    qint64 retentionBeforeSessionId = -1;
    quint64 retentionRevision = 0;
    dedup::MaintenanceService::StorageDiagnostics diagnostics;
  };

  struct StorageMaintenanceOperationResult
  {
    quint64 generation = 0;
    bool success = false;
    bool cancelled = false;
    bool compactionAttempted = false;
    bool reinitializeRequired = false;
    QString operationId;
    QString errorMessage;
    dedup::MaintenanceService::StorageOptimizationResult result;
    DatabaseManager::CompactResult compact;
  };

  struct ManualCacheVerificationRunOperationResult
  {
    bool success = false;
    qint64 runId = 0;
    qint64 totalRows = -1;
    QString errorMessage;
    bool recovered = false;
    bool hasIssues = false;
    DatabaseManager::CacheValidationRunRecord run;
    // Recovery loads the scope checkpoints together with the run summary so
    // the controller can publish the same current scope and normalize any
    // zero-remainder scope before exposing the resumed state.
    QVector<DatabaseManager::CacheValidationRunScopeRecord> runScopes;
  };

  struct DatabaseInitControl
  {
    void publishWriter(const std::shared_ptr<DbWriteCoordinator>& writer);
    void requestShutdown();
    [[nodiscard]] bool shutdownWasRequested() const;
    [[nodiscard]] std::stop_token writerStartupStopToken() const noexcept;
    [[nodiscard]] std::shared_ptr<DbWriteCoordinator> publishedWriter() const;
    void clearWriter();

  private:
    mutable std::mutex mutex;
    bool shutdownRequested = false;
    std::stop_source writerStartupStopSource;
    std::shared_ptr<DbWriteCoordinator> writeCoordinator;
  };

  using TrashMoveResult = TrashService::Result;

  struct SelectedFilesLoadRequest
  {
    dedup::DuplicateGroup group;
    QString databasePath;
    QStringList scopes;
    QStringList excludedScopes;
    quint64 generation = 0;
    quint64 dataEpoch = 0;
    quint64 selectionRevision = 0;
    quint64 statusRevision = 0;
    bool preserveStatus = false;
    bool valid = false;
  };

  struct SelectedFilesLoadResult
  {
    QString groupKey;
    QString operationId;
    QVector<dedup::DuplicateFile> files;
    QVector<dedup::DuplicateFile> fullFiles;
    QString recommendedKeepPath;
    QString errorMessage;
    quint64 generation = 0;
    quint64 dataEpoch = 0;
    quint64 selectionRevision = 0;
    quint64 statusRevision = 0;
    bool preserveStatus = false;
    bool cancelled = false;
  };

  struct LocationGroupingState
  {
    bool enabled = false;
    bool initialized = false;
    QSet<QByteArray> expandedLocationKeys;
  };

  struct SelectedLocationIndexResult
  {
    DuplicateQueryService::LocationIndexResult index;
    QString groupKey;
    quint64 generation = 0;
    quint64 dataEpoch = 0;
    quint64 trashMarksResetGeneration = 0;
  };

  struct SelectedLocationPageRequest
  {
    QString groupKey;
    QString manifestPath;
    QByteArray locationKey;
    DuplicateQueryService::LocationPageCursor after;
    int fileSort = 0;
    quint64 generation = 0;
    quint64 dataEpoch = 0;
  };

  struct SelectedLocationPageResult
  {
    DuplicateQueryService::LocationPageResult page;
    SelectedLocationPageRequest request;
  };

  struct SelectedLocationBucketRuntime
  {
    DuplicateQueryService::LocationSummary summary;
    bool expanded = false;
    bool loading = false;
    bool hasMore = true;
    QString error;
    DuplicateQueryService::LocationPageCursor cursor;
    QVector<DuplicateQueryService::LocationPageFile> loadedFiles;
    std::unique_ptr<AppVariantListModel> filePageModel;
  };

  struct DuplicateGroupsLoadRequest
  {
    QString databasePath;
    QStringList scopes;
    QStringList excludedScopes;
    dedup::MediaMode mediaMode = dedup::MediaMode::Both;
    int maxGroups = -1;
    int offsetGroups = 0;
    int minimumCopies = 2;
    QString searchQuery;
    int groupSort = 0;
    QString groupsSummaryPath;
    quint64 groupsSummaryRevision = 0;
    quint64 committedResultsGeneration = 0;
    quint64 groupsSummaryPatchBaseRevision = 0;
    QStringList groupsSummaryPatchGroupKeys;
    quint64 generation = 0;
    quint64 dataEpoch = 0;
    quint64 statusRevision = 0;
    quint64 selectionRevision = 0;
    QString selectedGroupKeyAtStart;
    QString operationId;
    DuplicateGroupsLoadPhase loadPhase = DuplicateGroupsLoadPhase::LoadingPage;
    bool preservePageState = false;
    bool progressiveResultsRefresh = false;
    bool includeTotalGroupCount = true;
    bool valid = false;
  };

  struct DuplicateGroupsLoadResult
  {
    QVector<dedup::DuplicateGroup> groups;
    qint64 totalGroupCount = 0;
    qint64 matchingGroupCount = 0;
    bool totalGroupCountKnown = true;
    DuplicateQueryService::OverviewMetrics overviewMetrics;
    QString errorMessage;
    quint64 generation = 0;
    quint64 dataEpoch = 0;
    QString operationId;
    bool groupsSummaryCacheHit = false;
    QString groupsLoadPhaseTimings;
    // The request's summary file is valid for the request's revision.
    bool groupsSummaryValid = false;
    qint64 elapsedMs = 0;
    bool cancelled = false;
    bool partialResultsRequested = false;
    std::optional<bool> hasPartialResults;
  };

  struct PartialResultsRefreshResult
  {
    quint64 generation = 0;
    quint64 dataEpoch = 0;
    std::optional<bool> hasPartialResults;
  };

  enum class DuplicateGroupsLoadCancellationReason : std::uint8_t
  {
    None = 0,
    ScanPreemption = 1,
  };

  struct DuplicateGroupsLoadCancellationMarker
  {
    quint64 generation = 0;
    DuplicateGroupsLoadCancellationReason reason =
      DuplicateGroupsLoadCancellationReason::None;
  };

  struct DirectoryIssuesLoadRequest
  {
    DatabaseManager::DirectoryIssuePageRequest page;
    QString databasePath;
    quint64 generation = 0;
    quint64 dataEpoch = 0;
    bool retainRows = false;
    int pageStart = 0;
  };

  struct DirectoryIssuesLoadResult
  {
    DatabaseManager::DirectoryIssuePage page;
    quint64 generation = 0;
    quint64 dataEpoch = 0;
    bool retainRows = false;
    int pageStart = 0;
    bool cancelled = false;
  };

  // Aggregate Scan Issues counts are deliberately separate from the paged
  // dialog request.  The badge can refresh while a scan is active without
  // materializing or sorting issue rows.
  struct DirectoryIssueCountLoadRequest
  {
    QString databasePath;
    qint64 sessionId = 0;
    quint64 dataEpoch = 0;
    QStringList enabledExcludedScopes;
    // The active badge is refreshed frequently; the all-history total is
    // loaded lazily while the issues dialog is open.
    bool includeHistory = true;
    quint64 generation = 0;
    // A count started before a scan may complete after the scan has published
    // a newer durable issue snapshot. Bind the reader to the scan generation
    // so an old SQLite snapshot cannot roll the live badge backwards.
    quint64 scanGeneration = 0;
    quint64 progressRevision = 0;
  };

  struct DirectoryIssueCountLoadResult
  {
    DatabaseManager::DirectoryIssueCounts counts;
    qint64 sessionId = 0;
    quint64 generation = 0;
    quint64 dataEpoch = 0;
    quint64 scanGeneration = 0;
    quint64 progressRevision = 0;
    bool cancelled = false;
  };

  struct DirectoryIssueExclusionPreviewResult
  {
    qint64 issueId = 0;
    QString path;
    QString anchorScope;
    qint64 impact = 0;
    QString errorMessage;
    quint64 generation = 0;
    quint64 dataEpoch = 0;
    bool cancelled = false;
  };

  struct DirectoryIssueClearResult
  {
    bool success = false;
    QString errorMessage;
    qint64 activeCount = 0;
    qint64 historyCount = 0;
    quint64 dataEpoch = 0;
    bool cancelled = false;
  };

  struct DirectoryIssueRetryControllerResult
  {
    bool success = false;
    bool locationRestarted = false;
    qint64 retried = 0;
    qint64 missing = 0;
    qint64 superseded = 0;
    qint64 stillActive = 0;
    bool moreRemaining = false;
    // Missing or replaced directories prune their cached files outside a scan;
    // the duplicate-group summary must then be rebuilt even after a cancel.
    bool cachedRowsPruned = false;
    QString errorMessage;
    quint64 dataEpoch = 0;
    bool cancelled = false;
  };

  struct CacheHealthSummaryLoadResult
  {
    DatabaseManager::CacheValidationSummaryResult summary;
    QVector<DatabaseManager::CacheValidationRunScopeRecord> manualRunScopes;
    QString manualRunScopesError;
    qint64 manualRunId = 0;
    quint64 requestGeneration = 0;
    quint64 dataEpoch = 0;
  };

  struct ExcludedWorkRepairControllerResult
  {
    quint64 requestGeneration = 0;
    quint64 dataEpoch = 0;
    qint64 sessionId = 0;
    QByteArray configurationDigest;
    bool notApplicable = false;
    bool excludedWorkMoreRemaining = false;
    qint64 rowsRetired = 0;
    qint64 directoryIssuesRetried = 0;
    qint64 directoryIssuesMissing = 0;
    qint64 directoryIssuesReplaced = 0;
    qint64 directoryIssuesSuperseded = 0;
    bool directoryIssuesMoreRemaining = false;
    QStringList directoryIssueCircuitScopes;
    QStringList directoryIssueUnavailableScopes;
    QString errorMessage;
  };

  using ScopeCachePruneResult = dedup::MaintenanceService::ScopePruneResult;

  enum class BulkMarkMode : std::uint8_t
  {
    SetGroupMarked,
    MarkAllFiles,
    AutoKeepOldest,
  };

  enum class PhysicalContainment : std::uint8_t
  {
    Contained,
    NotContained,
    Indeterminate,
  };

  enum class DuplicateGroupProvenance : std::uint8_t
  {
    None,
    Committed,
    Partial,
  };

  struct BulkMarkRequest
  {
    dedup::DuplicateGroup group;
    QString databasePath;
    QStringList scopes;
    QStringList excludedScopes;
    BulkMarkMode mode = BulkMarkMode::SetGroupMarked;
    bool marked = false;
    quint64 generation = 0;
    quint64 dataEpoch = 0;
    quint64 statusRevision = 0;
    quint64 reconciliationGeneration = 0;
    QString operationId;
    bool valid = false;
  };

  struct BulkMarkResult
  {
    QString groupKey;
    QVector<dedup::DuplicateFile> files;
    QString errorMessage;
    BulkMarkMode mode = BulkMarkMode::SetGroupMarked;
    bool marked = false;
    quint64 generation = 0;
    quint64 dataEpoch = 0;
    quint64 statusRevision = 0;
    quint64 reconciliationGeneration = 0;
    QString operationId;
    bool cancelled = false;
  };

  QString canonicalScopePath(const QString& path) const;
  bool persistScopes(const QStringList& scopes);
  bool persistExcludedScopes(const QStringList& scopes);
  bool persistScopeConfiguration(const QStringList& scopes, const QStringList& excludedScopes);
  bool persistScopeEnabled(const QString& path, bool enabled, bool excluded);
  [[nodiscard]] QStringList activeScopes() const;
  [[nodiscard]] QStringList activeExcludedScopes() const;
  [[nodiscard]] QStringList resultScopes() const;
  [[nodiscard]] QStringList resultExcludedScopes() const;
  [[nodiscard]] QStringList activeLocatorOnlyExcludedScopes() const;
  [[nodiscard]] QStringList activeIntrinsicExcludedScopes() const;
  [[nodiscard]] QStringList activeContractOnlyExcludedScopes() const;
  [[nodiscard]] QStringList activePhysicalExcludedScopes() const;
  [[nodiscard]] const DatabaseManager::ScopeLocatorExclusion*
    locatorOnlyExclusionForPath(const QString& path) const;
  void retainConfiguredLocatorOnlyExclusions();
  [[nodiscard]] dedup::ScanSchedulingMode nextScanSchedulingMode() const noexcept;
  void refreshGroupsAfterEffectiveScopeMutation();
  void clearDuplicateResultsForNoConfiguredScopes();
  [[nodiscard]] bool advanceDataEpoch(bool preserveGroupsSummary = false);
  void invalidateTrashConflictingLoads();
  void scheduleSelectedFilesReloadAfterTrashTerminal();
  void setStatus(const QString& message);
  void setScanPauseState(ScanPauseState state);
  void clearRecentScanDiscoveryMovement();
  void setScanPhase(ScanPhase phase);
  void setScanKind(ScanKind kind);
  void applyScanState(
    ScanPhase phase,
    ScanKind kind,
    bool coverageComplete,
    qint64 directoriesCompleted,
    qint64 directoriesPending,
    qint64 changedFilesProcessed,
    qint64 changedFilesPending);
  void applyCurrentDirectoryProgress(
    QString directory, qint64 entriesProcessed, qint64 filesDiscovered);
  void applyScanProgressBreakdown(
    const QVector<ScanScopeProgress>& scopes, const QVector<ScanVolumeProgress>& volumes);
  void refreshSourceVolumeStatus(const QStringList& scopeLocators);
  void beginSourceVolumeHealthProbe();
  void onSourceVolumeHealthProbeFinished();
  void resetScanProgressState();
  void advanceControlledShutdown();
  void requestControlledShutdownCancellations();
  bool controlledShutdownWorkPending() const;
  void updateControlledShutdownDiagnostics();
  void setShutdownPhase(ShutdownPhase phase, const QString& status = {});
  void flushScanProgressUi(bool oneSecondHeartbeat = false);
  void logScanProgressSnapshot(bool oneSecondHeartbeat = false);
  void recordNativeReadProgress(quint64 sampledReadBytes);
  void recordMetadataUtilization(qint64 elapsedMs, quint64 busyNs, quint64 capacityNs,
                                quint64 availableNs, quint64 active, quint64 queued,
                                unsigned workers);
  void applyScanTelemetry(const ScanProgress& progress);
  void resetScanRateBaseline();
  void recordScanRateSample(qint64 wallTimeMs, qint64 processed);
  [[nodiscard]] double wallClockScanRate(bool allowWarmup = false) const;
  void setScanCancellationStep(ScanCancellationStep step);
  void setScanTermination(
    dedup::ScanTerminationReason reason,
    dedup::ScanCancellationOrigin origin = dedup::ScanCancellationOrigin::None);
  void setScanTerminalWaitDetail(const QString& detail);
  void markScanTerminalWaitDetailStatusCurrent();
  void noteScanConfigurationChanged(bool includedScopesOnly);
  void setShowingPreviousResults(bool showing);
  void setPartialResultsAvailable(bool available);
  void setBackgroundCleanupInfo(const QString& message);
  void clearRoutineBackgroundCleanupPresentation();
  void refreshCacheHealthPresentation();
  void setBackgroundCleanupInProgress(bool inProgress);
  void requestBackgroundCleanupProgress(
    const dedup::MaintenanceService::ProgressUpdate& update,
    quint64 generation);
  void flushBackgroundCleanupProgress(quint64 generation);
  bool scanCancellationRequested() const;
  dedup::ScopeAuthorizationResult
    authorizeScopes(const QVector<dedup::PersistedScope>& scopes, quint64 authorizationEpoch,
                    bool allowCloudReadTraversal = false) const;
  static PhysicalContainment authorizedPhysicalContainment(
    const dedup::ScopeAuthorizationResult& parent, const dedup::ScopeAuthorizationResult& child);
  void refreshScopeAuthorizationHealth();
  void applyScopeStorageProbeResult(QVariantMap probed);
  void mergeSourceVolumeHealthIntoScopeStorageInfo();
  void refreshIdleScanContract();
  void applyDurableConfigurationStatus(
    const dedup::DiscoveryConfigurationStatus& status);
  void setTrashRecoveryHealthy(bool healthy);
  void startTrashRecoveryAfterIncompleteOperation();
  void startTrashRecovery(bool acknowledgeAbsentHistory);
  void onTrashRecoveryFinished();
  void startDatabaseInitialization();
  bool recoverPendingDatabaseRelocationAtStartup();
  void onDatabaseInitializationFinished();
  bool recoverSourceAfterActivationFailure(const QString& activationError);
  void settlePendingScanStartAfterDatabaseFailure(const QString& detail);
  void onScanIndexResetFinished();
  void requestStorageDiagnostics(bool includeDetails, qint64 retentionBeforeSessionId = -1);
  void startStorageDiagnosticsLoad(bool includeDetails = true, qint64 retentionBeforeSessionId = -1);
  void invalidateStorageRetention();
  void recordStorageCleanupOutcome(const dedup::MaintenanceService::StorageSessionGcResult& result,
                                   const QString& retainedBlocker = QString());
  bool storageCleanupSnapshotCurrent() const;
  void maybeStartDeferredStorageDiagnostics();
  void onStorageDiagnosticsFinished();
  void loadScanCacheResetReviewState();
  [[nodiscard]] bool persistScanCacheResetReviewState(
    bool required,
    QString* errorMessage = nullptr) const;
  void invalidateStorageDiagnosticsForDatabaseTransition();
  void startStorageOptimization();
  void dispatchStorageOptimizationSlice();
  void startStorageCompaction(
    const dedup::MaintenanceService::StorageOptimizationResult& initialResult);
  void settleStorageMaintenanceAfterReinitialize(
    bool initializationSucceeded, const QString& detail = {});
  // A confirmed scan-cache reset holds the application reader barrier from
  // writer detachment through the replacement-cache reopen.  Keep its release
  // at the initialization boundary so no reader can observe the reset window.
  void settleScanCacheResetAfterReinitialize();
  void onStorageOptimizationFinished();
  // Once the user has confirmed a destructive reset, all application-owned
  // database readers are cancelled and no new reader work may be admitted
  // until the replacement cache has been reopened.  Keep this state separate
  // from scanCacheResetRequested because the mandatory schema-reset prompt
  // uses a different request path.
  void beginScanCacheResetDrain();
  [[nodiscard]] bool scanCacheResetDrainIdle() const;
  [[nodiscard]] QString storageMaintenanceTrashBlockReason() const;
  [[nodiscard]] QString storageMaintenanceCommonBlockReason(
    bool allowAutomaticCleanup = false, bool ignoreOwnStorageMaintenance = false) const;
  bool ensureDatabaseReady(const QString& blockedMessage);
  bool deferScopeMutationDuringForegroundWork();
  bool shouldReloadGroupsAfterScopeMutation();
  // Schedule low-priority maintenance after a bounded idle delay.  A normal
  // request keeps the short cadence; a completed pass may use the longer
  // cooldown so an empty cache-health pass does not churn the UI.
  void scheduleBackgroundMaintenance();
  void scheduleBackgroundMaintenance(int delayMs);
  static bool pathContains(const QString& parentPath, const QString& childPath);
  static QString normalizePathForCompare(const QString& path);
  QString markKeyForPath(const QString& path) const;
  dedup::TrashCapability trashCapabilityForPath(
    const QString& path, TrashCapabilityMemo* memo = nullptr) const;
  bool canTrashPath(const QString& path, TrashCapabilityMemo* memo = nullptr) const;
  bool processElevatedForTrash() const;
  bool computeCanEditTrashMarks() const;
  bool computeCanMoveMarkedToTrash() const;
  void refreshCanMoveMarkedToTrashCapability();
  void notifyCanMoveMarkedToTrashDependencyChanged();
  void notifyMarkedForTrashChanged();
  std::optional<qint64> cachedFileSizeForMark(const QString& path) const;
  bool upsertMarkedForTrash(const QString& path, qint64 sizeBytes);
  bool removeMarkedForTrashByKey(const QString& markKey);
  bool removeMarkedForTrashPath(const QString& path);
  void clearAllMarkedForTrash();
  bool pruneNonTrashableMarks(
    const QStringList& paths, TrashCapabilityMemo* capabilityMemo = nullptr);
  bool isPathMarkedForTrash(const QString& path) const;
  QStringList loadGroupPathsByKey(const QString& groupKey);
  int groupMarkStateForKey(
    const QString& groupKey, TrashCapabilityMemo* capabilityMemo = nullptr);
  QVector<dedup::DuplicateFile> selectedGroupFilesFromCache() const;
  void refreshMarkedStateInSelectedVariants();
  void refreshMarkedStateForGroup(
    const QString& groupKey, TrashCapabilityMemo* capabilityMemo = nullptr);
  void clearGroupFileCaches(bool releaseMemory = false);
  void clearGroupMarkStateCache(bool releaseMemory = false);
  void updateTrashMoveProgress(int processed, int total, const QString& stage);
  void resetTrashMoveProgress();
  static constexpr int kBackgroundCleanupMaxCheckedPathsPerSlice = 512;
  static constexpr qint64 kBackgroundCleanupMaxSliceMs = 1500;
  static constexpr qint64 kBackgroundCleanupQueryHelperWallTimeoutMs =
    kBackgroundCleanupMaxSliceMs + 1000;
  [[nodiscard]] bool backgroundMaintenanceForegroundBusy() const;
  enum class BackgroundMaintenanceDispatch : std::uint8_t
  {
    Started,
    Queued,
    Rejected,
  };
  BackgroundMaintenanceDispatch dispatchBackgroundMaintenance();
  struct DuplicateReconciliationCursor
  {
    QStringList scopes;
    QStringList memberScopes;
    bool scopeDiscoveryRequested = false;
    bool scopeDiscoveryComplete = false;
    int scopeIndex = 0;
    QByteArray pathKey;
    qint64 fileId = 0;
    qint64 completedAtMs = 0;
    bool blocked = false;
    bool foreground = false;
    bool refreshRequested = false;
    bool refreshComplete = false;
    quint64 refreshLoadGeneration = 0;
    qint64 changedFilesRemoved = 0;
    qint64 missingFilesRemoved = 0;
    qint64 excludedFilesRemoved = 0;
    quint64 generation = 0;
    QString operationId;
    QString blockedReason;
  };
  enum class ReconciledMarkKind { File, Group, AutoKeep };
  struct ReconciledMark
  {
    QString groupKey;
    QString path;
    ReconciledMarkKind kind{ReconciledMarkKind::Group};
    quint64 generation = 0;
    quint64 selectionRevision = 0;
    bool bulkStarted = false;
  };
  struct DuplicateReconciliationResult
  {
    QString groupKey;
    QString databasePath;
    quint64 dataEpoch = 0;
    DatabaseManager::CacheCleanupResult cleanup;
    bool scopeDiscoveryComplete = false;
    QStringList memberScopes;
    QStringList obsoleteMarkPaths;
    QString error;
    bool unavailable = false;
    bool cancelled = false;
    bool foreground = false;
    quint64 generation = 0;
    QString operationId;
  };
  void initializeDuplicateReconciliation();
  void scheduleDuplicateReconciliation();
  void dispatchDuplicateReconciliation();
  void onDuplicateReconciliationFinished();
  void cancelDuplicateReconciliation();
  bool deferMarkForReconciliation(const QString& groupKey, ReconciledMarkKind kind,
                                  const QString& path = {});
  void applyReconciledMarks();
  void cancelReconciledMarks(const QString& groupKey = {}, bool selectionOnly = false);
  void finishReconciledMarks(const QString& groupKey, quint64 generation,
                             const QString& explanation = {});
  void invalidateReconciledGroupActions(const QString& groupKey);
  void applyCacheValidationGroupChanges(const DatabaseManager::CacheCleanupResult& result,
                                       bool silent);
  bool startBackgroundStaleCleanup();
  void startCacheHealthProgressWatchdog();
  void stopCacheHealthProgressWatchdog();
  // QFutureWatcher can become idle before its queued finished callback is
  // delivered.  Keep that boundary authoritative, but also recover a stale
  // presentation flag when no future/callback owns the lane anymore.
  bool reconcileIdleBackgroundCleanup();
  void updateCacheHealthPhase(CacheHealthPhase phase, const QString& waitReason = {});
  void setCacheVerificationState(CacheVerificationState state, const QString& reason = {});
  void persistCacheVerificationState() const;
  void loadCacheVerificationState();
  void continueStartingFullCacheVerification();
  void reserveManualCacheVerificationRun();
  void onManualCacheVerificationRunReserved();
  void persistManualCacheVerificationRun(
    DatabaseManager::CacheValidationRunState state,
    const QString& errorMessage = {});
  void recoverManualCacheVerificationRuns();
  void dispatchNextManualCacheVerificationSlice();
  void resumeManualCacheVerificationAfterForeground();
  void completeManualCacheVerification(const BackgroundCleanupResult& result);
  void onBackgroundStaleCleanupFinished();
  void requestSelectedFilesLoadFromDatabase(
    const dedup::DuplicateGroup& group, bool preserveStatus = false);
  void requestSelectedLocationIndex();
  void startSelectedLocationIndex(
    dedup::DuplicateGroup group, quint64 generation, quint64 dataEpoch);
  void onSelectedLocationIndexFinished();
  void startSelectedLocationPage(SelectedLocationPageRequest request);
  void onSelectedLocationPageFinished();
  void rebuildSelectedLocationBucketRows();
  void rebuildSelectedLocationFileRows(SelectedLocationBucketRuntime& bucket);
  void resetSelectedLocationPagesForSort();
  void cancelSelectedLocationQueries(bool removeCurrentManifest);
  void resetLocationGroupingSessionState();
  void removeLocationGroupingStateForGroup(const QString& groupKey);
  void removeLocationManifestWhenSafe(const QString& path);
  void drainPendingLocationManifestRemovals();
  void adjustSelectedLocationMarkedCount(const QString& path, int delta);
  void startSelectedFilesLoad(SelectedFilesLoadRequest request);
  void onSelectedFilesLoadFinished();
  void dispatchPendingSelectedFilesAfterMaintenance();
  void setSelectedGroupLoadState(
    SelectedGroupLoadPhase phase, const QString& status = {});
  void startDuplicateGroupsLoad(DuplicateGroupsLoadRequest request);
  void onDuplicateGroupsLoadFinished();
  void refreshPartialResultsFlagIfPending();
  void onPartialResultsRefreshFinished();
  void recordGuiStallProbeSample(qint64 nowAwakeMs, qint64 nowCpuMs, bool debuggerAttached);
  void settleScanResultsReloadWithoutDispatch(const QString& reason);
  void refreshGroupsAfterUserCancellation();
  void setDuplicateGroupsLoadState(DuplicateGroupsLoadPhase phase, const QString& status = {});
  void setOverviewMetrics(const DuplicateQueryService::OverviewMetrics& metrics);
  void verifyDuplicateGroupsLoadInvariant();
  void dispatchPendingSelectedFilesAfterGroupsLoad();
  void clearSelectedGroupAfterAuthoritativeRemoval(const QString& groupKey, bool silent = false,
                                                   const QString& operationId = {});
  void refreshLastScanCommitSummary();
  void markDuplicateGroupsLoadPreemptedByScan();
  static bool duplicateGroupsLoadRequestsEquivalent(
    const DuplicateGroupsLoadRequest& lhs, const DuplicateGroupsLoadRequest& rhs);
  void startExcludedScopeCachePrune(QStringList scopes);
  void onExcludedScopeCachePruneFinished();
  void requestBulkMarkLoad(const dedup::DuplicateGroup& group, BulkMarkMode mode, bool marked);
  bool tryApplyBulkMarkFromCachedGroup(
    const dedup::DuplicateGroup& group, BulkMarkMode mode, bool marked);
  void startBulkMarkLoad(BulkMarkRequest request);
  void onBulkMarkLoadFinished();
  void applyBulkMarkResult(const BulkMarkResult& result, bool publishStatus = true);
  void setBulkMarkPendingGroupKey(QString groupKey);
  void requestDirectoryIssueCountRefresh();
  void requestCacheHealthSummary();
  void startCacheHealthSummaryLoad();
  void onCacheHealthSummaryFinished();
  void startDirectoryIssuesLoad(DirectoryIssuesLoadRequest request);
  void onDirectoryIssuesLoadFinished();
  void startDirectoryIssueCountLoad(DirectoryIssueCountLoadRequest request);
  void onDirectoryIssueCountFinished();
  void onDirectoryIssueExclusionPreviewFinished();
  void onDirectoryIssueClearFinished();
  void onDirectoryIssueRetryFinished();
  void notifyDirectoryIssueActionsAllowedChanged();
  void setDirectoryIssueSessionId(qint64 sessionId);
  void beginExcludedWorkRepairForScan();
  void onExcludedWorkRepairFinished();
  void setScanStartState(ScanStartPhase phase, const QString& blockReason = {});
  void requestScanStart(bool restartFromBeginning);
  void rejectScanStart(const QString& reason);
  void invalidatePendingScanStart(const QString& reason);
  void continuePendingScanStart();
  void verifyScanStartInvariant();
  QString lowFreeDiskSpaceScanBlockReason() const;
  void refreshDatabaseStorageMetrics();
  void updateDatabaseStorageNotice();
  void scheduleDatabaseStorageMetricsRefresh(bool immediate = false);
  void startDatabaseStorageMetricsProbe();
  void onDatabaseStorageMetricsProbeFinished();
  void updateDatabaseStorageMetricsTimer();
  void refreshProfileStateMetrics();
  void onDatabaseCandidateValidationFinished();
  void beginDatabaseStorageOperation(DatabaseStorageAction action);
  void onDatabaseStorageOperationFinished();
  bool databaseReadersIdle(const QString& allowedOperationId = {}) const;

  void onScanFinished();
  void handlePartialScanPersistenceFinished(
    PartialScanPersistenceResult persistenceResult,
    QString operationId,
    quint64 dataEpoch,
    quint64 scanGeneration);
  void applyPartialScanPersistenceResult(const PartialScanPersistenceResult& persistenceResult);
  void onMoveMarkedToTrashFinished();
  void handleScanProgress(ScanProgress progressPacket, quint64 scanGeneration);
  void noteCommittedResultsProgress(const ScanProgress& progressPacket);
  void resumeDeferredScanStartAfterDatabaseReader();
  void refreshGroupsFromDatabase(
    bool preservePageState = false, bool committedGenerationChanged = false,
    bool preserveMarks = false, bool groupsSummaryAlreadyInvalidated = false);
  void rebuildGroupVariantsFromData();
  void refreshGroupVariantForKey(const QString& groupKey);
  void rebuildSelectedFiles(bool preserveLoadStatus = true);

  QVariantMap groupToVariant(const dedup::DuplicateGroup& group) const;
  QVariantMap fileToVariant(
    const dedup::DuplicateFile& file,
    bool isOldestOccurrence,
    bool isNewestOccurrence,
    int oldestRank,
    const QString& oldestConfidence,
    const QStringList& oldestReasons,
    bool recommendedKeep,
    bool markedForTrash,
    TrashCapabilityMemo* trashCapabilityMemo = nullptr) const;

  const dedup::DuplicateGroup* findGroupByKey(const QString& key) const;

  TrashCapabilityResolver m_trashCapabilityResolver;
  ScopeAuthorizationResolver m_scopeAuthorizationResolver;
  TrashExecutor m_trashExecutor;
  CompletionSoundPlayer m_recycleCompletionSoundPlayer;
  TrashRecoveryResolver m_trashRecoveryResolver;
  TrashAcknowledgementResolver m_trashAcknowledgementResolver;
  DuplicateFilesResolver m_duplicateFilesResolver;
  DuplicateGroupsResolver m_duplicateGroupsResolver;
  bool m_duplicateFilesResolverOverridden = false;
  bool m_duplicateGroupsResolverOverridden = false;
  ElevationResolver m_elevationResolver;
  SourceVolumeHealthResolver m_sourceVolumeHealthResolver;
  bool m_sourceVolumeHealthResolverOverridden = false;
  DatabaseStorageMetricsResolver m_databaseStorageMetricsResolver;
  DatabaseRebindResolver m_databaseRebindResolver;
  QString m_databaseRelocationHelperPath;
  QString m_profileStatePath;
  dedup::ProfileStateHealth m_profileStateHealth;
  qint64 m_profileStateRevision = 0;
  QByteArray m_profileConfigurationDigest;
  std::function<void(ScanRequest&)> m_scanRequestConfiguratorForTesting;
  // Production force-exit bypasses every application-owned lock, destructor,
  // and flush. Tests replace only the final OS termination primitive so they
  // can prove that no blocking shutdown work precedes it.
  std::function<void()> m_forceProcessTerminationForTesting;
  // Replaces the shell open call of openFile/openContainingFolder; runs on their worker thread.
  std::function<void(const QString& absolutePath)> m_shellOpenForTesting;
  // Overrides startup excluded-work repair batch size for deterministic multi-batch tests.
  int m_startupExcludedWorkRepairBatchSizeForTesting = 0;
  // Dedicated worker pool for openFile/openContainingFolder so a saturated global pool
  // cannot delay user-initiated opens.
  mutable QThreadPool m_shellOpenThreadPool;
  DatabaseManager m_database;
  std::shared_ptr<DbWriteCoordinator> m_dbWriteCoordinator;
  std::shared_ptr<dedup::ResourceGovernor> m_resourceGovernor;
  std::shared_ptr<dedup::WorkScheduler> m_workScheduler;
  std::shared_ptr<DatabaseReadCoordinator> m_databaseReadCoordinator;
  std::shared_ptr<DatabaseReadBarrierSession> m_databaseReadBarrierSession;
  std::shared_ptr<DatabaseInitControl> m_databaseInitControl;
  QFutureWatcher<DatabaseInitResult> m_databaseInitWatcher;
  QFutureWatcher<ScanIndexResetResult> m_scanIndexResetWatcher;
  QFutureWatcher<DatabaseCandidateResult> m_databaseCandidateWatcher;
  QFutureWatcher<DatabaseStorageOperationResult> m_databaseStorageWatcher;
  QFutureWatcher<DatabaseStorageMetricsProbeResult> m_databaseStorageMetricsWatcher;
  QFutureWatcher<StorageDiagnosticsLoadResult> m_storageDiagnosticsWatcher;
  QFutureWatcher<StorageMaintenanceOperationResult> m_storageMaintenanceWatcher;
  QFutureWatcher<SourceVolumeHealthProbeControllerResult> m_sourceVolumeHealthWatcher;

  QStringList m_scopes;
  QStringList m_excludedScopes;
  QStringList m_enabledScopes;
  QStringList m_enabledExcludedScopes;
  bool m_scanning = false;
  bool m_scanFinishing = false;
  // Remain fail-closed in Finalizing until the authoritative committed
  // duplicate-group page has reloaded after a scan terminal result.
  bool m_scanResultsReloadPending = false;
  // Actionable terminal failures and partial-coverage reasons must survive
  // the committed-results reload. Otherwise its successful page query can
  // replace the real scan failure with a misleading "results ready" banner.
  QString m_scanResultsReloadCompletionStatus;
  bool m_partialPersistenceInProgress = false;
  ScanPhase m_scanPhase = ScanPhase::Idle;
  ScanKind m_scanKind = ScanKind::NewBaseline;
  bool m_baselineCoverageComplete = false;
  qint64 m_directoriesCompleted = 0;
  qint64 m_directoriesPending = 0;
  QString m_currentScanDirectory;
  qint64 m_currentDirectoryEntriesProcessed = 0;
  qint64 m_currentDirectoryFilesDiscovered = 0;
  qint64 m_changedFilesProcessed = 0;
  qint64 m_changedFilesPending = 0;
  bool m_hasDurableScanSession = false;
  QVariantList m_scanScopeProgress;
  QVariantList m_scanVolumeProgress;
  // Provenance of the last accepted durable breakdown, not the most recent
  // UI health rerender or instantaneous scheduler observation.
  qint64 m_scanBreakdownSampleElapsedMs = -1;
  QString m_scanBreakdownSampleOperationId;
  quint64 m_scanBreakdownSampleEpoch = 0;
  // A durable snapshot revision is monotonic within one scan operation. It
  // prevents a newer Prepared/overlay packet from restamping an older copied
  // scope/volume snapshot merely because its telemetry revision is newer.
  quint64 m_scanBreakdownSampleRevision = 0;
  QVector<ScanScopeProgress> m_scanBreakdownSampleScopes;
  QVector<ScanVolumeProgress> m_scanBreakdownSampleVolumes;
  int m_deferredScanVolumeCount = 0;
  QString m_deferredScanSummary;
  QVector<QByteArray> m_retryDeferredVolumeKeys;
  QHash<QString, QVariantMap> m_sourceVolumeStatusByRoot;
  QVariantMap m_scopeStorageInfo;
  quint64 m_scopeStorageProbeGeneration = 0;
  QStringList m_pendingSourceVolumeHealthLocators;
  quint64 m_sourceVolumeHealthGeneration = 0;
  bool m_sourceVolumeHealthCompletionPending = false;
  QVector<ScanScopeProgress> m_lastScanScopeProgress;
  QVector<ScanVolumeProgress> m_lastScanVolumeProgress;
  QString m_databaseWalCheckpointStatus;
  bool m_scanIndexResetRequired = false;
  bool m_scanIndexResetInProgress = false;
  bool m_scanIndexResetDeclined = false;
  // Every successful reset ends in a durable location-review acknowledgement.
  // This is deliberately separate from the schema-reset-required state so a
  // crash during replacement cannot silently make the new cache actionable.
  bool m_scanCacheResetReviewRequired = false;
  // A retry may be requested while the post-reset location-review gate is
  // still pending.  Keep that pre-existing gate durable if the retry fails;
  // only a reset that started without a gate may clear its transient marker.
  bool m_scanCacheResetReviewWasRequired = false;
  qint64 m_scanIndexCacheBytes = 0;
  int m_scanIndexSourceSchemaVersion = 0;
  QString m_pendingScanIndexResetStatus;
  double m_progress = 0.0;
  int m_scanProcessed = 0;
  qint64 m_scanProcessedBaseline = 0;
  bool m_scanProcessedBaselineKnown = false;
  // Committed membership progress stays separate from live validation-event
  // throughput. The normal strip is not switched to commit-only refreshes.
  ScanUniqueCheckedSnapshot m_scanUniqueChecked;
  // Retain identity after invalidating the value. A delayed retired session
  // cannot repopulate an otherwise empty snapshot for the same operation.
  qint64 m_scanUniqueCheckedSessionFloor = 0;
  int m_scanUniqueCheckedGenerationFloor = 0;
  int m_scanTotal = 0;
  qint64 m_scanDiscoveredCandidates = 0;
  qint64 m_scanPlannedTotal = 0;
  bool m_scanPlannedTotalFinal = false;
  bool m_scanPlannedTotalProvisional = false;
  int m_scanCandidatePlanGeneration = 0;
  bool m_scanRecheckPass = false;
  bool m_durableSessionFallbackTraversal = false;
  QByteArray m_durableSessionFallbackDigest;
  // Candidate-plan invalidation is a hard boundary even when the durable
  // session reuses its generation number.  Keep the barrier until a strictly
  // newer generation is observed so late Prepared packets cannot resurrect
  // the retired denominator or ETA.
  bool m_scanCandidatePlanInvalidated = false;
  int m_scanInvalidatedPlanGeneration = 0;
  qint64 m_scanRemainingKnown = 0;
  qint64 m_scanElapsedMs = 0;
  bool m_scanDiscoveryRecentlyMoved = false;
  qint64 m_scanDiscoveryLastMovedAtMs = 0;
  qint64 m_scanEstimatedRemainingMs = -1;
  bool m_scanEtaStable = false;
  struct ScanRateSample final
  {
    qint64 wallTimeMs = 0;
    qint64 processed = 0;
  };
  QVector<ScanRateSample> m_scanRateSamples;
  qint64 m_scanRateLastProcessed = 0;
  bool m_scanResumeEtaOverride = false;
  bool m_scanResumeRateWarmupPending = false;
  int m_scanResumeRateUsefulSamples = 0;
  bool m_scanProgressUiBatching = false;
  bool m_scanProgressUiNotificationPending = false;
  bool m_scanProgressUiProgressPending = false;
  QString m_scanProgressUiPendingStatus;
  bool m_scanProgressUiStatusPending = false;
  QString m_scanDiagnosticSnapshotOperationId;
  QElapsedTimer m_scanDiagnosticSnapshotTimer;
  struct MetadataUtilizationSample final
  {
    qint64 elapsedMs = 0;
    quint64 busyNs = 0;
    quint64 capacityNs = 0;
    quint64 availableNs = 0;
  };
  QVector<MetadataUtilizationSample> m_metadataUtilizationSamples;
  QVariantMap m_scanMetadataUtilization;
  QString m_metadataUtilizationOperationId;
  quint64 m_metadataUtilizationEpoch = 0;
  quint64 m_scanSampledReadBytes = 0;
  QString m_nativeReadProgressOperationId;
  quint64 m_nativeReadProgressEpoch = 0;
  qint64 m_scanValidatedCandidates = 0;
  qint64 m_scanReusedHashes = 0;
  qint64 m_scanContentHashedFiles = 0;
  qint64 m_scanContentHashedBytes = 0;
  double m_scanValidationFilesPerSecond = 0.0;
  double m_scanHashMiBPerSecond = 0.0;
  int m_scanActiveValidationWorkers = 0;
  int m_scanContentReaderLimit = 0;
  qint64 m_scanDatabaseWaitMs = 0;
  qint64 m_scanStageRowsPending = 0;
  qint64 m_scanStageRowsCommitted = 0;
  double m_scanDeviceReadMiBPerSecond = 0.0;
  quint64 m_scanRollingHeadSlotSequence = 0;
  quint64 m_scanRollingPreparedSlotSequence = 0;
  QString m_scanRollingHeadSlotState;
  QString m_scanRollingPreparedSlotState;
  qint64 m_scanRollingActiveCandidates = 0;
  qint64 m_scanRollingPreparedCandidates = 0;
  qint64 m_scanRollingSealedCandidates = 0;
  qint64 m_scanRollingValidatedUncommitted = 0;
  qint64 m_scanRollingWriterQueueDelayMs = 0;
  qint64 m_scanRollingStageWriteDurationMs = 0;
  qint64 m_scanRollingCommitDurationMs = 0;
  qint64 m_scanRollingCommitOverlapMs = 0;
  bool m_scanRollingCommitMetricsValid = false;
  quint64 m_scanRollingLastCompletedHeadSlotSequence = 0;
  quint64 m_scanRollingCommitMetricsGeneration = 0;
  bool m_scanRollingCommitMetricsResetPending = false;
  qint64 m_scanRollingValidatorIdleMs = 0;
  qint64 m_scanRollingAdaptiveTargetCandidates = 0;
  qint64 m_scanRollingHeadReservedCandidates = 0;
  qint64 m_scanRollingPreparedReservedCandidates = 0;
  double m_scanRollingCommittedFilesPerSecond = 0.0;
  qint64 m_scanRollingPredictedWalBytes = 0;
  qint64 m_scanRollingPredictedCandidateMemoryBytes = 0;
  QString m_scanRollingAdaptiveDecisionReason;
  RollingSlotState m_scanRollingHeadSlotStateCode = RollingSlotState::Empty;
  RollingSlotState m_scanRollingPreparedSlotStateCode = RollingSlotState::Empty;
  ScanWaitReason m_scanWaitReason = ScanWaitReason::None;
  QString m_scanWaitDetail;
  ScanCancellationStep m_scanCancellationStep = ScanCancellationStep::None;
  dedup::ScanTerminationReason m_scanTerminationReason = dedup::ScanTerminationReason::None;
  QString m_scanCancellationOrigin;
  QString m_scanTerminalWaitDetail;
  quint64 m_scanTerminalWaitDetailStatusRevision = 0;
  quint64 m_scanTelemetryRevision = 0;
  quint64 m_lastAcceptedWorkerTelemetryRevision = 0;
  // Progress packets may pause while a native metadata call or database query
  // is outstanding. Keep the displayed per-volume age and plateau cause live
  // without touching scan or database state.
  QTimer m_scanPlateauHeartbeatTimer;
  // GUI event-loop stall probe (always on). -1 until the first tick arms it.
  QTimer m_guiStallProbeTimer;
  qint64 m_guiStallProbeLastTickMs = -1;
  qint64 m_guiStallProbeLastCpuMs = -1;
  bool m_scanStartDeferredForDatabaseReader = false;
  quint64 m_latestCommittedResultsGenerationObserved = 0;
  QHash<QString, qint64> m_volumeLastProgressAtMs;
  QHash<QString, qint64> m_volumeLastProgressWork;
  qint64 m_lastScanProgressAtMs = 0;
  QString m_statusMessage;
  quint64 m_statusRevision = 0;

  dedup::MediaMode m_mediaMode = dedup::MediaMode::Both;
  bool m_cleanupModeEnabled = false;
  // Persisted opt-in: start checking files before discovery has finished.
  bool m_hashDuringDiscoveryEnabled = false;
  int m_groupSort = 0;
  int m_fileSort = 0;
  QString m_selectedGroupKey;

  QVector<dedup::DuplicateGroup> m_duplicateGroupData;
  // A selected group outside the query page remains available to file/mark actions only.
  QString m_duplicateGroupCompanionKey;
  int m_minimumDuplicateCopies = 0;
  DuplicateQueryService::OverviewMetrics m_overviewMetrics;
  QString m_groupSearchQuery;
  qint64 m_matchingDuplicateGroupTotalCount = 0;
  bool m_matchingDuplicateGroupTotalCountKnown = false;
  qint64 m_duplicateGroupTotalCount = 0;
  bool m_duplicateGroupTotalCountKnown = false;
  qint64 m_scanStartingDuplicateGroupTotalCount = 0;
  bool m_scanStartingDuplicateGroupTotalCountKnown = false;
  qint64 m_pendingScanCommittedFileResults = 0;
  QString m_lastScanCommitSummary;
  bool m_scanCommitSummaryPending = false;
  DuplicateGroupProvenance m_duplicateGroupProvenance = DuplicateGroupProvenance::None;
  QHash<QString, QVector<dedup::DuplicateFile>> m_finalFilesByGroup;
  QHash<QString, QVector<dedup::DuplicateFile>> m_fullFilesByGroup;
  QHash<QString, QString> m_markedForTrash;
  QHash<QString, qint64> m_markedForTrashBytesByKey;
  quint64 m_trashMarksResetGeneration = 0;
  bool m_staleMarkProbeInFlight = false;
  QHash<QString, QStringList> m_groupPathsByKey;
  QHash<QString, int> m_groupMarkStateByKey;
  QHash<QString, QString> m_recommendedKeepPathByGroupKey;
  QString m_bulkMarkPendingGroupKey;

  std::unique_ptr<AppVariantListModel> m_duplicateGroupModel;
  std::unique_ptr<AppVariantListModel> m_selectedFileModel;
  std::unique_ptr<AppVariantListModel> m_selectedLocationBucketModel;
  std::unique_ptr<AppVariantListModel> m_directoryIssueModel;
  QHash<QString, LocationGroupingState> m_locationGroupingStateByGroup;
  std::map<QString, std::unique_ptr<SelectedLocationBucketRuntime>> m_selectedLocationBuckets;
  QVector<QString> m_selectedLocationOrder;
  QString m_selectedLocationManifestPath;
  QString m_selectedLocationIndexGroupKey;
  QString m_selectedGroupLocationsError;
  qint64 m_selectedGroupLocationCount = 0;
  bool m_selectedGroupLocationsLoading = false;
  bool m_selectedLocationIndexCompletionPending = false;
  bool m_selectedLocationPageCompletionPending = false;
  quint64 m_selectedLocationGeneration = 0;

  bool m_discardSingleMediaScan = false;
  dedup::ScanSchedulingMode m_activeScanSchedulingMode = dedup::ScanSchedulingMode::Deduplicate;
  bool m_activeHashDuringDiscovery = false;
  bool m_scanPaused = false;
  ScanPauseState m_scanPauseState = ScanPauseState::Running;
  bool m_scanStartPendingAfterCleanup = false;
  bool m_scanStartRequestPending = false;
  bool m_scanStartRestartFromBeginning = false;
  bool m_scanStartContinuationInvocation = false;
  quint64 m_scanStartRequestGeneration = 0;
  quint64 m_scanStartRequestDataEpoch = 0;
  ScanStartPhase m_scanStartPhase = ScanStartPhase::Idle;
  QString m_scanStartBlockReason;
  bool m_scanStartBlockedByLowDiskSpace = false;
  QString m_scanStartOperationId;
  bool m_scanStartInvariantCheckPending = false;
  bool m_sessionResultsAvailable = false;
  bool m_partialResultsAvailable = false;
  // Armed at scan end; the next groups load answers hasPartialResults off the GUI thread.
  bool m_partialResultsRefreshPending = false;
  // Results are intentionally unavailable to destructive UI actions until their database-backed
  // group reload completes. This prevents a cancelled scan's live snapshot from becoming actionable.
  bool m_resultsReadyForTrash = false;
  bool m_restorePersistedResultsAfterIncompleteScan = false;
  bool m_showingPreviousResults = false;
  bool m_databaseReady = false;
  bool m_databaseInitializing = false;
  DatabaseStoragePhase m_databaseStoragePhase = DatabaseStoragePhase::Idle;
  QString m_databaseStorageStage;
  double m_databaseStorageProgress = -1.0;
  QString m_databaseStorageError;
  QString m_defaultDatabasePath;
  QString m_databaseFilesystem;
  qint64 m_databaseFreeBytes = -1;
  qint64 m_minimumFreeDiskSpaceBytes = dedup::kDatabaseFreeSpaceReserveBytes;
  dedup::MaintenanceService::StorageDiagnostics m_storageDiagnostics;
  quint64 m_storageDiagnosticsGeneration = 0;
  quint64 m_storageDiagnosticsDataEpoch = 0;
  QString m_storageDiagnosticsPath;
  bool m_storageDiagnosticsLoading = false;
  bool m_storageDiagnosticsRefreshPending = false;
  bool m_storageDiagnosticsPendingDetails = false;
  bool m_storageDiagnosticsActiveDetails = false;
  qint64 m_storageDiagnosticsPendingRetentionBeforeId = -1;
  qint64 m_storageDiagnosticsActiveRetentionBeforeId = -1;
  quint64 m_storageRetentionRevision = 0;
  dedup::MaintenanceService::StorageSessionGcResult m_storageCleanupLastGc;
  quint64 m_storageCleanupDataEpoch = 0;
  quint64 m_storageCleanupScanGeneration = 0;
  QString m_storageCleanupPath;
  bool m_storageCleanupObserved = false;
  QString m_storageCleanupRetainedBlocker;
  std::shared_ptr<std::atomic_bool> m_storageDiagnosticsCancelToken;
  quint64 m_storageDiagnosticsCancelGeneration = 0;
  bool m_storageMaintenanceInProgress = false;
  bool m_storageMaintenanceWaitingForAutomaticCleanup = false;
  quint64 m_storageMaintenanceGeneration = 0;
  quint64 m_storageMaintenanceDataEpoch = 0;
  QString m_storageMaintenanceDatabasePath;
  dedup::MaintenanceService::StorageMaintenanceContinuation m_storageMaintenanceContinuation;
  bool m_storageMaintenanceAllowCompaction = true;
  bool m_storageMaintenanceIncrementalAfterReopen = false;
  qint64 m_storageMaintenanceRowsRemoved = 0;
  qint64 m_storageMaintenanceSessionsCleared = 0;
  qint64 m_storageMaintenanceReclaimedBytes = 0;
  qint64 m_storageMaintenanceInitialBytes = 0;
  QString m_storageMaintenanceStage;
  QString m_storageMaintenanceError;
  QString m_storageLastMaintenanceOutcome =
    QStringLiteral("No storage maintenance has run in this session.");
  std::shared_ptr<std::atomic_bool> m_storageMaintenanceCancelToken;
  bool m_storageMaintenanceReinitializationPending = false;
  bool m_storageMaintenancePendingOutcomeSuccess = false;
  QString m_storageMaintenancePendingOutcome;
  bool m_scanCacheResetRequested = false;
  bool m_scanCacheResetDrainActive = false;
  bool m_scanCacheResetReinitializationPending = false;
  quint64 m_databaseStorageMetricsGeneration = 0;
  QString m_databaseStorageMetricsPath;
  bool m_databaseStorageMetricsRefreshPending = false;
  bool m_databaseStorageMetricsCompletionPending = false;
  bool m_databaseStorageMetricsVisible = false;
  QTimer m_databaseStorageMetricsTimer;
  QTimer m_databaseStorageMetricsStaleTimer;
  QElapsedTimer m_databaseStorageMetricsLastProbeClock;
  QString m_inactiveDatabaseBackupPath;
  QString m_databaseStorageNotice;
  // Session-scoped acknowledgement of one exact backup path.
  QString m_databaseStorageNoticeDismissedBackupPath;
  bool m_databaseStorageCancellable = false;
  quint64 m_databaseCandidateGeneration = 0;
  QString m_candidateDatabasePath;
  bool m_candidateDatabaseExists = false;
  bool m_candidateDatabaseValid = false;
  qint64 m_candidateDatabaseRequiredBytes = 0;
  bool m_candidateDatabaseMigrationAllowed = false;
  bool m_candidateDatabaseFreshAllowed = false;
  qint64 m_candidateDatabaseMigrationRequiredBytes = 0;
  qint64 m_candidateDatabaseFreshRequiredBytes = 0;
  QString m_candidateDatabaseWarning;
  std::optional<dedup::DatabaseStoragePhysicalIdentity> m_candidateDatabaseGuardIdentity;
  std::shared_ptr<std::atomic_bool> m_databaseCandidateCancelToken;
  std::shared_ptr<std::atomic_bool> m_databaseStorageCancelToken;
  std::optional<DatabaseStorageOperationResult> m_pendingDatabaseStorageActivation;
  bool m_shuttingDown = false;
  bool m_controlledShutdownRequested = false;
  ShutdownPhase m_shutdownPhase = ShutdownPhase::Idle;
  QString m_shutdownStatus;
  ShutdownWaitOwner m_shutdownWaitOwner = ShutdownWaitOwner::None;
  QStringList m_shutdownBlockerDetails;
  qint64 m_shutdownElapsedMs = 0;
  QElapsedTimer m_shutdownElapsedTimer;
  bool m_shutdownIrreversible = false;
  QTimer m_controlledShutdownTimer;
  bool m_canMoveMarkedToTrash = false;
  bool m_pendingBackgroundMaintenance = false;
  bool m_backgroundCleanupRequested = false;
  bool m_backgroundCleanupInProgress = false;
  bool m_backgroundCleanupCompletionHandled = false;
  bool m_backgroundCleanupCompletionCallbackQueued = false;
  bool m_trashOperationInProgress = false;
  bool m_trashRecoveryHealthy = true;
  qint64 m_unresolvedTrashHistoryCount = 0;
  bool m_durableScanRecoveryHealthy = true;
  bool m_scopeAuthorizationHealthy = true;
  QStringList m_quarantinedScopes;
  bool m_trashRecoveryInProgress = false;
  bool m_trashHistoryAcknowledgementInProgress = false;
  bool m_trashMoveCancellationRequested = false;
  std::shared_ptr<AsyncCallbackGate> m_asyncCallbackGate = std::make_shared<AsyncCallbackGate>();
  double m_trashMoveProgress = 0.0;
  int m_trashMoveProcessed = 0;
  int m_trashMoveTotal = 0;
  QString m_trashMoveStage;
  QString m_backgroundCleanupInfo;
  QVector<QVariantMap> m_cacheHealthScopeRows;
  qint64 m_cacheHealthConfirmedStaleCount = 0;
  qint64 m_cacheHealthChangedCount = 0;
  qint64 m_cacheHealthUnavailableCount = 0;
  qint64 m_cacheHealthUnresolvedCount = 0;
  bool m_cacheHealthVerificationInProgress = false;
  CacheHealthPhase m_cacheHealthPhase = CacheHealthPhase::Idle;
  QString m_cacheHealthCurrentScope;
  qint64 m_cacheHealthCheckedThisRun = 0;
  QString m_cacheHealthWaitReason;
  QString m_cacheHealthLastStarted;
  QElapsedTimer m_cacheHealthProgressClock;
  QTimer m_cacheHealthProgressWatchdog;
  QString m_cacheHealthStatus;
  QString m_cacheHealthLastRun;
  QString m_cacheVerificationRunId;
  qint64 m_cacheVerificationNumericRunId = 0;
  qint64 m_cacheVerificationTargetGeneration = 0;
  QByteArray m_cacheVerificationConfigurationDigest;
  qint64 m_cacheVerificationLastPersistRevisionMs = 0;
  CacheVerificationMode m_cacheVerificationMode = CacheVerificationMode::AutomaticSlice;
  CacheVerificationState m_cacheVerificationState = CacheVerificationState::Idle;
  CacheVerificationOrder m_cacheVerificationOrder = CacheVerificationOrder::OldestFirst;
  bool m_cacheVerificationPrioritizeOldest = true;
  bool m_recycleCompletionSoundEnabled = true;
  QString m_themeMode = QStringLiteral("system");
  bool m_manualCacheVerification = false;
  bool m_manualCacheVerificationRecovering = false;
  bool m_manualCacheVerificationRestartPending = false;
  bool m_manualCacheVerificationCancelRequested = false;
  bool m_manualCacheVerificationPauseRequested = false;
  bool m_manualCacheVerificationYieldForForeground = false;
  bool m_manualCacheVerificationResumeAfterForeground = false;
  bool m_manualCacheVerificationResumeAfterAutomaticCleanup = false;
  bool m_manualCacheVerificationStartAfterSummary = false;
  bool m_manualCacheVerificationStartAfterRecovery = false;
  bool m_cacheVerificationSavedRunCompatible = false;
  bool m_cacheVerificationEncounteredIssues = false;
  qint64 m_cacheVerificationTotal = -1;
  qint64 m_cacheVerificationChecked = 0;
  qint64 m_cacheVerificationRemaining = -1;
  qint64 m_cacheVerificationRemoved = 0;
  qint64 m_cacheVerificationChanged = 0;
  qint64 m_cacheVerificationUnresolved = 0;
  qint64 m_cacheVerificationElapsedMs = 0;
  QElapsedTimer m_cacheVerificationClock;
  QString m_cacheVerificationCurrentScope;
  QString m_cacheVerificationWaitReason;
  quint64 m_scanGeneration = 0;
  quint64 m_lastCommittedResultsGenerationRequested = 0;
  quint64 m_partialPersistenceScanGeneration = 0;
  quint64 m_partialPersistenceDataEpoch = 0;
  QString m_partialPersistenceOperationId;
  std::optional<PartialScanPersistenceResult> m_pendingPartialPersistenceResult;
  QFutureWatcher<ScanResult> m_scanWatcher;
  QFutureWatcher<TrashMoveResult> m_trashMoveWatcher;
  QFutureWatcher<TrashService::RecoveryResult> m_trashRecoveryWatcher;
  QFutureWatcher<BackgroundCleanupResult> m_backgroundCleanupWatcher;
  QFutureWatcher<ManualCacheVerificationRunOperationResult>
    m_manualCacheVerificationRunWatcher;
  QFutureWatcher<SelectedFilesLoadResult> m_selectedFilesLoadWatcher;
  QFutureWatcher<SelectedLocationIndexResult> m_selectedLocationIndexWatcher;
  QFutureWatcher<SelectedLocationPageResult> m_selectedLocationPageWatcher;
  QFutureWatcher<DuplicateGroupsLoadResult> m_duplicateGroupsLoadWatcher;
  QFutureWatcher<PartialResultsRefreshResult> m_partialResultsRefreshWatcher;
  bool m_partialResultsRefreshCompletionPending = false;
  quint64 m_partialResultsRefreshGeneration = 0;
  QFutureWatcher<ScopeCachePruneResult> m_excludedScopePruneWatcher;
  QFutureWatcher<BulkMarkResult> m_bulkMarkWatcher;
  QFutureWatcher<DirectoryIssuesLoadResult> m_directoryIssuesLoadWatcher;
  QFutureWatcher<DirectoryIssueCountLoadResult> m_directoryIssueCountWatcher;
  QFutureWatcher<DirectoryIssueExclusionPreviewResult>
    m_directoryIssueExclusionPreviewWatcher;
  QFutureWatcher<DirectoryIssueClearResult> m_directoryIssueClearWatcher;
  QFutureWatcher<DirectoryIssueRetryControllerResult> m_directoryIssueRetryWatcher;
  QFutureWatcher<CacheHealthSummaryLoadResult> m_cacheHealthSummaryWatcher;
  QFutureWatcher<ExcludedWorkRepairControllerResult> m_excludedWorkRepairWatcher;
  bool m_excludedWorkRepairCompletionPending = false;
  std::shared_ptr<std::atomic_bool> m_databaseInitCancelToken;
  std::shared_ptr<std::atomic_bool> m_sourceVolumeHealthCancelToken;
  std::shared_ptr<std::atomic_bool> m_backgroundCleanupCancelToken;
  std::shared_ptr<std::atomic_bool> m_trashMoveCancelToken;
  std::shared_ptr<std::atomic_bool> m_trashRecoveryCancelToken;
  std::shared_ptr<std::atomic_bool> m_excludedWorkRepairCancelToken;
  std::shared_ptr<std::atomic_bool> m_cacheHealthSummaryCancelToken;
  std::shared_ptr<std::atomic_bool> m_selectedFilesLoadCancelToken;
  std::shared_ptr<std::atomic_bool> m_selectedLocationIndexCancelToken;
  std::shared_ptr<std::atomic_bool> m_selectedLocationPageCancelToken;
  std::shared_ptr<std::atomic_bool> m_duplicateGroupsLoadCancelToken;
  std::shared_ptr<std::atomic_bool> m_partialResultsRefreshCancelToken;
  std::shared_ptr<std::atomic_bool> m_excludedScopePruneCancelToken;
  std::shared_ptr<std::atomic_bool> m_bulkMarkCancelToken;
  // Issue dialog reads are independent cancellable jobs.  They are read-only
  // and may be abandoned during controlled shutdown without changing the
  // durable issue archive.  Keeping one token per watcher prevents a stale
  // completion from being mistaken for a newly requested page/action.
  std::shared_ptr<std::atomic_bool> m_directoryIssuesLoadCancelToken;
  std::shared_ptr<std::atomic_bool> m_directoryIssueCountCancelToken;
  std::shared_ptr<std::atomic_bool> m_directoryIssueExclusionPreviewCancelToken;
  std::shared_ptr<std::atomic_bool> m_directoryIssueClearCancelToken;
  std::shared_ptr<std::atomic_bool> m_directoryIssueRetryCancelToken;
  QTimer m_duplicateReconciliationTimer;
  QFutureWatcher<DuplicateReconciliationResult> m_duplicateReconciliationWatcher;
  std::shared_ptr<std::atomic_bool> m_duplicateReconciliationCancelToken;
  QHash<QString, DuplicateReconciliationCursor> m_duplicateReconciliationCursors;
  QStringList m_visibleDuplicateGroupKeys;
  QStringList m_duplicateReconciliationQueue;
  QVector<ReconciledMark> m_pendingReconciledMarks;
  bool m_duplicateResultsVisible = false;
  bool m_duplicateReconciliationCompletionPending = false;
  bool m_applyingReconciledMark = false;
  quint64 m_duplicateReconciliationEpoch = 0;
  quint64 m_duplicateReconciliationGeneration = 0;
  QString m_activeDuplicateReconciliationGroupKey;
  bool m_activeDuplicateReconciliationForeground = false;
  QString m_groupVerificationStatus;
  QHash<QString, QString> m_groupVerificationErrors;
  QTimer m_backgroundMaintenanceIdleTimer;
  dedup::MaintenanceService::StorageMaintenanceContinuation m_idleStorageContinuation;
  quint64 m_idleStorageDataEpoch = 0;
  quint64 m_idleStorageScanGeneration = 0;
  QString m_idleStorageDatabasePath;
  bool m_idleStoragePending = true;
  qint64 m_idleStorageRetryAfterMs = 0;
  qint64 m_nextAutomaticVerificationMs = 0;
  // Keeps synthetic controller fixtures deterministic without weakening the
  // production default. Manual Verify remains available when disabled; only
  // automatic idle scheduling is suppressed.
  bool m_automaticBackgroundMaintenanceEnabledForTesting = true;
  QTimer m_backgroundCleanupProgressTimer;
  QString m_backgroundCleanupResumeAfterPathKey;
  bool m_backgroundCleanupPassActive = false;
  // Identifies the operation currently owned by m_backgroundCleanupWatcher.
  // The user's ManualFull request can be accepted while an older automatic
  // slice is still draining, so controller intent alone is not sufficient for
  // truthful progress text.
  bool m_backgroundCleanupActiveManualSlice = false;
  QString m_backgroundCleanupOperationId;
  bool m_backgroundCleanupActiveStorageOnly = false;
  qint64 m_backgroundCleanupPassCheckedPaths = 0;
  qint64 m_backgroundCleanupPassRemovedPaths = 0;
  std::atomic_bool m_backgroundCleanupProgressUpdateQueued = false;
  quint64 m_backgroundCleanupGeneration = 0;
  std::atomic_int m_backgroundCleanupLastCheckedPaths = 0;
  std::atomic_int m_backgroundCleanupLastRemovedPaths = 0;
  quint64 m_cacheHealthSummaryGeneration = 0;
  bool m_cacheHealthSummaryRefreshPending = false;
  bool m_cacheHealthSummaryLoaded = false;
  bool m_cacheHealthSummarySchemaAvailable = false;
  QString m_cacheHealthSummaryError;
  QVector<DatabaseManager::CacheValidationScopeSummary> m_cacheHealthSummaries;
  QVector<DatabaseManager::CacheValidationRunScopeRecord> m_cacheVerificationRunScopes;
  std::shared_ptr<ScanControl> m_scanControl;
  std::unique_ptr<dedup::ProgressMailbox<ScanProgress>> m_scanProgressMailbox;
  int m_duplicateGroupPageOffset = 0;
  bool m_duplicateGroupsCanLoadMore = false;
  bool m_duplicateGroupsCanLoadPrevious = false;
  bool m_duplicateGroupsLoadingMore = false;
  DuplicateGroupsLoadPhase m_duplicateGroupsLoadPhase = DuplicateGroupsLoadPhase::Idle;
  QString m_duplicateGroupsLoadStatus;
  bool m_cancelScanDiagnosticPublished = false;
  quint64 m_selectedFilesLoadGeneration = 0;
  quint64 m_selectedGroupSelectionRevision = 0;
  bool m_selectedGroupDetailsLoading = false;
  QString m_selectedGroupDetailsError;
  SelectedGroupLoadPhase m_selectedGroupLoadPhase = SelectedGroupLoadPhase::Idle;
  QString m_selectedGroupLoadStatus;
  bool m_selectedFilesWaitingForMaintenance = false;
  QString m_activeSelectedFilesLoadGroupKey;
  quint64 m_activeSelectedFilesLoadSelectionRevision = 0;
  bool m_selectedFilesLoadCompletionPending = false;
  SelectedFilesLoadRequest m_pendingSelectedFilesLoad;
  QQueue<SelectedLocationPageRequest> m_pendingSelectedLocationPages;
  QSet<QString> m_pendingLocationManifestRemovals;
  std::optional<dedup::DuplicateGroup> m_pendingSelectedLocationIndexGroup;
  quint64 m_pendingSelectedLocationIndexGeneration = 0;
  quint64 m_pendingSelectedLocationIndexDataEpoch = 0;
  bool m_preserveStatusForTrashSelectedFilesReload = false;
  void invalidateGroupsSummary();
  // Marks only these groups as changed so the next load patches the summary
  // instead of rebuilding it; falls back to invalidateGroupsSummary().
  void invalidateGroupsSummaryForGroups(const QStringList& groupKeys);
  // Applies accumulated idle patch keys with a page-preserving reload before the helper limit.
  void reloadGroupsForPendingSummaryPatches();
  // Deletes retired summaries; keeps each one that could not be removed for a later retry.
  void removeRetiredGroupsSummaries();
  QString m_groupsSummaryPath;
  QSet<QString> m_retiredGroupsSummaryPaths;
  bool m_retiredGroupsSummaryRemovalFailureLogged = false;
  // Names this cache's persisted summaries; empty until the database is initialized.
  QString m_groupsSummaryCacheTag;
  // Revision for which m_groupsSummaryPath was last known valid (0 = none),
  // and each group changed since then with the revision that changed it.
  quint64 m_groupsSummaryPatchBaseRevision = 0;
  QHash<QString, quint64> m_groupsSummaryPatchGroupRevisions;
  // Random per launch, so a previous launch's summary is never an in-session hit, only adoptable.
  quint64 m_groupsSummaryRevision =
    QRandomGenerator::system()->bounded(quint64{1} << 32, quint64{1} << 62);
  // Revision of the last full invalidation; older requests never become a patch base.
  quint64 m_groupsSummaryInvalidatedRevision = 0;
  // m_groupsSummaryRevision when reloadGroupsForPendingSummaryPatches() last issued a load.
  quint64 m_groupsSummaryPatchReloadRevision = 0;
  quint64 m_duplicateGroupsLoadGeneration = 0;
  bool m_duplicateGroupsLoadCompletionPending = false;
  DuplicateGroupsLoadRequest m_activeDuplicateGroupsLoadRequest;
  DuplicateGroupsLoadRequest m_pendingDuplicateGroupsLoad;
  DuplicateGroupsLoadCancellationMarker m_duplicateGroupsLoadCancellationMarker;
  QStringList m_pendingExcludedScopePruneScopes;
  quint64 m_bulkMarkGeneration = 0;
  quint64 m_dataEpoch = 1;
  QString m_activeTrashOperationId;
  QString m_activeScanOperationId;
  QElapsedTimer m_scanLifecycleTimer;
  DatabaseManager::DirectoryIssuePageRequest m_directoryIssuePageRequest;
  QVector<QPair<qint64, qint64>> m_directoryIssueCursorHistory;
  quint64 m_directoryIssueLoadGeneration = 0;
  quint64 m_directoryIssueExclusionPreviewGeneration = 0;
  bool m_directoryIssuesDialogOpen = false;
  bool m_directoryIssueDialogLoadPending = false;
  bool m_directoryIssueLoading = false;
  bool m_directoryIssueHasMore = false;
  bool m_directoryIssueClearInProgress = false;
  bool m_directoryIssueRetryInProgress = false;
  bool m_directoryIssueCountRefreshPending = false;
  quint64 m_directoryIssueCountGeneration = 0;
  quint64 m_directoryIssueCountProgressRevision = 0;
  qint64 m_directoryIssueSessionId = 0;
  qint64 m_excludedWorkRepairReadySessionId = 0;
  QByteArray m_excludedWorkRepairReadyDigest;
  QByteArray m_scanStartExpectedConfigurationDigest;
  // Startup performs the bounded directory-issue probe synchronously.  Keep its
  // readiness separate from excluded-work repair so a scan can dispatch
  // immediately after initialization while still forcing a fresh probe on
  // the next scan operation.
  qint64 m_directoryIssueRecoveryReadySessionId = 0;
  QString m_excludedWorkRepairError;
  qint64 m_directoryIssueActiveCount = 0;
  qint64 m_directoryIssueHistoryCount = 0;
  qint64 m_directoryIssueMatchingCount = 0;
  int m_directoryIssuePageStart = 0;
  qint64 m_directoryIssueNextLastSeenMs = 0;
  qint64 m_directoryIssueNextId = 0;
  QString m_directoryIssueError;
  QString m_directoryIssueRetryError;
  QString m_pendingDirectoryIssueExclusionPath;
  QString m_pendingDirectoryIssueExclusionAnchorScope;
  qint64 m_pendingDirectoryIssueExclusionId = 0;
  qint64 m_pendingDirectoryIssueExclusionImpact = 0;
  bool m_pendingDirectoryIssueExclusionLocatorOnly = false;
  bool m_directoryIssueExclusionPreviewLoading = false;
  QString m_directoryIssueExclusionPreviewError;
  QVector<DatabaseManager::ScopeLocatorExclusion> m_scopeLocatorExclusions;
};
