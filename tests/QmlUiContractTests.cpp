#include <QtCore/QAbstractListModel>
#include <QtCore/QCoreApplication>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QLocale>
#include <QtCore/QPointer>
#include <QtCore/QRegularExpression>
#include <QtCore/QSettings>
#include <QtCore/QScopeGuard>
#include <QtCore/QSize>
#include <QtCore/QStringList>
#include <QtCore/QTemporaryDir>
#include <QtCore/QUrl>
#include <QtCore/QVariantMap>
#include <QtGui/QAccessible>
#include <QtGui/QColor>
#include <QtGui/QGuiApplication>
#include <QtGui/QImage>
#include <QtGui/QPalette>
#include <QtGui/QStyleHints>
#include <QtQml/QQmlApplicationEngine>
#include <QtQml/QQmlContext>
#include <QtQml/QQmlError>
#include <QtQml/QQmlProperty>
#include <QtQuick/QQuickImageProvider>
#include <QtQuick/QQuickItem>
#include <QtQuick/QQuickWindow>
#include <QtQuickControls2/QQuickStyle>
#include <QtQml/QQmlComponent>
#include <QtTest/QTest>
#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <memory>

namespace {

QString capturedAccessibilityAnnouncement;
QStringList* capturedQtWarnings = nullptr;
QtMessageHandler previousQtMessageHandler = nullptr;

void captureAccessibilityAnnouncement(QAccessibleEvent* event)
{
  if (event != nullptr && event->type() == QAccessible::Announcement)
  {
    capturedAccessibilityAnnouncement =
      static_cast<QAccessibleAnnouncementEvent*>(event)->message();
  }
}

void captureQtWarningsHandler(
  const QtMsgType type,
  const QMessageLogContext& context,
  const QString& message)
{
  if (capturedQtWarnings != nullptr && (type == QtWarningMsg || type == QtCriticalMsg))
  {
    capturedQtWarnings->push_back(message);
  }
  if (previousQtMessageHandler != nullptr)
  {
    previousQtMessageHandler(type, context, message);
  }
}

class VariantListModel final : public QAbstractListModel
{
  Q_OBJECT

public:
  explicit VariantListModel(QObject* parent = nullptr) : QAbstractListModel(parent)
  {}

  int rowCount(const QModelIndex& parent = {}) const override
  {
    return parent.isValid() ? 0 : m_rows.size();
  }

  QVariant data(const QModelIndex& index, int role) const override
  {
    if (
      !index.isValid() || index.row() < 0 || index.row() >= m_rows.size()
      || role != Qt::DisplayRole)
    {
      return {};
    }
    return m_rows.at(index.row());
  }

  QHash<int, QByteArray> roleNames() const override
  {
    return {{Qt::DisplayRole, QByteArrayLiteral("modelData")}};
  }

  void setRows(QVariantList rows)
  {
    beginResetModel();
    m_rows = std::move(rows);
    endResetModel();
  }

  QVariantList rows() const { return m_rows; }

private:
  QVariantList m_rows;
};

class LocationBucketModel final : public QAbstractListModel
{
  Q_OBJECT

public:
  enum Role
  {
    LocationKeyRole = Qt::UserRole + 1,
    DisplayPathRole,
    TotalCountRole,
    MarkedCountRole,
    ExpandedRole,
    LoadingRole,
    ErrorRole,
    LoadedCountRole,
    HasMoreRole,
    FilePageModelRole,
  };

  explicit LocationBucketModel(QObject* parent = nullptr) : QAbstractListModel(parent)
  {}

  int rowCount(const QModelIndex& parent = {}) const override
  {
    return parent.isValid() ? 0 : m_rows.size();
  }

  QVariant data(const QModelIndex& index, const int role) const override
  {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_rows.size()) return {};
    const QVariantMap& row = m_rows.at(index.row());
    const QByteArray roleName = roleNames().value(role);
    return roleName.isEmpty() ? QVariant{} : row.value(QString::fromUtf8(roleName));
  }

  QHash<int, QByteArray> roleNames() const override
  {
    return {
      {LocationKeyRole, QByteArrayLiteral("locationKey")},
      {DisplayPathRole, QByteArrayLiteral("displayPath")},
      {TotalCountRole, QByteArrayLiteral("totalCount")},
      {MarkedCountRole, QByteArrayLiteral("markedCount")},
      {ExpandedRole, QByteArrayLiteral("expanded")},
      {LoadingRole, QByteArrayLiteral("loading")},
      {ErrorRole, QByteArrayLiteral("error")},
      {LoadedCountRole, QByteArrayLiteral("loadedCount")},
      {HasMoreRole, QByteArrayLiteral("hasMore")},
      {FilePageModelRole, QByteArrayLiteral("filePageModel")},
    };
  }

  void setRows(QVariantList rows)
  {
    beginResetModel();
    m_rows.clear();
    m_rows.reserve(rows.size());
    for (QVariant& row : rows) m_rows.push_back(std::move(row).toMap());
    endResetModel();
  }

  void setExpanded(const QString& locationKey, const bool expanded)
  {
    for (qsizetype index = 0; index < m_rows.size(); ++index)
    {
      QVariantMap& row = m_rows[index];
      if (row.value(QStringLiteral("locationKey")).toString() != locationKey) continue;
      if (row.value(QStringLiteral("expanded")).toBool() == expanded) return;
      row.insert(QStringLiteral("expanded"), expanded);
      const QModelIndex changed = this->index(int(index));
      emit dataChanged(changed, changed, {ExpandedRole});
      return;
    }
  }

  void setValue(
    const QString& locationKey,
    const QString& roleName,
    const QVariant& value,
    const int role)
  {
    for (qsizetype index = 0; index < m_rows.size(); ++index)
    {
      QVariantMap& row = m_rows[index];
      if (row.value(QStringLiteral("locationKey")).toString() != locationKey) continue;
      row.insert(roleName, value);
      const QModelIndex changed = this->index(int(index));
      emit dataChanged(changed, changed, {role});
      return;
    }
  }

private:
  QList<QVariantMap> m_rows;
};

class MockAppController final : public QObject
{
  Q_OBJECT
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
  Q_PROPERTY(int scanKind READ scanKind NOTIFY scanStateChanged)
  Q_PROPERTY(bool canRequestScanStart READ canRequestScanStart NOTIFY scanStartStateChanged)
  Q_PROPERTY(int scanStartPhase READ scanStartPhase NOTIFY scanStartStateChanged)
  Q_PROPERTY(QString scanStartBlockReason READ scanStartBlockReason NOTIFY scanStartStateChanged)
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
  Q_PROPERTY(qint64 changedFilesPending READ changedFilesPending NOTIFY scanFrontierProgressChanged)
  Q_PROPERTY(QVariantList scanScopeProgress READ scanScopeProgress NOTIFY scanFrontierProgressChanged)
  Q_PROPERTY(
    QVariantList scanVolumeProgress READ scanVolumeProgress NOTIFY scanFrontierProgressChanged)
  Q_PROPERTY(bool hasDeferredScanVolumes READ hasDeferredScanVolumes NOTIFY scanFrontierProgressChanged)
  Q_PROPERTY(QString deferredScanSummary READ deferredScanSummary NOTIFY scanFrontierProgressChanged)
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
  Q_PROPERTY(qint64 scanChecked READ scanChecked WRITE setScanChecked NOTIFY
               scanProgressCountsChanged)
  Q_PROPERTY(qint64 scanDisplayChecked READ scanDisplayChecked WRITE setScanDisplayChecked NOTIFY
               scanProgressCountsChanged)
  Q_PROPERTY(bool scanDisplayCheckedKnown READ scanDisplayCheckedKnown WRITE
               setScanDisplayCheckedKnown NOTIFY scanProgressCountsChanged)
  Q_PROPERTY(qint64 scanProvisionalCheckedCount READ scanProvisionalCheckedCount WRITE
               setScanProvisionalCheckedCount NOTIFY scanProgressCountsChanged)
  Q_PROPERTY(int scanTotal READ scanTotal NOTIFY scanProgressCountsChanged)
  Q_PROPERTY(
    qint64 scanDiscoveredCandidates READ scanDiscoveredCandidates WRITE setScanDiscoveredCandidates
      NOTIFY scanProgressCountsChanged)
  Q_PROPERTY(
    qint64 scanPlannedTotal READ scanPlannedTotal WRITE setScanPlannedTotal
      NOTIFY scanProgressCountsChanged)
  Q_PROPERTY(
    bool scanPlannedTotalFinal READ scanPlannedTotalFinal WRITE setScanPlannedTotalFinal
      NOTIFY scanProgressCountsChanged)
  Q_PROPERTY(
    bool scanPlannedTotalProvisional READ scanPlannedTotalProvisional
      WRITE setScanPlannedTotalProvisional NOTIFY scanProgressCountsChanged)
  Q_PROPERTY(
    qint64 scanRemainingKnown READ scanRemainingKnown WRITE setScanRemainingKnown
      NOTIFY scanProgressCountsChanged)
  Q_PROPERTY(
    qint64 scanElapsedMs READ scanElapsedMs WRITE setScanElapsedMs
      NOTIFY scanProgressCountsChanged)
  Q_PROPERTY(bool scanDiscoveryRecentlyMoved READ scanDiscoveryRecentlyMoved WRITE
               setScanDiscoveryRecentlyMoved NOTIFY scanTelemetryChanged)
  Q_PROPERTY(
    qint64 scanEstimatedRemainingMs READ scanEstimatedRemainingMs WRITE setScanEstimatedRemainingMs
      NOTIFY scanProgressCountsChanged)
  Q_PROPERTY(
    bool scanEtaStable READ scanEtaStable WRITE setScanEtaStable
      NOTIFY scanProgressCountsChanged)
  Q_PROPERTY(qint64 scanValidatedCandidates READ scanValidatedCandidates NOTIFY scanTelemetryChanged)
  Q_PROPERTY(qint64 scanReusedHashes READ scanReusedHashes NOTIFY scanTelemetryChanged)
  Q_PROPERTY(qint64 scanContentHashedFiles READ scanContentHashedFiles NOTIFY scanTelemetryChanged)
  Q_PROPERTY(qint64 scanContentHashedBytes READ scanContentHashedBytes NOTIFY scanTelemetryChanged)
  Q_PROPERTY(int scanActiveValidationWorkers READ scanActiveValidationWorkers NOTIFY
               scanTelemetryChanged)
  Q_PROPERTY(QVariantMap scanMetadataUtilization READ scanMetadataUtilization NOTIFY scanTelemetryChanged)
  Q_PROPERTY(
    double scanValidationFilesPerSecond READ scanValidationFilesPerSecond NOTIFY
      scanTelemetryChanged)
  Q_PROPERTY(double scanHashMiBPerSecond READ scanHashMiBPerSecond NOTIFY scanTelemetryChanged)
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
  Q_PROPERTY(double scanRollingCommitOverlapPercent READ scanRollingCommitOverlapPercent NOTIFY
               scanTelemetryChanged)
  Q_PROPERTY(quint64 scanRollingLastCompletedHeadSlotSequence
               READ scanRollingLastCompletedHeadSlotSequence NOTIFY scanTelemetryChanged)
  Q_PROPERTY(qint64 scanRollingValidatorIdleMs READ scanRollingValidatorIdleMs NOTIFY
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
  Q_PROPERTY(qint64 scanStageRowsCommitted READ scanStageRowsCommitted NOTIFY scanTelemetryChanged)
  Q_PROPERTY(int scanRollingHeadSlotStateCode READ scanRollingHeadSlotStateCode NOTIFY
               scanTelemetryChanged)
  Q_PROPERTY(int scanRollingPreparedSlotStateCode READ scanRollingPreparedSlotStateCode NOTIFY
               scanTelemetryChanged)
  Q_PROPERTY(int scanWaitReason READ scanWaitReason NOTIFY scanTelemetryChanged)
  Q_PROPERTY(QString scanWaitDetail READ scanWaitDetail NOTIFY scanTelemetryChanged)
  Q_PROPERTY(QString scanTerminalWaitDetail READ scanTerminalWaitDetail NOTIFY scanTelemetryChanged)
  Q_PROPERTY(int scanTerminationReason READ scanTerminationReason NOTIFY scanTerminationChanged)
  Q_PROPERTY(int scanCancellationStep READ scanCancellationStep NOTIFY scanTelemetryChanged)
  Q_PROPERTY(quint64 scanTelemetryRevision READ scanTelemetryRevision NOTIFY scanTelemetryChanged)
  Q_PROPERTY(qint64 scanProgressSecondsSinceUpdate READ scanProgressSecondsSinceUpdate NOTIFY
               scanPlateauDiagnosticsChanged)
  Q_PROPERTY(QString scanPlateauReason READ scanPlateauReason NOTIFY scanPlateauDiagnosticsChanged)
  Q_PROPERTY(QString statusMessage READ statusMessage NOTIFY statusMessageChanged)
  Q_PROPERTY(
    bool showingPreviousResults READ showingPreviousResults NOTIFY showingPreviousResultsChanged)
  Q_PROPERTY(
    bool partialResultsAvailable READ partialResultsAvailable NOTIFY partialResultsAvailableChanged)
  Q_PROPERTY(bool canEditTrashMarks READ canEditTrashMarks NOTIFY canEditTrashMarksChanged)
  Q_PROPERTY(
    QString trashActionBlockReason READ trashActionBlockReason NOTIFY canMoveMarkedToTrashChanged)
  Q_PROPERTY(
    qint64 unresolvedTrashHistoryCount READ unresolvedTrashHistoryCount NOTIFY
      trashRecoveryStateChanged)
  Q_PROPERTY(
    bool canAcknowledgeUnresolvedTrashHistory READ canAcknowledgeUnresolvedTrashHistory NOTIFY
      trashRecoveryStateChanged)
  Q_PROPERTY(
    bool trashHistoryAcknowledgementInProgress READ trashHistoryAcknowledgementInProgress NOTIFY
      trashRecoveryStateChanged)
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
    int duplicateGroupsLoadPhase READ duplicateGroupsLoadPhase NOTIFY
      duplicateGroupsLoadStateChanged)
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
    int selectedGroupLoadPhase READ selectedGroupLoadPhase NOTIFY selectedGroupDetailsStateChanged)
  Q_PROPERTY(
    bool selectedGroupLoadInProgress READ selectedGroupLoadInProgress NOTIFY
      selectedGroupDetailsStateChanged)
  Q_PROPERTY(
    QString selectedGroupLoadStatus READ selectedGroupLoadStatus NOTIFY
      selectedGroupDetailsStateChanged)
  Q_PROPERTY(
    bool bulkMarkInProgress READ bulkMarkInProgress NOTIFY bulkMarkStateChanged)
  Q_PROPERTY(
    QString bulkMarkPendingGroupKey READ bulkMarkPendingGroupKey NOTIFY bulkMarkStateChanged)
  Q_PROPERTY(bool scanPaused READ scanPaused NOTIFY scanPausedChanged)
  Q_PROPERTY(int scanPauseState READ scanPauseState NOTIFY scanPauseStateChanged)
  Q_PROPERTY(bool canResumePausedScan READ canResumePausedScan NOTIFY scanPauseStateChanged)
  Q_PROPERTY(
    QString resumePausedScanBlockReason READ resumePausedScanBlockReason NOTIFY
      scanPauseStateChanged)
  Q_PROPERTY(int markedForTrashCount READ markedForTrashCount NOTIFY markedForTrashCountChanged)
  Q_PROPERTY(bool groupVerificationInProgress READ groupVerificationInProgress NOTIFY groupVerificationStateChanged)
  Q_PROPERTY(QString groupVerificationStatus READ groupVerificationStatus NOTIFY groupVerificationStateChanged)
  Q_PROPERTY(
    qint64 markedForTrashBytes READ markedForTrashBytes NOTIFY markedForTrashCountChanged)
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
    bool backgroundCleanupInProgress READ backgroundCleanupInProgress NOTIFY
      backgroundCleanupInProgressChanged)
  Q_PROPERTY(QVariantList cacheHealthScopeRows READ cacheHealthScopeRows NOTIFY cacheHealthChanged)
  Q_PROPERTY(qint64 cacheHealthConfirmedStaleCount READ cacheHealthConfirmedStaleCount NOTIFY cacheHealthChanged)
  Q_PROPERTY(qint64 cacheHealthChangedCount READ cacheHealthChangedCount NOTIFY cacheHealthChanged)
  Q_PROPERTY(qint64 cacheHealthUnavailableCount READ cacheHealthUnavailableCount NOTIFY cacheHealthChanged)
  Q_PROPERTY(qint64 cacheHealthUnresolvedCount READ cacheHealthUnresolvedCount NOTIFY cacheHealthChanged)
  Q_PROPERTY(bool cacheHealthVerificationInProgress READ cacheHealthVerificationInProgress NOTIFY cacheHealthChanged)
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
  Q_PROPERTY(QString cacheVerificationRunId READ cacheVerificationRunId NOTIFY cacheHealthChanged)
  Q_PROPERTY(int cacheVerificationMode READ cacheVerificationMode NOTIFY cacheHealthChanged)
  Q_PROPERTY(int cacheVerificationState READ cacheVerificationState NOTIFY cacheHealthChanged)
  Q_PROPERTY(int cacheVerificationOrder READ cacheVerificationOrder WRITE setCacheVerificationOrder NOTIFY cacheHealthChanged)
  Q_PROPERTY(bool cacheVerificationPrioritizeOldest READ cacheVerificationPrioritizeOldest WRITE setCacheVerificationPrioritizeOldest NOTIFY cacheHealthChanged)
  Q_PROPERTY(bool recycleCompletionSoundEnabled READ recycleCompletionSoundEnabled WRITE setRecycleCompletionSoundEnabled NOTIFY recycleCompletionSoundEnabledChanged)
  Q_PROPERTY(QString themeMode READ themeMode WRITE setThemeMode NOTIFY themeModeChanged)
  Q_PROPERTY(bool hashDuringDiscoveryEnabled READ hashDuringDiscoveryEnabled WRITE setHashDuringDiscoveryEnabled NOTIFY hashDuringDiscoveryEnabledChanged)
  Q_PROPERTY(qint64 cacheVerificationTotal READ cacheVerificationTotal NOTIFY cacheHealthChanged)
  Q_PROPERTY(qint64 cacheVerificationChecked READ cacheVerificationChecked NOTIFY cacheHealthChanged)
  Q_PROPERTY(qint64 cacheVerificationRemaining READ cacheVerificationRemaining NOTIFY cacheHealthChanged)
  Q_PROPERTY(qint64 cacheVerificationRemoved READ cacheVerificationRemoved NOTIFY cacheHealthChanged)
  Q_PROPERTY(qint64 cacheVerificationChanged READ cacheVerificationChangedCount NOTIFY cacheHealthChanged)
  Q_PROPERTY(qint64 cacheVerificationUnresolved READ cacheVerificationUnresolved NOTIFY cacheHealthChanged)
  Q_PROPERTY(qint64 cacheVerificationElapsedMs READ cacheVerificationElapsedMs NOTIFY cacheHealthChanged)
  Q_PROPERTY(QString cacheVerificationCurrentScope READ cacheVerificationCurrentScope NOTIFY cacheHealthChanged)
  Q_PROPERTY(QString cacheVerificationWaitReason READ cacheVerificationWaitReason NOTIFY cacheHealthChanged)
  Q_PROPERTY(bool cacheVerificationSavedRunCompatible READ cacheVerificationSavedRunCompatible NOTIFY cacheHealthChanged)
  Q_PROPERTY(bool cacheVerificationCanStart READ cacheVerificationCanStart NOTIFY cacheHealthChanged)
  Q_PROPERTY(bool cacheVerificationCanPause READ cacheVerificationCanPause NOTIFY cacheHealthChanged)
  Q_PROPERTY(bool cacheVerificationCanResume READ cacheVerificationCanResume NOTIFY cacheHealthChanged)
  Q_PROPERTY(bool cacheVerificationCanCancel READ cacheVerificationCanCancel NOTIFY cacheHealthChanged)
  Q_PROPERTY(bool cacheVerificationCanRestart READ cacheVerificationCanRestart NOTIFY cacheHealthChanged)
  Q_PROPERTY(qint64 directoryIssueActiveCount READ directoryIssueActiveCount NOTIFY directoryIssuesChanged)
  Q_PROPERTY(qint64 directoryIssueHistoryCount READ directoryIssueHistoryCount NOTIFY directoryIssuesChanged)
  Q_PROPERTY(qint64 directoryIssueMatchingCount READ directoryIssueMatchingCount NOTIFY directoryIssuesChanged)
  Q_PROPERTY(int directoryIssuePageStart READ directoryIssuePageStart NOTIFY directoryIssuesChanged)
  Q_PROPERTY(int directoryIssuePageEnd READ directoryIssuePageEnd NOTIFY directoryIssuesChanged)
  Q_PROPERTY(bool directoryIssueCanLoadPrevious READ directoryIssueCanLoadPrevious NOTIFY directoryIssuesChanged)
  Q_PROPERTY(bool directoryIssueCanLoadNext READ directoryIssueCanLoadNext NOTIFY directoryIssuesChanged)
  Q_PROPERTY(bool directoryIssueLoading READ directoryIssueLoading NOTIFY directoryIssuesChanged)
  Q_PROPERTY(QString directoryIssueError READ directoryIssueError NOTIFY directoryIssuesChanged)
  Q_PROPERTY(QAbstractItemModel* directoryIssueModel READ directoryIssueModel CONSTANT)
  Q_PROPERTY(bool directoryIssueActionsAllowed READ directoryIssueActionsAllowed NOTIFY directoryIssueActionsAllowedChanged)
  Q_PROPERTY(bool directoryIssueRetryInProgress READ directoryIssueRetryInProgress NOTIFY directoryIssuesChanged)
  Q_PROPERTY(QString directoryIssueRetryError READ directoryIssueRetryError NOTIFY directoryIssuesChanged)
  Q_PROPERTY(QString pendingDirectoryIssueExclusionPath READ pendingDirectoryIssueExclusionPath NOTIFY directoryIssueExclusionPreviewChanged)
  Q_PROPERTY(qint64 pendingDirectoryIssueExclusionImpact READ pendingDirectoryIssueExclusionImpact NOTIFY directoryIssueExclusionPreviewChanged)
  Q_PROPERTY(bool directoryIssueExclusionPreviewLoading READ directoryIssueExclusionPreviewLoading NOTIFY directoryIssueExclusionPreviewChanged)
  Q_PROPERTY(QString directoryIssueExclusionPreviewError READ directoryIssueExclusionPreviewError NOTIFY directoryIssueExclusionPreviewChanged)
  Q_PROPERTY(QString databasePath READ databasePath NOTIFY databaseStorageStateChanged)
  Q_PROPERTY(QString databaseDirectory READ databaseDirectory NOTIFY databaseStorageStateChanged)
  Q_PROPERTY(bool databaseLocationIsDefault READ databaseLocationIsDefault NOTIFY databaseStorageStateChanged)
  Q_PROPERTY(qint64 databaseFootprintBytes READ databaseFootprintBytes NOTIFY databaseStorageStateChanged)
  Q_PROPERTY(QString profileStatePath READ profileStatePath NOTIFY profileStateChanged)
  Q_PROPERTY(QString profileStateDirectory READ profileStateDirectory NOTIFY profileStateChanged)
  Q_PROPERTY(qint64 profileStateFootprintBytes READ profileStateFootprintBytes NOTIFY profileStateChanged)
  Q_PROPERTY(bool profileStateReady READ profileStateReady NOTIFY profileStateChanged)
  Q_PROPERTY(QString profileStateError READ profileStateError NOTIFY profileStateChanged)
  Q_PROPERTY(qint64 databaseWalBytes READ databaseWalBytes NOTIFY databaseStorageStateChanged)
  Q_PROPERTY(QString databaseWalCheckpointStatus READ databaseWalCheckpointStatus NOTIFY databaseStorageStateChanged)
  Q_PROPERTY(QString databaseFilesystem READ databaseFilesystem NOTIFY databaseStorageStateChanged)
  Q_PROPERTY(qint64 databaseFreeBytes READ databaseFreeBytes NOTIFY databaseStorageStateChanged)
  Q_PROPERTY(bool databaseFreeBytesValid READ databaseFreeBytesValid NOTIFY databaseStorageStateChanged)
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
      databaseStorageStateChanged)
  Q_PROPERTY(
    QString inactiveDatabaseBackupPath READ inactiveDatabaseBackupPath NOTIFY
      databaseStorageStateChanged)
  Q_PROPERTY(
    QString databaseStorageNotice READ databaseStorageNotice NOTIFY databaseStorageNoticeChanged)
  Q_PROPERTY(bool databaseLocationAvailable READ databaseLocationAvailable NOTIFY databaseStorageStateChanged)
  Q_PROPERTY(bool databaseStorageOperationInProgress READ databaseStorageOperationInProgress NOTIFY databaseStorageStateChanged)
  Q_PROPERTY(int databaseStoragePhase READ databaseStoragePhase NOTIFY databaseStorageStateChanged)
  Q_PROPERTY(QString databaseStorageStage READ databaseStorageStage NOTIFY databaseStorageStateChanged)
  Q_PROPERTY(double databaseStorageProgress READ databaseStorageProgress NOTIFY databaseStorageStateChanged)
  Q_PROPERTY(QString databaseStorageError READ databaseStorageError NOTIFY databaseStorageStateChanged)
  Q_PROPERTY(bool databaseStorageCancellable READ databaseStorageCancellable NOTIFY databaseStorageStateChanged)
  Q_PROPERTY(bool canChangeDatabaseLocation READ canChangeDatabaseLocation NOTIFY databaseStorageStateChanged)
  Q_PROPERTY(QString databaseLocationBlockReason READ databaseLocationBlockReason NOTIFY databaseStorageStateChanged)
  Q_PROPERTY(bool storageDiagnosticsLoading READ storageDiagnosticsLoading NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(bool canRefreshStorageDiagnostics READ canRefreshStorageDiagnostics NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(bool storageDiagnosticsAvailable READ storageDiagnosticsAvailable NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(bool storageSummaryComplete READ storageSummaryComplete NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(bool storageDetailsRequested READ storageDetailsRequested NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(bool storageDetailsComplete READ storageDetailsComplete NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageMeasuredAtMs READ storageMeasuredAtMs NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(QString storageCleanupSummary READ storageCleanupSummary NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(QString storageCleanupDetail READ storageCleanupDetail NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(QVariantMap storageRetention READ storageRetention NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(QString storageDiagnosticsUnavailableReason READ storageDiagnosticsUnavailableReason NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageMainBytes READ storageMainBytes NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageWalBytes READ storageWalBytes NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageShmBytes READ storageShmBytes NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageJournalBytes READ storageJournalBytes NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storagePageSize READ storagePageSize NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storagePageCount READ storagePageCount NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageFreelistPages READ storageFreelistPages NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageAllocatedBytes READ storageAllocatedBytes NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageReclaimableBytes READ storageReclaimableBytes NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageDiscoverySessions READ storageDiscoverySessions NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageResumableSessions READ storageResumableSessions NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageRetiredSessions READ storageRetiredSessions NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageDiscoverySpoolRows READ storageDiscoverySpoolRows NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageDiscoveryFileRows READ storageDiscoveryFileRows NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageDiscoveryDirectoryRows READ storageDiscoveryDirectoryRows NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageValidationStateRows READ storageValidationStateRows NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(qint64 storageCanonicalFileRows READ storageCanonicalFileRows NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(QVariantList storageLargestObjects READ storageLargestObjects NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(QString storageObjectBreakdownError READ storageObjectBreakdownError NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(QString storageDiagnosticsError READ storageDiagnosticsError NOTIFY storageDiagnosticsChanged)
  Q_PROPERTY(bool storageMaintenanceInProgress READ storageMaintenanceInProgress NOTIFY storageMaintenanceChanged)
  Q_PROPERTY(bool canCancelStorageOptimization READ canCancelStorageOptimization NOTIFY storageMaintenanceChanged)
  Q_PROPERTY(qint64 storageMaintenanceRowsRemoved READ storageMaintenanceRowsRemoved NOTIFY storageMaintenanceChanged)
  Q_PROPERTY(qint64 storageMaintenanceSessionsCleared READ storageMaintenanceSessionsCleared NOTIFY storageMaintenanceChanged)
  Q_PROPERTY(qint64 storageMaintenanceReclaimedBytes READ storageMaintenanceReclaimedBytes NOTIFY storageMaintenanceChanged)
  Q_PROPERTY(QString storageMaintenanceStage READ storageMaintenanceStage NOTIFY storageMaintenanceChanged)
  Q_PROPERTY(QString storageMaintenanceError READ storageMaintenanceError NOTIFY storageMaintenanceChanged)
  Q_PROPERTY(QString storageLastMaintenanceOutcome READ storageLastMaintenanceOutcome NOTIFY storageMaintenanceChanged)
  Q_PROPERTY(bool canResetScanCache READ canResetScanCache NOTIFY storageMaintenanceChanged)
  Q_PROPERTY(QString resetScanCacheBlockReason READ resetScanCacheBlockReason NOTIFY storageMaintenanceChanged)
  Q_PROPERTY(bool canOptimizeStorage READ canOptimizeStorage NOTIFY storageMaintenanceChanged)
  Q_PROPERTY(QString optimizeStorageBlockReason READ optimizeStorageBlockReason NOTIFY storageMaintenanceChanged)
  Q_PROPERTY(QString candidateDatabasePath READ candidateDatabasePath NOTIFY databaseCandidateChanged)
  Q_PROPERTY(bool candidateDatabaseExists READ candidateDatabaseExists NOTIFY databaseCandidateChanged)
  Q_PROPERTY(bool candidateDatabaseValid READ candidateDatabaseValid NOTIFY databaseCandidateChanged)
  Q_PROPERTY(QString candidateDatabaseWarning READ candidateDatabaseWarning NOTIFY databaseCandidateChanged)
  Q_PROPERTY(qint64 candidateDatabaseRequiredBytes READ candidateDatabaseRequiredBytes NOTIFY databaseCandidateChanged)
  Q_PROPERTY(bool candidateDatabaseMigrationAllowed READ candidateDatabaseMigrationAllowed NOTIFY databaseCandidateChanged)
  Q_PROPERTY(bool candidateDatabaseFreshAllowed READ candidateDatabaseFreshAllowed NOTIFY databaseCandidateChanged)
  Q_PROPERTY(qint64 candidateDatabaseMigrationRequiredBytes READ candidateDatabaseMigrationRequiredBytes NOTIFY databaseCandidateChanged)
  Q_PROPERTY(qint64 candidateDatabaseFreshRequiredBytes READ candidateDatabaseFreshRequiredBytes NOTIFY databaseCandidateChanged)

public:
  explicit MockAppController(QObject* parent = nullptr)
    : QObject(parent), m_duplicateGroups(this), m_selectedFiles(this), m_directoryIssues(this)
  {}

  QStringList scopes() const
  {
    return m_scopes;
  }
  QStringList excludedScopes() const
  {
    return m_excludedScopes;
  }
  QStringList enabledScopes() const
  {
    return m_enabledScopes;
  }
  QStringList enabledExcludedScopes() const
  {
    return m_enabledExcludedScopes;
  }
  QStringList quarantinedScopes() const
  {
    return m_quarantinedScopes;
  }
  QVariantMap scopeStorageInfo() const
  {
    return m_scopeStorageInfo;
  }
  bool scanning() const
  {
    return m_scanning;
  }
  bool databaseInitializing() const
  {
    return m_databaseInitializing;
  }
  bool closeGuardRequired() const { return !m_closeGuardReasons.isEmpty(); }
  QStringList closeGuardReasons() const { return m_closeGuardReasons; }
  int shutdownPhase() const { return m_shutdownPhase; }
  QString shutdownStatus() const { return m_shutdownStatus; }
  bool shutdownReady() const { return m_shutdownPhase == 3; }
  int shutdownWaitOwner() const { return m_shutdownWaitOwner; }
  QString shutdownWaitOwnerLabel() const { return m_shutdownWaitOwnerLabel; }
  QStringList shutdownBlockerDetails() const { return m_shutdownBlockerDetails; }
  qint64 shutdownElapsedMs() const { return m_shutdownElapsedMs; }
  bool shutdownCancelAvailable() const { return m_shutdownCancelAvailable; }
  bool shutdownForceExitAvailable() const { return m_shutdownForceExitAvailable; }
  QString databasePath() const
  {
    return m_databasePath;
  }
  QString databaseDirectory() const
  {
    return m_databaseDirectory;
  }
  bool databaseLocationIsDefault() const { return m_databaseLocationIsDefault; }
  qint64 databaseFootprintBytes() const
  {
    return m_databaseFootprintBytes;
  }
  QString profileStatePath() const { return m_profileStatePath; }
  QString profileStateDirectory() const { return m_profileStateDirectory; }
  qint64 profileStateFootprintBytes() const { return m_profileStateFootprintBytes; }
  bool profileStateReady() const { return m_profileStateReady; }
  QString profileStateError() const { return m_profileStateError; }
  qint64 databaseWalBytes() const { return m_databaseWalBytes; }
  QString databaseWalCheckpointStatus() const { return m_databaseWalCheckpointStatus; }
  QString databaseFilesystem() const
  {
    return m_databaseFilesystem;
  }
  qint64 databaseFreeBytes() const
  {
    return m_databaseFreeBytes;
  }
  bool databaseFreeBytesValid() const
  {
    return m_databaseFreeBytesValid;
  }
  qint64 minimumFreeDiskSpaceBytes() const
  {
    return m_minimumFreeDiskSpaceBytes;
  }
  double minimumFreeDiskSpaceGiB() const
  {
    constexpr double kBytesPerGiB = 1024.0 * 1024.0 * 1024.0;
    return static_cast<double>(m_minimumFreeDiskSpaceBytes) / kBytesPerGiB;
  }
  double minimumFreeDiskSpaceMinGiB() const
  {
    return 0.5;
  }
  double minimumFreeDiskSpaceMaxGiB() const
  {
    return 1000.0;
  }
  double minimumFreeDiskSpaceSliderMinGiB() const
  {
    return 1.0;
  }
  double minimumFreeDiskSpaceSliderMaxGiB() const
  {
    return 50.0;
  }
  bool databaseFreeSpaceBelowMinimum() const
  {
    return m_databaseFreeBytesValid && m_databaseFreeBytes < m_minimumFreeDiskSpaceBytes;
  }
  QString lowFreeDiskSpaceBlockReason() const
  {
    if (!databaseFreeSpaceBelowMinimum())
      return {};
    return QStringLiteral(
             "Not enough free disk space on the database drive (%1 free; at least %2 required). "
             "Free up space or lower the limit in Settings.")
      .arg(formatBytesForUi(m_databaseFreeBytes), formatBytesForUi(m_minimumFreeDiskSpaceBytes));
  }
  void setMinimumFreeDiskSpaceGiB(const double gib)
  {
    if (!std::isfinite(gib))
      return;
    constexpr qint64 kBytesPerMiB = 1024LL * 1024LL;
    constexpr qint64 kMinBytes = 512LL * kBytesPerMiB;
    constexpr qint64 kMaxBytes = 1000LL * 1024LL * kBytesPerMiB;
    const double bounded = std::clamp(gib, 0.5, 1000.0);
    const qint64 mebibytes = static_cast<qint64>(std::llround(bounded * 1024.0));
    const qint64 bytes = std::clamp(mebibytes * kBytesPerMiB, kMinBytes, kMaxBytes);
    if (bytes == m_minimumFreeDiskSpaceBytes)
      return;
    m_minimumFreeDiskSpaceBytes = bytes;
    emit minimumFreeDiskSpaceChanged();
    emit databaseStorageStateChanged();
    emit scanStartStateChanged();
    emit scanPauseStateChanged();
    emit storageMaintenanceChanged();
  }
  QString inactiveDatabaseBackupPath() const
  {
    return m_inactiveDatabaseBackupPath;
  }
  QString databaseStorageNotice() const
  {
    return m_databaseStorageNotice;
  }
  bool databaseLocationAvailable() const
  {
    return !m_databasePath.isEmpty();
  }
  bool databaseStorageOperationInProgress() const
  {
    return m_databaseStorageOperationInProgress;
  }
  int databaseStoragePhase() const
  {
    return m_databaseStoragePhase;
  }
  QString databaseStorageStage() const
  {
    return m_databaseStorageStage;
  }
  double databaseStorageProgress() const
  {
    return m_databaseStorageProgress;
  }
  QString databaseStorageError() const
  {
    return m_databaseStorageError;
  }
  bool databaseStorageCancellable() const
  {
    return m_databaseStorageCancellable;
  }
  bool canChangeDatabaseLocation() const
  {
    return m_canChangeDatabaseLocation;
  }
  QString databaseLocationBlockReason() const
  {
    return m_databaseLocationBlockReason;
  }
  bool storageDiagnosticsLoading() const { return m_storageDiagnosticsLoading; }
  bool canRefreshStorageDiagnostics() const
  {
    return !m_storageDiagnosticsLoading && !m_scanning
           && !(m_scanStartPhase >= 1 && m_scanStartPhase <= 5);
  }
  bool storageDiagnosticsAvailable() const { return m_storageDiagnosticsAvailable; }
  bool storageSummaryComplete() const { return m_storageDiagnosticsAvailable; }
  bool storageDetailsRequested() const { return m_storageDiagnosticsRefreshRequests > 0; }
  bool storageDetailsComplete() const { return storageDetailsRequested() && m_storageDiagnosticsAvailable; }
  qint64 storageMeasuredAtMs() const { return m_storageMeasuredAtMs; }
  QString storageCleanupSummary() const { return QStringLiteral("Retaining recovery data"); }
  QString storageCleanupDetail() const { return QStringLiteral("Old scan data is retained for unresolved Scan Issues."); }
  QVariantMap storageRetention() const { return m_storageRetention; }
  QString storageDiagnosticsUnavailableReason() const { return m_storageDiagnosticsUnavailableReason; }
  qint64 storageMainBytes() const { return m_storageMainBytes; }
  qint64 storageWalBytes() const { return m_storageWalBytes; }
  qint64 storageShmBytes() const { return m_storageShmBytes; }
  qint64 storageJournalBytes() const { return m_storageJournalBytes; }
  qint64 storagePageSize() const { return m_storagePageSize; }
  qint64 storagePageCount() const { return m_storagePageCount; }
  qint64 storageFreelistPages() const { return m_storageFreelistPages; }
  qint64 storageAllocatedBytes() const { return m_storageAllocatedBytes; }
  qint64 storageReclaimableBytes() const { return m_storageReclaimableBytes; }
  qint64 storageDiscoverySessions() const { return m_storageDiscoverySessions; }
  qint64 storageResumableSessions() const { return m_storageResumableSessions; }
  qint64 storageRetiredSessions() const { return m_storageRetiredSessions; }
  qint64 storageDiscoverySpoolRows() const { return m_storageDiscoverySpoolRows; }
  qint64 storageDiscoveryFileRows() const { return m_storageDiscoveryFileRows; }
  qint64 storageDiscoveryDirectoryRows() const { return m_storageDiscoveryDirectoryRows; }
  qint64 storageValidationStateRows() const { return m_storageValidationStateRows; }
  qint64 storageCanonicalFileRows() const { return m_storageCanonicalFileRows; }
  QVariantList storageLargestObjects() const { return m_storageLargestObjects; }
  QString storageObjectBreakdownError() const { return m_storageObjectBreakdownError; }
  QString storageDiagnosticsError() const { return m_storageDiagnosticsError; }
  bool storageMaintenanceInProgress() const { return m_storageMaintenanceInProgress; }
  bool canCancelStorageOptimization() const { return m_canCancelStorageOptimization; }
  qint64 storageMaintenanceRowsRemoved() const { return m_storageMaintenanceRowsRemoved; }
  qint64 storageMaintenanceSessionsCleared() const { return m_storageMaintenanceSessionsCleared; }
  qint64 storageMaintenanceReclaimedBytes() const { return m_storageMaintenanceReclaimedBytes; }
  QString storageMaintenanceStage() const { return m_storageMaintenanceStage; }
  QString storageMaintenanceError() const { return m_storageMaintenanceError; }
  QString storageLastMaintenanceOutcome() const { return m_storageLastMaintenanceOutcome; }
  bool canResetScanCache() const { return m_canResetScanCache; }
  QString resetScanCacheBlockReason() const { return m_resetScanCacheBlockReason; }
  bool canOptimizeStorage() const { return m_canOptimizeStorage; }
  QString optimizeStorageBlockReason() const { return m_optimizeStorageBlockReason; }
  QString candidateDatabasePath() const
  {
    return m_candidateDatabasePath;
  }
  bool candidateDatabaseExists() const
  {
    return m_candidateDatabaseExists;
  }
  bool candidateDatabaseValid() const
  {
    return m_candidateDatabaseValid;
  }
  QString candidateDatabaseWarning() const
  {
    return m_candidateDatabaseWarning;
  }
  qint64 candidateDatabaseRequiredBytes() const
  {
    return m_candidateDatabaseRequiredBytes;
  }
  bool candidateDatabaseMigrationAllowed() const
  {
    return m_candidateDatabaseMigrationAllowed;
  }
  bool candidateDatabaseFreshAllowed() const
  {
    return m_candidateDatabaseFreshAllowed;
  }
  qint64 candidateDatabaseMigrationRequiredBytes() const
  {
    return m_candidateDatabaseMigrationRequiredBytes;
  }
  qint64 candidateDatabaseFreshRequiredBytes() const
  {
    return m_candidateDatabaseFreshRequiredBytes;
  }
  int scanPhase() const
  {
    return m_scanPhase;
  }
  int scanKind() const
  {
    return m_scanKind;
  }
  bool canRequestScanStart() const
  {
    return m_canRequestScanStart && !m_scanning && m_scanPhase == 0
           && !m_scanIndexResetRequired && !m_scanIndexResetInProgress
           && !m_scanCacheResetReviewRequired
           && !m_enabledScopes.isEmpty()
           && !databaseFreeSpaceBelowMinimum();
  }
  int scanStartPhase() const
  {
    return m_scanStartPhase;
  }
  QString scanStartBlockReason() const
  {
    if (!m_scanStartBlockReason.isEmpty())
      return m_scanStartBlockReason;
    if (databaseFreeSpaceBelowMinimum())
      return lowFreeDiskSpaceBlockReason();
    return {};
  }
  bool canResumePausedScan() const
  {
    return m_scanning && (m_scanPauseState == 1 || m_scanPauseState == 2)
           && !databaseFreeSpaceBelowMinimum();
  }
  QString resumePausedScanBlockReason() const
  {
    if (m_scanning && (m_scanPauseState == 1 || m_scanPauseState == 2)
        && databaseFreeSpaceBelowMinimum())
      return lowFreeDiskSpaceBlockReason();
    return {};
  }
  bool baselineCoverageComplete() const
  {
    return m_baselineCoverageComplete;
  }
  qint64 directoriesCompleted() const
  {
    return m_directoriesCompleted;
  }
  qint64 directoriesPending() const
  {
    return m_directoriesPending;
  }
  QString currentScanDirectory() const
  {
    return m_currentScanDirectory;
  }
  qint64 currentDirectoryEntriesProcessed() const
  {
    return m_currentDirectoryEntriesProcessed;
  }
  qint64 currentDirectoryFilesDiscovered() const
  {
    return m_currentDirectoryFilesDiscovered;
  }
  qint64 changedFilesProcessed() const
  {
    return m_changedFilesProcessed;
  }
  qint64 changedFilesPending() const
  {
    return m_changedFilesPending;
  }
  QVariantList scanScopeProgress() const
  {
    return m_scanScopeProgress;
  }
  QVariantList scanVolumeProgress() const
  {
    return m_scanVolumeProgress;
  }
  bool hasDeferredScanVolumes() const { return m_hasDeferredScanVolumes; }
  QString deferredScanSummary() const { return m_deferredScanSummary; }
  bool scanIndexResetRequired() const
  {
    return m_scanIndexResetRequired;
  }
  bool scanIndexResetInProgress() const
  {
    return m_scanIndexResetInProgress;
  }
  bool scanCacheResetReviewRequired() const
  {
    return m_scanCacheResetReviewRequired;
  }
  qint64 scanIndexCacheBytes() const
  {
    return m_scanIndexCacheBytes;
  }
  int scanIndexSourceSchemaVersion() const
  {
    return m_scanIndexSourceSchemaVersion;
  }
  int resetConfirmations() const
  {
    return m_resetConfirmations;
  }
  double progress() const
  {
    return m_progress;
  }
  int scanProcessed() const
  {
    return m_scanProcessed;
  }
  qint64 scanChecked() const
  {
    return m_scanChecked;
  }
  void setScanChecked(const qint64 value)
  {
    if (m_scanChecked == value) return;
    m_scanChecked = value;
    m_scanDisplayChecked = value;
    emit scanProgressCountsChanged();
  }
  qint64 scanDisplayChecked() const { return m_scanDisplayChecked; }
  void setScanDisplayChecked(const qint64 value)
  {
    if (m_scanDisplayChecked == value) return;
    m_scanDisplayChecked = value;
    emit scanProgressCountsChanged();
  }
  bool scanDisplayCheckedKnown() const { return m_scanDisplayCheckedKnown; }
  void setScanDisplayCheckedKnown(const bool value)
  {
    if (m_scanDisplayCheckedKnown == value) return;
    m_scanDisplayCheckedKnown = value;
    emit scanProgressCountsChanged();
  }
  qint64 scanProvisionalCheckedCount() const { return m_scanProvisionalCheckedCount; }
  void setScanProvisionalCheckedCount(const qint64 value)
  {
    if (m_scanProvisionalCheckedCount == value) return;
    m_scanProvisionalCheckedCount = value;
    emit scanProgressCountsChanged();
  }
  int scanTotal() const
  {
    return m_scanTotal;
  }
  qint64 scanDiscoveredCandidates() const { return m_scanDiscoveredCandidates; }
  void setScanDiscoveredCandidates(const qint64 value)
  {
    if (m_scanDiscoveredCandidates == value) return;
    m_scanDiscoveredCandidates = value;
    emit scanProgressCountsChanged();
  }
  qint64 scanPlannedTotal() const { return m_scanPlannedTotal; }
  void setScanPlannedTotal(const qint64 value)
  {
    if (m_scanPlannedTotal == value) return;
    m_scanPlannedTotal = value;
    emit scanProgressCountsChanged();
  }
  bool scanPlannedTotalFinal() const { return m_scanPlannedTotalFinal; }
  void setScanPlannedTotalFinal(const bool value)
  {
    if (m_scanPlannedTotalFinal == value) return;
    m_scanPlannedTotalFinal = value;
    emit scanProgressCountsChanged();
  }
  bool scanPlannedTotalProvisional() const { return m_scanPlannedTotalProvisional; }
  void setScanPlannedTotalProvisional(const bool value)
  {
    if (m_scanPlannedTotalProvisional == value) return;
    m_scanPlannedTotalProvisional = value;
    emit scanProgressCountsChanged();
  }
  qint64 scanRemainingKnown() const { return m_scanRemainingKnown; }
  void setScanRemainingKnown(const qint64 value)
  {
    if (m_scanRemainingKnown == value) return;
    m_scanRemainingKnown = value;
    emit scanProgressCountsChanged();
  }
  qint64 scanElapsedMs() const { return m_scanElapsedMs; }
  void setScanElapsedMs(const qint64 value)
  {
    if (m_scanElapsedMs == value) return;
    m_scanElapsedMs = value;
    emit scanProgressCountsChanged();
  }
  bool scanDiscoveryRecentlyMoved() const { return m_scanDiscoveryRecentlyMoved; }
  void setScanDiscoveryRecentlyMoved(const bool value)
  {
    if (m_scanDiscoveryRecentlyMoved == value) return;
    m_scanDiscoveryRecentlyMoved = value;
    emit scanTelemetryChanged();
  }
  qint64 scanEstimatedRemainingMs() const { return m_scanEstimatedRemainingMs; }
  void setScanEstimatedRemainingMs(const qint64 value)
  {
    if (m_scanEstimatedRemainingMs == value) return;
    m_scanEstimatedRemainingMs = value;
    emit scanProgressCountsChanged();
  }
  bool scanEtaStable() const { return m_scanEtaStable; }
  void setScanEtaStable(const bool value)
  {
    if (m_scanEtaStable == value) return;
    m_scanEtaStable = value;
    emit scanProgressCountsChanged();
  }
  qint64 scanValidatedCandidates() const { return m_scanValidatedCandidates; }
  qint64 scanReusedHashes() const { return m_scanReusedHashes; }
  qint64 scanContentHashedFiles() const { return m_scanContentHashedFiles; }
  qint64 scanContentHashedBytes() const { return m_scanContentHashedBytes; }
  int scanActiveValidationWorkers() const { return m_scanActiveValidationWorkers; }
  QVariantMap scanMetadataUtilization() const { return m_scanMetadataUtilization; }
  double scanValidationFilesPerSecond() const { return m_scanValidationFilesPerSecond; }
  double scanHashMiBPerSecond() const { return m_scanHashMiBPerSecond; }
  double scanDeviceReadMiBPerSecond() const { return m_scanDeviceReadMiBPerSecond; }
  quint64 scanRollingHeadSlotSequence() const { return m_scanRollingHeadSlotSequence; }
  quint64 scanRollingPreparedSlotSequence() const { return m_scanRollingPreparedSlotSequence; }
  QString scanRollingHeadSlotState() const { return m_scanRollingHeadSlotState; }
  QString scanRollingPreparedSlotState() const { return m_scanRollingPreparedSlotState; }
  qint64 scanRollingActiveCandidates() const { return m_scanRollingActiveCandidates; }
  qint64 scanRollingPreparedCandidates() const { return m_scanRollingPreparedCandidates; }
  qint64 scanRollingSealedCandidates() const { return m_scanRollingSealedCandidates; }
  qint64 scanRollingValidatedUncommitted() const
  {
    return m_scanRollingValidatedUncommitted;
  }
  qint64 scanRollingWriterQueueDelayMs() const { return m_scanRollingWriterQueueDelayMs; }
  qint64 scanRollingStageWriteDurationMs() const { return m_scanRollingStageWriteDurationMs; }
  qint64 scanRollingCommitDurationMs() const { return m_scanRollingCommitDurationMs; }
  bool scanRollingCommitMetricsValid() const { return m_scanRollingCommitMetricsValid; }
  double scanRollingCommitOverlapPercent() const { return m_scanRollingCommitOverlapPercent; }
  quint64 scanRollingLastCompletedHeadSlotSequence() const
  {
    return m_scanRollingLastCompletedHeadSlotSequence;
  }
  qint64 scanRollingValidatorIdleMs() const { return m_scanRollingValidatorIdleMs; }
  qint64 scanRollingAdaptiveTargetCandidates() const
  {
    return m_scanRollingAdaptiveTargetCandidates;
  }
  qint64 scanRollingHeadReservedCandidates() const
  {
    return m_scanRollingHeadReservedCandidates;
  }
  qint64 scanRollingPreparedReservedCandidates() const
  {
    return m_scanRollingPreparedReservedCandidates;
  }
  double scanRollingCommittedFilesPerSecond() const
  {
    return m_scanRollingCommittedFilesPerSecond;
  }
  qint64 scanRollingPredictedWalBytes() const { return m_scanRollingPredictedWalBytes; }
  qint64 scanRollingPredictedCandidateMemoryBytes() const
  {
    return m_scanRollingPredictedCandidateMemoryBytes;
  }
  QString scanRollingAdaptiveDecisionReason() const
  {
    return m_scanRollingAdaptiveDecisionReason;
  }
  qint64 scanStageRowsCommitted() const { return m_scanStageRowsCommitted; }
  int scanRollingHeadSlotStateCode() const { return m_scanRollingHeadSlotStateCode; }
  int scanRollingPreparedSlotStateCode() const { return m_scanRollingPreparedSlotStateCode; }
  int scanWaitReason() const { return m_scanWaitReason; }
  QString scanWaitDetail() const { return m_scanWaitDetail; }
  QString scanTerminalWaitDetail() const { return m_scanTerminalWaitDetail; }
  int scanTerminationReason() const { return m_scanTerminationReason; }
  int scanCancellationStep() const { return m_scanCancellationStep; }
  quint64 scanTelemetryRevision() const { return m_scanTelemetryRevision; }
  qint64 scanProgressSecondsSinceUpdate() const { return m_scanProgressSecondsSinceUpdate; }
  QString scanPlateauReason() const { return m_scanPlateauReason; }
  QString statusMessage() const
  {
    return m_statusMessage;
  }
  bool showingPreviousResults() const
  {
    return m_showingPreviousResults;
  }
  bool partialResultsAvailable() const
  {
    return m_partialResultsAvailable;
  }
  bool canEditTrashMarks() const
  {
    return !m_scanning;
  }
  QString trashActionBlockReason() const
  {
    return m_trashActionBlockReason;
  }
  qint64 unresolvedTrashHistoryCount() const
  {
    return m_unresolvedTrashHistoryCount;
  }
  bool canAcknowledgeUnresolvedTrashHistory() const
  {
    return m_unresolvedTrashHistoryCount > 0 && !m_trashHistoryAcknowledgementInProgress;
  }
  bool trashHistoryAcknowledgementInProgress() const
  {
    return m_trashHistoryAcknowledgementInProgress;
  }
  QVariantList duplicateGroups() const
  {
    return m_duplicateGroups.rows();
  }
  QAbstractItemModel* duplicateGroupModel()
  {
    return &m_duplicateGroups;
  }
  int duplicateGroupCount() const
  {
    return m_duplicateGroups.rowCount();
  }
  qint64 duplicateGroupTotalCount() const
  {
    return m_duplicateGroups.rowCount();
  }
  int minimumDuplicateCopies() const { return m_minimumDuplicateCopies; }
  void setMinimumDuplicateCopies(const int value)
  {
    if (value == m_minimumDuplicateCopies || value < 0 || value == 1) return;
    m_minimumDuplicateCopies = value;
    m_matchingDuplicateGroupTotalCountKnown = false;
    emit minimumDuplicateCopiesChanged();
    emit duplicateGroupsChanged();
  }
  QVariantMap overviewMetrics() const { return m_overviewMetrics; }
  void setOverviewMetrics(const QVariantMap& metrics)
  {
    if (m_overviewMetrics == metrics)
      return;
    m_overviewMetrics = metrics;
    emit overviewMetricsChanged();
  }
  QString groupSearchQuery() const { return m_groupSearchQuery; }
  void setGroupSearchQuery(const QString& query)
  {
    QString normalized = query.trimmed();
    if (normalized.size() > 1024)
    {
      normalized.truncate(1024);
      normalized = normalized.trimmed();
    }
    if (normalized == m_groupSearchQuery)
      return;
    m_groupSearchQuery = normalized;
    emit groupSearchQueryChanged();
  }
  qint64 matchingDuplicateGroupTotalCount() const
  {
    return m_matchingDuplicateGroupTotalCount >= 0
      ? m_matchingDuplicateGroupTotalCount : m_duplicateGroups.rowCount();
  }
  bool matchingDuplicateGroupTotalCountKnown() const
  {
    return m_matchingDuplicateGroupTotalCountKnown;
  }
  int duplicateGroupPageStart() const
  {
    return m_duplicateGroups.rowCount() == 0 ? 0 : 1;
  }
  QString lastScanCommitSummary() const
  {
    return m_lastScanCommitSummary;
  }
  bool duplicateGroupsCanLoadMore() const
  {
    return m_duplicateGroupsCanLoadMore;
  }
  bool duplicateGroupsCanLoadPrevious() const
  {
    return m_duplicateGroupsCanLoadPrevious;
  }
  bool duplicateGroupsLoadingMore() const
  {
    return m_duplicateGroupsLoadingMore;
  }
  int duplicateGroupsLoadPhase() const
  {
    return m_duplicateGroupsLoadPhase;
  }
  bool duplicateGroupsLoadInProgress() const
  {
    return m_duplicateGroupsLoadInProgress;
  }
  QString duplicateGroupsLoadStatus() const
  {
    return m_duplicateGroupsLoadStatus;
  }
  QVariantList selectedFiles() const
  {
    return m_selectedFiles.rows();
  }
  QAbstractItemModel* selectedFileModel()
  {
    return &m_selectedFiles;
  }
  int selectedFileCount() const
  {
    return m_selectedFiles.rowCount();
  }
  int selectedGroupFileCount() const
  {
    return m_selectedGroupFileCount;
  }
  bool selectedFilesPartial() const
  {
    return m_selectedFilesPartial;
  }
  bool selectedGroupByLocationEnabled() const
  {
    return m_selectedGroupByLocationEnabled;
  }
  qint64 selectedGroupLocationCount() const
  {
    return m_selectedGroupLocationCount;
  }
  bool selectedGroupLocationsLoading() const
  {
    return m_selectedGroupLocationsLoading;
  }
  QString selectedGroupLocationsError() const
  {
    return m_selectedGroupLocationsError;
  }
  QAbstractItemModel* selectedLocationBucketModel()
  {
    return &m_selectedLocationBuckets;
  }
  int mediaMode() const
  {
    return m_mediaMode;
  }
  bool cleanupModeEnabled() const
  {
    return m_cleanupModeEnabled;
  }
  int groupSort() const
  {
    return m_groupSort;
  }
  int fileSort() const
  {
    return m_fileSort;
  }
  QString selectedGroupKey() const
  {
    return m_selectedGroupKey;
  }
  bool selectedGroupDetailsLoading() const
  {
    return m_selectedGroupDetailsLoading;
  }
  QString selectedGroupDetailsError() const
  {
    return m_selectedGroupDetailsError;
  }
  int selectedGroupLoadPhase() const { return m_selectedGroupLoadPhase; }
  bool selectedGroupLoadInProgress() const
  {
    return m_selectedGroupLoadPhase > 0 && m_selectedGroupLoadPhase < 5;
  }
  QString selectedGroupLoadStatus() const { return m_selectedGroupLoadStatus; }
  bool bulkMarkInProgress() const
  {
    return m_bulkMarkInProgress;
  }
  QString bulkMarkPendingGroupKey() const
  {
    return m_bulkMarkPendingGroupKey;
  }
  bool scanPaused() const
  {
    return m_scanPaused;
  }
  int scanPauseState() const
  {
    return m_scanPauseState;
  }
  int markedForTrashCount() const
  {
    return m_markedForTrashCount;
  }
  bool groupVerificationInProgress() const { return m_groupVerificationInProgress; }
  QString groupVerificationStatus() const { return {}; }
  qint64 markedForTrashBytes() const
  {
    return m_markedForTrashBytes;
  }
  bool canMoveMarkedToTrash() const
  {
    return m_canMoveMarkedToTrash;
  }
  bool trashOperationInProgress() const
  {
    return m_trashOperationInProgress;
  }
  double trashMoveProgress() const
  {
    return m_trashMoveTotal > 0
             ? static_cast<double>(m_trashMoveProcessed) / static_cast<double>(m_trashMoveTotal)
             : 0.0;
  }
  int trashMoveProcessed() const
  {
    return m_trashMoveProcessed;
  }
  int trashMoveTotal() const
  {
    return m_trashMoveTotal;
  }
  QString trashMoveStage() const
  {
    return m_trashMoveStage;
  }
  bool trashMoveCancellationRequested() const
  {
    return false;
  }
  QString backgroundCleanupInfo() const
  {
    return m_backgroundCleanupInfo;
  }
  bool backgroundCleanupInProgress() const
  {
    return m_backgroundCleanupInProgress;
  }
  QVariantList cacheHealthScopeRows() const { return m_cacheHealthScopeRows; }
  void setCacheHealthScopeRows(QVariantList rows)
  {
    m_cacheHealthScopeRows = std::move(rows);
    emit cacheHealthChanged();
  }
  qint64 cacheHealthConfirmedStaleCount() const { return m_cacheHealthConfirmedStaleCount; }
  qint64 cacheHealthChangedCount() const { return m_cacheHealthChangedCount; }
  qint64 cacheHealthUnavailableCount() const { return m_cacheHealthUnavailableCount; }
  qint64 cacheHealthUnresolvedCount() const { return m_cacheHealthUnresolvedCount; }
  bool cacheHealthVerificationInProgress() const { return m_cacheHealthVerificationInProgress; }
  int cacheHealthPhase() const { return m_cacheHealthPhase; }
  QString cacheHealthPhaseLabel() const { return m_cacheHealthPhaseLabel; }
  QString cacheHealthCurrentScope() const { return m_cacheHealthCurrentScope; }
  qint64 cacheHealthCheckedThisRun() const { return m_cacheHealthCheckedThisRun; }
  QString cacheHealthWaitReason() const { return m_cacheHealthWaitReason; }
  qint64 cacheHealthProgressAgeMs() const { return 0; }
  QString cacheHealthLastStarted() const { return m_cacheHealthLastStarted; }
  QString cacheHealthStatus() const { return m_cacheHealthStatus; }
  QString cacheHealthLastRun() const { return m_cacheHealthLastRun; }
  bool cacheHealthCanVerify() const { return !m_scanning && !m_backgroundCleanupInProgress; }
  QString cacheVerificationRunId() const { return m_cacheVerificationRunId; }
  int cacheVerificationMode() const { return m_cacheVerificationMode; }
  int cacheVerificationState() const { return m_cacheVerificationState; }
  int cacheVerificationOrder() const { return m_cacheVerificationOrder; }
  void setCacheVerificationOrder(const int order)
  {
    m_cacheVerificationOrder = order == 0 ? 0 : 1;
    m_cacheVerificationPrioritizeOldest = m_cacheVerificationOrder == 1;
    emit cacheHealthChanged();
  }
  bool cacheVerificationPrioritizeOldest() const { return m_cacheVerificationPrioritizeOldest; }
  Q_INVOKABLE void setCacheVerificationPrioritizeOldest(const bool enabled)
  {
    setCacheVerificationOrder(enabled ? 1 : 0);
  }
  bool recycleCompletionSoundEnabled() const { return m_recycleCompletionSoundEnabled; }
  Q_INVOKABLE void setRecycleCompletionSoundEnabled(const bool enabled)
  {
    if (m_recycleCompletionSoundEnabled == enabled)
    {
      return;
    }
    m_recycleCompletionSoundEnabled = enabled;
    emit recycleCompletionSoundEnabledChanged();
  }
  QString themeMode() const { return m_themeMode; }
  Q_INVOKABLE void setThemeMode(const QString& mode)
  {
    const QString cleaned = mode.trimmed().toLower();
    const QString normalized =
      (cleaned == QStringLiteral("light") || cleaned == QStringLiteral("dark"))
        ? cleaned
        : QStringLiteral("system");
    if (m_themeMode == normalized)
    {
      return;
    }
    m_themeMode = normalized;
    emit themeModeChanged();
  }
  bool hashDuringDiscoveryEnabled() const { return m_hashDuringDiscoveryEnabled; }
  void setHashDuringDiscoveryEnabled(const bool enabled)
  {
    if (m_scanning || m_hashDuringDiscoveryEnabled == enabled)
    {
      return;
    }
    m_hashDuringDiscoveryEnabled = enabled;
    emit hashDuringDiscoveryEnabledChanged();
  }
  qint64 cacheVerificationTotal() const { return m_cacheVerificationTotal; }
  qint64 cacheVerificationChecked() const { return m_cacheVerificationChecked; }
  qint64 cacheVerificationRemaining() const { return m_cacheVerificationRemaining; }
  qint64 cacheVerificationRemoved() const { return m_cacheVerificationRemoved; }
  qint64 cacheVerificationChangedCount() const { return m_cacheVerificationChanged; }
  qint64 cacheVerificationUnresolved() const { return m_cacheVerificationUnresolved; }
  qint64 cacheVerificationElapsedMs() const { return m_cacheVerificationElapsedMs; }
  QString cacheVerificationCurrentScope() const { return m_cacheVerificationCurrentScope; }
  QString cacheVerificationWaitReason() const { return m_cacheVerificationWaitReason; }
  bool cacheVerificationSavedRunCompatible() const { return m_cacheVerificationSavedRunCompatible; }
  bool cacheVerificationCanStart() const { return !m_scanning && !m_backgroundCleanupInProgress; }
  bool cacheVerificationCanPause() const { return m_cacheVerificationState == 2; }
  bool cacheVerificationCanResume() const { return m_cacheVerificationState == 4; }
  bool cacheVerificationCanCancel() const { return m_cacheVerificationState == 2; }
  bool cacheVerificationCanRestart() const
  {
    return !m_cacheVerificationRunId.isEmpty()
           && (m_cacheVerificationState == 4 || m_cacheVerificationState == 6
               || m_cacheVerificationState == 7 || m_cacheVerificationState == 8
               || m_cacheVerificationState == 9);
  }
  qint64 directoryIssueActiveCount() const { return m_directoryIssueActiveCount; }
  qint64 directoryIssueHistoryCount() const { return m_directoryIssueHistoryCount; }
  void setDirectoryIssueCounts(const qint64 activeCount, const qint64 historyCount)
  {
    m_directoryIssueActiveCount = activeCount;
    m_directoryIssueHistoryCount = historyCount;
    emit directoryIssuesChanged();
  }
  void setCacheHealthCounts(
    const qint64 confirmedStale,
    const qint64 changed,
    const qint64 unavailable,
    const qint64 unresolved)
  {
    m_cacheHealthConfirmedStaleCount = confirmedStale;
    m_cacheHealthChangedCount = changed;
    m_cacheHealthUnavailableCount = unavailable;
    m_cacheHealthUnresolvedCount = unresolved;
    emit cacheHealthChanged();
  }
  void setUnresolvedTrashHistoryState(const qint64 count, const bool inProgress)
  {
    m_unresolvedTrashHistoryCount = count;
    m_trashHistoryAcknowledgementInProgress = inProgress;
    emit trashRecoveryStateChanged();
  }
  qint64 directoryIssueMatchingCount() const { return m_directoryIssues.rowCount(); }
  int directoryIssuePageStart() const { return 0; }
  int directoryIssuePageEnd() const { return m_directoryIssues.rowCount(); }
  bool directoryIssueCanLoadPrevious() const { return false; }
  bool directoryIssueCanLoadNext() const { return false; }
  bool directoryIssueLoading() const { return false; }
  QString directoryIssueError() const { return {}; }
  QAbstractItemModel* directoryIssueModel() { return &m_directoryIssues; }
  bool directoryIssueActionsAllowed() const { return !m_scanning; }
  bool directoryIssueRetryInProgress() const { return m_directoryIssueRetryInProgress; }
  QString directoryIssueRetryError() const { return m_directoryIssueRetryError; }
  qint64 lastRestartedDirectoryIssueId() const { return m_lastRestartedDirectoryIssueId; }
  qint64 lastRetriedDirectoryIssueId() const { return m_lastRetriedDirectoryIssueId; }
  QString lastRetriedDirectoryIssueScope() const { return m_lastRetriedDirectoryIssueScope; }
  void setDirectoryIssueRows(QVariantList rows)
  {
    m_directoryIssues.setRows(std::move(rows));
    emit directoryIssuesChanged();
  }
  QString pendingDirectoryIssueExclusionPath() const { return m_pendingDirectoryIssueExclusionPath; }
  qint64 pendingDirectoryIssueExclusionImpact() const { return 1; }
  bool directoryIssueExclusionPreviewLoading() const { return false; }
  QString directoryIssueExclusionPreviewError() const
  {
    return m_directoryIssueExclusionPreviewError;
  }
  int directoryIssueExclusionConfirmationCount() const
  {
    return m_directoryIssueExclusionConfirmationCount;
  }
  void setDirectoryIssueExclusionPreviewError(QString error)
  {
    if (m_directoryIssueExclusionPreviewError == error) return;
    m_directoryIssueExclusionPreviewError = std::move(error);
    emit directoryIssueExclusionPreviewChanged();
  }

  void setMediaMode(int mode)
  {
    if (m_mediaMode == mode) return;
    m_mediaMode = mode;
    emit mediaModeChanged();
  }

  void setCleanupModeEnabled(const bool enabled)
  {
    if (m_scanning || m_cleanupModeEnabled == enabled) return;
    m_cleanupModeEnabled = enabled;
    emit cleanupModeEnabledChanged();
  }

  void setGroupSort(int sortMode)
  {
    if (m_groupSort == sortMode) return;
    m_groupSort = sortMode;
    emit groupSortChanged();
  }

  void setFileSort(int sortMode)
  {
    if (m_fileSort == sortMode) return;
    m_fileSort = sortMode;
    emit fileSortChanged();
  }

  void setDiscoveryState()
  {
    m_scanning = true;
    m_scanPaused = false;
    m_scanPhase = 1;
    m_scanKind = 0;
    m_scanProcessed = 0;
    m_scanChecked = 0;
    m_scanDisplayChecked = 0;
    m_scanDisplayCheckedKnown = true;
    m_scanProvisionalCheckedCount = 0;
    m_scanTotal = 0;
    m_progress = 0.0;
    m_statusMessage = QStringLiteral("Discovering files...");
    emit scanningChanged();
    emit scanPausedChanged();
    emit scanStateChanged();
    emit scanStartStateChanged();
    emit scanFrontierProgressChanged();
    emit progressChanged();
    emit scanProgressCountsChanged();
    emit statusMessageChanged();
  }

  void setProgressState(int processed, int total)
  {
    const bool wasScanning = m_scanning;
    m_scanning = true;
    m_scanPhase = 2;
    m_scanProcessed = processed;
    m_scanChecked = processed;
    m_scanDisplayChecked = processed;
    m_scanDisplayCheckedKnown = true;
    m_scanProvisionalCheckedCount = 0;
    m_scanTotal = total;
    // Keep the fixture's extended telemetry in step with the legacy progress helper. Production
    // controllers always publish these fields. Left at zero, they would make QML treat the legacy
    // total as a zero-sized discovery plan.
    m_scanDiscoveredCandidates = qMax<qint64>(processed, total);
    m_scanPlannedTotal = m_scanDiscoveredCandidates;
    m_scanPlannedTotalFinal = false;
    m_scanPlannedTotalProvisional = false;
    m_scanRemainingKnown = qMax<qint64>(
      0, m_scanPlannedTotal - static_cast<qint64>(qMax(0, processed)));
    m_scanElapsedMs = 0;
    m_scanEstimatedRemainingMs = -1;
    m_scanEtaStable = false;
    m_progress = total > 0 ? static_cast<double>(processed) / static_cast<double>(total) : 0.0;
    m_statusMessage = QStringLiteral("Scanning files...");
    emit progressChanged();
    if (!wasScanning) emit scanningChanged();
    emit scanStateChanged();
    emit scanStartStateChanged();
    emit scanProgressCountsChanged();
    emit statusMessageChanged();
  }

  void setScanTelemetry(
    const qint64 validated,
    const qint64 reused,
    const qint64 hashedFiles,
    const qint64 hashedBytes,
    const double validationRate,
    const double hashRate,
    const double deviceRate)
  {
    m_scanValidatedCandidates = validated;
    m_scanReusedHashes = reused;
    m_scanContentHashedFiles = hashedFiles;
    m_scanContentHashedBytes = hashedBytes;
    m_scanValidationFilesPerSecond = validationRate;
    m_scanHashMiBPerSecond = hashRate;
    m_scanDeviceReadMiBPerSecond = deviceRate;
    emit scanTelemetryChanged();
  }

  void setActiveValidationWorkers(const int workers)
  {
    if (m_scanActiveValidationWorkers == workers)
      return;
    m_scanActiveValidationWorkers = qMax(0, workers);
    emit scanTelemetryChanged();
  }

  void setMetadataUtilization(QVariantMap value)
  {
    m_scanMetadataUtilization = std::move(value);
    emit scanTelemetryChanged();
  }

  void setScanPlateauReason(QString reason)
  {
    m_scanPlateauReason = std::move(reason);
    emit scanPlateauDiagnosticsChanged();
  }

  void setRollingPipelineTelemetry(
    const quint64 headSequence,
    QString headState,
    const quint64 preparedSequence,
    QString preparedState,
    const qint64 validatedUncommitted,
    const qint64 commitDurationMs,
    const qint64 writerQueueDelayMs,
    const qint64 adaptiveTargetCandidates,
    const qint64 headReservedCandidates = 0,
    const qint64 preparedReservedCandidates = 0,
    const double committedFilesPerSecond = 0.0,
    const qint64 predictedWalBytes = 0,
    const qint64 predictedCandidateMemoryBytes = 0,
    QString adaptiveDecisionReason = {},
    const bool commitMetricsValid = true,
    const quint64 lastCompletedHeadSlotSequence = 0)
  {
    m_scanRollingHeadSlotSequence = headSequence;
    m_scanRollingHeadSlotState = std::move(headState);
    m_scanRollingPreparedSlotSequence = preparedSequence;
    m_scanRollingPreparedSlotState = std::move(preparedState);
    m_scanRollingValidatedUncommitted = validatedUncommitted;
    m_scanRollingCommitDurationMs = commitDurationMs;
    m_scanRollingCommitMetricsValid = commitMetricsValid;
    m_scanRollingLastCompletedHeadSlotSequence = lastCompletedHeadSlotSequence;
    m_scanRollingWriterQueueDelayMs = writerQueueDelayMs;
    m_scanRollingAdaptiveTargetCandidates = adaptiveTargetCandidates;
    m_scanRollingHeadReservedCandidates = headReservedCandidates;
    m_scanRollingPreparedReservedCandidates = preparedReservedCandidates;
    m_scanRollingCommittedFilesPerSecond = committedFilesPerSecond;
    m_scanRollingPredictedWalBytes = predictedWalBytes;
    m_scanRollingPredictedCandidateMemoryBytes = predictedCandidateMemoryBytes;
    m_scanRollingAdaptiveDecisionReason = std::move(adaptiveDecisionReason);
    m_scanRollingHeadSlotStateCode = headState.compare(QStringLiteral("committing"), Qt::CaseInsensitive)
                                     == 0
                                       ? 6
                                       : (headState.compare(QStringLiteral("validating"), Qt::CaseInsensitive)
                                              == 0
                                            ? 3
                                            : 0);
    m_scanRollingPreparedSlotStateCode =
      preparedState.compare(QStringLiteral("validating"), Qt::CaseInsensitive) == 0 ? 3 : 0;
    ++m_scanTelemetryRevision;
    emit scanTelemetryChanged();
  }

  void setRollingCommitOverlapPercentForTesting(const double value)
  {
    m_scanRollingCommitOverlapPercent = value;
    emit scanTelemetryChanged();
  }

  void setTypedPipelineTelemetry(
    const int headState,
    const int preparedState,
    const int waitReason,
    QString waitDetail,
    const int cancellationStep,
    const quint64 revision,
    const qint64 committedRows)
  {
    m_scanRollingHeadSlotStateCode = headState;
    m_scanRollingPreparedSlotStateCode = preparedState;
    m_scanWaitReason = waitReason;
    m_scanWaitDetail = std::move(waitDetail);
    m_scanCancellationStep = cancellationStep;
    m_scanTelemetryRevision = revision;
    m_scanStageRowsCommitted = committedRows;
    emit scanTelemetryChanged();
  }

  void setScanProgressSecondsSinceUpdate(const qint64 seconds)
  {
    m_scanProgressSecondsSinceUpdate = seconds;
    emit scanPlateauDiagnosticsChanged();
  }

  void setScanTerminalWaitDetail(const QString& detail)
  {
    m_scanTerminalWaitDetail = detail;
    emit scanTelemetryChanged();
  }

  void setScanTerminationReason(const int reason)
  {
    if (m_scanTerminationReason == reason)
      return;
    m_scanTerminationReason = reason;
    emit scanTerminationChanged();
  }

  void setIdleState()
  {
    m_scanning = false;
    m_scanPaused = false;
    m_scanPhase = 0;
    emit scanningChanged();
    emit scanPausedChanged();
    emit scanStateChanged();
    emit scanStartStateChanged();
  }

  void setFinishedWhileResultsReloading()
  {
    // A real scan can finish before the final duplicate-group reload returns. The non-idle phase
    // reproduces that short controller state without stale live telemetry.
    m_scanning = false;
    m_scanPaused = false;
    emit scanningChanged();
    emit scanPausedChanged();
    emit scanStateChanged();
    emit scanStartStateChanged();
  }

  void setScanContract(
    const int phase,
    const int kind,
    const bool complete,
    const qint64 directoriesCompleted,
    const qint64 directoriesPending,
    const qint64 changesProcessed,
    const qint64 changesPending)
  {
    m_scanPhase = phase;
    m_scanKind = kind;
    m_baselineCoverageComplete = complete;
    m_directoriesCompleted = directoriesCompleted;
    m_directoriesPending = directoriesPending;
    m_changedFilesProcessed = changesProcessed;
    m_changedFilesPending = changesPending;
    emit scanStateChanged();
    emit scanStartStateChanged();
    emit scanFrontierProgressChanged();
  }

  void setScanStartState(
    const int phase, const bool canRequest, QString blockReason = {})
  {
    m_scanStartPhase = phase;
    m_canRequestScanStart = canRequest;
    m_scanStartBlockReason = std::move(blockReason);
    emit scanStartStateChanged();
    emit storageDiagnosticsChanged();
  }

  void setCurrentDirectoryProgress(
    const QString& directory, const qint64 entriesProcessed, const qint64 filesDiscovered)
  {
    m_currentScanDirectory = directory;
    m_currentDirectoryEntriesProcessed = entriesProcessed;
    m_currentDirectoryFilesDiscovered = filesDiscovered;
    emit scanFrontierProgressChanged();
  }

  void setProgressBreakdown(QVariantList scopes, QVariantList volumes)
  {
    m_scanScopeProgress = std::move(scopes);
    m_scanVolumeProgress = std::move(volumes);
    m_hasDeferredScanVolumes = false;
    QStringList deferredLabels;
    for (const QVariant& variant : m_scanVolumeProgress)
    {
      const QVariantMap volume = variant.toMap();
      if (volume.value(QStringLiteral("deferred")).toBool())
      {
        m_hasDeferredScanVolumes = true;
        deferredLabels.push_back(volume.value(QStringLiteral("label")).toString());
      }
    }
    m_deferredScanSummary = deferredLabels.isEmpty()
                              ? QString()
                              : QStringLiteral("%1 deferred location(s): %2")
                                  .arg(deferredLabels.size())
                                  .arg(deferredLabels.join(QStringLiteral(", ")));
    emit scanFrontierProgressChanged();
  }

  void setScanIndexResetState(
    const bool required, const bool inProgress, const qint64 cacheBytes = 0)
  {
    m_scanIndexResetRequired = required;
    m_scanIndexResetInProgress = inProgress;
    m_scanIndexCacheBytes = cacheBytes;
    emit scanIndexResetStateChanged();
    emit scanStartStateChanged();
  }

  void setScanCacheResetReviewRequired(const bool required)
  {
    if (m_scanCacheResetReviewRequired == required)
    {
      return;
    }
    m_scanCacheResetReviewRequired = required;
    emit scanCacheResetReviewChanged();
    emit scanStartStateChanged();
  }

  void setBackgroundCleanup(bool inProgress, const QString& message)
  {
    m_backgroundCleanupInProgress = inProgress;
    m_backgroundCleanupInfo = message;
    emit backgroundCleanupInProgressChanged();
    emit backgroundCleanupInfoChanged();
    emit cacheHealthChanged();
  }

  void setDatabaseInitializing(const bool initializing)
  {
    if (m_databaseInitializing == initializing)
    {
      return;
    }
    m_databaseInitializing = initializing;
    emit databaseInitializingChanged();
  }

  void setCloseGuardState(
    QStringList reasons, const int shutdownPhase = 0, const QString& status = {},
    QStringList blockerDetails = {}, const QString& ownerLabel = {},
    const qint64 elapsedMs = 0, const bool cancelAvailable = true,
    const bool forceExitAvailable = false)
  {
    m_closeGuardReasons = std::move(reasons);
    m_shutdownPhase = shutdownPhase;
    m_shutdownStatus = status;
    m_shutdownBlockerDetails = std::move(blockerDetails);
    m_shutdownWaitOwnerLabel = ownerLabel;
    m_shutdownElapsedMs = elapsedMs;
    m_shutdownCancelAvailable = cancelAvailable;
    m_shutdownForceExitAvailable = forceExitAvailable;
    emit shutdownStateChanged();
  }

  void setDatabaseStorageState(
    const bool operationInProgress,
    const bool canChange,
    const QString& stage = {},
    const double progress = 0.0,
    const QString& error = {},
    const QString& blockReason = {},
    const bool cancellable = false)
  {
    m_databaseStorageOperationInProgress = operationInProgress;
    m_canChangeDatabaseLocation = canChange;
    m_databaseStorageStage = stage;
    m_databaseStorageProgress = progress;
    m_databaseStorageError = error;
    m_databaseLocationBlockReason = blockReason;
    m_databaseStorageCancellable = cancellable;
    emit databaseStorageStateChanged();
  }

  void setDatabaseLocationIsDefault(const bool value)
  {
    m_databaseLocationIsDefault = value;
    emit databaseStorageStateChanged();
  }
  void setProfileStateError(const QString& error)
  {
    m_profileStateError = error;
    m_profileStateReady = error.isEmpty();
    emit profileStateChanged();
  }
  int savedSettingsResetRequests() const { return m_savedSettingsResetRequests; }
  void setDatabaseStorageNotice(const QString& notice)
  {
    if (m_databaseStorageNotice == notice)
      return;
    m_databaseStorageNotice = notice;
    emit databaseStorageNoticeChanged();
  }
  void setGroupVerificationInProgress(const bool value)
  {
    m_groupVerificationInProgress = value;
    emit groupVerificationStateChanged();
  }
  void setDatabaseFreeSpaceValid(const bool valid)
  {
    if (m_databaseFreeBytesValid == valid)
      return;
    m_databaseFreeBytesValid = valid;
    emit databaseStorageStateChanged();
    emit scanStartStateChanged();
    emit scanPauseStateChanged();
  }
  void setDatabaseFreeBytes(const qint64 bytes)
  {
    if (m_databaseFreeBytes == bytes && m_databaseFreeBytesValid)
      return;
    m_databaseFreeBytes = bytes;
    m_databaseFreeBytesValid = bytes >= 0;
    emit databaseStorageStateChanged();
    emit scanStartStateChanged();
    emit scanPauseStateChanged();
  }

  void setDatabaseLocationAvailable(const bool available)
  {
    m_databasePath =
      available ? QStringLiteral("C:/Users/test/AppData/Local/DedupTools/dedup_cache_safe.sqlite")
                : QString();
    m_databaseDirectory =
      available ? QStringLiteral("C:/Users/test/AppData/Local/DedupTools") : QString();
    emit databaseStorageStateChanged();
  }

  void setDatabaseCandidate(
    const QString& path,
    const bool exists,
    const bool valid,
    const QString& warning = {},
    const qint64 requiredBytes = 2LL * 1024 * 1024 * 1024)
  {
    m_candidateDatabasePath = path;
    m_candidateDatabaseExists = exists;
    m_candidateDatabaseValid = valid;
    m_candidateDatabaseWarning = warning;
    m_candidateDatabaseRequiredBytes = requiredBytes;
    m_candidateDatabaseMigrationAllowed = !exists && valid;
    m_candidateDatabaseFreshAllowed = !exists && valid;
    m_candidateDatabaseMigrationRequiredBytes = requiredBytes;
    m_candidateDatabaseFreshRequiredBytes = requiredBytes;
    emit databaseCandidateChanged();
  }
  void setCurrentDatabaseMissing()
  {
    m_candidateDatabaseMigrationAllowed = false;
    m_candidateDatabaseMigrationRequiredBytes = 0;
    emit databaseCandidateChanged();
  }

  void populateModels()
  {
    m_selectedGroupKey = QStringLiteral("group-1");
    m_duplicateGroups.setRows({QVariantMap{
      {QStringLiteral("key"), m_selectedGroupKey},
      {QStringLiteral("groupMarkState"), Qt::Unchecked},
      {QStringLiteral("sampleThumbnailId"), QStringLiteral("group-thumb")},
      {QStringLiteral("sampleThumbnailVersion"), 7},
      {QStringLiteral("sampleThumbnailGeneration"), 3},
      {QStringLiteral("mediaLabel"), QStringLiteral("Photo")},
      {QStringLiteral("occurrences"), 2},
      {QStringLiteral("fileSizeHuman"), QStringLiteral("1.0 MiB")},
      {QStringLiteral("totalSizeHuman"), QStringLiteral("2.0 MiB")},
      {QStringLiteral("reclaimableSize"), qint64{1024 * 1024}},
      {QStringLiteral("reclaimableSizeHuman"), QStringLiteral("1.0 MiB")},
      {QStringLiteral("dimensions"), QStringLiteral("1920 x 1080")},
      {QStringLiteral("sampleName"), QStringLiteral("duplicate-a.png")},
      {QStringLiteral("samplePath"), QStringLiteral("C:/fixture/duplicate-a.png")},
      {QStringLiteral("hashShort"), QStringLiteral("0123456789ab")},
      {QStringLiteral("oldestHuman"), QStringLiteral("2025-01-01")},
      {QStringLiteral("newestHuman"), QStringLiteral("2025-01-02")},
    }});
    m_selectedFiles.setRows({QVariantMap{
      {QStringLiteral("thumbnailId"), QStringLiteral("file-thumb")},
      {QStringLiteral("thumbnailVersion"), 11},
      {QStringLiteral("thumbnailGeneration"), 5},
      {QStringLiteral("mediaLabel"), QStringLiteral("Photo")},
      {QStringLiteral("path"), QStringLiteral("C:/fixture/duplicate-a.png")},
      {QStringLiteral("name"), QStringLiteral("duplicate-a.png")},
      {QStringLiteral("directory"), QStringLiteral("C:/fixture")},
      {QStringLiteral("sizeHuman"), QStringLiteral("1.0 MiB")},
      {QStringLiteral("dimensions"), QStringLiteral("1920 x 1080")},
      {QStringLiteral("createdHuman"), QStringLiteral("2025-01-01")},
      {QStringLiteral("modifiedHuman"), QStringLiteral("2025-01-01")},
      {QStringLiteral("accessedHuman"), QStringLiteral("2025-01-02")},
      {QStringLiteral("oldestConfidence"), QStringLiteral("High")},
      {QStringLiteral("oldestRank"), 1},
      {QStringLiteral("oldestReasonSummary"), QStringLiteral("Oldest creation time")},
      {QStringLiteral("canTrash"), true},
      {QStringLiteral("trashCapability"), QStringLiteral("Recycle Bin")},
      {QStringLiteral("trashEligibilityLabel"), QStringLiteral("Recycle Bin")},
      {QStringLiteral("trashEligibilityReason"), QString()},
      {QStringLiteral("exactDuplicateVerified"), true},
      {QStringLiteral("markedForTrash"), false},
      {QStringLiteral("recommendedKeepCandidate"), true},
      {QStringLiteral("isNewestOccurrence"), false},
    }});
    m_selectedGroupFileCount = 1;
    m_selectedGroupLocationCount = 1;
    m_locationFiles.setRows(m_selectedFiles.rows());
    m_selectedLocationBuckets.setRows({QVariantMap{
      {QStringLiteral("locationKey"), QStringLiteral("location-c-fixture")},
      {QStringLiteral("displayPath"), QStringLiteral("C:/fixture")},
      {QStringLiteral("totalCount"), 1},
      {QStringLiteral("markedCount"), 0},
      {QStringLiteral("expanded"), false},
      {QStringLiteral("loading"), false},
      {QStringLiteral("error"), QString()},
      {QStringLiteral("loadedCount"), 1},
      {QStringLiteral("hasMore"), false},
      {QStringLiteral("filePageModel"), QVariant::fromValue<QObject*>(&m_locationFiles)},
    }});
    emit duplicateGroupsChanged();
    emit selectedGroupChanged();
    emit selectedFilesChanged();
    emit selectedGroupLocationsChanged();
  }

  void clearModels()
  {
    m_selectedGroupKey.clear();
    m_duplicateGroups.setRows({});
    m_selectedFiles.setRows({});
    m_selectedGroupFileCount = 0;
    m_selectedGroupLocationCount = 0;
    m_locationFiles.setRows({});
    m_selectedLocationBuckets.setRows({});
    emit duplicateGroupsChanged();
    emit selectedGroupChanged();
    emit selectedFilesChanged();
    emit selectedGroupLocationsChanged();
  }

  Q_INVOKABLE void addScopeUrl(const QUrl&)
  {}
  Q_INVOKABLE void addExcludedScopeUrl(const QUrl&)
  {}
  Q_INVOKABLE void addExcludedScope(const QString&)
  {}
  Q_INVOKABLE void removeScope(const QString&)
  {}
  Q_INVOKABLE void removeExcludedScope(const QString&)
  {}
  Q_INVOKABLE void setScopeEnabled(const QString& path, const bool enabled)
  {
    if (!m_scopes.contains(path))
    {
      return;
    }
    if (enabled && !m_enabledScopes.contains(path))
    {
      m_enabledScopes.push_back(path);
      emit enabledScopesChanged();
      emit scanStartStateChanged();
    }
    else if (!enabled && m_enabledScopes.removeAll(path) > 0)
    {
      emit enabledScopesChanged();
      emit scanStartStateChanged();
    }
  }
  Q_INVOKABLE void setExcludedScopeEnabled(const QString& path, const bool enabled)
  {
    if (!m_excludedScopes.contains(path))
    {
      return;
    }
    if (enabled && !m_enabledExcludedScopes.contains(path))
    {
      m_enabledExcludedScopes.push_back(path);
      emit enabledExcludedScopesChanged();
    }
    else if (!enabled && m_enabledExcludedScopes.removeAll(path) > 0)
    {
      emit enabledExcludedScopesChanged();
    }
  }
  void setScanning(const bool scanning)
  {
    if (m_scanning == scanning)
    {
      return;
    }
    m_scanning = scanning;
    if (scanning && m_scanPhase == 0)
    {
      m_scanPhase = 1;
    }
    else if (!scanning)
    {
      m_scanPhase = 0;
    }
    emit scanningChanged();
    emit scanStateChanged();
    emit scanStartStateChanged();
    emit canEditTrashMarksChanged();
    emit storageDiagnosticsChanged();
  }
  void setScanPaused(const bool paused)
  {
    setScanPauseStateForTesting(paused ? 2 : 0);
  }
  void setScanPauseStateForTesting(const int nextState)
  {
    const bool paused = nextState == 1 || nextState == 2;
    if (m_scanPaused == paused && m_scanPauseState == nextState)
    {
      return;
    }
    m_scanPaused = paused;
    const bool stateChanged = m_scanPauseState != nextState;
    m_scanPauseState = nextState;
    if (stateChanged)
    {
      emit scanPauseStateChanged();
    }
    emit scanPausedChanged();
    emit canEditTrashMarksChanged();
  }
  void setStatusMessage(const QString& message)
  {
    if (m_statusMessage == message)
    {
      return;
    }
    m_statusMessage = message;
    emit statusMessageChanged();
  }
  void setShowingPreviousResults(const bool showing)
  {
    if (m_showingPreviousResults == showing)
    {
      return;
    }
    m_showingPreviousResults = showing;
    emit showingPreviousResultsChanged();
    emit canEditTrashMarksChanged();
  }
  void setPartialResultsAvailable(const bool available)
  {
    if (m_partialResultsAvailable == available)
    {
      return;
    }
    m_partialResultsAvailable = available;
    if (!m_scanning && !m_baselineCoverageComplete)
    {
      m_scanKind = available ? 1 : 0;
      emit scanStateChanged();
    }
    emit partialResultsAvailableChanged();
  }
  void setTrashMoveProgress(
    const bool inProgress, const int processed, const int total, const QString& stage)
  {
    if (m_trashOperationInProgress != inProgress)
    {
      m_trashOperationInProgress = inProgress;
      emit trashOperationInProgressChanged();
    }
    m_trashMoveProcessed = processed;
    m_trashMoveTotal = total;
    m_trashMoveStage = stage;
    emit trashMoveProgressChanged();
  }
  void setCanMoveMarkedToTrash(const bool enabled)
  {
    if (m_canMoveMarkedToTrash == enabled)
    {
      return;
    }
    m_canMoveMarkedToTrash = enabled;
    emit canMoveMarkedToTrashChanged();
  }
  void setTrashActionBlockReason(const QString& reason)
  {
    if (m_trashActionBlockReason == reason)
    {
      return;
    }
    m_trashActionBlockReason = reason;
    emit canMoveMarkedToTrashChanged();
  }
  void setQuarantinedScopes(const QStringList& scopes)
  {
    if (m_quarantinedScopes == scopes)
    {
      return;
    }
    m_quarantinedScopes = scopes;
    emit quarantinedScopesChanged();
  }
  void setScopes(const QStringList& scopes, const QStringList& enabledScopes)
  {
    m_scopes = scopes;
    m_enabledScopes = enabledScopes;
    emit scopesChanged();
    emit enabledScopesChanged();
    emit scanStartStateChanged();
  }
  void setScopeStorageInfo(const QVariantMap& info)
  {
    if (m_scopeStorageInfo == info)
    {
      return;
    }
    m_scopeStorageInfo = info;
    emit scopeStorageInfoChanged();
  }
  Q_INVOKABLE void refreshScopeStorageInfo()
  {
    ++m_refreshScopeStorageInfoRequests;
  }
  int refreshScopeStorageInfoRequests() const
  {
    return m_refreshScopeStorageInfoRequests;
  }
  Q_INVOKABLE void startScan()
  {
    ++m_startScanRequests;
  }
  Q_INVOKABLE void restartScan()
  {
    ++m_restartScanRequests;
  }
  Q_INVOKABLE void requestApplicationExit()
  {
    ++m_applicationExitRequests;
    emit exitRequested();
  }
  Q_INVOKABLE void beginControlledShutdown()
  {
    ++m_controlledShutdownRequests;
    m_shutdownPhase = 1;
    m_shutdownStatus = QStringLiteral("Stopping safely for test");
    emit shutdownStateChanged();
  }
  Q_INVOKABLE void cancelControlledShutdown()
  {
    ++m_controlledShutdownCancels;
    m_shutdownPhase = 0;
    m_shutdownCancelAvailable = false;
    emit shutdownStateChanged();
  }
  Q_INVOKABLE void forceControlledShutdown()
  {
    ++m_forcedShutdownRequests;
  }
  Q_INVOKABLE void confirmScanIndexReset()
  {
    ++m_resetConfirmations;
  }
  Q_INVOKABLE void declineScanIndexReset()
  {
  }
  Q_INVOKABLE void cancelScan()
  {}
  Q_INVOKABLE void pauseScan()
  {}
  Q_INVOKABLE void resumeScan()
  {}
  Q_INVOKABLE void selectGroup(const QString& key)
  {
    m_selectedGroupKey = key;
    emit selectedGroupChanged();
  }
  Q_INVOKABLE void loadMoreDuplicateGroups()
  {
    m_duplicateGroupsCanLoadMore = false;
    m_duplicateGroupsLoadingMore = true;
    m_duplicateGroupsCanLoadPrevious = true;
    emit duplicateGroupPaginationChanged();
  }
  Q_INVOKABLE void loadPreviousDuplicateGroups()
  {
    m_duplicateGroupsCanLoadPrevious = false;
    m_duplicateGroupsCanLoadMore = true;
    m_duplicateGroupsLoadingMore = true;
    emit duplicateGroupPaginationChanged();
  }
  Q_INVOKABLE void retryDuplicateGroupsLoad()
  {
    ++m_duplicateGroupsLoadRetryRequests;
  }
  void setDuplicateGroupPagination(bool canLoadPrevious, bool canLoadMore, bool loading)
  {
    m_duplicateGroupsCanLoadPrevious = canLoadPrevious;
    m_duplicateGroupsCanLoadMore = canLoadMore;
    m_duplicateGroupsLoadingMore = loading;
    emit duplicateGroupPaginationChanged();
  }
  void setDuplicateGroupsLoadState(
    const int phase, const bool inProgress, QString status = {})
  {
    m_duplicateGroupsLoadPhase = phase;
    m_duplicateGroupsLoadInProgress = inProgress;
    m_duplicateGroupsLoadStatus = std::move(status);
    emit duplicateGroupsLoadStateChanged();
  }
  void setBulkMarkState(const bool inProgress, const QString& pendingGroupKey = {})
  {
    m_bulkMarkInProgress = inProgress;
    m_bulkMarkPendingGroupKey = pendingGroupKey;
    emit bulkMarkStateChanged();
  }
  void setLastScanCommitSummary(QString summary)
  {
    m_lastScanCommitSummary = std::move(summary);
    emit scanCommitSummaryChanged();
  }
  void setMarkedForTrashSummary(const int count, const qint64 bytes)
  {
    m_markedForTrashCount = count;
    m_markedForTrashBytes = bytes;
    emit markedForTrashCountChanged();
  }
  void setSelectedGroupLocationSummary(
    const qint64 fileCount,
    const qint64 locationCount,
    const bool loading = false,
    QString error = {})
  {
    m_selectedGroupFileCount = fileCount;
    m_selectedGroupLocationCount = locationCount;
    m_selectedGroupLocationsLoading = loading;
    m_selectedGroupLocationsError = std::move(error);
    emit selectedGroupChanged();
    emit selectedGroupLocationsChanged();
  }
  void setSelectedGroupDetailsState(
    const bool loading, QString error = {})
  {
    m_selectedGroupDetailsLoading = loading;
    m_selectedGroupDetailsError = std::move(error);
    m_selectedGroupLoadPhase = loading ? 2 : m_selectedGroupDetailsError.isEmpty() ? 0 : 5;
    m_selectedGroupLoadStatus.clear();
    emit selectedGroupDetailsStateChanged();
  }
  Q_INVOKABLE void setSelectedGroupByLocationEnabled(const bool enabled)
  {
    if (m_selectedGroupByLocationEnabled == enabled) return;
    m_selectedGroupByLocationEnabled = enabled;
    emit selectedGroupLocationsChanged();
  }
  Q_INVOKABLE void setSelectedLocationExpanded(
    const QString& locationKey,
    const bool expanded)
  {
    m_lastExpandedLocationKey = locationKey;
    m_lastExpandedLocationValue = expanded;
    m_selectedLocationBuckets.setExpanded(locationKey, expanded);
  }
  Q_INVOKABLE void loadNextSelectedLocationPage(const QString& locationKey)
  {
    m_lastLocationPageRequest = locationKey;
  }
  Q_INVOKABLE void retrySelectedGroupLocations()
  {
    ++m_locationRetryRequests;
  }
  Q_INVOKABLE void retrySelectedGroupDetails()
  {
    ++m_selectedGroupDetailsRetryRequests;
  }
  QString lastExpandedLocationKey() const { return m_lastExpandedLocationKey; }
  bool lastExpandedLocationValue() const { return m_lastExpandedLocationValue; }
  int locationRetryRequests() const { return m_locationRetryRequests; }
  int duplicateGroupsLoadRetryRequests() const { return m_duplicateGroupsLoadRetryRequests; }
  int selectedGroupDetailsRetryRequests() const { return m_selectedGroupDetailsRetryRequests; }
  void setDuplicateGroupMatchingTotal(const qint64 count, const bool known)
  {
    m_matchingDuplicateGroupTotalCount = count;
    m_matchingDuplicateGroupTotalCountKnown = known;
    emit duplicateGroupsChanged();
  }
  void setDuplicateGroupRowCount(const int count)
  {
    const QVariantList previousRows = m_duplicateGroups.rows();
    QVariantList rows;
    for (int index = 0; index < count && !previousRows.isEmpty(); ++index)
    {
      QVariantMap row = previousRows.front().toMap();
      row.insert(QStringLiteral("key"), QStringLiteral("group-%1").arg(index + 1));
      rows.push_back(row);
    }
    m_duplicateGroups.setRows(std::move(rows));
    emit duplicateGroupsChanged();
  }
  void setFirstDuplicateGroupMarkState(const Qt::CheckState state)
  {
    QVariantList rows = m_duplicateGroups.rows();
    if (rows.isEmpty()) return;
    QVariantMap first = rows.front().toMap();
    first.insert(QStringLiteral("groupMarkState"), state);
    rows[0] = first;
    m_duplicateGroups.setRows(std::move(rows));
    emit duplicateGroupsChanged();
  }
  void setFirstDuplicateGroupMediaLabel(const QString& mediaLabel)
  {
    QVariantList rows = m_duplicateGroups.rows();
    if (rows.isEmpty()) return;
    QVariantMap first = rows.front().toMap();
    first.insert(QStringLiteral("mediaLabel"), mediaLabel);
    rows[0] = first;
    m_duplicateGroups.setRows(std::move(rows));
    emit duplicateGroupsChanged();
  }
  Q_INVOKABLE void setVisibleDuplicateGroupKeys(const QStringList& keys, bool visible)
  {
    m_lastVisibleDuplicateGroupKeys = keys;
    m_lastVisibleDuplicateGroupsShown = visible;
    ++m_visibleDuplicateGroupReports;
  }
  QStringList lastVisibleDuplicateGroupKeys() const { return m_lastVisibleDuplicateGroupKeys; }
  bool lastVisibleDuplicateGroupsShown() const { return m_lastVisibleDuplicateGroupsShown; }
  int visibleDuplicateGroupReports() const { return m_visibleDuplicateGroupReports; }
  void setDuplicateGroupsRows(QVariantList rows)
  {
    m_duplicateGroups.setRows(std::move(rows));
    emit duplicateGroupsChanged();
  }
  void setSelectedFilesRows(QVariantList rows)
  {
    m_selectedGroupFileCount = rows.size();
    m_selectedFiles.setRows(std::move(rows));
    m_locationFiles.setRows(m_selectedFiles.rows());
    emit selectedGroupChanged();
    emit selectedFilesChanged();
  }
  Q_INVOKABLE void openFile(const QString& path) const
  {
    m_openedFiles.push_back(path);
  }
  QStringList openedFiles() const { return m_openedFiles; }
  void clearOpenedFiles() { m_openedFiles.clear(); }
  Q_INVOKABLE void openContainingFolder(const QString&) const
  {}
  Q_INVOKABLE void setFileMarkedForTrash(const QString&, bool)
  {}
  Q_INVOKABLE void setGroupMarkedForTrash(const QString& key, bool marked)
  {
    m_lastBulkMarkGroupKey = key;
    m_lastBulkMarkValue = marked;
  }
  Q_INVOKABLE void clearMarkedForTrashInSelection()
  {
    ++m_clearSelectionRequests;
  }
  Q_INVOKABLE void clearMarkedForTrashEverywhere()
  {
    ++m_clearGlobalRequests;
    setMarkedForTrashSummary(0, 0);
    setBulkMarkState(false);
    setGroupVerificationInProgress(false);
  }
  Q_INVOKABLE void autoMarkTrashCandidatesForSelectedGroup()
  {
    ++m_autoMarkRequests;
  }
  int autoMarkRequests() const { return m_autoMarkRequests; }
  Q_INVOKABLE void markAllFilesInSelectedGroup()
  {}
  Q_INVOKABLE void moveMarkedToTrash()
  {}
  Q_INVOKABLE void cancelMoveMarkedToTrash()
  {}
  Q_INVOKABLE void acknowledgeUnresolvedTrashHistory()
  {
    ++m_trashAcknowledgementRequests;
    m_trashHistoryAcknowledgementInProgress = true;
    emit trashRecoveryStateChanged();
  }
  Q_INVOKABLE QString formatBytesForUi(const qint64 bytes) const
  {
    static const QStringList units{
      QStringLiteral("B"),
      QStringLiteral("KB"),
      QStringLiteral("MB"),
      QStringLiteral("GB"),
      QStringLiteral("TB")};
    auto value = static_cast<double>(bytes);
    int unitIndex = 0;
    while (value >= 1024.0 && unitIndex < units.size() - 1)
    {
      value /= 1024.0;
      ++unitIndex;
    }
    if (unitIndex == 0)
    {
      return QStringLiteral("%1 %2").arg(bytes).arg(units.at(unitIndex));
    }
    return QStringLiteral("%1 %2")
      .arg(QString::number(value, 'f', 2))
      .arg(units.at(unitIndex));
  }
  Q_INVOKABLE void openDirectoryIssues(bool includeHistory = false, const QString& scopeLocator = QString())
  {
    m_directoryIssuesOpenedHistory = includeHistory;
    m_directoryIssuesOpenedScope = scopeLocator;
    // Same row schema as AppController::onDirectoryIssuesLoadFinished() publishes, so the test uses
    // the keys the real dialog receives.
    if (m_directoryIssues.rowCount() == 0)
      m_directoryIssues.setRows({QVariantMap{
        {QStringLiteral("id"), 1},
        {QStringLiteral("sessionId"), 4},
        {QStringLiteral("scope"), QStringLiteral("C:/fixture")},
        {QStringLiteral("path"), QStringLiteral("C:/fixture/unreadable")},
        {QStringLiteral("category"), 0},
        {QStringLiteral("categoryLabel"), QStringLiteral("Safe reopen failure")},
        {QStringLiteral("reason"), QStringLiteral("Access denied")},
        {QStringLiteral("firstSeen"), QStringLiteral("2026-07-29 10:00:00")},
        {QStringLiteral("lastSeen"), QStringLiteral("2026-07-29 10:00:00")},
        {QStringLiteral("occurrenceCount"), 1},
        {QStringLiteral("excluded"), false},
        {QStringLiteral("resolution"), 0},
        {QStringLiteral("resolved"), false},
        {QStringLiteral("resolutionLabel"), QString()},
        {QStringLiteral("resolutionTimestamp"), QString()},
        {QStringLiteral("statusLabel"), QStringLiteral("Active, blocks the scan from finishing")},
        {QStringLiteral("retryAvailable"), true},
        {QStringLiteral("restartAvailable"), false},
        {QStringLiteral("failureDetail"), QStringLiteral("native_error=5; operation=reopen")},
       }, QVariantMap{
        {QStringLiteral("id"), 2},
        {QStringLiteral("sessionId"), 4},
        {QStringLiteral("scope"), QStringLiteral("C:/fixture")},
        // A long path, retry history and full timestamps give the densest real row: every metadata
        // line is filled next to a four-action (restartable) action column.
        {QStringLiteral("path"),
         QStringLiteral("C:/fixture/partial/messages/marcelinaRajzer_bdb7474d9f_archive")},
        {QStringLiteral("category"), 2},
        {QStringLiteral("categoryLabel"), QStringLiteral("Incomplete traversal")},
        {QStringLiteral("reason"),
         QStringLiteral("The native directory walk failed again after 3 automatic retries; "
                        "validated entries discovered before the failure were preserved.")},
        {QStringLiteral("firstSeen"), QStringLiteral("2026-07-29 10:01:00")},
        {QStringLiteral("lastSeen"), QStringLiteral("2026-07-29 10:01:00")},
        {QStringLiteral("occurrenceCount"), 1},
        {QStringLiteral("retryCount"), 1},
        {QStringLiteral("lastRetry"), QStringLiteral("2026-07-29 10:02:00")},
        {QStringLiteral("excluded"), false},
        {QStringLiteral("resolution"), 0},
        {QStringLiteral("resolved"), false},
        {QStringLiteral("resolutionLabel"), QString()},
        {QStringLiteral("resolutionTimestamp"), QString()},
        {QStringLiteral("statusLabel"), QStringLiteral("Active, blocks the scan from finishing")},
        {QStringLiteral("retryAvailable"), false},
        {QStringLiteral("restartAvailable"), true},
        {QStringLiteral("failureDetail"), QStringLiteral("native_error=1117; operation=traversal")},
       }});
    emit directoryIssuesChanged();
  }
  Q_INVOKABLE void closeDirectoryIssues() {}
  Q_INVOKABLE void refreshDirectoryIssues(int, int, const QString&, const QString&, int) {}
  Q_INVOKABLE void loadNextDirectoryIssues() {}
  Q_INVOKABLE void loadPreviousDirectoryIssues() {}
  Q_INVOKABLE void requestDirectoryIssueExclusionPreview(
    const qint64 issueId, const QString& path)
  {
    Q_UNUSED(issueId)
    m_pendingDirectoryIssueExclusionPath = path;
    m_directoryIssueExclusionPreviewError.clear();
    emit directoryIssueExclusionPreviewChanged();
    emit directoryIssueExclusionPreviewReady();
  }
  Q_INVOKABLE void retryDirectoryIssue(const qint64 issueId)
  {
    m_lastRetriedDirectoryIssueId = issueId;
    m_lastRetriedDirectoryIssuePath.clear();
    m_directoryIssueRetryInProgress = false;
    emit directoryIssuesChanged();
  }
  Q_INVOKABLE void retryDirectoryIssuesForScope(const QString& scope)
  {
    m_lastRetriedDirectoryIssueScope = scope;
    m_directoryIssueRetryInProgress = false;
    emit directoryIssuesChanged();
  }
  Q_INVOKABLE void restartDirectoryIssueLocation(const qint64 issueId)
  {
    m_lastRestartedDirectoryIssueId = issueId;
    m_directoryIssueRetryInProgress = false;
    emit directoryIssuesChanged();
  }
  Q_INVOKABLE void confirmDirectoryIssueExclusion()
  {
    ++m_directoryIssueExclusionConfirmationCount;
  }
  Q_INVOKABLE void clearDirectoryIssueHistory()
  {
    m_directoryIssues.setRows({});
    emit directoryIssuesChanged();
  }
  Q_INVOKABLE QString formatCountForUi(const qint64 count) const
  {
    return QLocale::system().toString(count);
  }
  Q_INVOKABLE void copyTextToClipboard(const QString& text)
  {
    m_capturedClipboardText = text;
  }
  Q_INVOKABLE void verifyCacheHealth()
  {
    m_cacheHealthVerificationInProgress = true;
    m_cacheHealthPhase = 2;
    m_cacheHealthPhaseLabel = QStringLiteral("Authorizing scope");
    m_cacheHealthLastStarted = QStringLiteral("now");
    emit cacheHealthChanged();
  }
  Q_INVOKABLE void startFullCacheVerification()
  {
    m_cacheVerificationRunId = QStringLiteral("mock-run");
    m_cacheVerificationMode = 1;
    m_cacheVerificationState = 2;
    m_cacheVerificationChecked = 0;
    m_cacheVerificationRemaining = -1;
    m_cacheHealthVerificationInProgress = true;
    emit cacheHealthChanged();
  }
  Q_INVOKABLE void setCacheVerificationTelemetry(
    const int mode,
    const int state,
    const qint64 total,
    const qint64 checked,
    const qint64 remaining,
    const qint64 removed,
    const qint64 changed,
    const qint64 unresolved,
    const qint64 elapsedMs,
    const QString& waitReason,
    const bool savedRunCompatible)
  {
    m_cacheVerificationMode = mode;
    m_cacheVerificationState = state;
    m_cacheVerificationTotal = total;
    m_cacheVerificationChecked = checked;
    m_cacheVerificationRemaining = remaining;
    m_cacheVerificationRemoved = removed;
    m_cacheVerificationChanged = changed;
    m_cacheVerificationUnresolved = unresolved;
    m_cacheVerificationElapsedMs = elapsedMs;
    m_cacheVerificationWaitReason = waitReason;
    m_cacheVerificationSavedRunCompatible = savedRunCompatible;
    m_cacheVerificationRunId = QStringLiteral("mock-run");
    emit cacheHealthChanged();
  }
  Q_INVOKABLE void setCacheHealthLiveState(
    const bool active,
    const int phase,
    QString phaseLabel,
    QString currentScope,
    QString waitReason)
  {
    m_cacheHealthVerificationInProgress = active;
    m_cacheHealthPhase = phase;
    m_cacheHealthPhaseLabel = std::move(phaseLabel);
    m_cacheHealthCurrentScope = std::move(currentScope);
    m_cacheHealthWaitReason = std::move(waitReason);
    emit cacheHealthChanged();
  }
  Q_INVOKABLE void pauseFullCacheVerification()
  {
    m_cacheVerificationState = 4;
    emit cacheHealthChanged();
  }
  Q_INVOKABLE void resumeFullCacheVerification()
  {
    m_cacheVerificationState = 2;
    emit cacheHealthChanged();
  }
  Q_INVOKABLE void cancelFullCacheVerification()
  {
    m_cacheVerificationState = 6;
    m_cacheHealthVerificationInProgress = false;
    emit cacheHealthChanged();
  }
  Q_INVOKABLE void restartFullCacheVerification() { startFullCacheVerification(); }
  Q_INVOKABLE void refreshCacheHealth() { emit cacheHealthChanged(); }
  Q_INVOKABLE void copyCacheHealthSummary() { m_capturedClipboardText = QStringLiteral("Cache health"); }
  Q_INVOKABLE void refreshStorageDiagnostics()
  {
    requestStorageDiagnostics(true);
  }
  Q_INVOKABLE void refreshStorageSummary()
  {
    requestStorageDiagnostics(false);
  }
  Q_INVOKABLE void inspectStorageRetention(qint64 beforeSessionId = 0)
  {
    Q_UNUSED(beforeSessionId);
    ++m_storageRetentionRequests;
    const QString scope = QStringLiteral("D:/fixture/") + QString(180, QLatin1Char('x'));
    m_storageRetention = {
      {QStringLiteral("requested"), true}, {QStringLiteral("available"), true},
      {QStringLiteral("loading"), false}, {QStringLiteral("error"), QString()},
      {QStringLiteral("measuredAtMs"), QDateTime::currentMSecsSinceEpoch()},
      {QStringLiteral("moreAvailable"), true}, {QStringLiteral("nextBeforeSessionId"), 4},
      {QStringLiteral("rows"), QVariantList{QVariantMap{
        {QStringLiteral("createdMs"), QDateTime::currentMSecsSinceEpoch()},
        {QStringLiteral("scopes"), scope},
        {QStringLiteral("moreScopes"), true},
        {QStringLiteral("reason"), QStringLiteral("Unresolved Scan Issues need this data")},
        {QStringLiteral("hasIssues"), true}, {QStringLiteral("canResume"), false},
        {QStringLiteral("issueScope"), scope}}}}
    };
    emit storageDiagnosticsChanged();
  }
  void requestStorageDiagnostics(const bool details)
  {
    if (!canRefreshStorageDiagnostics())
    {
      m_storageDiagnosticsAvailable = false;
      m_storageDiagnosticsUnavailableReason =
        QStringLiteral("Storage diagnostics will refresh when scanning is complete.");
      emit storageDiagnosticsChanged();
      return;
    }
    if (details)
      ++m_storageDiagnosticsRefreshRequests;
    else
      ++m_storageSummaryRefreshRequests;
    m_storageMeasuredAtMs = QDateTime::currentMSecsSinceEpoch();
    emit storageDiagnosticsChanged();
  }
  Q_INVOKABLE void copyStorageDiagnostics()
  {
    ++m_storageDiagnosticsCopyRequests;
    m_capturedClipboardText = QStringLiteral("FS Dedup Cleaner storage diagnostics");
  }
  void setStorageDiagnosticsAvailability(
    const bool available, const qint64 pageSize, const qint64 pageCount)
  {
    m_storageDiagnosticsAvailable = available;
    m_storageDiagnosticsUnavailableReason = available
      ? QString{} : QStringLiteral("Detailed storage diagnostics timed out.");
    m_storagePageSize = pageSize;
    m_storagePageCount = pageCount;
    emit storageDiagnosticsChanged();
  }
  Q_INVOKABLE void resetScanCache()
  {
    m_storageMaintenanceInProgress = true;
    m_storageMaintenanceStage = QStringLiteral("Resetting scan cache");
    emit storageMaintenanceChanged();
  }
  Q_INVOKABLE void acknowledgeScanCacheResetReview()
  {
    setScanCacheResetReviewRequired(false);
  }
  Q_INVOKABLE void optimizeStorage()
  {
    ++m_optimizeStorageRequests;
    m_storageMaintenanceInProgress = true;
    m_canCancelStorageOptimization = true;
    m_storageMaintenanceStage = QStringLiteral("Removing old scan data");
    emit storageMaintenanceChanged();
  }
  Q_INVOKABLE void cancelStorageOptimization()
  {
    if (!m_canCancelStorageOptimization)
      return;
    ++m_cancelStorageOptimizationRequests;
    m_canCancelStorageOptimization = false;
    m_storageMaintenanceStage = QStringLiteral("Stopping after the current safe boundary");
    emit storageMaintenanceChanged();
  }
  void setStorageMaintenanceProgress(
    const bool active, const bool canCancel, const QString& stage,
    const qint64 rows, const qint64 sessions, const qint64 reclaimedBytes,
    const QString& error = {})
  {
    m_storageMaintenanceInProgress = active;
    m_canCancelStorageOptimization = active && canCancel;
    m_storageMaintenanceStage = stage;
    m_storageMaintenanceRowsRemoved = rows;
    m_storageMaintenanceSessionsCleared = sessions;
    m_storageMaintenanceReclaimedBytes = reclaimedBytes;
    m_storageMaintenanceError = error;
    if (!active)
      m_storageLastMaintenanceOutcome = stage;
    emit storageMaintenanceChanged();
  }
  Q_INVOKABLE void setStorageMaintenanceAvailability(
    const bool canReset,
    const QString& resetReason,
    const bool canOptimize,
    const QString& optimizeReason)
  {
    m_canResetScanCache = canReset;
    m_resetScanCacheBlockReason = resetReason;
    m_canOptimizeStorage = canOptimize;
    m_optimizeStorageBlockReason = optimizeReason;
    emit storageMaintenanceChanged();
  }
  Q_INVOKABLE void openCacheHealthScope(const QString& scope) { m_lastOpenedCacheHealthScope = scope; }
  Q_INVOKABLE void validateDatabaseDirectoryUrl(const QUrl& directoryUrl)
  {
    ++m_databaseValidationRequests;
    const QString directory =
      directoryUrl.isLocalFile() ? directoryUrl.toLocalFile() : directoryUrl.toString();
    setDatabaseCandidate(
      QDir(directory).filePath(QStringLiteral("dedup_cache_safe.sqlite")), false, true);
  }
  Q_INVOKABLE void migrateDatabaseToCandidate()
  {
    ++m_databaseMigrationRequests;
    m_databaseStorageOperationInProgress = true;
    m_databaseStorageStage = QStringLiteral("Copying database");
    emit databaseStorageStateChanged();
  }
  Q_INVOKABLE void createFreshDatabaseAtCandidate()
  {
    ++m_freshDatabaseRequests;
    m_databaseStorageOperationInProgress = true;
    m_databaseStorageStage = QStringLiteral("Creating database");
    emit databaseStorageStateChanged();
  }
  Q_INVOKABLE void activateExistingDatabaseCandidate()
  {
    ++m_existingDatabaseRequests;
    m_databaseStorageOperationInProgress = true;
    m_databaseStorageStage = QStringLiteral("Activating database");
    emit databaseStorageStateChanged();
  }
  Q_INVOKABLE void cancelDatabaseStorageOperation()
  {
    ++m_databaseStorageCancellationRequests;
  }
  Q_INVOKABLE void dismissDatabaseCandidate()
  {
    ++m_databaseCandidateDismissals;
    setDatabaseCandidate({}, false, false, {}, 0);
  }
  Q_INVOKABLE void retryDatabaseLocation()
  {
  }
  Q_INVOKABLE void resetSavedSettings()
  {
    ++m_savedSettingsResetRequests;
  }
  Q_INVOKABLE void retrySlowScope(const QString& volumeKeyHex)
  {
    m_lastRetriedSlowVolumeKey = volumeKeyHex;
  }
  Q_INVOKABLE void returnDatabaseToDefault()
  {
    ++m_databaseReturnToDefaultRequests;
  }
  Q_INVOKABLE void dismissDatabaseStorageNotice()
  {
    ++m_databaseStorageNoticeDismissals;
    setDatabaseStorageNotice({});
  }
  Q_INVOKABLE void openDatabaseDirectory()
  {
  }
  Q_INVOKABLE void copyDatabasePath()
  {
  }
  Q_INVOKABLE void setDatabaseStorageMetricsVisible(const bool visible)
  {
    m_databaseStorageMetricsVisible = visible;
  }

  int databaseMigrationRequests() const { return m_databaseMigrationRequests; }
  int freshDatabaseRequests() const { return m_freshDatabaseRequests; }
  int existingDatabaseRequests() const { return m_existingDatabaseRequests; }
  int databaseCandidateDismissals() const { return m_databaseCandidateDismissals; }
  int databaseReturnToDefaultRequests() const { return m_databaseReturnToDefaultRequests; }
  int databaseStorageNoticeDismissals() const { return m_databaseStorageNoticeDismissals; }
  bool databaseStorageMetricsVisible() const { return m_databaseStorageMetricsVisible; }
  int storageDiagnosticsRefreshRequests() const { return m_storageDiagnosticsRefreshRequests; }
  int storageSummaryRefreshRequests() const { return m_storageSummaryRefreshRequests; }
  int storageRetentionRequests() const { return m_storageRetentionRequests; }
  bool directoryIssuesOpenedHistory() const { return m_directoryIssuesOpenedHistory; }
  QString directoryIssuesOpenedScope() const { return m_directoryIssuesOpenedScope; }
  void setStorageMeasuredAtMs(const qint64 value)
  {
    m_storageMeasuredAtMs = value;
    emit storageDiagnosticsChanged();
  }
  int storageDiagnosticsCopyRequests() const { return m_storageDiagnosticsCopyRequests; }
  int optimizeStorageRequests() const { return m_optimizeStorageRequests; }
  int cancelStorageOptimizationRequests() const { return m_cancelStorageOptimizationRequests; }
  QString lastRetriedSlowVolumeKey() const { return m_lastRetriedSlowVolumeKey; }
  QString capturedClipboardText() const { return m_capturedClipboardText; }
  QString lastBulkMarkGroupKey() const { return m_lastBulkMarkGroupKey; }
  bool lastBulkMarkValue() const { return m_lastBulkMarkValue; }
  int clearSelectionRequests() const { return m_clearSelectionRequests; }
  int clearGlobalRequests() const { return m_clearGlobalRequests; }
  int applicationExitRequests() const { return m_applicationExitRequests; }
  int startScanRequests() const { return m_startScanRequests; }
  int restartScanRequests() const { return m_restartScanRequests; }
  int controlledShutdownRequests() const { return m_controlledShutdownRequests; }
  int controlledShutdownCancels() const { return m_controlledShutdownCancels; }

signals:
  void scopesChanged();
  void excludedScopesChanged();
  void enabledScopesChanged();
  void enabledExcludedScopesChanged();
  void quarantinedScopesChanged();
  void scopeStorageInfoChanged();
  void scanningChanged();
  void canEditTrashMarksChanged();
  void databaseInitializingChanged();
  void scanStateChanged();
  void scanStartStateChanged();
  void scanFrontierProgressChanged();
  void scanIndexResetStateChanged();
  void scanCacheResetReviewChanged();
  void progressChanged();
  void scanProgressCountsChanged();
  void scanTelemetryChanged();
  void scanTerminationChanged();
  void scanPlateauDiagnosticsChanged();
  void statusMessageChanged();
  void showingPreviousResultsChanged();
  void partialResultsAvailableChanged();
  void duplicateGroupsChanged();
  void minimumDuplicateCopiesChanged();
  void overviewMetricsChanged();
  void groupSearchQueryChanged();
  void scanCommitSummaryChanged();
  void duplicateGroupPaginationChanged();
  void duplicateGroupsLoadStateChanged();
  void selectedFilesChanged();
  void selectedGroupLocationsChanged();
  void mediaModeChanged();
  void cleanupModeEnabledChanged();
  void groupSortChanged();
  void fileSortChanged();
  void selectedGroupChanged();
  void selectedGroupDetailsStateChanged();
  void bulkMarkStateChanged();
  void scanPausedChanged();
  void scanPauseStateChanged();
  void markedForTrashCountChanged();
  void groupVerificationStateChanged();
  void canMoveMarkedToTrashChanged();
  void trashRecoveryStateChanged();
  void trashOperationInProgressChanged();
  void trashMoveProgressChanged();
  void trashMoveCancellationRequestedChanged();
  void backgroundCleanupInfoChanged();
  void backgroundCleanupInProgressChanged();
  void cacheHealthChanged();
  void recycleCompletionSoundEnabledChanged();
  void themeModeChanged();
  void hashDuringDiscoveryEnabledChanged();
  void directoryIssuesChanged();
  void directoryIssueActionsAllowedChanged();
  void directoryIssueExclusionPreviewChanged();
  void directoryIssueExclusionPreviewReady();
  void databaseStorageStateChanged();
  void minimumFreeDiskSpaceChanged();
  void databaseStorageNoticeChanged();
  void storageDiagnosticsChanged();
  void storageMaintenanceChanged();
  void profileStateChanged();
  void databaseCandidateChanged();
  void exitRequested();
  void shutdownStateChanged();

private:
  QStringList m_scopes{QStringLiteral("C:/fixture")};
  QStringList m_excludedScopes{QStringLiteral("C:/fixture/excluded")};
  QStringList m_enabledScopes{QStringLiteral("C:/fixture")};
  QStringList m_enabledExcludedScopes{QStringLiteral("C:/fixture/excluded")};
  QStringList m_quarantinedScopes;
  QVariantMap m_scopeStorageInfo;
  int m_refreshScopeStorageInfoRequests = 0;
  bool m_scanning = false;
  bool m_databaseInitializing = false;
  QStringList m_closeGuardReasons;
  int m_shutdownPhase = 0;
  QString m_shutdownStatus;
  int m_shutdownWaitOwner = 0;
  QString m_shutdownWaitOwnerLabel;
  QStringList m_shutdownBlockerDetails;
  qint64 m_shutdownElapsedMs = 0;
  bool m_shutdownCancelAvailable = false;
  bool m_shutdownForceExitAvailable = false;
  int m_applicationExitRequests = 0;
  int m_startScanRequests = 0;
  int m_restartScanRequests = 0;
  int m_controlledShutdownRequests = 0;
  int m_controlledShutdownCancels = 0;
  int m_forcedShutdownRequests = 0;
  int m_scanPhase = 0;
  int m_scanKind = 0;
  bool m_canRequestScanStart = true;
  int m_scanStartPhase = 0;
  QString m_scanStartBlockReason;
  bool m_baselineCoverageComplete = false;
  qint64 m_directoriesCompleted = 0;
  qint64 m_directoriesPending = 0;
  QString m_currentScanDirectory;
  qint64 m_currentDirectoryEntriesProcessed = 0;
  qint64 m_currentDirectoryFilesDiscovered = 0;
  qint64 m_changedFilesProcessed = 0;
  qint64 m_changedFilesPending = 0;
  QVariantList m_scanScopeProgress;
  QVariantList m_scanVolumeProgress;
  bool m_hasDeferredScanVolumes = false;
  QString m_deferredScanSummary;
  bool m_scanIndexResetRequired = false;
  bool m_scanIndexResetInProgress = false;
  bool m_scanCacheResetReviewRequired = false;
  qint64 m_scanIndexCacheBytes = 0;
  int m_scanIndexSourceSchemaVersion = 7;
  int m_resetConfirmations = 0;
  double m_progress = 0.0;
  int m_scanProcessed = 0;
  qint64 m_scanChecked = 0;
  qint64 m_scanDisplayChecked = 0;
  bool m_scanDisplayCheckedKnown = true;
  qint64 m_scanProvisionalCheckedCount = 0;
  int m_scanTotal = 0;
  qint64 m_scanDiscoveredCandidates = 0;
  qint64 m_scanPlannedTotal = 0;
  bool m_scanPlannedTotalFinal = false;
  bool m_scanPlannedTotalProvisional = false;
  qint64 m_scanRemainingKnown = 0;
  qint64 m_scanElapsedMs = 0;
  bool m_scanDiscoveryRecentlyMoved = false;
  qint64 m_scanEstimatedRemainingMs = -1;
  bool m_scanEtaStable = false;
  qint64 m_scanValidatedCandidates = 0;
  qint64 m_scanReusedHashes = 0;
  qint64 m_scanContentHashedFiles = 0;
  qint64 m_scanContentHashedBytes = 0;
  int m_scanActiveValidationWorkers = 0;
  QVariantMap m_scanMetadataUtilization;
  double m_scanValidationFilesPerSecond = 0.0;
  double m_scanHashMiBPerSecond = 0.0;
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
  bool m_scanRollingCommitMetricsValid = false;
  double m_scanRollingCommitOverlapPercent = -1.0;
  quint64 m_scanRollingLastCompletedHeadSlotSequence = 0;
  qint64 m_scanRollingValidatorIdleMs = 0;
  qint64 m_scanRollingAdaptiveTargetCandidates = 0;
  qint64 m_scanRollingHeadReservedCandidates = 0;
  qint64 m_scanRollingPreparedReservedCandidates = 0;
  double m_scanRollingCommittedFilesPerSecond = 0.0;
  qint64 m_scanRollingPredictedWalBytes = 0;
  qint64 m_scanRollingPredictedCandidateMemoryBytes = 0;
  QString m_scanRollingAdaptiveDecisionReason;
  qint64 m_scanStageRowsCommitted = 0;
  int m_scanRollingHeadSlotStateCode = 0;
  int m_scanRollingPreparedSlotStateCode = 0;
  int m_scanWaitReason = 0;
  QString m_scanWaitDetail;
  QString m_scanTerminalWaitDetail;
  int m_scanTerminationReason = 0;
  int m_scanCancellationStep = 0;
  quint64 m_scanTelemetryRevision = 0;
  qint64 m_scanProgressSecondsSinceUpdate = 0;
  QString m_scanPlateauReason;
  QString m_statusMessage{QStringLiteral("Ready")};
  QString m_lastScanCommitSummary;
  bool m_showingPreviousResults = false;
  bool m_partialResultsAvailable = false;
  QString m_trashActionBlockReason;
  bool m_canMoveMarkedToTrash = false;
  bool m_trashOperationInProgress = false;
  QStringList m_lastVisibleDuplicateGroupKeys;
  bool m_lastVisibleDuplicateGroupsShown = false;
  int m_visibleDuplicateGroupReports = 0;
  int m_trashMoveProcessed = 0;
  int m_trashMoveTotal = 0;
  QString m_trashMoveStage;
  qint64 m_unresolvedTrashHistoryCount = 0;
  bool m_trashHistoryAcknowledgementInProgress = false;
  int m_trashAcknowledgementRequests = 0;
  VariantListModel m_duplicateGroups;
  int m_minimumDuplicateCopies = 0;
  QVariantMap m_overviewMetrics{
    {QStringLiteral("totalGroupCount"), qint64{0}},
    {QStringLiteral("totalReclaimableBytes"), qint64{0}},
    {QStringLiteral("photoGroupCount"), qint64{0}},
    {QStringLiteral("photoReclaimableBytes"), qint64{0}},
    {QStringLiteral("videoGroupCount"), qint64{0}},
    {QStringLiteral("videoReclaimableBytes"), qint64{0}},
    {QStringLiteral("highCopyGroupCount"), qint64{0}},
    {QStringLiteral("highCopyReclaimableBytes"), qint64{0}},
    {QStringLiteral("valid"), false},
  };
  QString m_groupSearchQuery;
  qint64 m_matchingDuplicateGroupTotalCount = -1;
  bool m_matchingDuplicateGroupTotalCountKnown = true;
  bool m_duplicateGroupsCanLoadMore = false;
  bool m_duplicateGroupsCanLoadPrevious = false;
  bool m_duplicateGroupsLoadingMore = false;
  int m_duplicateGroupsLoadPhase = 0;
  bool m_duplicateGroupsLoadInProgress = false;
  QString m_duplicateGroupsLoadStatus;
  int m_duplicateGroupsLoadRetryRequests = 0;
  VariantListModel m_selectedFiles;
  int m_selectedGroupFileCount = 0;
  bool m_selectedFilesPartial = false;
  int m_markedForTrashCount = 0;
  qint64 m_markedForTrashBytes = 0;
  bool m_selectedGroupByLocationEnabled = false;
  qint64 m_selectedGroupLocationCount = 0;
  bool m_selectedGroupLocationsLoading = false;
  QString m_selectedGroupLocationsError;
  VariantListModel m_locationFiles;
  LocationBucketModel m_selectedLocationBuckets;
  QString m_lastExpandedLocationKey;
  bool m_lastExpandedLocationValue = false;
  QString m_lastLocationPageRequest;
  int m_locationRetryRequests = 0;
  int m_mediaMode = 0;
  bool m_cleanupModeEnabled = false;
  int m_groupSort = 0;
  int m_fileSort = 0;
  QString m_selectedGroupKey;
  bool m_selectedGroupDetailsLoading = false;
  QString m_selectedGroupDetailsError;
  int m_selectedGroupLoadPhase = 0;
  QString m_selectedGroupLoadStatus;
  int m_selectedGroupDetailsRetryRequests = 0;
  bool m_bulkMarkInProgress = false;
  QString m_bulkMarkPendingGroupKey;
  QString m_lastBulkMarkGroupKey;
  bool m_lastBulkMarkValue = false;
  int m_clearSelectionRequests = 0;
  int m_clearGlobalRequests = 0;
  int m_autoMarkRequests = 0;
  mutable QStringList m_openedFiles;
  bool m_groupVerificationInProgress = false;
  bool m_databaseLocationIsDefault = false;
  QString m_capturedClipboardText;
  bool m_scanPaused = false;
  int m_scanPauseState = 0;
  QString m_backgroundCleanupInfo;
  bool m_backgroundCleanupInProgress = false;
  QVariantList m_cacheHealthScopeRows{QVariantMap{{QStringLiteral("scope"), QStringLiteral("C:/fixture")},
                                                  {QStringLiteral("stateLabel"), QStringLiteral("Not verified")},
                                                  {QStringLiteral("checked"), 0},
                                                  {QStringLiteral("unresolved"), 0},
                                                  {QStringLiteral("unavailable"), false}}};
  qint64 m_cacheHealthConfirmedStaleCount = 0;
  qint64 m_cacheHealthChangedCount = 0;
  qint64 m_cacheHealthUnavailableCount = 0;
  qint64 m_cacheHealthUnresolvedCount = 0;
  bool m_cacheHealthVerificationInProgress = false;
  int m_cacheHealthPhase = 0;
  QString m_cacheHealthPhaseLabel = QStringLiteral("Idle");
  QString m_cacheHealthCurrentScope = QStringLiteral("C:/fixture");
  qint64 m_cacheHealthCheckedThisRun = 0;
  QString m_cacheHealthWaitReason;
  QString m_cacheHealthLastStarted;
  QString m_cacheHealthStatus;
  QString m_cacheHealthLastRun;
  QString m_cacheVerificationRunId;
  int m_cacheVerificationMode = 0;
  int m_cacheVerificationState = 0;
  int m_cacheVerificationOrder = 1;
  bool m_cacheVerificationPrioritizeOldest = true;
  bool m_recycleCompletionSoundEnabled = true;
  QString m_themeMode = QStringLiteral("system");
  bool m_hashDuringDiscoveryEnabled = false;
  qint64 m_cacheVerificationTotal = -1;
  qint64 m_cacheVerificationChecked = 0;
  qint64 m_cacheVerificationRemaining = -1;
  qint64 m_cacheVerificationRemoved = 0;
  qint64 m_cacheVerificationChanged = 0;
  qint64 m_cacheVerificationUnresolved = 0;
  qint64 m_cacheVerificationElapsedMs = 0;
  qint64 m_directoryIssueActiveCount = 1;
  qint64 m_directoryIssueHistoryCount = 1;
  QString m_cacheVerificationCurrentScope;
  QString m_cacheVerificationWaitReason;
  bool m_cacheVerificationSavedRunCompatible = false;
  QString m_lastOpenedCacheHealthScope;
  VariantListModel m_directoryIssues;
  QString m_pendingDirectoryIssueExclusionPath;
  QString m_directoryIssueExclusionPreviewError;
  int m_directoryIssueExclusionConfirmationCount = 0;
  bool m_directoryIssueRetryInProgress = false;
  QString m_directoryIssueRetryError;
  qint64 m_lastRetriedDirectoryIssueId = 0;
  qint64 m_lastRestartedDirectoryIssueId = 0;
  QString m_lastRetriedDirectoryIssuePath;
  QString m_lastRetriedDirectoryIssueScope;
  QString m_databasePath{
    QStringLiteral("C:/Users/test/AppData/Local/DedupTools/dedup_cache_safe.sqlite")};
  QString m_databaseDirectory{QStringLiteral("C:/Users/test/AppData/Local/DedupTools")};
  qint64 m_databaseFootprintBytes = 768LL * 1024 * 1024;
  QString m_profileStatePath{
    QStringLiteral("C:/Users/test/AppData/Local/DedupTools/dedup_profile_state.sqlite")};
  QString m_profileStateDirectory{QStringLiteral("C:/Users/test/AppData/Local/DedupTools")};
  qint64 m_profileStateFootprintBytes = 24LL * 1024;
  bool m_profileStateReady = true;
  QString m_profileStateError;
  qint64 m_databaseWalBytes = 0;
  QString m_databaseWalCheckpointStatus;
  QString m_lastRetriedSlowVolumeKey;
  QString m_databaseFilesystem{QStringLiteral("NTFS")};
  qint64 m_databaseFreeBytes = 64LL * 1024 * 1024 * 1024;
  bool m_databaseFreeBytesValid = true;
  qint64 m_minimumFreeDiskSpaceBytes = 5LL * 1024 * 1024 * 1024;
  bool m_databaseStorageMetricsVisible = false;
  QString m_inactiveDatabaseBackupPath;
  QString m_databaseStorageNotice;
  bool m_databaseStorageOperationInProgress = false;
  int m_databaseStoragePhase = 0;
  QString m_databaseStorageStage;
  double m_databaseStorageProgress = 0.0;
  QString m_databaseStorageError;
  bool m_databaseStorageCancellable = false;
  bool m_canChangeDatabaseLocation = true;
  QString m_databaseLocationBlockReason;
  bool m_storageDiagnosticsLoading = false;
  bool m_storageDiagnosticsAvailable = true;
  QString m_storageDiagnosticsUnavailableReason;
  qint64 m_storageMainBytes = 768LL * 1024 * 1024;
  qint64 m_storageWalBytes = 0;
  qint64 m_storageShmBytes = 32 * 1024;
  qint64 m_storageJournalBytes = 0;
  qint64 m_storagePageSize = 4096;
  qint64 m_storagePageCount = 196608;
  qint64 m_storageFreelistPages = 4096;
  qint64 m_storageAllocatedBytes = 768LL * 1024 * 1024;
  qint64 m_storageReclaimableBytes = 16LL * 1024 * 1024;
  qint64 m_storageDiscoverySessions = 3;
  qint64 m_storageResumableSessions = 1;
  qint64 m_storageRetiredSessions = 2;
  qint64 m_storageDiscoverySpoolRows = 0;
  qint64 m_storageDiscoveryFileRows = 1000;
  qint64 m_storageDiscoveryDirectoryRows = 100;
  qint64 m_storageValidationStateRows = 1000;
  qint64 m_storageCanonicalFileRows = 1000;
  QVariantList m_storageLargestObjects{
    QVariantMap{{QStringLiteral("name"), QStringLiteral("files")},
                {QStringLiteral("type"), QStringLiteral("table")},
                {QStringLiteral("bytes"), 512LL * 1024 * 1024},
                {QStringLiteral("rows"), 1000}}};
  QString m_storageObjectBreakdownError;
  QString m_storageDiagnosticsError;
  bool m_storageMaintenanceInProgress = false;
  bool m_canCancelStorageOptimization = false;
  qint64 m_storageMaintenanceRowsRemoved = 0;
  qint64 m_storageMaintenanceSessionsCleared = 0;
  qint64 m_storageMaintenanceReclaimedBytes = 0;
  QString m_storageMaintenanceStage;
  QString m_storageMaintenanceError;
  QString m_storageLastMaintenanceOutcome{QStringLiteral("No storage maintenance has run in this session.")};
  bool m_canResetScanCache = true;
  QString m_resetScanCacheBlockReason;
  bool m_canOptimizeStorage = true;
  QString m_optimizeStorageBlockReason;
  int m_storageDiagnosticsRefreshRequests = 0;
  int m_storageSummaryRefreshRequests = 0;
  qint64 m_storageMeasuredAtMs = 0;
  int m_storageRetentionRequests = 0;
  bool m_directoryIssuesOpenedHistory = false;
  QString m_directoryIssuesOpenedScope;
  QVariantMap m_storageRetention{
    {QStringLiteral("requested"), false}, {QStringLiteral("available"), false},
    {QStringLiteral("loading"), false}, {QStringLiteral("error"), QString()},
    {QStringLiteral("measuredAtMs"), 0}, {QStringLiteral("moreAvailable"), false},
    {QStringLiteral("nextBeforeSessionId"), 0}, {QStringLiteral("rows"), QVariantList{}}};
  int m_storageDiagnosticsCopyRequests = 0;
  int m_optimizeStorageRequests = 0;
  int m_cancelStorageOptimizationRequests = 0;
  QString m_candidateDatabasePath;
  bool m_candidateDatabaseExists = false;
  bool m_candidateDatabaseValid = false;
  QString m_candidateDatabaseWarning;
  qint64 m_candidateDatabaseRequiredBytes = 0;
  bool m_candidateDatabaseMigrationAllowed = false;
  bool m_candidateDatabaseFreshAllowed = false;
  qint64 m_candidateDatabaseMigrationRequiredBytes = 0;
  qint64 m_candidateDatabaseFreshRequiredBytes = 0;
  int m_databaseValidationRequests = 0;
  int m_databaseMigrationRequests = 0;
  int m_freshDatabaseRequests = 0;
  int m_existingDatabaseRequests = 0;
  int m_databaseStorageCancellationRequests = 0;
  int m_databaseCandidateDismissals = 0;
  int m_databaseReturnToDefaultRequests = 0;
  int m_savedSettingsResetRequests = 0;
  int m_databaseStorageNoticeDismissals = 0;
};

class MockTrayController final : public QObject
{
  Q_OBJECT
  Q_PROPERTY(
    bool minimizeToTray READ minimizeToTray WRITE setMinimizeToTray NOTIFY minimizeToTrayChanged)
  Q_PROPERTY(bool trayAvailable READ trayAvailable NOTIFY trayAvailableChanged)

public:
  bool minimizeToTray() const
  {
    return m_minimizeToTray;
  }
  bool trayAvailable() const
  {
    return m_trayAvailable;
  }
  void setMinimizeToTray(bool enabled)
  {
    if (m_minimizeToTray == enabled) return;
    m_minimizeToTray = enabled;
    emit minimizeToTrayChanged();
  }

  Q_INVOKABLE void prepareForClose()
  {}
  Q_INVOKABLE bool hideToTray()
  {
    ++m_hideToTrayRequests;
    return m_minimizeToTray && m_trayAvailable;
  }
  Q_INVOKABLE void restoreWindow()
  { ++m_restoreWindowRequests; }

  void setTrayAvailable(const bool available)
  {
    if (m_trayAvailable == available) return;
    m_trayAvailable = available;
    emit trayAvailableChanged();
  }
  int hideToTrayRequests() const { return m_hideToTrayRequests; }
  int restoreWindowRequests() const { return m_restoreWindowRequests; }

signals:
  void minimizeToTrayChanged();
  void trayAvailableChanged();
  void exitRequested();

private:
  bool m_minimizeToTray = false;
  bool m_trayAvailable = false;
  int m_hideToTrayRequests = 0;
  int m_restoreWindowRequests = 0;
};

class StubThumbnailProvider final : public QQuickImageProvider
{
public:
  StubThumbnailProvider() : QQuickImageProvider(QQuickImageProvider::Image)
  {}

  QImage requestImage(const QString&, QSize* size, const QSize& requestedSize) override
  {
    const QSize resultSize = requestedSize.isValid() ? requestedSize : QSize(64, 64);
    if (size != nullptr) *size = resultSize;
    QImage image(resultSize, QImage::Format_ARGB32_Premultiplied);
    image.fill(QColorConstants::Svg::teal);
    return image;
  }
};

struct UiFixture
{
  MockAppController controller;
  MockTrayController trayController;
  QQmlApplicationEngine engine;
  QStringList warnings;

  UiFixture()
  {
    engine.addImageProvider(QStringLiteral("thumbs"), new StubThumbnailProvider());
    engine.rootContext()->setContextProperty(QStringLiteral("appController"), &controller);
    engine.rootContext()->setContextProperty(QStringLiteral("trayController"), &trayController);
    QObject::connect(
      &trayController,
      &MockTrayController::exitRequested,
      &controller,
      &MockAppController::requestApplicationExit);
    QObject::connect(
      &engine, &QQmlApplicationEngine::warnings, &engine, [this](const QList<QQmlError>& errors) {
        for (const QQmlError& error : errors)
          warnings.push_back(error.toString());
      });
  }

  QQuickWindow* load()
  {
    engine.loadFromModule(QStringLiteral("DedupApp"), QStringLiteral("Main"));
    if (engine.rootObjects().size() != 1) return nullptr;
    return qobject_cast<QQuickWindow*>(engine.rootObjects().constFirst());
  }
};

QObject* findVisualChild(QQuickItem* root, const QString& objectName)
{
  if (root == nullptr) return nullptr;
  if (root->objectName() == objectName) return root;
  for (QQuickItem* child : root->childItems())
  {
    if (QObject* match = findVisualChild(child, objectName); match != nullptr) return match;
  }
  return nullptr;
}

QObject* findRequired(QObject* root, const char* objectName)
{
  if (root == nullptr) return nullptr;
  const QString requestedName = QString::fromLatin1(objectName);
  if (
    QObject* match = root->findChild<QObject*>(requestedName, Qt::FindChildrenRecursively);
    match != nullptr)
    return match;
  auto* window = qobject_cast<QQuickWindow*>(root);
  return window != nullptr ? findVisualChild(window->contentItem(), requestedName) : nullptr;
}

bool popupIsCenteredAndClamped(QObject* popup)
{
  if (popup == nullptr || !popup->property("visible").toBool()) return false;
  QObject* visualParent = popup->property("parent").value<QObject*>();
  if (visualParent == nullptr) return false;

  const qreal parentWidth = visualParent->property("width").toReal();
  const qreal parentHeight = visualParent->property("height").toReal();
  const qreal width = popup->property("width").toReal();
  const qreal height = popup->property("height").toReal();
  const qreal x = popup->property("x").toReal();
  const qreal y = popup->property("y").toReal();
  const qreal expectedX = qMax<qreal>(0, qRound((parentWidth - width) / 2.0));
  const qreal expectedY = qMax<qreal>(0, qRound((parentHeight - height) / 2.0));

  return width >= 0 && height >= 0 && x >= 0 && y >= 0
         && width <= qMax<qreal>(0, parentWidth - 32) + 1
         && height <= qMax<qreal>(0, parentHeight - 32) + 1
         && x + width <= parentWidth + 1 && y + height <= parentHeight + 1
          && qAbs(x - expectedX) <= 1 && qAbs(y - expectedY) <= 1;
}

QRectF itemRectIn(QQuickItem* item, QQuickItem* ancestor)
{
  if (item == nullptr || ancestor == nullptr) return {};
  const QPointF topLeft = item->mapToItem(ancestor, QPointF(0, 0));
  return QRectF(topLeft, QSizeF(item->width(), item->height()));
}

bool itemsOverlap(QQuickItem* first, QQuickItem* second, QQuickItem* ancestor)
{
  const QRectF firstRect = itemRectIn(first, ancestor);
  const QRectF secondRect = itemRectIn(second, ancestor);
  return firstRect.intersects(secondRect);
}

QString warningReport(const QStringList& warnings)
{
  return warnings.isEmpty() ? QString() : warnings.join(u'\n');
}

}  // namespace

class QmlUiContractTests final : public QObject
{
  Q_OBJECT

private slots:
  void moduleLoadsWithoutWarnings()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    QCoreApplication::processEvents();
    QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
    QCOMPARE(window->objectName(), QStringLiteral("appWindow"));
  }

  void stableObjectAndAccessibilityContract()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));

    constexpr const char* requiredObjects[] = {
      "titleCommandBar",
      "operationStrip",
      "operationStripDetailsButton",
      "scanDetailsDialog",
      "scanDetailsFlickable",
      "scanDetailsVerticalScrollBar",
      "scanOverviewGrid",
      "latestCommittedResultCard",
      "copyScanDiagnosticsButton",
      "applicationExitGuardDialog",
      "controlledShutdownDialog",
      "controlledShutdownStatusText",
      "controlledShutdownWaitOwnerText",
      "controlledShutdownElapsedText",
      "controlledShutdownBlockerDetails",
      "keepAppOpenDuringShutdownButton",
      "forceApplicationExitButton",
      "forceApplicationExitDialog",
      "keepWaitingForSafeExitButton",
      "confirmForceApplicationExitButton",
      "restartScanConfirmDialog",
      "keepScanProgressButton",
      "confirmRestartScanButton",
      "navigationRail",
      "navOverviewButton",
      "navReviewButton",
      "navLocationsButton",
      "navHealthButton",
      "locationsPage",
      "healthPage",
      "healthIssuesCard",
      "healthCacheCard",
      "healthScanDetailsCard",
      "healthTrashRecoveryCard",
      "healthOpenIssuesButton",
      "healthOpenCacheButton",
      "healthOpenScanDetailsButton",
      "healthOpenTrashRecoveryButton",
      "statusPillButton",
      "cacheHealthDialog",
      "verifyCacheHealthButton",
      "refreshCacheHealthButton",
      "copyCacheHealthButton",
      "cacheVerificationTelemetryPanel",
      "cacheVerificationModeText",
      "cacheVerificationRunStatusText",
      "cacheVerificationOutcomeText",
      "cacheVerificationTelemetryBoundaryText",
      "cacheVerificationResumeStatusText",
      "cacheHealthVerificationModeText",
      "scanIndexResetDialog",
      "resetScanIndexButton",
      "settingsButton",
      "settingsDialog",
      "settingsNavAppearance",
      "settingsNavGeneral",
      "settingsNavScanning",
      "settingsNavStorage",
      "minimizeToTrayCheckBox",
      "recycleCompletionSoundCheckBox",
      "hashDuringDiscoveryCheckBox",
      "minimumFreeDiskSpaceSlider",
      "minimumFreeDiskSpaceField",
      "profileConfigurationSectionHeader",
      "profileConfigurationCard",
      "settingsProfileStatePathText",
      "settingsProfileStateDirectoryText",
      "settingsProfileStateFootprintText",
      "settingsProfileStateStatusText",
      "scanCacheLocationReviewBanner",
      "reviewScanCacheLocationButton",
      "scanCacheStorageSectionHeader",
      "settingsDatabasePathText",
      "settingsDatabaseDirectoryText",
      "settingsDatabaseFootprintText",
      "settingsDatabaseFilesystemText",
      "settingsDatabaseFreeSpaceText",
      "settingsDatabaseStatusText",
      "storageMaintenanceCard",
      "storageMainBytesText",
      "storageSidecarsText",
      "storagePagesText",
      "storageSessionsText",
      "storageCacheRowsText",
      "storageLargestObjectsText",
      "refreshStorageDiagnosticsButton",
      "copyStorageDiagnosticsButton",
      "resetScanCacheButton",
      "optimizeStorageButton",
      "storageMaintenanceBlockReasonText",
      "storageMaintenanceStatusText",
      "resetScanCacheDialog",
      "cacheHealthResetScanCacheDialog",
      "copyDatabasePathButton",
      "openDatabaseDirectoryButton",
      "changeDatabaseLocationButton",
      "databaseDecisionDialog",
      "migrateDatabaseButton",
      "createFreshDatabaseButton",
      "useExistingDatabaseButton",
      "reviewPage",
      "reviewHorizontalSplitView",
      "stagingDock",
      "reviewViewModeToggle",
      "resultsPaneSplitterHandle",
      "includedScopesList",
      "excludedScopesList",
      "includedScopeToggle_0",
      "excludedScopeToggle_0",
      "prioritizeLargestFilesCard",
      "locationsCleanupModeToggle",
      "skippedFoldersToggleButton",
      "skippedFoldersCountBadge",
      "duplicateGroupsSectionHeader",
      "minimumDuplicateCopiesField",
      "clearMinimumDuplicateCopiesButton",
      "minimumDuplicateCopiesError",
      "duplicateGroupPaginationBar",
      "duplicateGroupPaginationSummary",
      "duplicateGroupsLoadBanner",
      "duplicateGroupsLoadStatusText",
      "retryDuplicateGroupsLoadButton",
      "groupsListView",
      "groupsGridView",
      "loadPreviousDuplicateGroupsButton",
      "loadMoreDuplicateGroupsButton",
      "selectedFilesSafetyText",
      "selectedGroupDetailsStateBanner",
      "selectedGroupDetailsStatusText",
      "retrySelectedGroupDetailsButton",
      "selectedFilesView",
      "groupInspectorPane",
      "quickLookOverlay",
      "startScanButton",
      "restartScanButton",
      "pauseResumeButton",
      "cancelScanButton",
      "trashButton",
    };
    for (const char* name : requiredObjects)
    {
      QVERIFY2(
        findRequired(window, name) != nullptr,
        qPrintable(QStringLiteral("Missing objectName: %1").arg(QString::fromLatin1(name))));
    }

    constexpr const char* accessibleControls[] = {
      "startScanButton",
      "restartScanButton",
      "pauseResumeButton",
      "cancelScanButton",
      "trashButton",
      "settingsButton",
      "statusPillButton",
      "navOverviewButton",
      "navReviewButton",
      "navLocationsButton",
      "navHealthButton",
      "healthOpenIssuesButton",
      "healthOpenCacheButton",
      "healthOpenScanDetailsButton",
      "healthOpenTrashRecoveryButton",
      "resultsPaneSplitterHandle",
      "includedScopeToggle_0",
      "excludedScopeToggle_0",
      "locationsCleanupModeToggle",
      "skippedFoldersToggleButton"};
    for (const char* name : accessibleControls)
    {
      QObject* control = findRequired(window, name);
      QVERIFY(control != nullptr);
      QAccessibleInterface* accessible = QAccessible::queryAccessibleInterface(control);
      QVERIFY2(
        accessible != nullptr,
        qPrintable(QStringLiteral("No accessible interface: %1").arg(QString::fromLatin1(name))));
      QVERIFY2(
        !accessible->text(QAccessible::Name).trimmed().isEmpty(),
        qPrintable(QStringLiteral("Missing accessible name: %1").arg(QString::fromLatin1(name))));
      QVERIFY2(
        accessible->role() != QAccessible::NoRole,
        qPrintable(QStringLiteral("Missing accessible role: %1").arg(QString::fromLatin1(name))));
    }

    QObject* statusPillButton = findRequired(window, "statusPillButton");
    QVERIFY(statusPillButton != nullptr);
    QCOMPARE(statusPillButton->property("text").toString(), QStringLiteral("1 issue"));
    QAccessibleInterface* statusPillAccessible =
      QAccessible::queryAccessibleInterface(statusPillButton);
    QVERIFY(statusPillAccessible != nullptr);
    QCOMPARE(statusPillAccessible->text(QAccessible::Name), QStringLiteral("1 issue"));
    QCOMPARE(
      statusPillAccessible->text(QAccessible::Description),
      QStringLiteral("Open scan problems"));

    fixture.controller.setDirectoryIssueCounts(2, 2);
    QTRY_COMPARE(statusPillButton->property("text").toString(), QStringLiteral("2 issues"));
    fixture.controller.setDirectoryIssueCounts(1, 1);
    QTRY_COMPARE(statusPillButton->property("text").toString(), QStringLiteral("1 issue"));

    QObject* healthOpenIssuesButton = findRequired(window, "healthOpenIssuesButton");
    QVERIFY(healthOpenIssuesButton != nullptr);
    QAccessibleInterface* healthIssuesAccessible =
      QAccessible::queryAccessibleInterface(healthOpenIssuesButton);
    QVERIFY(healthIssuesAccessible != nullptr);
    QCOMPARE(
      healthIssuesAccessible->text(QAccessible::Description),
      QStringLiteral("See files and folders that couldn't be checked"));
  }

  void recycleCompletionSoundCheckBoxTogglesControllerSetting()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QTest::qWait(100);

    QObject* settingsButton = findRequired(window, "settingsButton");
    QObject* settingsDialog = findRequired(window, "settingsDialog");
    QObject* checkBox = findRequired(window, "recycleCompletionSoundCheckBox");
    QVERIFY(settingsButton != nullptr);
    QVERIFY(settingsDialog != nullptr);
    QVERIFY(checkBox != nullptr);

    QVERIFY(QMetaObject::invokeMethod(settingsButton, "click"));
    QTRY_VERIFY(settingsDialog->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(findRequired(window, "settingsNavGeneral"), "click"));
    QTRY_COMPARE(settingsDialog->property("activeCategoryIndex").toInt(), 1);
    QVERIFY(fixture.controller.recycleCompletionSoundEnabled());
    QVERIFY(checkBox->property("checked").toBool());

    auto* checkBoxItem = qobject_cast<QQuickItem*>(checkBox);
    QVERIFY(checkBoxItem != nullptr);
    checkBoxItem->forceActiveFocus();
    QTRY_VERIFY(checkBoxItem->hasActiveFocus());
    QTest::keyClick(window, Qt::Key_Space);
    QTRY_VERIFY(!fixture.controller.recycleCompletionSoundEnabled());
    QVERIFY(!checkBox->property("checked").toBool());

    fixture.controller.setRecycleCompletionSoundEnabled(true);
    QTRY_VERIFY(checkBox->property("checked").toBool());
  }

  void hashDuringDiscoveryCheckBoxIsOptInAndLockedDuringScans()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QTest::qWait(100);

    QObject* settingsButton = findRequired(window, "settingsButton");
    QObject* settingsDialog = findRequired(window, "settingsDialog");
    QObject* checkBox = findRequired(window, "hashDuringDiscoveryCheckBox");
    QVERIFY(settingsButton != nullptr);
    QVERIFY(settingsDialog != nullptr);
    QVERIFY(checkBox != nullptr);

    QVERIFY(QMetaObject::invokeMethod(settingsButton, "click"));
    QTRY_VERIFY(settingsDialog->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(findRequired(window, "settingsNavScanning"), "click"));
    QTRY_COMPARE(settingsDialog->property("activeCategoryIndex").toInt(), 2);
    // Default: find every file first, then check.
    QVERIFY(!fixture.controller.hashDuringDiscoveryEnabled());
    QVERIFY(!checkBox->property("checked").toBool());
    QVERIFY(checkBox->property("enabled").toBool());
    QCOMPARE(
      checkBox->property("text").toString(), QStringLiteral("Check files while still finding them"));

    auto* checkBoxItem = qobject_cast<QQuickItem*>(checkBox);
    QVERIFY(checkBoxItem != nullptr);
    checkBoxItem->forceActiveFocus();
    QTRY_VERIFY(checkBoxItem->hasActiveFocus());
    QTest::keyClick(window, Qt::Key_Space);
    QTRY_VERIFY(fixture.controller.hashDuringDiscoveryEnabled());
    QVERIFY(checkBox->property("checked").toBool());

    // A running scan keeps the order it started with.
    fixture.controller.setScanning(true);
    QTRY_VERIFY(!checkBox->property("enabled").toBool());
    fixture.controller.setScanning(false);
    QTRY_VERIFY(checkBox->property("enabled").toBool());

    fixture.controller.setHashDuringDiscoveryEnabled(false);
    QTRY_VERIFY(!checkBox->property("checked").toBool());
  }

  void minimumFreeDiskSpaceSliderAndInputSynchronizeAndGateStartResume()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QTest::qWait(100);

    QObject* settingsButton = findRequired(window, "settingsButton");
    QObject* settingsDialog = findRequired(window, "settingsDialog");
    QObject* startScanButton = findRequired(window, "startScanButton");
    QObject* restartScanButton = findRequired(window, "restartScanButton");
    QObject* pauseResumeButton = findRequired(window, "pauseResumeButton");
    QObject* operationStrip = findRequired(window, "operationStrip");
    QVERIFY(settingsButton != nullptr);
    QVERIFY(settingsDialog != nullptr);
    QVERIFY(startScanButton != nullptr);
    QVERIFY(restartScanButton != nullptr);
    QVERIFY(pauseResumeButton != nullptr);
    QVERIFY(operationStrip != nullptr);

    QVERIFY(QMetaObject::invokeMethod(settingsButton, "click"));
    QTRY_VERIFY(settingsDialog->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(findRequired(window, "settingsNavStorage"), "click"));
    QTRY_COMPARE(settingsDialog->property("activeCategoryIndex").toInt(), 3);

    QObject* slider = findRequired(window, "minimumFreeDiskSpaceSlider");
    QObject* field = findRequired(window, "minimumFreeDiskSpaceField");
    QObject* unitText = findRequired(window, "minimumFreeDiskSpaceUnitText");
    QObject* settingsContent = findRequired(window, "settingsContent");
    QObject* errorText = findRequired(window, "minimumFreeDiskSpaceErrorText");
    QObject* lowWarningText = findRequired(window, "minimumFreeDiskSpaceLowWarningText");
    QObject* freeSpaceToolTip = settingsDialog->findChild<QObject*>(
      QStringLiteral("settingsFreeSpaceToolTip"));
    QVERIFY(slider != nullptr);
    QVERIFY(field != nullptr);
    QVERIFY(unitText != nullptr);
    QVERIFY(settingsContent != nullptr);
    QVERIFY(errorText != nullptr);
    QVERIFY(lowWarningText != nullptr);
    QVERIFY(freeSpaceToolTip != nullptr);

    // Layout contract: slider + manual field + "GB" unit must fit inside settingsFlickable and
    // fully clear the vertical scrollbar.
    QObject* settingsFlickable = findRequired(window, "settingsFlickable");
    QObject* verticalScrollBar = findRequired(window, "settingsVerticalScrollBar");
    auto* flickableItem = qobject_cast<QQuickItem*>(settingsFlickable);
    auto* unitItem = qobject_cast<QQuickItem*>(unitText);
    auto* fieldItem = qobject_cast<QQuickItem*>(field);
    auto* scrollBarItem = qobject_cast<QQuickItem*>(verticalScrollBar);
    QVERIFY(flickableItem != nullptr);
    QVERIFY(unitItem != nullptr);
    QVERIFY(fieldItem != nullptr);
    QVERIFY(scrollBarItem != nullptr);
    const QRectF unitRect = itemRectIn(unitItem, flickableItem);
    const double availableRight = flickableItem->width() - scrollBarItem->implicitWidth();
    QVERIFY2(
      unitRect.right() <= availableRight,
      qPrintable(QStringLiteral(
                   "Minimum free disk space row collides with scrollbar: unitRight=%1, availableRight=%2")
                   .arg(unitRect.right())
                   .arg(availableRight)));
    QVERIFY(fieldItem->width() >= 70.0);

    // Accessibility interfaces on slider and manual input.
    for (QObject* control : {slider, field})
    {
      QAccessibleInterface* iface = QAccessible::queryAccessibleInterface(control);
      QVERIFY(iface != nullptr);
      QVERIFY(!iface->text(QAccessible::Name).isEmpty());
      QVERIFY(!iface->text(QAccessible::Description).isEmpty());
    }

    // Initial state: default 5 GB, no error or low-space warning, dynamic tooltip.
    QCOMPARE(slider->property("value").toDouble(), 5.0);
    QCOMPARE(field->property("text").toString(), QStringLiteral("5"));
    QVERIFY(qFuzzyCompare(fixture.controller.minimumFreeDiskSpaceGiB(), 5.0));
    QVERIFY(!errorText->property("visible").toBool());
    QVERIFY(!lowWarningText->property("visible").toBool());
    QVERIFY(freeSpaceToolTip->property("text").toString().contains(
      fixture.controller.formatBytesForUi(fixture.controller.minimumFreeDiskSpaceBytes())));
    QVERIFY(!freeSpaceToolTip->property("text").toString().contains(QStringLiteral("5 GiB")));

    // Moving the slider updates field and controller immediately.
    slider->setProperty("value", 12.0);
    QVERIFY(QMetaObject::invokeMethod(slider, "moved"));
    QCOMPARE(field->property("text").toString(), QStringLiteral("12"));
    QVERIFY(qFuzzyCompare(fixture.controller.minimumFreeDiskSpaceGiB(), 12.0));

    // Manual text input with European comma decimal moves slider live and commits after debounce.
    field->setProperty("text", QStringLiteral("1,5"));
    QVERIFY(QMetaObject::invokeMethod(field, "textEdited"));
    QCOMPARE(slider->property("value").toDouble(), 1.5);
    QVERIFY(!errorText->property("visible").toBool());
    QTRY_COMPARE_WITH_TIMEOUT(fixture.controller.minimumFreeDiskSpaceGiB(), 1.5, 1000);

    // Manual values outside the 1-50 GB slider clamp the slider visually without overwriting the saved value.
    field->setProperty("text", QStringLiteral("120"));
    QVERIFY(QMetaObject::invokeMethod(field, "textEdited"));
    QCOMPARE(slider->property("value").toDouble(), 50.0);
    QVERIFY(QMetaObject::invokeMethod(field, "accepted"));
    QVERIFY(qFuzzyCompare(fixture.controller.minimumFreeDiskSpaceGiB(), 120.0));
    QCOMPARE(slider->property("value").toDouble(), 50.0);
    QCOMPARE(field->property("text").toString(), QStringLiteral("120"));

    field->setProperty("text", QStringLiteral("0.5"));
    QVERIFY(QMetaObject::invokeMethod(field, "textEdited"));
    QCOMPARE(slider->property("value").toDouble(), 1.0);
    QVERIFY(QMetaObject::invokeMethod(field, "accepted"));
    QVERIFY(qFuzzyCompare(fixture.controller.minimumFreeDiskSpaceGiB(), 0.5));
    QCOMPARE(slider->property("value").toDouble(), 1.0);
    QCOMPARE(field->property("text").toString(), QStringLiteral("0.5"));

    // Invalid input shows an inline error and keeps the last saved threshold.
    field->setProperty("text", QStringLiteral("0.1"));
    QVERIFY(QMetaObject::invokeMethod(field, "textEdited"));
    QVERIFY(errorText->property("visible").toBool());
    QVERIFY(qFuzzyCompare(fixture.controller.minimumFreeDiskSpaceGiB(), 0.5));

    field->setProperty("text", QStringLiteral("abc"));
    QVERIFY(QMetaObject::invokeMethod(field, "textEdited"));
    QVERIFY(errorText->property("visible").toBool());
    QVERIFY(qFuzzyCompare(fixture.controller.minimumFreeDiskSpaceGiB(), 0.5));

    // Closing Settings within < 300ms flushes pending debounced edit synchronously
    // (before FluentWinUI3's 167 ms exit transition finishes).
    field->setProperty("text", QStringLiteral("25"));
    QVERIFY(QMetaObject::invokeMethod(field, "textEdited"));
    QVERIFY(!errorText->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(settingsDialog, "close"));
    QVERIFY(qFuzzyCompare(fixture.controller.minimumFreeDiskSpaceGiB(), 25.0));
    QTRY_VERIFY(!settingsDialog->property("visible").toBool());

    // With Settings closed and free space below the limit, OperationStrip shows the low-space
    // warning in the main window next to disabled Start/Restart buttons.
    constexpr qint64 kGiB = 1024LL * 1024LL * 1024LL;
    fixture.controller.setDatabaseFreeBytes(10 * kGiB);
    QTRY_VERIFY(operationStrip->property("visible").toBool());
    QCOMPARE(operationStrip->property("tone").toString(), QStringLiteral("warning"));
    QVERIFY(operationStrip->property("detail")
              .toString()
              .contains(QStringLiteral("Not enough free disk space")));
    QTRY_VERIFY(!startScanButton->property("enabled").toBool());
    QTRY_VERIFY(!restartScanButton->property("enabled").toBool());

    // Reopen and verify live inline warning and immediate recovery.
    QVERIFY(QMetaObject::invokeMethod(settingsButton, "click"));
    QTRY_VERIFY(settingsDialog->property("visible").toBool());
    QCOMPARE(field->property("text").toString(), QStringLiteral("25"));
    QCOMPARE(slider->property("value").toDouble(), 25.0);
    QTRY_VERIFY(lowWarningText->property("visible").toBool());

    // Lowering slider below free space immediately clears warning and re-enables start/restart.
    slider->setProperty("value", 8.0);
    QVERIFY(QMetaObject::invokeMethod(slider, "moved"));
    QTRY_VERIFY(!lowWarningText->property("visible").toBool());
    QTRY_VERIFY(!operationStrip->property("visible").toBool());
    QTRY_VERIFY(startScanButton->property("enabled").toBool());
    QTRY_VERIFY(restartScanButton->property("enabled").toBool());

    // Paused scan resume button disables/enables immediately and OperationStrip explains why.
    fixture.controller.setScanning(true);
    fixture.controller.setScanPauseStateForTesting(2);
    QTRY_VERIFY(pauseResumeButton->property("enabled").toBool());

    slider->setProperty("value", 15.0);
    QVERIFY(QMetaObject::invokeMethod(slider, "moved"));
    QTRY_VERIFY(!pauseResumeButton->property("enabled").toBool());
    QVERIFY(pauseResumeButton->property("accessibleDescription")
              .toString()
              .contains(QStringLiteral("Not enough free disk space")));
    QTRY_COMPARE(operationStrip->property("tone").toString(), QStringLiteral("warning"));
    QTRY_VERIFY(operationStrip->property("detail")
                  .toString()
                  .contains(QStringLiteral("Not enough free disk space")));

    slider->setProperty("value", 5.0);
    QVERIFY(QMetaObject::invokeMethod(slider, "moved"));
    QTRY_VERIFY(pauseResumeButton->property("enabled").toBool());

    QVERIFY(QMetaObject::invokeMethod(settingsDialog, "close"));
  }

  void settingsDialogIsCenteredAccessibleAndViewableWhileStorageChangesAreBlocked()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QTest::qWait(100);

    QObject* settingsButton = findRequired(window, "settingsButton");
    QObject* settingsDialog = findRequired(window, "settingsDialog");
    QObject* changeButton = findRequired(window, "changeDatabaseLocationButton");
    QObject* restoreDefaultButton = findRequired(window, "restoreDefaultDatabaseLocationButton");
    QObject* pathText = findRequired(window, "settingsDatabasePathText");
    QObject* directoryText = findRequired(window, "settingsDatabaseDirectoryText");
    QObject* footprintText = findRequired(window, "settingsDatabaseFootprintText");
    QObject* filesystemText = findRequired(window, "settingsDatabaseFilesystemText");
    QObject* freeSpaceText = findRequired(window, "settingsDatabaseFreeSpaceText");
    QObject* profilePathText = findRequired(window, "settingsProfileStatePathText");
    QObject* profileDirectoryText = findRequired(window, "settingsProfileStateDirectoryText");
    QObject* profileFootprintText = findRequired(window, "settingsProfileStateFootprintText");
    QObject* profileStatusText = findRequired(window, "settingsProfileStateStatusText");
    QObject* storageCard = findRequired(window, "storageMaintenanceCard");
    QObject* storageMainText = findRequired(window, "storageMainBytesText");
    QObject* storagePagesText = findRequired(window, "storagePagesText");
    QObject* storageSessionsText = findRequired(window, "storageSessionsText");
    QObject* storageObjectsText = findRequired(window, "storageLargestObjectsText");
    QObject* refreshDiagnosticsButton = findRequired(window, "refreshStorageDiagnosticsButton");
    QObject* copyDiagnosticsButton = findRequired(window, "copyStorageDiagnosticsButton");
    QObject* resetCacheButton = findRequired(window, "resetScanCacheButton");
    QObject* optimizeButton = findRequired(window, "optimizeStorageButton");
    QObject* resetCacheDialog = findRequired(window, "resetScanCacheDialog");
    QVERIFY(settingsButton != nullptr);
    QVERIFY(settingsDialog != nullptr);
    QVERIFY(changeButton != nullptr);
    QVERIFY(restoreDefaultButton != nullptr);
    QVERIFY(profilePathText != nullptr);
    QVERIFY(profileDirectoryText != nullptr);
    QVERIFY(profileFootprintText != nullptr);
    QVERIFY(profileStatusText != nullptr);
    QVERIFY(storageCard != nullptr);
    QVERIFY(storageMainText != nullptr);
    QVERIFY(storagePagesText != nullptr);
    QVERIFY(storageSessionsText != nullptr);
    QVERIFY(storageObjectsText != nullptr);
    QVERIFY(refreshDiagnosticsButton != nullptr);
    QVERIFY(copyDiagnosticsButton != nullptr);
    QVERIFY(resetCacheButton != nullptr);
    QVERIFY(optimizeButton != nullptr);
    QVERIFY(resetCacheDialog != nullptr);

    QVERIFY(QMetaObject::invokeMethod(settingsButton, "click"));
    QTRY_VERIFY(settingsDialog->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(findRequired(window, "settingsNavStorage"), "click"));
    QTRY_COMPARE(settingsDialog->property("activeCategoryIndex").toInt(), 3);
    QVERIFY(fixture.controller.databaseStorageMetricsVisible());
    QVERIFY(popupIsCenteredAndClamped(settingsDialog));
    QVERIFY(pathText->property("text").toString().contains(QStringLiteral("dedup_cache_safe")));
    QVERIFY(directoryText->property("text").toString().contains(QStringLiteral("DedupTools")));
    QVERIFY(!footprintText->property("text").toString().isEmpty());
    QCOMPARE(filesystemText->property("text").toString(), QStringLiteral("NTFS"));
    QVERIFY(!freeSpaceText->property("text").toString().isEmpty());
    QVERIFY(!storageMainText->property("text").toString().isEmpty());
    QVERIFY(!storagePagesText->property("text").toString().isEmpty());
    QVERIFY(!storageSessionsText->property("text").toString().isEmpty());
    QVERIFY(storageObjectsText->property("text").toString().contains(QStringLiteral("files")));
    QCOMPARE(fixture.controller.storageDiagnosticsRefreshRequests(), 0);
    QCOMPARE(fixture.controller.storageSummaryRefreshRequests(), 1);
    QCOMPARE(fixture.controller.storageRetentionRequests(), 0);
    QObject* advanced = settingsDialog->findChild<QObject*>(QStringLiteral("storageAdvancedDetailsCheckBox"));
    QVERIFY(advanced != nullptr);
    QVERIFY(!advanced->property("checked").toBool());
    QVERIFY(!refreshDiagnosticsButton->property("visible").toBool());
    QVERIFY(advanced->setProperty("checked", true));
    QTRY_VERIFY(refreshDiagnosticsButton->property("visible").toBool());
    QCOMPARE(fixture.controller.storageDiagnosticsRefreshRequests(), 0);
    QVERIFY(refreshDiagnosticsButton->property("enabled").toBool());
    QVERIFY(copyDiagnosticsButton->property("enabled").toBool());
    QVERIFY(resetCacheButton->property("enabled").toBool());
    QVERIFY(optimizeButton->property("enabled").toBool());
    QVERIFY(restoreDefaultButton->property("visible").toBool());
    QVERIFY(restoreDefaultButton->property("enabled").toBool());
    QVERIFY(QMetaObject::invokeMethod(restoreDefaultButton, "click"));
    QCOMPARE(fixture.controller.databaseReturnToDefaultRequests(), 1);
    fixture.controller.setDatabaseLocationIsDefault(true);
    QTRY_VERIFY(!restoreDefaultButton->property("enabled").toBool());
    fixture.controller.setDatabaseLocationIsDefault(false);
    QTRY_VERIFY(restoreDefaultButton->property("enabled").toBool());
    for (QObject* control : {refreshDiagnosticsButton, copyDiagnosticsButton,
                             resetCacheButton, optimizeButton})
    {
      QAccessibleInterface* accessible = QAccessible::queryAccessibleInterface(control);
      QVERIFY(accessible != nullptr);
      QVERIFY(!accessible->text(QAccessible::Name).trimmed().isEmpty());
      QVERIFY(!accessible->text(QAccessible::Description).trimmed().isEmpty());
    }
    QVERIFY(QMetaObject::invokeMethod(copyDiagnosticsButton, "click"));
    QCOMPARE(fixture.controller.storageDiagnosticsCopyRequests(), 1);
    QVERIFY(QMetaObject::invokeMethod(resetCacheButton, "click"));
    QTRY_VERIFY(resetCacheDialog->property("visible").toBool());
    QVERIFY(resetCacheDialog->property("title").toString().contains(QStringLiteral("Clear saved scan data")));
    QVERIFY(QMetaObject::invokeMethod(resetCacheDialog, "close"));

    fixture.controller.setDatabaseFreeSpaceValid(false);
    QTRY_COMPARE(freeSpaceText->property("text").toString(), QStringLiteral("Unavailable"));
    QAccessibleInterface* freeSpaceAccessible =
      QAccessible::queryAccessibleInterface(freeSpaceText);
    QVERIFY(freeSpaceAccessible != nullptr);
    QVERIFY(freeSpaceAccessible->text(QAccessible::Description).startsWith(QStringLiteral("Unavailable. ")));
    QVERIFY(freeSpaceAccessible->text(QAccessible::Description).contains(QStringLiteral("Free space on this drive")));
    fixture.controller.setDatabaseFreeSpaceValid(true);
    QTRY_VERIFY(freeSpaceText->property("text").toString() != QStringLiteral("Unavailable"));

    QVERIFY(QMetaObject::invokeMethod(settingsDialog, "close"));
    QTRY_VERIFY(!settingsDialog->property("visible").toBool());
    QVERIFY(!fixture.controller.databaseStorageMetricsVisible());
    QVERIFY(QMetaObject::invokeMethod(settingsDialog, "open"));
    QTRY_VERIFY(settingsDialog->property("visible").toBool());
    QVERIFY(fixture.controller.databaseStorageMetricsVisible());

    QVERIFY(profilePathText->property("text").toString().contains(QStringLiteral("dedup_profile_state")));
    QVERIFY(profileDirectoryText->property("text").toString().contains(QStringLiteral("DedupTools")));
    QVERIFY(!profileFootprintText->property("text").toString().isEmpty());
    QCOMPARE(profileStatusText->property("text").toString(), QStringLiteral("Available"));

    QObject* settingsFlickable = findRequired(window, "settingsFlickable");
    QObject* settingsContent = findRequired(window, "settingsContent");
    QObject* actionsRow = findRequired(window, "storageMaintenanceActions");
    QObject* settingsFooter = findRequired(window, "settingsFooter");
    auto* settingsFlickableItem = qobject_cast<QQuickItem*>(settingsFlickable);
    auto* settingsContentItem = qobject_cast<QQuickItem*>(settingsContent);
    auto* actionsRowItem = qobject_cast<QQuickItem*>(actionsRow);
    auto* settingsFooterItem = qobject_cast<QQuickItem*>(settingsFooter);
    QVERIFY(settingsFlickable != nullptr);
    QVERIFY(settingsContent != nullptr);
    QVERIFY(actionsRow != nullptr);
    QVERIFY(settingsFooter != nullptr);
    QVERIFY(settingsFlickableItem != nullptr);
    QVERIFY(settingsContentItem != nullptr);
    QVERIFY(actionsRowItem != nullptr);
    QVERIFY(settingsFooterItem != nullptr);
    QVERIFY(settingsFlickable->property("contentHeight").toReal()
            > settingsFlickable->property("height").toReal());

    const auto actionRowFitsInViewport = [&]() {
      const QRectF rowRect = itemRectIn(actionsRowItem, settingsFlickableItem);
      const QRectF rowWindowRect = itemRectIn(actionsRowItem, window->contentItem());
      const QRectF footerWindowRect = itemRectIn(settingsFooterItem, window->contentItem());
      return rowRect.top() >= -1 && rowRect.bottom() <= settingsFlickableItem->height() + 1
             && rowRect.height() >= 24 && rowWindowRect.bottom() <= footerWindowRect.top() + 1;
    };

    // Acts as a real scrollbar drag and release, so the user's position decides bottom-follow. A
    // programmatic restore must not.
    settingsFlickable->setProperty("viewportInteractionActive", true);
    settingsFlickable->setProperty(
      "contentY",
      settingsFlickable->property("contentHeight").toReal()
        - settingsFlickable->property("height").toReal());
    QVERIFY(QMetaObject::invokeMethod(settingsFlickable, "finishViewportInteraction"));
    QTRY_VERIFY(qAbs(
                  settingsFlickable->property("contentY").toReal()
                  - (settingsFlickable->property("contentHeight").toReal()
                     - settingsFlickable->property("height").toReal()))
                <= 0.5);
    QVERIFY(settingsFlickable->property("followBottom").toBool());
    QVERIFY2(actionRowFitsInViewport(),
             qPrintable(QStringLiteral("storage-maintenance actions are clipped at normal width")));

    // A real layout change must keep the bottom anchored and the row above the fixed footer,
    // without restoring an old contentY.
    window->setMinimumWidth(320);
    window->setWidth(520);
    QTRY_VERIFY(settingsFlickable->property("width").toReal() < 600);
    QTRY_VERIFY(settingsFlickable->property("contentHeight").toReal()
                > settingsFlickable->property("height").toReal());
    QTRY_VERIFY(qAbs(
                  settingsFlickable->property("contentY").toReal()
                  - (settingsFlickable->property("contentHeight").toReal()
                     - settingsFlickable->property("height").toReal()))
                <= 0.5);
    QVERIFY(settingsFlickable->property("followBottom").toBool());
    QVERIFY2(actionRowFitsInViewport(),
             qPrintable(QStringLiteral("storage-maintenance actions are clipped at minimum width")));

    // The footer must stay a separate, visible surface with the action row fully above it.
    QVERIFY(settingsFooter->property("visible").toBool());
    QVERIFY(settingsFooter->property("height").toReal() >= 48);

    QAccessibleInterface* settingsButtonAccessible =
      QAccessible::queryAccessibleInterface(settingsButton);
    QVERIFY(settingsButtonAccessible != nullptr);
    QCOMPARE(settingsButtonAccessible->text(QAccessible::Name), QStringLiteral("Settings"));
    QVERIFY(!settingsButtonAccessible->text(QAccessible::Description).isEmpty());

    fixture.controller.setDatabaseStorageState(
      false,
      false,
      {},
      0.0,
      {},
      QStringLiteral("Wait for scan cancellation and database reload."));
    QTRY_VERIFY(settingsDialog->property("visible").toBool());
    QTRY_VERIFY(!changeButton->property("enabled").toBool());
    QVERIFY(!restoreDefaultButton->property("enabled").toBool());
    QVERIFY(
      changeButton->property("accessibleDescription")
        .toString()
        .contains(QStringLiteral("scan cancellation")));

    fixture.controller.setDatabaseStorageState(
      false,
      true,
      {},
      0.0,
      QStringLiteral("The configured custom database path is unavailable."),
      {});
    fixture.controller.setStorageMaintenanceAvailability(false, QStringLiteral("Wait"), false, {});
    fixture.controller.setDatabaseLocationAvailable(false);
    QTRY_VERIFY(findRequired(window, "databaseUnavailableCard")->property("visible").toBool());
    QVERIFY(findRequired(window, "retryDatabaseLocationButton")->property("visible").toBool());
    QVERIFY(findRequired(window, "returnDatabaseToDefaultButton")->property("visible").toBool());
    QObject* recoveryDialog = findRequired(window, "databaseLocationRecoveryDialog");
    QTRY_VERIFY(recoveryDialog->property("visible").toBool());
    QVERIFY(popupIsCenteredAndClamped(recoveryDialog));
    QVERIFY(findRequired(window, "retryDatabaseRecoveryButton")->property("enabled").toBool());
    QVERIFY(
      findRequired(window, "chooseAnotherDatabaseRecoveryButton")->property("enabled").toBool());
    QVERIFY(
      findRequired(window, "returnDatabaseRecoveryToDefaultButton")->property("enabled").toBool());
    QVERIFY(findRequired(window, "exitDatabaseRecoveryButton")->property("enabled").toBool());
    QVERIFY(
      findRequired(window, "databaseRecoveryErrorText")
        ->property("text")
        .toString()
        .contains(QStringLiteral("custom database path")));
    QObject* clearSavedData = findRequired(window, "clearSavedDataRecoveryButton");
    QVERIFY(!clearSavedData->property("visible").toBool());
    QCOMPARE(
      recoveryDialog->property("title").toString(), QStringLiteral("Can't find saved scan data"));

    window->setWidth(1024);
    fixture.controller.setStorageMaintenanceAvailability(true, {}, false, {});
    QTRY_VERIFY(clearSavedData->property("visible").toBool());
    QCOMPARE(
      recoveryDialog->property("title").toString(), QStringLiteral("Can't open saved scan data"));
    const auto* exitButton =
      qobject_cast<QQuickItem*>(findRequired(window, "exitDatabaseRecoveryButton"));
    const auto* clearButton = qobject_cast<QQuickItem*>(clearSavedData);
    const auto* retryButton =
      qobject_cast<QQuickItem*>(findRequired(window, "retryDatabaseRecoveryButton"));
    QVERIFY(exitButton != nullptr && clearButton != nullptr && retryButton != nullptr);
    QTRY_VERIFY2(
      exitButton->x() >= 0 && clearButton->x() >= exitButton->x() + exitButton->width()
        && retryButton->x() + retryButton->width() <= retryButton->parentItem()->width(),
      qPrintable(QStringLiteral("exit %1+%2, clear %3+%4, retry %5+%6, row %7")
                   .arg(exitButton->x())
                   .arg(exitButton->width())
                   .arg(clearButton->x())
                   .arg(clearButton->width())
                   .arg(retryButton->x())
                   .arg(retryButton->width())
                   .arg(retryButton->parentItem()->width())));
    QVERIFY(QMetaObject::invokeMethod(clearSavedData, "clicked"));
    QObject* resetDialog = findRequired(window, "resetScanCacheDialog");
    QTRY_VERIFY(resetDialog->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(resetDialog, "reject"));
    QTRY_VERIFY(!resetDialog->property("visible").toBool());
    window->setWidth(520);

    fixture.controller.setDatabaseStorageState(
      true, false, QStringLiteral("Validating copied database"), 0.45, {}, {}, true);
    QTRY_VERIFY(!recoveryDialog->property("visible").toBool());
    QObject* progressPanel = findRequired(window, "databaseStorageProgressPanel");
    QObject* progressBar = findRequired(window, "databaseStorageProgressBar");
    QObject* closeButton = findRequired(window, "closeSettingsButton");
    QObject* cancelOperationButton =
      findRequired(window, "cancelDatabaseStorageOperationButton");
    QTRY_VERIFY(progressPanel->property("visible").toBool());
    QCOMPARE(progressBar->property("value").toDouble(), 0.45);
    QVERIFY(!closeButton->property("enabled").toBool());
    QVERIFY(cancelOperationButton->property("enabled").toBool());
  }

  void databaseRecoveryOffersOnlyStepsThatCanHelp()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QTest::qWait(100);
    QObject* recovery = findRequired(window, "databaseLocationRecoveryDialog");
    QObject* defaultButton = findRequired(window, "returnDatabaseRecoveryToDefaultButton");
    QObject* chooseButton = findRequired(window, "chooseAnotherDatabaseRecoveryButton");
    QObject* clearButton = findRequired(window, "clearSavedDataRecoveryButton");
    QObject* settingsButton = findRequired(window, "resetSavedSettingsRecoveryButton");

    fixture.controller.setDatabaseStorageState(
      false, true, {}, 0.0, QStringLiteral("file is not a database"), {});
    fixture.controller.setStorageMaintenanceAvailability(true, {}, false, {});
    fixture.controller.setDatabaseLocationAvailable(false);
    QTRY_VERIFY(recovery->property("visible").toBool());
    QVERIFY(defaultButton->property("visible").toBool());
    fixture.controller.setDatabaseLocationIsDefault(true);
    QTRY_VERIFY(!defaultButton->property("visible").toBool());
    QVERIFY(chooseButton->property("visible").toBool());
    QVERIFY(clearButton->property("visible").toBool());
    QVERIFY(!settingsButton->property("visible").toBool());

    fixture.controller.setStorageMaintenanceAvailability(false, QStringLiteral("Wait"), false, {});
    fixture.controller.setDatabaseLocationIsDefault(false);
    fixture.controller.setProfileStateError(QStringLiteral("file is not a database"));
    QTRY_VERIFY(settingsButton->property("visible").toBool());
    QCOMPARE(recovery->property("title").toString(), QStringLiteral("Can't open saved settings"));
    QCOMPARE(
      findRequired(window, "databaseRecoveryPathText")->property("text").toString(),
      fixture.controller.profileStatePath());
    QVERIFY(!defaultButton->property("visible").toBool());
    QVERIFY(!chooseButton->property("visible").toBool());
    QVERIFY(!clearButton->property("visible").toBool());
    QVERIFY(findRequired(window, "retryDatabaseRecoveryButton")->property("enabled").toBool());

    QVERIFY(QMetaObject::invokeMethod(settingsButton, "clicked"));
    QObject* confirm = findRequired(window, "resetSavedSettingsDialog");
    QTRY_VERIFY(confirm->property("visible").toBool());
    QVERIFY(popupIsCenteredAndClamped(confirm));
    QCOMPARE(fixture.controller.savedSettingsResetRequests(), 0);
    QVERIFY(QMetaObject::invokeMethod(confirm, "accept"));
    QCOMPARE(fixture.controller.savedSettingsResetRequests(), 1);
  }

  void resetScanCacheRequiresLocationReviewBeforeScanning()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QTest::qWait(100);

    QObject* settingsDialog = findRequired(window, "settingsDialog");
    QObject* reviewBanner = findRequired(window, "scanCacheLocationReviewBanner");
    QObject* reviewButton = findRequired(window, "reviewScanCacheLocationButton");
    QObject* startButton = findRequired(window, "startScanButton");
    QVERIFY(settingsDialog != nullptr);
    QVERIFY(reviewBanner != nullptr);
    QVERIFY(reviewButton != nullptr);
    QVERIFY(startButton != nullptr);

    fixture.controller.setScanCacheResetReviewRequired(true);
    QTRY_VERIFY(settingsDialog->property("visible").toBool());
    QTRY_VERIFY(reviewBanner->property("visible").toBool());
    QVERIFY(reviewButton->property("visible").toBool());
    QVERIFY(!startButton->property("enabled").toBool());
    QVERIFY(fixture.controller.scanCacheResetReviewRequired());

    QVERIFY(QMetaObject::invokeMethod(reviewButton, "click"));
    QTRY_VERIFY(!fixture.controller.scanCacheResetReviewRequired());
    QTRY_VERIFY(!reviewBanner->property("visible").toBool());
    QVERIFY(startButton->property("enabled").toBool());
  }

  void storageMaintenanceButtonsExposeExactBlockReasons()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QTest::qWait(100);

    QObject* settingsButton = findRequired(window, "settingsButton");
    QObject* settingsDialog = findRequired(window, "settingsDialog");
    QObject* resetButton = findRequired(window, "resetScanCacheButton");
    QObject* optimizeButton = findRequired(window, "optimizeStorageButton");
    QObject* reasonText = findRequired(window, "storageMaintenanceBlockReasonText");
    QVERIFY(settingsButton != nullptr);
    QVERIFY(settingsDialog != nullptr);
    QVERIFY(resetButton != nullptr);
    QVERIFY(optimizeButton != nullptr);
    QVERIFY(reasonText != nullptr);
    QVERIFY(QMetaObject::invokeMethod(settingsButton, "click"));
    QTRY_VERIFY(settingsDialog->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(findRequired(window, "settingsNavStorage"), "click"));
    QTRY_COMPARE(settingsDialog->property("activeCategoryIndex").toInt(), 3);

    const QString activeScanReason =
      QStringLiteral("Wait for the active scan or scan preparation to finish.");
    const QString lowSpaceReason =
      QStringLiteral("At least 5 GiB of free space is required for storage optimization.");
    fixture.controller.setStorageMaintenanceAvailability(
      false, activeScanReason, false, lowSpaceReason);
    QTRY_VERIFY(!resetButton->property("enabled").toBool());
    QTRY_VERIFY(!optimizeButton->property("enabled").toBool());
    QCOMPARE(resetButton->property("accessibleDescription").toString(), activeScanReason);
    QCOMPARE(optimizeButton->property("accessibleDescription").toString(), lowSpaceReason);
    QCOMPARE(reasonText->property("text").toString(), activeScanReason);
    QVERIFY(QMetaObject::invokeMethod(settingsDialog, "close"));
  }

  void cacheHealthStorageDiagnosticsDoNotCompeteWithScanning()
  {
    UiFixture fixture;
    fixture.controller.setScanning(true);
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();

    QObject* navHealth = findRequired(window, "navHealthButton");
    QObject* cacheButton = findRequired(window, "healthOpenCacheButton");
    QObject* dialog = findRequired(window, "cacheHealthDialog");
    QObject* refreshButton = dialog
      ? dialog->findChild<QObject*>(QStringLiteral("refreshStorageDiagnosticsButton")) : nullptr;
    QObject* availability = findRequired(window, "storageDiagnosticsAvailabilityText");
    QVERIFY(navHealth != nullptr);
    QVERIFY(cacheButton != nullptr);
    QVERIFY(dialog != nullptr);
    QVERIFY(refreshButton != nullptr);
    QVERIFY(availability != nullptr);

    QVERIFY(QMetaObject::invokeMethod(navHealth, "click"));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 3);
    QVERIFY(QMetaObject::invokeMethod(cacheButton, "click"));
    QTRY_VERIFY(dialog->property("visible").toBool());
    QTRY_VERIFY(!refreshButton->property("enabled").toBool());
    QTRY_COMPARE(
      availability->property("text").toString(),
      QStringLiteral("Storage diagnostics will refresh when scanning is complete."));
    QCOMPARE(fixture.controller.storageDiagnosticsRefreshRequests(), 0);
    QVERIFY(refreshButton->property("accessibleDescription").toString().contains(
      QStringLiteral("scanning")));

    // Pausing and reopening the dialog must not start the expensive reader. It would pin the WAL as
    // soon as the scan resumes.
    fixture.controller.setScanPaused(true);
    QVERIFY(QMetaObject::invokeMethod(dialog, "close"));
    QTRY_VERIFY(!dialog->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(cacheButton, "click"));
    QTRY_VERIFY(dialog->property("visible").toBool());
    QVERIFY(!refreshButton->property("enabled").toBool());
    QCOMPARE(fixture.controller.storageDiagnosticsRefreshRequests(), 0);

    fixture.controller.setScanPaused(false);
    fixture.controller.setScanning(false);
    for (int phase = 1; phase <= 5; ++phase)
    {
      fixture.controller.setScanStartState(phase, false);
      QTRY_VERIFY(!refreshButton->property("enabled").toBool());
    }
    fixture.controller.setScanStartState(6, true);
    QTRY_VERIFY(refreshButton->property("enabled").toBool());
    QVERIFY(QMetaObject::invokeMethod(refreshButton, "click"));
    QCOMPARE(fixture.controller.storageDiagnosticsRefreshRequests(), 1);
    QVERIFY(QMetaObject::invokeMethod(dialog, "close"));
  }

  void storageOptimizationReportsProgressAndSafeCancellation_data()
  {
    QTest::addColumn<bool>("cacheHealth");
    QTest::newRow("settings") << false;
    QTest::newRow("cache-health") << true;
  }

  void storageOptimizationReportsProgressAndSafeCancellation()
  {
    QFETCH(bool, cacheHealth);
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QObject* dialog = findRequired(window, cacheHealth ? "cacheHealthDialog" : "settingsDialog");
    QVERIFY(dialog != nullptr);
    const auto findInDialog = [dialog](const char* name) {
      return dialog->findChild<QObject*>(QString::fromLatin1(name));
    };
    QObject* optimize = findInDialog("optimizeStorageButton");
    QObject* cancel = findInDialog("cancelStorageOptimizationButton");
    QObject* status = findInDialog(cacheHealth ? "cacheHealthStorageMaintenanceStatusText"
                                             : "storageMaintenanceStatusText");
    QObject* progress = findInDialog(cacheHealth ? "cacheHealthStorageMaintenanceProgressText"
                                               : "storageMaintenanceProgressText");
    QVERIFY(optimize != nullptr);
    QVERIFY(cancel != nullptr);
    QVERIFY(status != nullptr);
    QVERIFY(progress != nullptr);
    QVERIFY(QMetaObject::invokeMethod(dialog, "open"));
    QTRY_VERIFY(dialog->property("visible").toBool());
    if (!cacheHealth)
    {
      QVERIFY(QMetaObject::invokeMethod(findRequired(window, "settingsNavStorage"), "click"));
      QTRY_COMPARE(dialog->property("activeCategoryIndex").toInt(), 3);
    }
    QVERIFY(!cancel->property("visible").toBool());
    QVERIFY(!progress->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(optimize, "click"));
    QCOMPARE(fixture.controller.optimizeStorageRequests(), 1);
    QTRY_VERIFY(cancel->property("visible").toBool());
    QVERIFY(cancel->property("enabled").toBool());
    QVERIFY(!optimize->property("visible").toBool());
    QCOMPARE(status->property("text").toString(), QStringLiteral("Removing old scan data"));
    QVERIFY(cancel->property("accessibleDescription").toString().contains(QStringLiteral("Progress so far is kept")));

    fixture.controller.setStorageMaintenanceProgress(
      true, true, QStringLiteral("Reclaiming space"), 1234567, 12, 1536LL * 1024 * 1024);
    const QString expected = QStringLiteral("%1 records removed · %2 old scans cleared · 1.50 GB recovered")
      .arg(fixture.controller.formatCountForUi(1234567))
      .arg(fixture.controller.formatCountForUi(12));
    QTRY_COMPARE(progress->property("text").toString(), expected);
    QVERIFY(!expected.contains(QLatin1Char('%')));
    QCOMPARE(status->property("text").toString(), QStringLiteral("Reclaiming space"));
    QAccessibleInterface* progressAccessibility = QAccessible::queryAccessibleInterface(progress);
    QVERIFY(progressAccessibility != nullptr);
    QCOMPARE(progressAccessibility->text(QAccessible::Name), QStringLiteral("Free up space progress"));
    QCOMPARE(progressAccessibility->text(QAccessible::Description), expected);

    QVERIFY(QMetaObject::invokeMethod(dialog, "close"));
    QTRY_VERIFY(!dialog->property("visible").toBool());
    QCOMPARE(fixture.controller.cancelStorageOptimizationRequests(), 0);
    QVERIFY(QMetaObject::invokeMethod(dialog, "open"));
    QTRY_VERIFY(dialog->property("visible").toBool());
    QCOMPARE(progress->property("text").toString(), expected);

    const QString boundary = QStringLiteral("Finishing the database replacement; cancellation is no longer available.");
    fixture.controller.setStorageMaintenanceProgress(true, false, boundary, 1234567, 12, 1536LL * 1024 * 1024);
    QTRY_VERIFY(!cancel->property("enabled").toBool());
    QVERIFY(cancel->property("visible").toBool());
    QCOMPARE(cancel->property("accessibleDescription").toString(), boundary);
    QCOMPARE(status->property("text").toString(), boundary);
    fixture.controller.setStorageMaintenanceProgress(true, true, QStringLiteral("Removing old scan data"),
                                                     1234567, 12, 1536LL * 1024 * 1024);
    QTRY_VERIFY(cancel->property("enabled").toBool());
    QVERIFY(QMetaObject::invokeMethod(cancel, "click"));
    QCOMPARE(fixture.controller.cancelStorageOptimizationRequests(), 1);
    QTRY_VERIFY(!cancel->property("enabled").toBool());
    QCOMPARE(status->property("text").toString(), QStringLiteral("Stopping after the current safe boundary"));
    fixture.controller.setStorageMaintenanceProgress(false, false, QStringLiteral("Optimization cancelled · progress saved"),
                                                     1234567, 12, 1536LL * 1024 * 1024);
    QTRY_VERIFY(!cancel->property("visible").toBool());
    QVERIFY(optimize->property("visible").toBool());
    QCOMPARE(progress->property("text").toString(), expected);
    QCOMPARE(status->property("text").toString(), QStringLiteral("Optimization cancelled · progress saved"));
    const QString error = QStringLiteral("Not enough free space to compact the cache. Reconnect the storage volume and retry.");
    fixture.controller.setStorageMaintenanceProgress(false, false, {}, 1234567, 12, 1536LL * 1024 * 1024, error);
    QTRY_COMPARE(status->property("text").toString(), error);
  }

  void storageOptimizationControlsAndProgressStayInsideBorders_data()
  {
    QTest::addColumn<bool>("cacheHealth");
    QTest::newRow("settings") << false;
    QTest::newRow("cache-health") << true;
  }

  void storageOptimizationControlsAndProgressStayInsideBorders()
  {
    QFETCH(bool, cacheHealth);
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QTest::qWait(100);
    QObject* dialog = findRequired(window, cacheHealth ? "cacheHealthDialog" : "settingsDialog");
    QVERIFY(dialog != nullptr);
    auto* panel = qobject_cast<QQuickItem*>(dialog->findChild<QObject*>(QString::fromLatin1(
      cacheHealth ? "cacheHealthStorageMaintenancePanel" : "storageMaintenanceCard")));
    auto* actions = qobject_cast<QQuickItem*>(dialog->findChild<QObject*>(QString::fromLatin1(
      cacheHealth ? "cacheHealthFooterActions" : "storageMaintenanceActions")));
    QVERIFY(panel != nullptr);
    QVERIFY(actions != nullptr);
    fixture.controller.setStorageMaintenanceProgress(
      true, false,
      QStringLiteral("Waiting for the current database transaction to finish before stopping safely. "
                     "The completed cleanup remains saved and can continue next time."),
      987654321, 12345, 74LL * 1024 * 1024 * 1024);
    QVERIFY(QMetaObject::invokeMethod(dialog, "open"));
    QTRY_VERIFY(dialog->property("visible").toBool());
    QTRY_VERIFY(dialog->property("opened").toBool());
    if (!cacheHealth)
    {
      QVERIFY(QMetaObject::invokeMethod(findRequired(window, "settingsNavStorage"), "click"));
      QTRY_COMPARE(dialog->property("activeCategoryIndex").toInt(), 3);
    }

    for (const int width : {360, 520, 820})
    {
      QVERIFY(dialog->setProperty("width", width));
      QTRY_COMPARE(dialog->property("width").toInt(), width);
      QTRY_VERIFY2(actions->width() <= width,
                   qPrintable(QStringLiteral("actions=%1, panel=%2, dialog=%3, content=%4 at %5 px")
                     .arg(actions->width()).arg(panel->width()).arg(dialog->property("width").toReal())
                     .arg(dialog->property("contentWidth").toReal()).arg(width)));
      QTest::qWait(30);
      for (const char* name : {cacheHealth ? "cacheHealthStorageMaintenanceStatusText" : "storageMaintenanceStatusText",
                               cacheHealth ? "cacheHealthStorageMaintenanceProgressText" : "storageMaintenanceProgressText"})
      {
        auto* text = qobject_cast<QQuickItem*>(dialog->findChild<QObject*>(QString::fromLatin1(name)));
        QVERIFY(text != nullptr);
        QVERIFY(text->property("visible").toBool());
        const QRectF bounds = itemRectIn(text, panel);
        QVERIFY2(bounds.left() >= 0 && bounds.right() <= panel->width() + 1
                   && bounds.top() >= 0 && bounds.bottom() <= panel->height() + 1,
                 qPrintable(QStringLiteral("%1 exceeds panel at %2 px: %3x%4 in %5x%6")
                              .arg(QString::fromLatin1(name)).arg(width).arg(bounds.width()).arg(bounds.height())
                              .arg(panel->width()).arg(panel->height())));
        QVERIFY(text->property("contentHeight").toReal() <= text->height() + 1);
        QVERIFY(!text->property("truncated").toBool());
      }
      QList<QQuickItem*> controls;
      for (QQuickItem* control : actions->childItems())
      {
        if (!control->property("visible").toBool())
          continue;
        controls.push_back(control);
        const QRectF bounds = itemRectIn(control, actions);
        QVERIFY(bounds.left() >= -1 && bounds.right() <= actions->width() + 1);
        QVERIFY(bounds.top() >= -1 && bounds.bottom() <= actions->height() + 1);
        auto* label = qobject_cast<QQuickItem*>(control->property("contentItem").value<QObject*>());
        if (label)
          QVERIFY2(!label->property("truncated").toBool(),
                   qPrintable(QStringLiteral("%1 is truncated at %2 px: label=%3, implicit=%4, actions=%5")
                                .arg(control->objectName()).arg(width).arg(label->width())
                                .arg(label->implicitWidth()).arg(actions->width())));
      }
      for (int first = 0; first < controls.size(); ++first)
        for (int second = first + 1; second < controls.size(); ++second)
          QVERIFY(!itemsOverlap(controls.at(first), controls.at(second), actions));
      if (cacheHealth)
      {
        auto* footer = qobject_cast<QQuickItem*>(dialog->findChild<QObject*>(QStringLiteral("cacheHealthFooter")));
        QVERIFY(footer != nullptr);
        const QRectF bounds = itemRectIn(actions, footer);
        QVERIFY(bounds.right() <= footer->width() + 1);
        QVERIFY(bounds.bottom() <= footer->height() + 1);
      }
    }
  }

  void settingsStorageMetricsRemainVisibleWithoutDetailedSnapshot_data()
  {
    QTest::addColumn<int>("width");
    QTest::newRow("360px") << 360;
    QTest::newRow("520px") << 520;
    QTest::newRow("820px") << 820;
  }

  void settingsStorageMetricsRemainVisibleWithoutDetailedSnapshot()
  {
    QFETCH(int, width);
    UiFixture fixture;
    fixture.controller.setStorageDiagnosticsAvailability(false, 4096, 196608);
    fixture.controller.setStorageMaintenanceProgress(
      true, true, QStringLiteral("Removing old scan data"), 1234, 1, 0);
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QObject* dialog = findRequired(window, "settingsDialog");
    QVERIFY(dialog != nullptr);
    QVERIFY(dialog->findChild<QObject*>(QStringLiteral("storageAdvancedDetailsCheckBox"))
              ->setProperty("checked", true));
    QVERIFY(QMetaObject::invokeMethod(dialog, "open"));
    QTRY_VERIFY(dialog->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(findRequired(window, "settingsNavStorage"), "click"));
    QTRY_COMPARE(dialog->property("activeCategoryIndex").toInt(), 3);
    QVERIFY(dialog->setProperty("width", width));
    QTRY_COMPARE(dialog->property("width").toInt(), width);
    auto* panel = qobject_cast<QQuickItem*>(findRequired(window, "storageMaintenanceCard"));
    QVERIFY(panel != nullptr);
    const auto textItem = [dialog](const char* name) {
      return qobject_cast<QQuickItem*>(dialog->findChild<QObject*>(QString::fromLatin1(name)));
    };
    QQuickItem* main = textItem("storageMainBytesText");
    QQuickItem* sidecars = textItem("storageSidecarsText");
    QQuickItem* pages = textItem("storagePagesText");
    QQuickItem* sessions = textItem("storageSessionsText");
    QQuickItem* rows = textItem("storageCacheRowsText");
    QQuickItem* objects = textItem("storageLargestObjectsText");
    for (QQuickItem* item : {main, sidecars, pages, sessions, rows, objects})
      QVERIFY(item != nullptr);

    const QString unavailable = QStringLiteral("Unavailable");
    QTRY_COMPARE(main->property("text").toString(),
                 fixture.controller.formatBytesForUi(fixture.controller.storageMainBytes()));
    QCOMPARE(sidecars->property("text").toString(),
             QStringLiteral("%1 / Unavailable / Unavailable")
               .arg(fixture.controller.formatBytesForUi(fixture.controller.storageWalBytes())));
    QCOMPARE(pages->property("text").toString(), QStringLiteral("%1 pages; %2 free")
      .arg(fixture.controller.formatCountForUi(fixture.controller.storagePageCount()))
      .arg(fixture.controller.formatCountForUi(fixture.controller.storageFreelistPages())));
    QCOMPARE(sessions->property("text").toString(), unavailable);
    QCOMPARE(rows->property("text").toString(), unavailable);
    QCOMPARE(objects->property("text").toString(),
             fixture.controller.storageDiagnosticsUnavailableReason());
    QVERIFY(!fixture.controller.storageDiagnosticsAvailable());

    for (QQuickItem* item : {main, sidecars, pages, sessions, rows, objects})
    {
      QTRY_VERIFY(item->width() > 0);
      QTRY_VERIFY(item->property("contentHeight").toReal() <= item->height() + 1);
      const auto insidePanel = [item, panel]() {
        const QRectF bounds = itemRectIn(item, panel);
        return bounds.left() >= -1 && bounds.right() <= panel->width() + 1
               && bounds.top() >= -1 && bounds.bottom() <= panel->height() + 1;
      };
      QTRY_VERIFY2(insidePanel(), qPrintable(QStringLiteral("%1 at %2 px; panel=%3x%4, item=%5x%6")
        .arg(item->objectName()).arg(width).arg(panel->width()).arg(panel->height())
        .arg(item->width()).arg(item->height())));
      QTRY_VERIFY(item->property("contentWidth").toReal() <= item->width() + 1);
      QAccessibleInterface* accessible = QAccessible::queryAccessibleInterface(item);
      QVERIFY(accessible != nullptr);
      QVERIFY(!accessible->text(QAccessible::Name).isEmpty());
      QCOMPARE(accessible->text(QAccessible::Description), item->property("text").toString());
    }

    fixture.controller.setStorageDiagnosticsAvailability(false, 0, 0);
    QTRY_COMPARE(main->property("text").toString(), unavailable);
    QCOMPARE(pages->property("text").toString(), unavailable);
    QCOMPARE(sidecars->property("text").toString(),
             QStringLiteral("Unavailable / Unavailable / Unavailable"));
    fixture.controller.setStorageDiagnosticsAvailability(false, 4096, 0);
    QTRY_COMPARE(main->property("text").toString(), unavailable);
    fixture.controller.setStorageDiagnosticsAvailability(false, 0, 196608);
    QTRY_COMPARE(pages->property("text").toString(), unavailable);

    fixture.controller.setStorageDiagnosticsAvailability(true, 4096, 196608);
    QTRY_COMPARE(sidecars->property("text").toString(), QStringLiteral("%1 / %2 / %3")
      .arg(fixture.controller.formatBytesForUi(fixture.controller.storageWalBytes()))
      .arg(fixture.controller.formatBytesForUi(fixture.controller.storageShmBytes()))
      .arg(fixture.controller.formatBytesForUi(fixture.controller.storageJournalBytes())));
    QVERIFY(sessions->property("text").toString() != unavailable);
    QVERIFY(rows->property("text").toString() != unavailable);
    QVERIFY(objects->property("text").toString().contains(QStringLiteral("files")));
    auto* summaryGrid = qobject_cast<QQuickItem*>(
      dialog->findChild<QObject*>(QStringLiteral("settingsCacheSummaryGrid")));
    QVERIFY(summaryGrid != nullptr);
    for (const char* name : {"settingsDatabaseFootprintText", "settingsReusableSpaceText",
                             "settingsStorageMeasurementText", "settingsDatabaseFreeSpaceText"})
    {
      QQuickItem* item = textItem(name);
      QVERIFY(item != nullptr);
      QTRY_VERIFY(item->width() > 0);
      const QRectF bounds = itemRectIn(item, summaryGrid);
      QVERIFY(bounds.left() >= 0 && bounds.right() <= summaryGrid->width() + 1);
      QVERIFY(item->property("contentHeight").toReal() <= item->height() + 1);
      QVERIFY(!item->property("truncated").toBool());
    }
    auto* freshness = textItem("settingsStorageMeasurementText");
    fixture.controller.setStorageMeasuredAtMs(QDateTime::currentMSecsSinceEpoch() - 60000);
    QTRY_VERIFY(freshness->property("text").toString().contains(QStringLiteral("Outdated")));
    fixture.controller.setStorageMeasuredAtMs(0);
    QTRY_VERIFY(freshness->property("text").toString().contains(QStringLiteral("Unavailable")));
    for (const char* name : {"settingsReusableSpaceToolTip", "settingsFreeSpaceToolTip"})
    {
      QObject* tooltip = dialog->findChild<QObject*>(QString::fromLatin1(name));
      QVERIFY(tooltip != nullptr);
      QVERIFY(tooltip->property("width").toReal() <= dialog->property("availableWidth").toReal());
      auto* text = qobject_cast<QQuickItem*>(tooltip->property("contentItem").value<QObject*>());
      QVERIFY(text != nullptr);
      QTRY_VERIFY(text->property("contentHeight").toReal() <= text->height() + 1);
    }
    QCOMPARE(fixture.controller.storageRetentionRequests(), 0);
    const int detailedRequests = fixture.controller.storageDiagnosticsRefreshRequests();
    QObject* inspect = dialog->findChild<QObject*>(QStringLiteral("inspectStorageRetentionButton"));
    QVERIFY(inspect != nullptr);
    QVERIFY(QMetaObject::invokeMethod(inspect, "click"));
    QCOMPARE(fixture.controller.storageRetentionRequests(), 1);
    QCOMPARE(fixture.controller.storageDiagnosticsRefreshRequests(), detailedRequests);
    for (const char* name : {"storageCleanupSummaryText", "storageCleanupDetailText",
                             "storageRetentionStateText", "storageRetainedSessionReason",
                             "storageRetainedSessionScopes"})
    {
      QQuickItem* item = qobject_cast<QQuickItem*>(findVisualChild(panel, QString::fromLatin1(name)));
      QVERIFY2(item != nullptr, name);
      QTRY_VERIFY(item->width() > 0);
      QTRY_VERIFY(item->property("contentHeight").toReal() <= item->height() + 1);
      const auto insidePanel = [item, panel]() {
        const QRectF bounds = itemRectIn(item, panel);
        return bounds.left() >= -1 && bounds.right() <= panel->width() + 1
               && bounds.top() >= -1 && bounds.bottom() <= panel->height() + 1;
      };
      QTRY_VERIFY2(insidePanel(), qPrintable(QStringLiteral("%1 at %2 px; panel=%3x%4, item=%5x%6")
        .arg(item->objectName()).arg(width).arg(panel->width()).arg(panel->height())
        .arg(item->width()).arg(item->height())));
      QVERIFY(!item->property("truncated").toBool());
    }
    QObject* issues = findVisualChild(panel, QStringLiteral("retainedWorkScanIssuesButton"));
    QVERIFY(issues != nullptr);
    QVERIFY(QMetaObject::invokeMethod(issues, "click"));
    QTRY_VERIFY(fixture.controller.directoryIssuesOpenedHistory());
    QVERIFY(fixture.controller.directoryIssuesOpenedScope().startsWith(QStringLiteral("D:/fixture/")));
    QObject* issuesDialog = findRequired(window, "scanIssuesDialog");
    QCOMPARE(issuesDialog->findChild<QObject*>(QStringLiteral("directoryIssueSessionFilter"))
               ->property("currentIndex").toInt(), 1);
    QCOMPARE(issuesDialog->findChild<QObject*>(QStringLiteral("directoryIssueActivityFilter"))
               ->property("currentIndex").toInt(), 2);
    QVERIFY(QMetaObject::invokeMethod(issuesDialog, "close"));
    QVERIFY(QMetaObject::invokeMethod(dialog, "close"));
  }

  void settingsStorageDiagnosticsDoNotCompeteWithScanning()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();

    QObject* settingsButton = findRequired(window, "settingsButton");
    QObject* dialog = findRequired(window, "settingsDialog");
    QObject* refreshButton = dialog
      ? dialog->findChild<QObject*>(QStringLiteral("refreshStorageDiagnosticsButton")) : nullptr;
    QVERIFY(settingsButton != nullptr);
    QVERIFY(dialog != nullptr);
    QVERIFY(refreshButton != nullptr);
    QVERIFY(QMetaObject::invokeMethod(settingsButton, "click"));
    QTRY_VERIFY(dialog->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(findRequired(window, "settingsNavStorage"), "click"));
    QTRY_COMPARE(dialog->property("activeCategoryIndex").toInt(), 3);
    QTRY_VERIFY(refreshButton->property("enabled").toBool());
    const int admitted = fixture.controller.storageDiagnosticsRefreshRequests();

    fixture.controller.setScanning(true);
    QTRY_VERIFY(!refreshButton->property("enabled").toBool());
    QVERIFY(refreshButton->property("accessibleDescription").toString().contains(
      QStringLiteral("scanning")));
    fixture.controller.setScanPaused(true);
    QTRY_VERIFY(!refreshButton->property("enabled").toBool());
    QCOMPARE(fixture.controller.storageDiagnosticsRefreshRequests(), admitted);

    fixture.controller.setScanPaused(false);
    fixture.controller.setScanning(false);
    for (int phase = 1; phase <= 5; ++phase)
    {
      fixture.controller.setScanStartState(phase, false);
      QTRY_VERIFY(!refreshButton->property("enabled").toBool());
    }
    fixture.controller.setScanStartState(6, true);
    QTRY_VERIFY(refreshButton->property("enabled").toBool());
    QVERIFY(QMetaObject::invokeMethod(refreshButton, "click"));
    QCOMPARE(fixture.controller.storageDiagnosticsRefreshRequests(), admitted + 1);
    QVERIFY(QMetaObject::invokeMethod(dialog, "close"));
  }

  void cacheHealthDialogExposesBoundedScopeStatusAndSafeActions()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QTest::qWait(100);

    QObject* navHealth = findRequired(window, "navHealthButton");
    QObject* cacheButton = findRequired(window, "healthOpenCacheButton");
    QObject* dialog = findRequired(window, "cacheHealthDialog");
    QVERIFY(navHealth != nullptr);
    QVERIFY(QMetaObject::invokeMethod(navHealth, "click"));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 3);
    QObject* verifyButton = findRequired(window, "verifyCacheHealthButton");
    QObject* refreshButton = findRequired(window, "refreshCacheHealthButton");
    QObject* copyButton = findRequired(window, "copyCacheHealthButton");
    QObject* oldestFirstCheckBox = findRequired(window, "cacheVerificationOldestFirstCheckBox");
    QObject* pauseButton = findRequired(window, "pauseCacheVerificationButton");
    QObject* resumeButton = findRequired(window, "resumeCacheVerificationButton");
    QObject* cancelButton = findRequired(window, "cancelCacheVerificationButton");
    QObject* restartButton = findRequired(window, "restartCacheVerificationButton");
    QObject* storagePanel = findRequired(window, "storageDiagnosticsPanel");
    QObject* storageAvailability = findRequired(window, "storageDiagnosticsAvailabilityText");
    QObject* storageCopyButton =
      dialog != nullptr ? dialog->findChild<QObject*>(QStringLiteral("copyStorageDiagnosticsButton"))
                        : nullptr;
    QObject* storageRefreshButton =
      dialog != nullptr ? dialog->findChild<QObject*>(QStringLiteral("refreshStorageDiagnosticsButton"))
                        : nullptr;
    QObject* storageResetButton =
      dialog != nullptr ? dialog->findChild<QObject*>(QStringLiteral("resetScanCacheButton"))
                        : nullptr;
    QObject* storageOptimizeButton =
      dialog != nullptr ? dialog->findChild<QObject*>(QStringLiteral("optimizeStorageButton"))
                        : nullptr;
    QVERIFY(cacheButton != nullptr);
    QVERIFY(dialog != nullptr);
    QVERIFY(verifyButton != nullptr);
    QVERIFY(refreshButton != nullptr);
    QVERIFY(copyButton != nullptr);
    QVERIFY(oldestFirstCheckBox != nullptr);
    QVERIFY(pauseButton != nullptr);
    QVERIFY(resumeButton != nullptr);
    QVERIFY(cancelButton != nullptr);
    QVERIFY(restartButton != nullptr);
    QVERIFY(storagePanel != nullptr);
    QVERIFY(storageAvailability != nullptr);
    QVERIFY(storageCopyButton != nullptr);
    QVERIFY(storageRefreshButton != nullptr);
    QVERIFY(storageResetButton != nullptr);
    QVERIFY(storageOptimizeButton != nullptr);

    QVERIFY(QMetaObject::invokeMethod(cacheButton, "click"));
    QTRY_VERIFY(dialog->property("visible").toBool());
    QTRY_VERIFY(findRequired(window, "cacheHealthScopeRow") != nullptr);
    QVERIFY(popupIsCenteredAndClamped(dialog));
    QVERIFY(!dialog->property("showTechnicalDetails").toBool());
    QVERIFY(!storagePanel->property("visible").toBool());
    QVERIFY(!copyButton->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(findRequired(window, "cacheHealthTechnicalDetailsButton"), "click"));
    QTRY_VERIFY(dialog->property("showTechnicalDetails").toBool());
    QVERIFY(copyButton->property("visible").toBool());
    QVERIFY(verifyButton->property("enabled").toBool());
    QVERIFY(refreshButton->property("enabled").toBool());
    QVERIFY(copyButton->property("enabled").toBool());
    QVERIFY(storagePanel->property("visible").toBool());
    QVERIFY(storageAvailability->property("text").toString().contains(QStringLiteral("snapshot")));
    QVERIFY(storageCopyButton->property("enabled").toBool());
    QVERIFY(storageRefreshButton->property("enabled").toBool());
    QVERIFY(storageResetButton->property("enabled").toBool());
    QVERIFY(storageOptimizeButton->property("enabled").toBool());
    const int refreshRequestsBefore = fixture.controller.storageDiagnosticsRefreshRequests();
    QVERIFY(QMetaObject::invokeMethod(storageRefreshButton, "click"));
    QVERIFY(fixture.controller.storageDiagnosticsRefreshRequests() > refreshRequestsBefore);
    QVERIFY(QMetaObject::invokeMethod(storageCopyButton, "click"));
    QCOMPARE(
      fixture.controller.capturedClipboardText(),
      QStringLiteral("FS Dedup Cleaner storage diagnostics"));

    QVERIFY(QMetaObject::invokeMethod(copyButton, "click"));
    QCOMPARE(fixture.controller.capturedClipboardText(), QStringLiteral("Cache health"));
    QVERIFY(QMetaObject::invokeMethod(verifyButton, "click"));
    QTRY_VERIFY(fixture.controller.cacheHealthVerificationInProgress());
    QVERIFY(fixture.controller.cacheVerificationPrioritizeOldest());
    QVERIFY(pauseButton->property("visible").toBool());
    QVERIFY(cancelButton->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(pauseButton, "click"));
    QTRY_COMPARE(fixture.controller.cacheVerificationState(), 4);
    QVERIFY(resumeButton->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(resumeButton, "click"));
    QTRY_COMPARE(fixture.controller.cacheVerificationState(), 2);
    QVERIFY(QMetaObject::invokeMethod(cancelButton, "click"));
    QTRY_COMPARE(fixture.controller.cacheVerificationState(), 6);
    QVERIFY(findRequired(window, "closeCacheHealthButton")->property("enabled").toBool());

    // Closing the parent must also dismiss the restart confirmation, which belongs to the overlay.
    // Otherwise Escape or title-bar close leaves an orphan modal.
    QVERIFY(QMetaObject::invokeMethod(restartButton, "click"));
    QObject* restartConfirmation = findRequired(window, "restartCacheVerificationConfirmation");
    QVERIFY(restartConfirmation != nullptr);
    QTRY_VERIFY(restartConfirmation->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(dialog, "close"));
    QTRY_VERIFY(!dialog->property("visible").toBool());
    QTRY_VERIFY(!restartConfirmation->property("visible").toBool());

    QVERIFY(QMetaObject::invokeMethod(cacheButton, "click"));
    QTRY_VERIFY(dialog->property("visible").toBool());
    // Refresh only reloads the saved summary. It must not start another verifier or block closing
    // this restartable background-work dialog.
    QVERIFY(QMetaObject::invokeMethod(refreshButton, "click"));
    QVERIFY(!fixture.controller.cacheHealthVerificationInProgress());

    fixture.controller.setCacheHealthScopeRows({QVariantMap{
      {QStringLiteral("scope"), QStringLiteral("I:/fixture")},
      {QStringLiteral("stateLabel"), QStringLiteral("Unavailable")},
      {QStringLiteral("checked"), 12},
      {QStringLiteral("removed"), 3},
      {QStringLiteral("changed"), 2},
      {QStringLiteral("unresolved"), 4},
      {QStringLiteral("unavailable"), true},
      {QStringLiteral("reason"), QStringLiteral("The volume is offline.")},
    }});
    QObject* unavailableRow = findRequired(window, "cacheHealthScopeRow");
    QTRY_COMPARE(
      unavailableRow->property("modelData").toMap().value(QStringLiteral("stateLabel")).toString(),
      QStringLiteral("Unavailable"));
    const QVariantMap unavailableData = unavailableRow->property("modelData").toMap();
    QVERIFY(unavailableData.value(QStringLiteral("unavailable")).toBool());
    QCOMPARE(unavailableData.value(QStringLiteral("unresolved")).toLongLong(), 4LL);
  }

  void cacheHealthDialogShowsManualTelemetryAndRetainsItAfterReopen()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QTest::qWait(100);

    QObject* navHealth = findRequired(window, "navHealthButton");
    QObject* cacheButton = findRequired(window, "healthOpenCacheButton");
    QObject* dialog = findRequired(window, "cacheHealthDialog");
    QVERIFY(navHealth != nullptr);
    QVERIFY(QMetaObject::invokeMethod(navHealth, "click"));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 3);
    QVERIFY(QMetaObject::invokeMethod(cacheButton, "click"));
    QTRY_VERIFY(dialog->property("visible").toBool());

    fixture.controller.setCacheHealthScopeRows({QVariantMap{
      {QStringLiteral("scope"), QStringLiteral("I:/fixture")},
      {QStringLiteral("manualRun"), true},
      {QStringLiteral("runStateLabel"), QStringLiteral("Paused")},
      {QStringLiteral("runChecked"), 1234},
      {QStringLiteral("runTotal"), 5000},
      {QStringLiteral("runRemaining"), 3766},
      {QStringLiteral("runUnresolved"), 7},
      {QStringLiteral("runWithIssues"), true},
      {QStringLiteral("unavailable"), true},
    }});
    fixture.controller.setCacheVerificationTelemetry(
      1,
      4,
      5000,
      1234,
      3766,
      12,
      8,
      7,
      3661000,
      QStringLiteral("Waiting for the ordered database writer."),
      true);

    QObject* telemetryPanel = findRequired(window, "cacheVerificationTelemetryPanel");
    QObject* modeText = findRequired(window, "cacheVerificationModeText");
    QObject* runStatusText = findRequired(window, "cacheVerificationRunStatusText");
    QObject* outcomeText = findRequired(window, "cacheVerificationOutcomeText");
    QObject* boundaryText = findRequired(window, "cacheVerificationTelemetryBoundaryText");
    QObject* resumeText = findRequired(window, "cacheVerificationResumeStatusText");
    QObject* scopeOutcome = findRequired(window, "cacheHealthScopeRunOutcomeText");
    QTRY_VERIFY(!telemetryPanel->property("visible").toBool());
    QVERIFY(!scopeOutcome->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(findRequired(window, "cacheHealthTechnicalDetailsButton"), "click"));
    QTRY_VERIFY(telemetryPanel->property("visible").toBool());
    QVERIFY(modeText->property("text").toString().contains(QStringLiteral("Manual full pass")));
    QVERIFY(modeText->property("text").toString().contains(QStringLiteral("oldest")));
    QVERIFY(runStatusText->property("text").toString().contains(QStringLiteral("01:01:01")));
    QVERIFY(runStatusText->property("text").toString().contains(QStringLiteral("1")));
    QVERIFY(outcomeText->property("text").toString().contains(QStringLiteral("12")));
    QVERIFY(outcomeText->property("text").toString().contains(QStringLiteral("8")));
    QVERIFY(outcomeText->property("text").toString().contains(QStringLiteral("7")));
    QVERIFY(boundaryText->property("text").toString().contains(
      QStringLiteral("Waiting for the ordered database writer.")));
    QVERIFY(resumeText->property("visible").toBool());
    QVERIFY(resumeText->property("text").toString().contains(QStringLiteral("resume is available")));
    QVERIFY(scopeOutcome->property("visible").toBool());
    QVERIFY(scopeOutcome->property("text").toString().contains(QStringLiteral("Unavailable")));
    QVERIFY(scopeOutcome->property("text").toString().contains(QStringLiteral("7")));

    const QString retainedMode = modeText->property("text").toString();
    const QString retainedOutcome = outcomeText->property("text").toString();
    QVERIFY(QMetaObject::invokeMethod(dialog, "close"));
    QTRY_VERIFY(!dialog->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(cacheButton, "click"));
    QTRY_VERIFY(dialog->property("visible").toBool());
    QCOMPARE(findRequired(window, "cacheVerificationModeText")->property("text").toString(),
             retainedMode);
    QCOMPARE(findRequired(window, "cacheVerificationOutcomeText")->property("text").toString(),
             retainedOutcome);
  }

  void cacheHealthDialogShowsCompletedScopeOutcome()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QTest::qWait(100);

    QObject* navHealth = findRequired(window, "navHealthButton");
    QObject* cacheButton = findRequired(window, "healthOpenCacheButton");
    QObject* dialog = findRequired(window, "cacheHealthDialog");
    QVERIFY(navHealth != nullptr);
    QVERIFY(QMetaObject::invokeMethod(navHealth, "click"));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 3);
    QVERIFY(QMetaObject::invokeMethod(cacheButton, "click"));
    QTRY_VERIFY(dialog->property("visible").toBool());

    fixture.controller.setCacheHealthScopeRows({QVariantMap{
      {QStringLiteral("scope"), QStringLiteral("C:/completed")},
      {QStringLiteral("stateLabel"), QStringLiteral("Verified")},
      {QStringLiteral("checked"), 42},
      {QStringLiteral("unresolved"), 0},
      {QStringLiteral("unavailable"), false},
      {QStringLiteral("manualRun"), true},
      {QStringLiteral("runStateLabel"), QStringLiteral("Complete")},
      {QStringLiteral("runChecked"), 42},
      {QStringLiteral("runTotal"), 42},
      {QStringLiteral("runRemaining"), 0},
      {QStringLiteral("runUnresolved"), 0},
      {QStringLiteral("runWithIssues"), false},
    }});

    QObject* scopeOutcome = findRequired(window, "cacheHealthScopeRunOutcomeText");
    QVERIFY(!dialog->property("showTechnicalDetails").toBool());
    QTRY_VERIFY(!scopeOutcome->property("visible").toBool());
    QVERIFY(dialog->setProperty("showTechnicalDetails", true));
    QTRY_VERIFY(scopeOutcome->property("visible").toBool());
    const QString outcome = scopeOutcome->property("text").toString();
    QVERIFY(outcome.contains(QStringLiteral("Complete")));
    QVERIFY(!outcome.contains(QStringLiteral("Waiting for verification")));
  }

  void cacheHealthDialogResponsiveActionLayoutKeepsTextInsideBorders()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QTest::qWait(100);

    QObject* navHealth = findRequired(window, "navHealthButton");
    QObject* cacheButton = findRequired(window, "healthOpenCacheButton");
    QObject* dialog = findRequired(window, "cacheHealthDialog");
    QVERIFY(navHealth != nullptr);
    QVERIFY(QMetaObject::invokeMethod(navHealth, "click"));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 3);
    auto* actionPanel = qobject_cast<QQuickItem*>(
      findRequired(window, "cacheVerificationActionPanel"));
    auto* actionControls = qobject_cast<QQuickItem*>(
      findRequired(window, "cacheVerificationActionControls"));
    auto* actionGrid = qobject_cast<QQuickItem*>(
      findRequired(window, "cacheVerificationActionGrid"));
    auto* summary = qobject_cast<QQuickItem*>(
      findRequired(window, "cacheVerificationSummaryText"));
    auto* badges = qobject_cast<QQuickItem*>(findRequired(window, "cacheHealthSummaryBadges"));
    auto* livePanel = qobject_cast<QQuickItem*>(findRequired(window, "cacheHealthLiveStatusPanel"));
    auto* liveMode = qobject_cast<QQuickItem*>(findRequired(window, "cacheHealthVerificationModeText"));
    auto* liveStatus = qobject_cast<QQuickItem*>(findRequired(window, "cacheVerificationLiveStatusText"));
    auto* liveScope = qobject_cast<QQuickItem*>(findRequired(window, "cacheHealthLiveScopeText"));
    auto* liveWait = qobject_cast<QQuickItem*>(findRequired(window, "cacheHealthLiveWaitText"));
    QVERIFY(cacheButton != nullptr);
    QVERIFY(dialog != nullptr);
    QVERIFY(actionPanel != nullptr);
    QVERIFY(actionControls != nullptr);
    QVERIFY(actionGrid != nullptr);
    QVERIFY(summary != nullptr);
    QVERIFY(badges != nullptr);
    QVERIFY(livePanel != nullptr);
    QVERIFY(liveMode != nullptr);
    QVERIFY(liveStatus != nullptr);
    QVERIFY(liveScope != nullptr);
    QVERIFY(liveWait != nullptr);
    QVERIFY(QMetaObject::invokeMethod(cacheButton, "click"));
    QTRY_VERIFY(dialog->property("visible").toBool());

    // Exercise the longest normal strings as well as the narrow popup path.
    fixture.controller.setCacheHealthScopeRows({QVariantMap{
      {QStringLiteral("scope"), QStringLiteral("D:/a very long configured cache scope/with many nested folders")},
      {QStringLiteral("stateLabel"), QStringLiteral("Unavailable")},
      {QStringLiteral("checked"), 1234567},
      {QStringLiteral("removed"), 12345},
      {QStringLiteral("changed"), 6789},
      {QStringLiteral("unresolved"), 321},
      {QStringLiteral("unavailable"), true},
      {QStringLiteral("reason"), QStringLiteral(
        "The configured volume is temporarily unavailable; reconnect it and retry verification "
        "after the filesystem has settled.")},
    }});
    fixture.controller.setCacheVerificationTelemetry(
      1,
      4,
      9876543,
      1234567,
      8641976,
      12345,
      6789,
      321,
      3723000,
      QStringLiteral(
        "Waiting for the database reader barrier to close before saving this verification "
      "boundary; no work is lost and the saved cursor remains resumable."),
      true);
    fixture.controller.setCacheHealthLiveState(
      true,
      2,
      QStringLiteral("Checking files"),
      QStringLiteral("D:/a very long configured cache scope/with many nested folders and a cloud provider"),
      QStringLiteral(
        "Waiting for the database reader barrier to close before saving this verification boundary; "
        "no work is lost and the saved cursor remains resumable."));
    QTRY_VERIFY(!livePanel->property("visible").toBool());
    QVERIFY(dialog->setProperty("showTechnicalDetails", true));
    QTRY_VERIFY(livePanel->property("visible").toBool());
    QTRY_VERIFY(livePanel->width() > 100);

    const QStringList responsiveWidths{QStringLiteral("360"), QStringLiteral("520"), QStringLiteral("820")};
    const QStringList controlNames{
      QStringLiteral("cacheVerificationOldestFirstCheckBox"),
      QStringLiteral("verifyCacheHealthButton"),
      QStringLiteral("pauseCacheVerificationButton"),
      QStringLiteral("resumeCacheVerificationButton"),
      QStringLiteral("cancelCacheVerificationButton"),
      QStringLiteral("restartCacheVerificationButton"),
      QStringLiteral("refreshCacheHealthButton"),
    };

    for (const QString& width : responsiveWidths)
    {
      dialog->setProperty("width", width.toInt());
      QTRY_VERIFY(actionPanel->width() > 100);
      QCoreApplication::processEvents();

      QCOMPARE(actionGrid->property("columns").toInt(), width.toInt() >= 520 ? 2 : 1);
      auto* verifyControl = qobject_cast<QQuickItem*>(
        findRequired(window, "verifyCacheHealthButton"));
      auto* refreshControl = qobject_cast<QQuickItem*>(
        findRequired(window, "refreshCacheHealthButton"));
      QVERIFY(verifyControl != nullptr);
      QVERIFY(refreshControl != nullptr);
      if (width.toInt() >= 520)
      {
        QTRY_VERIFY_WITH_TIMEOUT(
          qAbs(itemRectIn(verifyControl, actionGrid).y()
               - itemRectIn(refreshControl, actionGrid).y()) <= 1.0,
          1000);
      }
      else
      {
        QTRY_VERIFY_WITH_TIMEOUT(
          itemRectIn(refreshControl, actionGrid).y()
            > itemRectIn(verifyControl, actionGrid).y(),
          1000);
      }
      const QRectF verifyRect = itemRectIn(verifyControl, actionGrid);
      const QRectF refreshRect = itemRectIn(refreshControl, actionGrid);
      if (width.toInt() >= 520)
      {
        QVERIFY2(qAbs(verifyRect.y() - refreshRect.y()) <= 1.0,
                 qPrintable(QStringLiteral("idle actions are not aligned at width %1 (verify y=%2, refresh y=%3)")
                              .arg(width).arg(verifyRect.y()).arg(refreshRect.y())));
      }
      else
      {
        QVERIFY2(refreshRect.y() > verifyRect.y(),
                 qPrintable(QStringLiteral("idle actions did not stack at width %1").arg(width)));
      }

      const QRectF summaryRect = itemRectIn(summary, actionPanel);
      const QRectF controlsRect = itemRectIn(actionControls, actionPanel);
      QVERIFY2(summaryRect.bottom() <= controlsRect.top() + 1,
               qPrintable(QStringLiteral("summary overlaps controls at width %1").arg(width)));
      QVERIFY2(controlsRect.bottom() <= actionPanel->height() + 1,
               qPrintable(QStringLiteral("controls cross action-panel border at width %1")
                            .arg(width)
                          + QStringLiteral(" controls=(%1,%2 %3x%4), panel=%5x%6")
                              .arg(controlsRect.x())
                              .arg(controlsRect.y())
                              .arg(controlsRect.width())
                              .arg(controlsRect.height())
                              .arg(actionPanel->width())
                              .arg(actionPanel->height())));
      QVERIFY2(summaryRect.left() >= -1 && summaryRect.right() <= actionPanel->width() + 1,
               qPrintable(QStringLiteral("summary crosses action-panel border at width %1").arg(width)));

      QList<QQuickItem*> visibleBadges;
      for (QQuickItem* badge : badges->childItems())
      {
        if (!badge->property("visible").toBool())
          continue;
        visibleBadges.push_back(badge);
        const QRectF badgeRect = itemRectIn(badge, badges);
        QVERIFY2(
          badgeRect.left() >= -1 && badgeRect.right() <= badges->width() + 1
            && badgeRect.top() >= -1 && badgeRect.bottom() <= badges->height() + 1,
          qPrintable(QStringLiteral("summary badge crosses flow border at width %1")
                       .arg(width)
                     + QStringLiteral(" rect=(%1,%2 %3x%4), badges=%5x%6")
                         .arg(badgeRect.x())
                         .arg(badgeRect.y())
                         .arg(badgeRect.width())
                         .arg(badgeRect.height())
                         .arg(badges->width())
                         .arg(badges->height())));
      }
      for (int i = 0; i < visibleBadges.size(); ++i)
      {
        for (int j = i + 1; j < visibleBadges.size(); ++j)
          QVERIFY2(!itemsOverlap(visibleBadges.at(i), visibleBadges.at(j), badges),
                   qPrintable(QStringLiteral("summary badges overlap at width %1").arg(width)));
      }

      QList<QQuickItem*> visibleControls;
      for (const QString& name : controlNames)
      {
        auto* control = qobject_cast<QQuickItem*>(findRequired(window, qPrintable(name)));
        QVERIFY(control != nullptr);
        if (control->property("visible").toBool()) visibleControls.push_back(control);
        const QRectF rect = itemRectIn(control, actionControls);
        QVERIFY2(
          rect.left() >= -1 && rect.right() <= actionControls->width() + 1
            && rect.top() >= -1 && rect.bottom() <= actionControls->height() + 1,
          qPrintable(QStringLiteral("control crosses flow border at width %1: %2")
                       .arg(width, name)
                       + QStringLiteral(" rect=(%1,%2 %3x%4), flow=%5x%6")
                           .arg(rect.x())
                           .arg(rect.y())
                           .arg(rect.width())
                           .arg(rect.height())
                           .arg(actionControls->width())
                           .arg(actionControls->height())));
      }
      for (int i = 0; i < visibleControls.size(); ++i)
      {
        for (int j = i + 1; j < visibleControls.size(); ++j)
          QVERIFY2(!itemsOverlap(visibleControls.at(i), visibleControls.at(j), actionControls),
                   qPrintable(QStringLiteral("controls overlap at width %1: %2 and %3")
                                .arg(width,
                                     visibleControls.at(i)->objectName(),
                                     visibleControls.at(j)->objectName())
                              + QStringLiteral(" first=(%1,%2 %3x%4), second=(%5,%6 %7x%8)")
                                  .arg(itemRectIn(visibleControls.at(i), actionControls).x())
                                  .arg(itemRectIn(visibleControls.at(i), actionControls).y())
                                  .arg(itemRectIn(visibleControls.at(i), actionControls).width())
                                  .arg(itemRectIn(visibleControls.at(i), actionControls).height())
                                  .arg(itemRectIn(visibleControls.at(j), actionControls).x())
                                  .arg(itemRectIn(visibleControls.at(j), actionControls).y())
                                  .arg(itemRectIn(visibleControls.at(j), actionControls).width())
                                  .arg(itemRectIn(visibleControls.at(j), actionControls).height())));
      }

      auto* telemetryPanel = qobject_cast<QQuickItem*>(
        findRequired(window, "cacheVerificationTelemetryPanel"));
      auto* boundaryText = qobject_cast<QQuickItem*>(
        findRequired(window, "cacheVerificationTelemetryBoundaryText"));
      QVERIFY(telemetryPanel != nullptr);
      QVERIFY(boundaryText != nullptr);
      const QRectF boundaryRect = itemRectIn(boundaryText, telemetryPanel);
      QVERIFY2(boundaryRect.bottom() <= telemetryPanel->height() + 1,
               qPrintable(QStringLiteral("telemetry text crosses border at width %1").arg(width)));

      for (QQuickItem* liveText : {liveMode, liveStatus, liveScope, liveWait})
      {
        if (!liveText->property("visible").toBool())
          continue;
        const QRectF liveRect = itemRectIn(liveText, livePanel);
        QVERIFY2(
          liveRect.left() >= -1 && liveRect.right() <= livePanel->width() + 1
            && liveRect.top() >= -1 && liveRect.bottom() <= livePanel->height() + 1,
          qPrintable(QStringLiteral("live status text crosses panel border at width %1")
                       .arg(width)
                     + QStringLiteral(" object=%1 rect=(%2,%3 %4x%5), panel=%6x%7")
                         .arg(liveText->objectName())
                         .arg(liveRect.x())
                         .arg(liveRect.y())
                         .arg(liveRect.width())
                         .arg(liveRect.height())
                         .arg(livePanel->width())
                         .arg(livePanel->height())));
      }
    }
  }

  void databaseDecisionOffersSafeAsyncCandidateActionsAndCancel()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QTest::qWait(100);

    QObject* decision = findRequired(window, "databaseDecisionDialog");
    QObject* migrateButton = findRequired(window, "migrateDatabaseButton");
    QObject* freshButton = findRequired(window, "createFreshDatabaseButton");
    QObject* existingButton = findRequired(window, "useExistingDatabaseButton");
    QObject* cancelButton = findRequired(window, "cancelDatabaseDecisionButton");
    QVERIFY(decision != nullptr);
    QVERIFY(migrateButton != nullptr);
    QVERIFY(freshButton != nullptr);
    QVERIFY(existingButton != nullptr);
    QVERIFY(cancelButton != nullptr);

    fixture.controller.setDatabaseCandidate(
      QStringLiteral("D:/dedup-index/dedup_cache_safe.sqlite"), false, true);
    QVERIFY(QMetaObject::invokeMethod(decision, "open"));
    QTRY_VERIFY(decision->property("visible").toBool());
    QVERIFY(popupIsCenteredAndClamped(decision));
    QVERIFY(migrateButton->property("enabled").toBool());
    QVERIFY(freshButton->property("enabled").toBool());
    QVERIFY(!existingButton->property("visible").toBool());
    QVERIFY(
      freshButton->property("accessibleDescription")
        .toString()
        .contains(QStringLiteral("Your folders, settings and files are kept")));

    QVERIFY(QMetaObject::invokeMethod(cancelButton, "click"));
    QTRY_VERIFY(!decision->property("visible").toBool());
    QCOMPARE(fixture.controller.databaseCandidateDismissals(), 1);
    QCOMPARE(fixture.controller.databaseMigrationRequests(), 0);
    QCOMPARE(fixture.controller.freshDatabaseRequests(), 0);

    fixture.controller.setDatabaseCandidate(
      QStringLiteral("D:/existing/dedup_cache_safe.sqlite"),
      true,
      true,
      QStringLiteral("A compatible database is ready to use."));
    QVERIFY(QMetaObject::invokeMethod(decision, "open"));
    QTRY_VERIFY(decision->property("visible").toBool());
    QTRY_VERIFY(existingButton->property("visible").toBool());
    QVERIFY(existingButton->property("enabled").toBool());
    QVERIFY(!migrateButton->property("enabled").toBool());
    QVERIFY(!freshButton->property("enabled").toBool());
    QVERIFY(QMetaObject::invokeMethod(existingButton, "click"));
    QCOMPARE(fixture.controller.existingDatabaseRequests(), 1);
    QCOMPARE(fixture.controller.databaseCandidateDismissals(), 1);
  }

  void databaseDecisionOffersOnlyStartFreshWhenCurrentDataIsMissing()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QTest::qWait(100);

    QObject* decision = findRequired(window, "databaseDecisionDialog");
    QObject* migrateButton = findRequired(window, "migrateDatabaseButton");
    QObject* spaceText = findRequired(window, "databaseCandidateSpaceText");
    QObject* explanation = findRequired(window, "freshDatabaseExplanation");
    fixture.controller.setDatabaseCandidate(
      QStringLiteral("D:/dedup-index/dedup_cache_safe.sqlite"), false, true);
    QVERIFY(QMetaObject::invokeMethod(decision, "open"));
    QTRY_VERIFY(decision->property("visible").toBool());
    QVERIFY(migrateButton->property("visible").toBool());
    QVERIFY(
      explanation->property("text").toString().contains(
        QStringLiteral("Recycle Bin history are kept")));

    fixture.controller.setCurrentDatabaseMissing();
    QTRY_VERIFY(!migrateButton->property("visible").toBool());
    QVERIFY(findRequired(window, "createFreshDatabaseButton")->property("enabled").toBool());
    QVERIFY(!spaceText->property("text").toString().contains(QStringLiteral("Moving")));
    QVERIFY(
      explanation->property("text").toString().contains(QStringLiteral("nothing to move")));
  }

  void workspaceSplittersSupportKeyboardBoundsAndPersistence()
  {
    qreal persistedMasterWidth = 0;

    {
      UiFixture fixture;
      fixture.controller.populateModels();
      QQuickWindow* window = fixture.load();
      QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
      window->show();
      QVERIFY(QMetaObject::invokeMethod(window, "navigateToPage", Q_ARG(QVariant, 1)));
      QTRY_COMPARE(window->property("activePageIndex").toInt(), 1);
      QTest::qWait(100);

      auto* resultsHandle =
        qobject_cast<QQuickItem*>(findRequired(window, "resultsPaneSplitterHandle"));
      auto* masterPane = qobject_cast<QQuickItem*>(findRequired(window, "reviewMasterPane"));
      QVERIFY(resultsHandle != nullptr);
      QVERIFY(masterPane != nullptr);

      const qreal initialMasterWidth = masterPane->width();
      resultsHandle->forceActiveFocus();
      QTRY_VERIFY(resultsHandle->hasActiveFocus());
      QTest::keyClick(window, Qt::Key_Right, Qt::ShiftModifier);
      QTRY_VERIFY(masterPane->width() > initialMasterWidth);
      persistedMasterWidth = masterPane->width();

      QAccessibleInterface* resultsAccessible =
        QAccessible::queryAccessibleInterface(resultsHandle);
      QVERIFY(resultsAccessible != nullptr);
      QCOMPARE(resultsAccessible->role(), QAccessible::Splitter);
      QVERIFY(!resultsAccessible->text(QAccessible::Description).isEmpty());
    }

    QSettings persistedSettings;
    persistedSettings.sync();
    QVERIFY(persistedSettings.contains(QStringLiteral("WorkspaceLayoutV1/reviewSplitRatio")));

    {
      UiFixture restartedFixture;
      restartedFixture.controller.populateModels();
      QQuickWindow* restartedWindow = restartedFixture.load();
      QVERIFY2(
        restartedWindow != nullptr,
        qPrintable(warningReport(restartedFixture.warnings)));
      restartedWindow->show();
      QVERIFY(QMetaObject::invokeMethod(restartedWindow, "navigateToPage", Q_ARG(QVariant, 1)));
      QTRY_COMPARE(restartedWindow->property("activePageIndex").toInt(), 1);
      QTest::qWait(100);

      auto* restartedMasterPane =
        qobject_cast<QQuickItem*>(findRequired(restartedWindow, "reviewMasterPane"));
      auto* resultsHandle =
        qobject_cast<QQuickItem*>(findRequired(restartedWindow, "resultsPaneSplitterHandle"));
      QVERIFY(restartedMasterPane != nullptr);
      QVERIFY(resultsHandle != nullptr);
      QTRY_VERIFY(qAbs(restartedMasterPane->width() - persistedMasterWidth) <= 4);

      resultsHandle->forceActiveFocus();
      QTest::keyClick(restartedWindow, Qt::Key_Home);
    }
  }

  void directoryIssueConfirmationsAreCenteredControllerOwnedAndClosedWithParent()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QTest::qWait(100);

    QObject* issuesDialog = findRequired(window, "scanIssuesDialog");
    QObject* excludeConfirmation =
      findRequired(window, "excludeDirectoryIssueConfirmation");
    QObject* clearConfirmation =
      findRequired(window, "clearDirectoryIssueHistoryConfirmation");
    QObject* applyErrorText =
      findRequired(window, "directoryIssueExclusionErrorText");
    QVERIFY(issuesDialog != nullptr);
    QVERIFY(excludeConfirmation != nullptr);
    QVERIFY(clearConfirmation != nullptr);
    QVERIFY(applyErrorText != nullptr);

    QVERIFY(QMetaObject::invokeMethod(issuesDialog, "open"));
    QTRY_VERIFY(issuesDialog->property("visible").toBool());
    fixture.controller.requestDirectoryIssueExclusionPreview(
      1, QStringLiteral("C:/fixture/unreadable"));
    QTRY_VERIFY(excludeConfirmation->property("visible").toBool());
    QTRY_VERIFY(popupIsCenteredAndClamped(excludeConfirmation));

    window->setWidth(window->minimumWidth());
    window->setHeight(window->minimumHeight());
    QTRY_VERIFY(popupIsCenteredAndClamped(excludeConfirmation));

    QCOMPARE(fixture.controller.directoryIssueExclusionConfirmationCount(), 0);
    QVERIFY(QMetaObject::invokeMethod(excludeConfirmation, "accept"));
    QTRY_VERIFY(!excludeConfirmation->property("visible").toBool());
    QCOMPARE(fixture.controller.directoryIssueExclusionConfirmationCount(), 1);

    fixture.controller.setDirectoryIssueExclusionPreviewError(
      QStringLiteral("The exclusion could not be applied."));
    QTRY_VERIFY(applyErrorText->property("visible").toBool());
    QCOMPARE(
      applyErrorText->property("text").toString(),
      QStringLiteral("The exclusion could not be applied."));

    fixture.controller.requestDirectoryIssueExclusionPreview(
      1, QStringLiteral("C:/fixture/unreadable"));
    QTRY_VERIFY(excludeConfirmation->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(issuesDialog, "close"));
    QTRY_VERIFY(!issuesDialog->property("visible").toBool());
    QTRY_VERIFY(!excludeConfirmation->property("visible").toBool());
    QVERIFY(!clearConfirmation->property("visible").toBool());

    fixture.controller.requestDirectoryIssueExclusionPreview(
      1, QStringLiteral("C:/fixture/unreadable"));
    QTest::qWait(50);
    QVERIFY(!excludeConfirmation->property("visible").toBool());

    QVERIFY(QMetaObject::invokeMethod(issuesDialog, "open"));
    QTRY_VERIFY(issuesDialog->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(clearConfirmation, "open"));
    QTRY_VERIFY(clearConfirmation->property("visible").toBool());
    QTRY_VERIFY(popupIsCenteredAndClamped(clearConfirmation));

    window->setWidth(1440);
    window->setHeight(900);
    QTRY_VERIFY(popupIsCenteredAndClamped(clearConfirmation));
    QVERIFY(QMetaObject::invokeMethod(issuesDialog, "close"));
    QTRY_VERIFY(!clearConfirmation->property("visible").toBool());
  }

  void directoryIssueResolvedAndHistoricalRowsOfferNoRetry_data()
  {
    QTest::addColumn<bool>("historical");
    QTest::newRow("resolved") << false;
    QTest::newRow("historical") << true;
  }

  void directoryIssueResolvedAndHistoricalRowsOfferNoRetry()
  {
    QFETCH(bool, historical);
    // A resolved archive row explains when it was resolved, is shown muted,
    // and offers neither Retry nor Restart location.
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    fixture.controller.setDirectoryIssueRows({QVariantMap{
      {QStringLiteral("id"), 7},
      {QStringLiteral("sessionId"), 4},
      {QStringLiteral("scope"), QStringLiteral("C:/fixture")},
      {QStringLiteral("path"), QStringLiteral("C:/fixture/was-locked")},
      {QStringLiteral("category"), 0},
      {QStringLiteral("categoryLabel"), QStringLiteral("Safe reopen failure")},
      {QStringLiteral("reason"), QStringLiteral("Directory traversal proof failed: code=open-failed")},
      {QStringLiteral("firstSeen"), QStringLiteral("2026-09-20 10:00:00")},
      {QStringLiteral("lastSeen"), QStringLiteral("2026-09-25 10:00:00")},
      {QStringLiteral("occurrenceCount"), 3},
      {QStringLiteral("excluded"), false},
      {QStringLiteral("resolution"), historical ? 0 : 1},
      {QStringLiteral("resolved"), !historical},
      {QStringLiteral("historical"), historical},
      {QStringLiteral("resolutionLabel"), historical ? QString() : QStringLiteral("Resolved")},
      {QStringLiteral("resolutionTimestamp"), historical ? QString() : QStringLiteral("2026-09-26 12:00:00")},
      {QStringLiteral("statusLabel"), historical ? QStringLiteral("Historical") : QStringLiteral("Resolved")},
      // Even stale action flags cannot offer to revive historical work.
      {QStringLiteral("retryAvailable"), historical},
      {QStringLiteral("restartAvailable"), historical},
      {QStringLiteral("failureDetail"), QString()},
    }});

    QObject* issuesDialog = findRequired(window, "scanIssuesDialog");
    QVERIFY(issuesDialog != nullptr);
    QVERIFY(QMetaObject::invokeMethod(issuesDialog, "open"));
    QTRY_VERIFY(issuesDialog->property("visible").toBool());
    QObject* issuesList = findRequired(window, "directoryIssuesList");
    QVERIFY(issuesList != nullptr);
    QMetaObject::invokeMethod(issuesList, "forceLayout");
    QQuickItem* body = nullptr;
    QTRY_VERIFY(
      (body = qobject_cast<QQuickItem*>(findRequired(window, "directoryIssueBody_7"))) != nullptr);
    auto* actionRow = qobject_cast<QQuickItem*>(findRequired(window, "directoryIssueActionRow_7"));
    QVERIFY(actionRow != nullptr);

    QStringList texts;
    const std::function<void(QQuickItem*)> collect = [&](QQuickItem* item) {
      if (item->isVisible() && item->metaObject()->indexOfProperty("text") >= 0
          && !item->inherits("QQuickAbstractButton"))
      {
        texts.push_back(item->property("text").toString());
      }
      for (QQuickItem* child : item->childItems())
      {
        collect(child);
      }
    };
    QTRY_VERIFY((texts.clear(), collect(body),
                 texts.contains(historical ? QStringLiteral("Safe reopen failure · Historical")
                                           : QStringLiteral("Safe reopen failure · Resolved"))));
    if (historical)
    {
      QVERIFY2(texts.contains(QStringLiteral(
        "Scan again to check this folder with your current settings.")),
        qPrintable(texts.join(QStringLiteral(" | "))));
    }
    else
    {
      QVERIFY2(
        texts.contains(QStringLiteral("Resolution: Resolved · 2026-09-26 12:00:00")),
        qPrintable(texts.join(QStringLiteral(" | "))));
    }

    for (QQuickItem* button : actionRow->childItems())
    {
      if (button->objectName() == QStringLiteral("retryDirectoryIssueButton")
          || button->objectName() == QStringLiteral("restartDirectoryIssueLocationButton"))
      {
        QVERIFY2(!button->isVisible(), qPrintable(button->objectName()));
      }
    }
  }

  void directoryIssueRetryActionsAndAdaptiveStatusAreExplicit()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();

    QObject* issuesDialog = findRequired(window, "scanIssuesDialog");
    QVERIFY(issuesDialog != nullptr);
    QVERIFY(QMetaObject::invokeMethod(issuesDialog, "open"));
    QTRY_VERIFY(issuesDialog->property("visible").toBool());

    QObject* issuesList = findRequired(window, "directoryIssuesList");
    QVERIFY(issuesList != nullptr);
    QMetaObject::invokeMethod(issuesList, "forceLayout");
    QObject* retryIssue = nullptr;
    QTRY_VERIFY((retryIssue = findRequired(window, "retryDirectoryIssueButton")) != nullptr);
    QObject* retryScope = findRequired(window, "retryDirectoryIssuesForScopeButton");
    QObject* scopeField = findRequired(window, "directoryIssueScopeField");
    auto* actionRow = qobject_cast<QQuickItem*>(
      findRequired(window, "directoryIssueActionRow_2"));
    QVERIFY(actionRow != nullptr);
    QObject* restartLocation = nullptr;
    const auto findVisibleRestartLocation = [&]() -> QObject* {
      for (QQuickItem* child : actionRow->childItems())
      {
        if (child->objectName() == QStringLiteral("restartDirectoryIssueLocationButton")
            && child->isVisible())
          return child;
      }
      return nullptr;
    };
    QTRY_VERIFY((restartLocation = findVisibleRestartLocation()) != nullptr);
    QVERIFY(retryIssue != nullptr);
    QVERIFY(retryScope != nullptr);
    QVERIFY(restartLocation != nullptr);
    QVERIFY(scopeField != nullptr);
    QTRY_VERIFY(retryIssue->property("visible").toBool());
    QTRY_VERIFY(restartLocation->property("visible").toBool());
    QVERIFY(!restartLocation->property("accessibleDescription").toString().isEmpty());

    auto* issuesListItem = qobject_cast<QQuickItem*>(issuesList);
    auto* restartItem = qobject_cast<QQuickItem*>(restartLocation);
    auto* issueBody = actionRow != nullptr ? actionRow->parentItem() : nullptr;
    auto* issueRow = issueBody != nullptr ? issueBody->parentItem() : nullptr;
    auto* filterLayout = qobject_cast<QQuickItem*>(
      findRequired(window, "directoryIssueFilterLayout"));
    auto* headerReason = qobject_cast<QQuickItem*>(
      findRequired(window, "directoryIssueHeaderReason"));
    auto* reasonColumn = qobject_cast<QQuickItem*>(
      findRequired(window, "directoryIssueReasonColumn_2"));
    QVERIFY(issuesListItem != nullptr);
    QVERIFY(restartItem != nullptr);
    QVERIFY(issueBody != nullptr);
    QVERIFY(issueRow != nullptr);
    QVERIFY(filterLayout != nullptr);
    QVERIFY(headerReason != nullptr);
    QVERIFY(reasonColumn != nullptr);
    // Keep the restartable second delegate instantiated during resize. Its
    // predecessor becomes taller when wrapped; a real user scrolls to it.
    QVERIFY(issuesList->setProperty("currentIndex", 1));
    const auto contained = [](const QRectF& bounds, const QRectF& container) {
      return bounds.left() >= -1 && bounds.top() >= -1
        && bounds.right() <= container.width() + 1
        && bounds.bottom() <= container.height() + 1;
    };
    const auto horizontallyContained = [](const QRectF& bounds, const QRectF& container) {
      return bounds.left() >= -1 && bounds.right() <= container.width() + 1;
    };
    const auto filtersSettled = [&]() {
      if (filterLayout->width() <= 0 || filterLayout->height() <= 0
          || filterLayout->width() > issuesDialog->property("availableWidth").toReal() + 1)
        return false;
      const QRectF bounds(0, 0, filterLayout->width(), filterLayout->height());
      for (QQuickItem* child : filterLayout->childItems())
        if (child->isVisible() && !contained(itemRectIn(child, filterLayout), bounds))
          return false;
      return true;
    };

    // Width changes can redo the nested GridLayout polish over several event-loop turns. Waiting
    // only for a positive row height can catch the old one-row geometry while a wrapped action is
    // still being placed. Wait until everything is contained. The assertions below do the detailed
    // geometry checks.
    const auto actionGeometrySettled = [&]() {
      if (!actionRow->isVisible() || actionRow->width() <= 0
          || actionRow->height() <= 0)
      {
        return false;
      }
      const QRectF listBounds(
        0, 0, issuesListItem->width(), issuesListItem->height());
      const QRectF rowBounds(
        0, 0, issueRow->width(), issueRow->height());
      const QRectF bodyInRow = itemRectIn(issueBody, issueRow);
      const QRectF actionInBody = itemRectIn(actionRow, issueBody);
      const QRectF bodyBounds = itemRectIn(issueBody, issuesListItem);
      const QRectF actionBounds = itemRectIn(actionRow, issuesListItem);
      // The second delegate may be outside the ListView viewport vertically, which is normal
      // scrolling. Check the row and its borders strictly, but only the horizontal edge of the
      // viewport.
      if (!contained(bodyInRow, rowBounds)
          || !contained(actionInBody, QRectF(0, 0, issueBody->width(), issueBody->height()))
          || !horizontallyContained(bodyBounds, listBounds)
          || !horizontallyContained(actionBounds, listBounds))
      {
        return false;
      }
      for (QQuickItem* button : actionRow->childItems())
      {
        if (!button->isVisible())
        {
          continue;
        }
        if (!contained(itemRectIn(button, actionRow),
                       QRectF(0, 0, actionRow->width(), actionRow->height()))
            || !horizontallyContained(itemRectIn(button, issuesListItem), listBounds))
        {
          return false;
        }
      }
      return true;
    };
    // Layout rectangles miss a Text that paints past its cell: an un-elided line keeps its layout
    // width while drawing its full content. Collect the metadata texts (not the button labels) to
    // check their painted extent against their own cell.
    const auto metadataTexts = [&]() {
      QList<QQuickItem*> texts;
      const std::function<void(QQuickItem*)> collect = [&](QQuickItem* item) {
        for (QQuickItem* child : item->childItems())
        {
          if (child == actionRow || !child->isVisible())
            continue;
          if (child->inherits("QQuickText"))
            texts.push_back(child);
          collect(child);
        }
      };
      collect(issueBody);
      return texts;
    };

    scopeField->setProperty("text", QStringLiteral("C:/fixture"));
    QTRY_VERIFY(retryScope->property("visible").toBool());
    window->setMinimumWidth(0);
    // 1280 px leaves the dialog at its 1120 px maximum, which gives the four-column row. The others
    // are compact.
    for (const int width : {360, 520, 820, 1280})
    {
      window->setWidth(width);
      QTRY_COMPARE(window->width(), width);
      QTRY_VERIFY2(filtersSettled(), "directory issue filters escaped their compact bounds");
      QTRY_VERIFY(issuesListItem->width()
                  <= issuesDialog->property("availableWidth").toReal() + 1);
      QVERIFY(QMetaObject::invokeMethod(issuesList, "positionViewAtIndex",
                                       Q_ARG(int, 1), Q_ARG(int, 0)));
      QTRY_VERIFY(actionRow->isVisible() && actionRow->width() > 0
                  && actionRow->height() > 0 && restartItem->width() > 0
                  && restartItem->height() > 0);
      QTRY_VERIFY2(actionGeometrySettled(),
                   qPrintable(QStringLiteral(
                                "directory issue action geometry did not settle at width %1: "
                                "windowHeight=%2 list=%3x%4 contentY=%5 "
                                "body=%6,%7 %8x%9 action=%10,%11 %12x%13")
                                 .arg(width).arg(window->height())
                                 .arg(issuesListItem->width()).arg(issuesListItem->height())
                                 .arg(issuesList->property("contentY").toReal())
                                 .arg(itemRectIn(issueBody, issuesListItem).x())
                                 .arg(itemRectIn(issueBody, issuesListItem).y())
                                 .arg(issueBody->width()).arg(issueBody->height())
                                 .arg(itemRectIn(actionRow, issuesListItem).x())
                                 .arg(itemRectIn(actionRow, issuesListItem).y())
                                 .arg(actionRow->width()).arg(actionRow->height())));
      // Popup/window resizes can polish the action grid after its containment geometry is already
      // valid. Wait for the compact wrap itself before reading the final row heights. A brief
      // one-row layout would fail this assertion even though the settled 360 px layout wraps
      // correctly.
      if (width == 360)
      {
        QTRY_VERIFY2(
          actionRow->height() > restartItem->height() + 1.0,
          "directory issue actions did not settle into a wrapped compact layout");
      }

      const QRectF listBounds(
        0, 0, issuesListItem->width(), issuesListItem->height());
      const QRectF rowBounds(0, 0, issueRow->width(), issueRow->height());
      const QRectF bodyBounds = itemRectIn(issueBody, issuesListItem);
      const QRectF actionBounds = itemRectIn(actionRow, issuesListItem);
      QVERIFY2(contained(itemRectIn(issueBody, issueRow), rowBounds),
               qPrintable(QStringLiteral("directory issue body escaped row at width %1")
                            .arg(width)));
      QVERIFY2(contained(itemRectIn(actionRow, issueBody),
                         QRectF(0, 0, issueBody->width(), issueBody->height())),
               qPrintable(QStringLiteral("directory issue actions escaped body at width %1")
                            .arg(width)));
      QVERIFY2(horizontallyContained(bodyBounds, listBounds),
               qPrintable(QStringLiteral("directory issue body escaped list horizontally at width %1")
                            .arg(width)));
      QVERIFY2(horizontallyContained(actionBounds, listBounds),
               qPrintable(QStringLiteral("directory issue actions escaped list horizontally at width %1")
                            .arg(width)));

      for (QQuickItem* sibling : issueBody->childItems())
      {
        if (sibling != actionRow && sibling->isVisible())
          QVERIFY2(!itemsOverlap(actionRow, sibling, issueBody),
                   qPrintable(QStringLiteral("directory issue actions overlap metadata at width %1")
                                .arg(width)));
      }
      const QList<QQuickItem*> texts = metadataTexts();
      QVERIFY(!texts.isEmpty());
      for (QQuickItem* text : texts)
      {
        const QString label = text->property("text").toString();
        QVERIFY2(text->property("contentWidth").toReal() <= text->width() + 1.0,
                 qPrintable(QStringLiteral(
                              "directory issue text paints past its cell at width %1: %2 "
                              "(content=%3 cell=%4)")
                              .arg(width).arg(label)
                              .arg(text->property("contentWidth").toReal())
                              .arg(text->width())));
        QVERIFY2(!itemsOverlap(actionRow, text, issueBody),
                 qPrintable(QStringLiteral(
                              "directory issue text overlaps the actions at width %1: %2")
                              .arg(width).arg(label)));
      }
      if (width == 1280)
      {
        // Wide rows: four columns, two actions per line in the fixed action
        // column, and each heading directly above its own column.
        QCOMPARE(issueBody->property("columns").toInt(), 4);
        QCOMPARE(actionRow->property("columns").toInt(), 2);
        QQuickItem* copyPath = nullptr;
        QQuickItem* exclude = nullptr;
        for (QQuickItem* button : actionRow->childItems())
        {
          if (button->property("text").toString() == QStringLiteral("Copy path"))
            copyPath = button;
          else if (button->property("text").toString() == QStringLiteral("Skip folder"))
            exclude = button;
        }
        QVERIFY(copyPath != nullptr);
        QVERIFY(exclude != nullptr);
        QVERIFY(exclude->isVisible());
        QVERIFY2(exclude->y() > copyPath->y() + copyPath->height() - 1.0,
                 "Skip folder should sit on the second action line beside Restart location");
        QVERIFY2(!itemsOverlap(exclude, restartItem, actionRow),
                 "Skip folder overlaps Restart location");
        QQuickItem* scene = window->contentItem();
        const QRectF headerBounds = itemRectIn(headerReason, scene);
        const QRectF columnBounds = itemRectIn(reasonColumn, scene);
        QVERIFY2(qAbs(headerBounds.left() - columnBounds.left()) <= 1.0
                   && qAbs(headerBounds.width() - columnBounds.width()) <= 1.0,
                 qPrintable(QStringLiteral(
                              "reason heading is not above its column: heading x=%1 w=%2, "
                              "column x=%3 w=%4")
                              .arg(headerBounds.left()).arg(headerBounds.width())
                              .arg(columnBounds.left()).arg(columnBounds.width())));
      }
      const QList<QQuickItem*> actionButtons = actionRow->childItems();
      for (qsizetype firstIndex = 0; firstIndex < actionButtons.size(); ++firstIndex)
      {
        QQuickItem* first = actionButtons.at(firstIndex);
        if (!first->isVisible()) continue;
        for (qsizetype secondIndex = firstIndex + 1;
             secondIndex < actionButtons.size(); ++secondIndex)
        {
          QQuickItem* second = actionButtons.at(secondIndex);
          if (!second->isVisible()) continue;
          QVERIFY2(!itemsOverlap(first, second, actionRow),
                   qPrintable(QStringLiteral("directory issue buttons overlap at width %1")
                                .arg(width)));
        }

        const QRectF buttonBounds = itemRectIn(first, actionRow);
        const QRectF buttonListBounds = itemRectIn(first, issuesListItem);
        const QString buttonLabel = first->property("text").toString();
        QVERIFY2(buttonBounds.left() >= -1 && buttonBounds.top() >= -1
                   && buttonBounds.right() <= actionRow->width() + 1
                   && buttonBounds.bottom() <= actionRow->height() + 1,
                 qPrintable(QStringLiteral(
                              "directory issue action escaped its row at width %1: %2")
                              .arg(width).arg(buttonLabel)));
        QVERIFY2(horizontallyContained(buttonListBounds, listBounds),
                 qPrintable(QStringLiteral(
                              "directory issue action escaped its panel horizontally at width %1: %2")
                              .arg(width).arg(buttonLabel)));
      }
    }

    QVERIFY(QMetaObject::invokeMethod(retryIssue, "clicked"));
    QCOMPARE(fixture.controller.lastRetriedDirectoryIssueId(), qint64{1});
    QVERIFY(QMetaObject::invokeMethod(retryScope, "clicked"));
    QCOMPARE(fixture.controller.lastRetriedDirectoryIssueScope(), QStringLiteral("C:/fixture"));
    QVERIFY(QMetaObject::invokeMethod(restartLocation, "clicked"));
    QCOMPARE(fixture.controller.lastRestartedDirectoryIssueId(), qint64{2});
    QVERIFY(QMetaObject::invokeMethod(issuesDialog, "close"));

    fixture.controller.setScanning(true);
    fixture.controller.setRollingPipelineTelemetry(
      8, QStringLiteral("validating"), 9, QStringLiteral("validating"),
      12, 800, 40, 8192, 4096, 4096, 127.5, 32LL * 1024 * 1024,
      16LL * 1024 * 1024, QStringLiteral("trial armed; waiting for 8,192-ready queue"));
    QObject* detailsButton = findRequired(window, "operationStripDetailsButton");
    QVERIFY(detailsButton != nullptr);
    QVERIFY(QMetaObject::invokeMethod(detailsButton, "clicked"));
    QObject* adaptiveState = findRequired(window, "scanDetailsAdaptiveStateSummary");
    QObject* liveWork = findRequired(window, "scanDetailsLiveWorkSummary");
    QVERIFY(adaptiveState != nullptr);
    QVERIFY(liveWork != nullptr);
    QTRY_VERIFY(adaptiveState->property("text").toString()
                .contains(QStringLiteral("Normal 4,096"))
                || adaptiveState->property("text").toString()
                   .contains(QStringLiteral("Trial")));
    QTRY_VERIFY(liveWork->property("text").toString()
                  .contains(QStringLiteral("Discovery:")));
    QVERIFY(liveWork->property("text").toString().contains(QStringLiteral("Validators:")));
    QVERIFY(
      liveWork->property("text").toString().contains(QStringLiteral("reader capacity:")));
  }

  void metadataOccupancyRemainsAdvancedAndWrapped()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->setMinimumWidth(0);
    window->show();
    fixture.controller.setScanning(true);
    fixture.controller.setActiveValidationWorkers(2);
    fixture.controller.setMetadataUtilization({
      {QStringLiteral("available"), true},
      {QStringLiteral("utilizationPercent"), 50.0},
      {QStringLiteral("workAvailablePercent"), 20.0},
      {QStringLiteral("active"), 4}, {QStringLiteral("queued"), 8192},
      {QStringLiteral("devices"), QVariantList{QVariantMap{
        {QStringLiteral("slot"), 0}, {QStringLiteral("active"), 4},
        {QStringLiteral("limit"), 8}, {QStringLiteral("queued"), 8192},
        {QStringLiteral("blocker"), 2},
        {QStringLiteral("blockerLabel"), QStringLiteral("global resource budget")},
        {QStringLiteral("blockerAgeMs"), 1234}}}}});
    auto* details = findRequired(window, "operationStripDetailsButton");
    QVERIFY(details != nullptr);
    QVERIFY(QMetaObject::invokeMethod(details, "clicked"));
    auto* occupancy = qobject_cast<QQuickItem*>(findRequired(window, "scanDetailsMetadataUtilization"));
    auto* dispatch = qobject_cast<QQuickItem*>(findRequired(window, "scanDetailsMetadataDispatch"));
    QObject* liveWork = findRequired(window, "scanDetailsLiveWorkSummary");
    QVERIFY(occupancy != nullptr);
    QVERIFY(dispatch != nullptr);
    QVERIFY(liveWork != nullptr);
    QTRY_VERIFY(liveWork->property("text").toString().contains(QStringLiteral("Validators: 4 active")));
    QObject* scanDetails = findRequired(window, "scanDetailsDialog");
    QVERIFY(scanDetails != nullptr);
    QVERIFY(!scanDetails->property("showTechnicalDetails").toBool());
    QVERIFY(!occupancy->isVisible());
    QVERIFY(QMetaObject::invokeMethod(
      findRequired(window, "scanDetailsTechnicalDetailsToggle"), "clicked"));
    QTRY_VERIFY(scanDetails->property("showTechnicalDetails").toBool());
    QTRY_VERIFY(occupancy->isVisible());
    QTRY_VERIFY(dispatch->isVisible());
    QVERIFY(dispatch->property("text").toString().contains(QStringLiteral("4/8 validators")));
    QVERIFY(dispatch->property("text").toString().contains(QStringLiteral("global resource budget")));
    QVERIFY(occupancy->property("text").toString().contains(QStringLiteral("50.0%")));
    QVERIFY(occupancy->property("text").toString().contains(QStringLiteral("20.0%")));
    QVERIFY(occupancy->property("text").toString().contains(QStringLiteral("4 active")));
    auto* strip = findRequired(window, "operationStrip");
    QVERIFY(strip != nullptr);
    QVERIFY(!strip->property("detail").toString().contains(QStringLiteral("occupancy")));
    QVERIFY(!strip->property("detail").toString().contains(QStringLiteral("workers:")));
    for (const int width : {360, 520, 820})
    {
      window->setWidth(width);
      QTRY_COMPARE(window->width(), width);
      QTest::qWait(50);
      const QString geometry = QStringLiteral(
        "metadata occupancy geometry at window width %1: item=%2x%3, parent=%4x%5, content=%6x%7")
                                 .arg(width)
                                 .arg(occupancy->width())
                                 .arg(occupancy->height())
                                 .arg(occupancy->parentItem()->width())
                                 .arg(occupancy->parentItem()->height())
                                 .arg(occupancy->property("contentWidth").toDouble())
                                 .arg(occupancy->property("contentHeight").toDouble());
      QVERIFY2(occupancy->width() <= occupancy->parentItem()->width() + 1.0,
               qPrintable(geometry));
      QVERIFY2(occupancy->property("contentWidth").toDouble() <= occupancy->width() + 1.0,
               qPrintable(geometry));
      QVERIFY2(occupancy->property("contentHeight").toDouble() <= occupancy->height() + 1.0,
               qPrintable(geometry));
      QVERIFY(dispatch->width() <= dispatch->parentItem()->width() + 1.0);
      QVERIFY(dispatch->property("contentWidth").toDouble() <= dispatch->width() + 1.0);
      QVERIFY(dispatch->property("contentHeight").toDouble() <= dispatch->height() + 1.0);
    }
    fixture.controller.setScanPaused(true);
    fixture.controller.setMetadataUtilization({
      {QStringLiteral("available"), true},
      {QStringLiteral("active"), 0}, {QStringLiteral("queued"), 0}});
    QTRY_VERIFY(liveWork->property("text").toString().contains(QStringLiteral("Validators: 0 active")));
    QVERIFY(!liveWork->property("text").toString().contains(QStringLiteral("Validators: 2 active")));
    fixture.controller.setScanPaused(false);
    fixture.controller.setMetadataUtilization({
      {QStringLiteral("available"), false},
      {QStringLiteral("active"), 1}, {QStringLiteral("queued"), 3}});
    QTRY_VERIFY(liveWork->property("text").toString().contains(QStringLiteral("Validators: 1 active")));
    QVERIFY(occupancy->property("text").toString().contains(QStringLiteral("measuring")));
    QVERIFY(occupancy->property("text").toString().contains(QStringLiteral("1 active")));
    fixture.controller.setMetadataUtilization({});
    QTRY_VERIFY(liveWork->property("text").toString().contains(QStringLiteral("Validators: 2 last reported")));
    QTRY_VERIFY(!occupancy->isVisible());
    QTRY_VERIFY(!dispatch->isVisible());
  }

  void bannerShowsWhereDamagedDataWentAndWhatWasDeleted_data()
  {
    QTest::addColumn<QString>("status");
    QTest::newRow("damaged cache") << QStringLiteral(
      "Saved scan data was damaged and is now empty. The damaged file is kept here: "
      "C:/Users/somebody/AppData/Local/DedupTools/FS Dedup Cleaner/"
      "dedup_cache_safe.sqlite.damaged-20261222-224720");
    QTest::newRow("damaged data in a deep folder with unfinished moves")
      << QStringLiteral(
        "Saved scan data was damaged and is now empty. The damaged file is kept here: "
        "D:\\Backups and archives\\Family photos and videos\\Collected from old computers\\"
        "Holiday trips 2004 to 2019\\Sorted by camera and year\\Scan results for this disk\\"
        "dedup_cache_safe.sqlite.damaged-20261222-224720.scan-cache-reset-backup. It lists 1200 "
        "unfinished move(s) to the Recycle Bin, so look for those files there");
    QTest::newRow("permanent delete") << QStringLiteral("Permanently deleted 1 file(s).");
  }

  void bannerShowsWhereDamagedDataWentAndWhatWasDeleted()
  {
    QFETCH(QString, status);
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->setWidth(window->minimumWidth());
    window->show();
    auto* strip = findRequired(window, "operationStrip");
    QVERIFY(!strip->property("visible").toBool());
    fixture.controller.setStatusMessage(status);
    QTRY_VERIFY(strip->property("visible").toBool());
    QObject* title = findRequired(window, "operationStripTitleText");
    QCOMPARE(title->property("text").toString(), status);
    QVERIFY(!window->grabWindow().isNull());  // finishes the layout
    QVERIFY(title->property("width").toReal() > 0.0 && !title->property("truncated").toBool());
  }

  void retainedWriterDelayDoesNotShowAnActiveSave()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    fixture.controller.setScanning(true);
    fixture.controller.setScanContract(2, 1, false, 10, 20, 0, 0);
    fixture.controller.setRollingPipelineTelemetry(
      1, QStringLiteral("committed"), 0, {}, 0, 250, 42, 4096);
    fixture.controller.setTypedPipelineTelemetry(0, 0, 0, {}, 0, 1, 4096);
    auto* strip = findRequired(window, "operationStrip");
    QVERIFY(strip != nullptr);
    QVERIFY(!strip->property("detail").toString().contains(QStringLiteral("Saving progress")));
    fixture.controller.setTypedPipelineTelemetry(
      6, 0, 1, QStringLiteral("Waiting for the current transaction."), 0, 2, 4096);
    QTRY_VERIFY(strip->property("detail").toString().contains(QStringLiteral("Saving progress")));
  }

  void discoveryMovementKeepsScanningAheadOfWriterWait()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    fixture.controller.setScanning(true);
    fixture.controller.setScanContract(2, 1, false, 10, 20, 0, 0);
    fixture.controller.setTypedPipelineTelemetry(
      6, 0, 1, QStringLiteral("Waiting for the current transaction."), 0, 1, 4096);
    fixture.controller.setScanDiscoveryRecentlyMoved(true);
    auto* strip = findRequired(window, "operationStrip");
    QVERIFY(strip != nullptr);
    QTRY_COMPARE(strip->property("title").toString(), QStringLiteral("Scanning"));
    QTRY_VERIFY(!strip->property("detail").toString().contains(QStringLiteral("Saving progress")));

    // A retained committing slot must not mask a newer actionable blocker.
    fixture.controller.setTypedPipelineTelemetry(
      6, 0, 4, QStringLiteral("Waiting for the filesystem."), 0, 2, 4096);
    QTRY_VERIFY(strip->property("detail").toString().contains(
      QStringLiteral("Waiting for the drive")));
    fixture.controller.setTypedPipelineTelemetry(
      6, 0, 1, QStringLiteral("Waiting for the current transaction."), 0, 3, 4096);

    fixture.controller.setScanPauseStateForTesting(2);
    QTRY_VERIFY(!strip->property("detail").toString().contains(QStringLiteral("Saving progress")));
    fixture.controller.setScanPauseStateForTesting(0);
    fixture.controller.setScanDiscoveryRecentlyMoved(false);
    QTRY_VERIFY(strip->property("detail").toString().contains(QStringLiteral("Saving progress")));
  }

  void duplicateGroupPaginationIsAlwaysVisibleAndExplicit()
  {
    UiFixture fixture;
    fixture.controller.populateModels();
    fixture.controller.setDuplicateGroupPagination(false, true, false);
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QVERIFY(QMetaObject::invokeMethod(window, "navigateToPage", Q_ARG(QVariant, 1)));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 1);
    QTest::qWait(100);

    auto* reviewPage =
      qobject_cast<QQuickItem*>(findRequired(window, "reviewPage"));
    auto* paginationBar =
      qobject_cast<QQuickItem*>(findRequired(window, "duplicateGroupPaginationBar"));
    auto* paginationSummary =
      qobject_cast<QQuickItem*>(findRequired(window, "duplicateGroupPaginationSummary"));
    auto* groupsList = qobject_cast<QQuickItem*>(findRequired(window, "groupsListView"));
    QObject* listButton = findRequired(window, "viewModeListButton");
    QObject* gridButton = findRequired(window, "viewModeGridButton");
    QObject* previousButton = findRequired(window, "loadPreviousDuplicateGroupsButton");
    QObject* nextButton = findRequired(window, "loadMoreDuplicateGroupsButton");
    QVERIFY(reviewPage != nullptr);
    QVERIFY(paginationBar != nullptr);
    QVERIFY(paginationSummary != nullptr);
    QVERIFY(groupsList != nullptr);
    QVERIFY(listButton != nullptr);
    QVERIFY(gridButton != nullptr);
    QVERIFY(previousButton != nullptr);
    QVERIFY(nextButton != nullptr);

    QVERIFY(QMetaObject::invokeMethod(listButton, "click"));
    const auto restoreGrid = qScopeGuard([gridButton]() {
      QMetaObject::invokeMethod(gridButton, "click");
    });
    QTRY_VERIFY(groupsList->isVisible());
    QTRY_VERIFY(paginationBar->isVisible());
    QVERIFY(itemRectIn(paginationBar, reviewPage).bottom()
            <= itemRectIn(groupsList, reviewPage).top() + 1.0);
    QVERIFY(paginationSummary->property("text")
              .toString()
              .contains(QStringLiteral(" duplicate groups")));
    QVERIFY(paginationSummary->property("text").toString().contains(QStringLiteral(" of ")));
    QVERIFY(!previousButton->property("enabled").toBool());
    QVERIFY(nextButton->property("enabled").toBool());

    fixture.controller.setDuplicateGroupPagination(true, false, false);
    QTRY_VERIFY(paginationSummary->property("text")
                  .toString()
                  .contains(QStringLiteral(" duplicate groups")));
    QVERIFY(previousButton->property("enabled").toBool());
    QVERIFY(!nextButton->property("enabled").toBool());

    QObject* copiesField = findRequired(window, "minimumDuplicateCopiesField");
    QObject* copiesError = findRequired(window, "minimumDuplicateCopiesError");
    QObject* clearCopies = findRequired(window, "clearMinimumDuplicateCopiesButton");
    QObject* groupsHeader = findRequired(window, "duplicateGroupsSectionHeader");
    QVERIFY(copiesField != nullptr);
    QVERIFY(copiesError != nullptr);
    QVERIFY(clearCopies != nullptr);
    QVERIFY(groupsHeader != nullptr);
    QVERIFY(!clearCopies->property("enabled").toBool());
    const auto editCopies = [copiesField](const QString& value) {
      return copiesField->setProperty("text", value)
        && QMetaObject::invokeMethod(copiesField, "textEdited");
    };

    // Keep the control usable during a scan and debounce the most recent input.
    fixture.controller.setScanning(true);
    QVERIFY(copiesField->property("enabled").toBool());
    QVERIFY(editCopies(QStringLiteral("2")));
    QTest::qWait(100);
    QCOMPARE(fixture.controller.minimumDuplicateCopies(), 0);
    QVERIFY(editCopies(QStringLiteral("3")));
    QTest::qWait(100);
    QCOMPARE(fixture.controller.minimumDuplicateCopies(), 0);
    QTRY_COMPARE(fixture.controller.minimumDuplicateCopies(), 3);
    QVERIFY(!copiesError->property("visible").toBool());
    QVERIFY(!paginationSummary->property("text").toString().contains(QStringLiteral(" of 0 ")));
    fixture.controller.setDuplicateGroupMatchingTotal(201, true);
    QTRY_VERIFY(paginationSummary->property("text").toString().contains(QStringLiteral(" of 201 ")));
    QTRY_COMPARE(groupsHeader->property("subtitle").toString(), QStringLiteral("201 matching groups"));

    for (const QString& invalid : {QStringLiteral("1"), QStringLiteral("2.5"),
                                  QStringLiteral("abc"), QStringLiteral("2147483648")})
    {
      QVERIFY(editCopies(invalid));
      QVERIFY(copiesError->property("visible").toBool());
    }
    QTest::qWait(350);
    QCOMPARE(fixture.controller.minimumDuplicateCopies(), 3);
    QVERIFY(editCopies(QStringLiteral("2147483647")));
    QTRY_COMPARE(fixture.controller.minimumDuplicateCopies(), 2147483647);
    QVERIFY(editCopies(QString()));
    QTRY_COMPARE(fixture.controller.minimumDuplicateCopies(), 0);
    QVERIFY(!copiesError->property("visible").toBool());
    QVERIFY(editCopies(QStringLiteral("2")));
    QTRY_COMPARE(fixture.controller.minimumDuplicateCopies(), 2);
    QVERIFY(QMetaObject::invokeMethod(clearCopies, "clicked"));
    QCOMPARE(fixture.controller.minimumDuplicateCopies(), 0);
    QCOMPARE(copiesField->property("text").toString(), QString());
    QVERIFY(!clearCopies->property("enabled").toBool());

    // An already queued model-reset restore must not undo the new filter's scroll reset. The next
    // reset must also show the first page at the top.
    fixture.controller.setScanning(false);
    fixture.controller.setDuplicateGroupRowCount(40);
    QTRY_VERIFY(groupsList->property("contentHeight").toReal() > groupsList->height() + 500);
    QVERIFY(groupsList->setProperty("contentY", 500));
    fixture.controller.setFirstDuplicateGroupMarkState(Qt::PartiallyChecked);
    fixture.controller.setMinimumDuplicateCopies(3);
    fixture.controller.setFirstDuplicateGroupMarkState(Qt::Checked);
    QTRY_COMPARE(groupsList->property("contentY").toReal(), qreal(0));
    QCOMPARE(copiesField->property("text").toString(), QStringLiteral("3"));

    // Copies >= 2 can finish with identical rows and no model reset. A stale idle notification says
    // nothing about the current count and must not settle it.
    fixture.controller.setMinimumDuplicateCopies(2);
    fixture.controller.setDuplicateGroupsLoadState(2, true, QStringLiteral("Loading…"));
    fixture.controller.setDuplicateGroupsLoadState(0, false, QString());
    QCoreApplication::processEvents();
    QVERIFY(groupsList->property("resetScrollForFilter").toBool());
    fixture.controller.setDuplicateGroupsLoadState(2, true, QStringLiteral("Loading…"));
    fixture.controller.setDuplicateGroupMatchingTotal(40, true);
    fixture.controller.setDuplicateGroupsLoadState(0, false, QString());
    QTRY_VERIFY(!groupsList->property("resetScrollForFilter").toBool());
    QVERIFY(groupsList->setProperty("contentY", 500));
    fixture.controller.setFirstDuplicateGroupMarkState(Qt::PartiallyChecked);
    QTRY_COMPARE(groupsList->property("preservedContentY").toReal(), qreal(500));
    QTRY_COMPARE(groupsList->property("contentY").toReal(), qreal(500));
    for (const int terminalPhase : {4, 5})
    {
      fixture.controller.setMinimumDuplicateCopies(terminalPhase);
      fixture.controller.setDuplicateGroupsLoadState(2, true, QStringLiteral("Loading…"));
      fixture.controller.setDuplicateGroupsLoadState(terminalPhase, false, QStringLiteral("Try again later."));
      QVERIFY(!fixture.controller.matchingDuplicateGroupTotalCountKnown());
      QTRY_VERIFY(!groupsList->property("resetScrollForFilter").toBool());
      QVERIFY(groupsList->setProperty("contentY", 500));
      fixture.controller.setFirstDuplicateGroupMarkState(Qt::Checked);
      QTRY_COMPARE(groupsList->property("preservedContentY").toReal(), qreal(500));
      QTRY_COMPARE(groupsList->property("contentY").toReal(), qreal(500));
    }
    QVERIFY(QMetaObject::invokeMethod(gridButton, "click"));
    QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
  }

  void duplicateGroupEmptyStateWaitsForAuthoritativeLoad()
  {
    UiFixture fixture;
    fixture.controller.setDatabaseInitializing(true);
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QVERIFY(QMetaObject::invokeMethod(window, "navigateToPage", Q_ARG(QVariant, 1)));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 1);
    QObject* emptyState = findRequired(window, "duplicateGroupsEmptyState");
    QObject* loadBanner = findRequired(window, "duplicateGroupsLoadBanner");
    QObject* loadStatus = findRequired(window, "duplicateGroupsLoadStatusText");
    QObject* retry = findRequired(window, "retryDuplicateGroupsLoadButton");
    QVERIFY(emptyState != nullptr);
    QVERIFY(loadBanner != nullptr);
    QVERIFY(loadStatus != nullptr);
    QVERIFY(retry != nullptr);

    QVERIFY(!emptyState->property("visible").toBool());
    QVERIFY(!loadBanner->property("visible").toBool());
    fixture.controller.setDuplicateGroupsLoadState(
      2, true, QStringLiteral("Loading duplicate groups…"));
    fixture.controller.setDatabaseInitializing(false);
    QTRY_VERIFY(loadBanner->property("visible").toBool());
    QVERIFY(!emptyState->property("visible").toBool());
    fixture.controller.setDuplicateGroupsLoadState(
      4, false, QStringLiteral("Duplicate groups could not be loaded."));
    QTRY_VERIFY(retry->property("visible").toBool());
    QVERIFY(!emptyState->property("visible").toBool());

    // Scan admission may preempt a startup reader when it drains database snapshots. That is a
    // neutral deferred state. It is no failed load and must not show an empty-results pane.
    fixture.controller.setDuplicateGroupsLoadState(
      5, false, QStringLiteral("Results will appear after the scan."));
    QTRY_VERIFY(loadBanner->property("visible").toBool());
    QCOMPARE(loadStatus->property("text").toString(),
             QStringLiteral("Results will appear after the scan."));
    QVERIFY(!retry->property("visible").toBool());
    QVERIFY(!emptyState->property("visible").toBool());

    fixture.controller.setDuplicateGroupsLoadState(0, false, QString());
    QTRY_VERIFY(emptyState->property("visible").toBool());
    QVERIFY(!loadBanner->property("visible").toBool());

    fixture.controller.setMinimumDuplicateCopies(8);
    fixture.controller.setDuplicateGroupMatchingTotal(0, false);
    QTRY_VERIFY(!emptyState->property("visible").toBool());
    fixture.controller.setDuplicateGroupMatchingTotal(0, true);
    QTRY_VERIFY(emptyState->property("visible").toBool());
    QCOMPARE(emptyState->property("title").toString(), QStringLiteral("No groups match this filter"));
    QCOMPARE(emptyState->property("actionText").toString(), QStringLiteral("Clear filter"));
    fixture.controller.setDuplicateGroupsLoadState(4, false, QStringLiteral("Try again."));
    QTRY_VERIFY(!emptyState->property("visible").toBool());
    fixture.controller.setDuplicateGroupsLoadState(0, false, QString());
    QVERIFY(QMetaObject::invokeMethod(emptyState, "actionTriggered"));
    QCOMPARE(fixture.controller.minimumDuplicateCopies(), 0);
    QCOMPARE(emptyState->property("title").toString(), QStringLiteral("No duplicate groups yet"));
    fixture.controller.populateModels();
    QTRY_VERIFY(!emptyState->property("visible").toBool());
  }

  void duplicateGroupLoadingStateIsVisibleWithoutDisablingCurrentResults()
  {
    UiFixture fixture;
    fixture.controller.populateModels();
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QVERIFY(QMetaObject::invokeMethod(window, "navigateToPage", Q_ARG(QVariant, 1)));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 1);
    QTest::qWait(100);

    QObject* groupsBanner = findRequired(window, "duplicateGroupsLoadBanner");
    QObject* groupsStatus = findRequired(window, "duplicateGroupsLoadStatusText");
    QObject* groupsBusy = findRequired(window, "duplicateGroupsLoadBusyIndicator");
    QObject* groupsRetry = findRequired(window, "retryDuplicateGroupsLoadButton");
    QObject* groupsDeferredLoad = findRequired(window, "loadDeferredDuplicateGroupsButton");
    QObject* groupDelegate = findRequired(window, "duplicateGroupGridCard");
    QObject* groupMarkCheck = findRequired(window, "groupMarkCheck");
    QObject* selectedBanner = findRequired(window, "selectedGroupDetailsStateBanner");
    QObject* selectedStatus = findRequired(window, "selectedGroupDetailsStatusText");
    QObject* selectedBusy = findRequired(window, "selectedGroupDetailsBusyIndicator");
    QObject* selectedRetry = findRequired(window, "retrySelectedGroupDetailsButton");
    QVERIFY(groupsBanner != nullptr);
    QVERIFY(groupsStatus != nullptr);
    QVERIFY(groupsBusy != nullptr);
    QVERIFY(groupsRetry != nullptr);
    QVERIFY(groupsDeferredLoad != nullptr);
    QVERIFY(groupDelegate != nullptr);
    QVERIFY(groupMarkCheck != nullptr);
    QVERIFY(selectedBanner != nullptr);
    QVERIFY(selectedStatus != nullptr);
    QVERIFY(selectedBusy != nullptr);
    QVERIFY(selectedRetry != nullptr);

    QVERIFY(!groupsBanner->property("visible").toBool());
    fixture.controller.setDuplicateGroupsLoadState(
      2, true, QStringLiteral("Loading duplicate groups…"));
    QTRY_VERIFY(groupsBanner->property("visible").toBool());
    QCOMPARE(groupsStatus->property("text").toString(), QStringLiteral("Loading duplicate groups…"));
    QVERIFY(groupsBusy->property("visible").toBool());
    QVERIFY(groupsBusy->property("running").toBool());
    QVERIFY(!groupsRetry->property("visible").toBool());
    QVERIFY(!groupsDeferredLoad->property("visible").toBool());

    // A background group refresh must not turn the current page into a dead overlay.
    QVERIFY(groupDelegate->property("enabled").toBool());
    QVERIFY(groupMarkCheck->property("enabled").toBool());

    fixture.controller.setSelectedGroupDetailsState(true);
    QTRY_VERIFY(selectedBanner->property("visible").toBool());
    QVERIFY(selectedBusy->property("visible").toBool());
    QCOMPARE(
      selectedStatus->property("text").toString(),
      QStringLiteral("Loading group…"));
    QVERIFY(!selectedRetry->property("visible").toBool());

    fixture.controller.setSelectedGroupDetailsState(
      false, QStringLiteral("The selected group could not be loaded."));
    QTRY_VERIFY(selectedRetry->property("visible").toBool());
    QVERIFY(selectedStatus->property("text").toString().contains(
      QStringLiteral("Couldn't load this group"), Qt::CaseInsensitive));
    QVERIFY(QMetaObject::invokeMethod(selectedRetry, "clicked"));
    QCOMPARE(fixture.controller.selectedGroupDetailsRetryRequests(), 1);

    fixture.controller.setDuplicateGroupsLoadState(
      4, false, QStringLiteral("Duplicate groups could not be loaded."));
    QTRY_VERIFY(groupsRetry->property("visible").toBool());
    QVERIFY(!groupsBusy->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(groupsRetry, "clicked"));
    QCOMPARE(fixture.controller.duplicateGroupsLoadRetryRequests(), 1);
    QVERIFY(groupDelegate->property("enabled").toBool());
    QVERIFY(groupMarkCheck->property("enabled").toBool());

    fixture.controller.setDuplicateGroupsLoadState(
      5, false, QStringLiteral("Results will appear after the scan."));
    QTRY_VERIFY(groupsBanner->property("visible").toBool());
    QVERIFY(!groupsBusy->property("visible").toBool());
    QVERIFY(!groupsRetry->property("visible").toBool());
    QCOMPARE(groupsStatus->property("text").toString(),
             QStringLiteral("Results will appear after the scan."));
    QVERIFY(groupsDeferredLoad->property("visible").toBool());
    QCOMPARE(fixture.controller.duplicateGroupsLoadRetryRequests(), 1);
    QVERIFY(QMetaObject::invokeMethod(groupsDeferredLoad, "clicked"));
    QCOMPARE(fixture.controller.duplicateGroupsLoadRetryRequests(), 2);
    QVERIFY(groupDelegate->property("enabled").toBool());
    QVERIFY(groupMarkCheck->property("enabled").toBool());
  }

  void selectedFilesLoadingIsIndependentAndDoesNotClearVisibleRows()
  {
    UiFixture fixture;
    fixture.controller.populateModels();
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QVERIFY(QMetaObject::invokeMethod(window, "navigateToPage", Q_ARG(QVariant, 1)));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 1);
    QTest::qWait(100);

    QObject* groupsBanner = findRequired(window, "duplicateGroupsLoadBanner");
    QObject* selectedBanner = findRequired(window, "selectedGroupDetailsStateBanner");
    QObject* selectedStatus = findRequired(window, "selectedGroupDetailsStatusText");
    QVERIFY(groupsBanner != nullptr);
    QVERIFY(selectedBanner != nullptr);
    QVERIFY(selectedStatus != nullptr);

    // A selected-file query has its own foreground lifecycle. It must not look like a
    // duplicate-group reload, and the visible model stays available while the query is pending.
    QCOMPARE(fixture.controller.selectedFileCount(), 1);
    QVERIFY(!groupsBanner->property("visible").toBool());
    fixture.controller.setSelectedGroupDetailsState(true);
    QTRY_VERIFY(selectedBanner->property("visible").toBool());
    QVERIFY(!groupsBanner->property("visible").toBool());
    QCOMPARE(fixture.controller.selectedFileCount(), 1);
    QCOMPARE(
      selectedStatus->property("text").toString(),
      QStringLiteral("Loading group…"));

    // A real group-page refresh may show its own banner, but it must not erase selected rows or
    // disable the group list's current results.
    fixture.controller.setDuplicateGroupsLoadState(
      2, true, QStringLiteral("Loading duplicate groups…"));
    QTRY_VERIFY(groupsBanner->property("visible").toBool());
    QCOMPARE(fixture.controller.selectedFileCount(), 1);
    QVERIFY(selectedBanner->property("visible").toBool());
  }

  void markedSummaryShowsCountAndFormattedTotalSize()
  {
    UiFixture fixture;
    fixture.controller.populateModels();
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QTest::qWait(100);

    QObject* summary = findRequired(window, "markedForTrashSummary");
    QVERIFY(summary != nullptr);

    fixture.controller.setMarkedForTrashSummary(0, 0);
    QTRY_COMPARE(summary->property("text").toString(), QStringLiteral("0 marked · 0 B"));

    fixture.controller.setMarkedForTrashSummary(2, 7LL * 1024 * 1024 * 1024);
    QTRY_COMPARE(summary->property("text").toString(), QStringLiteral("2 marked · 7.00 GB"));

    fixture.controller.setMarkedForTrashSummary(3, 1536);
    QTRY_COMPARE(summary->property("text").toString(), QStringLiteral("3 marked · 1.50 KB"));

    QAccessibleInterface* accessible = QAccessible::queryAccessibleInterface(summary);
    QVERIFY(accessible != nullptr);
    QCOMPARE(accessible->text(QAccessible::Name), QStringLiteral("Files marked for removal"));
    QCOMPARE(
      accessible->text(QAccessible::Description),
      QStringLiteral("3 files marked for removal, 1.50 KB in total"));

    QObject* unmarkAll = findRequired(window, "unmarkAllButton");
    QVERIFY(unmarkAll != nullptr);
    QVERIFY(unmarkAll->property("enabled").toBool());
    QVERIFY(QMetaObject::invokeMethod(unmarkAll, "click"));
    QCOMPARE(fixture.controller.clearGlobalRequests(), 1);
    QCOMPARE(fixture.controller.clearSelectionRequests(), 0);
    QTRY_COMPARE(summary->property("text").toString(), QStringLiteral("0 marked · 0 B"));
    QVERIFY(!unmarkAll->property("enabled").toBool());

    fixture.controller.setBulkMarkState(true, QStringLiteral("group-1"));
    QTRY_VERIFY(unmarkAll->property("enabled").toBool());
    QVERIFY(QMetaObject::invokeMethod(unmarkAll, "click"));
    QCOMPARE(fixture.controller.clearGlobalRequests(), 2);
    fixture.controller.setGroupVerificationInProgress(true);
    QTRY_VERIFY(unmarkAll->property("enabled").toBool());
    fixture.controller.setScanning(true);
    QTRY_VERIFY(!unmarkAll->property("enabled").toBool());
    fixture.controller.setScanning(false);
    QTRY_VERIFY(unmarkAll->property("enabled").toBool());
    QVERIFY(QMetaObject::invokeMethod(unmarkAll, "click"));
    QCOMPARE(fixture.controller.clearGlobalRequests(), 3);
    QVERIFY(!fixture.controller.groupVerificationInProgress());
  }

  void scopeTogglesRemainConfiguredAndSupportKeyboard()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QTest::qWait(100);

    QObject* navLocations = findRequired(window, "navLocationsButton");
    QVERIFY(navLocations != nullptr);
    QVERIFY(QMetaObject::invokeMethod(navLocations, "click"));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 2);

    QObject* skippedToggle = findRequired(window, "skippedFoldersToggleButton");
    QVERIFY(skippedToggle != nullptr);
    QVERIFY(QMetaObject::invokeMethod(skippedToggle, "click"));
    QTRY_VERIFY(findRequired(window, "skippedFoldersContent")->property("visible").toBool());

    auto* includedToggle = qobject_cast<QQuickItem*>(findRequired(window, "includedScopeToggle_0"));
    auto* excludedToggle = qobject_cast<QQuickItem*>(findRequired(window, "excludedScopeToggle_0"));
    auto* startScanButton = qobject_cast<QQuickItem*>(findRequired(window, "startScanButton"));
    QVERIFY(includedToggle != nullptr);
    QVERIFY(excludedToggle != nullptr);
    QVERIFY(startScanButton != nullptr);
    QTRY_VERIFY(includedToggle->width() > 0 && includedToggle->height() > 0);
    QTRY_VERIFY(excludedToggle->width() > 0 && excludedToggle->height() > 0);
    QVERIFY(includedToggle->property("checked").toBool());
    QVERIFY(excludedToggle->property("checked").toBool());

    const QPoint includedCenter =
      includedToggle
        ->mapToScene(QPointF(includedToggle->width() / 2.0, includedToggle->height() / 2.0))
        .toPoint();
    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, includedCenter);
    QTRY_VERIFY(fixture.controller.enabledScopes().isEmpty());
    QTRY_VERIFY(!includedToggle->property("checked").toBool());
    QCOMPARE(fixture.controller.scopes().size(), 1);
    QTRY_VERIFY(!startScanButton->property("enabled").toBool());

    fixture.controller.setScopeEnabled(QStringLiteral("C:/fixture"), true);
    QTRY_VERIFY(includedToggle->property("checked").toBool());
    fixture.controller.setScopeEnabled(QStringLiteral("C:/fixture"), false);
    QTRY_VERIFY(!includedToggle->property("checked").toBool());

    includedToggle->forceActiveFocus();
    QTRY_VERIFY(includedToggle->hasActiveFocus());
    QTest::keyClick(window, Qt::Key_Space);
    QTRY_COMPARE(fixture.controller.enabledScopes().size(), 1);
    QTRY_VERIFY(includedToggle->property("checked").toBool());
    QTest::keyClick(window, Qt::Key_Return);
    QTRY_VERIFY(fixture.controller.enabledScopes().isEmpty());
    QTRY_VERIFY(!includedToggle->property("checked").toBool());

    const QPoint excludedCenter =
      excludedToggle
        ->mapToScene(QPointF(excludedToggle->width() / 2.0, excludedToggle->height() / 2.0))
        .toPoint();
    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, excludedCenter);
    QTRY_VERIFY(fixture.controller.enabledExcludedScopes().isEmpty());
    QTRY_VERIFY(!excludedToggle->property("checked").toBool());
    QCOMPARE(fixture.controller.excludedScopes().size(), 1);
    fixture.controller.setExcludedScopeEnabled(QStringLiteral("C:/fixture/excluded"), true);
    QTRY_VERIFY(excludedToggle->property("checked").toBool());
    fixture.controller.setExcludedScopeEnabled(QStringLiteral("C:/fixture/excluded"), false);
    QTRY_VERIFY(!excludedToggle->property("checked").toBool());

    QAccessibleInterface* includedAccessible =
      QAccessible::queryAccessibleInterface(includedToggle);
    QAccessibleInterface* excludedAccessible =
      QAccessible::queryAccessibleInterface(excludedToggle);
    QVERIFY(includedAccessible != nullptr);
    QVERIFY(excludedAccessible != nullptr);
    QVERIFY(!includedAccessible->text(QAccessible::Name).isEmpty());
    QVERIFY(!includedAccessible->text(QAccessible::Description).isEmpty());
    QVERIFY(!excludedAccessible->text(QAccessible::Name).isEmpty());
    QVERIFY(!excludedAccessible->text(QAccessible::Description).isEmpty());
    QVERIFY(includedAccessible->state().checkable);
    QVERIFY(!includedAccessible->state().checked);
    QVERIFY(excludedAccessible->state().checkable);
    QVERIFY(!excludedAccessible->state().checked);

    fixture.controller.setScanning(true);
    QTRY_VERIFY(!includedToggle->property("enabled").toBool());
    QTRY_VERIFY(!excludedToggle->property("enabled").toBool());
    QVERIFY(includedAccessible->state().disabled);
    QVERIFY(excludedAccessible->state().disabled);
    QVERIFY(includedAccessible->text(QAccessible::Description)
              .contains(QStringLiteral("Not available"), Qt::CaseInsensitive));
    QVERIFY(excludedAccessible->text(QAccessible::Description)
              .contains(QStringLiteral("Not available"), Qt::CaseInsensitive));
    fixture.controller.setScanning(false);
    QTRY_VERIFY(includedToggle->property("enabled").toBool());
    QTRY_VERIFY(excludedToggle->property("enabled").toBool());
  }

  void quarantinedScopeShowsWarningBadgeInSidebar()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QTest::qWait(100);

    QObject* navLocations = findRequired(window, "navLocationsButton");
    QVERIFY(navLocations != nullptr);
    QVERIFY(QMetaObject::invokeMethod(navLocations, "click"));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 2);

    QObject* skippedToggle = findRequired(window, "skippedFoldersToggleButton");
    QVERIFY(skippedToggle != nullptr);
    QVERIFY(QMetaObject::invokeMethod(skippedToggle, "click"));
    QTRY_VERIFY(findRequired(window, "skippedFoldersContent")->property("visible").toBool());

    auto* includedWarning =
      qobject_cast<QQuickItem*>(findRequired(window, "includedScopeWarning_0"));
    auto* excludedWarning =
      qobject_cast<QQuickItem*>(findRequired(window, "excludedScopeWarning_0"));
    QVERIFY(includedWarning != nullptr);
    QVERIFY(excludedWarning != nullptr);
    QVERIFY(!includedWarning->property("visible").toBool());
    QVERIFY(!excludedWarning->property("visible").toBool());

    fixture.controller.setQuarantinedScopes({QStringLiteral("C:/fixture/excluded")});
    QTRY_VERIFY(excludedWarning->property("visible").toBool());
    QVERIFY(!includedWarning->property("visible").toBool());

    fixture.controller.setQuarantinedScopes({});
    QTRY_VERIFY(!excludedWarning->property("visible").toBool());
    QVERIFY(fixture.warnings.isEmpty());
  }

  void cleanupModeToggleSupportsMouseKeyboardAndScanLock()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QTest::qWait(100);

    QObject* navLocations = findRequired(window, "navLocationsButton");
    QVERIFY(navLocations != nullptr);
    QVERIFY(QMetaObject::invokeMethod(navLocations, "click"));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 2);

    auto* toggle = qobject_cast<QQuickItem*>(findRequired(window, "locationsCleanupModeToggle"));
    QVERIFY(toggle != nullptr);
    QVERIFY(!fixture.controller.cleanupModeEnabled());
    QVERIFY(!toggle->property("checked").toBool());

    const QPoint center =
      toggle->mapToScene(QPointF(toggle->width() / 2.0, toggle->height() / 2.0)).toPoint();
    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, center);
    QTRY_VERIFY(fixture.controller.cleanupModeEnabled());
    QTRY_VERIFY(toggle->property("checked").toBool());

    toggle->forceActiveFocus();
    QTRY_VERIFY(toggle->hasActiveFocus());
    QTest::keyClick(window, Qt::Key_Return);
    QTRY_VERIFY(!fixture.controller.cleanupModeEnabled());
    QTRY_VERIFY(!toggle->property("checked").toBool());
    QTest::keyClick(window, Qt::Key_Space);
    QTRY_VERIFY(fixture.controller.cleanupModeEnabled());

    QAccessibleInterface* accessible = QAccessible::queryAccessibleInterface(toggle);
    QVERIFY(accessible != nullptr);
    QCOMPARE(accessible->text(QAccessible::Name), QStringLiteral("Prioritize largest files first"));
    QVERIFY(accessible->text(QAccessible::Description)
              .contains(QStringLiteral("Results stay the same")));

    fixture.controller.setScanning(true);
    QTRY_VERIFY(!toggle->property("enabled").toBool());
    fixture.controller.setCleanupModeEnabled(false);
    QVERIFY(fixture.controller.cleanupModeEnabled());
    QVERIFY(accessible->state().disabled);
    QVERIFY(
      accessible->text(QAccessible::Description).contains(QStringLiteral("Can't be changed")));

    fixture.controller.setScanning(false);
    QTRY_VERIFY(toggle->property("enabled").toBool());

    UiFixture restartedFixture;
    QVERIFY(!restartedFixture.controller.cleanupModeEnabled());
  }

  void pausedScanKeepsCommittedResultsReadOnly()
  {
    UiFixture fixture;
    fixture.controller.populateModels();
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    QVERIFY(QMetaObject::invokeMethod(window, "navigateToPage", Q_ARG(QVariant, 1)));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 1);

    QObject* markRecommendedButton = findRequired(window, "markRecommendedButton");
    QObject* groupMarkCheck = findRequired(window, "groupMarkCheck");
    QObject* fileMarkCheck = findRequired(window, "fileMarkCheck");
    QVERIFY(markRecommendedButton != nullptr);
    QVERIFY(groupMarkCheck != nullptr);
    QVERIFY(fileMarkCheck != nullptr);

    fixture.controller.setScanning(true);
    fixture.controller.setScanPaused(false);
    QTRY_VERIFY(!window->property("canEditTrashMarks").toBool());
    QVERIFY(!markRecommendedButton->property("enabled").toBool());
    QVERIFY(!groupMarkCheck->property("enabled").toBool());
    QVERIFY(!fileMarkCheck->property("enabled").toBool());

    fixture.controller.setScanPaused(true);
    QTRY_VERIFY(!window->property("canEditTrashMarks").toBool());
    QVERIFY(!markRecommendedButton->property("enabled").toBool());
    QVERIFY(!groupMarkCheck->property("enabled").toBool());
    QVERIFY(!fileMarkCheck->property("enabled").toBool());
  }

  void bulkMarkBusyStateTargetsThePendingGroupAndClearsPartialMarks()
  {
    UiFixture fixture;
    fixture.controller.populateModels();
    fixture.controller.selectGroup(QStringLiteral("different-selected-group"));
    fixture.controller.setFirstDuplicateGroupMarkState(Qt::PartiallyChecked);
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QVERIFY(QMetaObject::invokeMethod(window, "navigateToPage", Q_ARG(QVariant, 1)));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 1);
    QTest::qWait(100);

    QObject* groupMarkCheck = findRequired(window, "groupMarkCheck");
    QObject* groupMarkBusyIndicator = findRequired(window, "groupMarkBusyIndicator");
    QVERIFY(groupMarkCheck != nullptr);
    QVERIFY(groupMarkBusyIndicator != nullptr);
    QTRY_COMPARE(groupMarkCheck->property("checkState").toInt(), int(Qt::PartiallyChecked));

    fixture.controller.setBulkMarkState(true, QStringLiteral("group-1"));
    QTRY_VERIFY(!groupMarkCheck->property("visible").toBool());
    QTRY_VERIFY(!groupMarkCheck->property("enabled").toBool());
    QTRY_VERIFY(groupMarkBusyIndicator->property("visible").toBool());
    QVERIFY(groupMarkBusyIndicator->property("running").toBool());

    fixture.controller.setBulkMarkState(false);
    QTRY_VERIFY(groupMarkCheck->property("visible").toBool());
    QTRY_VERIFY(groupMarkCheck->property("enabled").toBool());
    QTRY_COMPARE(groupMarkCheck->property("checkState").toInt(), int(Qt::PartiallyChecked));
    QVERIFY(QMetaObject::invokeMethod(groupMarkCheck, "clicked"));
    QTRY_COMPARE(fixture.controller.lastBulkMarkGroupKey(), QStringLiteral("group-1"));
    QCOMPARE(fixture.controller.lastBulkMarkValue(), false);
  }

  void selectedFilesCanBeGroupedByExactLocationWithLazyCollapsedSections()
  {
    UiFixture fixture;
    fixture.controller.populateModels();
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QVERIFY(QMetaObject::invokeMethod(window, "navigateToPage", Q_ARG(QVariant, 1)));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 1);
    QTest::qWait(100);

    QObject* sectionHeader = findRequired(window, "selectedFilesSectionHeader");
    QObject* locationToggle = findRequired(window, "groupByLocationToggle");
    QObject* flatView = findRequired(window, "selectedFilesView");
    QObject* locationsView = findRequired(window, "selectedLocationBucketsView");
    QVERIFY(sectionHeader != nullptr);
    QVERIFY(locationToggle != nullptr);
    QVERIFY(flatView != nullptr);
    QVERIFY(locationsView != nullptr);

    const QString oneFileOneLocation =
      QStringLiteral("1 file in 1 location");
    QTRY_COMPARE(sectionHeader->property("subtitle").toString(), oneFileOneLocation);
    QVERIFY(!locationToggle->property("checked").toBool());
    QVERIFY(flatView->property("visible").toBool());
    QVERIFY(!locationsView->property("visible").toBool());

    fixture.controller.setSelectedGroupByLocationEnabled(true);
    QTRY_VERIFY(locationToggle->property("checked").toBool());
    QTRY_VERIFY(!flatView->property("visible").toBool());
    QTRY_VERIFY(locationsView->property("visible").toBool());
    QObject* locationHeader = findRequired(window, "selectedLocationBucketHeader");
    QVERIFY(locationHeader != nullptr);
    QTRY_VERIFY(
      window->findChildren<QObject*>(QStringLiteral("selectedFileThumbnail")).isEmpty());

    QVERIFY(QMetaObject::invokeMethod(locationHeader, "clicked"));
    QTRY_COMPARE(
      fixture.controller.lastExpandedLocationKey(),
      QStringLiteral("location-c-fixture"));
    QVERIFY(fixture.controller.lastExpandedLocationValue());
    QObject* expandedContent = findRequired(window, "selectedLocationExpandedContent");
    QVERIFY(expandedContent != nullptr);
    QTRY_VERIFY(expandedContent->property("active").toBool());

    fixture.controller.setSelectedGroupByLocationEnabled(false);
    QTRY_VERIFY(flatView->property("visible").toBool());
    fixture.controller.setSelectedGroupByLocationEnabled(true);
    QTRY_VERIFY(locationsView->property("visible").toBool());
    QTRY_VERIFY(expandedContent->property("active").toBool());

    fixture.controller.setSelectedGroupLocationSummary(1'169, 12, true);
    QTRY_COMPARE(
      sectionHeader->property("subtitle").toString(),
      fixture.controller.formatCountForUi(1'169)
        + QStringLiteral(" files · Counting locations…"));
    fixture.controller.setSelectedGroupLocationSummary(
      1'169, 12, false, QStringLiteral("temporary manifest unavailable"));
    QObject* errorBanner = findRequired(window, "selectedLocationsErrorBanner");
    QObject* retryButton = findRequired(window, "retrySelectedGroupLocationsButton");
    QTRY_VERIFY(errorBanner->property("visible").toBool());
    QTRY_VERIFY(flatView->property("visible").toBool());
    QVERIFY(!locationsView->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(retryButton, "clicked"));
    QCOMPARE(fixture.controller.locationRetryRequests(), 1);
  }

  void durablePartialResultsAreActionableWithCoverageWarning()
  {
    UiFixture fixture;
    fixture.controller.populateModels();
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QVERIFY(QMetaObject::invokeMethod(window, "navigateToPage", Q_ARG(QVariant, 1)));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 1);
    QTest::qWait(100);

    fixture.controller.setStatusMessage(
      QStringLiteral("Partial results ready. 1 duplicate group(s)."));
    fixture.controller.setShowingPreviousResults(false);
    fixture.controller.setPartialResultsAvailable(true);

    QObject* operationStrip = findRequired(window, "operationStrip");
    QObject* statusPillButton = findRequired(window, "statusPillButton");
    QObject* groupsHeader = findRequired(window, "duplicateGroupsSectionHeader");
    QObject* safetyText = findRequired(window, "selectedFilesSafetyText");
    QObject* markRecommendedButton = findRequired(window, "markRecommendedButton");
    QObject* groupMarkCheck = findRequired(window, "groupMarkCheck");
    QObject* fileMarkCheck = findRequired(window, "fileMarkCheck");
    QObject* startScanButton = findRequired(window, "startScanButton");
    QVERIFY(operationStrip != nullptr);
    QVERIFY(statusPillButton != nullptr);
    QVERIFY(groupsHeader != nullptr);
    QVERIFY(safetyText != nullptr);
    QVERIFY(markRecommendedButton != nullptr);
    QVERIFY(groupMarkCheck != nullptr);
    QVERIFY(fileMarkCheck != nullptr);
    QVERIFY(startScanButton != nullptr);

    // Routine partial-results status stays out of the top OperationStrip. It shows in the Review
    // subtitle, safety line, and status pill.
    QTRY_VERIFY(!operationStrip->property("visible").toBool());
    fixture.controller.setDirectoryIssueCounts(0, 0);
    QTRY_COMPARE(statusPillButton->property("text").toString(), QStringLiteral("Partial results"));
    QTRY_COMPARE(
      groupsHeader->property("subtitle").toString(),
      QStringLiteral("Some files are still being checked"));
    QTRY_COMPARE(
      safetyText->property("text").toString(),
      QStringLiteral("Some files are still being checked. Confirmed duplicates can be removed."));
    QTRY_COMPARE(startScanButton->property("text").toString(), QStringLiteral("Resume scan"));
    QVERIFY(window->property("canEditTrashMarks").toBool());
    QVERIFY(markRecommendedButton->property("enabled").toBool());
    QVERIFY(groupMarkCheck->property("enabled").toBool());
    QVERIFY(fileMarkCheck->property("enabled").toBool());
    QCOMPARE(
      fileMarkCheck->property("text").toString(), QStringLiteral("Mark for removal"));

    const QString recoveryWarning = QStringLiteral(
      "You can mark files, but moving them is blocked because one or more interrupted Recycle Bin items require manual recovery.");
    fixture.controller.setTrashActionBlockReason(recoveryWarning);
    QTRY_COMPARE(safetyText->property("text").toString(), recoveryWarning);
    QVERIFY(window->property("canEditTrashMarks").toBool());
    QVERIFY(markRecommendedButton->property("enabled").toBool());
    QVERIFY(groupMarkCheck->property("enabled").toBool());
    QVERIFY(fileMarkCheck->property("enabled").toBool());

    QAccessibleInterface* groupMarkAccessible =
      QAccessible::queryAccessibleInterface(groupMarkCheck);
    QAccessibleInterface* fileMarkAccessible = QAccessible::queryAccessibleInterface(fileMarkCheck);
    QVERIFY(groupMarkAccessible != nullptr);
    QVERIFY(fileMarkAccessible != nullptr);
    QVERIFY(groupMarkAccessible->text(QAccessible::Description)
              .contains(QStringLiteral("keeps one")));
    QVERIFY(fileMarkAccessible->text(QAccessible::Description)
              .contains(QStringLiteral("confirmed duplicate")));

    fixture.controller.setStatusMessage(QStringLiteral("Saved results ready."));
    fixture.controller.setPartialResultsAvailable(false);
    fixture.controller.setShowingPreviousResults(true);
    QTRY_VERIFY(!operationStrip->property("visible").toBool());
    QTRY_COMPARE(statusPillButton->property("text").toString(), QStringLiteral("Saved results"));
    QTRY_COMPARE(groupsHeader->property("subtitle").toString(), QStringLiteral("Saved results"));
    QVERIFY(window->property("canEditTrashMarks").toBool());

    fixture.controller.setStatusMessage(QStringLiteral("Scanning for changes..."));
    fixture.controller.setScanning(true);
    QTRY_COMPARE(
      groupsHeader->property("subtitle").toString(), QStringLiteral("Updating as the scan runs"));
    QTRY_COMPARE(
      safetyText->property("text").toString(),
      QStringLiteral("You can mark files after the scan finishes."));
    QTRY_COMPARE(
      fileMarkCheck->property("text").toString(),
      QStringLiteral("Can't change during a scan"));

    QObject* cancelButton = findRequired(window, "cancelScanButton");
    QVERIFY(cancelButton != nullptr);
    QAccessibleInterface* cancelAccessible = QAccessible::queryAccessibleInterface(cancelButton);
    QVERIFY(cancelAccessible != nullptr);
    QCOMPARE(
      cancelAccessible->text(QAccessible::Description),
      QStringLiteral(
        "Stop the scan. Results found so far are kept."));
  }

  void explicitScanStateDrivesLabelsAndProgressWithoutStatusParsing()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));

    QObject* startButton = findRequired(window, "startScanButton");
    QObject* restartButton = findRequired(window, "restartScanButton");
    QObject* operationStrip = findRequired(window, "operationStrip");
    QObject* diagnosticText = findRequired(window, "scanDetailsDiagnosticText");
    QVERIFY(startButton != nullptr);
    QVERIFY(restartButton != nullptr);
    QVERIFY(operationStrip != nullptr);
    QVERIFY(diagnosticText != nullptr);
    QCOMPARE(startButton->property("text").toString(), QStringLiteral("Start scan"));
    QVERIFY(!restartButton->property("visible").toBool());
    QCOMPARE(
      startButton->property("accessibleDescription").toString(),
      QStringLiteral("Scan all your folders for duplicates"));

    fixture.controller.setScanContract(0, 1, false, 120, 80, 0, 0);
    QTRY_COMPARE(startButton->property("text").toString(), QStringLiteral("Resume scan"));
    QTRY_VERIFY(restartButton->property("visible").toBool());
    QCOMPARE(restartButton->property("text").toString(), QStringLiteral("Restart scan"));
    QCOMPARE(restartButton->property("kind").toString(), QStringLiteral("standard"));
    QCOMPARE(restartButton->property("iconGlyph").toString(), QStringLiteral("\uE72C"));
    QTRY_COMPARE(
      startButton->property("accessibleDescription").toString(),
      QStringLiteral("Continue where the last scan stopped"));
    fixture.controller.setScanContract(0, 2, true, 0, 0, 0, 0);
    QTRY_COMPARE(startButton->property("text").toString(), QStringLiteral("Scan changes"));
    QTRY_VERIFY(!restartButton->property("visible").toBool());
    QTRY_COMPARE(
      startButton->property("accessibleDescription").toString(),
      QStringLiteral("Check only what changed since the last scan"));
    fixture.controller.setScanContract(0, 3, false, 0, 12, 0, 0);
    QTRY_VERIFY(!restartButton->property("visible").toBool());
    QTRY_COMPARE(
      startButton->property("text").toString(), QStringLiteral("Rescan folders"));
    QTRY_COMPARE(
      startButton->property("accessibleDescription").toString(),
      QStringLiteral("Scan the affected folders again"));

    fixture.controller.setScanning(true);
    fixture.controller.setStatusMessage(QStringLiteral("Discovering files..."));
    fixture.controller.setScanContract(4, 2, true, 0, 0, 7, 3);
    QTRY_COMPARE(
      operationStrip->property("title").toString(),
      QStringLiteral("Updating results"));
    const QString deltaDetail = operationStrip->property("detail").toString();
    QVERIFY(deltaDetail.contains(QStringLiteral("7 changes checked")));
    QVERIFY(!deltaDetail.contains(QStringLiteral("pending")));
    QTRY_VERIFY(diagnosticText->property("text").toString().contains(
      QStringLiteral("7 changes processed · 3 pending")));

    fixture.controller.setStatusMessage(QStringLiteral("Scanning files..."));
    fixture.controller.setScanContract(1, 1, false, 42, 8, 0, 0);
    QTRY_VERIFY(!restartButton->property("visible").toBool());
    fixture.controller.setCurrentDirectoryProgress(
      QStringLiteral("C:/large-directory"), 125440, 87123);
    fixture.controller.setProgressBreakdown(
      {
        QVariantMap{
          {QStringLiteral("locator"), QStringLiteral("C:/photos")},
          {QStringLiteral("enabled"), true},
          {QStringLiteral("state"), QStringLiteral("discovering")},
          {QStringLiteral("directoriesCompleted"), 31},
          {QStringLiteral("directoriesPending"), 4},
          {QStringLiteral("directoriesRejected"), 0},
        },
        QVariantMap{
          {QStringLiteral("locator"), QStringLiteral("D:/archive")},
          {QStringLiteral("enabled"), true},
          {QStringLiteral("state"), QStringLiteral("complete")},
          {QStringLiteral("directoriesCompleted"), 90},
          {QStringLiteral("directoriesPending"), 0},
          {QStringLiteral("directoriesRejected"), 0},
        },
      },
      {});
    QTRY_COMPARE(
      operationStrip->property("title").toString(), QStringLiteral("Scanning"));
    const QString frontierDetail = operationStrip->property("detail").toString();
    // Folder counts and pending work are diagnostics; the strip stays compact.
    QVERIFY(!frontierDetail.contains(QStringLiteral("directories")));
    QVERIFY(!frontierDetail.contains(QStringLiteral("pending")));
    QVERIFY(!frontierDetail.contains(QStringLiteral("C:/large-directory")));
    QVERIFY(!frontierDetail.contains(QStringLiteral("125440 entries inspected")));
    QVERIFY(!frontierDetail.contains(QStringLiteral("87123 candidate files")));
    QTRY_VERIFY(diagnosticText->property("text").toString().contains(
      QStringLiteral("42 directories completed · 8 pending")));
    QVERIFY(diagnosticText->property("text").toString().contains(
      QStringLiteral("C:/photos (31 done, 4 pending)")));
    QVERIFY(diagnosticText->property("text").toString().contains(QStringLiteral("D:/archive")));
    // Healthy locations are not listed in the compact strip.
    QVERIFY(operationStrip->property("secondaryDetail").toString().isEmpty());
    QCOMPARE(operationStrip->property("scopeSummaries").toList().size(), 0);
    QAccessibleInterface* operationAccessible =
      QAccessible::queryAccessibleInterface(operationStrip);
    QVERIFY(operationAccessible != nullptr);
    QVERIFY(
      !operationAccessible->text(QAccessible::Description)
        .contains(QStringLiteral("C:/photos")));

    fixture.controller.setProgressBreakdown(
      {
        QVariantMap{
          {QStringLiteral("locator"), QStringLiteral("C:/photos")},
          {QStringLiteral("enabled"), true},
          {QStringLiteral("state"), QStringLiteral("attention")},
          {QStringLiteral("directoriesCompleted"), 31},
          {QStringLiteral("directoriesPending"), 4},
          {QStringLiteral("directoriesRejected"), 2},
          {QStringLiteral("activeIssues"), 1},
        },
        QVariantMap{
          {QStringLiteral("locator"), QStringLiteral("D:/disabled")},
          {QStringLiteral("enabled"), false},
          {QStringLiteral("state"), QStringLiteral("disabled")},
          {QStringLiteral("directoriesCompleted"), 0},
          {QStringLiteral("directoriesPending"), 0},
          {QStringLiteral("directoriesRejected"), 0},
        },
        QVariantMap{
          {QStringLiteral("locator"), QStringLiteral("E:/archive")},
          {QStringLiteral("enabled"), true},
          {QStringLiteral("state"), QStringLiteral("complete")},
          {QStringLiteral("directoriesCompleted"), 90},
          {QStringLiteral("directoriesPending"), 0},
          {QStringLiteral("directoriesRejected"), 0},
        },
        QVariantMap{
          {QStringLiteral("locator"), QStringLiteral("F:/more")},
          {QStringLiteral("enabled"), true},
          {QStringLiteral("state"), QStringLiteral("discovering")},
          {QStringLiteral("directoriesCompleted"), 5},
          {QStringLiteral("directoriesPending"), 7},
          {QStringLiteral("directoriesRejected"), 0},
        },
      },
      {});
    // Only the location that needs attention is summarized, in plain words.
    QTRY_COMPARE(operationStrip->property("scopeSummaries").toList().size(), 1);
    const QString attentionSummary = operationStrip->property("scopeSummaries")
                                       .toList()
                                       .constFirst()
                                       .toMap()
                                       .value(QStringLiteral("summary"))
                                       .toString();
    QCOMPARE(attentionSummary, QStringLiteral("C:/photos: 1 problem found"));
    QCOMPARE(operationStrip->property("conciseAlert").toString(), QStringLiteral("1 problem found"));
    const QString attentionBreakdown = diagnosticText->property("text").toString();
    QTRY_VERIFY(diagnosticText->property("text").toString().contains(
      QStringLiteral("31 done, 4 pending · 1 active issue(s)")));
    QVERIFY(!diagnosticText->property("text").toString().contains(QStringLiteral("D:/disabled")));
    QVERIFY(
      operationAccessible->text(QAccessible::Description)
        .contains(QStringLiteral("1 problem found")));

    fixture.controller.setProgressState(64, 200);
    fixture.controller.setScanContract(2, 1, false, 42, 8, 0, 0);
    QTRY_COMPARE(
      operationStrip->property("title").toString(), QStringLiteral("Scanning"));
    const QString hashingDetail = operationStrip->property("detail").toString();
    QVERIFY(hashingDetail.contains(QStringLiteral("64 files checked")));
    QVERIFY(!hashingDetail.contains(QStringLiteral("counting")));
    QVERIFY(!hashingDetail.contains(QStringLiteral("committed duplicate group")));
    QTRY_VERIFY(diagnosticText->property("text").toString().contains(
      QStringLiteral("64 checked · at least 200 files found · counting")));

    fixture.controller.setActiveValidationWorkers(4);
    QTRY_VERIFY(operationStrip->property("detail").toString().contains(
      QStringLiteral("Checking files")));
    QObject* progressBar = findRequired(window, "operationStripProgressBar");
    QVERIFY(progressBar != nullptr);
    QTRY_VERIFY(progressBar->property("visible").toBool());
    fixture.controller.setScanPauseStateForTesting(1);
    QTRY_COMPARE(operationStrip->property("title").toString(), QStringLiteral("Pausing"));
    QVERIFY(progressBar->property("visible").toBool());
    fixture.controller.setScanPaused(true);
    QTRY_VERIFY(operationStrip->property("title").toString().contains(
      QStringLiteral("paused"), Qt::CaseInsensitive));
    const QString pausedDetail = operationStrip->property("detail").toString();
    QVERIFY(pausedDetail.contains(QStringLiteral("checked")));
    QVERIFY(!pausedDetail.contains(QStringLiteral("Checking files")));
    QVERIFY(!pausedDetail.contains(QStringLiteral("files/s")));
    QVERIFY(!pausedDetail.contains(QStringLiteral("left")));
    QTRY_VERIFY(!progressBar->property("visible").toBool());
    QVERIFY(operationStrip->property("busy").toBool());
    fixture.controller.setScanPauseStateForTesting(3);
    QTRY_COMPARE(operationStrip->property("title").toString(), QStringLiteral("Resuming"));
    QTRY_VERIFY(progressBar->property("visible").toBool());
    fixture.controller.setScanPaused(false);
    QTRY_VERIFY(progressBar->property("visible").toBool());
    QTRY_VERIFY(operationStrip->property("detail").toString().contains(
      QStringLiteral("Checking files")));
    fixture.controller.setActiveValidationWorkers(0);

    fixture.controller.setScanTelemetry(64, 60, 4, 32 * 1024 * 1024, 11.5, 128.0, 144.0);
    QTRY_COMPARE(
      operationStrip->property("title").toString(), QStringLiteral("Scanning"));
    const QString mixedDetail = operationStrip->property("detail").toString();
    QVERIFY(!mixedDetail.contains(QStringLiteral("files/s")));
    QTRY_VERIFY(diagnosticText->property("text").toString().contains(QStringLiteral("11.5 files/s")));
    QVERIFY(!mixedDetail.contains(QStringLiteral("60 reused")));
    QTRY_VERIFY(diagnosticText->property("text")
                  .toString()
                  .contains(QStringLiteral("64 validated (60 reused, 4 content-hashed)")));
    QVERIFY(diagnosticText->property("text").toString().contains(QStringLiteral("32.00 MB hashed")));
    QVERIFY(diagnosticText->property("text").toString().contains(QStringLiteral("128.0 MiB/s hash")));
    QVERIFY(diagnosticText->property("text").toString().contains(QStringLiteral("144.0 MiB/s device")));
    fixture.controller.setProgressBreakdown({}, {});
    fixture.controller.setScanProgressSecondsSinceUpdate(16);
    fixture.controller.setScanPlateauReason(
      QStringLiteral("F:/ metadata validation is slow; healthy locations continue."));
    QTRY_VERIFY(operationStrip->property("conciseAlert")
                  .toString()
                  .contains(QStringLiteral("No progress lately")));
    QVERIFY(!operationStrip->property("detail")
               .toString()
               .contains(QStringLiteral("healthy locations continue")));
    QTRY_VERIFY(diagnosticText->property("text")
                  .toString()
                  .contains(QStringLiteral("healthy locations continue")));

    fixture.controller.setScanTelemetry(80, 80, 0, 0, 13.0, 0.0, 0.0);
    QTRY_COMPARE(
      operationStrip->property("title").toString(),
      QStringLiteral("Scanning"));

    fixture.controller.setRollingPipelineTelemetry(
      7,
      QStringLiteral("Committing"),
      8,
      QStringLiteral("Validating"),
      512,
      42,
      17,
      8'192,
      4'096,
      4'096,
      1'234.5,
      64 * 1024 * 1024,
      32 * 1024 * 1024,
      QStringLiteral("grew to 8192"),
      true,
      7);
    fixture.controller.setScanContract(6, 1, false, 42, 8, 0, 0);
    QTRY_COMPARE(
      operationStrip->property("title").toString(),
      QStringLiteral("Finishing"));
    const QString rollingDetail = operationStrip->property("detail").toString();
    QVERIFY(rollingDetail.contains(QStringLiteral("checked")));
    QVERIFY(!rollingDetail.contains(QStringLiteral("Head ")));
    QVERIFY(!rollingDetail.contains(QStringLiteral("Prepared ")));
    QVERIFY(!rollingDetail.contains(QStringLiteral("Next trial ")));
    QVERIFY(!rollingDetail.contains(QStringLiteral("slot 7 Committing")));
    const QString normalOperationStripText =
      QStringList{
        operationStrip->property("title").toString(),
        operationStrip->property("detail").toString(),
        operationStrip->property("secondaryDetail").toString(),
        operationStrip->property("conciseAlert").toString(),
      }
        .join(QStringLiteral(" "));
    const QStringList implementationOnlyTerms = {
      QStringLiteral("slot"),
      QStringLiteral("writer"),
      QStringLiteral("reservation"),
      QStringLiteral("frontier"),
      QStringLiteral("WAL"),
      QStringLiteral("Prepared"),
      QStringLiteral("Head"),
      QStringLiteral("durable save"),
    };
    for (const QString& term : implementationOnlyTerms)
      QVERIFY2(
        !normalOperationStripText.contains(term, Qt::CaseInsensitive),
        qPrintable(QStringLiteral("Normal operation strip leaked advanced term: %1")
                     .arg(term)));
    QTRY_VERIFY(diagnosticText->property("text").toString().contains(
      QStringLiteral("512 validated, waiting for durable save")));
    QVERIFY(diagnosticText->property("text").toString().contains(QStringLiteral("slot 7 Committing")));
    QVERIFY(diagnosticText->property("text").toString().contains(QStringLiteral("slot 8 Validating")));
    QVERIFY(diagnosticText->property("text").toString().contains(
      QStringLiteral("last completed save 42 ms")));
    QVERIFY(diagnosticText->property("text").toString().contains(QStringLiteral("writer wait 17 ms")));
    QVERIFY(diagnosticText->property("text").toString().contains(
      QStringLiteral("next reservation target ")
      + fixture.controller.formatCountForUi(8'192)));
    QVERIFY(diagnosticText->property("text").toString().contains(
      QStringLiteral("Head reserved: ") + fixture.controller.formatCountForUi(4'096)));
    QVERIFY(diagnosticText->property("text").toString().contains(
      QStringLiteral("Prepared reserved: ") + fixture.controller.formatCountForUi(4'096)));
    QVERIFY(diagnosticText->property("text").toString().contains(
      QStringLiteral("Adaptive decision: grew to 8192")));
    QVERIFY(!rollingDetail.contains(QStringLiteral("No granular database-query progress")));
    fixture.controller.setRollingPipelineTelemetry(
      7,
      {},
      8,
      {},
      512,
      42,
      17,
      4'096,
      2'048,
      0,
      800.0,
      128 * 1024 * 1024,
      16 * 1024 * 1024,
      QStringLiteral("WAL admission; reserved 2048; retrying 4096"));
    QTRY_VERIFY(operationStrip->property("detail")
                  .toString()
                  .contains(QStringLiteral("checked")));
    QVERIFY(!operationStrip->property("detail")
              .toString()
              .contains(QStringLiteral("Retrying ")));
    fixture.controller.setTypedPipelineTelemetry(
      6,
      3,
      1,
      QStringLiteral("Saving the sealed Head slot to the database."),
      0,
      41,
      2'048);
    const QString typedRollingDetail = operationStrip->property("detail").toString();
    QVERIFY(typedRollingDetail.contains(QStringLiteral("checked")));
    QVERIFY(!typedRollingDetail.contains(QStringLiteral("slot 7 Committing")));
    QTRY_VERIFY(diagnosticText->property("text")
                  .toString()
                  .contains(QStringLiteral("Saving the sealed Head slot")));
    // The Head save and the next Prepared validation can overlap. The normal strip should follow
    // the moving validation work and not flash a writer state between packets.
    fixture.controller.setScanProgressSecondsSinceUpdate(0);
    fixture.controller.setScanContract(2, 1, false, 42, 8, 0, 0);
    fixture.controller.setRollingPipelineTelemetry(
      7,
      QStringLiteral("Committing"),
      8,
      QStringLiteral("Validating"),
      512,
      42,
      17,
      4'096,
      4'096,
      4'096);
    QTRY_VERIFY(operationStrip->property("detail").toString()
                  .contains(QStringLiteral("Checking files")));
    QVERIFY(!operationStrip->property("detail").toString()
              .contains(QStringLiteral("Saving progress")));
    fixture.controller.setScanContract(7, 1, false, 42, 8, 0, 0);
    fixture.controller.setTypedPipelineTelemetry(
      0,
      0,
      7,
      QStringLiteral("Stopping work and preserving the current committed boundary."),
      5,
      42,
      2'048);
    QTRY_COMPARE(
      operationStrip->property("title").toString(), QStringLiteral("Stopping scan"));
    QTRY_VERIFY(operationStrip->property("detail")
                  .toString()
                  .contains(QStringLiteral("checked")));
    QTRY_VERIFY(diagnosticText->property("text")
                  .toString()
                  .contains(QStringLiteral("returning the next batch")));
    fixture.controller.setScanProgressSecondsSinceUpdate(16);
    QTRY_VERIFY(diagnosticText->property("text")
                  .toString()
                  .contains(QStringLiteral("last telemetry 16 s ago")));

    fixture.controller.setProgressBreakdown(
      {},
      {QVariantMap{
        {QStringLiteral("label"), QStringLiteral("C:/photos")},
        {QStringLiteral("journalSupported"), true},
        {QStringLiteral("cursorUsn"), 120},
        {QStringLiteral("fenceUsn"), 150},
        {QStringLiteral("changesPending"), 3},
        {QStringLiteral("directoriesPending"), 0},
      }});
    fixture.controller.setScanContract(3, 2, false, 0, 0, 7, 3);
    const QString volumeBreakdown = operationStrip->property("secondaryDetail").toString();
    QVERIFY(!volumeBreakdown.contains(QStringLiteral("journal 120 of 150")));
    QTRY_VERIFY(diagnosticText->property("text")
                  .toString()
                  .contains(QStringLiteral("journal 120 of 150")));
    QVERIFY(diagnosticText->property("text")
              .toString()
              .contains(QStringLiteral("3 change(s) pending")));

    fixture.controller.setScanContract(2, 1, false, 0, 0, 0, 0);
    fixture.controller.setProgressBreakdown(
      {},
      {QVariantMap{
        {QStringLiteral("label"), QStringLiteral("F:/")},
        {QStringLiteral("volumeKey"), QStringLiteral("0102030405060708")},
        {QStringLiteral("state"), QStringLiteral("slow")},
        {QStringLiteral("metadataP95Ms"), 13870},
        {QStringLiteral("metadataThroughputPerSecond"), 1.0},
        {QStringLiteral("queuedValidations"), 4},
        {QStringLiteral("lastProgressSecondsAgo"), 17},
      }});
    QTRY_COMPARE(operationStrip->property("conciseAlert").toString(),
                 QStringLiteral("F: is responding slowly"));
    QVERIFY(!operationStrip->property("detail").toString().contains(QStringLiteral("p95")));
    QTRY_VERIFY(diagnosticText->property("text")
                  .toString()
                  .contains(QStringLiteral("p95 13.9 s")));
    QVERIFY(diagnosticText->property("text")
              .toString()
              .contains(QStringLiteral("last progress 17 s ago")));

    fixture.controller.setProgressBreakdown(
      {},
      {QVariantMap{
        {QStringLiteral("label"), QStringLiteral("F:/")},
        {QStringLiteral("volumeKey"), QStringLiteral("0102030405060708")},
        {QStringLiteral("state"), QStringLiteral("deferred")},
        {QStringLiteral("deferred"), true},
        {QStringLiteral("filesDeferred"), 37151},
        {QStringLiteral("deferralReason"), QStringLiteral("Metadata p95 exceeded five seconds.")},
      }});
    fixture.controller.setScanning(false);
    fixture.controller.setScanContract(0, 1, false, 0, 1, 0, 0);
    fixture.controller.setPartialResultsAvailable(true);
    QObject* retryButton = findRequired(window, "operationStripActionButton");
    QVERIFY(retryButton != nullptr);
    QTRY_VERIFY(retryButton->property("visible").toBool());
    QTRY_VERIFY2(operationStrip->property("secondaryDetail")
                   .toString()
                   .contains(QStringLiteral("deferred location")),
                 qPrintable(operationStrip->property("secondaryDetail").toString()));
    QVERIFY(QMetaObject::invokeMethod(retryButton, "clicked"));
    QCOMPARE(
      fixture.controller.lastRetriedSlowVolumeKey(), QStringLiteral("0102030405060708"));
  }

  void scanPlanSummaryShowsLiveDiscoveredMaximumAndStableEta()
  {
    UiFixture countingFixture;
    countingFixture.controller.setProgressState(32, 64);
    countingFixture.controller.setProperty(
      "scanDiscoveredCandidates", QVariant::fromValue<qint64>(256));
    countingFixture.controller.setProperty("scanPlannedTotal", QVariant::fromValue<qint64>(256));
    countingFixture.controller.setProperty("scanPlannedTotalFinal", false);
    countingFixture.controller.setProperty(
      "scanRemainingKnown", QVariant::fromValue<qint64>(224));
    countingFixture.controller.setProperty("scanElapsedMs", QVariant::fromValue<qint64>(6'000));
    // An estimate may exist while discovery is still open, but users don't see it until the plan
    // has closed.
    countingFixture.controller.setProperty(
      "scanEstimatedRemainingMs", QVariant::fromValue<qint64>(120'000));
    countingFixture.controller.setProperty("scanEtaStable", true);
    QQuickWindow* countingWindow = countingFixture.load();
    QVERIFY2(countingWindow != nullptr, qPrintable(warningReport(countingFixture.warnings)));
    QObject* countingStrip = findRequired(countingWindow, "operationStrip");
    QVERIFY(countingStrip != nullptr);
    const QString countingDetail = countingStrip->property("detail").toString();
    QVERIFY(countingDetail.contains(QStringLiteral("32 files checked")));
    // The open plan count is shown as a running total so the user can judge how far along the scan
    // is. It is never shown as final.
    QVERIFY(countingDetail.contains(QStringLiteral("256 found so far")));
    QVERIFY(!countingDetail.contains(QStringLiteral("remaining")));
    QVERIFY(!countingDetail.contains(QStringLiteral("about ")));
    QVERIFY(countingStrip->property("indeterminate").toBool());

    // When only a traversal retry holds the plan open, the counted total is
    // shown as an approximation with a remaining count and ETA.
    UiFixture provisionalFixture;
    provisionalFixture.controller.setProgressState(64, 64);
    provisionalFixture.controller.setScanTelemetry(64, 60, 4, 0, 24.0, 0.0, 0.0);
    provisionalFixture.controller.setProperty(
      "scanDiscoveredCandidates", QVariant::fromValue<qint64>(300));
    provisionalFixture.controller.setProperty(
      "scanPlannedTotal", QVariant::fromValue<qint64>(300));
    provisionalFixture.controller.setProperty("scanPlannedTotalFinal", false);
    provisionalFixture.controller.setProperty("scanPlannedTotalProvisional", true);
    provisionalFixture.controller.setProperty(
      "scanRemainingKnown", QVariant::fromValue<qint64>(236));
    provisionalFixture.controller.setProperty(
      "scanElapsedMs", QVariant::fromValue<qint64>(15'000));
    provisionalFixture.controller.setProperty(
      "scanEstimatedRemainingMs", QVariant::fromValue<qint64>(120'000));
    provisionalFixture.controller.setProperty("scanEtaStable", true);
    QQuickWindow* provisionalWindow = provisionalFixture.load();
    QVERIFY2(
      provisionalWindow != nullptr, qPrintable(warningReport(provisionalFixture.warnings)));
    QObject* provisionalStrip = findRequired(provisionalWindow, "operationStrip");
    QVERIFY(provisionalStrip != nullptr);
    const QString provisionalDetail = provisionalStrip->property("detail").toString();
    QVERIFY2(
      provisionalDetail.contains(QStringLiteral("64 of about 300 files (21%)")),
      qPrintable(provisionalDetail));
    QVERIFY(provisionalDetail.contains(QStringLiteral("about 2 min left")));
    QVERIFY(!provisionalDetail.contains(QStringLiteral("counting")));
    QVERIFY(!provisionalStrip->property("indeterminate").toBool());
    QVERIFY2(
      provisionalFixture.warnings.isEmpty(),
      qPrintable(warningReport(provisionalFixture.warnings)));

    UiFixture exactFixture;
    exactFixture.controller.setProgressState(64, 64);
    exactFixture.controller.setScanTelemetry(64, 60, 4, 0, 24.0, 0.0, 0.0);
    exactFixture.controller.setProperty(
      "scanDiscoveredCandidates", QVariant::fromValue<qint64>(300));
    exactFixture.controller.setProperty("scanPlannedTotal", QVariant::fromValue<qint64>(300));
    exactFixture.controller.setProperty("scanPlannedTotalFinal", true);
    exactFixture.controller.setProperty(
      "scanRemainingKnown", QVariant::fromValue<qint64>(236));
    exactFixture.controller.setProperty("scanElapsedMs", QVariant::fromValue<qint64>(15'000));
    exactFixture.controller.setProperty(
      "scanEstimatedRemainingMs", QVariant::fromValue<qint64>(120'000));
    exactFixture.controller.setProperty("scanEtaStable", true);
    QQuickWindow* exactWindow = exactFixture.load();
    QVERIFY2(exactWindow != nullptr, qPrintable(warningReport(exactFixture.warnings)));
    QObject* exactStrip = findRequired(exactWindow, "operationStrip");
    QVERIFY(exactStrip != nullptr);
    const QString exactDetail = exactStrip->property("detail").toString();
    QVERIFY(exactDetail.contains(QStringLiteral("64 of 300 files (21%)")));
    QVERIFY(!exactDetail.contains(QStringLiteral("remaining")));
    QVERIFY(exactDetail.contains(QStringLiteral("about 2 min left")));
    QVERIFY(!exactDetail.contains(QStringLiteral("at least")));
    QVERIFY(!exactDetail.contains(QStringLiteral("counting")));
    QVERIFY(!exactStrip->property("indeterminate").toBool());

    // Discovery can publish the closed membership fence before the worker's visible phase leaves
    // baseline discovery. The exact plan must make the progress bar determinate at once. Phase 1
    // alone does not mean the total is unknown.
    exactFixture.controller.setScanContract(1, 1, true, 0, 0, 0, 0);
    QTRY_VERIFY(!exactStrip->property("indeterminate").toBool());

    // Once the plan is closed, the bar must stay determinate through the finalizing phase. The
    // phase alone does not mean the total is still unknown.
    exactFixture.controller.setScanContract(6, 1, true, 0, 0, 0, 0);
    QTRY_VERIFY(!exactStrip->property("indeterminate").toBool());

    // Rounding a sub-minute estimate up to one minute would mislead. The label should stay
    // user-facing and approximate.
    exactFixture.controller.setProperty(
      "scanEstimatedRemainingMs", QVariant::fromValue<qint64>(30'000));
    QTRY_VERIFY(exactStrip->property("detail").toString().contains(
      QStringLiteral("less than a minute left")));

    // A stable ETA becomes misleading when the worker has reported no progress during a long native
    // or database wait.
    exactFixture.controller.setScanProgressSecondsSinceUpdate(16);
    QTRY_VERIFY(!exactStrip->property("detail").toString().contains(QStringLiteral(" left")));
  }

  void scanPlanSummaryUsesUniqueKnownCountAndLabelsUnknownLegacyEvents()
  {
    UiFixture fixture;
    fixture.controller.setProgressState(17, 100);
    fixture.controller.setProperty(
      "scanDisplayChecked", QVariant::fromValue<qint64>(42));
    fixture.controller.setProperty("scanDisplayCheckedKnown", true);
    fixture.controller.setProperty(
      "scanProvisionalCheckedCount", QVariant::fromValue<qint64>(5));
    fixture.controller.setProperty(
      "scanDiscoveredCandidates", QVariant::fromValue<qint64>(100));
    fixture.controller.setProperty("scanPlannedTotal", QVariant::fromValue<qint64>(100));
    fixture.controller.setProperty("scanPlannedTotalFinal", true);
    fixture.controller.setProperty(
      "scanRemainingKnown", QVariant::fromValue<qint64>(58));
    fixture.controller.setProperty("scanElapsedMs", QVariant::fromValue<qint64>(15'000));
    fixture.controller.setProperty(
      "scanEstimatedRemainingMs", QVariant::fromValue<qint64>(120'000));
    fixture.controller.setProperty("scanEtaStable", true);
    fixture.controller.setScanTelemetry(42, 0, 0, 0, 24.0, 0.0, 0.0);

    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    QObject* operationStrip = findRequired(window, "operationStrip");
    QVERIFY(operationStrip != nullptr);
    QTRY_VERIFY(operationStrip->property("detail").toString().contains(
      QStringLiteral("42 of 100 files")));
    const QString exactDetail = operationStrip->property("detail").toString();
    QVERIFY(!exactDetail.contains(QStringLiteral("remaining")));
    QVERIFY(exactDetail.contains(QStringLiteral("about 2 min left")));
    QVERIFY(!exactDetail.contains(QStringLiteral("17 of 100 files")));
    QVERIFY(!exactDetail.contains(QStringLiteral("checks completed")));

    // A closed total is not enough for an exact denominator when the unique committed snapshot is
    // unavailable. Keep the event counter visible but hide exact remaining/ETA text, because the
    // counter is not a unique checked count.
    fixture.controller.setProperty("scanDisplayCheckedKnown", false);
    QTRY_VERIFY(operationStrip->property("detail").toString().contains(
      QStringLiteral("100 files to check")));
    const QString unknownDetail = operationStrip->property("detail").toString();
    QVERIFY(!unknownDetail.contains(QStringLiteral("of 100 files")));
    QVERIFY(!unknownDetail.contains(QStringLiteral("58 remaining")));
    QVERIFY(!unknownDetail.contains(QStringLiteral("left")));
  }

  void terminalScanReloadHidesStaleLiveTelemetry()
  {
    UiFixture fixture;
    fixture.controller.setProgressState(100, 400);
    fixture.controller.setScanTelemetry(100, 90, 10, 0, 10.3, 0.0, 0.0);
    fixture.controller.setActiveValidationWorkers(4);
    fixture.controller.setScanContract(6, 1, false, 0, 0, 0, 0);

    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    QObject* operationStrip = findRequired(window, "operationStrip");
    QVERIFY(operationStrip != nullptr);
    const QString activeDetail = operationStrip->property("detail").toString();
    QVERIFY(!activeDetail.contains(QStringLiteral("files/s")));
    QVERIFY(activeDetail.contains(QStringLiteral("Checking files")));

    fixture.controller.setFinishedWhileResultsReloading();
    QTRY_VERIFY(!operationStrip->property("detail").toString().contains(
      QStringLiteral("10.3 files/s")));
    QVERIFY(!operationStrip->property("detail").toString().contains(
      QStringLiteral("Checking files")));
    QVERIFY(!operationStrip->property("detail").toString().contains(
      QStringLiteral("counting")));
    QCOMPARE(operationStrip->property("title").toString(), QStringLiteral("Finishing"));
  }

  void savedCancellationKeepsRefreshSeparateFromScanState()
  {
    UiFixture fixture;
    fixture.controller.populateModels();
    fixture.controller.setProgressState(100, 400);
    fixture.controller.setScanTelemetry(100, 90, 10, 0, 10.3, 0.0, 0.0);
    fixture.controller.setActiveValidationWorkers(4);
    fixture.controller.setIdleState();
    fixture.controller.setPartialResultsAvailable(true);
    fixture.controller.setScanTerminationReason(3); // UserCancellation
    fixture.controller.setStatusMessage(QStringLiteral("Scan cancelled · progress saved."));
    fixture.controller.setScanStartState(0, true);
    fixture.controller.setDuplicateGroupsLoadState(
      2, true, QStringLiteral("Loading duplicate groups…"));

    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QVERIFY(QMetaObject::invokeMethod(window, "navigateToPage", Q_ARG(QVariant, 1)));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 1);
    QObject* operationStrip = findRequired(window, "operationStrip");
    QObject* startButton = findRequired(window, "startScanButton");
    auto* restartButton = qobject_cast<QQuickItem*>(findRequired(window, "restartScanButton"));
    auto* groupsStatus = qobject_cast<QQuickItem*>(
      findRequired(window, "duplicateGroupsLoadStatusText"));
    auto* groupsBanner = qobject_cast<QQuickItem*>(
      findRequired(window, "duplicateGroupsLoadBanner"));
    QVERIFY(operationStrip != nullptr);
    QVERIFY(startButton != nullptr);
    QVERIFY(restartButton != nullptr);
    QVERIFY(groupsStatus != nullptr);
    QVERIFY(groupsBanner != nullptr);
    QTRY_COMPARE(operationStrip->property("title").toString(),
                 QStringLiteral("Scan cancelled · progress saved."));
    QVERIFY(!operationStrip->property("busy").toBool());
    QVERIFY(!operationStrip->property("detail").toString().contains(QStringLiteral("files/s")));
    QVERIFY(!operationStrip->property("detail").toString().contains(QStringLiteral("Checking files")));
    QTRY_VERIFY(startButton->property("enabled").toBool());
    QCOMPARE(startButton->property("text").toString(), QStringLiteral("Resume scan"));
    QTRY_VERIFY(restartButton->isVisible());
    QVERIFY(restartButton->isEnabled());
    QAccessibleInterface* restartAccessible = QAccessible::queryAccessibleInterface(restartButton);
    QVERIFY(restartAccessible != nullptr);
    QCOMPARE(restartAccessible->text(QAccessible::Name), QStringLiteral("Restart scan"));
    QVERIFY(restartAccessible->text(QAccessible::Description)
              .contains(QStringLiteral("Start over")));

    QVERIFY(QMetaObject::invokeMethod(startButton, "clicked"));
    QCOMPARE(fixture.controller.startScanRequests(), 1);
    QCOMPARE(fixture.controller.restartScanRequests(), 0);
    restartButton->forceActiveFocus();
    QTRY_VERIFY(restartButton->hasActiveFocus());
    QTest::keyClick(window, Qt::Key_Space);
    QObject* restartConfirmDialog = findRequired(window, "restartScanConfirmDialog");
    QObject* confirmRestart = findRequired(window, "confirmRestartScanButton");
    QVERIFY(restartConfirmDialog != nullptr);
    QVERIFY(confirmRestart != nullptr);
    QTRY_VERIFY(restartConfirmDialog->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(confirmRestart, "clicked"));
    QTRY_COMPARE(fixture.controller.restartScanRequests(), 1);
    QCOMPARE(fixture.controller.startScanRequests(), 1);
    QTRY_VERIFY(!restartConfirmDialog->property("visible").toBool());
    restartButton->forceActiveFocus();
    QTRY_VERIFY(restartButton->hasActiveFocus());

    fixture.controller.setScanStartState(3, false, QStringLiteral("Preparing the scan."));
    QTRY_VERIFY(!startButton->property("enabled").toBool());
    QTRY_VERIFY(!restartButton->isEnabled());
    QCOMPARE(restartAccessible->text(QAccessible::Description), QStringLiteral("Preparing the scan."));
    QTest::keyClick(window, Qt::Key_Space);
    // The disabled button must not open the confirmation either.
    QVERIFY(!restartConfirmDialog->property("visible").toBool());
    QCOMPARE(fixture.controller.restartScanRequests(), 1);
    fixture.controller.setScanStartState(0, true);
    QTRY_VERIFY(startButton->property("enabled").toBool());
    QTRY_VERIFY(restartButton->isEnabled());
    QTRY_COMPARE(groupsStatus->property("text").toString(), QStringLiteral("Updating results"));
    QAccessibleInterface* accessible = QAccessible::queryAccessibleInterface(groupsStatus);
    QVERIFY(accessible != nullptr);
    QCOMPARE(accessible->text(QAccessible::Description), QStringLiteral("Updating results"));

    window->setMinimumWidth(0);
    for (const int width : {360, 520, 820})
    {
      window->setWidth(width);
      QTRY_COMPARE(window->width(), width);
      QTRY_VERIFY(groupsStatus->width() > 0);
      const auto statusWithinBanner = [&]() {
        const QPointF origin = groupsStatus->mapToItem(groupsBanner, QPointF());
        return origin.x() >= -1 && origin.y() >= -1
               && origin.x() + groupsStatus->width() <= groupsBanner->width() + 1
               && origin.y() + groupsStatus->height() <= groupsBanner->height() + 1
               && !groupsStatus->property("truncated").toBool();
      };
      QTRY_VERIFY(statusWithinBanner());
    }

    // Load failures belong to the groups pane and must offer retry, without putting the already
    // cancelled scan back to Finishing.
    fixture.controller.setDuplicateGroupsLoadState(
      4, false, QStringLiteral("Results could not be loaded. Retry."));
    QTRY_COMPARE(groupsStatus->property("text").toString(),
                 QStringLiteral("Results could not be loaded. Retry."));
    QCOMPARE(operationStrip->property("title").toString(),
             QStringLiteral("Scan cancelled · progress saved."));
    QVERIFY(startButton->property("enabled").toBool());
    fixture.controller.setDuplicateGroupsLoadState(0, false);
    QTRY_VERIFY(!groupsBanner->isVisible());
  }

  void restartScanAsksBeforeDiscardingSavedProgress()
  {
    UiFixture fixture;
    fixture.controller.setScanContract(0, 1, false, 120, 80, 0, 0);
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    auto* restartButton = qobject_cast<QQuickItem*>(findRequired(window, "restartScanButton"));
    QVERIFY(restartButton != nullptr);
    QTRY_VERIFY(restartButton->isVisible());
    QVERIFY(restartButton->isEnabled());

    // Red before the fix: the button restarts at once.
    restartButton->forceActiveFocus();
    QTRY_VERIFY(restartButton->hasActiveFocus());
    QTest::keyClick(window, Qt::Key_Space);
    QCoreApplication::processEvents();
    QCOMPARE(fixture.controller.restartScanRequests(), 0);

    QObject* dialog = findRequired(window, "restartScanConfirmDialog");
    auto* keepButton = qobject_cast<QQuickItem*>(findRequired(window, "keepScanProgressButton"));
    QObject* confirmButton = findRequired(window, "confirmRestartScanButton");
    QVERIFY(dialog != nullptr);
    QVERIFY(keepButton != nullptr);
    QVERIFY(confirmButton != nullptr);
    QTRY_VERIFY(dialog->property("visible").toBool());
    QCOMPARE(keepButton->property("kind").toString(), QStringLiteral("primary"));
    QCOMPARE(confirmButton->property("kind").toString(), QStringLiteral("danger"));
    QAccessibleInterface* keepAccessible = QAccessible::queryAccessibleInterface(keepButton);
    QVERIFY(keepAccessible != nullptr);
    QCOMPARE(keepAccessible->text(QAccessible::Name), QStringLiteral("Keep progress"));
    QAccessibleInterface* confirmAccessible = QAccessible::queryAccessibleInterface(confirmButton);
    QVERIFY(confirmAccessible != nullptr);
    QCOMPARE(confirmAccessible->text(QAccessible::Name), QStringLiteral("Start over"));

    // The default action keeps the saved progress.
    QTRY_VERIFY(keepButton->hasActiveFocus());
    QTest::keyClick(window, Qt::Key_Space);
    QTRY_VERIFY(!dialog->property("visible").toBool());
    QCOMPARE(fixture.controller.restartScanRequests(), 0);

    QVERIFY(QMetaObject::invokeMethod(restartButton, "clicked"));
    QTRY_VERIFY(dialog->property("visible").toBool());
    QTest::keyClick(window, Qt::Key_Escape);
    QTRY_VERIFY(!dialog->property("visible").toBool());
    QCOMPARE(fixture.controller.restartScanRequests(), 0);

    QVERIFY(QMetaObject::invokeMethod(restartButton, "clicked"));
    QTRY_VERIFY(dialog->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(confirmButton, "clicked"));
    QTRY_VERIFY(!dialog->property("visible").toBool());
    QCOMPARE(fixture.controller.restartScanRequests(), 1);
    QCOMPARE(fixture.controller.startScanRequests(), 0);
    QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
  }

  void retainedScanDetailsShowTerminalLocationsWithoutLiveEta()
  {
    // ScanTerminationReason: 1 = Completed, 2 = PartialCoverage (end reached), 3 = UserCancellation.
    for (const int terminationReason : {1, 2, 3})
    {
      // The cancelled run never got a stable ETA, so its live card reads "Calculating…".
      const bool etaStable = terminationReason != 3;
      UiFixture fixture;
      QQuickWindow* window = fixture.load();
      QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
      window->show();
      QObject* detailsDialog = findRequired(window, "scanDetailsDialog");
      QVERIFY(detailsDialog != nullptr);

      fixture.controller.setProgressState(30, 60);
      fixture.controller.setProperty("scanPlannedTotalFinal", true);
      fixture.controller.setProperty("scanEtaStable", etaStable);
      fixture.controller.setProperty(
        "scanEstimatedRemainingMs", QVariant::fromValue<qint64>(30'000));
      QVariantList scopes;
      for (const QString& state :
           {QStringLiteral("complete"), QStringLiteral("discovering"),
            QStringLiteral("attention"), QStringLiteral("deferred")})
      {
        scopes.push_back(QVariantMap{
          {QStringLiteral("locator"), QStringLiteral("Location %1").arg(scopes.size() + 1)},
          {QStringLiteral("enabled"), true},
          {QStringLiteral("state"), state},
          {QStringLiteral("activeIssues"), state == QStringLiteral("attention") ? 2 : 0},
        });
      }
      // D:/ already finished its walk; C:/ was still running.
      fixture.controller.setProgressBreakdown(
        scopes, {QVariantMap{{QStringLiteral("label"), QStringLiteral("C:/")},
                             {QStringLiteral("lastProgressSecondsAgo"), 1}},
                 QVariantMap{{QStringLiteral("label"), QStringLiteral("D:/")},
                             {QStringLiteral("state"), QStringLiteral("complete")},
                             {QStringLiteral("lastProgressSecondsAgo"), 1}}});

      const auto timeLeft = [detailsDialog]() {
        for (const QVariant& card : detailsDialog->property("userOverviewCards").toList())
        {
          const QVariantMap fields = card.toMap();
          if (fields.value(QStringLiteral("label")).toString() == QStringLiteral("Time left"))
            return fields.value(QStringLiteral("value")).toString();
        }
        return QString();
      };
      const auto scopeSummaries = [detailsDialog]() {
        QStringList summaries;
        for (const QVariant& row : detailsDialog->property("scopeRows").toList())
          summaries.push_back(row.toMap().value(QStringLiteral("summary")).toString());
        return summaries;
      };
      const auto volumeSummaries = [detailsDialog]() {
        QStringList summaries;
        for (const QVariant& row : detailsDialog->property("volumeRows").toList())
          summaries.push_back(row.toMap().value(QStringLiteral("summary")).toString());
        return summaries;
      };

      // Live behaviour is unchanged while the scan runs.
      QTRY_COMPARE(timeLeft(),
                   etaStable ? QStringLiteral("less than a minute left")
                             : QStringLiteral("Calculating…"));
      QTRY_COMPARE(
        scopeSummaries(),
        QStringList({QStringLiteral("Done"),
                     QStringLiteral("Scanning"),
                     QStringLiteral("2 problems found"),
                     QStringLiteral("Slow to respond · will retry")}));
      QCOMPARE(volumeSummaries(), QStringList({QStringLiteral("Active"), QStringLiteral("Active")}));

      // Production publishes the termination reason before scanning ends.
      fixture.controller.setScanTerminationReason(terminationReason);
      // A cancel winds down (Finalizing, 6) and resets the live progress to empty while the
      // scan is still active: the dialog keeps the last rows.
      if (terminationReason == 3)
      {
        fixture.controller.setScanContract(6, 1, false, 0, 0, 0, 0);
        fixture.controller.setProgressBreakdown({}, {});
        QCOMPARE(scopeSummaries().size(), 4);
        QCOMPARE(volumeSummaries().size(), 2);
      }
      fixture.controller.setScanning(false);
      QTRY_COMPARE(timeLeft(), QStringLiteral("-"));
      QTRY_COMPARE(
        scopeSummaries(),
        QStringList({QStringLiteral("Done"),
                     terminationReason != 3 ? QStringLiteral("Done") : QStringLiteral("Stopped"),
                     QStringLiteral("2 problems found"),
                     QStringLiteral("Slow to respond · will retry")}));
      // Live progress wording ("Active") becomes history like the location rows.
      QCOMPARE(volumeSummaries(),
               QStringList({terminationReason != 3 ? QStringLiteral("Done") : QStringLiteral("Stopped"),
                            QStringLiteral("Done")}));
      if (terminationReason == 3)
      {
        // The next scan starts clean: no rows from the cancelled one.
        fixture.controller.setScanning(true);
        fixture.controller.setScanning(false);
        QTRY_COMPARE(scopeSummaries().size(), 0);
        QCOMPARE(volumeSummaries().size(), 0);
      }
      QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
    }
  }

  void retainedScanDetailsDropCountingLabelsAfterCancel()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QObject* detailsDialog = findRequired(window, "scanDetailsDialog");
    QVERIFY(detailsDialog != nullptr);

    // Cancelled while discovery was still open: no final plan, no remaining count.
    fixture.controller.setProgressState(30, 60);
    fixture.controller.setProperty("scanPlannedTotalFinal", false);
    fixture.controller.setProperty("scanDiscoveredCandidates", QVariant::fromValue<qint64>(12'701));
    const auto card = [detailsDialog](const QString& label, const QString& field) {
      for (const QVariant& entry : detailsDialog->property("userOverviewCards").toList())
      {
        const QVariantMap fields = entry.toMap();
        if (fields.value(QStringLiteral("label")).toString() == label)
          return fields.value(field).toString();
      }
      return QString();
    };
    const QString filesLeft = QStringLiteral("Files left");
    const QString filesChecked = QStringLiteral("Files checked");
    QTRY_COMPARE(card(filesLeft, QStringLiteral("value")), QStringLiteral("counting…"));
    QTRY_VERIFY(card(filesChecked, QStringLiteral("detail")).endsWith(QStringLiteral("counting…")));

    fixture.controller.setScanTerminationReason(3);
    fixture.controller.setScanning(false);
    QTRY_COMPARE(card(filesLeft, QStringLiteral("value")), QStringLiteral("-"));
    QTRY_VERIFY(card(filesChecked, QStringLiteral("detail")).startsWith(QStringLiteral("At least ")));
    QVERIFY2(!card(filesChecked, QStringLiteral("detail")).contains(QStringLiteral("counting")),
             qPrintable(card(filesChecked, QStringLiteral("detail"))));
    QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
  }

  void trashProgressShowsActivityElapsedTimeAndStageTitle()
  {
    UiFixture fixture;
    fixture.controller.populateModels();
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QObject* operationStrip = findRequired(window, "operationStrip");
    auto* pane = qobject_cast<QQuickItem*>(findRequired(window, "stagingDock"));
    QObject* progressBar = findRequired(window, "trashProgressBar");
    auto* label = qobject_cast<QQuickItem*>(findRequired(window, "trashProgressLabel"));
    QVERIFY(operationStrip != nullptr);
    QVERIFY(pane != nullptr);
    QVERIFY(progressBar != nullptr);
    QVERIFY(label != nullptr);

    QVariant formatted;
    QVERIFY(QMetaObject::invokeMethod(
      pane, "elapsedText", Q_RETURN_ARG(QVariant, formatted), Q_ARG(QVariant, 72)));
    QCOMPARE(formatted.toString(), QStringLiteral("1 min 12 s"));

    const QString checkingStage = QStringLiteral("Checking duplicate groups");
    fixture.controller.setStatusMessage(QStringLiteral("Checking marked files..."));
    fixture.controller.setTrashMoveProgress(true, 0, 5, checkingStage);
    // Nothing processed yet: an empty determinate bar would look frozen.
    QTRY_VERIFY(progressBar->property("indeterminate").toBool());
    QTRY_COMPARE(operationStrip->property("title").toString(), checkingStage);
    // The stage replaces the static status text instead of sitting beside it.
    QObject* detailText = findRequired(window, "operationStripDetailText");
    QVERIFY(detailText != nullptr);
    QVERIFY(!operationStrip->property("detail").toString().contains(
      QStringLiteral("Checking marked files")));
    QVERIFY(!detailText->property("visible").toBool());
    QVERIFY(operationStrip->property("busy").toBool());
    QVERIFY(operationStrip->property("indeterminate").toBool());
    QTRY_VERIFY(label->isVisible());
    QVERIFY(label->property("text").toString().contains(QStringLiteral("0 of 5")));
    QVERIFY(label->property("text").toString().endsWith(QStringLiteral(" · 0 s")));
    // Elapsed time keeps moving even when the worker reports nothing new.
    QTRY_VERIFY(!label->property("text").toString().endsWith(QStringLiteral(" · 0 s")));

    const QString movingStage = QStringLiteral(
      "Moving verified duplicates to the Recycle Bin after a strict recheck of every file");
    fixture.controller.setTrashMoveProgress(true, 2, 5, movingStage);
    QTRY_VERIFY(!progressBar->property("indeterminate").toBool());
    QVERIFY(qFuzzyCompare(progressBar->property("value").toDouble(), 0.4));
    QTRY_COMPARE(operationStrip->property("title").toString(), movingStage);
    QVERIFY(!operationStrip->property("detail").toString().contains(
      QStringLiteral("Checking marked files")));
    QVERIFY(!detailText->property("visible").toBool());

    // The count stays readable: the label wraps inside the pane, never elides.
    window->setMinimumWidth(0);
    for (const int width : {520, 1100})
    {
      window->setWidth(width);
      QTRY_COMPARE(window->width(), width);
      QTRY_VERIFY(label->width() > 0.0);
      QTRY_VERIFY(itemRectIn(label, pane).right() <= pane->width() + 1.0);
      QTRY_VERIFY(label->property("contentWidth").toReal() <= label->width() + 1.0);
      QVERIFY(label->property("text").toString().contains(QStringLiteral("2 of 5")));
      QVERIFY(!label->property("truncated").toBool());
    }

    fixture.controller.setTrashMoveProgress(false, 0, 0, {});
    fixture.controller.setStatusMessage(QStringLiteral("Ready"));
    QTRY_VERIFY(!label->isVisible());
    QTRY_VERIFY(operationStrip->property("title").toString() != movingStage);
    QVERIFY(!operationStrip->property("busy").toBool());
    QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
  }

  void terminalScanFailureRemainsVisibleDuringResultsReload()
  {
    const QString failure = QStringLiteral(
      "Scan failed: An excluded scope could not be revalidated after traversal; "
      "the previous index was preserved. Scope: C:/Users/tester/AppData/Local/Temp. "
      "Reason: scope identity changed or the path is unavailable. <literal diagnostic>");
    for (const bool initiallyIdle : {false, true})
    {
      UiFixture fixture;
      if (!initiallyIdle)
      {
        fixture.controller.setProgressState(128, 130);
        fixture.controller.setScanContract(6, 1, false, 0, 0, 0, 0);
        fixture.controller.setFinishedWhileResultsReloading();
      }
      fixture.controller.setStatusMessage(failure);
      // ScanTerminationReason::Error is 9 in the shared controller contract.
      fixture.controller.setScanTerminationReason(9);
      fixture.controller.setShowingPreviousResults(true);

      QQuickWindow* window = fixture.load();
      QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
      window->show();
      QObject* operationStrip = findRequired(window, "operationStrip");
      QObject* detailsButton = findRequired(window, "operationStripDetailsButton");
      QObject* detailsDialog = findRequired(window, "scanDetailsDialog");
      QObject* copyButton = findRequired(window, "copyScanDiagnosticsButton");
      auto* failureCard = qobject_cast<QQuickItem*>(findRequired(window, "scanTerminalFailureCard"));
      auto* failureText = qobject_cast<QQuickItem*>(findRequired(window, "scanTerminalFailureText"));
      QVERIFY(operationStrip != nullptr);
      QVERIFY(detailsButton != nullptr);
      QVERIFY(detailsDialog != nullptr);
      QVERIFY(copyButton != nullptr);
      QVERIFY(failureCard != nullptr);
      QVERIFY(failureText != nullptr);
      QTRY_COMPARE(operationStrip->property("title").toString(), QStringLiteral("Scan failed"));
      QTRY_COMPARE(operationStrip->property("detail").toString(),
        QStringLiteral("Your earlier results are still here. See Details."));
      QCOMPARE(operationStrip->property("busy").toBool(), !initiallyIdle);
      QTRY_VERIFY(detailsButton->property("visible").toBool());
      QVERIFY(QMetaObject::invokeMethod(detailsButton, "clicked"));
      QTRY_VERIFY(detailsDialog->property("visible").toBool());
      QTRY_VERIFY(failureCard->isVisible());
      QTRY_COMPARE(failureText->property("text").toString(), failure);
      QCOMPARE(failureText->property("textFormat").toInt(), 0); // Text.PlainText
      if (!initiallyIdle)
        QVERIFY(detailsDialog->property("hasStructuredContent").toBool());
      for (const int width : {360, 520, 820})
      {
        detailsDialog->setProperty("width", width);
        QTRY_VERIFY(failureText->width() > 0.0);
        QTRY_VERIFY(itemRectIn(failureText, failureCard).right() <= failureCard->width() + 1.0);
        QTRY_VERIFY(itemRectIn(failureText, failureCard).bottom() <= failureCard->height() + 1.0);
        QVERIFY(!failureText->property("truncated").toBool());
        QVERIFY(failureText->property("lineCount").toInt() > 1);
      }
      fixture.controller.setIdleState();
      QTRY_COMPARE(operationStrip->property("title").toString(), QStringLiteral("Scan failed"));
      QTRY_COMPARE(detailsDialog->property("terminalFailureText").toString(), failure);
      QVERIFY(QMetaObject::invokeMethod(copyButton, "clicked"));
      QCOMPARE(fixture.controller.capturedClipboardText().count(failure), 1);

      // The title stays constant if a late Idle status adds diagnostic detail.
      const QString updatedFailure = failure + QStringLiteral(" Native error: 5.");
      fixture.controller.setStatusMessage(updatedFailure);
      QTRY_COMPARE(detailsDialog->property("terminalFailureText").toString(), updatedFailure);
      fixture.controller.setStatusMessage(QStringLiteral("Ready"));
      QTRY_VERIFY(operationStrip->property("title").toString() != QStringLiteral("Scan failed"));
      QTRY_COMPARE(detailsDialog->property("terminalFailureText").toString(), updatedFailure);
      QVERIFY(QMetaObject::invokeMethod(copyButton, "clicked"));
      QCOMPARE(fixture.controller.capturedClipboardText().count(updatedFailure), 1);

      // A later scan has its own diagnostic history, even before the termination reason and other
      // controller notifications have finished resetting.
      fixture.controller.setScanning(true);
      QTRY_VERIFY(detailsDialog->property("terminalFailureText").toString().isEmpty());
      QTRY_VERIFY(!failureCard->isVisible());
      QVERIFY(!detailsDialog->property("diagnosticText").toString().contains(failure));
      fixture.controller.setScanTerminationReason(0);
      fixture.controller.setIdleState();
      QTRY_VERIFY(detailsDialog->property("terminalFailureText").toString().isEmpty());
      QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
    }
  }

  void bufferedStageRowsDoNotClaimTheWriterIsBlocking()
  {
    UiFixture fixture;
    fixture.controller.setProgressState(100, 400);
    // Stage rows can be pending while discovery/validation is still moving, so they don't prove
    // that the SQLite writer is the bottleneck. The strip may say that progress is being saved only
    // with an explicit wait reason or a committing slot.
    fixture.controller.setProperty("scanStageRowsPending", QVariant::fromValue<qint64>(32));
    fixture.controller.setTypedPipelineTelemetry(
      0,
      0,
      0,
      {},
      0,
      9,
      0);
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    QObject* operationStrip = findRequired(window, "operationStrip");
    QVERIFY(operationStrip != nullptr);
    const QString detail = operationStrip->property("detail").toString();
    QVERIFY2(!detail.contains(QStringLiteral("Saving progress")), qPrintable(detail));
  }

  void scanStartPreparationLabelDoesNotMaskTerminalBlocker()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();

    QObject* startButton = findRequired(window, "startScanButton");
    QObject* mediaFilterAll = findRequired(window, "mediaFilterAllButton");
    QObject* mediaFilterPhotos = findRequired(window, "mediaFilterPhotosButton");
    QObject* mediaFilterVideos = findRequired(window, "mediaFilterVideosButton");
    QVERIFY(mediaFilterAll != nullptr);
    QVERIFY(mediaFilterPhotos != nullptr);
    QVERIFY(mediaFilterVideos != nullptr);
    QObject* operationStrip = findRequired(window, "operationStrip");
    QVERIFY(startButton != nullptr);
    QVERIFY(operationStrip != nullptr);

    // ScanStartPhase is Idle, Requested, StoppingMaintenance, Repairing,
    // WaitingForResults, Dispatching, Blocked.  Only the five active
    // preparation phases may replace the action label.
    for (int phase = 1; phase <= 5; ++phase)
    {
      fixture.controller.setScanStartState(
        phase, false, QStringLiteral("Preparing scan phase %1.").arg(phase));
      QTRY_COMPARE(startButton->property("text").toString(), QStringLiteral("Preparing scan..."));
      QVERIFY(!startButton->property("enabled").toBool());
      QVERIFY(!mediaFilterAll->property("enabled").toBool());
      QVERIFY(!mediaFilterPhotos->property("enabled").toBool());
      QVERIFY(!mediaFilterVideos->property("enabled").toBool());
      QCOMPARE(
        startButton->property("accessibleDescription").toString(),
        QStringLiteral("Preparing scan phase %1.").arg(phase));
      QCOMPARE(
        operationStrip->property("detail").toString(),
        QStringLiteral("Preparing scan phase %1.").arg(phase));
    }

    // A terminal rejection ends preparation. The controller may accept a fresh request, so the
    // normal action label and enabled state must come back while the rejection text stays
    // accessible and visible.
    const QString blockReason = QStringLiteral("The scan could not be started for this configuration.");
    fixture.controller.setScanStartState(6, true, blockReason);
    QTRY_COMPARE(startButton->property("text").toString(), QStringLiteral("Start scan"));
    QTRY_VERIFY(startButton->property("enabled").toBool());
    QTRY_VERIFY(mediaFilterAll->property("enabled").toBool());
    QTRY_VERIFY(mediaFilterPhotos->property("enabled").toBool());
    QTRY_VERIFY(mediaFilterVideos->property("enabled").toBool());
    QCOMPARE(startButton->property("accessibleDescription").toString(), blockReason);
    QTRY_COMPARE(operationStrip->property("title").toString(), QStringLiteral("Can't start scan"));
    QTRY_COMPARE(operationStrip->property("detail").toString(), blockReason);

    fixture.controller.setScanContract(0, 3, false, 0, 0, 0, 0);
    fixture.controller.setScanStartState(6, true, blockReason);
    QTRY_COMPARE(
      startButton->property("text").toString(), QStringLiteral("Rescan folders"));
    QCOMPARE(startButton->property("accessibleDescription").toString(), blockReason);

    // If a legacy/rejected callback gives no reason, keep the normal action and show a clear
    // fallback message. Don't claim that preparation is still running.
    fixture.controller.setScanContract(0, 0, false, 0, 0, 0, 0);
    fixture.controller.setScanStartState(6, true);
    QTRY_COMPARE(startButton->property("text").toString(), QStringLiteral("Start scan"));
    QTRY_VERIFY(startButton->property("enabled").toBool());
    QCOMPARE(
      startButton->property("accessibleDescription").toString(),
      QStringLiteral("Scan all your folders for duplicates"));
    QTRY_COMPARE(
      operationStrip->property("detail").toString(),
      QStringLiteral("Scan could not be started. Try again."));

    // A rejected request can still be non-retryable because another gate is active. That is
    // separate from the terminal label state.
    fixture.controller.setScanStartState(6, false, blockReason);
    QTRY_VERIFY(!startButton->property("enabled").toBool());
    QTRY_COMPARE(startButton->property("text").toString(), QStringLiteral("Start scan"));
    QCOMPARE(startButton->property("accessibleDescription").toString(), blockReason);
  }

  void scanDetailsRetainRawDiagnosticsAndKeepTheStripCompact()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();

    const QLocale locale = QLocale::system();
    const auto exactDigits = [&locale](QString value) {
      return value.remove(locale.groupSeparator());
    };
    const QString exactLargeCount = fixture.controller.formatCountForUi(2'000'000'001);
    QCOMPARE(exactDigits(exactLargeCount), QStringLiteral("2000000001"));
    QVERIFY(!exactLargeCount.contains(QStringLiteral("e+"), Qt::CaseInsensitive));
    QCOMPARE(
      exactDigits(fixture.controller.formatCountForUi(std::numeric_limits<qint64>::max())),
      QStringLiteral("9223372036854775807"));

    QObject* operationStrip = findRequired(window, "operationStrip");
    QObject* detailsButton = findRequired(window, "operationStripDetailsButton");
    QObject* detailsDialog = findRequired(window, "scanDetailsDialog");
    QObject* detailsFlickable = findRequired(window, "scanDetailsFlickable");
    QObject* latestCommitCard = findRequired(window, "latestCommittedResultCard");
    QObject* copyButton = findRequired(window, "copyScanDiagnosticsButton");
    QVERIFY(operationStrip != nullptr);
    QVERIFY(detailsButton != nullptr);
    QVERIFY(detailsDialog != nullptr);
    QVERIFY(detailsFlickable != nullptr);
    QVERIFY(latestCommitCard != nullptr);
    QVERIFY(copyButton != nullptr);

    fixture.controller.setScanning(true);
    fixture.controller.setScanContract(1, 1, false, 2'000'000'001, 11, 0, 0);
    fixture.controller.setCurrentDirectoryProgress(
      QStringLiteral("C:/private/diagnostics/raw-path"), 123'456, 78'901);
    fixture.controller.setLastScanCommitSummary(
      QStringLiteral("Scan commit: 256 new validated results."));
    const QString sharedWaitReason = QStringLiteral("Waiting for the ordered database writer.");
    fixture.controller.setTypedPipelineTelemetry(6, 3, 1, sharedWaitReason, 0, 80, 2'048);
    fixture.controller.setScanPlateauReason(sharedWaitReason);
    QVariantList volumeRows;
    for (int index = 0; index < 8; ++index)
    {
      volumeRows.push_back(QVariantMap{
        {QStringLiteral("label"), QStringLiteral("%1:/").arg(QChar(u'C' + index))},
        {QStringLiteral("journalFallbackReason"),
         index == 0 ? QStringLiteral("native_error=5 raw journal diagnostic")
                    : QStringLiteral("native_error=%1 fixture diagnostic").arg(index + 5)},
        {QStringLiteral("lastProgressSecondsAgo"), index + 2},
      });
    }
    fixture.controller.setProgressBreakdown(
      {},
      volumeRows);

    QTRY_VERIFY(detailsButton->property("visible").toBool());
    const QString compactDetail = operationStrip->property("detail").toString();
    // Folder counts are diagnostics; large counts must still format exactly.
    QVERIFY2(!compactDetail.contains(QStringLiteral("directories")), qPrintable(compactDetail));
    QVERIFY(!compactDetail.contains(QStringLiteral("pending")));
    QTRY_VERIFY(detailsDialog->property("diagnosticText")
                  .toString()
                  .contains(exactLargeCount + QStringLiteral(" directories completed")));
    QVERIFY(!detailsDialog->property("diagnosticText")
               .toString()
               .contains(QStringLiteral("e+"), Qt::CaseInsensitive));
    QVERIFY(!compactDetail.contains(QStringLiteral("e+"), Qt::CaseInsensitive));
    QVERIFY(!compactDetail.contains(QStringLiteral("C:/private/diagnostics/raw-path")));
    QVERIFY(!operationStrip->property("secondaryDetail")
               .toString()
               .contains(QStringLiteral("native_error=5")));

    QVERIFY(QMetaObject::invokeMethod(detailsButton, "clicked"));
    QTRY_VERIFY(detailsDialog->property("visible").toBool());
    QTRY_VERIFY(latestCommitCard->property("visible").toBool());
    QTRY_VERIFY(detailsDialog->property("diagnosticText")
                  .toString()
                  .contains(QStringLiteral("C:/private/diagnostics/raw-path")));
    QVERIFY(detailsDialog->property("diagnosticText")
              .toString()
              .contains(QStringLiteral("native_error=5 raw journal diagnostic")));
    QObject* technicalDetailsButton = findRequired(window, "volumeTechnicalDetailsButton");
    QObject* pipelineWaitDetails = findRequired(window, "scanDetailsPipelineWaitDetails");
    QVERIFY(technicalDetailsButton != nullptr);
    QVERIFY(pipelineWaitDetails != nullptr);
    QCOMPARE(pipelineWaitDetails->property("text").toString(), sharedWaitReason);
    const qreal maximumContentY = qMax<qreal>(
      0,
      detailsFlickable->property("contentHeight").toReal()
        - detailsFlickable->property("height").toReal());
    QVERIFY(maximumContentY > 0);
    detailsFlickable->setProperty("contentY", maximumContentY / 2.0);
    QVERIFY(QMetaObject::invokeMethod(detailsFlickable, "captureAnchor"));
    const qreal middleAnchor = detailsFlickable->property("contentY").toReal();
    QVERIFY(QMetaObject::invokeMethod(technicalDetailsButton, "clicked"));
    QCoreApplication::processEvents();
    QTRY_COMPARE(
      technicalDetailsButton->property("text").toString(), QStringLiteral("Hide technical details"));
    QVariantMap refreshedFirstVolume = volumeRows.front().toMap();
    refreshedFirstVolume.insert(QStringLiteral("lastProgressSecondsAgo"), 99);
    volumeRows[0] = refreshedFirstVolume;
    fixture.controller.setProgressBreakdown({}, volumeRows);
    QTRY_VERIFY(
      (technicalDetailsButton = findRequired(window, "volumeTechnicalDetailsButton")) != nullptr);
    QTRY_COMPARE(
      technicalDetailsButton->property("text").toString(), QStringLiteral("Hide technical details"));
    QVERIFY(qAbs(detailsFlickable->property("contentY").toReal() - middleAnchor) <= 2.0);

    const qreal expandedBottom = qMax<qreal>(
      0,
      detailsFlickable->property("contentHeight").toReal()
        - detailsFlickable->property("height").toReal());
    detailsFlickable->setProperty("contentY", expandedBottom);
    QVERIFY(QMetaObject::invokeMethod(detailsFlickable, "captureAnchor"));
    QVERIFY(QMetaObject::invokeMethod(technicalDetailsButton, "clicked"));
    QCoreApplication::processEvents();
    QTRY_VERIFY(
      qAbs(
        detailsFlickable->property("contentY").toReal()
        - qMax<qreal>(
          0,
          detailsFlickable->property("contentHeight").toReal()
            - detailsFlickable->property("height").toReal()))
      <= 2.0);
    QVERIFY(QMetaObject::invokeMethod(copyButton, "clicked"));
    QTRY_VERIFY(
      fixture.controller.capturedClipboardText().contains(
        QStringLiteral("C:/private/diagnostics/raw-path")));

    QVERIFY(QMetaObject::invokeMethod(detailsDialog, "close"));
    fixture.controller.setProgressBreakdown({}, {});
    fixture.controller.setScanning(false);
    fixture.controller.setScanContract(0, 1, false, 2'000'000'001, 11, 0, 0);
    // After a normal scan finishes with Ready status, the top OperationStrip hides, and its
    // diagnostics are still reachable from Health -> Scan details.
    QTRY_VERIFY(!operationStrip->property("visible").toBool());
    QObject* navHealth = findRequired(window, "navHealthButton");
    QObject* openDetailsButton = findRequired(window, "healthOpenScanDetailsButton");
    QVERIFY(navHealth != nullptr);
    QVERIFY(openDetailsButton != nullptr);
    QVERIFY(QMetaObject::invokeMethod(navHealth, "click"));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 3);
    QVERIFY(QMetaObject::invokeMethod(openDetailsButton, "click"));
    QTRY_VERIFY(detailsDialog->property("visible").toBool());
    QTRY_VERIFY(
      detailsDialog->property("diagnosticText")
        .toString()
        .contains(QStringLiteral("C:/private/diagnostics/raw-path")));
    QVERIFY(detailsDialog->property("diagnosticText")
              .toString()
              .contains(QStringLiteral("native_error=5 raw journal diagnostic")));
    // The empty reset before the stop keeps the volume cards and their copied details.
    QCOMPARE(detailsDialog->property("volumeRows").toList().size(), 8);
    // Mode and warning wording is not live progress: it survives the stop unchanged.
    QCOMPARE(detailsDialog->property("volumeRows").toList().constFirst().toMap().value(
               QStringLiteral("summary")).toString(),
             QStringLiteral("Checking every folder (slower)"));
    QVERIFY(detailsDialog->property("diagnosticText")
              .toString()
              .contains(QStringLiteral("Volume technical details")));

    // During active checking, throughput, pending work and remaining counts
    // are diagnostics only; the compact strip shows plain progress.
    QVERIFY(QMetaObject::invokeMethod(detailsDialog, "close"));
    fixture.controller.setScanning(true);
    fixture.controller.setProgressState(64, 300);
    fixture.controller.setScanTelemetry(64, 60, 4, 0, 24.0, 0.0, 0.0);
    fixture.controller.setScanContract(2, 1, false, 2'000'000'001, 11, 0, 0);
    QTRY_COMPARE(operationStrip->property("title").toString(), QStringLiteral("Scanning"));
    QTRY_VERIFY(detailsDialog->property("diagnosticText")
                  .toString()
                  .contains(QStringLiteral("24.0 files/s")));
    const QString activeCompactDetail = operationStrip->property("detail").toString();
    QVERIFY2(activeCompactDetail.contains(QStringLiteral("files")), qPrintable(activeCompactDetail));
    for (const QString& diagnosticOnly :
         {QStringLiteral("files/s"), QStringLiteral("pending"), QStringLiteral("remaining")})
      QVERIFY2(!activeCompactDetail.contains(diagnosticOnly, Qt::CaseInsensitive),
               qPrintable(activeCompactDetail));
  }

  void scanDetailsCheckedCardKeepsCountVisibleWhilePlanContextWraps()
  {
    UiFixture fixture;
    fixture.controller.setProgressState(4'865, 446'565);
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();

    QObject* detailsButton = findRequired(window, "operationStripDetailsButton");
    QObject* detailsDialog = findRequired(window, "scanDetailsDialog");
    QVERIFY(detailsButton != nullptr);
    QVERIFY(detailsDialog != nullptr);
    QTRY_VERIFY(detailsButton->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(detailsButton, "clicked"));

    auto* checkedCard = qobject_cast<QQuickItem*>(
      findRequired(window, "scanDetailsCheckedCard"));
    auto* checkedValue = qobject_cast<QQuickItem*>(
      findRequired(window, "scanDetailsCheckedValue"));
    auto* checkedDetail = qobject_cast<QQuickItem*>(
      findRequired(window, "scanDetailsCheckedDetail"));
    auto* groupsCard = qobject_cast<QQuickItem*>(
      findRequired(window, "scanDetailsDuplicateGroupsCard"));
    QVERIFY(checkedCard != nullptr);
    QVERIFY(checkedValue != nullptr);
    QVERIFY(checkedDetail != nullptr);
    QVERIFY(groupsCard != nullptr);
    QTRY_VERIFY(checkedCard->isVisible() && checkedCard->width() > 0.0
                && checkedCard->height() >= 82.0 && checkedDetail->width() > 0.0
                && checkedDetail->height() > 0.0);
    QTRY_COMPARE(
      checkedValue->property("text").toString(),
      fixture.controller.formatCountForUi(4'865));
    QVERIFY(!checkedValue->property("text").toString().contains(
      QStringLiteral("at least"), Qt::CaseInsensitive));
    QVERIFY(checkedDetail->property("text").toString().contains(
      QStringLiteral("At least")));
    QVERIFY(checkedDetail->property("text").toString().contains(
      QStringLiteral("counting")));
    QVERIFY(checkedCard->height() >= 82.0);
    const QPointF detailTop = checkedDetail->mapToItem(checkedCard, QPointF(0, 0));
    QVERIFY(detailTop.y() >= 0.0);
    // The dialog may still be opening; the settled card must fit its detail.
    QTRY_VERIFY(checkedDetail->mapToItem(checkedCard, QPointF(0, checkedDetail->height())).y()
                <= checkedCard->height());

    fixture.controller.setScanDiscoveredCandidates(9'000'000'000'000'000);
    // Overview telemetry replaces the Repeater model and so its delegates. Never keep a raw item
    // across a model update.
    const auto refreshCheckedItems = [&]() {
      checkedCard = qobject_cast<QQuickItem*>(findRequired(window, "scanDetailsCheckedCard"));
      checkedValue = qobject_cast<QQuickItem*>(findRequired(window, "scanDetailsCheckedValue"));
      checkedDetail = qobject_cast<QQuickItem*>(findRequired(window, "scanDetailsCheckedDetail"));
      groupsCard = qobject_cast<QQuickItem*>(findRequired(window, "scanDetailsDuplicateGroupsCard"));
      return checkedCard != nullptr && checkedValue != nullptr && checkedDetail != nullptr
             && groupsCard != nullptr;
    };
    const auto refreshCheckedCardLayout = [&]() {
      if (!refreshCheckedItems())
        return false;
      return checkedCard->isVisible() && checkedCard->width() > 0.0
             && checkedCard->height() >= 82.0 && checkedDetail->width() > 0.0
             && checkedDetail->height() > 0.0;
    };
    QCoreApplication::processEvents();
    QTRY_VERIFY(refreshCheckedCardLayout());
    for (const int width : {360, 520, 820})
    {
      QVERIFY(detailsDialog->setProperty("width", width));
      QCoreApplication::processEvents();
      QTRY_VERIFY(refreshCheckedCardLayout());
      QTRY_VERIFY(checkedDetail->mapToItem(
                    checkedCard, QPointF(checkedDetail->width(), checkedDetail->height())).y()
                  <= checkedCard->height());
      QVERIFY(!checkedDetail->property("truncated").toBool());
      QVERIFY(checkedDetail->mapToItem(
                checkedCard, QPointF(checkedDetail->width(), 0)).x()
              <= checkedCard->width());
      QCOMPARE(checkedValue->property("text").toString(),
               fixture.controller.formatCountForUi(4'865));
      if (width >= 520)
      {
        QTRY_VERIFY(qAbs(checkedCard->y() - groupsCard->y()) <= 1.0);
        QTRY_VERIFY(qAbs(checkedCard->height() - groupsCard->height()) <= 1.0);
      }
    }

    // Once discovery closes, only the secondary context changes. The primary checked count stays
    // stable and readable on its own.
    fixture.controller.setProperty(
      "scanPlannedTotal", QVariant::fromValue<qint64>(500'000));
    fixture.controller.setProperty("scanPlannedTotalFinal", true);
    fixture.controller.setProperty(
      "scanRemainingKnown", QVariant::fromValue<qint64>(495'135));
    QCoreApplication::processEvents();
    QTRY_VERIFY(refreshCheckedCardLayout());
    QTRY_COMPARE(
      checkedValue->property("text").toString(),
      fixture.controller.formatCountForUi(4'865));
    QTRY_COMPARE(
      checkedDetail->property("text").toString(),
      QStringLiteral("of ") + fixture.controller.formatCountForUi(500'000)
        + QStringLiteral(" files"));
    // Repeater delegates are replaced when the plan closes. In a Release build the new delegate can
    // be found one event turn before GridLayout gives it a geometry, so wait for the layout before
    // checking the readable two-line card.
    QVERIFY(checkedCard->height() >= 82.0);
  }

  void scanDetailsKeepsLongTerminalReasonOutOfHeading()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QObject* detailsDialog = findRequired(window, "scanDetailsDialog");
    QVERIFY(detailsDialog != nullptr);
    const QString reason = QStringLiteral(
      "Partial coverage saved. The next scan batch cannot currently be admitted. ")
      + QStringLiteral("Detailed storage admission diagnostics. ").repeated(20);
    QVERIFY(detailsDialog->setProperty("scanTitle", reason));
    QVERIFY(detailsDialog->setProperty("diagnosticText", reason));
    for (const int width : {360, 520, 820})
    {
      QVERIFY(detailsDialog->setProperty("width", width));
      QCOMPARE(detailsDialog->property("title").toString(), QStringLiteral("Scan details"));
      QCOMPARE(detailsDialog->property("diagnosticText").toString(), reason);
    }
    QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
  }

  void scanDetailsShowsPerVolumeValidatorTelemetryWithoutLeakingIntoTheStrip()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    fixture.controller.setScanning(true);
    fixture.controller.setScanContract(2, 1, false, 42, 8, 0, 0);
    const QString longDecisionReason =
      QStringLiteral("trial: improving window 1 of 2 · ")
      + QStringLiteral("bounded validator telemetry detail. ").repeated(32);
    fixture.controller.setProgressBreakdown(
      {},
      {QVariantMap{
        {QStringLiteral("label"), QStringLiteral("I:/")},
        {QStringLiteral("state"), QStringLiteral("normal")},
        {QStringLiteral("metadataValidationLimit"), 6},
        {QStringLiteral("metadataValidationBestLimit"), 4},
        {QStringLiteral("activeMetadataValidations"), 3},
        {QStringLiteral("queuedValidations"), 12},
        {QStringLiteral("metadataValidationTrialActive"), true},
        {QStringLiteral("metadataValidationTelemetryAvailable"), true},
        {QStringLiteral("metadataValidationDecisionReason"), longDecisionReason},
      }});

    QObject* operationStrip = findRequired(window, "operationStrip");
    QObject* detailsButton = findRequired(window, "operationStripDetailsButton");
    QVERIFY(operationStrip != nullptr);
    QVERIFY(detailsButton != nullptr);
    QTRY_VERIFY(detailsButton->property("visible").toBool());
    QVERIFY(!operationStrip->property("detail").toString().contains(
      QStringLiteral("Validator decision")));
    QVERIFY(QMetaObject::invokeMethod(detailsButton, "clicked"));

    QObject* detailsDialog = findRequired(window, "scanDetailsDialog");
    QObject* technicalDetailsButton = findRequired(window, "volumeTechnicalDetailsButton");
    auto* volumeCard = qobject_cast<QQuickItem*>(findRequired(window, "volumeDiagnosticCard"));
    QVERIFY(detailsDialog != nullptr);
    QVERIFY(technicalDetailsButton != nullptr);
    QVERIFY(volumeCard != nullptr);
    QTRY_VERIFY(detailsDialog->property("visible").toBool());
    QTRY_VERIFY(technicalDetailsButton->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(technicalDetailsButton, "clicked"));

    QTRY_VERIFY(detailsDialog->property("diagnosticText").toString().contains(
      QStringLiteral("Metadata validators: 3 active · 12 queued · limit 6 · best 4")));
    QVERIFY(detailsDialog->property("diagnosticText").toString().contains(
      QStringLiteral("Validator limit trial in progress")));
    QVERIFY(detailsDialog->property("diagnosticText").toString().contains(
      QStringLiteral("Validator decision: trial: improving window 1 of 2")));
    QVERIFY(QMetaObject::invokeMethod(findRequired(window, "copyScanDiagnosticsButton"), "clicked"));
    QVERIFY(fixture.controller.capturedClipboardText().contains(
      QStringLiteral("Metadata validators: 3 active · 12 queued · limit 6 · best 4")));

    QQuickItem* technicalDetailsText = nullptr;
    const auto findTechnicalDetailsText = [&]() {
      for (QQuickItem* item : volumeCard->findChildren<QQuickItem*>())
      {
        if (item->property("text").toString().startsWith(QStringLiteral("Metadata validators:")))
          return item;
      }
      return static_cast<QQuickItem*>(nullptr);
    };
    QTRY_VERIFY_WITH_TIMEOUT(
      (technicalDetailsText = findTechnicalDetailsText()) != nullptr, 2000);
    QVERIFY(detailsDialog->setProperty("width", 360));
    QCoreApplication::processEvents();
    QTRY_VERIFY(technicalDetailsText->isVisible() && technicalDetailsText->width() > 0.0);
    const QRectF textRect = itemRectIn(technicalDetailsText, volumeCard);
    QVERIFY(textRect.left() >= -1.0);
    QVERIFY(textRect.right() <= volumeCard->width() + 1.0);
    QVERIFY(textRect.bottom() <= volumeCard->height() + 1.0);

    // A terminal/current packet can lose its scheduler snapshot. The UI must not keep the old
    // active/trial values or silently show them as current. It should show the unavailable state in
    // Advanced details only.
    fixture.controller.setProgressBreakdown(
      {},
      {QVariantMap{
        {QStringLiteral("label"), QStringLiteral("I:/")},
        {QStringLiteral("state"), QStringLiteral("complete")},
        {QStringLiteral("metadataValidationTelemetryAvailable"), false},
        {QStringLiteral("metadataValidationLimit"), 0},
        {QStringLiteral("metadataValidationBestLimit"), 0},
        {QStringLiteral("activeMetadataValidations"), 0},
        {QStringLiteral("queuedValidations"), 0},
        {QStringLiteral("metadataValidationTrialActive"), false},
        {QStringLiteral("metadataValidationDecisionReason"), QString{}},
      }});
    QTRY_VERIFY(detailsDialog->property("diagnosticText").toString().contains(
      QStringLiteral("Metadata validator telemetry unavailable")));
    QVERIFY(!detailsDialog->property("diagnosticText").toString().contains(
      QStringLiteral("3 active")));
    QVERIFY(!operationStrip->property("detail").toString().contains(
      QStringLiteral("Metadata validator telemetry unavailable")));
  }

  void scanDetailsMarksPausedRatesAsLastActive()
  {
    UiFixture fixture;
    const QString expectedHashRate = QLocale().toString(128.0, 'f', 1) + QStringLiteral(" MiB/s");
    const QString expectedDeviceRate = QLocale().toString(144.0, 'f', 1) + QStringLiteral(" MiB/s");
    const QString activeWait =
      QStringLiteral("Saving the sealed Head slot while Prepared validation continues.");
    const QString historicalWait = QStringLiteral("Last active state: ") + activeWait;
    fixture.controller.setProgressState(64, 200);
    fixture.controller.setScanTelemetry(
      64, 60, 4, 32 * 1024 * 1024, 11.5, 128.0, 144.0);
    fixture.controller.setTypedPipelineTelemetry(6, 3, 1, activeWait, 0, 80, 64);

    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();

    QObject* detailsButton = findRequired(window, "operationStripDetailsButton");
    QObject* detailsDialog = findRequired(window, "scanDetailsDialog");
    QVERIFY(detailsButton != nullptr);
    QVERIFY(detailsDialog != nullptr);
    QTRY_VERIFY(detailsButton->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(detailsButton, "clicked"));
    QTRY_VERIFY(detailsDialog->property("visible").toBool());
    QCOMPARE(detailsDialog->property("showTechnicalDetails").toBool(), false);
    QObject* technicalToggle = findRequired(window, "scanDetailsTechnicalDetailsToggle");
    QVERIFY(technicalToggle != nullptr);
    QVERIFY(QMetaObject::invokeMethod(technicalToggle, "clicked"));
    QTRY_VERIFY(detailsDialog->property("showTechnicalDetails").toBool());

    auto* pipelineHeading = qobject_cast<QQuickItem*>(
      findRequired(window, "scanDetailsPipelineHeading"));
    auto* pipelineWait = qobject_cast<QQuickItem*>(
      findRequired(window, "scanDetailsPipelineWaitDetails"));
    QVERIFY(pipelineHeading != nullptr);
    QVERIFY(pipelineWait != nullptr);
    QTRY_COMPARE(pipelineHeading->property("text").toString(),
                 QStringLiteral("Technical details"));
    QTRY_COMPARE(pipelineWait->property("text").toString(), activeWait);

    QPointer<QQuickItem> hashCard;
    QPointer<QQuickItem> hashLabel;
    QPointer<QQuickItem> hashValue;
    QPointer<QQuickItem> deviceCard;
    QPointer<QQuickItem> deviceLabel;
    QPointer<QQuickItem> deviceValue;
    const auto refreshRateItems = [&]() {
      hashCard = qobject_cast<QQuickItem*>(
        findRequired(window, "scanDetailsHashThroughputCard"));
      hashLabel = qobject_cast<QQuickItem*>(
        findRequired(window, "scanDetailsHashThroughputLabel"));
      hashValue = qobject_cast<QQuickItem*>(
        findRequired(window, "scanDetailsHashThroughputValue"));
      deviceCard = qobject_cast<QQuickItem*>(
        findRequired(window, "scanDetailsDeviceThroughputCard"));
      deviceLabel = qobject_cast<QQuickItem*>(
        findRequired(window, "scanDetailsDeviceThroughputLabel"));
      deviceValue = qobject_cast<QQuickItem*>(
        findRequired(window, "scanDetailsDeviceThroughputValue"));
      return hashCard != nullptr && hashLabel != nullptr && hashValue != nullptr
             && deviceCard != nullptr && deviceLabel != nullptr && deviceValue != nullptr;
    };
    QTRY_VERIFY(refreshRateItems());
    QTRY_COMPARE(hashLabel->property("text").toString(), QStringLiteral("Hash throughput"));
    QTRY_COMPARE(
      deviceLabel->property("text").toString(), QStringLiteral("Last sampled read rate"));
    QAccessibleInterface* deviceAccessible =
      QAccessible::queryAccessibleInterface(deviceCard);
    QVERIFY(deviceAccessible != nullptr);
    const QString deviceDescription = deviceAccessible->text(QAccessible::Description);
    QVERIFY(deviceDescription.contains(QStringLiteral("buffered ReadFile samples")));
    QVERIFY(deviceDescription.contains(QStringLiteral("excludes CPU gaps")));
    QVERIFY(deviceDescription.contains(QStringLiteral("not physical-disk utilization")));
    QCOMPARE(hashValue->property("text").toString(), expectedHashRate);
    QCOMPARE(deviceValue->property("text").toString(), expectedDeviceRate);

    fixture.controller.setScanPauseStateForTesting(1);
    QTRY_COMPARE(pipelineHeading->property("text").toString(),
                 QStringLiteral("Technical details (last active)"));
    QTRY_COMPARE(pipelineWait->property("text").toString(), historicalWait);
    QTRY_VERIFY(refreshRateItems());
    QTRY_COMPARE(
      hashLabel->property("text").toString(),
      QStringLiteral("Hash throughput (last active)"));
    QTRY_COMPARE(
      deviceLabel->property("text").toString(),
      QStringLiteral("Last sampled read rate (last active)"));
    QCOMPARE(hashValue->property("text").toString(), expectedHashRate);
    QCOMPARE(deviceValue->property("text").toString(), expectedDeviceRate);

    fixture.controller.setScanPauseStateForTesting(2);
    QTRY_COMPARE(pipelineWait->property("text").toString(), historicalWait);
    auto* pipelineAccessible = QAccessible::queryAccessibleInterface(pipelineWait);
    QVERIFY(pipelineAccessible != nullptr);
    QCOMPARE(pipelineAccessible->text(QAccessible::Description), historicalWait);
    QVERIFY(detailsDialog->property("diagnosticText").toString().contains(activeWait));
    QVERIFY(!detailsDialog->property("diagnosticText").toString().contains(historicalWait));
    QTRY_VERIFY(refreshRateItems());
    QTRY_COMPARE(
      hashLabel->property("text").toString(),
      QStringLiteral("Hash throughput (last active)"));
    QTRY_COMPARE(
      deviceLabel->property("text").toString(),
      QStringLiteral("Last sampled read rate (last active)"));
    QCOMPARE(hashValue->property("text").toString(), expectedHashRate);
    QCOMPARE(deviceValue->property("text").toString(), expectedDeviceRate);

    // Resuming still uses the retained samples until fresh telemetry arrives.
    fixture.controller.setScanPauseStateForTesting(3);
    QTRY_COMPARE(pipelineWait->property("text").toString(), historicalWait);
    QTRY_VERIFY(refreshRateItems());
    QTRY_COMPARE(
      hashLabel->property("text").toString(),
      QStringLiteral("Hash throughput (last active)"));
    QTRY_COMPARE(
      deviceLabel->property("text").toString(),
      QStringLiteral("Last sampled read rate (last active)"));

    const auto readableRateCards = [&]() {
      if (!refreshRateItems() || !hashCard->isVisible() || !deviceCard->isVisible())
        return false;
      const auto cardIsReadable = [](QQuickItem* card, QQuickItem* label, QQuickItem* value) {
        if (card == nullptr || label == nullptr || value == nullptr
            || card->width() <= 0.0 || card->height() <= 0.0
            || label->width() <= 0.0 || value->width() <= 0.0)
          return false;
        const QRectF labelRect = itemRectIn(label, card);
        const QRectF valueRect = itemRectIn(value, card);
        const QRectF cardRect(QPointF(0, 0), QSizeF(card->width(), card->height()));
        return labelRect.left() >= -1.0 && labelRect.right() <= cardRect.right() + 1.0
               && labelRect.top() >= -1.0 && labelRect.bottom() <= cardRect.bottom() + 1.0
               && valueRect.left() >= -1.0 && valueRect.right() <= cardRect.right() + 1.0
               && valueRect.top() >= -1.0 && valueRect.bottom() <= cardRect.bottom() + 1.0
               && !labelRect.intersects(valueRect);
      };
      return cardIsReadable(hashCard, hashLabel, hashValue)
             && cardIsReadable(deviceCard, deviceLabel, deviceValue);
    };
    QVERIFY(detailsDialog->setProperty("width", 360));
    QTRY_VERIFY_WITH_TIMEOUT(readableRateCards(), 2000);
    for (const int width : {360, 520, 820})
    {
      QVERIFY(detailsDialog->setProperty("width", width));
      QTRY_VERIFY_WITH_TIMEOUT(readableRateCards(), 2000);
      QCOMPARE(hashLabel->property("text").toString(),
               QStringLiteral("Hash throughput (last active)"));
      QCOMPARE(deviceLabel->property("text").toString(),
               QStringLiteral("Last sampled read rate (last active)"));
      QCOMPARE(hashValue->property("text").toString(), expectedHashRate);
      QCOMPARE(deviceValue->property("text").toString(), expectedDeviceRate);
      const QRectF headingRect = itemRectIn(pipelineHeading, pipelineHeading->parentItem());
      QVERIFY(headingRect.left() >= -1.0);
      QVERIFY(headingRect.right() <= pipelineHeading->parentItem()->width() + 1.0);
      QVERIFY(pipelineHeading->height() + 1.0
              >= pipelineHeading->property("contentHeight").toReal());
    }

    // A paused controller has no compact live-wait fallback. Resuming may bring back "Checking
    // files" from the kept validator state.
    fixture.controller.setScanPauseStateForTesting(2);
    fixture.controller.setTypedPipelineTelemetry(6, 3, 0, {}, 0, 81, 64);
    QTRY_VERIFY(!pipelineWait->isVisible());
    fixture.controller.setTypedPipelineTelemetry(6, 3, 1, activeWait, 0, 82, 64);
    QTRY_VERIFY(pipelineWait->isVisible());
    fixture.controller.setScanPauseStateForTesting(0);
    QTRY_COMPARE(pipelineHeading->property("text").toString(),
                 QStringLiteral("Technical details"));
    QTRY_COMPARE(pipelineWait->property("text").toString(), activeWait);
    QTRY_VERIFY(refreshRateItems());
    QTRY_COMPARE(hashLabel->property("text").toString(), QStringLiteral("Hash throughput"));
    QTRY_COMPARE(
      deviceLabel->property("text").toString(), QStringLiteral("Last sampled read rate"));
    QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
  }

  void scanDetailsCommitOverlapRequiresValidCompletedCommit()
  {
    UiFixture fixture;
    fixture.controller.setProgressState(64, 200);
    fixture.controller.setRollingPipelineTelemetry(
      7,
      QStringLiteral("committed"),
      8,
      QStringLiteral("validating"),
      32,
      42,
      0,
      4096,
      0,
      0,
      0.0,
      0,
      0,
      {},
      false,
      0);
    fixture.controller.setRollingCommitOverlapPercentForTesting(0.0);

    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();

    QObject* detailsButton = findRequired(window, "operationStripDetailsButton");
    QObject* detailsDialog = findRequired(window, "scanDetailsDialog");
    auto* overlapSummary = qobject_cast<QQuickItem*>(
      findRequired(window, "scanDetailsCommitOverlapSummary"));
    QVERIFY(detailsButton != nullptr);
    QVERIFY(detailsDialog != nullptr);
    QVERIFY(overlapSummary != nullptr);
    QTRY_VERIFY(detailsButton->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(detailsButton, "clicked"));
    QTRY_VERIFY(detailsDialog->property("visible").toBool());

    // AppController reports 0.0 on purpose until a Head commit has completed. That default is no
    // evidence of a zero-overlap save.
    QTRY_VERIFY(!overlapSummary->property("hasCoverage").toBool());
    QVERIFY(!overlapSummary->property("text").toString().contains(
      QStringLiteral("Last overlap:")));

    fixture.controller.setRollingPipelineTelemetry(
      7,
      QStringLiteral("committed"),
      8,
      QStringLiteral("validating"),
      32,
      42,
      0,
      4096,
      0,
      0,
      0.0,
      0,
      0,
      {},
      true,
      1);
    fixture.controller.setRollingCommitOverlapPercentForTesting(0.0);
    QTRY_VERIFY(overlapSummary->property("hasCoverage").toBool());
    QTRY_VERIFY(overlapSummary->property("text").toString().contains(
      QStringLiteral("Last overlap: 0.0%")));

    fixture.controller.setRollingCommitOverlapPercentForTesting(37.5);
    QTRY_VERIFY(overlapSummary->property("text").toString().contains(
      QStringLiteral("Last overlap: 37.5%")));
    QAccessibleInterface* validAccessible =
      QAccessible::queryAccessibleInterface(overlapSummary);
    QVERIFY(validAccessible != nullptr);
    QCOMPARE(validAccessible->text(QAccessible::Name), QStringLiteral("Commit overlap details"));
    QVERIFY(validAccessible->text(QAccessible::Description).contains(
      QStringLiteral("Last overlap: 37.5%")));

    // A later packet with no completed commit must clear the old claim even though the controller's
    // overlap property is back at its 0.0 default.
    fixture.controller.setRollingPipelineTelemetry(
      7,
      QStringLiteral("committed"),
      8,
      QStringLiteral("validating"),
      32,
      42,
      0,
      4096,
      0,
      0,
      0.0,
      0,
      0,
      {},
      false,
      0);
    fixture.controller.setRollingCommitOverlapPercentForTesting(0.0);
    QTRY_VERIFY(!overlapSummary->property("hasCoverage").toBool());
    QTRY_VERIFY(!overlapSummary->property("text").toString().contains(
      QStringLiteral("Last overlap:")));
    QAccessibleInterface* invalidAccessible =
      QAccessible::queryAccessibleInterface(overlapSummary);
    QVERIFY(invalidAccessible != nullptr);
    QVERIFY(!invalidAccessible->text(QAccessible::Description).contains(
      QStringLiteral("Last overlap:")));
    QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
  }

  void resumedScanUsesCumulativeCheckedCountInMainAndDetails()
  {
    UiFixture fixture;
    // The operation has processed 25 files, but 400 were already checked before this resumable take
    // began. The count the user sees must stay cumulative, while the rate keeps using the
    // operation-local progress from the controller.
    fixture.controller.setProgressState(25, 1000);
    fixture.controller.setScanChecked(425);
    fixture.controller.setScanDiscoveredCandidates(1000);
    fixture.controller.setScanPlannedTotal(1000);
    fixture.controller.setScanPlannedTotalFinal(true);
    // Covers the QML fallback: the controller has the real checked high-water mark and plan, but
    // this older-shaped fixture does not publish a remaining value.
    fixture.controller.setScanRemainingKnown(-1);
    fixture.controller.setScanTelemetry(25, 0, 0, 0, 25.0, 0.0, 0.0);

    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();

    QObject* operationStrip = findRequired(window, "operationStrip");
    QObject* detailsButton = findRequired(window, "operationStripDetailsButton");
    QObject* detailsDialog = findRequired(window, "scanDetailsDialog");
    QVERIFY(operationStrip != nullptr);
    QVERIFY(detailsButton != nullptr);
    QVERIFY(detailsDialog != nullptr);
    QTRY_VERIFY(operationStrip->property("visible").toBool());
    QTRY_VERIFY(detailsButton->property("visible").toBool());
    QTRY_VERIFY(
      operationStrip->property("detail").toString().contains(
        QStringLiteral("425 of ")));
    QTRY_VERIFY(qAbs(operationStrip->property("progress").toDouble() - 0.425) < 0.001);
    // Remaining counts and rates stay out of the compact strip; the
    // diagnostics behind Details keep them.
    QVERIFY(!operationStrip->property("detail").toString().contains(
      QStringLiteral("remaining")));
    QVERIFY(!operationStrip->property("detail").toString().contains(
      QStringLiteral("files/s")));
    QTRY_VERIFY(detailsDialog->property("diagnosticText").toString().contains(
      QStringLiteral("25.0 files/s")));
    QVERIFY(!operationStrip->property("detail").toString().startsWith(
      QStringLiteral("25 of ")));

    const QVariantMap liveOverview = window->property("liveScanOverview").toMap();
    QCOMPARE(liveOverview.value(QStringLiteral("processed")).toLongLong(), qint64(425));
    QCOMPARE(liveOverview.value(QStringLiteral("total")).toLongLong(), qint64(1000));
    QCOMPARE(liveOverview.value(QStringLiteral("remainingKnown")).toLongLong(), qint64(575));

    QVERIFY(QMetaObject::invokeMethod(detailsButton, "clicked"));
    QTRY_VERIFY(detailsDialog->property("visible").toBool());
    auto* checkedValue = qobject_cast<QQuickItem*>(
      findRequired(window, "scanDetailsCheckedValue"));
    auto* checkedDetail = qobject_cast<QQuickItem*>(
      findRequired(window, "scanDetailsCheckedDetail"));
    QVERIFY(checkedValue != nullptr);
    QVERIFY(checkedDetail != nullptr);
    QTRY_COMPARE(
      checkedValue->property("text").toString(),
      fixture.controller.formatCountForUi(425));
    QTRY_COMPARE(
      checkedDetail->property("text").toString(),
      QStringLiteral("of ") + fixture.controller.formatCountForUi(1000)
        + QStringLiteral(" files"));
    QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
  }

  void expandedScanDetailsKeepStableScrollAnchorsDuringLiveUpdates()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();

    fixture.controller.setScanning(true);
    fixture.controller.setScanContract(2, 1, false, 240, 120, 0, 0);
    fixture.controller.setLastScanCommitSummary(
      QStringLiteral("Scan commit: 256 new validated results."));

    const QString initialTechnicalDetails =
      (QStringLiteral(
         "USN operation=query scope=C:/ filesystem=NTFS native_error=5 "
         "SeManageVolumePrivilege=absent; full consistency traversal. ")
       .repeated(36));
    auto makeVolumeRows = [](const QString& technicalDetails, const int secondsAgo) {
      return QVariantList{QVariantMap{
        {QStringLiteral("label"), QStringLiteral("C:/")},
        {QStringLiteral("journalFallbackReason"), technicalDetails},
        {QStringLiteral("lastProgressSecondsAgo"), secondsAgo},
      }};
    };
    fixture.controller.setProgressBreakdown({}, makeVolumeRows(initialTechnicalDetails, 20));

    QObject* detailsButton = findRequired(window, "operationStripDetailsButton");
    QVERIFY(detailsButton != nullptr);
    QTRY_VERIFY(detailsButton->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(detailsButton, "clicked"));

    QObject* detailsDialog = findRequired(window, "scanDetailsDialog");
    auto* detailsFlickable =
      qobject_cast<QQuickItem*>(findRequired(window, "scanDetailsFlickable"));
    auto* verticalScrollBar =
      qobject_cast<QQuickItem*>(findRequired(window, "scanDetailsVerticalScrollBar"));
    QObject* volumeDiagnosticCard = findRequired(window, "volumeDiagnosticCard");
    QObject* technicalDetailsButton = findRequired(window, "volumeTechnicalDetailsButton");
    QVERIFY(detailsDialog != nullptr);
    QVERIFY(detailsFlickable != nullptr);
    QVERIFY(verticalScrollBar != nullptr);
    QVERIFY(volumeDiagnosticCard != nullptr);
    QVERIFY(technicalDetailsButton != nullptr);
    QTRY_VERIFY(detailsDialog->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(technicalDetailsButton, "clicked"));
    QTRY_COMPARE(
      technicalDetailsButton->property("text").toString(), QStringLiteral("Hide technical details"));

    const auto maximumContentY = [detailsFlickable]() {
      return qMax<qreal>(
        0,
        detailsFlickable->property("contentHeight").toReal()
          - detailsFlickable->property("height").toReal());
    };
    QTRY_VERIFY(maximumContentY() > 100.0);
    detailsFlickable->setProperty("contentY", maximumContentY());
    QVERIFY(QMetaObject::invokeMethod(detailsFlickable, "captureAnchor"));
    QTRY_VERIFY(qAbs(detailsFlickable->property("contentY").toReal() - maximumContentY()) <= 2.0);

    // Telemetry changes of the same shape must update the existing card without recreating it.
    // Sample every event-loop turn as well as the settled state so a brief jump away from the
    // bottom gets caught.
    QObject* const stableTechnicalDetailsButton = technicalDetailsButton;
    QObject* const stableVolumeDiagnosticCard = volumeDiagnosticCard;
    const qreal stableExpandedHeight = detailsFlickable->property("contentHeight").toReal();
    for (int update = 0; update < 6; ++update)
    {
      fixture.controller.setProgressBreakdown(
        {}, makeVolumeRows(initialTechnicalDetails, 21 + update));
      for (int sample = 0; sample < 8; ++sample)
      {
        QTest::qWait(5);
        QCOMPARE(
          findRequired(window, "volumeTechnicalDetailsButton"), stableTechnicalDetailsButton);
        QCOMPARE(findRequired(window, "volumeDiagnosticCard"), stableVolumeDiagnosticCard);
        QVERIFY2(
          qAbs(detailsFlickable->property("contentY").toReal() - maximumContentY()) <= 2.0,
          "A live update moved the expanded details view away from its bottom anchor.");
        QVERIFY2(
          qAbs(
            detailsFlickable->property("contentHeight").toReal() - stableExpandedHeight)
            <= 1.0,
          "Same-shape telemetry caused expanded diagnostic content height to oscillate.");
      }
    }

    QTRY_VERIFY(verticalScrollBar->property("visible").toBool());
    QTRY_VERIFY(verticalScrollBar->property("size").toReal() > 0.0);
    QTRY_VERIFY(verticalScrollBar->property("size").toReal() < 1.0);
    const qreal visualPosition = verticalScrollBar->property("visualPosition").toReal();
    const qreal visualSize = verticalScrollBar->property("visualSize").toReal();
    const qreal startNormalized = visualPosition + visualSize / 2.0;
    const QPoint startPoint = verticalScrollBar
                                ->mapToScene(QPointF(
                                  verticalScrollBar->width() / 2.0,
                                  qBound<qreal>(
                                    2.0,
                                    startNormalized * verticalScrollBar->height(),
                                    verticalScrollBar->height() - 2.0)))
                                .toPoint();
    const QPoint middlePoint = verticalScrollBar
                                 ->mapToScene(QPointF(
                                   verticalScrollBar->width() / 2.0,
                                   verticalScrollBar->height() * 0.42))
                                 .toPoint();

    // Uses the attached ScrollBar instead of assigning contentY. A telemetry update while the thumb
    // is held must not override the user's drag, and release must set the new anchor.
    QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, startPoint);
    QTRY_VERIFY(verticalScrollBar->property("pressed").toBool());
    QTest::mouseMove(window, middlePoint, 20);
    QTRY_VERIFY(detailsFlickable->property("contentY").toReal() < maximumContentY() - 20.0);
    fixture.controller.setProgressBreakdown(
      {}, makeVolumeRows(initialTechnicalDetails, 27));
    QTest::qWait(30);
    QVERIFY(verticalScrollBar->property("pressed").toBool());
    const qreal dragAnchor = detailsFlickable->property("contentY").toReal();
    QVERIFY(dragAnchor > 2.0);
    QVERIFY(dragAnchor < maximumContentY() - 2.0);
    QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, middlePoint);
    QTRY_VERIFY(!verticalScrollBar->property("pressed").toBool());
    const qreal releasedAnchor = detailsFlickable->property("contentY").toReal();
    QVERIFY(qAbs(releasedAnchor - dragAnchor) <= 2.0);

    for (int update = 0; update < 4; ++update)
    {
      fixture.controller.setProgressBreakdown(
        {}, makeVolumeRows(initialTechnicalDetails, 28 + update));
      for (int sample = 0; sample < 6; ++sample)
      {
        QTest::qWait(5);
        QVERIFY2(
          qAbs(detailsFlickable->property("contentY").toReal() - releasedAnchor) <= 2.0,
          "The scrollbar release anchor snapped back during a later live update.");
      }
    }

    // Real content growth is the one case where a bottom-following view should move. It must settle
    // at the new bottom and stay there.
    detailsFlickable->setProperty("contentY", maximumContentY());
    QVERIFY(QMetaObject::invokeMethod(detailsFlickable, "captureAnchor"));
    const qreal heightBeforeGrowth = detailsFlickable->property("contentHeight").toReal();
    const QString grownTechnicalDetails = initialTechnicalDetails
      + QStringLiteral("Additional bounded diagnostic detail. ").repeated(80);
    fixture.controller.setProgressBreakdown({}, makeVolumeRows(grownTechnicalDetails, 32));
    QTRY_VERIFY(
      detailsFlickable->property("contentHeight").toReal() > heightBeforeGrowth + 20.0);
    QTRY_VERIFY(qAbs(detailsFlickable->property("contentY").toReal() - maximumContentY()) <= 2.0);
    const qreal grownBottom = maximumContentY();
    for (int sample = 0; sample < 10; ++sample)
    {
      QTest::qWait(5);
      QVERIFY(qAbs(detailsFlickable->property("contentY").toReal() - grownBottom) <= 2.0);
    }

    QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
  }

  void responsiveScopeSummariesUseAvailableWidth()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();

    QVariantList scopes;
    const QStringList locators{
      QStringLiteral("C:/"),
      QStringLiteral("D:/"),
      QStringLiteral("E:/"),
      QStringLiteral("F:/"),
      QStringLiteral("G:/"),
      QStringLiteral("H:/"),
      QStringLiteral("I:/"),
    };
    for (int index = 0; index < locators.size(); ++index)
    {
      scopes.push_back(QVariantMap{
        {QStringLiteral("locator"), locators.at(index)},
        {QStringLiteral("enabled"), true},
        // Only scopes that need a note are summarized in the strip.
        {QStringLiteral("state"), QStringLiteral("attention")},
        {QStringLiteral("directoriesCompleted"), 1000 + index},
        {QStringLiteral("directoriesPending"), 2000 + index},
        {QStringLiteral("activeIssues"), 1},
      });
    }
    fixture.controller.setScanning(true);
    fixture.controller.setScanContract(1, 1, false, 7, 14, 0, 0);
    fixture.controller.setProgressBreakdown(scopes, {});

    QObject* operationStrip = findRequired(window, "operationStrip");
    QObject* scopeFlow = findRequired(window, "operationStripScopeFlow");
    QVERIFY(operationStrip != nullptr);
    QVERIFY(scopeFlow != nullptr);
    // Per-scope summaries are hidden in the compact strip by default.
    QCOMPARE(operationStrip->property("showScopeDetails").toBool(), false);
    QTRY_COMPARE(operationStrip->property("scopeSummaries").toList().size(), locators.size());
    QVERIFY(!scopeFlow->property("visible").toBool());
    QVERIFY(operationStrip->setProperty("showScopeDetails", true));
    QTRY_VERIFY(scopeFlow->property("visible").toBool());
    window->setWidth(1100);
    QTRY_VERIFY(scopeFlow->property("displayedCount").toInt() < locators.size());

    window->setWidth(2600);
    QTRY_COMPARE(scopeFlow->property("displayedCount").toInt(), locators.size());
    QAccessibleInterface* operationAccessible =
      QAccessible::queryAccessibleInterface(operationStrip);
    QVERIFY(operationAccessible != nullptr);
    QVERIFY(operationAccessible->text(QAccessible::Description)
              .contains(locators.constLast()));
  }

  void longScopeSummaryStaysInsideStripAtResponsiveWidths()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();

    QQmlComponent component(
      &fixture.engine,
      QUrl(QStringLiteral("qrc:/qt/qml/DedupApp/qml/OperationStrip.qml")));
    QVERIFY2(
      component.status() == QQmlComponent::Ready,
      qPrintable(component.errorString()));
    std::unique_ptr<QObject> stripObject(component.create(fixture.engine.rootContext()));
    QVERIFY2(stripObject != nullptr, qPrintable(component.errorString()));
    auto* strip = qobject_cast<QQuickItem*>(stripObject.get());
    QVERIFY(strip != nullptr);
    strip->setParentItem(window->contentItem());
    strip->setProperty("title", QStringLiteral(
      "Scan failed: A long diagnostic with an unavailable scope must leave room for Details."));
    strip->setProperty("detail", QStringLiteral("Saved results remain available."));
    strip->setProperty("detailsVisible", true);
    strip->setProperty("busy", true);

    const QString longLocator = QStringLiteral(
      "C:/Users/tester/Documents/Projects/FS Dedup Cleaner/fixtures/"
      "deeply/nested/scan/location/with/a/very/long/configured/scope");
    const QString longSummary = QStringLiteral(
      "%1: 123,456 complete · 78,901 pending").arg(longLocator);
    const QString accessibleSummary = QStringLiteral(
      "%1. 123456 directories complete and 78901 directories pending").arg(longLocator);
    strip->setProperty(
      "scopeSummaries",
      QVariantList{QVariantMap{
        {QStringLiteral("summary"), longSummary},
        {QStringLiteral("accessibleText"), accessibleSummary},
      }});

    QObject* scopeFlowObject = findRequired(strip, "operationStripScopeFlow");
    QVERIFY(scopeFlowObject != nullptr);
    auto* scopeFlow = qobject_cast<QQuickItem*>(scopeFlowObject);
    QVERIFY(scopeFlow != nullptr);
    QCOMPARE(strip->property("showScopeDetails").toBool(), false);
    QVERIFY(!scopeFlow->property("visible").toBool());
    QVERIFY(strip->setProperty("showScopeDetails", true));
    auto* titleText = qobject_cast<QQuickItem*>(findRequired(strip, "operationStripTitleText"));
    auto* detailText = qobject_cast<QQuickItem*>(findRequired(strip, "operationStripDetailText"));
    auto* detailsButton = qobject_cast<QQuickItem*>(findRequired(strip, "operationStripDetailsButton"));
    QVERIFY(titleText != nullptr);
    QVERIFY(detailText != nullptr);
    QVERIFY(detailsButton != nullptr);

    const QList<int> widths{360, 520, 820};
    for (const int width : widths)
    {
      strip->setWidth(width);
      QTRY_VERIFY_WITH_TIMEOUT(scopeFlow->width() > 0.0, 1000);
      QTRY_COMPARE(scopeFlow->property("displayedCount").toInt(), 1);
      QTRY_VERIFY(titleText->width() > 0.0);
      QTRY_VERIFY(itemRectIn(titleText, strip).right() <= itemRectIn(detailsButton, strip).left());
      QTRY_VERIFY(itemRectIn(detailText, strip).right() <= itemRectIn(detailsButton, strip).left());
      QTRY_VERIFY(itemRectIn(detailsButton, strip).right() <= strip->width() + 1.0);
      QVERIFY(!itemsOverlap(titleText, detailText, strip));
      QObject* buttonContent = detailsButton->property("contentItem").value<QObject*>();
      QVERIFY(buttonContent != nullptr);
      QVERIFY(!buttonContent->property("truncated").toBool());

      QQuickItem* scopeText = nullptr;
      for (QQuickItem* child : scopeFlow->childItems())
      {
        if (child->property("visible").toBool()
            && child->property("text").toString() == longSummary)
        {
          scopeText = child;
          break;
        }
      }
      QVERIFY2(scopeText != nullptr, "The long scope summary was not rendered.");
      const QRectF summaryRect = itemRectIn(scopeText, scopeFlow);
      QVERIFY2(
        summaryRect.left() >= -1.0 && summaryRect.right() <= scopeFlow->width() + 1.0,
        qPrintable(QStringLiteral(
                     "scope summary crosses strip border at width %1: rect=(%2,%3 %4x%5), "
                     "flow=%6x%7")
                     .arg(width)
                     .arg(summaryRect.x())
                     .arg(summaryRect.y())
                     .arg(summaryRect.width())
                     .arg(summaryRect.height())
                     .arg(scopeFlow->width())
                     .arg(scopeFlow->height())));
      QVERIFY(summaryRect.width() <= scopeFlow->width() + 1.0);
      QVERIFY(scopeText->property("elide").toInt() != 0);
    }

    QAccessibleInterface* accessible = QAccessible::queryAccessibleInterface(strip);
    QVERIFY(accessible != nullptr);
    QVERIFY2(
      accessible->text(QAccessible::Description).contains(accessibleSummary),
      "The full scope summary is missing from the accessible description.");
  }

  void terminalScanActionIsVisibleAndWrapsInsideTheStrip()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    const QString action = QStringLiteral(
      "Free at least 147 MiB on the database volume, then resume.");
    const QString diagnostics = QStringLiteral("Partial coverage saved. ")
      + QStringLiteral("Detailed admission context. ").repeated(12) + action;
    fixture.controller.setStatusMessage(diagnostics);
    fixture.controller.setPartialResultsAvailable(true);
    fixture.controller.setScanTerminalWaitDetail(action);
    QObject* mainStrip = findRequired(window, "operationStrip");
    QVERIFY(mainStrip != nullptr);
    QTRY_COMPARE(mainStrip->property("title").toString(),
                 QStringLiteral("Scan stopped · progress saved"));
    QTRY_COMPARE(mainStrip->property("detail").toString(),
                 QStringLiteral("Not enough free disk space to save progress. "
                                "Free up at least 147 MiB, then start the scan again."));
    QVERIFY(mainStrip->property("wrapDetail").toBool());
    QCOMPARE(fixture.controller.statusMessage(), diagnostics);

    QQmlComponent component(&fixture.engine,
      QUrl(QStringLiteral("qrc:/qt/qml/DedupApp/qml/OperationStrip.qml")));
    QVERIFY2(component.isReady(), qPrintable(component.errorString()));
    std::unique_ptr<QObject> object(component.create(fixture.engine.rootContext()));
    auto* strip = qobject_cast<QQuickItem*>(object.get());
    QVERIFY(strip != nullptr);
    strip->setParentItem(window->contentItem());
    strip->setProperty("title", QStringLiteral("Scan stopped · progress saved"));
    strip->setProperty("detail", action);
    strip->setProperty("wrapDetail", true);
    strip->setProperty("detailsVisible", true);
    auto* detail = strip->findChild<QQuickItem*>(QStringLiteral("operationStripDetailText"));
    QVERIFY(detail != nullptr);
    for (const int width : {360, 520, 820})
    {
      strip->setWidth(width);
      QTest::qWait(50);
      QTRY_VERIFY(detail->width() > 0);
      QVERIFY(!detail->property("truncated").toBool());
      const QPointF origin = detail->mapToItem(strip, QPointF(0, 0));
      QVERIFY(origin.x() >= 0 && origin.y() >= 0);
      QVERIFY(origin.x() + detail->width() <= strip->width() + 1);
      QVERIFY(origin.y() + detail->height() <= strip->height() + 1);
      QCOMPARE(detail->property("text").toString(), action);
    }
    fixture.controller.setScanning(true);
    QTRY_VERIFY(!mainStrip->property("wrapDetail").toBool());
    QVERIFY(mainStrip->property("title").toString() != QStringLiteral("Scan stopped · progress saved"));
  }

  void operationStripCapturesNaturalHeightWhenBusyStarts()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();

    QQmlComponent component(
      &fixture.engine,
      QUrl(QStringLiteral("qrc:/qt/qml/DedupApp/qml/OperationStrip.qml")));
    QVERIFY2(
      component.status() == QQmlComponent::Ready,
      qPrintable(component.errorString()));
    std::unique_ptr<QObject> stripObject(component.create(fixture.engine.rootContext()));
    QVERIFY2(stripObject != nullptr, qPrintable(component.errorString()));
    auto* strip = qobject_cast<QQuickItem*>(stripObject.get());
    QVERIFY(strip != nullptr);
    strip->setParentItem(window->contentItem());
    strip->setWidth(520);
    strip->setProperty("title", QStringLiteral("Scanning"));
    // Scope rows only contribute height when scope details are shown.
    strip->setProperty("showScopeDetails", true);

    // Scope context can be there before the operation turns busy. The busy transition must still
    // capture the height that is already laid out.
    const QVariantList scopes = {
      QVariantMap{{
        QStringLiteral("summary"),
        QStringLiteral("C:/a/deeply/nested/location: 12,345 complete · 678 pending"),
      }},
      QVariantMap{{
        QStringLiteral("summary"),
        QStringLiteral("D:/another/deeply/nested/location: 9,876 complete · 543 pending"),
      }},
    };
    strip->setProperty("scopeSummaries", scopes);
    // Let the first layout pass and any queued delegate polish finish before capturing the natural
    // baseline. A positive implicit height is not enough, because it is true even before that work
    // runs.
    QTest::qWait(50);
    QTRY_VERIFY_WITH_TIMEOUT(strip->property("naturalHeight").toReal() > 0.0, 1000);
    const qreal naturalHeightBeforeBusy = strip->property("naturalHeight").toReal();
    QVERIFY(naturalHeightBeforeBusy > 20.0);

    strip->setProperty("busy", true);
    QTest::qWait(50);
    QTRY_VERIFY_WITH_TIMEOUT(
      strip->property("busyHeightFloor").toReal() >= naturalHeightBeforeBusy - 1.0,
      1000);
    const qreal naturalHeightWhileBusy = strip->property("naturalHeight").toReal();
    QVERIFY(naturalHeightWhileBusy >= naturalHeightBeforeBusy - 1.0);

    // A width change that keeps the same line count still fires the layout path. The deferred
    // re-measure must reseed the floor even when the natural height itself emits no change.
    strip->setWidth(521);
    QTest::qWait(50);
    const qreal naturalHeightAfterResize = strip->property("naturalHeight").toReal();
    QVERIFY2(
      qAbs(naturalHeightAfterResize - naturalHeightWhileBusy) <= 1.0,
      qPrintable(QStringLiteral("Resize changed natural height unexpectedly: %1 -> %2")
                   .arg(naturalHeightWhileBusy)
                   .arg(naturalHeightAfterResize)));

    // A packet may briefly drop all scope rows. The reserved floor keeps the action row in place
    // until the operation ends.
    strip->setProperty("scopeSummaries", QVariantList{});
    QTest::qWait(50);
    QTRY_VERIFY_WITH_TIMEOUT(
      strip->property("naturalHeight").toReal() < naturalHeightWhileBusy - 1.0,
      1000);
    const qreal naturalHeightAfterScopeRemoval = strip->property("naturalHeight").toReal();
    QTRY_VERIFY_WITH_TIMEOUT(
      strip->property("implicitHeight").toReal() >= naturalHeightWhileBusy - 1.0,
      1000);
    QVERIFY(
      strip->property("busyHeightFloor").toReal() >= naturalHeightWhileBusy - 1.0);
    QVERIFY(naturalHeightAfterScopeRemoval < naturalHeightWhileBusy - 1.0);

    strip->setProperty("busy", false);
    QTRY_COMPARE(strip->property("busyHeightFloor").toReal(), 0.0);
    QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
  }

  void activeScanControlsStayStationaryWhenScopeBreakdownIsTransientlyEmpty()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    window->setMinimumWidth(320);

    fixture.controller.setScanning(true);
    fixture.controller.setScanContract(2, 1, false, 12, 3, 0, 0);
    const QVariantList scopes = {
      QVariantMap{
        {QStringLiteral("locator"), QStringLiteral("C:/photos")},
        {QStringLiteral("enabled"), true},
        {QStringLiteral("state"), QStringLiteral("validating")},
        {QStringLiteral("directoriesCompleted"), 12},
        {QStringLiteral("directoriesPending"), 3},
      },
    };
    fixture.controller.setProgressBreakdown(scopes, {});

    auto* operationStrip =
      qobject_cast<QQuickItem*>(findRequired(window, "operationStrip"));
    auto* cancelButton =
      qobject_cast<QQuickItem*>(findRequired(window, "cancelScanButton"));
    QVERIFY(operationStrip != nullptr);
    QVERIFY(cancelButton != nullptr);
    QTRY_VERIFY(operationStrip->property("visible").toBool());
    QTRY_VERIFY(cancelButton->property("visible").toBool());
    // Visibility can settle before the first polished layout has placed the action row. Sample
    // geometry only after that pass.
    QTest::qWait(50);

    const QList<int> widths{360, 520, 820};
    for (const int width : widths)
    {
      window->setWidth(width);
      QTRY_VERIFY_WITH_TIMEOUT(window->width() == width, 1000);
      QTRY_VERIFY_WITH_TIMEOUT(operationStrip->height() > 0.0, 1000);
      QTRY_VERIFY_WITH_TIMEOUT(cancelButton->height() > 0.0, 1000);
      QTest::qWait(50);

      const qreal cancelYWithScope =
        itemRectIn(cancelButton, window->contentItem()).top();
      const qreal stripHeightWithScope = operationStrip->height();

      // A Prepared packet may briefly have no scope rows. The action row must not move while the
      // same scan is active.
      fixture.controller.setProgressBreakdown({}, {});
      QTRY_VERIFY_WITH_TIMEOUT(cancelButton->property("visible").toBool(), 1000);
      QTest::qWait(50);
      const qreal cancelYWithoutScope =
        itemRectIn(cancelButton, window->contentItem()).top();
      QVERIFY2(
        qAbs(cancelYWithoutScope - cancelYWithScope) <= 1.0,
        qPrintable(QStringLiteral(
          "Cancel moved after transient scope loss at width %1: %2 -> %3")
          .arg(width)
          .arg(cancelYWithScope)
          .arg(cancelYWithoutScope)));
      QVERIFY2(
        operationStrip->height() + 1.0 >= stripHeightWithScope,
        qPrintable(QStringLiteral(
          "Operation strip shrank after transient scope loss at width %1")
          .arg(width)));

      fixture.controller.setProgressBreakdown(scopes, {});
      QTRY_VERIFY_WITH_TIMEOUT(cancelButton->property("visible").toBool(), 1000);
      QTest::qWait(50);
      const qreal cancelYRestored =
        itemRectIn(cancelButton, window->contentItem()).top();
      QVERIFY2(
        qAbs(cancelYRestored - cancelYWithScope) <= 1.0,
        qPrintable(QStringLiteral(
          "Cancel moved after scope restoration at width %1: %2 -> %3")
          .arg(width)
          .arg(cancelYWithScope)
          .arg(cancelYRestored)));
    }

    fixture.controller.setScanning(false);
    QTRY_VERIFY_WITH_TIMEOUT(!cancelButton->property("visible").toBool(), 1000);
    QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
  }

  void guardedExitRoutesWindowTrayAndRecoveryPaths()
  {
    {
      UiFixture fixture;
      QQuickWindow* window = fixture.load();
      QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
      window->show();
      fixture.controller.setCloseGuardState(
        {QStringLiteral("A scan is running and validated work may still need saving.")});

      QObject* guardDialog = findRequired(window, "applicationExitGuardDialog");
      QObject* keepRunning = findRequired(window, "keepApplicationRunningButton");
      QObject* quitSafely = findRequired(window, "quitApplicationSafelyButton");
      QObject* shutdownDialog = findRequired(window, "controlledShutdownDialog");
      QVERIFY(guardDialog != nullptr);
      QVERIFY(keepRunning != nullptr);
      QVERIFY(quitSafely != nullptr);
      QVERIFY(shutdownDialog != nullptr);

      window->close();
      QTRY_VERIFY(guardDialog->property("visible").toBool());
      QCOMPARE(fixture.controller.applicationExitRequests(), 1);
      QCOMPARE(fixture.controller.controlledShutdownRequests(), 0);
      QVERIFY(QMetaObject::invokeMethod(keepRunning, "clicked"));
      QTRY_VERIFY(!guardDialog->property("visible").toBool());
      QCOMPARE(fixture.controller.controlledShutdownRequests(), 0);

      window->close();
      QTRY_VERIFY(guardDialog->property("visible").toBool());
      QVERIFY(QMetaObject::invokeMethod(quitSafely, "clicked"));
      QTRY_COMPARE(fixture.controller.controlledShutdownRequests(), 1);
      QTRY_VERIFY(shutdownDialog->property("visible").toBool());
      QVERIFY(findRequired(window, "controlledShutdownStatusText")
                ->property("text")
                .toString()
                .contains(QStringLiteral("Stopping safely")));
    }

    {
      UiFixture fixture;
      fixture.trayController.setTrayAvailable(true);
      fixture.trayController.setMinimizeToTray(true);
      QQuickWindow* window = fixture.load();
      QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
      window->show();
      fixture.controller.setCloseGuardState(
        {QStringLiteral("A scan is running and validated work may still need saving.")});

      window->setVisibility(QWindow::Minimized);
      QTest::qWait(50);
      QCOMPARE(fixture.trayController.hideToTrayRequests(), 0);
      window->showNormal();
      window->close();
      QTRY_COMPARE(fixture.trayController.hideToTrayRequests(), 1);
      QCOMPARE(fixture.controller.applicationExitRequests(), 0);

      fixture.trayController.setTrayAvailable(false);
      window->showNormal();
      window->close();
      QTRY_COMPARE(fixture.trayController.hideToTrayRequests(), 2);
      QCOMPARE(fixture.controller.applicationExitRequests(), 1);

      QVERIFY(QMetaObject::invokeMethod(&fixture.trayController, "exitRequested"));
      QObject* guardDialog = findRequired(window, "applicationExitGuardDialog");
      QTRY_VERIFY(guardDialog->property("visible").toBool());
      QTRY_COMPARE(fixture.controller.applicationExitRequests(), 2);
      QVERIFY(fixture.trayController.restoreWindowRequests() > 0);
    }

    {
      UiFixture fixture;
      QQuickWindow* window = fixture.load();
      QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
      QObject* recoveryExit = findRequired(window, "exitDatabaseRecoveryButton");
      QVERIFY(recoveryExit != nullptr);
      fixture.controller.setCloseGuardState({});
      QVERIFY(QMetaObject::invokeMethod(recoveryExit, "clicked"));
      QTRY_COMPARE(fixture.controller.controlledShutdownRequests(), 1);
    }
  }

  void scanProgressProducesScreenReaderAnnouncements()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();

    QObject* operationStrip = findRequired(window, "operationStrip");
    QVERIFY(operationStrip != nullptr);
    operationStrip->setProperty("announcementInterval", 100);

    const bool accessibilityWasActive = QAccessible::isActive();
    const QAccessible::UpdateHandler previousHandler =
      QAccessible::installUpdateHandler(&captureAccessibilityAnnouncement);
    QAccessible::setActive(true);
    const auto restoreAccessibility = qScopeGuard([=]() {
      QAccessible::installUpdateHandler(previousHandler);
      QAccessible::setActive(accessibilityWasActive);
    });
    capturedAccessibilityAnnouncement.clear();

    fixture.controller.setScanning(true);
    fixture.controller.setScanContract(1, 1, false, 12, 8, 0, 0);
    fixture.controller.setCurrentDirectoryProgress(
      QStringLiteral("C:/large-directory"), 4096, 2048);

    QTRY_VERIFY_WITH_TIMEOUT(
      capturedAccessibilityAnnouncement.contains(QStringLiteral("Scanning"))
        && capturedAccessibilityAnnouncement.contains(QStringLiteral("files checked"))
        && !capturedAccessibilityAnnouncement.contains(QStringLiteral("directories"))
        && !capturedAccessibilityAnnouncement.contains(QStringLiteral("pending"))
        && !capturedAccessibilityAnnouncement.contains(QStringLiteral("4096 entries inspected")),
      2000);
  }

  void requiredResetIsExplicitAndDisablesScanConfiguration()
  {
    UiFixture fixture;
    fixture.controller.setStatusMessage(QStringLiteral(
      "Scan-index reset failed safely: The database is busy; stop all database workers."));
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();

    fixture.controller.setScanIndexResetState(true, false, 8LL * 1024 * 1024 * 1024);

    QObject* dialog = findRequired(window, "scanIndexResetDialog");
    QObject* resetButton = findRequired(window, "resetScanIndexButton");
    QObject* startButton = findRequired(window, "startScanButton");
    QObject* addScopeButton = findRequired(window, "addScopeButton");
    QObject* operationStrip = findRequired(window, "operationStrip");
    QVERIFY(dialog != nullptr);
    QVERIFY(resetButton != nullptr);
    QVERIFY(startButton != nullptr);
    QVERIFY(addScopeButton != nullptr);
    QVERIFY(operationStrip != nullptr);
    QTRY_VERIFY(dialog->property("visible").toBool());
    QVERIFY(resetButton->property("visible").toBool());
    QVERIFY(!startButton->property("enabled").toBool());
    QVERIFY(!addScopeButton->property("enabled").toBool());
    QTRY_COMPARE(
      operationStrip->property("detail").toString(),
      QStringLiteral(
        "Scan-index reset failed safely: The database is busy; stop all database workers."));

    fixture.controller.setScanIndexResetState(true, true, 8LL * 1024 * 1024 * 1024);
    QTRY_COMPARE(
      operationStrip->property("detail").toString(),
      QStringLiteral("This may take a moment"));
    fixture.controller.setScanIndexResetState(true, false, 8LL * 1024 * 1024 * 1024);

    QVERIFY(QMetaObject::invokeMethod(dialog, "accept"));
    QTRY_COMPARE(fixture.controller.resetConfirmations(), 1);
  }

  void responsiveGeometry_data()
  {
    QTest::addColumn<QSize>("windowSize");
    QTest::newRow("minimum") << QSize(1024, 640);
    QTest::newRow("compact") << QSize(1280, 720);
    QTest::newRow("default") << QSize(1440, 900);
    QTest::newRow("wide") << QSize(1920, 1080);
  }

  void responsiveGeometry()
  {
    QFETCH(QSize, windowSize);
    UiFixture fixture;
    fixture.controller.populateModels();
    fixture.controller.setScanContract(0, 1, false, 120, 80, 0, 0);
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->resize(windowSize);
    window->show();
    QVERIFY(QMetaObject::invokeMethod(window, "navigateToPage", Q_ARG(QVariant, 1)));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 1);
    QTRY_COMPARE(window->size(), windowSize);
    QTest::qWait(100);

    constexpr const char* panelNames[] = {
      "titleCommandBar", "navigationRail", "groupsGridView", "selectedFilesView",
      "groupSortCombo", "duplicateGroupReclaimableText",
      "startScanButton", "restartScanButton", "settingsButton"};
    for (const char* name : panelNames)
    {
      auto* item = qobject_cast<QQuickItem*>(findRequired(window, name));
      QVERIFY2(
        item != nullptr,
        qPrintable(QStringLiteral("Missing responsive item: %1").arg(QString::fromLatin1(name))));
      QTRY_VERIFY_WITH_TIMEOUT(item->width() > 0.0 && item->height() > 0.0, 1000);
      const QPointF topLeft = item->mapToItem(window->contentItem(), QPointF(0.0, 0.0));
      QVERIFY2(
        topLeft.x() >= -1.0 && topLeft.y() >= -1.0,
        qPrintable(
          QStringLiteral("Item starts outside window: %1").arg(QString::fromLatin1(name))));
      QVERIFY2(
        topLeft.x() + item->width() <= window->width() + 1.0,
        qPrintable(QStringLiteral("Horizontal overflow: %1, x=%2, width=%3, window=%4")
                     .arg(QString::fromLatin1(name))
                     .arg(topLeft.x())
                     .arg(item->width())
                     .arg(window->width())));
      QVERIFY2(
        topLeft.y() + item->height() <= window->height() + 1.0,
        qPrintable(QStringLiteral("Vertical overflow: %1").arg(QString::fromLatin1(name))));
    }

    auto* startButton = qobject_cast<QQuickItem*>(findRequired(window, "startScanButton"));
    auto* restartButton = qobject_cast<QQuickItem*>(findRequired(window, "restartScanButton"));
    QVERIFY(startButton != nullptr);
    QVERIFY(restartButton != nullptr);
    QVERIFY(startButton->isVisible());
    QVERIFY(restartButton->isVisible());
    QVERIFY(startButton->x() + startButton->width() <= restartButton->x());
    for (const QQuickItem* button : {startButton, restartButton})
    {
      QObject* content = button->property("contentItem").value<QObject*>();
      QVERIFY(content != nullptr);
      QVERIFY(!content->property("truncated").toBool());
    }
  }

  void reclaimableColumnTogglesSort()
  {
    UiFixture fixture;
    fixture.controller.populateModels();
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QVERIFY(QMetaObject::invokeMethod(window, "navigateToPage", Q_ARG(QVariant, 1)));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 1);
    QTest::qWait(50);
    QObject* sortCombo = findRequired(window, "groupSortCombo");
    QObject* value = findRequired(window, "duplicateGroupReclaimableText");
    QVERIFY(sortCombo != nullptr);
    QVERIFY(value != nullptr);
    QCOMPARE(value->property("text").toString(), QStringLiteral("1.0 MiB"));
    QCOMPARE(fixture.controller.groupSort(), 0);
    // Index 0 is "Biggest savings" (groupSort 6), index 1 is "Most copies" (groupSort 0).
    // Invoke activated(index) directly without mutating currentIndex first.
    QVERIFY(QMetaObject::invokeMethod(sortCombo, "activated", Q_ARG(int, 0)));
    QCOMPARE(fixture.controller.groupSort(), 6);
    QTRY_COMPARE(sortCombo->property("currentIndex").toInt(), 0);
    QVERIFY(QMetaObject::invokeMethod(sortCombo, "activated", Q_ARG(int, 4)));
    QCOMPARE(fixture.controller.groupSort(), 5);
    QTRY_COMPARE(sortCombo->property("currentIndex").toInt(), 4);
    QVERIFY(QMetaObject::invokeMethod(sortCombo, "activated", Q_ARG(int, 1)));
    QCOMPARE(fixture.controller.groupSort(), 0);
    QTRY_COMPARE(sortCombo->property("currentIndex").toInt(), 1);
    // External model updates keep currentIndex synchronized.
    fixture.controller.setGroupSort(3);
    QTRY_COMPARE(sortCombo->property("currentIndex").toInt(), 2);
    fixture.controller.setGroupSort(7);
    QTRY_COMPARE(sortCombo->property("currentIndex").toInt(), -1);
    QCOMPARE(sortCombo->property("displayText").toString(), QStringLiteral("Smallest savings"));
  }

  void progressAndThumbnailProtocols()
  {
    UiFixture fixture;
    fixture.controller.setStatusMessage(QStringLiteral("Initializing database..."));
    fixture.controller.setDatabaseInitializing(true);
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QCoreApplication::processEvents();
    QTest::qWait(100);

    QObject* operationStrip = findRequired(window, "operationStrip");
    QVERIFY(operationStrip != nullptr);
    QVERIFY(operationStrip->property("visible").toBool());
    QVERIFY2(
      operationStrip->property("indeterminate").toBool(),
      "Database initialization must show indeterminate progress.");
    QVERIFY(operationStrip->property("busy").toBool());

    fixture.controller.setDatabaseInitializing(false);
    fixture.controller.setDiscoveryState();
    fixture.controller.populateModels();
    QTRY_VERIFY_WITH_TIMEOUT(operationStrip->property("indeterminate").toBool(), 2000);

    fixture.controller.setProgressState(40, 100);
    fixture.controller.setProperty("scanPlannedTotalFinal", true);
    QTRY_VERIFY(!operationStrip->property("indeterminate").toBool());
    QTRY_COMPARE(operationStrip->property("progress").toDouble(), 0.4);
    QAccessibleInterface* progressAccessible =
      QAccessible::queryAccessibleInterface(operationStrip);
    QVERIFY(progressAccessible != nullptr);
    QVERIFY2(
      !progressAccessible->text(QAccessible::Name).trimmed().isEmpty(),
      "Scan progress requires an accessible name.");

    fixture.controller.setIdleState();
    fixture.controller.setStatusMessage(QStringLiteral("Ready"));
    fixture.controller.setBackgroundCleanup(true, QStringLiteral("Cleaning cached index..."));
    // A finished scan may leave its diagnostics in the strip. A routine cleanup slice must not
    // replace them.
    QTRY_VERIFY(
      !operationStrip->property("title").toString().contains(QStringLiteral("Cleaning")));
    QTRY_VERIFY(
      !operationStrip->property("detail").toString().contains(QStringLiteral("Cleaning")));
    const QString routineTitle = operationStrip->property("title").toString();
    const QString routineDetail = operationStrip->property("detail").toString();
    const QString routineSecondary = operationStrip->property("secondaryDetail").toString();
    for (int pass = 0; pass < 4; ++pass)
    {
      fixture.controller.setBackgroundCleanup(
        true,
        QStringLiteral("Cache cleanup running: pass %1.").arg(pass + 1));
      QTRY_COMPARE(operationStrip->property("title").toString(), routineTitle);
      QTRY_COMPARE(operationStrip->property("detail").toString(), routineDetail);
      QTRY_COMPARE(operationStrip->property("secondaryDetail").toString(), routineSecondary);
    }

    fixture.controller.setBackgroundCleanup(
      true, QStringLiteral("Waiting for saved results to become available."));
    QTRY_VERIFY(operationStrip->property("visible").toBool());
    QTRY_VERIFY(operationStrip->property("detail").toString().contains(QStringLiteral("Waiting")));

    QVERIFY(QMetaObject::invokeMethod(window, "navigateToPage", Q_ARG(QVariant, 1)));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 1);

    QObject* groupThumbnail = nullptr;
    QObject* filePreview = nullptr;
    QTRY_VERIFY_WITH_TIMEOUT(
      (groupThumbnail = findRequired(window, "groupThumbnail")) != nullptr, 2000);
    QTRY_VERIFY_WITH_TIMEOUT(
      (filePreview = findRequired(window, "selectedFilePreview")) != nullptr, 2000);
    QVERIFY(groupThumbnail != nullptr);
    QVERIFY(filePreview != nullptr);
    QVERIFY(groupThumbnail->property("source").toUrl().toString().startsWith(
      QStringLiteral("image://thumbs/")));
    QVERIFY(filePreview->property("source").toUrl().toString().startsWith(
      QStringLiteral("image://thumbs/")));
    QVERIFY(window->findChildren<QObject*>(QStringLiteral("selectedFileThumbnail")).isEmpty());
  }

  void titleBarThemeMenuSwitchesSystemLightDarkAndSyncsSettings()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QCoreApplication::processEvents();

    QObject* appTitleBar = findRequired(window, "appTitleBar");
    QVERIFY2(appTitleBar != nullptr, "Expected appTitleBar in Main window.");
    QObject* themeMenuButton = findRequired(window, "themeMenuButton");
    QVERIFY2(themeMenuButton != nullptr, "Expected themeMenuButton inside AppTitleBar.");
    QObject* themeMenu = findRequired(window, "themeMenu");
    QVERIFY2(themeMenu != nullptr, "Expected themeMenu popup attached to themeMenuButton.");
    QObject* themeOptionSystem = findRequired(window, "themeOptionSystem");
    QObject* themeOptionLight = findRequired(window, "themeOptionLight");
    QObject* themeOptionDark = findRequired(window, "themeOptionDark");
    QVERIFY(themeOptionSystem != nullptr);
    QVERIFY(themeOptionLight != nullptr);
    QVERIFY(themeOptionDark != nullptr);

    QObject* settingsButton = findRequired(window, "settingsButton");
    QObject* settingsDialog = findRequired(window, "settingsDialog");
    QObject* settingsThemeComboBox = findRequired(window, "settingsThemeComboBox");
    QVERIFY(settingsButton != nullptr);
    QVERIFY(settingsDialog != nullptr);
    QVERIFY2(
      settingsThemeComboBox != nullptr,
      "Expected settingsThemeComboBox inside SettingsDialog.");

    QCOMPARE(fixture.controller.themeMode(), QStringLiteral("system"));
    QCOMPARE(settingsThemeComboBox->property("currentIndex").toInt(), 0);
    QVERIFY(themeOptionSystem->property("checked").toBool());
    QVERIFY(!themeOptionLight->property("checked").toBool());
    QVERIFY(!themeOptionDark->property("checked").toBool());

    // Open titlebar theme menu and click Light (invokes AbstractButton::click -> nextCheckState).
    QVERIFY(QMetaObject::invokeMethod(themeMenuButton, "click"));
    QTRY_VERIFY_WITH_TIMEOUT(themeMenu->property("visible").toBool(), 1000);
    QVERIFY(QMetaObject::invokeMethod(themeOptionLight, "click"));
    QTRY_COMPARE(fixture.controller.themeMode(), QStringLiteral("light"));
    QTRY_COMPARE(settingsThemeComboBox->property("currentIndex").toInt(), 1);
    QCOMPARE(settingsThemeComboBox->property("currentText").toString(), QStringLiteral("Light"));
    QVERIFY(themeOptionLight->property("checked").toBool());
    QVERIFY(!themeOptionSystem->property("checked").toBool());
    QVERIFY(!themeOptionDark->property("checked").toBool());

    // Re-click the already-active Light option: exclusive group must keep it checked.
    QVERIFY(QMetaObject::invokeMethod(themeMenuButton, "click"));
    QTRY_VERIFY_WITH_TIMEOUT(themeMenu->property("visible").toBool(), 1000);
    QVERIFY(QMetaObject::invokeMethod(themeOptionLight, "click"));
    QCOMPARE(fixture.controller.themeMode(), QStringLiteral("light"));
    QVERIFY2(
      themeOptionLight->property("checked").toBool(),
      "Re-clicking the already-active theme option must not uncheck it.");
    QVERIFY(!themeOptionSystem->property("checked").toBool());
    QVERIFY(!themeOptionDark->property("checked").toBool());

    // Select Dark from titlebar theme menu via click().
    QVERIFY(QMetaObject::invokeMethod(themeMenuButton, "click"));
    QTRY_VERIFY_WITH_TIMEOUT(themeMenu->property("visible").toBool(), 1000);
    QVERIFY(QMetaObject::invokeMethod(themeOptionDark, "click"));
    QTRY_COMPARE(fixture.controller.themeMode(), QStringLiteral("dark"));
    QTRY_COMPARE(settingsThemeComboBox->property("currentIndex").toInt(), 2);
    QCOMPARE(settingsThemeComboBox->property("currentText").toString(), QStringLiteral("Dark"));
    QVERIFY(themeOptionDark->property("checked").toBool());
    QVERIFY(!themeOptionLight->property("checked").toBool());
    QVERIFY(!themeOptionSystem->property("checked").toBool());

    // Select System from titlebar theme menu via click().
    QVERIFY(QMetaObject::invokeMethod(themeMenuButton, "click"));
    QTRY_VERIFY_WITH_TIMEOUT(themeMenu->property("visible").toBool(), 1000);
    QVERIFY(QMetaObject::invokeMethod(themeOptionSystem, "click"));
    QTRY_COMPARE(fixture.controller.themeMode(), QStringLiteral("system"));
    QTRY_COMPARE(settingsThemeComboBox->property("currentIndex").toInt(), 0);
    QCOMPARE(settingsThemeComboBox->property("currentText").toString(), QStringLiteral("System"));
    QVERIFY(themeOptionSystem->property("checked").toBool());
    QVERIFY(!themeOptionLight->property("checked").toBool());
    QVERIFY(!themeOptionDark->property("checked").toBool());

    // Open Settings and verify the selector reflects and updates themeMode and menu check state.
    QVERIFY(QMetaObject::invokeMethod(settingsButton, "click"));
    QTRY_VERIFY_WITH_TIMEOUT(settingsDialog->property("visible").toBool(), 1000);
    QVERIFY(QMetaObject::invokeMethod(settingsThemeComboBox, "activated", Q_ARG(int, 2)));
    QTRY_COMPARE(fixture.controller.themeMode(), QStringLiteral("dark"));
    QTRY_VERIFY(themeOptionDark->property("checked").toBool());
    QVERIFY(!themeOptionSystem->property("checked").toBool());
    QVERIFY(!themeOptionLight->property("checked").toBool());
    QVERIFY(fixture.warnings.isEmpty());
  }

  void windowFallsBackToOpaqueCanvasWhenWindowChromeAbsent()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QCoreApplication::processEvents();

    // Evaluate FluentTheme.canvas via the same engine so we assert exact match.
    QQmlComponent themeProbe(&fixture.engine);
    themeProbe.setData(
      QByteArrayLiteral(
        "import QtQuick\nimport DedupApp\nQtObject { readonly property color canvas: FluentTheme.canvas }\n"),
      QUrl(QStringLiteral("qrc:/qt/qml/DedupApp/ThemeProbe.qml")));
    std::unique_ptr<QObject> probe(themeProbe.create());
    QVERIFY2(probe != nullptr, qPrintable(themeProbe.errorString()));
    const QColor expectedCanvas = probe->property("canvas").value<QColor>();
    QVERIFY(expectedCanvas.isValid());
    QCOMPARE(expectedCanvas.alpha(), 255);

    QCOMPARE(window->color(), expectedCanvas);
    QCOMPARE(window->color().alpha(), 255);

    auto* appTitleBar = qobject_cast<QQuickItem*>(findRequired(window, "appTitleBar"));
    QVERIFY2(appTitleBar != nullptr, "Expected appTitleBar when windowChrome is absent.");
    QVERIFY(appTitleBar->isVisible());

    constexpr const char* captionButtons[] = {
      "minimizeWindowButton", "maximizeWindowButton", "closeWindowButton"};
    for (const char* name : captionButtons)
    {
      auto* button = qobject_cast<QQuickItem*>(findRequired(window, name));
      QVERIFY2(button != nullptr, qPrintable(QStringLiteral("Missing caption button: %1").arg(QLatin1String(name))));
      QVERIFY2(
        !button->isVisible(),
        qPrintable(QStringLiteral("Caption button must be hidden when windowChrome is null: %1")
                     .arg(QLatin1String(name))));
    }

    constexpr const char* interactiveTitleBarControls[] = {
      "startScanButton", "globalSearchField", "statusPillButton", "themeMenuButton",
      "settingsButton"};
    for (const char* name : interactiveTitleBarControls)
    {
      auto* item = qobject_cast<QQuickItem*>(findRequired(window, name));
      QVERIFY2(item != nullptr, qPrintable(QStringLiteral("Missing titlebar control: %1").arg(QLatin1String(name))));
      QVERIFY2(item->isVisible(), qPrintable(QStringLiteral("Titlebar control must stay visible: %1").arg(QLatin1String(name))));
      QAccessibleInterface* accessible = QAccessible::queryAccessibleInterface(item);
      QVERIFY2(
        accessible != nullptr && !accessible->text(QAccessible::Name).trimmed().isEmpty(),
        qPrintable(QStringLiteral("Titlebar control must remain accessible: %1").arg(QLatin1String(name))));
    }
    QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
  }

  void navigationRailSwitchesAllFourPagesAndShowsBadges()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QCoreApplication::processEvents();

    QObject* rail = findRequired(window, "navigationRail");
    QVERIFY2(rail != nullptr, "Expected navigationRail in Main window.");

    QObject* navOverview = findRequired(window, "navOverviewButton");
    QObject* navReview = findRequired(window, "navReviewButton");
    QObject* navLocations = findRequired(window, "navLocationsButton");
    QObject* navHealth = findRequired(window, "navHealthButton");
    QVERIFY(navOverview != nullptr);
    QVERIFY(navReview != nullptr);
    QVERIFY(navLocations != nullptr);
    QVERIFY(navHealth != nullptr);

    // Default startup page is Overview (0).
    QCOMPARE(window->property("activePageIndex").toInt(), 0);

    for (QObject* tab : {navOverview, navReview, navLocations, navHealth})
    {
      QAccessibleInterface* iface = QAccessible::queryAccessibleInterface(tab);
      QVERIFY(iface != nullptr);
      QCOMPARE(iface->role(), QAccessible::PageTab);
      QVERIFY(!iface->text(QAccessible::Name).trimmed().isEmpty());
    }

    const QList<QObject*> railTabs{navOverview, navReview, navLocations, navHealth};
    const auto assertOnlyRailTabSelected = [&railTabs](const int expectedIndex) {
      for (int i = 0; i < railTabs.size(); ++i)
      {
        QObject* tab = railTabs.at(i);
        const bool expected = (i == expectedIndex);
        QCOMPARE(tab->property("checked").toBool(), expected);
        QAccessibleInterface* iface = QAccessible::queryAccessibleInterface(tab);
        QVERIFY(iface != nullptr);
        QCOMPARE(iface->state().selected, expected);
      }
    };

    assertOnlyRailTabSelected(0);

    // Re-clicking the active tab must keep it checked/selected.
    QVERIFY(QMetaObject::invokeMethod(navOverview, "click"));
    QCOMPARE(window->property("activePageIndex").toInt(), 0);
    assertOnlyRailTabSelected(0);

    QVERIFY(QMetaObject::invokeMethod(navReview, "click"));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 1);
    assertOnlyRailTabSelected(1);

    QVERIFY(QMetaObject::invokeMethod(navLocations, "click"));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 2);
    assertOnlyRailTabSelected(2);

    QVERIFY(QMetaObject::invokeMethod(navHealth, "click"));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 3);
    assertOnlyRailTabSelected(3);

    QVERIFY(QMetaObject::invokeMethod(navOverview, "click"));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 0);
    assertOnlyRailTabSelected(0);

    // navigateToPage(int) helper switches pages cleanly too.
    QVERIFY(QMetaObject::invokeMethod(window, "navigateToPage", Q_ARG(QVariant, 2)));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 2);
    assertOnlyRailTabSelected(2);

    // Locations badge reflects enabled scope count.
    QObject* locationsBadge = findRequired(window, "navLocationsCountBadge");
    QVERIFY(locationsBadge != nullptr);
    QTRY_VERIFY(locationsBadge->property("visible").toBool());
    QCOMPARE(navLocations->property("badgeCount").toInt(), 1);

    fixture.controller.setScopeEnabled(QStringLiteral("C:/fixture"), false);
    QTRY_COMPARE(navLocations->property("badgeCount").toInt(), 0);
    QTRY_VERIFY(!locationsBadge->property("visible").toBool());
    fixture.controller.setScopeEnabled(QStringLiteral("C:/fixture"), true);
    QTRY_COMPARE(navLocations->property("badgeCount").toInt(), 1);
    QTRY_VERIFY(locationsBadge->property("visible").toBool());

    // Health attention dot tracks active issues, cache attention, and unresolved trash history.
    QObject* healthDot = findRequired(window, "navHealthAttentionDot");
    QVERIFY(healthDot != nullptr);
    // MockAppController starts with 1 active directory issue.
    QTRY_VERIFY(healthDot->property("visible").toBool());
    QVERIFY(navHealth->property("attentionActive").toBool());

    fixture.controller.setDirectoryIssueCounts(0, 0);
    QTRY_VERIFY(!healthDot->property("visible").toBool());
    QVERIFY(!navHealth->property("attentionActive").toBool());

    fixture.controller.setUnresolvedTrashHistoryState(2, false);
    QTRY_VERIFY(healthDot->property("visible").toBool());
    QVERIFY(navHealth->property("attentionActive").toBool());

    fixture.controller.setUnresolvedTrashHistoryState(0, false);
    QTRY_VERIFY(!healthDot->property("visible").toBool());

    fixture.controller.setCacheHealthCounts(0, 0, 1, 0);
    QTRY_VERIFY(healthDot->property("visible").toBool());
    QVERIFY(navHealth->property("attentionActive").toBool());

    fixture.controller.setCacheHealthCounts(0, 0, 0, 0);
    QTRY_VERIFY(!healthDot->property("visible").toBool());

    // HealthPage's "Last scan details" card turns red when a scan fails, and the nav dot shows it
    // as critical.
    window->setProperty("retainedScanFailureText", QStringLiteral("Drive disconnected during scan."));
    QTRY_VERIFY(healthDot->property("visible").toBool());
    QVERIFY(navHealth->property("attentionActive").toBool());
    QVERIFY(navHealth->property("attentionCritical").toBool());
    window->setProperty("retainedScanFailureText", QString());
    QTRY_VERIFY(!healthDot->property("visible").toBool());

    // OperationStrip-only alerts (reset required, deferred volumes) must NOT light up the Health dot.
    fixture.controller.setScanIndexResetState(true, false, 1024);
    fixture.controller.setProgressBreakdown(
      {},
      {QVariantMap{{QStringLiteral("label"), QStringLiteral("D:/")},
                   {QStringLiteral("deferred"), true}}});
    QTest::qWait(40);
    QVERIFY(!healthDot->property("visible").toBool());
    QVERIFY(!navHealth->property("attentionActive").toBool());
    fixture.controller.setScanIndexResetState(false, false, 0);
    fixture.controller.setProgressBreakdown({}, {});
    QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
  }

  void locationsPageUsesCheckBoxesShowsCapacityAndCollapsesSkippedFolders()
  {
    UiFixture fixture;
    constexpr qint64 kGiB = 1024LL * 1024LL * 1024LL;
    fixture.controller.setScopeStorageInfo(QVariantMap{
      {QStringLiteral("C:/"),
       QVariantMap{
         {QStringLiteral("label"), QStringLiteral("System")},
         {QStringLiteral("freeBytes"), qint64{120 * kGiB}},
         {QStringLiteral("totalBytes"), qint64{500 * kGiB}},
         {QStringLiteral("valid"), true},
         {QStringLiteral("healthState"), 1},
         {QStringLiteral("healthWarning"), QString()},
       }},
    });
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QCoreApplication::processEvents();

    QObject* navLocations = findRequired(window, "navLocationsButton");
    QVERIFY(navLocations != nullptr);
    QVERIFY(QMetaObject::invokeMethod(navLocations, "click"));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 2);

    QObject* locationsPage = findRequired(window, "locationsPage");
    QVERIFY2(locationsPage != nullptr, "Expected locationsPage in Main window.");

    // Zero FluentToggle instances inside LocationsPage (CheckBox-based rows).
    const QList<QObject*> allDescendants = locationsPage->findChildren<QObject*>();
    for (QObject* descendant : allDescendants)
    {
      const QString className = QString::fromLatin1(descendant->metaObject()->className());
      QVERIFY2(
        !className.startsWith(QStringLiteral("FluentToggle")),
        qPrintable(QStringLiteral("Unexpected FluentToggle in LocationsPage: %1").arg(className)));
    }

    QObject* includedToggle = findRequired(window, "includedScopeToggle_0");
    QVERIFY(includedToggle != nullptr);
    QVERIFY2(
      QString::fromLatin1(includedToggle->metaObject()->className())
        .contains(QStringLiteral("CheckBox")),
      qPrintable(QStringLiteral("Expected CheckBox for includedScopeToggle_0, got %1")
                   .arg(QString::fromLatin1(includedToggle->metaObject()->className()))));

    // Capacity bar and capacity text populated from scopeStorageInfo.
    QObject* capacityBar = findRequired(window, "includedScopeCapacityBar_0");
    QObject* capacityText = findRequired(window, "includedScopeCapacityText_0");
    QVERIFY(capacityBar != nullptr);
    QVERIFY(capacityText != nullptr);
    QTRY_VERIFY(capacityBar->property("visible").toBool());
    QVERIFY(capacityText->property("text").toString().contains(QStringLiteral("free of")));

    // Skipped folders collapsed by default with count badge.
    QObject* skippedToggle = findRequired(window, "skippedFoldersToggleButton");
    QObject* skippedContent = findRequired(window, "skippedFoldersContent");
    QObject* skippedBadge = findRequired(window, "skippedFoldersCountBadge");
    QVERIFY(skippedToggle != nullptr);
    QVERIFY(skippedContent != nullptr);
    QVERIFY(skippedBadge != nullptr);
    QVERIFY(!skippedContent->property("visible").toBool());
    QVERIFY(skippedBadge->property("text").toString().contains(QStringLiteral("1")));

    QVERIFY(QMetaObject::invokeMethod(skippedToggle, "click"));
    QTRY_VERIFY(skippedContent->property("visible").toBool());
    QObject* excludedToggle = findRequired(window, "excludedScopeToggle_0");
    QVERIFY(excludedToggle != nullptr);
    QVERIFY2(
      QString::fromLatin1(excludedToggle->metaObject()->className())
        .contains(QStringLiteral("CheckBox")),
      qPrintable(QStringLiteral("Expected CheckBox for excludedScopeToggle_0, got %1")
                   .arg(QString::fromLatin1(excludedToggle->metaObject()->className()))));

    // Prioritize largest files card bound to cleanupModeEnabled with scan-active lock.
    QObject* priorityCard = findRequired(window, "prioritizeLargestFilesCard");
    QObject* cleanupToggle = findRequired(window, "locationsCleanupModeToggle");
    QObject* settingsCleanupToggle = findRequired(window, "settingsCleanupModeCheckBox");
    QObject* addScopeButton = findRequired(window, "addScopeButton");
    QVERIFY(priorityCard != nullptr);
    QVERIFY(cleanupToggle != nullptr);
    QVERIFY(settingsCleanupToggle != nullptr);
    QVERIFY(addScopeButton != nullptr);
    QVERIFY(!fixture.controller.cleanupModeEnabled());
    QVERIFY(!cleanupToggle->property("checked").toBool());
    QVERIFY(!settingsCleanupToggle->property("checked").toBool());

    QVERIFY(QMetaObject::invokeMethod(cleanupToggle, "click"));
    QTRY_VERIFY(fixture.controller.cleanupModeEnabled());
    QTRY_VERIFY(cleanupToggle->property("checked").toBool());
    QTRY_VERIFY(settingsCleanupToggle->property("checked").toBool());

    // After a click, the CheckBox binding must still follow updates from outside or from Settings
    // -> Scanning.
    fixture.controller.setCleanupModeEnabled(false);
    QTRY_VERIFY(!cleanupToggle->property("checked").toBool());
    QTRY_VERIFY(!settingsCleanupToggle->property("checked").toBool());

    QVERIFY(QMetaObject::invokeMethod(settingsCleanupToggle, "click"));
    QTRY_VERIFY(fixture.controller.cleanupModeEnabled());
    QTRY_VERIFY(settingsCleanupToggle->property("checked").toBool());
    QTRY_VERIFY(cleanupToggle->property("checked").toBool());

    fixture.controller.setCleanupModeEnabled(false);
    QTRY_VERIFY(!settingsCleanupToggle->property("checked").toBool());
    QTRY_VERIFY(!cleanupToggle->property("checked").toBool());

    // Scanning locks all scope edits and cleanup priority toggle.
    fixture.controller.setScanning(true);
    QTRY_VERIFY(!includedToggle->property("enabled").toBool());
    QTRY_VERIFY(!excludedToggle->property("enabled").toBool());
    QTRY_VERIFY(!addScopeButton->property("enabled").toBool());
    QTRY_VERIFY(!cleanupToggle->property("enabled").toBool());

    fixture.controller.setScanning(false);
    QTRY_VERIFY(includedToggle->property("enabled").toBool());
    QTRY_VERIFY(excludedToggle->property("enabled").toBool());
    QTRY_VERIFY(addScopeButton->property("enabled").toBool());
    QTRY_VERIFY(cleanupToggle->property("enabled").toBool());
    QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
  }

  void healthPageCardsOpenExistingDialogsAndSettingsCategoriesPreserveContracts()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QCoreApplication::processEvents();

    QObject* navHealth = findRequired(window, "navHealthButton");
    QVERIFY(navHealth != nullptr);
    QVERIFY(QMetaObject::invokeMethod(navHealth, "click"));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 3);

    QObject* healthPage = findRequired(window, "healthPage");
    QVERIFY2(healthPage != nullptr, "Expected healthPage in Main window.");
    for (const char* cardName :
         {"healthIssuesCard", "healthCacheCard", "healthScanDetailsCard",
          "healthTrashRecoveryCard"})
    {
      QVERIFY2(
        findRequired(window, cardName) != nullptr,
        qPrintable(QStringLiteral("Missing HealthPage card: %1").arg(QLatin1String(cardName))));
    }

    const struct CardDialogPair
    {
      const char* buttonName;
      const char* dialogName;
    } pairs[] = {
      {"healthOpenIssuesButton", "scanIssuesDialog"},
      {"healthOpenCacheButton", "cacheHealthDialog"},
      {"healthOpenScanDetailsButton", "scanDetailsDialog"},
      {"healthOpenTrashRecoveryButton", "unresolvedTrashHistoryDialog"},
    };
    for (const auto& pair : pairs)
    {
      QObject* button = findRequired(window, pair.buttonName);
      QObject* dialog = findRequired(window, pair.dialogName);
      QVERIFY2(button != nullptr, pair.buttonName);
      QVERIFY2(dialog != nullptr, pair.dialogName);
      QVERIFY(QMetaObject::invokeMethod(button, "click"));
      QTRY_VERIFY_WITH_TIMEOUT(dialog->property("visible").toBool(), 1000);
      QVERIFY(QMetaObject::invokeMethod(dialog, "close"));
      QTRY_VERIFY_WITH_TIMEOUT(!dialog->property("visible").toBool(), 1000);
    }

    QObject* settingsButton = findRequired(window, "settingsButton");
    QObject* settingsDialog = findRequired(window, "settingsDialog");
    QVERIFY(settingsButton != nullptr);
    QVERIFY(settingsDialog != nullptr);
    QVERIFY(QMetaObject::invokeMethod(settingsButton, "click"));
    QTRY_VERIFY_WITH_TIMEOUT(settingsDialog->property("visible").toBool(), 1000);

    QObject* navAppearance = findRequired(window, "settingsNavAppearance");
    QObject* navGeneral = findRequired(window, "settingsNavGeneral");
    QObject* navScanning = findRequired(window, "settingsNavScanning");
    QObject* navStorage = findRequired(window, "settingsNavStorage");
    QObject* settingsFlickable = findRequired(window, "settingsFlickable");
    QVERIFY(navAppearance != nullptr);
    QVERIFY(navGeneral != nullptr);
    QVERIFY(navScanning != nullptr);
    QVERIFY(navStorage != nullptr);
    QVERIFY(settingsFlickable != nullptr);

    const QList<QObject*> categoryTabs{navAppearance, navGeneral, navScanning, navStorage};
    const auto assertOnlyCategorySelected = [&categoryTabs](const int expectedIndex) {
      for (int i = 0; i < categoryTabs.size(); ++i)
      {
        QObject* tab = categoryTabs.at(i);
        const bool expected = (i == expectedIndex);
        QCOMPARE(tab->property("checked").toBool(), expected);
        QAccessibleInterface* iface = QAccessible::queryAccessibleInterface(tab);
        QVERIFY(iface != nullptr);
        QCOMPARE(iface->state().selected, expected);
      }
    };

    QVERIFY(QMetaObject::invokeMethod(navAppearance, "click"));
    QTRY_COMPARE(settingsDialog->property("activeCategoryIndex").toInt(), 0);
    assertOnlyCategorySelected(0);
    QTRY_VERIFY(findRequired(window, "settingsThemeComboBox")->property("visible").toBool());

    // Re-clicking active category must keep it selected and not latch followBottom on short pages.
    QVERIFY(QMetaObject::invokeMethod(navAppearance, "click"));
    QCOMPARE(settingsDialog->property("activeCategoryIndex").toInt(), 0);
    assertOnlyCategorySelected(0);
    QCoreApplication::processEvents();
    QVERIFY(!settingsFlickable->property("followBottom").toBool());

    QVERIFY(QMetaObject::invokeMethod(navGeneral, "click"));
    QTRY_COMPARE(settingsDialog->property("activeCategoryIndex").toInt(), 1);
    assertOnlyCategorySelected(1);
    QTRY_VERIFY(findRequired(window, "minimizeToTrayCheckBox")->property("visible").toBool());
    QTRY_VERIFY(
      findRequired(window, "recycleCompletionSoundCheckBox")->property("visible").toBool());
    QCoreApplication::processEvents();
    QVERIFY(!settingsFlickable->property("followBottom").toBool());

    QVERIFY(QMetaObject::invokeMethod(navScanning, "click"));
    QTRY_COMPARE(settingsDialog->property("activeCategoryIndex").toInt(), 2);
    assertOnlyCategorySelected(2);
    QTRY_VERIFY(findRequired(window, "hashDuringDiscoveryCheckBox")->property("visible").toBool());
    QCoreApplication::processEvents();
    QVERIFY(!settingsFlickable->property("followBottom").toBool());

    QVERIFY(QMetaObject::invokeMethod(navStorage, "click"));
    QTRY_COMPARE(settingsDialog->property("activeCategoryIndex").toInt(), 3);
    assertOnlyCategorySelected(3);
    QCoreApplication::processEvents();
    QVERIFY(!settingsFlickable->property("followBottom").toBool());
    QCOMPARE(settingsFlickable->property("contentY").toReal(), 0.0);
    QTRY_VERIFY(findRequired(window, "minimumFreeDiskSpaceSlider")->property("visible").toBool());
    QTRY_VERIFY(findRequired(window, "minimumFreeDiskSpaceField")->property("visible").toBool());
    QTRY_VERIFY(findRequired(window, "storageMaintenanceCard")->property("visible").toBool());
    QTRY_VERIFY(findRequired(window, "changeDatabaseLocationButton")->property("visible").toBool());

    QVERIFY(QMetaObject::invokeMethod(settingsDialog, "close"));
    QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
  }

  void operationStripHidesRoutinePreviousResultsBannerAndShowsActionableAlerts()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QCoreApplication::processEvents();

    QObject* operationStrip = findRequired(window, "operationStrip");
    QVERIFY(operationStrip != nullptr);

    // Routine previous results and real C++ routine status messages must NOT
    // show a permanent top warning banner.
    fixture.controller.setShowingPreviousResults(true);
    const QStringList routineStatuses{
      QStringLiteral("Ready"),
      QStringLiteral("Saved results ready."),
      QStringLiteral("Results ready. Showing 2 duplicate groups."),
      QStringLiteral("Results ready. 2 duplicate groups found."),
      QStringLiteral("Scan completed. Checked 1,200 files."),
      QStringLiteral("Cleanup mode: bigger duplicates are found first."),
      QStringLiteral("Deduplicate mode: all files are scanned evenly."),
      QStringLiteral("Files will be checked while the scan is still finding them."),
      QStringLiteral("The scan will find all files first, then check them."),
      QStringLiteral("Done. Start a scan when you're ready."),
    };
    for (const QString& routineStatus : routineStatuses)
    {
      fixture.controller.setStatusMessage(routineStatus);
      QTRY_VERIFY2(
        !operationStrip->property("visible").toBool(),
        qPrintable(QStringLiteral("OperationStrip unexpectedly visible for routine status: %1")
                     .arg(routineStatus)));
    }

    // Actionable error/block status messages still surface in OperationStrip.
    fixture.controller.setStatusMessage(
      QStringLiteral("Couldn't open saved scan data. Try Clear saved data in Settings."));
    QTRY_VERIFY(operationStrip->property("visible").toBool());

    fixture.controller.setStatusMessage(QStringLiteral("Ready"));
    QTRY_VERIFY(!operationStrip->property("visible").toBool());

    // Active scan shows the unified strip.
    fixture.controller.setScanning(true);
    QTRY_VERIFY(operationStrip->property("visible").toBool());
    fixture.controller.setScanning(false);
    QTRY_VERIFY(!operationStrip->property("visible").toBool());

    // Low disk space blocking scan shows the strip.
    constexpr qint64 kGiB = 1024LL * 1024LL * 1024LL;
    fixture.controller.setDatabaseFreeBytes(1 * kGiB);
    QTRY_VERIFY(operationStrip->property("visible").toBool());
    fixture.controller.setDatabaseFreeBytes(50 * kGiB);
    QTRY_VERIFY(!operationStrip->property("visible").toBool());

    // Required scan index reset shows the strip.
    fixture.controller.setScanIndexResetState(true, false, 2 * kGiB);
    QTRY_VERIFY(operationStrip->property("visible").toBool());
    fixture.controller.setScanIndexResetState(false, false, 0);
    QTRY_VERIFY(!operationStrip->property("visible").toBool());

    // Terminal scan failure shows the strip.
    fixture.controller.setScanTerminationReason(9);
    fixture.controller.setStatusMessage(QStringLiteral("Scan failed: Disk I/O error"));
    QTRY_VERIFY(operationStrip->property("visible").toBool());
    QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
  }

  void noHardcodedHexColorsOutsideFluentTheme()
  {
    const QDir qmlDir(QFileInfo(QString::fromUtf8(__FILE__)).absoluteDir().filePath(QStringLiteral("../qml")));
    QVERIFY2(qmlDir.exists(), qPrintable(qmlDir.absolutePath()));

    const QStringList qmlFiles = qmlDir.entryList(QStringList{QStringLiteral("*.qml")}, QDir::Files, QDir::Name);
    QVERIFY(!qmlFiles.isEmpty());

    const QRegularExpression hexColorPattern(QStringLiteral("[\"']#[0-9A-Fa-f]{3,8}[\"']"));
    QStringList violations;
    for (const QString& fileName : qmlFiles)
    {
      if (fileName.compare(QStringLiteral("FluentTheme.qml"), Qt::CaseInsensitive) == 0)
      {
        continue;
      }
      QFile file(qmlDir.filePath(fileName));
      QVERIFY2(file.open(QIODevice::ReadOnly | QIODevice::Text), qPrintable(file.fileName()));
      const QString content = QString::fromUtf8(file.readAll());
      const QStringList lines = content.split(u'\n');
      for (int lineIndex = 0; lineIndex < lines.size(); ++lineIndex)
      {
        const QRegularExpressionMatch match = hexColorPattern.match(lines.at(lineIndex));
        if (match.hasMatch())
        {
          violations.push_back(QStringLiteral("%1:%2: %3")
                                 .arg(fileName)
                                 .arg(lineIndex + 1)
                                 .arg(match.captured(0)));
        }
      }
    }
    QVERIFY2(
      violations.isEmpty(),
      qPrintable(QStringLiteral("Hardcoded hex colors found outside FluentTheme.qml:\n%1")
                   .arg(violations.join(u'\n'))));
  }

  void reviewPageDefaultsToGridPersistsListToggleAndShowsVideoIconBadgeWithoutDuration()
  {
    const auto restoreViewMode = qScopeGuard([]() {
      QSettings settings;
      settings.setValue(QStringLiteral("WorkspaceLayoutV1/reviewViewMode"), QStringLiteral("grid"));
      settings.sync();
    });
    const QRegularExpression durationPattern(QStringLiteral("\\b\\d{1,2}:\\d{2}\\b"));
    {
      UiFixture fixture;
      fixture.controller.populateModels();
      fixture.controller.setFirstDuplicateGroupMediaLabel(QStringLiteral("Video"));
      QQuickWindow* window = fixture.load();
      QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
      window->show();
      QVERIFY(QMetaObject::invokeMethod(window, "navigateToPage", Q_ARG(QVariant, 1)));
      QTRY_COMPARE(window->property("activePageIndex").toInt(), 1);
      QTest::qWait(100);

      auto* reviewPage = qobject_cast<QQuickItem*>(findRequired(window, "reviewPage"));
      auto* viewToggle = qobject_cast<QQuickItem*>(findRequired(window, "reviewViewModeToggle"));
      auto* listView = qobject_cast<QQuickItem*>(findRequired(window, "groupsListView"));
      auto* gridView = qobject_cast<QQuickItem*>(findRequired(window, "groupsGridView"));
      QObject* listButton = findRequired(window, "viewModeListButton");
      QObject* gridButton = findRequired(window, "viewModeGridButton");
      QVERIFY2(reviewPage != nullptr, "Expected reviewPage in Main window.");
      QVERIFY2(viewToggle != nullptr, "Expected reviewViewModeToggle inside ReviewPage.");
      QVERIFY2(listView != nullptr, "Expected groupsListView inside ReviewPage.");
      QVERIFY2(gridView != nullptr, "Expected groupsGridView inside ReviewPage.");
      QVERIFY2(listButton != nullptr, "Expected viewModeListButton inside reviewViewModeToggle.");
      QVERIFY2(gridButton != nullptr, "Expected viewModeGridButton inside reviewViewModeToggle.");

      // Default is grid.
      QCOMPARE(viewToggle->property("currentMode").toString(), QStringLiteral("grid"));
      QTRY_VERIFY(gridView->isVisible());
      QVERIFY(!listView->isVisible());
      QTRY_VERIFY(fixture.controller.visibleDuplicateGroupReports() > 0);
      QVERIFY(fixture.controller.lastVisibleDuplicateGroupKeys().contains(QStringLiteral("group-1")));

      // Video card shows video icon badge ONLY (no duration strings like 01:42).
      QObject* gridCard = findRequired(window, "duplicateGroupGridCard");
      QVERIFY(gridCard != nullptr);
      QObject* videoBadge = findRequired(gridCard, "groupVideoBadge");
      QVERIFY(videoBadge != nullptr);
      QTRY_VERIFY(videoBadge->property("visible").toBool());
      for (QObject* child : gridCard->findChildren<QObject*>())
      {
        const QVariant textProp = child->property("text");
        if (textProp.isValid() && textProp.typeId() == QMetaType::QString)
        {
          QVERIFY2(
            !durationPattern.match(textProp.toString()).hasMatch(),
            qPrintable(QStringLiteral("Unexpected duration text in video grid card: %1")
                         .arg(textProp.toString())));
        }
      }

      // Photo card hides video icon badge (re-fetch after model reset replaces delegate).
      fixture.controller.setFirstDuplicateGroupMediaLabel(QStringLiteral("Photo"));
      QTRY_VERIFY_WITH_TIMEOUT([window]() {
        QObject* card = findRequired(window, "duplicateGroupGridCard");
        QObject* badge = card ? findRequired(card, "groupVideoBadge") : nullptr;
        return badge != nullptr && !badge->property("visible").toBool();
      }(), 2000);
      fixture.controller.setFirstDuplicateGroupMediaLabel(QStringLiteral("Video"));
      QTRY_VERIFY_WITH_TIMEOUT([window]() {
        QObject* card = findRequired(window, "duplicateGroupGridCard");
        QObject* badge = card ? findRequired(card, "groupVideoBadge") : nullptr;
        return badge != nullptr && badge->property("visible").toBool();
      }(), 2000);

      // Clicking grid groupMarkCheck must keep checkState bound when rejected/updated externally.
      QObject* freshGridCard = findRequired(window, "duplicateGroupGridCard");
      QVERIFY(freshGridCard != nullptr);
      QObject* gridCheck = findRequired(freshGridCard, "groupMarkCheck");
      QVERIFY(gridCheck != nullptr);
      QTRY_COMPARE(gridCheck->property("checkState").toInt(), int(Qt::Unchecked));
      QVERIFY(QMetaObject::invokeMethod(gridCheck, "click"));
      QCOMPARE(fixture.controller.lastBulkMarkGroupKey(), QStringLiteral("group-1"));
      QCOMPARE(fixture.controller.lastBulkMarkValue(), true);
      QCOMPARE(gridCheck->property("checkState").toInt(), int(Qt::Unchecked));
      fixture.controller.setFirstDuplicateGroupMarkState(Qt::Checked);
      QTRY_VERIFY_WITH_TIMEOUT([window]() {
        QObject* card = findRequired(window, "duplicateGroupGridCard");
        QObject* check = card ? findRequired(card, "groupMarkCheck") : nullptr;
        return check != nullptr && check->property("checkState").toInt() == int(Qt::Checked);
      }(), 2000);
      fixture.controller.setFirstDuplicateGroupMarkState(Qt::Unchecked);
      QTRY_VERIFY_WITH_TIMEOUT([window]() {
        QObject* card = findRequired(window, "duplicateGroupGridCard");
        QObject* check = card ? findRequired(card, "groupMarkCheck") : nullptr;
        return check != nullptr && check->property("checkState").toInt() == int(Qt::Unchecked);
      }(), 2000);

      // Toggle to list mode and verify persistence + video badge without duration + visible-group reporting.
      const int reportsBeforeToggle = fixture.controller.visibleDuplicateGroupReports();
      QVERIFY(QMetaObject::invokeMethod(listButton, "click"));
      QTRY_COMPARE(viewToggle->property("currentMode").toString(), QStringLiteral("list"));
      QTRY_VERIFY(listView->isVisible());
      QVERIFY(!gridView->isVisible());
      QVERIFY(listView->property("reuseItems").toBool());
      QTRY_VERIFY(fixture.controller.visibleDuplicateGroupReports() > reportsBeforeToggle);
      QVERIFY(fixture.controller.lastVisibleDuplicateGroupKeys().contains(QStringLiteral("group-1")));

      QObject* listRow = findRequired(window, "duplicateGroupDelegate");
      QVERIFY(listRow != nullptr);
      QObject* listVideoBadge = findRequired(listRow, "groupVideoBadge");
      QVERIFY(listVideoBadge != nullptr);
      QTRY_VERIFY(listVideoBadge->property("visible").toBool());
      for (QObject* child : listRow->findChildren<QObject*>())
      {
        const QVariant textProp = child->property("text");
        if (textProp.isValid() && textProp.typeId() == QMetaType::QString)
        {
          QVERIFY2(
            !durationPattern.match(textProp.toString()).hasMatch(),
            qPrintable(QStringLiteral("Unexpected duration text in video list row: %1")
                         .arg(textProp.toString())));
        }
      }
      // Clicking list groupMarkCheck must keep checkState bound under reuseItems: true.
      QObject* listCheck = findRequired(listRow, "groupMarkCheck");
      QVERIFY(listCheck != nullptr);
      QTRY_COMPARE(listCheck->property("checkState").toInt(), int(Qt::Unchecked));
      QVERIFY(QMetaObject::invokeMethod(listCheck, "click"));
      QCOMPARE(fixture.controller.lastBulkMarkGroupKey(), QStringLiteral("group-1"));
      QCOMPARE(fixture.controller.lastBulkMarkValue(), true);
      QCOMPARE(listCheck->property("checkState").toInt(), int(Qt::Unchecked));
      fixture.controller.setFirstDuplicateGroupMarkState(Qt::Checked);
      QTRY_VERIFY_WITH_TIMEOUT([window]() {
        QObject* row = findRequired(window, "duplicateGroupDelegate");
        QObject* check = row ? findRequired(row, "groupMarkCheck") : nullptr;
        return check != nullptr && check->property("checkState").toInt() == int(Qt::Checked);
      }(), 2000);
      QObject* checkedListCheck =
        findRequired(findRequired(window, "duplicateGroupDelegate"), "groupMarkCheck");
      QVERIFY(checkedListCheck != nullptr);
      QVERIFY(QMetaObject::invokeMethod(checkedListCheck, "click"));
      QCOMPARE(fixture.controller.lastBulkMarkValue(), false);
      QCOMPARE(checkedListCheck->property("checkState").toInt(), int(Qt::Checked));
      fixture.controller.setFirstDuplicateGroupMarkState(Qt::Unchecked);
      QTRY_VERIFY_WITH_TIMEOUT([window]() {
        QObject* row = findRequired(window, "duplicateGroupDelegate");
        QObject* check = row ? findRequired(row, "groupMarkCheck") : nullptr;
        return check != nullptr && check->property("checkState").toInt() == int(Qt::Unchecked);
      }(), 2000);
      QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
    }

    QSettings persisted;
    persisted.sync();
    QCOMPARE(
      persisted.value(QStringLiteral("WorkspaceLayoutV1/reviewViewMode")).toString(),
      QStringLiteral("list"));

    {
      UiFixture restarted;
      restarted.controller.populateModels();
      QQuickWindow* window = restarted.load();
      QVERIFY2(window != nullptr, qPrintable(warningReport(restarted.warnings)));
      window->show();
      QVERIFY(QMetaObject::invokeMethod(window, "navigateToPage", Q_ARG(QVariant, 1)));
      QTRY_COMPARE(window->property("activePageIndex").toInt(), 1);
      QTest::qWait(100);

      auto* viewToggle = qobject_cast<QQuickItem*>(findRequired(window, "reviewViewModeToggle"));
      auto* listView = qobject_cast<QQuickItem*>(findRequired(window, "groupsListView"));
      auto* gridView = qobject_cast<QQuickItem*>(findRequired(window, "groupsGridView"));
      QObject* gridButton = findRequired(window, "viewModeGridButton");
      QVERIFY(viewToggle != nullptr && listView != nullptr && gridView != nullptr && gridButton != nullptr);
      QCOMPARE(viewToggle->property("currentMode").toString(), QStringLiteral("list"));
      QTRY_VERIFY(listView->isVisible());
      QVERIFY(!gridView->isVisible());

      // Restore default grid mode so later tests see a clean default state.
      QVERIFY(QMetaObject::invokeMethod(gridButton, "click"));
      QTRY_COMPARE(viewToggle->property("currentMode").toString(), QStringLiteral("grid"));
      QVERIFY2(restarted.warnings.isEmpty(), qPrintable(warningReport(restarted.warnings)));
    }

    persisted.sync();
    QCOMPARE(
      persisted.value(QStringLiteral("WorkspaceLayoutV1/reviewViewMode")).toString(),
      QStringLiteral("grid"));
  }

  void stagingDockVisibilityRedDangerButtonAndScrollClearanceAt1024x640()
  {
    const auto restoreViewMode = qScopeGuard([]() {
      QSettings settings;
      settings.setValue(QStringLiteral("WorkspaceLayoutV1/reviewViewMode"), QStringLiteral("grid"));
      settings.sync();
    });
    UiFixture fixture;
    fixture.controller.populateModels();
    fixture.controller.setDuplicateGroupRowCount(40);
    fixture.controller.setMarkedForTrashSummary(0, 0);
    fixture.controller.setCanMoveMarkedToTrash(false);
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->resize(1024, 640);
    window->show();
    QVERIFY(QMetaObject::invokeMethod(window, "navigateToPage", Q_ARG(QVariant, 1)));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 1);
    QTRY_COMPARE(window->size(), QSize(1024, 640));
    QTest::qWait(100);

    auto* stagingDock = qobject_cast<QQuickItem*>(findRequired(window, "stagingDock"));
    auto* trashButton = qobject_cast<QQuickItem*>(findRequired(window, "trashButton"));
    auto* listView = qobject_cast<QQuickItem*>(findRequired(window, "groupsListView"));
    auto* gridView = qobject_cast<QQuickItem*>(findRequired(window, "groupsGridView"));
    QObject* listButton = findRequired(window, "viewModeListButton");
    QObject* gridButton = findRequired(window, "viewModeGridButton");
    QVERIFY2(stagingDock != nullptr, "Expected stagingDock overlay in Main window.");
    QVERIFY2(trashButton != nullptr, "Expected trashButton inside StagingDock.");
    QVERIFY2(listView != nullptr, "Expected groupsListView inside ReviewPage.");
    QVERIFY2(gridView != nullptr, "Expected groupsGridView inside ReviewPage.");
    QVERIFY(listButton != nullptr && gridButton != nullptr);

    // Hidden when nothing is marked, no trash operation active, and no unresolved history.
    QTRY_VERIFY(!stagingDock->isVisible());

    // Visible when unresolved trash history exists alone.
    fixture.controller.setUnresolvedTrashHistoryState(2, false);
    QTRY_VERIFY(stagingDock->isVisible());
    fixture.controller.setUnresolvedTrashHistoryState(0, false);
    QTRY_VERIFY(!stagingDock->isVisible());

    // Visible when trash operation is in progress alone.
    fixture.controller.setTrashMoveProgress(true, 1, 4, QStringLiteral("Moving files"));
    QTRY_VERIFY(stagingDock->isVisible());
    fixture.controller.setTrashMoveProgress(false, 0, 0, {});
    QTRY_VERIFY(!stagingDock->isVisible());

    // Visible with red danger button when files are marked and can move.
    fixture.controller.setMarkedForTrashSummary(3, 45LL * 1024 * 1024);
    fixture.controller.setCanMoveMarkedToTrash(true);
    QTRY_VERIFY(stagingDock->isVisible());
    QTRY_VERIFY(trashButton->property("enabled").toBool());
    QCOMPARE(trashButton->property("kind").toString(), QStringLiteral("danger"));

    // GridView clearance at 1024x640.
    QVERIFY(QMetaObject::invokeMethod(gridButton, "click"));
    QTRY_VERIFY(gridView->isVisible());
    QTRY_VERIFY(gridView->height() > 0.0);
    const qreal requiredClearance = stagingDock->height() + 16.0;
    QTRY_VERIFY2(
      gridView->property("bottomMargin").toReal() >= requiredClearance,
      qPrintable(QStringLiteral("Grid bottomMargin %1 < required %2")
                   .arg(gridView->property("bottomMargin").toReal())
                   .arg(requiredClearance)));
    const qreal gridMaxY = qMax(
      qreal(0.0),
      gridView->property("contentHeight").toReal()
        + gridView->property("bottomMargin").toReal()
        - gridView->height());
    QVERIFY(gridView->setProperty("contentY", gridMaxY));
    QTest::qWait(80);
    QQuickItem* lastGridCard = nullptr;
    QMetaObject::invokeMethod(
      gridView, "itemAtIndex", Q_RETURN_ARG(QQuickItem*, lastGridCard), Q_ARG(int, 39));
    QVERIFY(lastGridCard != nullptr);
    QVERIFY2(
      itemRectIn(lastGridCard, window->contentItem()).bottom()
        <= itemRectIn(stagingDock, window->contentItem()).top() + 1.0,
      qPrintable(QStringLiteral("Last grid card bottom %1 obscured by stagingDock top %2")
                   .arg(itemRectIn(lastGridCard, window->contentItem()).bottom())
                   .arg(itemRectIn(stagingDock, window->contentItem()).top())));

    // ListView clearance at 1024x640.
    QVERIFY(QMetaObject::invokeMethod(listButton, "click"));
    QTRY_VERIFY(listView->isVisible());
    QTRY_VERIFY(listView->height() > 0.0);
    QTRY_VERIFY2(
      listView->property("bottomMargin").toReal() >= requiredClearance,
      qPrintable(QStringLiteral("List bottomMargin %1 < required %2")
                   .arg(listView->property("bottomMargin").toReal())
                   .arg(requiredClearance)));
    const qreal listMaxY = qMax(
      qreal(0.0),
      listView->property("contentHeight").toReal()
        + listView->property("bottomMargin").toReal()
        - listView->height());
    QVERIFY(listView->setProperty("contentY", listMaxY));
    QTest::qWait(80);
    QQuickItem* lastListRow = nullptr;
    QMetaObject::invokeMethod(
      listView, "itemAtIndex", Q_RETURN_ARG(QQuickItem*, lastListRow), Q_ARG(int, 39));
    QVERIFY(lastListRow != nullptr);
    QVERIFY2(
      itemRectIn(lastListRow, window->contentItem()).bottom()
        <= itemRectIn(stagingDock, window->contentItem()).top() + 1.0,
      qPrintable(QStringLiteral("Last list row bottom %1 obscured by stagingDock top %2")
                   .arg(itemRectIn(lastListRow, window->contentItem()).bottom())
                   .arg(itemRectIn(stagingDock, window->contentItem()).top())));

    // SelectedFilesPane action controls must not intersect stagingDock at 1024x640
    // (both normally and with resolveTrashHistoryButton visible).
    auto* markRecommendedButton =
      qobject_cast<QQuickItem*>(findRequired(window, "markRecommendedButton"));
    auto* clearMarksButton =
      qobject_cast<QQuickItem*>(findRequired(window, "clearMarksButton"));
    auto* cancelGroupVerificationButton =
      qobject_cast<QQuickItem*>(findRequired(window, "cancelGroupVerificationButton"));
    auto* resolveTrashHistoryButton =
      qobject_cast<QQuickItem*>(findRequired(window, "resolveTrashHistoryButton"));
    QVERIFY(markRecommendedButton != nullptr);
    QVERIFY(clearMarksButton != nullptr);
    QVERIFY(cancelGroupVerificationButton != nullptr);
    QVERIFY(resolveTrashHistoryButton != nullptr);
    const auto verifyInspectorClearsDock = [&]() {
      const QRectF dockRect = itemRectIn(stagingDock, window->contentItem());
      for (QQuickItem* btn : {markRecommendedButton, clearMarksButton, cancelGroupVerificationButton})
      {
        const QRectF btnRect = itemRectIn(btn, window->contentItem());
        QVERIFY2(
          !dockRect.intersects(btnRect),
          qPrintable(QStringLiteral("stagingDock (%1,%2 %3x%4) intersects %5 (%6,%7 %8x%9)")
                       .arg(dockRect.x()).arg(dockRect.y())
                       .arg(dockRect.width()).arg(dockRect.height())
                       .arg(btn->objectName())
                       .arg(btnRect.x()).arg(btnRect.y())
                       .arg(btnRect.width()).arg(btnRect.height())));
        QVERIFY2(
          btnRect.bottom() <= dockRect.top() + 1.0,
          qPrintable(QStringLiteral("%1 bottom %2 not above stagingDock top %3")
                       .arg(btn->objectName())
                       .arg(btnRect.bottom())
                       .arg(dockRect.top())));
      }
    };
    QTRY_VERIFY(markRecommendedButton->height() > 0.0);
    verifyInspectorClearsDock();

    fixture.controller.setUnresolvedTrashHistoryState(2, false);
    QTRY_VERIFY(resolveTrashHistoryButton->isVisible());
    QTest::qWait(40);
    verifyInspectorClearsDock();
    fixture.controller.setUnresolvedTrashHistoryState(0, false);
    QTRY_VERIFY(!resolveTrashHistoryButton->isVisible());

    // Filter bar Clear + pagination buttons must stay inside reviewMasterPane bounds
    // at 1024x640 and at minimumWidth 420.
    auto* masterPane = qobject_cast<QQuickItem*>(findRequired(window, "reviewMasterPane"));
    auto* clearFiltersButton =
      qobject_cast<QQuickItem*>(findRequired(window, "clearMinimumDuplicateCopiesButton"));
    auto* prevButton =
      qobject_cast<QQuickItem*>(findRequired(window, "loadPreviousDuplicateGroupsButton"));
    auto* nextButton =
      qobject_cast<QQuickItem*>(findRequired(window, "loadMoreDuplicateGroupsButton"));
    auto* paginationBar =
      qobject_cast<QQuickItem*>(findRequired(window, "duplicateGroupPaginationBar"));
    auto* splitterHandle =
      qobject_cast<QQuickItem*>(findRequired(window, "resultsPaneSplitterHandle"));
    QVERIFY(masterPane != nullptr && clearFiltersButton != nullptr
            && prevButton != nullptr && nextButton != nullptr
            && paginationBar != nullptr && splitterHandle != nullptr);
    fixture.controller.setMinimumDuplicateCopies(3);
    fixture.controller.setDuplicateGroupPagination(true, true, false);
    QTRY_VERIFY(clearFiltersButton->isVisible());
    QTRY_VERIFY(paginationBar->isVisible());
    const auto verifyPaginationFitsMaster = [&](const QString& label) {
      QTest::qWait(50);
      const QRectF masterRect = itemRectIn(masterPane, window->contentItem());
      for (QQuickItem* btn : {prevButton, nextButton})
      {
        const QRectF btnRect = itemRectIn(btn, window->contentItem());
        QVERIFY2(
          btnRect.left() >= masterRect.left() - 1.0
            && btnRect.right() <= masterRect.right() + 1.0
            && btnRect.top() >= masterRect.top() - 1.0
            && btnRect.bottom() <= masterRect.bottom() + 1.0,
          qPrintable(QStringLiteral("[%1] %2 (%3,%4 %5x%6) outside masterPane (%7,%8 %9x%10)")
                       .arg(label, btn->objectName())
                       .arg(btnRect.x()).arg(btnRect.y())
                       .arg(btnRect.width()).arg(btnRect.height())
                       .arg(masterRect.x()).arg(masterRect.y())
                       .arg(masterRect.width()).arg(masterRect.height())));
      }
    };
    verifyPaginationFitsMaster(QStringLiteral("1024x640-default-split"));
    const qreal originalMasterWidth = masterPane->width();
    splitterHandle->forceActiveFocus();
    QTRY_VERIFY(splitterHandle->hasActiveFocus());
    for (int i = 0; i < 8 && masterPane->width() > 421.0; ++i)
    {
      const qreal before = masterPane->width();
      QTest::keyClick(window, Qt::Key_Left, Qt::ShiftModifier);
      QTRY_VERIFY(masterPane->width() < before || masterPane->width() <= 421.0);
    }
    QTRY_VERIFY(masterPane->width() <= 421.0);
    verifyPaginationFitsMaster(QStringLiteral("1024x640-min-width-420"));
    QTest::keyClick(window, Qt::Key_Home);
    QTRY_VERIFY(qAbs(masterPane->width() - originalMasterWidth) <= 2.0);
    fixture.controller.setMinimumDuplicateCopies(0);
    fixture.controller.setDuplicateGroupPagination(false, false, false);

    QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
  }

  void lightThemePaletteMaintainsReadableContrastAndSurfaceSeparation()
  {
    QStyleHints* const styleHints = QGuiApplication::styleHints();
    QVERIFY2(styleHints != nullptr, "Expected QGuiApplication::styleHints() to be available.");
    const Qt::ColorScheme priorScheme = styleHints->colorScheme();
    const QPalette priorPalette = QGuiApplication::palette();
    bool paletteOverridden = false;
    const auto restoreScheme = qScopeGuard([styleHints, priorScheme, priorPalette, &paletteOverridden]() {
      if (paletteOverridden)
      {
        QGuiApplication::setPalette(priorPalette);
      }
      styleHints->setColorScheme(priorScheme);
      QCoreApplication::processEvents();
    });

    const auto linearize = [](const double channel) -> double {
      return channel <= 0.04045
               ? (channel / 12.92)
               : std::pow((channel + 0.055) / 1.055, 2.4);
    };
    const auto relativeLuminance = [&](const QColor& c) -> double {
      return 0.2126 * linearize(c.redF())
             + 0.7152 * linearize(c.greenF())
             + 0.0722 * linearize(c.blueF());
    };
    const auto contrastRatio = [&](const QColor& fg, const QColor& bg) -> double {
      const double l1 = relativeLuminance(fg);
      const double l2 = relativeLuminance(bg);
      const double lighter = (std::max)(l1, l2);
      const double darker = (std::min)(l1, l2);
      return (lighter + 0.05) / (darker + 0.05);
    };

    styleHints->setColorScheme(Qt::ColorScheme::Light);
    if (styleHints->colorScheme() == Qt::ColorScheme::Unknown)
    {
      // QT_QPA_PLATFORM=offscreen ignores setColorScheme overrides, so set FluentTheme's
      // SystemPalette fallback directly for both modes.
      QPalette lightPalette = priorPalette;
      lightPalette.setColor(QPalette::Window, QColor(240, 240, 240));
      QGuiApplication::setPalette(lightPalette);
      paletteOverridden = true;
    }
    QCoreApplication::processEvents();

    UiFixture fixture;
    QQmlComponent themeProbe(&fixture.engine);
    themeProbe.setData(
      QByteArrayLiteral(
        "import QtQuick\n"
        "import DedupApp\n"
        "QtObject {\n"
        "  readonly property bool darkMode: FluentTheme.darkMode\n"
        "  readonly property color canvas: FluentTheme.canvas\n"
        "  readonly property color layer: FluentTheme.layer\n"
        "  readonly property color surface: FluentTheme.surface\n"
        "  readonly property color surfaceSecondary: FluentTheme.surfaceSecondary\n"
        "  readonly property color stroke: FluentTheme.stroke\n"
        "  readonly property color strokeStrong: FluentTheme.strokeStrong\n"
        "  readonly property color textPrimary: FluentTheme.textPrimary\n"
        "  readonly property color textSecondary: FluentTheme.textSecondary\n"
        "  readonly property color textTertiary: FluentTheme.textTertiary\n"
        "  readonly property color keepPillBg: FluentTheme.keepPillBg\n"
        "  readonly property color keepPillText: FluentTheme.keepPillText\n"
        "  readonly property color removePillBg: FluentTheme.removePillBg\n"
        "  readonly property color removePillText: FluentTheme.removePillText\n"
        "  readonly property color micaChromeTint: FluentTheme.micaChromeTint\n"
        "}\n"),
      QUrl(QStringLiteral("qrc:/qt/qml/DedupApp/LightPaletteProbe.qml")));
    std::unique_ptr<QObject> probe(themeProbe.create());
    QVERIFY2(probe != nullptr, qPrintable(themeProbe.errorString()));
    QTRY_VERIFY(!probe->property("darkMode").toBool());

    const QColor canvas = probe->property("canvas").value<QColor>();
    const QColor layer = probe->property("layer").value<QColor>();
    const QColor surface = probe->property("surface").value<QColor>();
    const QColor surfaceSecondary = probe->property("surfaceSecondary").value<QColor>();
    const QColor stroke = probe->property("stroke").value<QColor>();
    const QColor strokeStrong = probe->property("strokeStrong").value<QColor>();
    const QColor textPrimary = probe->property("textPrimary").value<QColor>();
    const QColor textSecondary = probe->property("textSecondary").value<QColor>();
    const QColor textTertiary = probe->property("textTertiary").value<QColor>();
    const QColor keepPillBg = probe->property("keepPillBg").value<QColor>();
    const QColor keepPillText = probe->property("keepPillText").value<QColor>();
    const QColor removePillBg = probe->property("removePillBg").value<QColor>();
    const QColor removePillText = probe->property("removePillText").value<QColor>();
    const QColor lightMicaChromeTint = probe->property("micaChromeTint").value<QColor>();

    QVERIFY(canvas.isValid());
    QVERIFY(layer.isValid());
    QVERIFY(surface.isValid());
    QVERIFY(surfaceSecondary.isValid());
    QVERIFY2(canvas != layer, "Light mode canvas and layer must be distinct.");
    QVERIFY2(canvas != surface, "Light mode canvas and surface must be distinct.");
    QVERIFY2(canvas != surfaceSecondary, "Light mode canvas and surfaceSecondary must be distinct.");
    QVERIFY2(layer != surface, "Light mode layer and surface must be distinct.");
    QVERIFY2(layer != surfaceSecondary, "Light mode layer and surfaceSecondary must be distinct.");
    QVERIFY2(surface != surfaceSecondary, "Light mode surface and surfaceSecondary must be distinct.");
    QVERIFY2(
      surface != QColor(QStringLiteral("#FFFFFF")),
      "Light mode surface must not use harsh pure white (#FFFFFF).");
    const double canvasLuminance = relativeLuminance(canvas);
    QVERIFY2(
      canvasLuminance < 0.85,
      qPrintable(QStringLiteral("Light mode canvas luminance %1 must be < 0.85 (%2).")
                   .arg(canvasLuminance, 0, 'f', 4)
                   .arg(canvas.name())));

    const auto verifyContrast = [&](const char* fgName, const QColor& fg,
                                    const char* bgName, const QColor& bg,
                                    const double minRatio) {
      const double ratio = contrastRatio(fg, bg);
      QVERIFY2(
        ratio >= minRatio,
        qPrintable(QStringLiteral("Contrast %1 (%2) on %3 (%4) is %5:1, expected >= %6:1.")
                     .arg(QLatin1String(fgName), fg.name(),
                          QLatin1String(bgName), bg.name())
                     .arg(ratio, 0, 'f', 2)
                     .arg(minRatio, 0, 'f', 1)));
    };

    verifyContrast("textPrimary", textPrimary, "surface", surface, 7.0);
    verifyContrast("textPrimary", textPrimary, "layer", layer, 7.0);
    verifyContrast("textSecondary", textSecondary, "surface", surface, 7.0);
    verifyContrast("textSecondary", textSecondary, "layer", layer, 7.0);
    verifyContrast("textTertiary", textTertiary, "surface", surface, 4.5);
    verifyContrast("textTertiary", textTertiary, "layer", layer, 4.5);
    verifyContrast("keepPillText", keepPillText, "keepPillBg", keepPillBg, 4.5);
    verifyContrast("removePillText", removePillText, "removePillBg", removePillBg, 4.5);

    QVERIFY2(
      stroke.alphaF() >= 0.14,
      qPrintable(QStringLiteral("Light mode stroke alpha %1 must be >= 0.14.")
                   .arg(stroke.alphaF(), 0, 'f', 4)));
    QVERIFY2(
      strokeStrong.alphaF() >= 0.24,
      qPrintable(QStringLiteral("Light mode strokeStrong alpha %1 must be >= 0.24.")
                   .arg(strokeStrong.alphaF(), 0, 'f', 4)));

    QVERIFY2(lightMicaChromeTint.isValid(), "Expected FluentTheme.micaChromeTint in Light mode.");
    QVERIFY2(
      lightMicaChromeTint.alphaF() > 0.0,
      qPrintable(QStringLiteral("Light mode micaChromeTint alpha %1 must be > 0.0.")
                   .arg(lightMicaChromeTint.alphaF(), 0, 'f', 4)));

    styleHints->setColorScheme(Qt::ColorScheme::Dark);
    if (styleHints->colorScheme() == Qt::ColorScheme::Unknown)
    {
      QPalette darkPalette = priorPalette;
      darkPalette.setColor(QPalette::Window, QColor(32, 32, 32));
      QGuiApplication::setPalette(darkPalette);
      paletteOverridden = true;
    }
    QCoreApplication::processEvents();
    QTRY_VERIFY(probe->property("darkMode").toBool());
    const QColor darkMicaChromeTint = probe->property("micaChromeTint").value<QColor>();
    QVERIFY2(darkMicaChromeTint.isValid(), "Expected FluentTheme.micaChromeTint in Dark mode.");
    QCOMPARE(darkMicaChromeTint.alphaF(), 0.0f);

    QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
  }

  void groupInspectorShowsKeepReasonRemovePillsVideoOpenFileAndNoDuplicateRowThumbnails()
  {
    UiFixture fixture;
    fixture.controller.populateModels();
    fixture.controller.setDuplicateGroupsRows({
      QVariantMap{
        {QStringLiteral("key"), QStringLiteral("group-vid")},
        {QStringLiteral("groupMarkState"), Qt::PartiallyChecked},
        {QStringLiteral("sampleThumbnailId"), QStringLiteral("vid-thumb")},
        {QStringLiteral("sampleThumbnailVersion"), 2},
        {QStringLiteral("sampleThumbnailGeneration"), 1},
        {QStringLiteral("mediaLabel"), QStringLiteral("Video")},
        {QStringLiteral("occurrences"), 2},
        {QStringLiteral("fileSizeHuman"), QStringLiteral("12.0 MiB")},
        {QStringLiteral("totalSizeHuman"), QStringLiteral("24.0 MiB")},
        {QStringLiteral("reclaimableSize"), qint64{12 * 1024 * 1024}},
        {QStringLiteral("reclaimableSizeHuman"), QStringLiteral("12.0 MiB")},
        {QStringLiteral("dimensions"), QStringLiteral("1920 x 1080")},
        {QStringLiteral("sampleName"), QStringLiteral("clip.mp4")},
        {QStringLiteral("samplePath"), QStringLiteral("C:/fixture/clip.mp4")},
        {QStringLiteral("hashShort"), QStringLiteral("abcdef012345")},
        {QStringLiteral("oldestHuman"), QStringLiteral("2025-01-01")},
        {QStringLiteral("newestHuman"), QStringLiteral("2025-01-03")},
      },
    });
    fixture.controller.selectGroup(QStringLiteral("group-vid"));
    fixture.controller.setSelectedFilesRows({
      QVariantMap{
        {QStringLiteral("thumbnailId"), QStringLiteral("vid-thumb")},
        {QStringLiteral("thumbnailVersion"), 2},
        {QStringLiteral("thumbnailGeneration"), 1},
        {QStringLiteral("mediaLabel"), QStringLiteral("Video")},
        {QStringLiteral("path"), QStringLiteral("C:/fixture/clip.mp4")},
        {QStringLiteral("name"), QStringLiteral("clip.mp4")},
        {QStringLiteral("directory"), QStringLiteral("C:/fixture")},
        {QStringLiteral("sizeHuman"), QStringLiteral("12.0 MiB")},
        {QStringLiteral("dimensions"), QStringLiteral("1920 x 1080")},
        {QStringLiteral("createdHuman"), QStringLiteral("2025-01-01")},
        {QStringLiteral("modifiedHuman"), QStringLiteral("2025-01-01")},
        {QStringLiteral("accessedHuman"), QStringLiteral("2025-01-02")},
        {QStringLiteral("oldestConfidence"), QStringLiteral("High")},
        {QStringLiteral("oldestRank"), 1},
        {QStringLiteral("oldestReasonSummary"), QStringLiteral("Oldest creation time")},
        {QStringLiteral("canTrash"), true},
        {QStringLiteral("trashCapability"), QStringLiteral("Recycle Bin")},
        {QStringLiteral("trashEligibilityLabel"), QStringLiteral("Recycle Bin")},
        {QStringLiteral("trashEligibilityReason"), QString()},
        {QStringLiteral("exactDuplicateVerified"), true},
        {QStringLiteral("markedForTrash"), false},
        {QStringLiteral("recommendedKeepCandidate"), true},
        {QStringLiteral("isNewestOccurrence"), false},
      },
      QVariantMap{
        {QStringLiteral("thumbnailId"), QStringLiteral("vid-thumb")},
        {QStringLiteral("thumbnailVersion"), 2},
        {QStringLiteral("thumbnailGeneration"), 1},
        {QStringLiteral("mediaLabel"), QStringLiteral("Video")},
        {QStringLiteral("path"), QStringLiteral("C:/fixture/copy/clip.mp4")},
        {QStringLiteral("name"), QStringLiteral("clip.mp4")},
        {QStringLiteral("directory"), QStringLiteral("C:/fixture/copy")},
        {QStringLiteral("sizeHuman"), QStringLiteral("12.0 MiB")},
        {QStringLiteral("dimensions"), QStringLiteral("1920 x 1080")},
        {QStringLiteral("createdHuman"), QStringLiteral("2025-01-03")},
        {QStringLiteral("modifiedHuman"), QStringLiteral("2025-01-03")},
        {QStringLiteral("accessedHuman"), QStringLiteral("2025-01-04")},
        {QStringLiteral("oldestConfidence"), QStringLiteral("Low")},
        {QStringLiteral("oldestRank"), 2},
        {QStringLiteral("oldestReasonSummary"), QString()},
        {QStringLiteral("canTrash"), true},
        {QStringLiteral("trashCapability"), QStringLiteral("Recycle Bin")},
        {QStringLiteral("trashEligibilityLabel"), QStringLiteral("Recycle Bin")},
        {QStringLiteral("trashEligibilityReason"), QString()},
        {QStringLiteral("exactDuplicateVerified"), true},
        {QStringLiteral("markedForTrash"), true},
        {QStringLiteral("recommendedKeepCandidate"), false},
        {QStringLiteral("isNewestOccurrence"), true},
      },
    });
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QVERIFY(QMetaObject::invokeMethod(window, "navigateToPage", Q_ARG(QVariant, 1)));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 1);
    QTest::qWait(100);

    auto* inspector = qobject_cast<QQuickItem*>(findRequired(window, "groupInspectorPane"));
    QVERIFY2(inspector != nullptr, "Expected groupInspectorPane inside ReviewPage.");
    QObject* preview = findRequired(window, "selectedFilePreview");
    QVERIFY2(preview != nullptr, "Expected large selectedFilePreview hero.");
    QTRY_VERIFY(preview->property("source").toUrl().toString().startsWith(
      QStringLiteral("image://thumbs/")));

    const auto findVisualChildren = [](QQuickItem* rootItem, const QString& name) {
      QList<QQuickItem*> matches;
      std::function<void(QQuickItem*)> visit = [&](QQuickItem* item) {
        if (item == nullptr) return;
        if (item->objectName() == name) matches.push_back(item);
        for (QQuickItem* child : item->childItems()) visit(child);
      };
      visit(rootItem);
      return matches;
    };

    QVERIFY2(
      findVisualChildren(inspector, QStringLiteral("selectedFileThumbnail")).isEmpty(),
      "Copy rows must not render duplicate per-row selectedFileThumbnail items.");

    QTRY_COMPARE(findVisualChildren(inspector, QStringLiteral("keepPill")).size(), 2);
    const auto keepPills = findVisualChildren(inspector, QStringLiteral("keepPill"));
    const auto removePills = findVisualChildren(inspector, QStringLiteral("removePill"));
    QCOMPARE(keepPills.size(), 2);
    QCOMPARE(removePills.size(), 2);
    int visibleKeepCount = 0;
    int visibleRemoveCount = 0;
    for (QQuickItem* pill : keepPills)
    {
      if (pill->property("visible").toBool()) ++visibleKeepCount;
    }
    for (QQuickItem* pill : removePills)
    {
      if (pill->property("visible").toBool()) ++visibleRemoveCount;
    }
    QCOMPARE(visibleKeepCount, 1);
    QCOMPARE(visibleRemoveCount, 1);

    const auto keepReasons = findVisualChildren(inspector, QStringLiteral("keepReasonText"));
    QQuickItem* visibleKeepReason = nullptr;
    for (QQuickItem* reason : keepReasons)
    {
      if (reason->property("visible").toBool())
      {
        visibleKeepReason = reason;
        break;
      }
    }
    QVERIFY2(visibleKeepReason != nullptr, "Expected visible keepReasonText on recommended keep row.");
    const QString reasonText = visibleKeepReason->property("text").toString();
    QVERIFY2(
      reasonText.contains(QStringLiteral("Oldest"), Qt::CaseInsensitive)
        && reasonText.contains(QStringLiteral("High"), Qt::CaseInsensitive),
      qPrintable(QStringLiteral("Expected KEEP reason to include Oldest and High, got: %1").arg(reasonText)));

    // Clicks on CheckBox and FluentToggle must never break the checked bindings the controller
    // drives.
    QObject* locationToggle = findRequired(window, "groupByLocationToggle");
    QVERIFY(locationToggle != nullptr);
    QVERIFY(!locationToggle->property("checked").toBool());
    QVERIFY(QMetaObject::invokeMethod(locationToggle, "click"));
    QTRY_VERIFY(fixture.controller.selectedGroupByLocationEnabled());
    QTRY_VERIFY(locationToggle->property("checked").toBool());
    fixture.controller.setSelectedGroupByLocationEnabled(false);
    QTRY_VERIFY(!locationToggle->property("checked").toBool());

    const auto fileChecks = findVisualChildren(inspector, QStringLiteral("fileMarkCheck"));
    QCOMPARE(fileChecks.size(), 2);
    QVERIFY(!fileChecks.at(0)->property("checked").toBool());
    QVERIFY(fileChecks.at(1)->property("checked").toBool());
    QVERIFY(QMetaObject::invokeMethod(fileChecks.at(0), "click"));
    QTest::qWait(40);
    // MockAppController doesn't mutate the row automatically, so binding must stay intact (false).
    QVERIFY(!fileChecks.at(0)->property("checked").toBool());

    QObject* playButton = findRequired(window, "inspectorPlayVideoButton");
    QVERIFY2(playButton != nullptr, "Expected inspectorPlayVideoButton overlay for video preview.");
    QTRY_VERIFY(playButton->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(playButton, "clicked"));
    QCOMPARE(fixture.controller.openedFiles(), QStringList{QStringLiteral("C:/fixture/clip.mp4")});

    QObject* quickLookButton = findRequired(window, "quickLookButton");
    QVERIFY2(quickLookButton != nullptr, "Expected quickLookButton in GroupInspectorPane.");
    QVERIFY(QMetaObject::invokeMethod(quickLookButton, "clicked"));
    QObject* overlay = findRequired(window, "quickLookOverlay");
    QVERIFY(overlay != nullptr);
    QTRY_VERIFY(overlay->property("visible").toBool());
    QObject* qlPlayButton = findRequired(window, "quickLookPlayVideoButton");
    QVERIFY(qlPlayButton != nullptr);
    QTRY_VERIFY(qlPlayButton->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(qlPlayButton, "clicked"));
    QCOMPARE(
      fixture.controller.openedFiles(),
      (QStringList{QStringLiteral("C:/fixture/clip.mp4"), QStringLiteral("C:/fixture/clip.mp4")}));
    QVERIFY(QMetaObject::invokeMethod(overlay, "close"));
    QTRY_VERIFY(!overlay->property("visible").toBool());
    QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
  }

  void quickLookOverlayOpensOnSpaceNavigatesGroupsAndClosesOnEsc()
  {
    UiFixture fixture;
    fixture.controller.populateModels();
    fixture.controller.setDuplicateGroupRowCount(3);
    fixture.controller.selectGroup(QStringLiteral("group-1"));
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QVERIFY(QMetaObject::invokeMethod(window, "navigateToPage", Q_ARG(QVariant, 1)));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 1);
    QTest::qWait(100);

    QObject* overlay = findRequired(window, "quickLookOverlay");
    QVERIFY2(overlay != nullptr, "Expected quickLookOverlay mounted in Main.qml.");
    QVERIFY(!overlay->property("visible").toBool());

    QObject* prevButton = findRequired(window, "quickLookPrevButton");
    QObject* nextButton = findRequired(window, "quickLookNextButton");
    QObject* keepBestButton = findRequired(window, "quickLookKeepBestButton");
    QObject* playVideoButton = findRequired(window, "quickLookPlayVideoButton");
    QVERIFY(prevButton != nullptr);
    QVERIFY(nextButton != nullptr);
    QVERIFY(keepBestButton != nullptr);
    QVERIFY(playVideoButton != nullptr);

    QTest::keyClick(window, Qt::Key_Space);
    QTRY_VERIFY(overlay->property("visible").toBool());

    QTest::keyClick(window, Qt::Key_Down);
    QTRY_COMPARE(fixture.controller.selectedGroupKey(), QStringLiteral("group-2"));

    QTest::keyClick(window, Qt::Key_Up);
    QTRY_COMPARE(fixture.controller.selectedGroupKey(), QStringLiteral("group-1"));

    QTest::keyClick(window, Qt::Key_K);
    QTRY_COMPARE(fixture.controller.autoMarkRequests(), 1);

    QTest::keyClick(window, Qt::Key_Escape);
    QTRY_VERIFY(!overlay->property("visible").toBool());

    QVERIFY(QMetaObject::invokeMethod(overlay, "openForCurrentGroup"));
    QTRY_VERIFY(overlay->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(nextButton, "clicked"));
    QTRY_COMPARE(fixture.controller.selectedGroupKey(), QStringLiteral("group-2"));
    QVERIFY(QMetaObject::invokeMethod(prevButton, "clicked"));
    QTRY_COMPARE(fixture.controller.selectedGroupKey(), QStringLiteral("group-1"));
    QVERIFY(QMetaObject::invokeMethod(keepBestButton, "clicked"));
    QTRY_COMPARE(fixture.controller.autoMarkRequests(), 2);
    QVERIFY(QMetaObject::invokeMethod(overlay, "close"));
    QTRY_VERIFY(!overlay->property("visible").toBool());

    QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
  }

  void reviewShortcutsIgnoredWhenTextInputFocusedModalOpenOrMarkingBlocked()
  {
    UiFixture fixture;
    fixture.controller.populateModels();
    fixture.controller.setDuplicateGroupRowCount(2);
    fixture.controller.selectGroup(QStringLiteral("group-1"));
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QVERIFY(QMetaObject::invokeMethod(window, "navigateToPage", Q_ARG(QVariant, 1)));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 1);
    QTest::qWait(100);

    QObject* overlay = findRequired(window, "quickLookOverlay");
    QVERIFY2(overlay != nullptr, "Expected quickLookOverlay mounted in Main.qml.");
    auto* searchField = qobject_cast<QQuickItem*>(findRequired(window, "globalSearchField"));
    auto* copiesField = qobject_cast<QQuickItem*>(findRequired(window, "minimumDuplicateCopiesField"));
    QObject* settingsDialog = findRequired(window, "settingsDialog");
    QObject* trashConfirmDialog = findRequired(window, "trashConfirmDialog");
    QVERIFY(searchField != nullptr);
    QVERIFY(copiesField != nullptr);
    QVERIFY(settingsDialog != nullptr);
    QVERIFY(trashConfirmDialog != nullptr);

    // 1. Focus inside globalSearchField (Esc clears search focus).
    searchField->forceActiveFocus();
    QTRY_VERIFY(searchField->hasActiveFocus());
    QTest::keyClick(window, Qt::Key_Space);
    QTest::keyClick(window, Qt::Key_K);
    QCoreApplication::processEvents();
    QVERIFY(!overlay->property("visible").toBool());
    QCOMPARE(fixture.controller.autoMarkRequests(), 0);
    QTest::keyClick(window, Qt::Key_Escape);
    QTRY_VERIFY(!searchField->hasActiveFocus());

    // 2. Focus inside minimumDuplicateCopiesField.
    copiesField->forceActiveFocus();
    QTRY_VERIFY(copiesField->hasActiveFocus());
    QTest::keyClick(window, Qt::Key_Space);
    QTest::keyClick(window, Qt::Key_K);
    QCoreApplication::processEvents();
    QVERIFY(!overlay->property("visible").toBool());
    QCOMPARE(fixture.controller.autoMarkRequests(), 0);

    // Clear text-input focus so the checks below really hit the modal and mark guards.
    copiesField->setFocus(false);
    QTRY_VERIFY(!copiesField->hasActiveFocus());
    QVERIFY(!searchField->hasActiveFocus());

    // 3. Modal settingsDialog open.
    QVERIFY(QMetaObject::invokeMethod(settingsDialog, "open"));
    QTRY_VERIFY(settingsDialog->property("visible").toBool());
    QTest::keyClick(window, Qt::Key_Space);
    QTest::keyClick(window, Qt::Key_K);
    QCoreApplication::processEvents();
    QVERIFY(!overlay->property("visible").toBool());
    QCOMPARE(fixture.controller.autoMarkRequests(), 0);
    QVERIFY(QMetaObject::invokeMethod(settingsDialog, "close"));
    QTRY_VERIFY(!settingsDialog->property("visible").toBool());

    // 4. Modal trashConfirmDialog open.
    QVERIFY(QMetaObject::invokeMethod(trashConfirmDialog, "open"));
    QTRY_VERIFY(trashConfirmDialog->property("visible").toBool());
    QTest::keyClick(window, Qt::Key_Space);
    QTest::keyClick(window, Qt::Key_K);
    QCoreApplication::processEvents();
    QVERIFY(!overlay->property("visible").toBool());
    QCOMPARE(fixture.controller.autoMarkRequests(), 0);
    QVERIFY(QMetaObject::invokeMethod(trashConfirmDialog, "close"));
    QTRY_VERIFY(!trashConfirmDialog->property("visible").toBool());

    // 5. canEditTrashMarks == false (scanning).
    fixture.controller.setScanning(true);
    QTRY_VERIFY(!window->property("canEditTrashMarks").toBool());
    QTest::keyClick(window, Qt::Key_K);
    QCoreApplication::processEvents();
    QCOMPARE(fixture.controller.autoMarkRequests(), 0);
    fixture.controller.setScanning(false);
    QTRY_VERIFY(window->property("canEditTrashMarks").toBool());

    // 6. groupVerificationInProgress == true.
    fixture.controller.setGroupVerificationInProgress(true);
    QTest::keyClick(window, Qt::Key_K);
    QCoreApplication::processEvents();
    QCOMPARE(fixture.controller.autoMarkRequests(), 0);
    fixture.controller.setGroupVerificationInProgress(false);

    // 7. Focus inside GroupInspectorPane list suppresses Up/Down group switching.
    auto* selectedFilesView = qobject_cast<QQuickItem*>(findRequired(window, "selectedFilesView"));
    QVERIFY(selectedFilesView != nullptr);
    selectedFilesView->forceActiveFocus();
    QTRY_VERIFY(selectedFilesView->hasActiveFocus());
    QTest::keyClick(window, Qt::Key_Down);
    QTest::keyClick(window, Qt::Key_Up);
    QCoreApplication::processEvents();
    QCOMPARE(fixture.controller.selectedGroupKey(), QStringLiteral("group-1"));
    selectedFilesView->setFocus(false);
    QTRY_VERIFY(!selectedFilesView->hasActiveFocus());

    // 8. Open Overlay.overlay popups (themeMenu and ComboBox popup) suppress Up/Down/Space/K.
    QObject* themeMenu = findRequired(window, "themeMenu");
    QVERIFY(themeMenu != nullptr);
    QVERIFY(QMetaObject::invokeMethod(themeMenu, "open"));
    QTRY_VERIFY(themeMenu->property("visible").toBool());
    QTest::keyClick(window, Qt::Key_Down);
    QTest::keyClick(window, Qt::Key_Up);
    QVERIFY(themeMenu->property("visible").toBool());
    QTest::keyClick(window, Qt::Key_K);
    QCoreApplication::processEvents();
    QVERIFY(themeMenu->property("visible").toBool());
    QCOMPARE(fixture.controller.selectedGroupKey(), QStringLiteral("group-1"));
    QCOMPARE(fixture.controller.autoMarkRequests(), 0);
    // Space may activate the focused MenuItem and close the menu, but must never open Quick Look.
    QTest::keyClick(window, Qt::Key_Space);
    QCoreApplication::processEvents();
    QVERIFY(!overlay->property("visible").toBool());
    if (themeMenu->property("visible").toBool())
    {
      QVERIFY(QMetaObject::invokeMethod(themeMenu, "close"));
      QTRY_VERIFY(!themeMenu->property("visible").toBool());
    }

    QObject* groupSortCombo = findRequired(window, "groupSortCombo");
    QVERIFY(groupSortCombo != nullptr);
    QObject* groupSortPopup = groupSortCombo->property("popup").value<QObject*>();
    QVERIFY(groupSortPopup != nullptr);
    QVERIFY(QMetaObject::invokeMethod(groupSortPopup, "open"));
    QTRY_VERIFY(groupSortPopup->property("visible").toBool());
    QTest::keyClick(window, Qt::Key_Down);
    QVERIFY(groupSortPopup->property("visible").toBool());
    QTest::keyClick(window, Qt::Key_K);
    QCoreApplication::processEvents();
    QVERIFY(groupSortPopup->property("visible").toBool());
    QCOMPARE(fixture.controller.selectedGroupKey(), QStringLiteral("group-1"));
    QCOMPARE(fixture.controller.autoMarkRequests(), 0);
    QTest::keyClick(window, Qt::Key_Space);
    QCoreApplication::processEvents();
    QVERIFY(!overlay->property("visible").toBool());
    if (groupSortPopup->property("visible").toBool())
    {
      QVERIFY(QMetaObject::invokeMethod(groupSortPopup, "close"));
      QTRY_VERIFY(!groupSortPopup->property("visible").toBool());
    }

    // 9. Non-Review page (Locations) ignores Review shortcuts.
    QVERIFY(QMetaObject::invokeMethod(window, "navigateToPage", Q_ARG(QVariant, 2)));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 2);
    QTest::keyClick(window, Qt::Key_Space);
    QTest::keyClick(window, Qt::Key_K);
    QCoreApplication::processEvents();
    QVERIFY(!overlay->property("visible").toBool());
    QCOMPARE(fixture.controller.autoMarkRequests(), 0);
    QVERIFY(QMetaObject::invokeMethod(window, "navigateToPage", Q_ARG(QVariant, 1)));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 1);

    // 10. Clean state on Review page allows Up/Down group navigation and K.
    QTest::keyClick(window, Qt::Key_Down);
    QTRY_COMPARE(fixture.controller.selectedGroupKey(), QStringLiteral("group-2"));
    QTest::keyClick(window, Qt::Key_Up);
    QTRY_COMPARE(fixture.controller.selectedGroupKey(), QStringLiteral("group-1"));
    QTest::keyClick(window, Qt::Key_K);
    QTRY_COMPARE(fixture.controller.autoMarkRequests(), 1);
    QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
  }

  void overviewPageShowsOnboardingWhenEmptyAndHeroMetricsWhenPopulated()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QTest::qWait(100);

    // Default startup page is Overview (0).
    QCOMPARE(window->property("activePageIndex").toInt(), 0);

    auto* overviewPage = qobject_cast<QQuickItem*>(findRequired(window, "overviewPage"));
    auto* onboardingCard = qobject_cast<QQuickItem*>(findRequired(window, "overviewOnboardingCard"));
    auto* heroCard = qobject_cast<QQuickItem*>(findRequired(window, "overviewHeroCard"));
    auto* donut = qobject_cast<QQuickItem*>(findRequired(window, "overviewMediaDonut"));
    auto* videosCard = qobject_cast<QQuickItem*>(findRequired(window, "quickStartVideosCard"));
    auto* highCopiesCard =
      qobject_cast<QQuickItem*>(findRequired(window, "quickStartHighCopiesCard"));
    auto* photosCard = qobject_cast<QQuickItem*>(findRequired(window, "quickStartPhotosCard"));
    QVERIFY2(overviewPage != nullptr, "Expected overviewPage mounted at StackLayout index 0.");
    QVERIFY2(onboardingCard != nullptr, "Expected overviewOnboardingCard inside OverviewPage.");
    QVERIFY2(heroCard != nullptr, "Expected overviewHeroCard inside OverviewPage.");
    QVERIFY2(donut != nullptr, "Expected overviewMediaDonut inside overviewHeroCard.");
    QVERIFY2(videosCard != nullptr, "Expected quickStartVideosCard inside OverviewPage.");
    QVERIFY2(highCopiesCard != nullptr, "Expected quickStartHighCopiesCard inside OverviewPage.");
    QVERIFY2(photosCard != nullptr, "Expected quickStartPhotosCard inside OverviewPage.");

    // Empty state: onboarding visible, hero & quick-start cards hidden.
    QTRY_VERIFY(onboardingCard->isVisible());
    QVERIFY(!heroCard->isVisible());
    QVERIFY(!videosCard->isVisible());
    QVERIFY(!highCopiesCard->isVisible());
    QVERIFY(!photosCard->isVisible());

    // Onboarding "Prioritize largest files first" toggle stays synced with controller.
    QObject* cleanupToggle = findRequired(window, "overviewCleanupModeToggle");
    QVERIFY2(cleanupToggle != nullptr, "Expected overviewCleanupModeToggle in onboarding card.");
    QCOMPARE(cleanupToggle->property("checked").toBool(), false);
    cleanupToggle->setProperty("checked", true);
    QVERIFY(QMetaObject::invokeMethod(cleanupToggle, "toggled"));
    QTRY_COMPARE(fixture.controller.cleanupModeEnabled(), true);
    fixture.controller.setCleanupModeEnabled(false);
    QTRY_COMPARE(cleanupToggle->property("checked").toBool(), false);

    // Populated state with valid overviewMetrics.
    constexpr qint64 kGiB = 1024LL * 1024LL * 1024LL;
    const qint64 totalReclaimable = 482LL * kGiB;
    const qint64 videoReclaimable = 342LL * kGiB;
    const qint64 photoReclaimable = 140LL * kGiB;
    const qint64 highCopyReclaimable = 68LL * kGiB;
    fixture.controller.populateModels();
    fixture.controller.setOverviewMetrics(QVariantMap{
      {QStringLiteral("totalGroupCount"), qint64{1250}},
      {QStringLiteral("totalReclaimableBytes"), totalReclaimable},
      {QStringLiteral("photoGroupCount"), qint64{800}},
      {QStringLiteral("photoReclaimableBytes"), photoReclaimable},
      {QStringLiteral("videoGroupCount"), qint64{450}},
      {QStringLiteral("videoReclaimableBytes"), videoReclaimable},
      {QStringLiteral("highCopyGroupCount"), qint64{75}},
      {QStringLiteral("highCopyReclaimableBytes"), highCopyReclaimable},
      {QStringLiteral("valid"), true},
    });

    QTRY_VERIFY(!onboardingCard->isVisible());
    QTRY_VERIFY(heroCard->isVisible());
    QTRY_VERIFY(donut->isVisible());
    QVERIFY(videosCard->isVisible());
    QVERIFY(highCopiesCard->isVisible());
    QVERIFY(photosCard->isVisible());
    QTest::qWait(50);

    // Hero displays formatted totalReclaimableBytes.
    QObject* totalText = findRequired(window, "overviewTotalReclaimableText");
    QVERIFY(totalText != nullptr);
    QCOMPARE(
      totalText->property("text").toString(),
      fixture.controller.formatBytesForUi(totalReclaimable));

    // Donut exposes full Accessible name and description.
    QAccessibleInterface* donutA11y = QAccessible::queryAccessibleInterface(donut);
    QVERIFY(donutA11y != nullptr);
    QVERIFY(!donutA11y->text(QAccessible::Name).trimmed().isEmpty());
    const QString donutDesc = donutA11y->text(QAccessible::Description);
    QVERIFY2(
      donutDesc.contains(QStringLiteral("Videos")) && donutDesc.contains(QStringLiteral("Photos")),
      qPrintable(donutDesc));

    // All 3 quick-start cards display exact counts & bytes matching overviewMetrics.
    QObject* videosStats = findRequired(window, "quickStartVideosStatsText");
    QObject* highCopiesStats = findRequired(window, "quickStartHighCopiesStatsText");
    QObject* photosStats = findRequired(window, "quickStartPhotosStatsText");
    QVERIFY(videosStats != nullptr);
    QVERIFY(highCopiesStats != nullptr);
    QVERIFY(photosStats != nullptr);
    const QString videosStatsText = videosStats->property("text").toString();
    const QString highCopiesStatsText = highCopiesStats->property("text").toString();
    const QString photosStatsText = photosStats->property("text").toString();
    QVERIFY2(
      videosStatsText.contains(fixture.controller.formatCountForUi(450))
        && videosStatsText.contains(fixture.controller.formatBytesForUi(videoReclaimable)),
      qPrintable(videosStatsText));
    QVERIFY2(
      highCopiesStatsText.contains(fixture.controller.formatCountForUi(75))
        && highCopiesStatsText.contains(fixture.controller.formatBytesForUi(highCopyReclaimable)),
      qPrintable(highCopiesStatsText));
    QVERIFY2(
      photosStatsText.contains(fixture.controller.formatCountForUi(800))
        && photosStatsText.contains(fixture.controller.formatBytesForUi(photoReclaimable)),
      qPrintable(photosStatsText));

    // Filtered mediaMode with 0 groups (e.g., Videos filter on a photo-only library) must keep
    // overviewHeroCard and quick-start cards visible when overviewMetrics.valid && totalGroupCount > 0.
    fixture.controller.setMediaMode(2);
    fixture.controller.clearModels();
    fixture.controller.setScanDisplayChecked(2400);
    fixture.controller.setScanTerminationReason(1);
    fixture.controller.setOverviewMetrics(QVariantMap{
      {QStringLiteral("totalGroupCount"), qint64{800}},
      {QStringLiteral("totalReclaimableBytes"), photoReclaimable},
      {QStringLiteral("photoGroupCount"), qint64{800}},
      {QStringLiteral("photoReclaimableBytes"), photoReclaimable},
      {QStringLiteral("videoGroupCount"), qint64{0}},
      {QStringLiteral("videoReclaimableBytes"), qint64{0}},
      {QStringLiteral("highCopyGroupCount"), qint64{20}},
      {QStringLiteral("highCopyReclaimableBytes"), qint64{10 * kGiB}},
      {QStringLiteral("valid"), true},
    });
    QCOMPARE(fixture.controller.duplicateGroupTotalCount(), qint64{0});
    QTRY_VERIFY(heroCard->isVisible());
    QVERIFY(!onboardingCard->isVisible());
    QVERIFY(videosCard->isVisible());
    QVERIFY(highCopiesCard->isVisible());
    QVERIFY(photosCard->isVisible());
    QTest::qWait(50);

    // Clean 0-duplicate completion shows positive completion copy inside overviewOnboardingCard.
    fixture.controller.setMediaMode(0);
    fixture.controller.setOverviewMetrics(QVariantMap{
      {QStringLiteral("totalGroupCount"), qint64{0}},
      {QStringLiteral("totalReclaimableBytes"), qint64{0}},
      {QStringLiteral("photoGroupCount"), qint64{0}},
      {QStringLiteral("photoReclaimableBytes"), qint64{0}},
      {QStringLiteral("videoGroupCount"), qint64{0}},
      {QStringLiteral("videoReclaimableBytes"), qint64{0}},
      {QStringLiteral("highCopyGroupCount"), qint64{0}},
      {QStringLiteral("highCopyReclaimableBytes"), qint64{0}},
      {QStringLiteral("valid"), true},
    });
    QTRY_VERIFY(onboardingCard->isVisible());
    QVERIFY(!heroCard->isVisible());
    QObject* cleanCompletionBanner = findRequired(window, "overviewZeroDuplicatesSummary");
    QVERIFY(cleanCompletionBanner != nullptr);
    QTRY_VERIFY(cleanCompletionBanner->property("visible").toBool());

    QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
  }

  void overviewQuickStartCardsApplyExactFiltersAndNavigateToReview()
  {
    UiFixture fixture;
    constexpr qint64 kGiB = 1024LL * 1024LL * 1024LL;
    fixture.controller.populateModels();
    fixture.controller.setOverviewMetrics(QVariantMap{
      {QStringLiteral("totalGroupCount"), qint64{900}},
      {QStringLiteral("totalReclaimableBytes"), qint64{100 * kGiB}},
      {QStringLiteral("photoGroupCount"), qint64{600}},
      {QStringLiteral("photoReclaimableBytes"), qint64{30 * kGiB}},
      {QStringLiteral("videoGroupCount"), qint64{300}},
      {QStringLiteral("videoReclaimableBytes"), qint64{70 * kGiB}},
      {QStringLiteral("highCopyGroupCount"), qint64{45}},
      {QStringLiteral("highCopyReclaimableBytes"), qint64{15 * kGiB}},
      {QStringLiteral("valid"), true},
    });
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QTest::qWait(100);

    QCOMPARE(window->property("activePageIndex").toInt(), 0);
    QObject* videosCard = findRequired(window, "quickStartVideosCard");
    QObject* highCopiesCard = findRequired(window, "quickStartHighCopiesCard");
    QObject* photosCard = findRequired(window, "quickStartPhotosCard");
    QVERIFY(videosCard != nullptr);
    QVERIFY(highCopiesCard != nullptr);
    QVERIFY(photosCard != nullptr);

    // 1. Videos card -> mediaMode=2, minimumDuplicateCopies=0, groupSort=6 (ReclaimableDesc), page=1.
    QVERIFY(QMetaObject::invokeMethod(videosCard, "click"));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 1);
    QCOMPARE(fixture.controller.mediaMode(), 2);
    QCOMPARE(fixture.controller.minimumDuplicateCopies(), 0);
    QCOMPARE(fixture.controller.groupSort(), 6);

    // Navigate back to Overview.
    QVERIFY(QMetaObject::invokeMethod(window, "navigateToPage", Q_ARG(QVariant, 0)));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 0);

    // 2. High copies card -> mediaMode=0, minimumDuplicateCopies=10, groupSort=0 (CopiesDesc), page=1.
    QVERIFY(QMetaObject::invokeMethod(highCopiesCard, "click"));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 1);
    QCOMPARE(fixture.controller.mediaMode(), 0);
    QCOMPARE(fixture.controller.minimumDuplicateCopies(), 10);
    QCOMPARE(fixture.controller.groupSort(), 0);

    // Navigate back to Overview.
    QVERIFY(QMetaObject::invokeMethod(window, "navigateToPage", Q_ARG(QVariant, 0)));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 0);

    // 3. Photos card -> mediaMode=1, minimumDuplicateCopies=0, groupSort=6 (ReclaimableDesc), page=1.
    QVERIFY(QMetaObject::invokeMethod(photosCard, "click"));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 1);
    QCOMPARE(fixture.controller.mediaMode(), 1);
    QCOMPARE(fixture.controller.minimumDuplicateCopies(), 0);
    QCOMPARE(fixture.controller.groupSort(), 6);

    // Navigate back to Overview and verify secondary "Resume last review" link works when a group is selected.
    QVERIFY(QMetaObject::invokeMethod(window, "navigateToPage", Q_ARG(QVariant, 0)));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 0);
    QObject* resumeLink = findRequired(window, "overviewResumeReviewButton");
    QVERIFY(resumeLink != nullptr);
    QTRY_VERIFY(resumeLink->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(resumeLink, "click"));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 1);

    QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
  }

  void overviewDrivesCardDisplaysRealStorageAndHealthWithoutApproximateDupBytes()
  {
    UiFixture fixture;
    constexpr qint64 kGiB = 1024LL * 1024LL * 1024LL;
    fixture.controller.setScopes(
      QStringList{QStringLiteral("C:/"), QStringLiteral("D:/Media")},
      QStringList{QStringLiteral("C:/"), QStringLiteral("D:/Media")});
    fixture.controller.setScopeStorageInfo(QVariantMap{
      {QStringLiteral("C:/"),
       QVariantMap{
         {QStringLiteral("label"), QStringLiteral("System")},
         {QStringLiteral("freeBytes"), qint64{120 * kGiB}},
         {QStringLiteral("totalBytes"), qint64{500 * kGiB}},
         {QStringLiteral("valid"), true},
         {QStringLiteral("healthState"), 1},
         {QStringLiteral("healthWarning"), QString()},
       }},
      {QStringLiteral("D:/"),
       QVariantMap{
         {QStringLiteral("label"), QStringLiteral("Media")},
         {QStringLiteral("freeBytes"), qint64{40 * kGiB}},
         {QStringLiteral("totalBytes"), qint64{1000 * kGiB}},
         {QStringLiteral("valid"), true},
         {QStringLiteral("healthState"), 2},
         {QStringLiteral("healthWarning"), QStringLiteral("SMART predictive warning")},
       }},
    });
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QTest::qWait(100);

    QCOMPARE(window->property("activePageIndex").toInt(), 0);
    auto* drivesCard = qobject_cast<QQuickItem*>(findRequired(window, "overviewDrivesCard"));
    QObject* manageBtn = findRequired(window, "overviewManageLocationsButton");
    QVERIFY2(drivesCard != nullptr, "Expected overviewDrivesCard inside OverviewPage.");
    QVERIFY2(manageBtn != nullptr, "Expected overviewManageLocationsButton inside overviewDrivesCard.");
    QTRY_VERIFY(drivesCard->isVisible());

    QObject* cap0 = findRequired(window, "overviewDriveCapacityText_0");
    QObject* bar0 = findRequired(window, "overviewDriveCapacityBar_0");
    QObject* health0 = findRequired(window, "overviewDriveHealthBadge_0");
    QObject* cap1 = findRequired(window, "overviewDriveCapacityText_1");
    QObject* health1 = findRequired(window, "overviewDriveHealthBadge_1");
    QVERIFY(cap0 != nullptr);
    QVERIFY(bar0 != nullptr);
    QVERIFY(health0 != nullptr);
    QVERIFY(cap1 != nullptr);
    QVERIFY(health1 != nullptr);

    const QString cap0Text = cap0->property("text").toString();
    QVERIFY2(
      cap0Text.contains(fixture.controller.formatBytesForUi(120 * kGiB))
        && cap0Text.contains(fixture.controller.formatBytesForUi(500 * kGiB)),
      qPrintable(cap0Text));
    QVERIFY(bar0->property("visible").toBool());
    QCOMPARE(health0->property("text").toString(), QStringLiteral("Healthy"));
    QCOMPARE(health1->property("text").toString(), QStringLiteral("Warning"));

    // Verify zero approximate duplicate-byte or "% dup" guesses inside overviewDrivesCard.
    const QList<QObject*> descendants = drivesCard->findChildren<QObject*>();
    for (QObject* child : descendants)
    {
      const QVariant textProp = child->property("text");
      if (!textProp.isValid())
        continue;
      const QString text = textProp.toString().toLower();
      QVERIFY2(
        !text.contains(QStringLiteral("dup")) && !text.contains(QStringLiteral("reclaimable")),
        qPrintable(QStringLiteral("Unexpected approximate duplicate text in overviewDrivesCard: %1")
                     .arg(text)));
    }

    // Manage locations button navigates to Locations (activePageIndex == 2).
    QVERIFY(QMetaObject::invokeMethod(manageBtn, "click"));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 2);

    QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
  }

  void globalSearchDebouncesToControllerAndNavigatesToReview()
  {
    UiFixture fixture;
    fixture.controller.populateModels();
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QTest::qWait(100);

    // Starts on Overview (0).
    QCOMPARE(window->property("activePageIndex").toInt(), 0);
    auto* searchField = qobject_cast<QQuickItem*>(findRequired(window, "globalSearchField"));
    QObject* clearBtn = findRequired(window, "clearGlobalSearchButton");
    QVERIFY(searchField != nullptr);
    QVERIFY(clearBtn != nullptr);

    const auto typeAscii = [window](const QString& text) {
      for (const QChar ch : text)
      {
        QTest::keyClick(window, ch.toLatin1());
      }
    };

    // Typing debounces 250 ms before committing to controller.groupSearchQuery and switching to Review.
    searchField->forceActiveFocus();
    QTRY_VERIFY(searchField->hasActiveFocus());
    typeAscii(QStringLiteral("vacation"));
    QCOMPARE(searchField->property("text").toString(), QStringLiteral("vacation"));
    QCOMPARE(fixture.controller.groupSearchQuery(), QString());

    QTRY_COMPARE_WITH_TIMEOUT(fixture.controller.groupSearchQuery(), QStringLiteral("vacation"), 1000);
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 1);

    // Clear button immediately resets groupSearchQuery to "".
    QVERIFY(clearBtn->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(clearBtn, "click"));
    QCOMPARE(searchField->property("text").toString(), QString());
    QCOMPARE(fixture.controller.groupSearchQuery(), QString());

    // Return/Enter from Locations immediately commits search and switches to Review.
    QVERIFY(QMetaObject::invokeMethod(window, "navigateToPage", Q_ARG(QVariant, 2)));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 2);
    searchField->forceActiveFocus();
    QTRY_VERIFY(searchField->hasActiveFocus());
    typeAscii(QStringLiteral("holiday"));
    QTest::keyClick(window, Qt::Key_Return);
    QCOMPARE(fixture.controller.groupSearchQuery(), QStringLiteral("holiday"));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 1);

    // External clear via ReviewPage's Clear button syncs globalSearchField.text back to "".
    QObject* reviewClearBtn = findRequired(window, "clearMinimumDuplicateCopiesButton");
    QVERIFY(reviewClearBtn != nullptr);
    QTRY_VERIFY(reviewClearBtn->property("visible").toBool());
    QVERIFY(QMetaObject::invokeMethod(reviewClearBtn, "click"));
    QTRY_COMPARE(fixture.controller.groupSearchQuery(), QString());
    QTRY_COMPARE(searchField->property("text").toString(), QString());

    QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
  }

  void finalFixWaveContracts()
  {
    const auto restoreViewMode = qScopeGuard([]() {
      QSettings settings;
      settings.setValue(QStringLiteral("WorkspaceLayoutV1/reviewViewMode"), QStringLiteral("grid"));
      settings.sync();
    });
    UiFixture fixture;
    fixture.controller.setScopes({}, {});
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->resize(1280, 820);
    window->show();
    QTest::qWait(100);

    // 1. Disabled primary FluentButtons drop highlighted so WinUI doesn't draw a low-contrast grey pill.
    QObject* startScanButton = findRequired(window, "startScanButton");
    QObject* onboardingStartButton = findRequired(window, "overviewOnboardingStartScanButton");
    QVERIFY(startScanButton != nullptr && onboardingStartButton != nullptr);
    QVERIFY(!startScanButton->property("enabled").toBool());
    QVERIFY(!startScanButton->property("highlighted").toBool());
    QVERIFY(!onboardingStartButton->property("enabled").toBool());
    QVERIFY(!onboardingStartButton->property("highlighted").toBool());
    fixture.controller.setScopes({QStringLiteral("C:/fixture")}, {QStringLiteral("C:/fixture")});
    QTRY_VERIFY(startScanButton->property("enabled").toBool());
    QVERIFY(startScanButton->property("highlighted").toBool());
    QVERIFY(onboardingStartButton->property("highlighted").toBool());

    // 2. FluentScrollBar hides when size >= 1.0 (non-scrolling Overview) and shows when size < 1.0.
    auto* overviewFlickable = qobject_cast<QQuickItem*>(findRequired(window, "overviewFlickable"));
    QVERIFY(overviewFlickable != nullptr);
    QQuickItem* overviewScrollBar = nullptr;
    for (QQuickItem* child : overviewFlickable->findChildren<QQuickItem*>())
    {
      if (QString::fromLatin1(child->metaObject()->className()).contains(QStringLiteral("FluentScrollBar")))
      {
        overviewScrollBar = child;
        break;
      }
    }
    QVERIFY2(overviewScrollBar != nullptr, "Expected FluentScrollBar on overviewFlickable.");
    QCOMPARE(overviewScrollBar->implicitWidth(), qreal(12));
    QTRY_VERIFY(overviewScrollBar->property("size").toReal() >= 1.0);
    QTRY_VERIFY(!overviewScrollBar->isVisible());
    window->resize(1024, 340);
    QTRY_VERIFY(overviewScrollBar->property("size").toReal() < 1.0);
    QTRY_VERIFY(overviewScrollBar->isVisible());
    window->resize(1024, 640);
    QTRY_COMPARE(window->size(), QSize(1024, 640));

    // 3. The step 2 CheckBox carries its label directly and lines up with Start scan. Locations
    //   CheckBoxes stay compact (no 73px dead gap) and clicking a label toggles them.
    auto* overviewToggle = qobject_cast<QQuickItem*>(findRequired(window, "overviewCleanupModeToggle"));
    auto* onboardingStartItem = qobject_cast<QQuickItem*>(onboardingStartButton);
    QVERIFY(overviewToggle != nullptr && onboardingStartItem != nullptr);
    QCOMPARE(overviewToggle->property("text").toString(),
             QStringLiteral("Prioritize largest files first (Cleanup mode)"));
    QCOMPARE(overviewToggle->property("leftPadding").toReal(), qreal(0));
    QVERIFY2(
      qAbs(itemRectIn(overviewToggle, window->contentItem()).left()
           - itemRectIn(onboardingStartItem, window->contentItem()).left()) <= 1.0,
      "Expected overviewCleanupModeToggle to align flush with Start scan button.");

    QVERIFY(QMetaObject::invokeMethod(window, "navigateToPage", Q_ARG(QVariant, 2)));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 2);
    QTest::qWait(50);
    auto* locationsToggle = qobject_cast<QQuickItem*>(findRequired(window, "locationsCleanupModeToggle"));
    auto* locationsLabelCol = qobject_cast<QQuickItem*>(findRequired(window, "locationsCleanupModeLabelColumn"));
    auto* scopeToggle = qobject_cast<QQuickItem*>(findRequired(window, "includedScopeToggle_0"));
    auto* scopeLabelCol = qobject_cast<QQuickItem*>(findRequired(window, "includedScopeToggle_0_labelColumn"));
    QVERIFY(locationsToggle != nullptr && locationsLabelCol != nullptr);
    QVERIFY(scopeToggle != nullptr && scopeLabelCol != nullptr);
    QVERIFY2(locationsToggle->width() <= 28.0,
             qPrintable(QStringLiteral("locationsCleanupModeToggle too wide: %1").arg(locationsToggle->width())));
    QVERIFY2(scopeToggle->width() <= 28.0,
             qPrintable(QStringLiteral("includedScopeToggle_0 too wide: %1").arg(scopeToggle->width())));

    QVERIFY(!fixture.controller.cleanupModeEnabled());
    const QPoint cleanupLabelCenter =
      locationsLabelCol->mapToScene(QPointF(locationsLabelCol->width() / 2.0,
                                            locationsLabelCol->height() / 2.0)).toPoint();
    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, cleanupLabelCenter);
    QTRY_VERIFY(fixture.controller.cleanupModeEnabled());
    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, cleanupLabelCenter);
    QTRY_VERIFY(!fixture.controller.cleanupModeEnabled());

    QCOMPARE(fixture.controller.enabledScopes().size(), 1);
    const QPoint scopeLabelCenter =
      scopeLabelCol->mapToScene(QPointF(scopeLabelCol->width() / 2.0,
                                        scopeLabelCol->height() / 2.0)).toPoint();
    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, scopeLabelCenter);
    QTRY_COMPARE(fixture.controller.enabledScopes().size(), 0);
    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, scopeLabelCenter);
    QTRY_COMPARE(fixture.controller.enabledScopes().size(), 1);

    // 4 & 10. Global search field enforces maximumLength <= 1024; appStatusBar exists with valid fill.
    QObject* globalSearchField = findRequired(window, "globalSearchField");
    QObject* appStatusBar = findRequired(window, "appStatusBar");
    QVERIFY(globalSearchField != nullptr && appStatusBar != nullptr);
    QCOMPARE(globalSearchField->property("maximumLength").toInt(), 1024);
    QVERIFY(appStatusBar->property("color").value<QColor>().isValid());

    // 5. StagingDock visibility adds bottomMargin scroll clearance on Overview, Locations, and Health.
    auto* stagingDock = qobject_cast<QQuickItem*>(findRequired(window, "stagingDock"));
    auto* locationsFlickable = qobject_cast<QQuickItem*>(findRequired(window, "locationsFlickable"));
    auto* healthFlickable = qobject_cast<QQuickItem*>(findRequired(window, "healthFlickable"));
    QVERIFY(stagingDock != nullptr && locationsFlickable != nullptr && healthFlickable != nullptr);
    fixture.controller.setMarkedForTrashSummary(0, 0);
    QTRY_VERIFY(!stagingDock->isVisible());
    QCOMPARE(overviewFlickable->property("bottomMargin").toReal(), qreal(0));
    QCOMPARE(locationsFlickable->property("bottomMargin").toReal(), qreal(0));
    QCOMPARE(healthFlickable->property("bottomMargin").toReal(), qreal(0));

    fixture.controller.setMarkedForTrashSummary(2, 10LL * 1024 * 1024);
    fixture.controller.setCanMoveMarkedToTrash(true);
    QTRY_VERIFY(stagingDock->isVisible());
    const qreal expectedClearance = stagingDock->height() + 16.0;
    QTRY_VERIFY(overviewFlickable->property("bottomMargin").toReal() >= expectedClearance);
    QTRY_VERIFY(locationsFlickable->property("bottomMargin").toReal() >= expectedClearance);
    QTRY_VERIFY(healthFlickable->property("bottomMargin").toReal() >= expectedClearance);
    fixture.controller.setMarkedForTrashSummary(0, 0);
    QTRY_VERIFY(!stagingDock->isVisible());

    // 6. ReviewPage empty state shows filtered copy & "Clear filter" when mediaMode has 0 matches
    //    on a non-empty library.
    QVERIFY(QMetaObject::invokeMethod(window, "navigateToPage", Q_ARG(QVariant, 1)));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 1);
    fixture.controller.setOverviewMetrics(QVariantMap{
      {QStringLiteral("valid"), true},
      {QStringLiteral("totalGroupCount"), qint64{12}},
      {QStringLiteral("photoGroupCount"), qint64{12}},
      {QStringLiteral("videoGroupCount"), qint64{0}},
    });
    fixture.controller.clearModels();
    fixture.controller.setDuplicateGroupMatchingTotal(0, true);
    fixture.controller.setMediaMode(2);
    QObject* emptyState = findRequired(window, "duplicateGroupsEmptyState");
    QVERIFY(emptyState != nullptr);
    QTRY_VERIFY(emptyState->property("visible").toBool());
    QCOMPARE(emptyState->property("title").toString(), QStringLiteral("No groups match this filter"));
    QVERIFY(emptyState->property("description").toString().contains(QStringLiteral("videos")));
    QCOMPARE(emptyState->property("actionText").toString(), QStringLiteral("Clear filter"));

    // Respect scan-active lock on mediaMode: hide "Clear filter" when only mediaMode is active during scan.
    fixture.controller.setScanning(true);
    QTRY_COMPARE(emptyState->property("actionText").toString(), QString());
    fixture.controller.setScanning(false);
    QTRY_COMPARE(emptyState->property("actionText").toString(), QStringLiteral("Clear filter"));
    QVERIFY(QMetaObject::invokeMethod(emptyState, "actionTriggered"));
    QTRY_COMPARE(fixture.controller.mediaMode(), 0);

    // 7. ReviewPage resets scroll position for both List and Grid when groupSearchQuery or mediaMode changes.
    fixture.controller.populateModels();
    fixture.controller.setDuplicateGroupRowCount(40);
    auto* groupsList = qobject_cast<QQuickItem*>(findRequired(window, "groupsListView"));
    auto* groupsGrid = qobject_cast<QQuickItem*>(findRequired(window, "groupsGridView"));
    QObject* listButton = findRequired(window, "viewModeListButton");
    QObject* gridButton = findRequired(window, "viewModeGridButton");
    QVERIFY(groupsList != nullptr && groupsGrid != nullptr && listButton != nullptr && gridButton != nullptr);

    QVERIFY(QMetaObject::invokeMethod(gridButton, "click"));
    QTRY_VERIFY(groupsGrid->isVisible());
    QVERIFY(groupsGrid->setProperty("contentY", 300));
    QTRY_VERIFY(groupsGrid->property("contentY").toReal() > 100.0);
    fixture.controller.setGroupSearchQuery(QStringLiteral("holiday"));
    QTRY_COMPARE(groupsGrid->property("contentY").toReal(), qreal(0));

    QVERIFY(groupsGrid->setProperty("contentY", 300));
    QTRY_VERIFY(groupsGrid->property("contentY").toReal() > 100.0);
    fixture.controller.setMediaMode(1);
    QTRY_COMPARE(groupsGrid->property("contentY").toReal(), qreal(0));

    QVERIFY(QMetaObject::invokeMethod(listButton, "click"));
    QTRY_VERIFY(groupsList->isVisible());
    QVERIFY(groupsList->setProperty("contentY", 300));
    QTRY_VERIFY(groupsList->property("contentY").toReal() > 100.0);
    fixture.controller.setGroupSearchQuery(QString());
    QTRY_COMPARE(groupsList->property("contentY").toReal(), qreal(0));

    QVERIFY(groupsList->setProperty("contentY", 300));
    QTRY_VERIFY(groupsList->property("contentY").toReal() > 100.0);
    fixture.controller.setMediaMode(0);
    QTRY_COMPARE(groupsList->property("contentY").toReal(), qreal(0));

    QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
  }

  void reviewComboBoxBackgroundsFillControlHeight()
  {
    // In Qt 6.11 FluentWinUI3, an explicit `height: 32` equal to ComboBox's implicitHeight leaves
    // ItemGroup's visible StyleImage background child at height 0 (BorderImage clamped to 8 px),
    // which draws a stray empty pill bar above the ComboBox text. ReviewPage's groupSortCombo and
    // GroupInspectorPane's fileSortCombo must size that child to the full control box.
    auto checkCombosAtSize = [](const QSize& windowSize) {
      UiFixture fixture;
      QQuickWindow* window = fixture.load();
      QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
      window->resize(windowSize);
      window->show();
      QTest::qWait(50);
      QVERIFY(QMetaObject::invokeMethod(window, "navigateToPage", Q_ARG(QVariant, 1)));
      QTRY_COMPARE(window->property("activePageIndex").toInt(), 1);
      QTest::qWait(50);

      for (const char* name : {"groupSortCombo", "fileSortCombo"})
      {
        auto* combo = qobject_cast<QQuickItem*>(findRequired(window, name));
        QVERIFY2(combo != nullptr, name);
        QTRY_VERIFY2(combo->isVisible() && combo->width() >= 100.0 && combo->height() >= 28.0,
                     name);
        auto* background = combo->property("background").value<QQuickItem*>();
        QVERIFY2(background != nullptr, name);
        QTRY_VERIFY2(background->width() >= combo->width() - 1.0
                       && background->height() >= combo->height() - 1.0,
                     name);
        bool checkedVisibleChild = false;
        for (QQuickItem* child : background->childItems())
        {
          if (!child->isVisible())
          {
            continue;
          }
          checkedVisibleChild = true;
          QVERIFY2(
            child->width() >= background->width() - 1.0
              && child->height() >= background->height() - 1.0,
            qPrintable(QStringLiteral("%1 background child collapsed (%2x%3 vs %4x%5 at %6x%7)")
                         .arg(QLatin1String(name))
                         .arg(child->width())
                         .arg(child->height())
                         .arg(background->width())
                         .arg(background->height())
                         .arg(windowSize.width())
                         .arg(windowSize.height())));
        }
        QVERIFY2(checkedVisibleChild, name);
      }
      QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
    };

    checkCombosAtSize(QSize(1440, 900));
    checkCombosAtSize(QSize(1024, 640));
  }

  void controlledShutdownDialogReopensAfterCancel()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();

    QObject* shutdownDialog = findRequired(window, "controlledShutdownDialog");
    QObject* keepOpenButton = findRequired(window, "keepAppOpenDuringShutdownButton");
    QVERIFY(shutdownDialog != nullptr);
    QVERIFY(keepOpenButton != nullptr);
    QTRY_VERIFY(!shutdownDialog->property("visible").toBool());

    fixture.controller.setCloseGuardState(
      {QStringLiteral("A scan is running.")}, 1,
      QStringLiteral("Stopping safely for test"), {}, QStringLiteral("Scan"), 100, true, false);
    QTRY_VERIFY(shutdownDialog->property("visible").toBool());
    QTRY_VERIFY(keepOpenButton->property("enabled").toBool());

    // Entering the close/exit paths again while shutdown is active must keep the declarative
    // binding.
    window->close();
    QVERIFY(QMetaObject::invokeMethod(window, "handleApplicationExitRequest"));
    QTRY_VERIFY(shutdownDialog->property("visible").toBool());

    QVERIFY(QMetaObject::invokeMethod(keepOpenButton, "clicked"));
    QTRY_COMPARE(fixture.controller.controlledShutdownCancels(), 1);
    QTRY_VERIFY(!shutdownDialog->property("visible").toBool());

    fixture.controller.beginControlledShutdown();
    QTRY_COMPARE(fixture.controller.controlledShutdownRequests(), 1);
    QTRY_VERIFY(shutdownDialog->property("visible").toBool());

    fixture.controller.setCloseGuardState(
      {QStringLiteral("A scan is running.")}, 2,
      QStringLiteral("Waiting for atomic boundary"), {}, QStringLiteral("Scan"), 200, true, false);
    QTRY_VERIFY(shutdownDialog->property("visible").toBool());
    fixture.controller.setCloseGuardState(
      {QStringLiteral("A scan is running.")}, 3, QStringLiteral("Safe to close."), {}, {}, 300,
      false, false);
    QTRY_VERIFY(!shutdownDialog->property("visible").toBool());
    fixture.controller.setCloseGuardState(
      {QStringLiteral("Closing writer.")}, 4, QStringLiteral("Finishing close."), {},
      QStringLiteral("Writer"), 400, false, true);
    QTRY_VERIFY(shutdownDialog->property("visible").toBool());

    QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
  }

  void settingsAndCacheControlsPreserveBindingsAfterUserInteraction()
  {
    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();
    QCoreApplication::processEvents();

    QObject* settingsButton = findRequired(window, "settingsButton");
    QObject* settingsDialog = findRequired(window, "settingsDialog");
    QObject* closeSettingsButton = findRequired(window, "closeSettingsButton");
    QObject* settingsThemeComboBox = findRequired(window, "settingsThemeComboBox");
    QObject* minimizeCheckBox = findRequired(window, "minimizeToTrayCheckBox");
    QObject* soundCheckBox = findRequired(window, "recycleCompletionSoundCheckBox");
    QObject* hashCheckBox = findRequired(window, "hashDuringDiscoveryCheckBox");
    QObject* cacheOldestCheckBox = findRequired(window, "cacheVerificationOldestFirstCheckBox");
    QVERIFY(settingsButton != nullptr);
    QVERIFY(settingsDialog != nullptr);
    QVERIFY(closeSettingsButton != nullptr);
    QVERIFY(settingsThemeComboBox != nullptr);
    QVERIFY(minimizeCheckBox != nullptr);
    QVERIFY(soundCheckBox != nullptr);
    QVERIFY(hashCheckBox != nullptr);
    QVERIFY(cacheOldestCheckBox != nullptr);

    // 1. settingsThemeComboBox: a user selection (imperative currentIndex write + activated) must
    //   not break later updates from the controller or the AppTitleBar menu.
    QVERIFY(QMetaObject::invokeMethod(settingsButton, "click"));
    QTRY_VERIFY(settingsDialog->property("visible").toBool());
    QCOMPARE(settingsThemeComboBox->property("currentIndex").toInt(), 0);
    QVERIFY(settingsThemeComboBox->setProperty("currentIndex", 2));
    QVERIFY(QMetaObject::invokeMethod(settingsThemeComboBox, "activated", Q_ARG(int, 2)));
    QTRY_COMPARE(fixture.controller.themeMode(), QStringLiteral("dark"));
    QTRY_COMPARE(settingsThemeComboBox->property("currentIndex").toInt(), 2);

    fixture.controller.setThemeMode(QStringLiteral("light"));
    QTRY_COMPARE(settingsThemeComboBox->property("currentIndex").toInt(), 1);
    QCOMPARE(settingsThemeComboBox->property("currentText").toString(), QStringLiteral("Light"));

    // 2. minimizeToTrayCheckBox & recycleCompletionSoundCheckBox: after an imperative checked write
    //   + toggled, they must still follow tray/controller updates.
    QVERIFY(QMetaObject::invokeMethod(findRequired(window, "settingsNavGeneral"), "click"));
    QTRY_COMPARE(settingsDialog->property("activeCategoryIndex").toInt(), 1);
    fixture.trayController.setTrayAvailable(true);
    QTRY_VERIFY(minimizeCheckBox->property("enabled").toBool());
    QVERIFY(!minimizeCheckBox->property("checked").toBool());
    QVERIFY(minimizeCheckBox->setProperty("checked", true));
    QVERIFY(QMetaObject::invokeMethod(minimizeCheckBox, "toggled"));
    QTRY_VERIFY(fixture.trayController.minimizeToTray());
    QTRY_VERIFY(minimizeCheckBox->property("checked").toBool());
    fixture.trayController.setMinimizeToTray(false);
    QTRY_VERIFY(!minimizeCheckBox->property("checked").toBool());
    fixture.trayController.setMinimizeToTray(true);
    QTRY_VERIFY(minimizeCheckBox->property("checked").toBool());

    QVERIFY(soundCheckBox->property("checked").toBool());
    QVERIFY(soundCheckBox->setProperty("checked", false));
    QVERIFY(QMetaObject::invokeMethod(soundCheckBox, "toggled"));
    QTRY_VERIFY(!fixture.controller.recycleCompletionSoundEnabled());
    fixture.controller.setRecycleCompletionSoundEnabled(true);
    QTRY_VERIFY(soundCheckBox->property("checked").toBool());
    fixture.controller.setRecycleCompletionSoundEnabled(false);
    QTRY_VERIFY(!soundCheckBox->property("checked").toBool());

    // 3. hashDuringDiscoveryCheckBox: an accepted toggle keeps the binding, and a rejected write
    //   (while scanning) snaps checked back to the controller state.
    QVERIFY(QMetaObject::invokeMethod(findRequired(window, "settingsNavScanning"), "click"));
    QTRY_COMPARE(settingsDialog->property("activeCategoryIndex").toInt(), 2);
    QVERIFY(!hashCheckBox->property("checked").toBool());
    QVERIFY(hashCheckBox->setProperty("checked", true));
    QVERIFY(QMetaObject::invokeMethod(hashCheckBox, "toggled"));
    QTRY_VERIFY(fixture.controller.hashDuringDiscoveryEnabled());
    fixture.controller.setHashDuringDiscoveryEnabled(false);
    QTRY_VERIFY(!hashCheckBox->property("checked").toBool());

    fixture.controller.setScanning(true);
    QTRY_VERIFY(!hashCheckBox->property("enabled").toBool());
    QVERIFY(hashCheckBox->setProperty("checked", true));
    QVERIFY(QMetaObject::invokeMethod(hashCheckBox, "toggled"));
    QTRY_VERIFY(!fixture.controller.hashDuringDiscoveryEnabled());
    QTRY_VERIFY(!hashCheckBox->property("checked").toBool());
    fixture.controller.setScanning(false);
    QTRY_VERIFY(hashCheckBox->property("enabled").toBool());
    fixture.controller.setHashDuringDiscoveryEnabled(true);
    QTRY_VERIFY(hashCheckBox->property("checked").toBool());

    // Close Settings and verify AppTitleBar theme menu still updates settingsThemeComboBox.
    QVERIFY(QMetaObject::invokeMethod(closeSettingsButton, "click"));
    QTRY_VERIFY(!settingsDialog->property("visible").toBool());
    QObject* themeMenuButton = findRequired(window, "themeMenuButton");
    QObject* themeMenu = findRequired(window, "themeMenu");
    QObject* themeOptionSystem = findRequired(window, "themeOptionSystem");
    QVERIFY(themeMenuButton != nullptr && themeMenu != nullptr && themeOptionSystem != nullptr);
    QVERIFY(QMetaObject::invokeMethod(themeMenuButton, "click"));
    QTRY_VERIFY_WITH_TIMEOUT(themeMenu->property("visible").toBool(), 1000);
    QVERIFY(QMetaObject::invokeMethod(themeOptionSystem, "click"));
    QTRY_COMPARE(fixture.controller.themeMode(), QStringLiteral("system"));
    QTRY_COMPARE(settingsThemeComboBox->property("currentIndex").toInt(), 0);
    QCOMPARE(settingsThemeComboBox->property("currentText").toString(), QStringLiteral("System"));

    // 4. cacheVerificationOldestFirstCheckBox: an imperative checked write + toggled keeps the
    //   binding to controller.cacheVerificationPrioritizeOldest.
    QObject* navHealth = findRequired(window, "navHealthButton");
    QObject* cacheButton = findRequired(window, "healthOpenCacheButton");
    QObject* cacheDialog = findRequired(window, "cacheHealthDialog");
    QVERIFY(navHealth != nullptr && cacheButton != nullptr && cacheDialog != nullptr);
    QVERIFY(QMetaObject::invokeMethod(navHealth, "click"));
    QTRY_COMPARE(window->property("activePageIndex").toInt(), 3);
    QVERIFY(QMetaObject::invokeMethod(cacheButton, "click"));
    QTRY_VERIFY(cacheDialog->property("visible").toBool());
    QVERIFY(cacheOldestCheckBox->property("checked").toBool());
    QVERIFY(cacheOldestCheckBox->setProperty("checked", false));
    QVERIFY(QMetaObject::invokeMethod(cacheOldestCheckBox, "toggled"));
    QTRY_VERIFY(!fixture.controller.cacheVerificationPrioritizeOldest());
    fixture.controller.setCacheVerificationPrioritizeOldest(true);
    QTRY_VERIFY(cacheOldestCheckBox->property("checked").toBool());
    fixture.controller.setCacheVerificationPrioritizeOldest(false);
    QTRY_VERIFY(!cacheOldestCheckBox->property("checked").toBool());

    QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
  }

  void operationStripHiddenDetailAvoidsGridCellCollision()
  {
    QStringList qtWarnings;
    capturedQtWarnings = &qtWarnings;
    previousQtMessageHandler = qInstallMessageHandler(captureQtWarningsHandler);
    const auto restoreHandler = qScopeGuard([]() {
      qInstallMessageHandler(previousQtMessageHandler);
      previousQtMessageHandler = nullptr;
      capturedQtWarnings = nullptr;
    });

    UiFixture fixture;
    QQuickWindow* window = fixture.load();
    QVERIFY2(window != nullptr, qPrintable(warningReport(fixture.warnings)));
    window->show();

    QQmlComponent component(
      &fixture.engine,
      QUrl(QStringLiteral("qrc:/qt/qml/DedupApp/qml/OperationStrip.qml")));
    QVERIFY2(component.status() == QQmlComponent::Ready, qPrintable(component.errorString()));
    std::unique_ptr<QObject> stripObject(component.create(fixture.engine.rootContext()));
    auto* strip = qobject_cast<QQuickItem*>(stripObject.get());
    QVERIFY(strip != nullptr);
    strip->setParentItem(window->contentItem());
    strip->setWidth(520);

    auto* titleText = qobject_cast<QQuickItem*>(findRequired(strip, "operationStripTitleText"));
    auto* detailText = qobject_cast<QQuickItem*>(findRequired(strip, "operationStripDetailText"));
    QVERIFY(titleText != nullptr);
    QVERIFY(detailText != nullptr);

    const auto readAttachedInt = [](QQuickItem* item, const QString& propName) {
      return QQmlProperty::read(item, propName, qmlContext(item)).toInt();
    };

    // Case 1: detail hidden (empty) and wrapDetail == false -> title spans (0,0..1), detail moves to row 1.
    strip->setProperty("wrapDetail", false);
    strip->setProperty("title", QStringLiteral("Moving files to Recycle Bin"));
    strip->setProperty("detail", QString());
    QTRY_VERIFY(!detailText->property("visible").toBool());
    QCOMPARE(readAttachedInt(titleText, QStringLiteral("Layout.row")), 0);
    QCOMPARE(readAttachedInt(titleText, QStringLiteral("Layout.column")), 0);
    QCOMPARE(readAttachedInt(titleText, QStringLiteral("Layout.columnSpan")), 2);
    QCOMPARE(readAttachedInt(detailText, QStringLiteral("Layout.row")), 1);
    QCOMPARE(readAttachedInt(detailText, QStringLiteral("Layout.column")), 0);
    QCOMPARE(readAttachedInt(detailText, QStringLiteral("Layout.columnSpan")), 2);

    // Case 2: detail hidden because detail == title with wrapDetail == false -> still row 1.
    strip->setProperty("detail", QStringLiteral("Moving files to Recycle Bin"));
    QTRY_VERIFY(!detailText->property("visible").toBool());
    QCOMPARE(readAttachedInt(detailText, QStringLiteral("Layout.row")), 1);
    QCOMPARE(readAttachedInt(detailText, QStringLiteral("Layout.column")), 0);
    QCOMPARE(readAttachedInt(detailText, QStringLiteral("Layout.columnSpan")), 2);

    // Case 3: detail visible with wrapDetail == false -> side-by-side at (0,0) and (0,1).
    strip->setProperty("detail", QStringLiteral("42 files checked"));
    QTRY_VERIFY(detailText->property("visible").toBool());
    QCOMPARE(readAttachedInt(titleText, QStringLiteral("Layout.row")), 0);
    QCOMPARE(readAttachedInt(titleText, QStringLiteral("Layout.column")), 0);
    QCOMPARE(readAttachedInt(titleText, QStringLiteral("Layout.columnSpan")), 1);
    QCOMPARE(readAttachedInt(detailText, QStringLiteral("Layout.row")), 0);
    QCOMPARE(readAttachedInt(detailText, QStringLiteral("Layout.column")), 1);
    QCOMPARE(readAttachedInt(detailText, QStringLiteral("Layout.columnSpan")), 1);

    // Case 4: wrapDetail == true -> title spans row 0, detail spans row 1.
    strip->setProperty("wrapDetail", true);
    QCOMPARE(readAttachedInt(titleText, QStringLiteral("Layout.columnSpan")), 2);
    QCOMPARE(readAttachedInt(detailText, QStringLiteral("Layout.row")), 1);
    QCOMPARE(readAttachedInt(detailText, QStringLiteral("Layout.column")), 0);
    QCOMPARE(readAttachedInt(detailText, QStringLiteral("Layout.columnSpan")), 2);

    QStringList gridWarnings;
    for (const QString& warning : qtWarnings)
    {
      if (warning.contains(QStringLiteral("QGridLayoutEngine"), Qt::CaseInsensitive))
      {
        gridWarnings.push_back(warning);
      }
    }
    QVERIFY2(gridWarnings.isEmpty(), qPrintable(gridWarnings.join(u'\n')));
    QVERIFY2(fixture.warnings.isEmpty(), qPrintable(warningReport(fixture.warnings)));
  }
};

int main(int argc, char** argv)
{
  qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("offscreen"));
  qputenv("QT_QUICK_BACKEND", QByteArrayLiteral("software"));
  QQuickStyle::setStyle(QStringLiteral("FluentWinUI3"));
  QGuiApplication application(argc, argv);
  QTemporaryDir settingsRoot;
  if (!settingsRoot.isValid()) return 2;
  QCoreApplication::setOrganizationName(QStringLiteral("DedupToolsTests"));
  QCoreApplication::setApplicationName(QStringLiteral("FS Dedup Cleaner QML UI Tests"));
  QSettings::setDefaultFormat(QSettings::IniFormat);
  QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsRoot.path());
  QmlUiContractTests tests;
  return QTest::qExec(&tests, argc, argv);
}

#include "QmlUiContractTests.moc"
