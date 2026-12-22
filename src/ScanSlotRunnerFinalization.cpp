#include "ScanSlotRunner.h"

#include "BoundedScopeRevalidation.h"
#include "DatabaseManager.h"
#include "DatabaseSchema.h"
#include "Diagnostics.h"
#include "DurableScanState.h"
#include "FileIdentity.h"
#include "FileIdentityQt.h"
#include "IntrinsicPathPolicy.h"
#include "JournalCursorPolicy.h"
#include "PathUtils.h"
#include "ResourceGovernor.h"
#include "ScanBoundedUsn.h"
#include "ScanCandidate.h"
#include "ScanDiscoveryProducer.h"
#include "ScanJournalReplay.h"
#include "ScanSpools.h"
#include "ScanStagedMerge.h"
#include "UsnJournal.h"
#include "WindowsLocator.h"
#include "WorkScheduler.h"

#include <QtCore/QCryptographicHash>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QHash>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QMutexLocker>
#include <QtCore/QScopeGuard>
#include <QtCore/QSet>
#include <QtCore/QUuid>
#include <QtSql/QSqlDatabase>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <thread>
#include <utility>

namespace scan_internal {

using namespace std::chrono_literals;

namespace {

QString scanScopeSetKey(
  QStringList includedScopePrefixes,
  QStringList excludedScopePrefixes,
  const dedup::MediaMode mediaMode)
{
  includedScopePrefixes.sort(Qt::CaseSensitive);
  excludedScopePrefixes.sort(Qt::CaseSensitive);
  QCryptographicHash digest(QCryptographicHash::Sha256);
  const auto appendPart = [&digest](const char tag, const QString& value) {
    const QByteArray encoded = value.toUtf8();
    digest.addData(QByteArrayView(&tag, 1));
    digest.addData(QByteArray::number(encoded.size()));
    digest.addData(QByteArrayView(":", 1));
    digest.addData(encoded);
  };
  // Version the journal trust key independently from the database schema.  Bumping the key
  // version deliberately invalidates every stored checkpoint, forcing one complete traversal
  // before the USN no-change fast path can be trusted again; do so whenever the
  // discovery/authorization linearization changes what a checkpoint proves.
  appendPart('v', QStringLiteral("2"));
  appendPart('m', QString::number(static_cast<int>(mediaMode)));
  for (const QString& scope : includedScopePrefixes)
  {
    appendPart('i', scope);
  }
  for (const QString& scope : excludedScopePrefixes)
  {
    appendPart('e', scope);
  }
  return QString::fromLatin1(digest.result().toHex());
}

[[nodiscard]] std::pair<QString, QString> scopeRevalidationDescription(
  const dedup::BoundedScopeRevalidationCompletion completion)
{
  using Completion = dedup::BoundedScopeRevalidationCompletion;
  switch (completion)
  {
    case Completion::Matches:
      return {QStringLiteral("matches"), QStringLiteral("scope identity matches")};
    case Completion::Changed:
      return {QStringLiteral("changed"),
              QStringLiteral("scope identity changed or the path is unavailable")};
    case Completion::Cancelled:
      return {QStringLiteral("cancelled"), QStringLiteral("revalidation was cancelled")};
    case Completion::DeadlineExceeded:
      return {QStringLiteral("deadline_exceeded"),
              QStringLiteral("the scope revalidation deadline was exceeded")};
    case Completion::WorkerOccupied:
      return {QStringLiteral("worker_occupied"),
              QStringLiteral("the scope authorization worker is busy")};
    case Completion::QuarantineOccupied:
      return {QStringLiteral("quarantine_occupied"),
              QStringLiteral("a previous scope authorization worker is still quarantined")};
    case Completion::WorkerStartFailed:
      return {QStringLiteral("worker_start_failed"),
              QStringLiteral("the scope authorization worker could not start")};
    case Completion::InternalFailure:
      return {QStringLiteral("internal_failure"),
              QStringLiteral("an internal scope authorization failure occurred")};
  }
  return {QStringLiteral("internal_failure"),
          QStringLiteral("an unknown scope authorization failure occurred")};
}

}  // namespace

[[nodiscard]] QString scopeRevalidationFailureDetails(
  const dedup::AuthorizedScope& scope, const dedup::BoundedScopeRevalidationResult& result)
{
  const auto description = scopeRevalidationDescription(result.completion);
  return QStringLiteral("Scope: \"%1\" (%2). Reason: %3.")
    .arg(scope.locator(),
         scope.kind() == dedup::PersistedScopeKind::Included ? QStringLiteral("included")
                                                           : QStringLiteral("excluded"),
         description.second);
}

[[nodiscard]] dedup::BoundedScopeRevalidationResult revalidateScanScope(
  dedup::ScopeAuthorizationOptions options,
  const std::shared_ptr<const dedup::ScopeAuthorizationSnapshot>& snapshot,
  const qsizetype scopeIndex,
  const QStringView phase)
{
  // Each root gets the full background bound. A preceding root's work must
  // not consume the next root's opportunity to establish its proof.
  options.planTimeout = dedup::ScopeAuthorizationOptions::MaximumBackgroundPlanTimeout;
  const SteadyClock::time_point started = SteadyClock::now();
  dedup::BoundedScopeRevalidationResult result;
  // The bounded prover is one process-wide slot. A concurrent prover is
  // transient contention, not a failed proof: wait briefly for it to retire.
  for (int attempt = 0;; ++attempt)
  {
    result = dedup::revalidateAuthorizedScopeBounded(options, snapshot, scopeIndex);
    if (
      result.completion != dedup::BoundedScopeRevalidationCompletion::WorkerOccupied
      || attempt >= 20 || options.stopToken.stop_requested()
      || (options.cancellationToken
          && options.cancellationToken->load(std::memory_order_acquire)))
    {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{25});
  }
  if (!result.matches() && !result.cancelled())
  {
    const auto description = scopeRevalidationDescription(result.completion);
    QJsonObject fields{
      {QStringLiteral("event"), QStringLiteral("scope_revalidation_failed")},
      {QStringLiteral("phase"), phase.toString()},
      {QStringLiteral("scope_index"), static_cast<qint64>(scopeIndex)},
      {QStringLiteral("completion"), description.first},
      {QStringLiteral("elapsed_ms"),
       static_cast<qint64>(std::chrono::duration_cast<std::chrono::milliseconds>(
                            SteadyClock::now() - started).count())},
      {QStringLiteral("timeout_ms"),
       dedup::ScopeAuthorizationOptions::MaximumBackgroundPlanTimeout.count()},
      {QStringLiteral("worker_quarantined"), result.workerQuarantined},
    };
    if (
      snapshot && scopeIndex >= 0
      && scopeIndex < static_cast<qsizetype>(snapshot->authorizedScopes().size()))
    {
      const auto& scope = snapshot->authorizedScopes().at(scopeIndex);
      fields.insert(QStringLiteral("scope_path"), dedup::diagnostics::pathForLog(scope.locator()));
      fields.insert(
        QStringLiteral("scope_kind"),
        scope.kind() == dedup::PersistedScopeKind::Included ? QStringLiteral("included")
                                                         : QStringLiteral("excluded"));
    }
    const QString line = QString::fromUtf8(QJsonDocument(fields).toJson(QJsonDocument::Compact));
    // The async fence retries a miss on its own backoff; only a quarantined
    // provider is worth a warning there.
    if (phase == u"async_candidate_plan" && !result.workerQuarantined)
    {
      qCInfo(dedup::diagnostics::scan).noquote() << line;
    }
    else
    {
      qCWarning(dedup::diagnostics::scan).noquote() << line;
    }
  }
  return result;
}

bool isValidMediaTypeValue(int value)
{
  return value == static_cast<int>(dedup::MediaType::Photo)
         || value == static_cast<int>(dedup::MediaType::Video);
}

QString completedRunWhereClause()
{
  return QStringLiteral(
    "EXISTS (SELECT 1 FROM scan_runs "
    "WHERE scan_runs.id = files.last_seen_run AND scan_runs.finished_ms > 0)");
}

void bindValues(QSqlQuery& query, int* bindIndex, const QStringList& values)
{
  for (const QString& value : values)
  {
    query.bindValue(*bindIndex, value);
    *bindIndex += 1;
  }
}

void bindValues(QSqlQuery& query, int* bindIndex, const QVariantList& values)
{
  for (const QVariant& value : values)
  {
    query.bindValue(*bindIndex, value);
    *bindIndex += 1;
  }
}

QString mediaWhereClause(dedup::MediaMode mode)
{
  if (mode == dedup::MediaMode::Photos)
  {
    return QStringLiteral("media_type = 1");
  }
  if (mode == dedup::MediaMode::Videos)
  {
    return QStringLiteral("media_type = 2");
  }
  return QStringLiteral("media_type IN (1, 2)");
}

PipelineSlotRunner::PipelineSlotRunner(
  const ScanRequest& requestArg,
  const std::function<void(const ScanProgress&)>& progressCallbackArg,
  const std::shared_ptr<ScanControl>& scanControlArg,
  OperationResources* const operationResourcesArg,
  const ScanPassRole roleArg,
  QString& journalCleanupErrorArg)
  : request(requestArg)
  , progressCallback(progressCallbackArg)
  , scanControl(scanControlArg)
  , operationResources(operationResourcesArg)
  , role(roleArg)
  , journalCleanupError(journalCleanupErrorArg)
  , completionPulse(std::make_shared<ScanCompletionPulse>())
  , validationStageMetrics(std::make_shared<CandidateValidationStageMetrics>())
  , preparedRollingPass(roleArg == ScanPassRole::PreparedSlot)
  , preparedSlotSequence(
      operationResourcesArg != nullptr ? operationResourcesArg->rollingPreparedSlotSequence : 0)
  , ownsWriteCoordinator(!requestArg.writeCoordinator)
  , stagedCleanupBatchSize(
      requestArg.stagedRunCleanupBatchSizeOverrideForTesting > 0
        ? requestArg.stagedRunCleanupBatchSizeOverrideForTesting
        : 512)
  , tableSwapPublicationRequiredForTesting(
      static_cast<bool>(requestArg.beforePublicationCommitForTesting)
      || static_cast<bool>(requestArg.afterPublicationCommitOwnershipForTesting)
      || static_cast<bool>(requestArg.afterFinalScopeProofBeforePublicationTransactionForTesting)
      || static_cast<bool>(requestArg.beforePublicationScopeNativeOpenForTesting)
      || static_cast<bool>(requestArg.beforeFinalPublicationContentOpenForTesting)
      || static_cast<bool>(requestArg.afterTraversalCompleteForTesting))
  , hashDuringDiscoveryActive(
      requestArg.hashDuringDiscovery
      && requestArg.schedulingMode != dedup::ScanSchedulingMode::Cleanup)
  , cleanupScheduling(requestArg.schedulingMode == dedup::ScanSchedulingMode::Cleanup)
  , preparingRollingSuccessor(
      operationResourcesArg != nullptr && operationResourcesArg->deferRollingTailCommit)
  , rollingPreparedReplayOnly(
      operationResourcesArg != nullptr && operationResourcesArg->deferRollingTailCommit)
  , beforeStageWriteForTesting(requestArg.beforeStageWriteForTesting)
  , beforePreparedWorkStart(requestArg.beforeRollingPreparedValidationStartedForTesting)
  , progressiveCommitRowThreshold(
      requestArg.progressiveCommitRowThresholdOverrideForTesting > 0
        ? requestArg.progressiveCommitRowThresholdOverrideForTesting
        : 50'000)
  , progressiveCommitIntervalMs(
      requestArg.progressiveCommitIntervalMsOverrideForTesting > 0
        ? requestArg.progressiveCommitIntervalMsOverrideForTesting
        : 30'000)
  , journalLeaseToken(QUuid::createUuid().toRfc4122())
  , eligibilitySpool(
      requestArg.maxEligibilitySpoolSegmentBytesOverrideForTesting,
      requestArg.schedulingMode == dedup::ScanSchedulingMode::Cleanup,
      requestArg.maxEligibilitySpoolTotalBytesOverrideForTesting,
      requestArg.observeEligibilitySpoolFlushForTesting)
  , physicalIdentitySet(
      requestArg.maxPhysicalIdentityEntriesOverrideForTesting > 0
        ? requestArg.maxPhysicalIdentityEntriesOverrideForTesting
        : std::numeric_limits<qint64>::max(),
      requestArg.afterPrivateSpoolNamespaceLeaseForTesting,
      requestArg.beforePrivateSqliteOpenForTesting)
{
  result.operationId = request.context.operationId;
  result.dataEpoch = request.context.dataEpoch;
  if (operationResources != nullptr && operationResources->schedulerTaskGroupId == 0)
  {
    operationResources->schedulerTaskGroupId = allocateScanTaskGroupId();
  }
  schedulerTaskGroupId =
    operationResources != nullptr ? operationResources->schedulerTaskGroupId : 0;
  preparedWorkGate =
    preparedRollingPass && operationResources != nullptr
      ? operationResources->rollingCommitGate
      : nullptr;
  rollingTerminalFinalizationPass =
    operationResources != nullptr
    && std::exchange(operationResources->rollingTerminalFinalizationPending, false);
  result.activeDirectoryIssuesAuthoritative = !preparedRollingPass;
  result.rollingCommitMetricsAuthoritative = !preparedRollingPass;
}

PipelineSlotRunner::~PipelineSlotRunner() = default;

DurableDiscoveryContinuation& PipelineSlotRunner::currentDiscoveryContinuation() noexcept
{
  return durableDiscoveryContinuationOwner != nullptr
           ? *durableDiscoveryContinuationOwner
           : *localDurableDiscoveryProducer->continuationOwner();
}

ScanResult PipelineSlotRunner::run()
{
  {
    [[maybe_unused]] const auto planTelemetryGuard = qScopeGuard([this]() noexcept {
      normalizePlanTelemetryOnExit();
    });
    executePhases();
  }
  if (alternateReturnResult.has_value())
  {
    return std::move(*alternateReturnResult);
  }
  return std::move(result);
}

void PipelineSlotRunner::executePhases()
{
  if (auto early = prepareRollingAndAuthorization())
  {
    if (!alternateReturnResult.has_value())
    {
      result = std::move(*early);
    }
    return;
  }
  if (auto early = openDatabaseAndScheduler())
  {
    result = std::move(*early);
    return;
  }
  if (auto early = bootstrapJournalAndSession())
  {
    result = std::move(*early);
    return;
  }
  [[maybe_unused]] const auto durableLeaseReturnGuard = qScopeGuard([this]() {
    onDurableLeaseReturnExit();
  });
  [[maybe_unused]] const auto journalContinuationStateGuard = qScopeGuard([this]() {
    onJournalContinuationStateExit();
  });
  if (auto early = prepareJournalAndFallbackRoutes())
  {
    result = std::move(*early);
    return;
  }
  if (auto early = startScanRunAndStageContext())
  {
    result = std::move(*early);
    return;
  }
  [[maybe_unused]] const auto uniqueSlotGuard = qScopeGuard([this]() {
    onUniqueSlotExit();
  });
  [[maybe_unused]] const auto journalLeaseReturnGuard = qScopeGuard([this]() noexcept {
    onJournalLeaseReturnExit();
  });
  [[maybe_unused]] const auto preparedLeaseRecoveryGuard = qScopeGuard([this]() {
    onPreparedLeaseRecoveryExit();
  });
  [[maybe_unused]] const auto cacheValidationLeaseReturnGuard = qScopeGuard([this]() {
    onCacheValidationLeaseReturnExit();
  });
  if (auto early = initializePipelineWorkersAndJournalIntake())
  {
    result = std::move(*early);
    return;
  }
  if (auto early = admitRollingSlotResources())
  {
    result = std::move(*early);
    return;
  }
  if (auto early = configureDiscoveryProducer())
  {
    result = std::move(*early);
    return;
  }
  [[maybe_unused]] const auto discoveryWaitHookGuard = qScopeGuard([this]() {
    advanceDiscoveryWhileWaiting = {};
    servicePreparedDiscoveryWhileWaiting = {};
  });
  if (auto early = intakeDiscoveryAndLeaseBatch())
  {
    result = std::move(*early);
    return;
  }
  [[maybe_unused]] const auto schedulerRunGuard = qScopeGuard([this]() {
    onSchedulerRunExit();
  });
  if (auto early = openSpoolsAndIndexes())
  {
    result = std::move(*early);
    return;
  }
  [[maybe_unused]] const auto scopeJoinGuard = qScopeGuard([this]() {
    onScopeJoinExit();
  });
  if (auto early = drainLegacyDiscoveryQueueAndBarrier())
  {
    result = std::move(*early);
    return;
  }
  if (auto early = runReplayAndValidationLoop())
  {
    result = std::move(*early);
    return;
  }
  if (auto early = settlePostReplayCommitsAndDeferrals())
  {
    if (!alternateReturnResult.has_value())
    {
      result = std::move(*early);
    }
    return;
  }
  result = finalizeAndPublishSlot();
}

void PipelineSlotRunner::normalizePlanTelemetryOnExit() noexcept
{
  normalizeScanPlanTelemetry(
    planProcessedWithBaseline(
      result.processed, result.processedBaseline, result.processedBaselineKnown),
    result.discoveredCandidates,
    result.plannedTotal,
    result.remainingKnown,
    result.plannedTotalFinal,
    result.candidatePlanCountSessionWide, result.uniqueChecked);
}

void PipelineSlotRunner::onDurableLeaseReturnExit()
{
  if (durableLeaseReturnGuardDismissed)
  {
    return;
  }
  // A Prepared successor shares the discovery session with its Head, but
  // never owns directory leases.  Its local timeout/cancellation result
  // can carry a non-none termination reason; recovering the whole session
  // here would nevertheless reset a live Head directory lease to Pending
  // while its bounded enumeration append is still queued.  The Prepared
  // path returns its explicitly leased file ids through its own bounded
  // cancellation/retirement path, whereas only the foreground Head may
  // perform session-wide directory lease recovery.
  // A successful pass that has drained its directory completion boundary
  // must leave the durable frontier untouched. Returning all leases just
  // because this local pass no longer has an in-memory continuation
  // reopens the directory that was already published and causes the next
  // pass to validate the same candidates a second time. Lease recovery
  // is only needed for an abnormal exit; normal non-terminal passes keep
  // their durable state for the next bounded take.
  if (!preparedRollingPass
      && (durableLeaseRecoveryRequested || result.cancelled || !result.errorMessage.isEmpty()
          || result.terminationReason != dedup::ScanTerminationReason::None))
  {
    if (preparedWorkOutstanding())
    {
      // Head cannot reset the shared discovery session while Prepared (or
      // its exact recovery proof) is still outstanding. Operation
      // retirement performs this recovery after all Prepared futures and
      // stage cleanup have settled.
      if (operationResources != nullptr)
      {
        operationResources->deferredDurableLeaseRecoverySessionId =
          durableSession.sessionId;
      }
    }
    else
    {
      static_cast<void>(returnDurableLeases());
    }
  }
}

void PipelineSlotRunner::onJournalContinuationStateExit()
{
  if (operationResources != nullptr)
  {
    operationResources->journalBaselines = journalBaselines;
    operationResources->localizedJournalFallbackVolumeKeys =
      localizedJournalFallbackVolumeKeys;
    // A brand-new baseline has no installed checkpoint yet.  That expected
    // miss is used locally to enter traversal, but it must not become a
    // sticky operation-lifetime journal fallback.  The next continuation
    // refreshes the session after the baseline transaction has installed
    // J0 and can then perform the required fenced reconciliation.  Probe
    // failures recorded before the session was opened are already present
    // in OperationResources and remain intact.
    if (!durableSession.created)
    {
      operationResources->journalFallbackVolumeKeys = journalFallbackVolumeKeys;
      operationResources->journalFallbackReasons = journalFallbackReasons;
      // `journalFastPathAvailable` is also cleared transiently while a
      // relevant journal page is being materialized through the normal
      // candidate pipeline.  Do not make that per-page routing choice
      // sticky: once the page commits, the next continuation must be able
      // to read the following page (or prove the final fence).  Only a
      // durable per-volume fallback disables the fast path across takes.
      operationResources->journalFastPathAvailable = journalFallbackVolumeKeys.isEmpty();
    }
  }
}

void PipelineSlotRunner::onUniqueSlotExit()
{
  const auto summary = operationResources ? operationResources->durableBreakdown : nullptr;
  if (summary && uniqueSlot)
  {
    summary->abandonUniqueSlot(*uniqueSlot);
  }
}

void PipelineSlotRunner::onJournalLeaseReturnExit() noexcept
{
  if (journalLeaseIds.isEmpty())
  {
    return;
  }
  QString lastFailure;
  for (int attempt = 1; attempt <= 2; ++attempt)
  {
    try
    {
      lastFailure = writeCoordinator->submitCancellable(
        [sessionId = durableSession.sessionId, generation = journalLeaseIdentity.generation,
         leaseRunId = journalLeaseRunId, token = journalLeaseToken,
         ids = journalLeaseIds, beforeCleanup = request.beforeReturnJournalPageLeasesForTesting,
         attempt](QSqlDatabase& database) {
          if (beforeCleanup)
          {
            beforeCleanup(attempt);
          }
          QString failure;
          // The exact recovery marker stays attached throughout discard
          // and lease return. Each discard transaction is bounded; retry
          // is idempotent even after an earlier prefix has been removed.
          StagedRunCleanupBatchState cleanup;
          do
          {
            cleanup = deleteStagedRunBatch(database, leaseRunId, 256);
          } while (cleanup == StagedRunCleanupBatchState::More);
          if (cleanup == StagedRunCleanupBatchState::Error)
          {
            return QStringLiteral("The uncommitted journal page could not be discarded safely.");
          }
          const auto returned = dedup::DurableScanState::returnJournalCandidates(
            database, sessionId, generation, leaseRunId, token, ids, &failure);
          if (!returned && failure.isEmpty())
          {
            failure = QStringLiteral("The journal page lease could not be returned.");
          }
          if (returned && failure.isEmpty()
              && !dedup::DurableScanState::clearJournalStageRunMarker(
                database, leaseRunId, sessionId, generation, leaseRunId, token, &failure))
          {
            if (failure.isEmpty())
            {
              failure = QStringLiteral("The discarded journal page owner could not be cleared.");
            }
          }
          return failure;
        }, std::stop_token{},
        DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion).get();
    }
    catch (const std::exception& error)
    {
      lastFailure = QString::fromUtf8(error.what());
    }
    catch (...)
    {
      lastFailure = QStringLiteral("An unknown writer failure interrupted journal page recovery.");
    }
    if (lastFailure.isEmpty())
    {
      journalLeaseIds.clear();
      return;
    }
    qCWarning(dedup::diagnostics::scan).noquote()
      << QStringLiteral("journal_page_cleanup_failed run=%1 attempt=%2 detail=%3")
           .arg(journalLeaseRunId).arg(attempt).arg(lastFailure);
  }
  durableLeaseRecoveryRequested = true;
  // The wrapper owns this error beyond result movement and scope-guard
  // destruction. A persistent writer failure must not look like a clean
  // cancellation. Startup/next-scan recovery still owns the retained marker.
  journalCleanupError = QStringLiteral(
    "Journal page recovery could not finish; retry the scan to recover its saved boundary. %1")
    .arg(lastFailure);
}

void PipelineSlotRunner::onPreparedLeaseRecoveryExit()
{
  if (!preparedRollingPass || operationResources == nullptr
      || !operationResources->preparedLeaseRecovery)
  {
    return;
  }
  // Normal deferred-success returns intentionally retain no recoverable
  // prefix. Only a cancellation/error/termination or stack unwinding may
  // publish the exact lease proof; otherwise a successful hand-off could
  // accidentally return IDs that the next Head still owns.
  const bool abnormal = durableLeaseRecoveryRequested || result.cancelled
    || !result.errorMessage.isEmpty()
    || result.terminationReason != dedup::ScanTerminationReason::None
    // Control may change while a progress publisher is draining. A moved
    // or already-sealed result can still look successful at scope exit;
    // the live cancellation/authorization boundary owns the lease return.
    || sharedCancellationRequested() || preparedAbortRequested()
    || !authorizationEpochMatches()
    || std::uncaught_exceptions() > 0;
  if (!abnormal || preparedLeaseRecoveryIds.isEmpty())
  {
    return;
  }
  operationResources->preparedLeaseRecovery->capture(
    durableSession.sessionId, exactPreparedRunId, std::move(preparedLeaseRecoveryIds));
  preparedLeaseRecoveryIds.clear();
}

void PipelineSlotRunner::onCacheValidationLeaseReturnExit()
{
  if (!cacheValidationRequeueLeasedKeys.isEmpty())
  {
    static_cast<void>(returnCurrentTakeCacheValidationLeases());
  }
}

void PipelineSlotRunner::onSchedulerRunExit()
{
  using namespace std::chrono_literals;
  if (workScheduler->waitForIdle(schedulerTaskGroupId, 0ms))
  {
    return;
  }
  // A slot can leave a small amount of scheduler-local cleanup outstanding
  // after its durable result is already settled. Stopping and joining that
  // work must not convert the whole operation into a user cancellation.
  // Only explicit cancellation/error paths propagate an abort to ScanControl.
  stopScheduledWorkLocally();
  // Tasks below capture scan-stack references. A finite timeout here would
  // turn a slow cancellation into a use-after-free, so this is an explicit
  // lifetime join with no abandonment path.
  workScheduler->waitForIdle(schedulerTaskGroupId);
}

void PipelineSlotRunner::onScopeJoinExit()
{
  if (!scopeEnumerationJoined)
  {
    static_cast<void>(joinScopeEnumeration());
  }
}

RollingSlotCommitGate::FeederPhaseScope PipelineSlotRunner::preparedFeederPhaseScope(const RollingPreparedFeederPhase phase) noexcept
{
  return preparedWorkGate
    ? preparedWorkGate->scopedPreparedFeederPhase(phase)
    : RollingSlotCommitGate::FeederPhaseScope{};
}

bool PipelineSlotRunner::preparedAbortRequested()
{
  return
    operationResources != nullptr && operationResources->deferRollingTailCommit
    && operationResources->rollingCommitGate
    && operationResources->rollingCommitGate->abortPrepared.load(std::memory_order_acquire);
}

bool PipelineSlotRunner::sharedCancellationRequested()
{
  return scanControl != nullptr ? scanControl->cancellationRequested()
                                : request.context.cancellationRequested();
}

bool PipelineSlotRunner::cancellationRequested()
{
  const bool preparedAbort = preparedAbortRequested();
  const bool epochStale =
    authorizationSnapshot
    && (authorizationSnapshot->authorizationEpoch() != request.context.dataEpoch
        || (scanControl != nullptr
            && scanControl->authorizationEpoch() != request.context.dataEpoch));
  const bool sharedCancellation = sharedCancellationRequested();
  if (
    preparedAbort && !epochStale && !sharedCancellation
    && result.terminationReason == dedup::ScanTerminationReason::None)
  {
    // This is a local successor-slot return, not a user-visible operation
    // cancellation.  Keep the typed reason on the helper result while the
    // foreground Head continues to own the shared ScanControl.
    result.terminationReason = dedup::ScanTerminationReason::PreparedSlotTimeout;
  }
  return preparedAbort || epochStale || sharedCancellation;
}

bool PipelineSlotRunner::waitForResumeAtPassBoundary()
{
  if (scanControl == nullptr)
  {
    return true;
  }
  bool pauseAcknowledged = false;
  while (scanControl->pauseRequested.load(std::memory_order_acquire))
  {
    if (cancellationRequested())
    {
      return false;
    }
    if (!pauseAcknowledged && operationResources != nullptr
        && operationResources->preparedProgressPublicationFence)
    {
      // The outer coordinator normally reaches the same fence between
      // bounded takes.  Prepared/foreground pass entry can observe a pause
      // first, however, so acknowledge it here as well before waiting.
      operationResources->preparedProgressPublicationFence->acknowledgePause();
      pauseAcknowledged = true;
      if (cancellationRequested())
      {
        return false;
      }
    }
    QMutexLocker locker(&scanControl->pauseMutex);
    if (!scanControl->pauseRequested.load(std::memory_order_acquire))
    {
      break;
    }
    scanControl->pauseCondition.wait(&scanControl->pauseMutex, 250);
  }
  if (pauseAcknowledged && !scanControl->cancellationRequested()
      && operationResources != nullptr
      && operationResources->preparedProgressPublicationFence)
  {
    operationResources->preparedProgressPublicationFence->resume();
  }
  return !cancellationRequested();
}

bool PipelineSlotRunner::handleReservationCanFit(const qsizetype requested, const qsizetype pinned)
{
  const dedup::OperationHandleBudget::Telemetry telemetry = operationHandleBudget->telemetry();
  const qsizetype retained = authorizationSnapshot->retainedHandleReservation();
  return requested > 0 && pinned >= 0 && retained <= telemetry.limit
         && pinned <= telemetry.limit - retained
         && requested <= telemetry.limit - retained - pinned;
}

bool PipelineSlotRunner::authorizationEpochMatches() noexcept
{
  return authorizationSnapshot
         && authorizationSnapshot->authorizationEpoch() == request.context.dataEpoch
         && (scanControl == nullptr || scanControl->authorizationEpoch() == request.context.dataEpoch);
}

bool PipelineSlotRunner::authorizationLocatorsMatch(const QStringView phase, const QSet<int>* completedIncludedScopes)
{
  const std::vector<dedup::AuthorizedScope>& authorizedScopes =
    authorizationSnapshot->authorizedScopes();
  lastScopeRevalidationCompletion = dedup::BoundedScopeRevalidationCompletion::Matches;
  lastScopeRevalidationFailureDetails.clear();
  if (cancellationRequested() || !authorizationEpochMatches())
  {
    return false;
  }
  for (qsizetype index = 0; index < static_cast<qsizetype>(authorizedScopes.size()); ++index)
  {
    if (
      completedIncludedScopes != nullptr && index < scanScopes.size()
      && !completedIncludedScopes->contains(static_cast<int>(index)))
    {
      continue;
    }
    if (cancellationRequested() || !authorizationEpochMatches())
    {
      return false;
    }
    if (request.beforeScopeLocatorRevalidationForTesting)
    {
      request.beforeScopeLocatorRevalidationForTesting(index);
    }
    if (cancellationRequested() || !authorizationEpochMatches())
    {
      return false;
    }
    dedup::ScopeAuthorizationOptions revalidationOptions;
    revalidationOptions.stopToken = scanStopToken;
    revalidationOptions.cancellationToken =
      scanControl == nullptr ? request.context.cancellationToken : nullptr;
    const dedup::BoundedScopeRevalidationResult revalidation =
      revalidateScanScope(std::move(revalidationOptions), authorizationSnapshot, index, phase);
    lastScopeRevalidationCompletion = revalidation.completion;
    if (!revalidation.matches())
    {
      if (!revalidation.cancelled())
      {
        lastScopeRevalidationFailureDetails =
          scopeRevalidationFailureDetails(authorizedScopes.at(index), revalidation);
      }
      return false;
    }
    if (cancellationRequested() || !authorizationEpochMatches())
    {
      return false;
    }
  }
  return !cancellationRequested() && authorizationEpochMatches();
}

const dedup::WorkScheduler::TelemetrySnapshot& PipelineSlotRunner::currentSchedulerProgressTelemetry()
{
  if (!schedulerProgressTelemetry.has_value()
      || !schedulerProgressTelemetryTimer.isValid()
      || schedulerProgressTelemetryTimer.elapsed() >= 1'000)
  {
    schedulerProgressTelemetry = workScheduler->telemetrySnapshot();
    schedulerProgressTelemetryTimer.restart();
  }
  return *schedulerProgressTelemetry;
}

void PipelineSlotRunner::accumulateDatabaseWait(const qint64 elapsedMs)
{
  if (elapsedMs <= 0)
  {
    return;
  }
  result.databaseWaitMs =
    elapsedMs > std::numeric_limits<qint64>::max() - result.databaseWaitMs
      ? std::numeric_limits<qint64>::max()
      : result.databaseWaitMs + elapsedMs;
}

void PipelineSlotRunner::logScanStage(const char* stage)
{
  const ParentDirectoryProofCache::Snapshot proofCache = parentProofCache->snapshot();
  qCInfo(dedup::diagnostics::scan).noquote()
         << QStringLiteral(
              "{\"elapsed_ns\":%1,\"event\":\"scan_stage\",\"processed\":%2,"
              "\"stage\":\"%3\",\"total\":%4,"
              "\"scheduler_queue_ms\":%5,\"scheduler_queue_samples\":%6,"
              "\"scheduler_queue_max_ms\":%7,"
              "\"root_proof_ms\":%8,\"root_proof_samples\":%9,"
              "\"root_proof_max_ms\":%10,"
              "\"authorized_open_ms\":%11,\"authorized_open_samples\":%12,"
              "\"authorized_open_max_ms\":%13,"
              "\"identity_revalidation_ms\":%14,"
              "\"identity_revalidation_samples\":%15,"
              "\"identity_revalidation_max_ms\":%16,"
              "\"cache_lookup_ms\":%17,\"cache_lookup_samples\":%18,"
              "\"cache_lookup_max_ms\":%19,"
              "\"parent_proof_hits\":%20,\"parent_proof_misses\":%21,"
              "\"parent_proof_evictions\":%22,\"parent_proof_fallbacks\":%23,"
              "\"parent_proof_entries\":%24,\"parent_proof_handles\":%25,"
              "\"slot_sequence\":%26,\"prepared_slot\":%27}")
          .arg(scanElapsedTimer.nsecsElapsed())
          .arg(result.processed)
          .arg(QString::fromLatin1(stage))
          .arg(result.total)
          .arg(validationStageMetrics->schedulerQueueWait.totalMs.load(std::memory_order_relaxed))
          .arg(validationStageMetrics->schedulerQueueWait.samples.load(std::memory_order_relaxed))
          .arg(validationStageMetrics->schedulerQueueWait.maximumMs.load(std::memory_order_relaxed))
          .arg(validationStageMetrics->rootProof.totalMs.load(std::memory_order_relaxed))
          .arg(validationStageMetrics->rootProof.samples.load(std::memory_order_relaxed))
          .arg(validationStageMetrics->rootProof.maximumMs.load(std::memory_order_relaxed))
          .arg(validationStageMetrics->authorizedOpen.totalMs.load(std::memory_order_relaxed))
          .arg(validationStageMetrics->authorizedOpen.samples.load(std::memory_order_relaxed))
          .arg(validationStageMetrics->authorizedOpen.maximumMs.load(std::memory_order_relaxed))
          .arg(validationStageMetrics->identityRevalidation.totalMs.load(std::memory_order_relaxed))
          .arg(validationStageMetrics->identityRevalidation.samples.load(std::memory_order_relaxed))
          .arg(validationStageMetrics->identityRevalidation.maximumMs.load(std::memory_order_relaxed))
          .arg(validationStageMetrics->cacheLookup.totalMs.load(std::memory_order_relaxed))
          .arg(validationStageMetrics->cacheLookup.samples.load(std::memory_order_relaxed))
          .arg(validationStageMetrics->cacheLookup.maximumMs.load(std::memory_order_relaxed))
          .arg(proofCache.hits)
          .arg(proofCache.misses)
          .arg(proofCache.evictions)
          .arg(proofCache.fallbacks)
          .arg(proofCache.entries)
          .arg(proofCache.retainedHandles)
          .arg(operationResources != nullptr ? operationResources->rollingHeadSlotSequence : 0)
          .arg(preparedRollingPass ? 1 : 0);
}

void PipelineSlotRunner::emitProgress(const QString& stage, int processed, int total)
{
  if (!progressCallback)
  {
    const qint64 exactCandidateCount =
      durableCandidateExactCountForProgress.load(std::memory_order_acquire);
    const bool exactPlan = candidatePlanClosed && exactCandidateCount >= 0;
    const qint64 lowerBound = std::max<qint64>({
      qint64{0},
      knownCandidatesForProgress.load(std::memory_order_acquire),
      durableCandidateCountForProgress.load(std::memory_order_acquire),
      static_cast<qint64>(processed)});
    result.discoveredCandidates = qMax(result.discoveredCandidates, lowerBound);
    result.plannedTotal = exactPlan
                            ? exactCandidateCount
                            : qMax(result.plannedTotal, lowerBound);
    result.candidatePlanCountSessionWide =
      result.candidatePlanCountSessionWide
      || durableCandidateCountKnown.load(std::memory_order_acquire);
    result.plannedTotalFinal =
      result.plannedTotalFinal
      || (candidatePlanClosed && !result.cancelled && result.errorMessage.isEmpty()
          && !result.journalReconciliationMorePending);
    result.remainingKnown = qMax<qint64>(
      0, result.plannedTotal - static_cast<qint64>(processed));
    result.elapsedMs = qMax<qint64>(0, scanElapsedTimer.elapsed());
    return;
  }

  ScanProgress progress;
  // The operation wrapper owns the rolling window because this bounded slot
  // has local counters. It overwrites these fields with cumulative values
  // before delivering the packet to the controller.
  const RollingRateWindowSnapshot rate{};
  result.validationFilesPerSecond = rate.validationFilesPerSecond;
  result.hashMiBPerSecond = rate.hashMiBPerSecond;
  result.activeValidationWorkers = activeValidationWorkerCount.load(std::memory_order_relaxed);
  // Successor handoff can clear the slot-local volume rows while the shared
  // durable summary stays valid. Restore those rows before attaching this
  // emission's live scheduler measurements; the final sink overlay alone
  // would create rows too late and leave their worker telemetry unavailable.
  if (operationResources)
  {
    operationResources->durableBreakdown->overlay(result);
  }
  const dedup::WorkScheduler::TelemetrySnapshot& liveSchedulerTelemetry =
    currentSchedulerProgressTelemetry();
  qint64 aggregateReaderLimit = 0;
  std::uint64_t aggregateReadBytesPerSecond = 0;
  for (const dedup::WorkScheduler::DeviceTelemetry& device : liveSchedulerTelemetry.devices)
  {
    aggregateReaderLimit = qMin<qint64>(
      std::numeric_limits<int>::max(), aggregateReaderLimit + device.readerLimit);
    aggregateReadBytesPerSecond =
      device.recentReadBytesPerSecond
          > std::numeric_limits<std::uint64_t>::max() - aggregateReadBytesPerSecond
        ? std::numeric_limits<std::uint64_t>::max()
        : aggregateReadBytesPerSecond + device.recentReadBytesPerSecond;
  }
  result.contentReaderLimit = static_cast<int>(aggregateReaderLimit);
  result.deviceReadMiBPerSecond =
    static_cast<double>(aggregateReadBytesPerSecond) / (1024.0 * 1024.0);
  // Durable progress snapshots are intentionally rate-limited, but scheduler
  // telemetry is cheap and must remain live.  Refresh the per-volume fields
  // on every emitted packet so a pathological device becomes visible before
  // the current bounded database batch reaches finalization.
  QHash<qsizetype, dedup::WorkScheduler::DeviceTelemetry> schedulerBySlot;
  for (const dedup::WorkScheduler::DeviceTelemetry& device : liveSchedulerTelemetry.devices)
  {
    schedulerBySlot.insert(device.slot, device);
  }
  QHash<QByteArray, dedup::WorkScheduler::DeviceTelemetry> schedulerByVolume;
  if (authorizationSnapshot)
  {
    const std::vector<dedup::AuthorizedScope>& authorizedScopes =
      authorizationSnapshot->authorizedScopes();
    for (qsizetype scopeIndex = 0;
         scopeIndex < static_cast<qsizetype>(authorizedScopes.size());
         ++scopeIndex)
    {
      const auto telemetry = schedulerBySlot.constFind(
        scanVolumePlan.deviceSlotForScope(scopeIndex));
      if (telemetry == schedulerBySlot.cend())
      {
        continue;
      }
      schedulerByVolume.insert(
        dedup::volumeSerialBytes(authorizedScopes.at(scopeIndex).identity().volumeSerial),
        *telemetry);
    }
  }
  for (ScanVolumeProgress& volume : result.volumeProgress)
  {
    const auto telemetry = schedulerByVolume.constFind(volume.volumeKey);
    if (telemetry == schedulerByVolume.cend())
    {
      // A volume can disappear from a live scheduler snapshot when its
      // queue drains or the scheduler is being retired. Do not leave
      // active/trial values from the previous packet looking current; the
      // details view will report the telemetry as unavailable instead.
      volume.metadataValidationTelemetryAvailable = false;
      volume.metadataValidationLimit = 0;
      volume.metadataValidationBestLimit = 0;
      volume.activeMetadataValidations = 0;
      volume.queuedValidations = 0;
      volume.metadataValidationTrialActive = false;
      volume.metadataPathological = false;
      volume.metadataValidationDecisionReason.clear();
      volume.schedulerDeviceSlot = -1;
      continue;
    }
    volume.metadataValidationTelemetryAvailable = true;
    volume.schedulerDeviceSlot = telemetry->slot;
    volume.metadataP95Ms = qMax<qint64>(
      volume.metadataP95Ms,
      static_cast<qint64>(qMin<std::uint64_t>(
        telemetry->metadataValidationP95Nanoseconds / 1'000'000ULL,
        static_cast<std::uint64_t>(std::numeric_limits<qint64>::max()))));
    volume.metadataThroughputPerSecond =
      static_cast<double>(telemetry->metadataValidationThroughputPerSecond);
    volume.metadataValidationLimit = static_cast<int>(qMin<std::uint32_t>(
      telemetry->metadataValidationLimit,
      static_cast<std::uint32_t>(std::numeric_limits<int>::max())));
    volume.metadataValidationBestLimit = static_cast<int>(qMin<std::uint32_t>(
      telemetry->metadataValidationBestLimit,
      static_cast<std::uint32_t>(std::numeric_limits<int>::max())));
    volume.activeMetadataValidations = static_cast<int>(qMin<std::uint32_t>(
      telemetry->activeMetadataValidations,
      static_cast<std::uint32_t>(std::numeric_limits<int>::max())));
    volume.queuedValidations = static_cast<int>(qMin<std::uint64_t>(
      telemetry->queuedMetadataValidations,
      static_cast<std::uint64_t>(std::numeric_limits<int>::max())));
    volume.metadataValidationTrialActive = telemetry->metadataValidationTrialActive;
    volume.metadataPathological = telemetry->metadataValidationPathological;
    volume.metadataValidationDecisionReason = telemetry->metadataValidationDecisionReason;
  }
  progress.stage = stage;
  progress.processed = processed;
  progress.total = total;
  progress.processedBaseline = result.processedBaseline;
  progress.processedBaselineKnown = result.processedBaselineKnown;
  const qint64 durableDiscovered = qMax<qint64>(
    0, durableCandidateCountForProgress.load(std::memory_order_acquire));
  const qint64 exactCandidateCount =
    durableCandidateExactCountForProgress.load(std::memory_order_acquire);
  const bool exactPlan = candidatePlanClosed && exactCandidateCount >= 0;
  const qint64 lowerBound = std::max<qint64>({
    durableDiscovered,
    qMax<qint64>(0, knownCandidatesForProgress.load(std::memory_order_acquire)),
    static_cast<qint64>(processed)});
  progress.discoveredCandidates = lowerBound;
  progress.plannedTotal = exactPlan ? exactCandidateCount : lowerBound;
  progress.candidatePlanCountSessionWide =
    durableCandidateCountKnown.load(std::memory_order_acquire);
  progress.candidatePlanGeneration = result.candidatePlanGeneration;
  progress.candidatePlanInvalidated = std::exchange(
    candidatePlanInvalidationNotificationPending, false);
  progress.plannedTotalFinal = candidatePlanClosed && !result.cancelled
                               && result.errorMessage.isEmpty()
                               && !result.journalReconciliationMorePending;
  normalizeScanPlanTelemetry(
    planProcessedWithBaseline(
      processed, result.processedBaseline, result.processedBaselineKnown),
    progress.discoveredCandidates,
    progress.plannedTotal,
    progress.remainingKnown,
    progress.plannedTotalFinal,
    progress.candidatePlanCountSessionWide, progress.uniqueChecked);
  progress.elapsedMs = qMax<qint64>(0, scanElapsedTimer.elapsed());
  result.discoveredCandidates = qMax(result.discoveredCandidates, progress.discoveredCandidates);
  result.plannedTotal = progress.plannedTotalFinal
                          ? progress.plannedTotal
                          : qMax(result.plannedTotal, progress.plannedTotal);
  result.candidatePlanCountSessionWide =
    result.candidatePlanCountSessionWide || progress.candidatePlanCountSessionWide;
  result.plannedTotalFinal = result.plannedTotalFinal || progress.plannedTotalFinal;
  result.remainingKnown = progress.remainingKnown;
  normalizeScanPlanTelemetry(
    planProcessedWithBaseline(
      processed, result.processedBaseline, result.processedBaselineKnown),
    result.discoveredCandidates,
    result.plannedTotal,
    result.remainingKnown,
    result.plannedTotalFinal,
    result.candidatePlanCountSessionWide, result.uniqueChecked);
  result.elapsedMs = qMax(result.elapsedMs, progress.elapsedMs);
  progress.skippedCloudFiles = result.skippedCloudFiles;
  progress.skippedUnreadableFiles = result.skippedUnreadableFiles;
  progress.skippedDirectories = result.skippedDirectories;
  progress.skippedInvalidEntries = result.skippedInvalidEntries;
  progress.phase = result.phase;
  progress.kind = result.kind;
  progress.baselineCoverageComplete = result.baselineCoverageComplete;
  progress.directoriesCompleted = result.directoriesCompleted;
  progress.directoriesPending = result.directoriesPending;
  progress.directoriesSnapshotAuthoritative = result.directoriesSnapshotAuthoritative;
  progress.durableBreakdownRevision = result.durableBreakdownRevision;
  progress.uniqueChecked = result.uniqueChecked;
  progress.currentDirectory = currentDirectoryProgress;
  progress.currentDirectoryEntriesProcessed = currentDirectoryEntriesProcessed;
  progress.currentDirectoryFilesDiscovered = currentDirectoryFilesDiscovered;
  progress.changedFilesProcessed = result.changedFilesProcessed;
  progress.changedFilesPending = result.changedFilesPending;
   progress.activeDirectoryIssues = result.activeDirectoryIssues;
   progress.activeDirectoryIssuesAuthoritative = result.activeDirectoryIssuesAuthoritative;
  progress.validatedCandidates = result.validatedCandidates;
  progress.reusedHashes = result.reusedHashes;
  progress.contentHashedFiles = result.contentHashedFiles;
  progress.contentHashedBytes = result.contentHashedBytes;
  progress.validationFilesPerSecond = result.validationFilesPerSecond;
  progress.hashMiBPerSecond = result.hashMiBPerSecond;
  progress.activeValidationWorkers = result.activeValidationWorkers;
  progress.contentReaderLimit = result.contentReaderLimit;
  progress.databaseWaitMs = result.databaseWaitMs;
  progress.stageRowsPending = result.stageRowsPending;
  progress.stageRowsCommitted = result.stageRowsCommitted;
  progress.deviceReadMiBPerSecond = result.deviceReadMiBPerSecond;
  if (operationResources != nullptr)
  {
    progress.rollingHeadSlotSequence = operationResources->rollingHeadSlotSequence;
    progress.rollingPreparedSlotSequence = operationResources->rollingPreparedSlotSequence;
    progress.rollingHeadSlotState = operationResources->rollingHeadSlotState;
    progress.rollingPreparedSlotState = operationResources->rollingPreparedSlotState;
    progress.rollingActiveCandidates = operationResources->rollingActiveCandidates;
    progress.rollingPreparedCandidates = operationResources->rollingPreparedCandidates;
    progress.rollingSealedCandidates = operationResources->rollingSealedCandidates;
    progress.rollingValidatedUncommitted = operationResources->rollingValidatedUncommitted;
    progress.rollingWriterQueueDelayMs = operationResources->rollingWriterQueueDelayMs;
    progress.rollingStageWriteDurationMs = operationResources->rollingStageWriteDurationMs;
    progress.rollingCommitDurationMs = operationResources->rollingCommitDurationMs;
    progress.rollingCommitOverlapMs = operationResources->rollingCommitOverlapMs;
    progress.rollingCommitMetricsAuthoritative = !preparedRollingPass;
    progress.rollingCommitMetricsValid = operationResources->rollingCommitMetricsValid;
    progress.rollingLastCompletedHeadSlotSequence =
      operationResources->rollingLastCompletedHeadSlotSequence;
    progress.rollingValidatorIdleMs = operationResources->rollingValidatorIdleMs;
    progress.rollingAdaptiveTargetCandidates = operationResources->rollingAdaptiveTargetCandidates;
    progress.rollingHeadReservedCandidates = operationResources->rollingHeadReservedCandidates;
    progress.rollingPreparedReservedCandidates =
      operationResources->rollingPreparedReservedCandidates;
    progress.rollingCommittedFilesPerSecond =
      operationResources->rollingCommittedFilesPerSecond;
    progress.rollingPredictedWalBytes = operationResources->rollingPredictedWalBytes;
    progress.rollingPredictedCandidateMemoryBytes =
      operationResources->rollingPredictedCandidateMemoryBytes;
    progress.rollingAdaptiveDecisionReason = operationResources->rollingAdaptiveDecisionReason;
  }
  else
  {
    progress.rollingHeadSlotSequence = result.rollingHeadSlotSequence;
    progress.rollingPreparedSlotSequence = result.rollingPreparedSlotSequence;
    progress.rollingHeadSlotState = result.rollingHeadSlotState;
    progress.rollingPreparedSlotState = result.rollingPreparedSlotState;
    progress.rollingActiveCandidates = result.rollingActiveCandidates;
    progress.rollingPreparedCandidates = result.rollingPreparedCandidates;
    progress.rollingSealedCandidates = result.rollingSealedCandidates;
    progress.rollingValidatedUncommitted = result.rollingValidatedUncommitted;
    progress.rollingWriterQueueDelayMs = result.rollingWriterQueueDelayMs;
    progress.rollingStageWriteDurationMs = result.rollingStageWriteDurationMs;
    progress.rollingCommitDurationMs = result.rollingCommitDurationMs;
    progress.rollingCommitOverlapMs = result.rollingCommitOverlapMs;
    progress.rollingCommitMetricsAuthoritative = result.rollingCommitMetricsAuthoritative;
    progress.rollingCommitMetricsValid = result.rollingCommitMetricsValid;
    progress.rollingLastCompletedHeadSlotSequence =
      result.rollingLastCompletedHeadSlotSequence;
    progress.rollingValidatorIdleMs = result.rollingValidatorIdleMs;
    progress.rollingAdaptiveTargetCandidates = result.rollingAdaptiveTargetCandidates;
    progress.rollingHeadReservedCandidates = result.rollingHeadReservedCandidates;
    progress.rollingPreparedReservedCandidates = result.rollingPreparedReservedCandidates;
    progress.rollingCommittedFilesPerSecond = result.rollingCommittedFilesPerSecond;
    progress.rollingPredictedWalBytes = result.rollingPredictedWalBytes;
    progress.rollingPredictedCandidateMemoryBytes =
      result.rollingPredictedCandidateMemoryBytes;
    progress.rollingAdaptiveDecisionReason = result.rollingAdaptiveDecisionReason;
  }
  progress.rollingHeadSlotStateCode = rollingSlotStateCode(progress.rollingHeadSlotState);
  progress.rollingPreparedSlotStateCode = rollingSlotStateCode(progress.rollingPreparedSlotState);
  if (cancellationRequested() || result.phase == dedup::ScanPhase::Cancelling)
  {
    progress.waitReason = dedup::ScanWaitReason::CancellationPersistence;
    progress.cancellationStep =
      result.cancellationStep != dedup::ScanCancellationStep::None
        ? result.cancellationStep
        : dedup::ScanCancellationStep::SavingHead;
    progress.waitDetail = result.waitDetail.isEmpty() ? stage : result.waitDetail;
  }
  else if (rollingReaderBarrierWaitReason != dedup::ScanWaitReason::None)
  {
    progress.waitReason = rollingReaderBarrierWaitReason;
    progress.waitDetail = rollingReaderBarrierWaitDetail.isEmpty()
                            ? QStringLiteral("Waiting for the database reader barrier.")
                            : rollingReaderBarrierWaitDetail;
  }
  else if (progress.rollingHeadSlotStateCode == dedup::RollingSlotState::Committing)
  {
    progress.waitReason = dedup::ScanWaitReason::DatabaseCommit;
    progress.waitDetail = QStringLiteral("Saving the sealed Head slot.");
  }
  else if (progress.rollingWriterQueueDelayMs > 0)
  {
    progress.waitReason = dedup::ScanWaitReason::WriterBackpressure;
    progress.waitDetail = QStringLiteral("Waiting for the bounded SQLite writer queue.");
  }
  else if (metadataCreditWaitReason != dedup::ScanWaitReason::None)
  {
    progress.waitReason = metadataCreditWaitReason;
    progress.waitDetail = metadataCreditWaitDetail.isEmpty()
                            ? QStringLiteral("Waiting for metadata validation capacity.")
                            : metadataCreditWaitDetail;
  }
  else if (
    stage.contains(QStringLiteral("native"), Qt::CaseInsensitive)
    || stage.contains(QStringLiteral("filesystem"), Qt::CaseInsensitive))
  {
    progress.waitReason = dedup::ScanWaitReason::NativeFilesystem;
    progress.waitDetail = stage;
  }
  else if (result.phase == dedup::ScanPhase::Finalizing)
  {
    progress.waitReason = dedup::ScanWaitReason::Finalization;
    progress.waitDetail = stage;
  }
  if (operationResources != nullptr && operationResources->rollingCoordinator)
  {
    progress.telemetryRevision =
      operationResources->rollingCoordinator->reserveTelemetryRevision();
  }
  result.rollingHeadSlotStateCode = progress.rollingHeadSlotStateCode;
  result.rollingPreparedSlotStateCode = progress.rollingPreparedSlotStateCode;
  result.waitReason = progress.waitReason;
  result.waitDetail = progress.waitDetail;
  result.cancellationStep = progress.cancellationStep;
  result.telemetryRevision = progress.telemetryRevision;
  progress.scopeProgress = result.scopeProgress;
  progress.volumeProgress = result.volumeProgress;
  progress.committedResultsAvailable = result.committedResultsAvailable;
  progress.committedResultsGeneration = result.committedResultsGeneration;
  // Prepared may finish and publish its durable prefix before Head reaches
  // this progress boundary.  Its commit state lives in the shared operation
  // coordinator, not in Head's local ScanResult.  Merge it here so the next
  // one-second/controller packet cannot report pre-commit state and defer
  // result visibility until terminal completion.
  if (operationResources != nullptr && operationResources->rollingCoordinator)
  {
    std::lock_guard lock(operationResources->rollingCoordinator->mutex);
    progress.committedResultsAvailable =
      progress.committedResultsAvailable
      || operationResources->rollingCoordinator->committedResultsAvailable;
    progress.committedResultsGeneration = qMax(
      progress.committedResultsGeneration,
      operationResources->rollingCoordinator->committedResultsGeneration);
  }
  progressCallback(progress);
}

bool PipelineSlotRunner::waitIfPaused(int processed, int total)
{
  if (scanControl == nullptr)
  {
    return true;
  }

  bool pauseAcknowledged = false;
  quint64 nativeAdmissionPauseToken = 0;
  const auto releaseNativeAdmissionPauseGate = [&]() noexcept {
    if (nativeAdmissionPauseToken != 0 && durableDiscoveryProducerOwner)
    {
      durableDiscoveryProducerOwner->releaseNativeAdmissionPause(
        nativeAdmissionPauseToken);
      nativeAdmissionPauseToken = 0;
    }
  };
  [[maybe_unused]] const auto nativeAdmissionPauseGateGuard =
    qScopeGuard(releaseNativeAdmissionPauseGate);
  while (scanControl->pauseRequested.load())
  {
    // A Prepared successor has its own cooperative abort boundary.  It may
    // observe the shared pause flag just as Head retires it for a local
    // readiness timeout; waiting only for the shared cancellation would
    // strand that future until the user resumes the foreground scan.
    if (scanControl->cancellationRequested() || preparedAbortRequested())
    {
      releaseNativeAdmissionPauseGate();
      return false;
    }

    // Do not expose the paused snapshot until the durable discovery
    // producer has stopped its service command and any native enumeration
    // future is at least ready to be reaped.  This is deliberately a
    // non-blocking boundary check: a filesystem provider that is slow or
    // uncooperative cannot pin the coordinator in a synchronous wait, but
    // it also cannot advance the walker after the user-visible pause is
    // acknowledged.
    if (durableDiscoveryProducerOwner)
    {
      if (nativeAdmissionPauseToken == 0)
      {
        nativeAdmissionPauseToken =
          durableDiscoveryProducerOwner->acquireNativeAdmissionPause();
      }
      if (!durableDiscoveryProducerOwner->pauseBoundaryQuiescent())
      {
        QMutexLocker locker(&scanControl->pauseMutex);
        if (scanControl->pauseRequested.load())
        {
          scanControl->pauseCondition.wait(&scanControl->pauseMutex, 25);
        }
        continue;
      }
    }

    if (!pauseAcknowledged && operationResources != nullptr
        && operationResources->preparedProgressPublicationFence)
    {
      // A validation pass can reach this gate before the outer durable
      // continuation does. Establish the same publication fence before a
      // direct paused packet is forwarded through the Prepared wrapper.
      operationResources->preparedProgressPublicationFence->acknowledgePause();
      pauseAcknowledged = true;
      if (scanControl->cancellationRequested() || preparedAbortRequested())
      {
        releaseNativeAdmissionPauseGate();
        return false;
      }
    }

    if (pauseStatusTimer.elapsed() >= 1200)
    {
      emitProgress(QStringLiteral("Paused. Resume to continue."), processed, total);
      pauseStatusTimer.restart();
    }

    QMutexLocker locker(&scanControl->pauseMutex);
    if (!scanControl->pauseRequested.load())
    {
      break;
    }
    scanControl->pauseCondition.wait(&scanControl->pauseMutex, 250);
  }

  releaseNativeAdmissionPauseGate();

  if (pauseAcknowledged && !scanControl->cancellationRequested()
      && !preparedAbortRequested() && operationResources != nullptr
      && operationResources->preparedProgressPublicationFence)
  {
    operationResources->preparedProgressPublicationFence->resume();
  }

  return !scanControl->cancellationRequested() && !preparedAbortRequested();
}

bool PipelineSlotRunner::waitIfPausedDuringDiscovery(const int processed, const int total)
{
  const bool wasPaused =
    scanControl != nullptr && scanControl->pauseRequested.load(std::memory_order_acquire);
  const bool resumed = waitIfPaused(processed, total);
  if (wasPaused)
  {
    durableDiscoveryPauseObserved = true;
  }
  return resumed;
}

bool PipelineSlotRunner::waitIfPausedQuietly()
{
  if (scanControl == nullptr)
  {
    return true;
  }

  while (scanControl->pauseRequested.load())
  {
    if (scanControl->cancellationRequested())
    {
      return false;
    }

    QMutexLocker locker(&scanControl->pauseMutex);
    if (!scanControl->pauseRequested.load())
    {
      break;
    }
    scanControl->pauseCondition.wait(&scanControl->pauseMutex, 250);
  }

  return !scanControl->cancellationRequested();
}

void PipelineSlotRunner::stopScheduledWorkLocally()
{
  static_cast<void>(schedulerStopSource.request_stop());
  workScheduler->cancelPending(schedulerTaskGroupId);
}

void PipelineSlotRunner::cancelScheduledWork()
{
  stopScheduledWorkLocally();
  // A shared user/shutdown cancellation owns the whole scheduler.  Local
  // slot failures and Prepared readiness timeouts stay group-scoped so a
  // successor cannot stop the foreground Head or another healthy volume.
  if (sharedCancellationRequested())
  {
    workScheduler->cancelPending();
  }
  if (
    preparedAbortRequested() && !sharedCancellationRequested() && authorizationEpochMatches())
  {
    // A Prepared readiness timeout is scoped to the successor helper.  Do
    // not publish it through the shared ScanControl, which belongs to the
    // foreground Head and must remain runnable.
    result.terminationReason = dedup::ScanTerminationReason::PreparedSlotTimeout;
    return;
  }
  if (scanControl != nullptr)
  {
    if (scanControl->state() == ScanControl::State::Running)
    {
      static_cast<void>(scanControl->requestAbort(
        authorizationEpochMatches()
          ? dedup::ScanCancellationOrigin::InternalSafetyAbort
          : dedup::ScanCancellationOrigin::AuthorizationInvalidation));
    }
  }
  else if (request.context.cancellationToken)
  {
    request.context.cancellationToken->store(true, std::memory_order_release);
  }
}

bool PipelineSlotRunner::abortFinalizationIfCancelled()
{
  if (cancellationRequested())
  {
    result.cancelled = true;
    beginCancellationMode();
    return true;
  }
  if (request.beforeFinalScopeRevalidationForTesting)
  {
    request.beforeFinalScopeRevalidationForTesting();
  }
  if (cancellationRequested())
  {
    result.cancelled = true;
    beginCancellationMode();
    return true;
  }
  const bool epochMatches = authorizationEpochMatches();
  if (!epochMatches)
  {
    result.errorMessage =
      QStringLiteral("Scope authorization epoch changed; scan publication was denied.");
    result.cancelled = true;
    beginCancellationMode();
    return true;
  }
  const bool locatorsMatch =
    authorizationLocatorsMatch(u"final_publication", &completedScopeIndices);
  if (cancellationRequested())
  {
    result.cancelled = true;
    beginCancellationMode();
    return true;
  }
  if (!locatorsMatch)
  {
    if (
      cancellationRequested()
      || lastScopeRevalidationCompletion == dedup::BoundedScopeRevalidationCompletion::Cancelled)
    {
      result.cancelled = true;
    }
    else
    {
      result.errorMessage =
        QStringLiteral("An authorized scope could not be revalidated; scan publication was denied.");
      if (!lastScopeRevalidationFailureDetails.isEmpty())
      {
        result.errorMessage += u' ' + lastScopeRevalidationFailureDetails;
      }
    }
    beginCancellationMode();
    return true;
  }
  return false;
}

QString PipelineSlotRunner::placeholderList(const qsizetype count)
{
  QStringList placeholders;
  placeholders.reserve(count);
  for (qsizetype index = 0; index < count; ++index)
  {
    placeholders.push_back(QStringLiteral("?"));
  }
  return placeholders.join(QLatin1Char(','));
}

PipelineSlotRunner::PublicationBatchResult PipelineSlotRunner::executeDeleteBatch(const QString& sql, const QVariantList& values)
{
  return writeCoordinator
    ->submitCancellable(
      [sql, values](QSqlDatabase& db) -> PublicationBatchResult {
        PublicationBatchResult batchResult;
        if (!db.transaction())
        {
          batchResult.errorMessage = db.lastError().text();
          return batchResult;
        }
        QSqlQuery query(db);
        if (!query.prepare(sql))
        {
          batchResult.errorMessage = query.lastError().text();
          db.rollback();
          return batchResult;
        }
        for (const QVariant& value : values)
        {
          query.addBindValue(value);
        }
        if (!query.exec())
        {
          batchResult.errorMessage = query.lastError().text();
          db.rollback();
          return batchResult;
        }
        batchResult.rows = qMax(0, query.numRowsAffected());
        if (!db.commit())
        {
          batchResult.errorMessage = db.lastError().text();
          db.rollback();
        }
        return batchResult;
      },
      scanStopToken,
      DbWriteCoordinator::RunningCancellationPolicy::ReleaseCallerWhenRunning)
    .get();
}

std::optional<ScanResult> PipelineSlotRunner::prepareRollingAndAuthorization()
{
if (rollingTerminalFinalizationPass)
{
  if (request.observeRollingSlotForTesting && operationResources != nullptr
      && operationResources->rollingHeadSlotSequence > 0)
  {
    request.observeRollingSlotForTesting(
      operationResources->rollingHeadSlotSequence, QStringLiteral("terminal-finalization"));
  }
  qCInfo(dedup::diagnostics::scan).noquote()
    << QStringLiteral("rolling_terminal_finalize_begin role=%1")
         .arg(preparedRollingPass ? QStringLiteral("prepared") : QStringLiteral("foreground"));
}
if (operationResources != nullptr && operationResources->rollingPreparedFuture.valid())
{
  const std::shared_ptr<OperationResources> preparedResources =
    operationResources->rollingPreparedResources;
  const std::shared_ptr<RollingSlotCommitGate> gate =
    preparedResources ? preparedResources->rollingCommitGate : nullptr;
  bool pauseDeferredPrepared = false;
  const qint64 pausedPreparedSequence =
    operationResources->rollingPreparedSlotSequence;
  bool preparedReady =
    operationResources->rollingPreparedFuture.wait_for(std::chrono::milliseconds{0})
    == std::future_status::ready;
  while (!preparedReady && gate
         && !gate->abortPrepared.load(std::memory_order_acquire))
  {
    if (scanControl != nullptr
        && scanControl->pauseRequested.load(std::memory_order_acquire))
    {
      operationResources->candidatePlanFence->requestStop();
      operationResources->journalMaterializer->requestStop();
      // This future can already own a committed Head result and the
      // handoff to its still-reserved successor. Retiring it on Pause
      // would discard that result's accounting and strand the successor
      // outside normal promotion. Retain the entire handoff; the outer
      // coordinator acknowledges the shared pause at its quiescent
      // publication boundary, then Resume collects this same future.
      pauseDeferredPrepared = true;
      break;
    }
    static_cast<void>(operationResources->rollingPreparedFuture.wait_for(
      std::chrono::milliseconds{10}));
    serviceForwardedDiscovery();
    if (operationResources->forwardedDiscovery
        && operationResources->forwardedDiscovery->needsForegroundFence())
    {
      if (operationResources->forwardedDiscovery->terminal())
      {
        // Error/cancellation/resource stops must not wait behind a bounded
        // validator. Its exact lease remains owned by the retired-slot path.
        gate->requestPreparedAbort();
        break;
      }
      // A clean FrontierDrained signal stops recursive successor admission,
      // but does not cancel the current bounded validator. Cancelling it
      // would safely return its leases at the cost of reopening every file;
      // let this one prefix finish, then run the foreground root/plan fence.
    }
    preparedReady =
      operationResources->rollingPreparedFuture.wait_for(std::chrono::milliseconds{0})
      == std::future_status::ready;
  }
  if (preparedReady)
  {
    serviceForwardedDiscovery();
  }
  if (pauseDeferredPrepared)
  {
    result.phase = dedup::ScanPhase::BaselineDiscovery;
    result.waitDetail = QStringLiteral(
      "Paused before the next validation batch was ready. Resume to continue.");
    result.durableFrontierMorePending = true;
    result.durableFrontierContinuationToken =
      QByteArrayLiteral("rolling-paused-prepared:")
      + QByteArray::number(pausedPreparedSequence);
    return result;
  }
  if (!preparedReady && gate
      && gate->abortPrepared.load(std::memory_order_acquire)
      && !retirePreparedAfterReadinessDeadline())
  {
    return result;
  }
}
if (operationResources != nullptr && operationResources->rollingPreparedFuture.valid())
{
  if (!operationResources->rollingPreparedResources)
  {
    result.errorMessage = QStringLiteral(
      "The Prepared rolling successor has no retained operation resources.");
    return result;
  }
  const std::shared_ptr<OperationResources> preparedResources =
    operationResources->rollingPreparedResources;
  ScanResult prepared;
  try
  {
    prepared = operationResources->rollingPreparedFuture.get();
    // The Prepared resource owns the commit sample for the slot it just
    // published.  Adopt it before promotion clears that resource; otherwise
    // a continuous Prepared chain leaves the operation-level telemetry at
    // the first Head sequence forever.
    operationResources->mergeCompletedCommitMetrics(*preparedResources);
    operationResources->rollingPreparedFuture = {};
    if (preparedResources->rollingCommitGate)
    {
      preparedResources->rollingCommitGate->requestPreparedAbort();
    }
    if (operationResources->rollingPreparedReadinessWatchdog.valid())
    {
      operationResources->rollingPreparedReadinessWatchdog.wait();
      operationResources->rollingPreparedReadinessWatchdog = {};
    }
    operationResources->rollingPreparedReadinessDeadlineMs = 0;
  }
  catch (const std::exception& error)
  {
    if (preparedResources->rollingCommitGate)
    {
      preparedResources->rollingCommitGate->requestPreparedAbort();
    }
    if (operationResources->rollingPreparedReadinessWatchdog.valid())
    {
      operationResources->rollingPreparedReadinessWatchdog.wait();
      operationResources->rollingPreparedReadinessWatchdog = {};
    }
    operationResources->rollingPreparedReadinessDeadlineMs = 0;
    operationResources->rollingPreparedFuture = {};
    operationResources->rollingPreparedSlotState = QStringLiteral("returning");
    result.errorMessage = QString::fromUtf8(error.what());
    return result;
  }
  catch (...)
  {
    if (preparedResources->rollingCommitGate)
    {
      preparedResources->rollingCommitGate->requestPreparedAbort();
    }
    if (operationResources->rollingPreparedReadinessWatchdog.valid())
    {
      operationResources->rollingPreparedReadinessWatchdog.wait();
      operationResources->rollingPreparedReadinessWatchdog = {};
    }
    operationResources->rollingPreparedReadinessDeadlineMs = 0;
    operationResources->rollingPreparedFuture = {};
    operationResources->rollingPreparedSlotState = QStringLiteral("returning");
    result.errorMessage = QStringLiteral("The Prepared rolling successor failed.");
    return result;
  }

  const auto saturatingAdd = [](const qint64 left, const qint64 right) {
    return right > std::numeric_limits<qint64>::max() - left
             ? std::numeric_limits<qint64>::max()
             : left + right;
  };
  operationResources->rollingValidatorIdleMs = saturatingAdd(
    operationResources->rollingValidatorIdleMs,
    preparedResources->rollingValidatorIdleMs);

  // A cancellation can arrive while the completed slot's last publisher is
  // draining. Preserve that slot's exact recovery owner instead of replacing
  // its latch/run with a successor after observing an older success result.
  prepared.cancelled = prepared.cancelled
    || (scanControl != nullptr ? scanControl->cancellationRequested()
                               : request.context.cancellationRequested());
  if (prepared.cancelled
      || !prepared.errorMessage.isEmpty()
      || prepared.terminationReason == dedup::ScanTerminationReason::PreparedSlotTimeout)
  {
    settleQueuedPrepared();
    // Keep the run id attached so the operation-level retirement guard can
    // return/delete an unfinished Prepared reservation after this result is
    // handed back to the outer scan coordinator.
    operationResources->rollingPreparedSlotState = QStringLiteral("returning");
    alternateReturnResult = std::move(prepared);
    return result;
  }

  // The Prepared slot evaluated its own completed publication against the
  // predecessor snapshot.  Adopt that already-consumed state at promotion;
  // the same slot must not be evaluated again from the foreground reaper.
  operationResources->adoptRollingAdaptivePolicy(*preparedResources);

  // Promotion is the only point at which the Prepared run becomes the
  // operation's Head.  It happens after the result has been fully observed,
  // so a later pass cannot admit a second successor or overwrite its run id.
  const qint64 completedPreparedSequence =
    operationResources->rollingPreparedSlotSequence;
  if (operationResources->forwardedDiscovery)
  {
    const auto forwarded = operationResources->forwardedDiscovery;
    std::lock_guard lock(forwarded->mutex);
    if (forwarded->sessionId != operationResources->durableSession.sessionId
        || forwarded->authorizationEpoch != request.context.dataEpoch
        || forwarded->candidatePlanGeneration
             != operationResources->durableSession.generation)
    {
      prepared.errorMessage = QStringLiteral(
        "Forwarded discovery completion does not match the current scan plan.");
    }
    else if (!forwarded->error.isEmpty())
    {
      prepared.errorMessage = forwarded->error;
    }
    else if (forwarded->storageBlocked)
    {
      prepared.terminationReason = dedup::ScanTerminationReason::PartialCoverageBlocked;
      prepared.baselineCoverageComplete = false;
      prepared.durableFrontierMorePending = true;
      prepared.waitDetail = forwarded->storageMessage;
    }
    prepared.cancelled = prepared.cancelled || forwarded->cancelled;
  }
  if (prepared.cancelled || !prepared.errorMessage.isEmpty()
      || prepared.terminationReason == dedup::ScanTerminationReason::PartialCoverageBlocked)
  {
    settleQueuedPrepared();
    // The completed slot's run/recovery proof is still attached here. Let
    // the operation retirement guard settle that exact owner instead of
    // promoting a successor after a forwarded terminal or context failure.
    operationResources->rollingPreparedSlotState = QStringLiteral("returning");
    alternateReturnResult = std::move(prepared);
    return result;
  }
  std::shared_ptr<OperationResources::RollingPreparedHandoff::QueuedSlot>
    queuedPreparedSlot;
  if (operationResources->rollingPreparedHandoff)
  {
    std::lock_guard lock(operationResources->rollingPreparedHandoff->mutex);
    queuedPreparedSlot =
      std::exchange(operationResources->rollingPreparedHandoff->queued, nullptr);
  }
  const qint64 promotedPreparedReservedCandidates =
    operationResources->rollingPreparedReservedCandidates;
  operationResources->rollingHeadSlotSequence = completedPreparedSequence;
  operationResources->rollingHeadSlotState = QStringLiteral("committed");
  operationResources->rollingHeadReservedCandidates = promotedPreparedReservedCandidates;
  operationResources->rollingPreparedReservedCandidates = 0;
  operationResources->rollingReservedTargetCandidates = 0;
  operationResources->preparedRunId = 0;
  operationResources->rollingPreparedSlotSequence = 0;
  operationResources->rollingPreparedSlotState.clear();
  operationResources->rollingPreparedResources.reset();
  if (queuedPreparedSlot && queuedPreparedSlot->retired)
  {
    if (operationResources->rollingRetiredPrepared
        && operationResources->rollingRetiredPrepared != queuedPreparedSlot->retired)
    {
      // Preserve both exact return obligations for terminal retirement.
      // Admission must never replace an older outstanding retired slot.
      std::lock_guard lock(operationResources->rollingPreparedHandoff->mutex);
      operationResources->rollingPreparedHandoff->queued = queuedPreparedSlot;
      prepared.errorMessage = QStringLiteral(
        "A previous Prepared rolling slot is still awaiting its return boundary.");
      alternateReturnResult = std::move(prepared);
      return result;
    }
    operationResources->rollingRetiredPrepared = queuedPreparedSlot->retired;
    queuedPreparedSlot.reset();
  }
  if (queuedPreparedSlot && queuedPreparedSlot->resources)
  {
    const std::shared_ptr<OperationResources> queuedPreparedResources =
      queuedPreparedSlot->resources;
    // Transfer the already-admitted successor only after the current
    // Prepared slot has published successfully.  The queued slot remains
    // behind its own incoming gate until this promoted Head commits; its
    // telemetry is released only after the operation fields are rebased.
    operationResources->rollingPreparedResources = queuedPreparedResources;
    operationResources->rollingPreparedFuture =
      queuedPreparedSlot->future;
    operationResources->rollingPreparedReadinessWatchdog =
      queuedPreparedSlot->readinessWatchdog;
    operationResources->rollingPreparedReadinessDeadlineMs =
      queuedPreparedSlot->readinessDeadlineMs;
    operationResources->preparedRunId = queuedPreparedSlot->runId;
    operationResources->rollingPreparedSlotSequence =
      queuedPreparedSlot->sequence;
    operationResources->rollingPreparedSlotState = QStringLiteral("queued");
    operationResources->rollingPreparedReservedCandidates =
      queuedPreparedSlot->reservedCandidates;
    operationResources->rollingReservedTargetCandidates =
      queuedPreparedSlot->targetCandidates;
    operationResources->preparedLeaseRecovery =
      queuedPreparedResources->preparedLeaseRecovery;
    if (queuedPreparedResources->rollingTelemetryBase)
    {
      std::lock_guard lock(queuedPreparedResources->rollingTelemetryBase->mutex);
      // The next outer take already includes this committed predecessor
      // in its cumulative prefix. Only the queued slot is local work now.
      queuedPreparedResources->rollingTelemetryBase->value = ScanResult{};
    }
    // Keep the promoted successor suppressed until the outer operation has
    // installed the next bounded-take callback in its shared sink.  This
    // makes the telemetry base and callback switch one visible handoff,
    // rather than allowing a queued child to publish through the previous
    // take's cumulative wrapper.
    queuedPreparedResources->releaseSuccessorAdmission();
    qCInfo(dedup::diagnostics::scan).noquote()
      << QStringLiteral("Promoted queued rolling Prepared successor after slot %1.")
           .arg(completedPreparedSequence);
  }
  if (endOperationForPreparedSlowVolumeDeferral(prepared))
  {
    alternateReturnResult = std::move(prepared);
    return result;
  }
  if (!prepared.durableFrontierMorePending)
  {
    // The Prepared helper owns validation/publication only.  It must not be
    // the operation's terminal coverage authority: stale-row cleanup,
    // unresolved-directory checks, the discovery fence, and candidate-plan
    // closure are foreground responsibilities.  Request one indexed
    // foreground continuation instead of letting the wrapper mistake an
    // exhausted Prepared prefix for a completed scan.
    prepared.durableFrontierMorePending = true;
    prepared.durableFrontierContinuationToken =
      QByteArrayLiteral("rolling-finalize:")
      + QByteArray::number(completedPreparedSequence);
    prepared.baselineCoverageComplete = false;
    operationResources->rollingTerminalFinalizationPending = true;
  }
  if (operationResources->forwardedDiscovery)
  {
    std::lock_guard lock(operationResources->forwardedDiscovery->mutex);
    const qint64 discovered = operationResources->forwardedDiscovery->discoveredCandidates;
    prepared.discoveredCandidates = qMax(prepared.discoveredCandidates, discovered);
    if (!prepared.plannedTotalFinal)
    {
      prepared.plannedTotal = qMax(prepared.plannedTotal, prepared.discoveredCandidates);
    }
    prepared.candidatePlanCountSessionWide =
      prepared.candidatePlanCountSessionWide || discovered > 0;
  }
  alternateReturnResult = std::move(prepared);
  return result;
}
if (
  preparedRollingPass
  && (operationResources == nullptr || !operationResources->deferRollingTailCommit
      || operationResources->preparedRunId <= 0 || !operationResources->durableSessionOpened))
{
  result.errorMessage = QStringLiteral("The Prepared rolling slot context is incomplete.");
  return result;
}
if (preparedRollingPass && operationResources != nullptr
    && !operationResources->preparedLeaseRecovery)
{
  // Direct slot tests may construct a Prepared context without the rolling
  // admission helper. Production admission installs the same shared state
  // on both the parent and Prepared resource objects before dispatch.
  operationResources->preparedLeaseRecovery =
    std::make_shared<PreparedLeaseRecoveryState>();
}
  authorizationSnapshot =
    operationResources != nullptr && operationResources->authorizationSnapshot
      ? operationResources->authorizationSnapshot
      : request.authorizationSnapshot;
static_cast<void>(waitForResumeAtPassBoundary());
if (cancellationRequested())
{
  result.cancelled = true;
  return result;
}
if (operationResources == nullptr || !operationResources->staleSpoolsScavenged)
{
  scavengeStaleScanSpools(
    [this]() { return cancellationRequested(); },
    request.beforeStaleSpoolScavengeEntryForTesting);
  if (operationResources != nullptr && !cancellationRequested())
  {
    operationResources->staleSpoolsScavenged = true;
  }
}
if (cancellationRequested())
{
  result.cancelled = true;
  return result;
}
  scanScopes = request.scopes;
  configuredAllExcludedScopes = request.excludedScopes;
  requestedLocatorOnlyExcludedScopes = request.locatorOnlyExcludedScopes;
scanScopes.removeDuplicates();
configuredAllExcludedScopes.removeDuplicates();
requestedLocatorOnlyExcludedScopes.removeDuplicates();
configuredExcludedKeys.reserve(configuredAllExcludedScopes.size());
for (const QString& locator : configuredAllExcludedScopes)
{
  const auto key = dedup::binaryPathKeyForDatabase(QStringView(locator));
  if (key && !key->isEmpty())
  {
    configuredExcludedKeys.insert(*key);
  }
}
for (const QString& locator : requestedLocatorOnlyExcludedScopes)
{
  const auto key = dedup::binaryPathKeyForDatabase(QStringView(locator));
  if (!key || key->isEmpty() || !configuredExcludedKeys.contains(*key))
  {
    result.errorMessage = QStringLiteral(
      "Locator-only exclusions must be a valid subset of the configured exclusions.");
    return result;
  }
}

// Scan exclusions describe configured paths, not live directory identities.
// Apply every exclusion before discovery without opening its target; a
// missing, replaced, or inaccessible excluded directory cannot block a scan.
// The locator-only subset is validated above for callers that supply it,
// but does not select a different scan policy.
configuredAllExcludedScopes = collapseCoveredScopes(configuredAllExcludedScopes);
  scanLocatorOnlyExcludedScopes = configuredAllExcludedScopes;
configuredIncludedScopes = collapseCoveredScopes(scanScopes);
configuredExcludedScopes = configuredAllExcludedScopes;
if (authorizationSnapshot)
{
  if (std::ranges::any_of(
        authorizationSnapshot->authorizedScopes(), [](const dedup::AuthorizedScope& scope) {
          return scope.kind() != dedup::PersistedScopeKind::Included;
        }))
  {
    result.errorMessage =
      QStringLiteral("Scan authorization snapshots must contain included scopes only.");
    return result;
  }
  // A retained operation snapshot contains only scopes that were actually
  // authorized. Reconstruct the active scan lists from that immutable
  // snapshot on every durable continuation; reusing the original configured
  // list would reintroduce quarantined roots and falsely classify the
  // retained handle set as mixed or stale.
  scanScopes.clear();
  for (const dedup::AuthorizedScope& authorized : authorizationSnapshot->authorizedScopes())
  {
    scanScopes.push_back(authorized.locator());
  }
}
if (!authorizationSnapshot)
{
  dedup::ScopeAuthorizationOptions authorizationOptions;
  authorizationOptions.stopToken =
    scanControl != nullptr ? scanControl->stopToken() : std::stop_token{};
  // ScanControl exclusively owns cancellation once supplied. Honoring the
  // writable context token as a second authority would bypass its
  // CommitOwned publication transition.
  authorizationOptions.cancellationToken =
    scanControl == nullptr ? request.context.cancellationToken : nullptr;
  dedup::ScopeAuthorizationResult authorization = dedup::authorizePersistedScopes(
    std::move(authorizationOptions),
    scanScopes,
    {},
    request.context.dataEpoch,
    request.authorizationHandleBudgetOverrideForTesting,
    dedup::FileInspectionPolicy{.reparseAccess = dedup::ReparseAccessPolicy::AllowCloudReadTraversal});
  if (authorization.completion != dedup::ScopeAuthorizationCompletion::Completed)
  {
    if (
      authorization.completion == dedup::ScopeAuthorizationCompletion::Cancelled
      || cancellationRequested())
    {
      result.cancelled = true;
    }
    else
    {
      result.errorMessage = QStringLiteral(
        "Scope authorization did not complete within its bounded safety window; the previous "
        "index was preserved.");
    }
    return result;
  }
  result.skippedScopes = static_cast<int>(std::ranges::count_if(
    authorization.quarantinedScopes, [](const dedup::QuarantinedScope& scope) {
      return scope.kind == dedup::PersistedScopeKind::Included;
    }));
  if (!authorization.snapshot)
  {
    result.errorMessage = QStringLiteral("Scope authorization failed.");
    return result;
  }
  QStringList authorizedIncludedScopes;
  for (const dedup::AuthorizedScope& authorized : authorization.authorizedScopes())
  {
    authorizedIncludedScopes.push_back(authorized.locator());
  }
  if (authorizedIncludedScopes.isEmpty())
  {
    const auto failedInclude = std::ranges::find_if(
      authorization.quarantinedScopes, [](const dedup::QuarantinedScope& scope) {
        return scope.kind == dedup::PersistedScopeKind::Included;
      });
    const QString detail = failedInclude == authorization.quarantinedScopes.cend()
                             ? QStringLiteral("no included scope was authorized")
                             : failedInclude->detail;
    result.errorMessage = QStringLiteral(
                            "No included scope is currently accessible; the previous index was "
                            "preserved. Authorization detail: %1")
                            .arg(detail);
    return result;
  }
  scanScopes = std::move(authorizedIncludedScopes);
  authorizationSnapshot = std::move(authorization.snapshot);

  const QStringList collapsedIncludedScopes = collapseCoveredScopes(scanScopes);
  if (
    collapsedIncludedScopes != scanScopes
    || static_cast<qsizetype>(authorizationSnapshot->authorizedScopes().size())
         != scanScopes.size())
  {
    // Release the superseded retained handles before acquiring the exact
    // collapsed set against the same operation budget.
    authorizationSnapshot.reset();
    dedup::ScopeAuthorizationOptions collapsedAuthorizationOptions;
    collapsedAuthorizationOptions.stopToken =
      scanControl != nullptr ? scanControl->stopToken() : std::stop_token{};
    collapsedAuthorizationOptions.cancellationToken =
      scanControl == nullptr ? request.context.cancellationToken : nullptr;
    dedup::ScopeAuthorizationResult collapsedAuthorization = dedup::authorizePersistedScopes(
      std::move(collapsedAuthorizationOptions),
      collapsedIncludedScopes,
      {},
      request.context.dataEpoch,
      request.authorizationHandleBudgetOverrideForTesting,
    dedup::FileInspectionPolicy{.reparseAccess = dedup::ReparseAccessPolicy::AllowCloudReadTraversal});
    if (collapsedAuthorization.completion != dedup::ScopeAuthorizationCompletion::Completed)
    {
      if (
        collapsedAuthorization.completion == dedup::ScopeAuthorizationCompletion::Cancelled
        || cancellationRequested())
      {
        result.cancelled = true;
      }
      else
      {
        result.errorMessage = QStringLiteral(
          "Collapsed scope authorization did not complete within its bounded safety window; "
          "the previous index was preserved.");
      }
      return result;
    }
    result.skippedScopes = qMin(
      std::numeric_limits<int>::max(),
      result.skippedScopes
        + static_cast<int>(std::ranges::count_if(
          collapsedAuthorization.quarantinedScopes, [](const dedup::QuarantinedScope& scope) {
            return scope.kind == dedup::PersistedScopeKind::Included;
          })));
    scanScopes.clear();
    for (const dedup::AuthorizedScope& authorized : collapsedAuthorization.authorizedScopes())
    {
      scanScopes.push_back(authorized.locator());
    }
    if (scanScopes.isEmpty() || !collapsedAuthorization.snapshot)
    {
      result.errorMessage = QStringLiteral(
        "No included scope is currently accessible; the previous index was preserved.");
      return result;
    }
    authorizationSnapshot = std::move(collapsedAuthorization.snapshot);
  }
}
if (authorizationSnapshot->authorizationEpoch() != request.context.dataEpoch)
{
  result.errorMessage = QStringLiteral("Scope authorization epoch does not match the scan.");
  return result;
}
  const std::vector<dedup::AuthorizedScope>& authorizedScopes =
    authorizationSnapshot->authorizedScopes();
if (static_cast<qsizetype>(authorizedScopes.size()) != scanScopes.size())
{
  result.errorMessage = QStringLiteral("Scope authorization snapshot does not match the scan.");
  return result;
}
for (qsizetype index = 0; index < static_cast<qsizetype>(authorizedScopes.size()); ++index)
{
  // A retained root handle can become invalid when the scope is replaced
  // between runs.  Keep the snapshot's logical binding intact so the
  // per-scope revalidation below can quarantine only that root while
  // healthy siblings continue; rejecting the whole snapshot here would
  // discard the prior rows for every scope.
  if (
    authorizedScopes.at(index).kind() != dedup::PersistedScopeKind::Included
    || authorizedScopes.at(index).locator() != scanScopes.at(index))
  {
    result.errorMessage = QStringLiteral("Scope authorization snapshot is mixed or stale.");
    return result;
  }
}
for (const dedup::AuthorizedScope& scope : authorizedScopes)
{
  const QString textKey = dedup::pathKeyForDatabase(scope.locator());
  const auto binaryKey = dedup::binaryPathKeyForDatabase(QStringView(scope.locator()));
  if (textKey.isEmpty() || !binaryKey)
  {
    result.errorMessage = QStringLiteral("Authorized scope has an invalid path identity.");
    return result;
  }
  const auto existing = binaryScopeKeyByTextKey.constFind(textKey);
  if (existing != binaryScopeKeyByTextKey.cend() && existing.value() != *binaryKey)
  {
    result.errorMessage = QStringLiteral(
      "Scopes that differ only by letter case cannot be scanned together; the scan was rejected "
      "and the existing live index was preserved.");
    return result;
  }
  binaryScopeKeyByTextKey.insert(textKey, *binaryKey);
}
for (const QString& locator : scanLocatorOnlyExcludedScopes)
{
  const QString textKey = dedup::pathKeyForDatabase(locator);
  const auto binaryKey = dedup::binaryPathKeyForDatabase(QStringView(locator));
  if (textKey.isEmpty() || !binaryKey)
  {
    result.errorMessage = QStringLiteral("Locator-only exclusion has an invalid path identity.");
    return result;
  }
  const auto existing = binaryScopeKeyByTextKey.constFind(textKey);
  if (existing != binaryScopeKeyByTextKey.cend() && existing.value() != *binaryKey)
  {
    result.errorMessage = QStringLiteral(
      "Scopes that differ only by letter case cannot be scanned together; the scan was rejected "
      "and the existing live index was preserved.");
    return result;
  }
  binaryScopeKeyByTextKey.insert(textKey, *binaryKey);
}
  operationHandleBudget = authorizationSnapshot->handleBudget();
if (!operationHandleBudget)
{
  result.errorMessage = QStringLiteral("Scope authorization has no native-handle budget.");
  return result;
}
  parentProofCache =
    std::make_shared<ParentDirectoryProofCache>(operationHandleBudget->telemetry().limit);
discoveryHandleGate =
  operationResources != nullptr && operationResources->durableDiscoveryHandleGate
    ? operationResources->durableDiscoveryHandleGate
    : std::make_shared<DurableDiscoveryHandleAdmissionGate>();
operationCancelPtr =
  scanControl != nullptr
    ? scanControl->cancellationFlag()
    : (request.context.cancellationToken ? request.context.cancellationToken.get() : nullptr);
scanStopToken =
  scanControl != nullptr ? scanControl->stopToken() : std::stop_token{};
preparedSlotStopToken =
  operationResources != nullptr && operationResources->deferRollingTailCommit
    && operationResources->rollingCommitGate
    ? operationResources->rollingCommitGate->preparedStopSource.get_token()
    : scanStopToken;
if (cancellationRequested())
{
  result.cancelled = true;
  return result;
}
if (operationResources != nullptr)
{
  operationResources->authorizationSnapshot = authorizationSnapshot;
}
  return std::nullopt;
}

std::optional<ScanResult> PipelineSlotRunner::openDatabaseAndScheduler()
{
writeCoordinator =
  operationResources != nullptr && operationResources->writeCoordinator
    ? operationResources->writeCoordinator
    : request.writeCoordinator;
if (!writeCoordinator)
{
  writeCoordinator = std::make_shared<DbWriteCoordinator>(request.databasePath);
}
if (!writeCoordinator->ready())
{
  result.errorMessage = writeCoordinator->initializationError();
  if (result.errorMessage.isEmpty())
  {
    result.errorMessage = QStringLiteral("Database write coordinator is unavailable.");
  }
  return result;
}
if (operationResources != nullptr)
{
  operationResources->writeCoordinator = writeCoordinator;
}
successfulFilePruner =
  operationResources != nullptr && operationResources->successfulFilePruner
    ? operationResources->successfulFilePruner
    : std::make_shared<SuccessfulFilePrunePump>(
        writeCoordinator, scanStopToken, request);
if (operationResources != nullptr)
  operationResources->successfulFilePruner = successfulFilePruner;
if (operationResources == nullptr || !operationResources->stagedRunsResumed)
{
  // A failed cancellation may retain exact journal or Prepared stage
  // markers in this process. Settle both before generic cleanup or a new
  // lease can adopt their work. Head partial rows keep their existing owner.
  if (request.beforeJournalRecoveryForTesting)
  {
    request.beforeJournalRecoveryForTesting();
  }
  const auto ownerRecovery = ScanWorker::recoverInterruptedStageResults(
    writeCoordinator, scanStopToken, true);
  if (ownerRecovery.cancelled)
  {
    result.cancelled = true;
    return result;
  }
  if (!ownerRecovery.errorMessage.isEmpty())
  {
    result.errorMessage = ownerRecovery.errorMessage;
    result.terminationReason = dedup::ScanTerminationReason::Error;
    return result;
  }
  if (scanStopToken.stop_requested())
  {
    result.cancelled = true;
    return result;
  }
  qint64 existingStagedRunCutoff = 0;
  try
  {
    existingStagedRunCutoff =
      writeCoordinator
        ->submitCancellable(
          [](QSqlDatabase& writeDatabase) {
            QSqlQuery query(writeDatabase);
            if (
              !query.exec(QStringLiteral(
                "SELECT COALESCE(MAX(run_id), 0) FROM ("
                "SELECT last_seen_run AS run_id FROM scan_stage_files "
                "UNION ALL "
                "SELECT id AS run_id FROM scan_runs "
                "WHERE is_partial = 1 AND finished_ms = 0)"))
              || !query.next())
            {
              return qint64{0};
            }
            return query.value(0).toLongLong();
          },
          scanStopToken,
          DbWriteCoordinator::RunningCancellationPolicy::ReleaseCallerWhenRunning)
        .get();
  }
  catch (const DbWriteCoordinator::Cancelled&)
  {
    result.cancelled = true;
    return result;
  }
  catch (...)
  {
    qCWarning(dedup::diagnostics::database).noquote() << QStringLiteral(
      "Unable to determine the staged-run cleanup cutoff; deferred cleanup will retry on a "
      "later scan.");
  }
  StagedRunCleanupPump::resumeExistingStagedRuns(
    writeCoordinator, existingStagedRunCutoff, stagedCleanupBatchSize);
  if (operationResources != nullptr)
  {
    operationResources->stagedRunsResumed = true;
  }
}
  connectionName = QStringLiteral("db_scan_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
  connectionGuard.emplace(db, connectionName);
db.setDatabaseName(request.databasePath);
db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));

if (!db.open())
{
  result.errorMessage = db.lastError().text();
  return result;
}
if (!dedup::enableAndVerifyForeignKeys(db, &result.errorMessage))
{
  return result;
}

{
  // Fail quickly under UI/cache pressure. A long SQLite busy wait makes scan cancellation
  // appear stuck and can delay scope edits after the user has already cancelled the scan.
  QSqlQuery pragmaQuery(db);
  pragmaQuery.exec(QStringLiteral("PRAGMA busy_timeout = 50"));
  pragmaQuery.exec(QStringLiteral("PRAGMA query_only = ON"));
}
if (cancellationRequested())
{
  result.cancelled = true;
  return result;
}
workScheduler =
  operationResources != nullptr && operationResources->workScheduler
    ? operationResources->workScheduler
    : request.workScheduler;
if (!workScheduler)
{
  dedup::WorkScheduler::Config schedulerConfig;
  if (request.hashWorkerCountOverrideForTesting > 0)
  {
    schedulerConfig.workerCount =
      static_cast<unsigned>(qBound(1, request.hashWorkerCountOverrideForTesting, 16));
  }
  if (request.resourceGovernor)
  {
    schedulerConfig.governorLimits = request.resourceGovernor->limits();
  }
  workScheduler = std::make_shared<dedup::WorkScheduler>(schedulerConfig);
}
if (workScheduler->isClosed())
{
  result.errorMessage = QStringLiteral("Work scheduler is closed.");
  return result;
}
if (operationResources != nullptr)
{
  operationResources->workScheduler = workScheduler;
}

dedup::ScanVolumePlan::TopologyProbeOptions topologyProbeOptions;
if (scanControl != nullptr)
{
  topologyProbeOptions.stopToken = scanControl->stopToken();
}
// The topology deadline is shared by the whole plan. A fixed 250 ms budget
// was routinely consumed by the first few of seven local scopes, leaving a
// later NVMe volume in the conservative one-validator bucket for the entire
// scan. Give each included scope one bounded 250 ms quantum while preserving
// a two-second operation cap and prompt stop-token cancellation.
const qsizetype includedTopologyScopes = static_cast<qsizetype>(std::count_if(
  authorizationSnapshot->authorizedScopes().cbegin(),
  authorizationSnapshot->authorizedScopes().cend(),
  [](const dedup::AuthorizedScope& scope) {
    return scope.kind() == dedup::PersistedScopeKind::Included;
  }));
topologyProbeOptions.totalTimeout = std::chrono::milliseconds{qBound<qint64>(
  qint64{250},
  static_cast<qint64>(qMax<qsizetype>(1, includedTopologyScopes)) * 250,
  qint64{2'000})};
scanVolumePlan =
  operationResources != nullptr && operationResources->scanVolumePlan
    ? *operationResources->scanVolumePlan
    : (request.scanVolumePlanOverrideForTesting
         ? *request.scanVolumePlanOverrideForTesting
         : dedup::ScanVolumePlan::fromAuthorization(
             *authorizationSnapshot, {}, topologyProbeOptions));
if (cancellationRequested())
{
  result.cancelled = true;
  return result;
}
if (scanVolumePlan.empty())
{
  result.errorMessage = QStringLiteral("No authorized included scope produced a scan device.");
  return result;
}
if (
  (operationResources == nullptr || !operationResources->schedulerConfigured)
  && !workScheduler->configure(scanVolumePlan))
{
  result.errorMessage = QStringLiteral("Work scheduler could not start a fresh scan plan.");
  return result;
}
if (operationResources != nullptr)
{
  operationResources->scanVolumePlan =
    std::make_shared<dedup::ScanVolumePlan>(scanVolumePlan);
  operationResources->schedulerConfigured = true;
}
  resourceGovernor = workScheduler->resourceGovernor();
if (!resourceGovernor || resourceGovernor->isClosed())
{
  result.errorMessage = QStringLiteral("Work scheduler resource governor is unavailable.");
  return result;
}
  scanScopeVolumeKeys.reserve(scanScopes.size());
  preparedQueueDeviceSlots.reserve(scanScopes.size());
for (qsizetype scopeIndex = 0; scopeIndex < scanScopes.size(); ++scopeIndex)
{
  const QString deviceKey = scanVolumePlan.deviceKeyForScope(scopeIndex);
  if (deviceKey.isEmpty())
  {
    result.errorMessage = QStringLiteral("Authorized included scope has no scheduler device.");
    return result;
  }
  scanScopeVolumeKeys.push_back(deviceKey);
  governedVolumeKeys.insert(deviceKey);
  const qsizetype deviceSlot = scanVolumePlan.deviceSlotForScope(scopeIndex);
  if (deviceSlot >= 0 && !preparedQueueDeviceSlots.contains(deviceSlot))
  {
    preparedQueueDeviceSlots.push_back(deviceSlot);
  }
}
  governorLimits = resourceGovernor->limits();
  schedulerTelemetry = workScheduler->telemetrySnapshot();
  schedulerDescriptorLimit = schedulerTelemetry.descriptorLimit;
if (schedulerDescriptorLimit < 6)
{
  result.errorMessage =
    QStringLiteral("Work scheduler descriptor admission is too small for safe scan spooling.");
  return result;
}
if (
  request.schedulingMode == dedup::ScanSchedulingMode::Cleanup
  && schedulerDescriptorLimit < kMinimumCleanupSchedulerDescriptorCount)
{
  result.errorMessage =
    QStringLiteral("Cleanup scheduling requires at least %1 scheduler descriptors.")
      .arg(static_cast<qulonglong>(kMinimumCleanupSchedulerDescriptorCount));
  return result;
}
const dedup::ResourceGovernor::TelemetrySnapshot governorTelemetry =
  resourceGovernor->telemetrySnapshot();
  aggregateVolumeReaderCapacity = 0;
for (const dedup::ResourceGovernor::VolumeTelemetry& volume : governorTelemetry.volumes)
{
  if (!governedVolumeKeys.contains(volume.key))
  {
    continue;
  }
  const int boundedReaders = static_cast<int>(qMin<std::uint32_t>(volume.readerLimit, 16));
  aggregateVolumeReaderCapacity = qMin(16, aggregateVolumeReaderCapacity + boundedReaders);
}
aggregateVolumeReaderCapacity = qMax(1, aggregateVolumeReaderCapacity);
  hashQueuedMemoryBytes = std::min(kHashReadChunkBytes, governorLimits.globalQueuedMemoryBytes);
traversalMemoryBytes = std::min(
  {kTraversalAdmissionBytes,
   governorLimits.globalQueuedMemoryBytes,
   governorLimits.perVolumeOutstandingBytes});
  normalizedScopePrefixes.reserve(scanScopes.size());
for (const QString& scopePath : scanScopes)
{
  normalizedScopePrefixes.push_back(normalizedScopePrefix(scopePath));
}
  normalizedExcludedScopePrefixes.reserve(configuredAllExcludedScopes.size());
for (const QString& scopePath : configuredAllExcludedScopes)
{
  normalizedExcludedScopePrefixes.push_back(normalizedScopePrefix(scopePath));
}
  scopeSetKey = scanScopeSetKey(normalizedScopePrefixes, normalizedExcludedScopePrefixes, request.mediaMode);
  return std::nullopt;
}

std::optional<ScanResult> PipelineSlotRunner::startScanRunAndStageContext()
{
  statusTimer.start();
  scanElapsedTimer.start();
  pauseStatusTimer.start();
if (tableSwapPublicationRequiredForTesting && operationResources != nullptr)
{
  // The callbacks above intentionally exercise the table-swap publication
  // seam.  Do not reserve a rolling Prepared
  // successor alongside that seam: a successor can become the newest
  // scan_run while the callback is observing the current staging boundary,
  // making the hook assertions (and, more importantly, the durable
  // publication ordering) refer to different runs.  This is scoped to
  // explicit test hooks; normal scans retain the two-slot pipeline.
  operationResources->rollingSuccessorReservationEnabled.store(
    false, std::memory_order_release);
}
struct StartRunResult
{
  qint64 runId = 0;
  QString errorMessage;
};
try
{
  StartRunResult start;
  const qint64 retainedTableSwapRunId =
    tableSwapPublicationRequiredForTesting && operationResources != nullptr
      ? operationResources->tableSwapPublicationRunId
      : 0;
  const qint64 reservedPreparedRunId =
    retainedTableSwapRunId <= 0 && operationResources != nullptr
      ? std::exchange(operationResources->preparedRunId, 0)
      : 0;
  if (retainedTableSwapRunId > 0)
  {
    // The previous bounded take left this run unfinished by design.  Keep
    // its stage rows in the same publication cohort until the final fence.
    start.runId = retainedTableSwapRunId;
  }
  else if (reservedPreparedRunId > 0)
  {
    start.runId = reservedPreparedRunId;
    if (operationResources != nullptr)
    {
      operationResources->rollingHeadSlotSequence =
        operationResources->rollingPreparedSlotSequence;
      operationResources->rollingHeadSlotState = QStringLiteral("validating");
      operationResources->rollingSlotStartedMs =
        operationResources->rollingCoordinator
          ? operationResources->rollingCoordinator->monotonicMilliseconds(
              request.rollingMonotonicMillisecondsForTesting)
          : 0;
      if (operationResources->rollingReservedTargetCandidates <= 0)
      {
        operationResources->rollingReservedTargetCandidates =
          operationResources->rollingAdaptiveTargetCandidates;
      }
      operationResources->rollingHeadReservedCandidates =
        operationResources->rollingReservedTargetCandidates;
      operationResources->rollingPreparedReservedCandidates = 0;
      operationResources->rollingPreparedSlotSequence = 0;
      operationResources->rollingPreparedSlotState.clear();
      if (request.observeRollingSlotForTesting)
      {
        request.observeRollingSlotForTesting(
          operationResources->rollingHeadSlotSequence, QStringLiteral("validating"));
      }
      if (request.observeRollingSlotTargetForTesting)
      {
        request.observeRollingSlotTargetForTesting(
          operationResources->rollingHeadSlotSequence,
          operationResources->rollingReservedTargetCandidates);
      }
    }
  }
  else
  {
    const int mediaMode = static_cast<int>(request.mediaMode);
    start =
      writeCoordinator
        ->submitCancellable(
        [mediaMode](QSqlDatabase& writeDatabase) {
          StartRunResult started;
          if (!writeDatabase.transaction())
          {
            started.errorMessage = writeDatabase.lastError().text();
            return started;
          }
          QSqlQuery insertRun(writeDatabase);
          if (!insertRun.prepare(
                QStringLiteral(
                  "INSERT INTO scan_runs(started_ms, media_mode, is_partial) VALUES(?, ?, 0)")))
          {
            started.errorMessage = insertRun.lastError().text();
            writeDatabase.rollback();
            return started;
          }
          insertRun.bindValue(0, QDateTime::currentMSecsSinceEpoch());
          insertRun.bindValue(1, mediaMode);
          if (!insertRun.exec())
          {
            started.errorMessage = insertRun.lastError().text();
            writeDatabase.rollback();
            return started;
          }
          started.runId = insertRun.lastInsertId().toLongLong();
          if (started.runId <= 0 || !writeDatabase.commit())
          {
            started.errorMessage = writeDatabase.lastError().text();
            writeDatabase.rollback();
            started.runId = 0;
          }
          return started;
        },
        scanStopToken,
        DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
      .get();
    if (operationResources != nullptr)
    {
      operationResources->rollingHeadSlotSequence =
        operationResources->rollingCoordinator
          ? operationResources->rollingCoordinator->reserveSequence()
          : operationResources->rollingHeadSlotSequence + 1;
      operationResources->rollingHeadSlotState = QStringLiteral("validating");
      operationResources->rollingSlotStartedMs =
        operationResources->rollingCoordinator
          ? operationResources->rollingCoordinator->monotonicMilliseconds(
              request.rollingMonotonicMillisecondsForTesting)
          : 0;
      operationResources->rollingReservedTargetCandidates =
        operationResources->rollingAdaptiveTargetCandidates;
      operationResources->rollingHeadReservedCandidates =
        operationResources->rollingReservedTargetCandidates;
      operationResources->rollingPreparedReservedCandidates = 0;
      if (request.observeRollingSlotForTesting)
      {
        request.observeRollingSlotForTesting(
          operationResources->rollingHeadSlotSequence, QStringLiteral("reserved"));
        request.observeRollingSlotForTesting(
          operationResources->rollingHeadSlotSequence, QStringLiteral("validating"));
      }
      if (request.observeRollingSlotTargetForTesting)
      {
        request.observeRollingSlotTargetForTesting(
          operationResources->rollingHeadSlotSequence,
          operationResources->rollingReservedTargetCandidates);
      }
    }
  }
  if (!start.errorMessage.isEmpty() || start.runId <= 0)
  {
    result.errorMessage = start.errorMessage;
    return result;
  }
  runId = start.runId;
  // Capture the slot's immutable reservation before this local may advance
  // to a successor at a later Head commit boundary.
  exactPreparedRunId = runId;
  if (preparedRollingPass)
  {
    preparedStageOwner = dedup::PreparedStageRunMarkerOwner{
      runId, durableSession.sessionId, durableSession.generation, runId,
      QUuid::createUuid().toRfc4122()};
  }
  firstRunIdThisTake = runId;
  if (operationResources != nullptr)
  {
    if (tableSwapPublicationRequiredForTesting)
    {
      operationResources->tableSwapPublicationRunId = runId;
    }
    if (operationResources->firstRunIdInOperation <= 0)
    {
      operationResources->firstRunIdInOperation = runId;
    }
    firstRunIdThisTake = operationResources->firstRunIdInOperation;
  }
}
catch (const DbWriteCoordinator::Cancelled&)
{
  result.cancelled = true;
  return result;
}
catch (const std::exception& error)
{
  result.errorMessage = QString::fromUtf8(error.what());
  return result;
}
emitProgress(
  hashDuringDiscoveryActive
    ? QStringLiteral(
        "Discovering included scopes safely; cached index loaded; files are checked as they "
        "are found...")
    : QStringLiteral(
        "Discovering included scopes safely; cached index loaded; groups start after "
        "discovery..."),
  0,
  0);
  pendingStageRecords.reserve(kStageWriteBatchSize);
  pendingStageRowsByPathKey.reserve(kStageWriteBatchSize);
  durableFrontierDrained = rollingTerminalFinalizationPass;
if (operationResources != nullptr)
{
  operationResources->durableBreakdown->bindContext(
    durableSession.sessionId, request.context.dataEpoch, durableSession.generation);
}
  uniqueSlot = operationResources ? operationResources->durableBreakdown->beginUniqueSlot() : std::nullopt;
if (
  operationResources != nullptr
  && operationResources->durableProgressSessionId == durableSession.sessionId
  && operationResources->durableProgressGeneration == durableSession.generation
  && operationResources->durableProgressCache.has_value())
{
  cachedDurableProgress = operationResources->durableProgressCache;
  cachedDurableProgressCommittedAppendSequence =
    operationResources->durableProgressCommittedAppendSequence;
}
  durableAcceptedIds.reserve(dedup::kDiscoveryFileCommitBatchSize);
  durableRejectedIds.reserve(dedup::kDiscoveryFileCommitBatchSize);
if (preparedRollingPass && operationResources != nullptr)
{
  // Recovery owns only this slot's reserved prefix, not the much larger
  // discovery spool. Head does not need a second copy of these IDs.
  preparedLeaseRecoveryIds.reserve(static_cast<qsizetype>(qBound<qint64>(
    0, operationResources->rollingReservedTargetCandidates,
    dedup::kMaximumPendingDiscoveryFiles)));
}
cacheValidationRequeueAcceptedKeys.reserve(dedup::kDiscoveryFileCommitBatchSize);
cacheValidationRequeueRejectedKeys.reserve(dedup::kDiscoveryFileCommitBatchSize);
  return std::nullopt;
}

ScanResult PipelineSlotRunner::finalizeAndPublishSlot()
{
  const std::vector<dedup::AuthorizedScope>& authorizedScopes =
    authorizationSnapshot->authorizedScopes();
  const dedup::ScopeLikeFilter excludedScopeFilter =
    dedup::buildScopeLikeFilter(normalizedExcludedScopePrefixes, u"dir.dir_path");
  consistencyTraversalVolumeKeys = unsupportedConsistencyVolumeKeys;
if (!durableSession.created)
{
  consistencyTraversalVolumeKeys.unite(journalFallbackVolumeKeys);
}
if (!journalDeltaMode && durableFrontierDrained && !consistencyTraversalVolumeKeys.isEmpty())
{
  struct UnsupportedConsistencyStatus
  {
    bool startRequired = false;
    bool passActive = false;
    QSet<QByteArray> startRequiredVolumeKeys;
    QSet<QByteArray> passActiveVolumeKeys;
    QSet<QByteArray> completedVolumeKeys;
    QString errorMessage;
  };
  UnsupportedConsistencyStatus consistency;
  try
  {
    consistency =
      writeCoordinator
        ->submitCancellable(
          [sessionId = durableSession.sessionId,
            consistencyTraversalVolumeKeys = this->consistencyTraversalVolumeKeys](QSqlDatabase& writeDatabase) {
            UnsupportedConsistencyStatus status;
            QSqlQuery query(writeDatabase);
            query.prepare(QStringLiteral(
              "SELECT state FROM scan_discovery_volumes "
                "WHERE session_id = ? AND volume_key = ?"));
            for (const QByteArray& volumeKey : consistencyTraversalVolumeKeys)
            {
              query.bindValue(0, sessionId);
              query.bindValue(1, volumeKey);
              if (!query.exec() || !query.next())
              {
                status.errorMessage =
                  query.lastError().text().isEmpty()
                    ? QStringLiteral("A consistency-traversal volume lost its durable state.")
                    : query.lastError().text();
                return status;
              }
              const int state = query.value(0).toInt();
              if (state == 3)
              {
                status.completedVolumeKeys.insert(volumeKey);
              }
              else if (state == 1)
              {
                status.passActive = true;
                status.passActiveVolumeKeys.insert(volumeKey);
              }
              else
              {
                status.startRequired = true;
                status.startRequiredVolumeKeys.insert(volumeKey);
              }
              query.finish();
            }
            return status;
          },
          scanStopToken,
          DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
        .get();
  }
  catch (const DbWriteCoordinator::Cancelled&)
  {
    result.cancelled = true;
    return commitCancelledRun();
  }
  if (!consistency.errorMessage.isEmpty())
  {
    result.errorMessage = consistency.errorMessage;
    return result;
  }
  completedConsistencyVolumeKeys.unite(consistency.completedVolumeKeys);
  // A bounded durable continuation remains part of the same foreground
  // baseline operation.  `durableSession.created` is deliberately cleared
  // on the second take so startup recovery is not replayed, but that must
  // not turn an uninterrupted non-journal traversal into a user-visible
  // cancel/resume cycle before its required final consistency pass.
  const bool initialUninterruptedConsistencyPass =
    consistency.startRequired
    && (durableSession.created || baselineStartedWithinThisOperation);
  if (consistency.startRequired && !initialUninterruptedConsistencyPass)
  {
    try
    {
      const QString restartError =
        writeCoordinator
          ->submitCancellable(
            [sessionId = durableSession.sessionId,
             scopeSeeds = durableSeed.scopes,
             generation = durableSession.generation + 1,
             restartVolumeKeys = consistency.startRequiredVolumeKeys](
              QSqlDatabase& writeDatabase) {
              for (const dedup::DiscoveryScopeSeed& scope : scopeSeeds)
              {
                if (
                  scope.scopeKind != 0 || !scope.enabled
                  || !restartVolumeKeys.contains(scope.volumeKey))
                {
                  continue;
                }
                QString error;
                if (!dedup::DurableScanState::restartScope(
                      writeDatabase,
                      sessionId,
                      scope.ordinal,
                      generation,
                      scope.rootFileId,
                      scope.volumeKey,
                      &error))
                {
                  return error;
                }
              }
              QString stateError;
              if (!dedup::DurableScanState::setSessionState(
                    writeDatabase,
                    sessionId,
                    dedup::DiscoverySessionState::FallbackTraversal,
                    &stateError))
              {
                return stateError;
              }
              return QString{};
            },
            scanStopToken,
            DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
          .get();
      if (!restartError.isEmpty())
      {
        result.errorMessage = restartError;
        return result;
      }
    }
    catch (const DbWriteCoordinator::Cancelled&)
    {
      result.cancelled = true;
      return commitCancelledRun();
    }
    // This consistency restart advances the durable candidate-plan
    // generation while the same foreground pass continues.  Keep progress
    // generation-bound before emitting the continuation boundary.
    durableSession.generation = durableSession.generation + 1;
    successfulFilePruner->bind(durableSession.sessionId, durableSession.generation);
    result.candidatePlanGeneration = durableSession.generation;
    if (operationResources != nullptr)
    {
      operationResources->durableSession.generation = durableSession.generation;
      if (operationResources->forwardedDiscovery)
      {
        operationResources->forwardedDiscovery->bindContext(
          durableSession.sessionId, request.context.dataEpoch, durableSession.generation,
          durableSession.configurationDigest);
      }
    }
    result.kind = dedup::ScanKind::FallbackTraversal;
    result.phase = dedup::ScanPhase::FallbackTraversal;
    result.baselineCoverageComplete = false;
    result.committedResultsAvailable = true;
    if (!refreshDurableProgressForGeneration())
    {
      return result;
    }
    // The validated prefix above is already committed atomically and
    // restartScope has durably seeded the required full consistency
    // traversal. Keep both pieces in the same foreground user operation:
    // forcing a synthetic cancellation here made every resumed non-journal
    // scope stop after one 2,048-file prefix and required another click.
    // The next in-process take observes volume state 1 (pass active), drains
    // the reseeded root through the normal bounded frontier, and only then
    // permits the volume to claim complete coverage.
    result.automaticConsistencyContinuation = true;
    result.durableFrontierMorePending = true;
    durableFrontierHandedToContinuation = true;
    result.durableFrontierContinuationToken =
      QByteArrayLiteral("consistency:") + QByteArray::number(durableSession.sessionId) + ':'
      + QByteArray::number(result.processed);
    emitProgress(
      QStringLiteral(
        "Non-journal baseline saved. Starting the required final consistency pass..."),
      result.processed,
      result.total);
    return result;
  }

  if (consistency.passActive || initialUninterruptedConsistencyPass)
  {
    QSet<QByteArray> volumesToComplete = consistency.passActiveVolumeKeys;
    if (initialUninterruptedConsistencyPass)
    {
      volumesToComplete.unite(consistency.startRequiredVolumeKeys);
    }
    try
    {
      const QString completionError =
        writeCoordinator
          ->submitCancellable(
            [sessionId = durableSession.sessionId,
             volumesToComplete](QSqlDatabase& writeDatabase) {
              if (!writeDatabase.transaction())
              {
                return writeDatabase.lastError().text();
              }
              QSqlQuery query(writeDatabase);
              query.prepare(QStringLiteral(
                "UPDATE scan_discovery_volumes SET state = 3 "
                "WHERE session_id = ? AND volume_key = ? "
                "AND state IN (0, 1)"));
              for (const QByteArray& volumeKey : volumesToComplete)
              {
                query.bindValue(0, sessionId);
                query.bindValue(1, volumeKey);
                if (!query.exec() || query.numRowsAffected() != 1)
                {
                  const QString error =
                    query.lastError().text().isEmpty()
                      ? QStringLiteral("The consistency traversal lost its durable state.")
                      : query.lastError().text();
                  writeDatabase.rollback();
                  return error;
                }
                query.finish();
              }
              if (!writeDatabase.commit())
              {
                const QString error = writeDatabase.lastError().text();
                writeDatabase.rollback();
                return error;
              }
              return QString{};
            },
            scanStopToken,
            DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
          .get();
      if (!completionError.isEmpty())
      {
        result.errorMessage = completionError;
        return result;
      }
    }
    catch (const DbWriteCoordinator::Cancelled&)
    {
      result.cancelled = true;
      return commitCancelledRun();
    }
    completedConsistencyVolumeKeys.unite(volumesToComplete);
  }
}

// A non-journal consistency pass can be the last discovery-side fence for a
// newly-created session.  The earlier directory lease boundary quite
// correctly kept the plan open while that pass was pending; once the volume
// is durably complete, latch the membership counter before continuing into
// final publication. Validation may still have work left in the active
// queue, so this boundary remains independent from completeSession().
if (!journalDeltaMode && durableFrontierDrained && !candidatePlanClosed)
{
  if (!tryCloseCandidatePlan())
  {
    return result;
  }
}

if (journalDeltaMode)
{
  result.phase = dedup::ScanPhase::Finalizing;
  if (!journalCandidateIdsByPathKey.isEmpty()
      || (!journalLeaseIds.isEmpty() && (journalLeaseRunId != runId
        || journalAcceptedIds.size() + journalRejectedIds.size() != journalLeaseIds.size())))
  {
    result.errorMessage = QStringLiteral(
      "The journal page still owns unfinished validation work; its cursor was not advanced.");
    return result;
  }
  if (!flushStageWriteBatch())
  {
    return commitCancelledOrRollback();
  }
  for (const QString& upsertPath : std::as_const(journalDeltaUpsertPaths))
  {
    journalDeltaDeletePaths.removeAll(upsertPath);
  }
  try
  {
    JournalPageCommitEnvelope envelope;
    envelope.afterCommitted = makeDurableCompletionPublisher(durableAcceptedIds, durableRejectedIds, true);
    envelope.sessionId = durableSession.sessionId;
    envelope.candidatePlanIdentity = {
      .generation = durableSession.generation,
      .authorizationEpoch = request.context.dataEpoch,
      .configurationDigest = durableSession.configurationDigest,
    };
    envelope.databasePath = request.databasePath;
    envelope.checkpointScopeSetKey = scopeSetKey;
    envelope.fallbackVolumeKeys = journalFallbackVolumeKeys;
    envelope.queueIdsByVolume = journalQueueIdsByVolume;
    envelope.cursorByVolume = journalCursorByVolume;
    envelope.fenceByVolume = journalFenceByVolume;
    envelope.deletePathKeys = journalDeltaDeletePathKeys;
    envelope.upsertPathKeys = journalDeltaUpsertPathKeys;
    envelope.ledgerIdentityComplete = journalDeltaLedgerIdentityComplete;
    envelope.reconciliationMorePending = journalReconciliationMorePending;
    envelope.validation.runId = runId;
    envelope.validation.acceptedIds = durableAcceptedIds;
    envelope.validation.rejectedIds = durableRejectedIds;
    envelope.validation.journalIdentity = journalLeaseIdentity;
    envelope.validation.journalLeaseToken = journalLeaseToken;
    envelope.validation.acceptedJournalIds = journalAcceptedIds;
    envelope.validation.rejectedJournalIds = journalRejectedIds;
    envelope.validation.acceptedCacheRequeueKeys = cacheValidationRequeueAcceptedKeys;
    envelope.validation.rejectedCacheRequeueKeys = cacheValidationRequeueRejectedKeys;
    envelope.validation.deletePaths = journalDeltaDeletePaths;
    envelope.stopToken = scanStopToken;
    envelope.observeWalBoundary = request.observeJournalPageWalBoundaryForTesting;
    envelope.beforeCommit = request.beforeJournalPageCommitForTesting;
    envelope.afterAppliedBeforeCommit =
      request.afterJournalPageAppliedBeforeCommitForTesting;
    const JournalPageCommitResult committed =
      writeCoordinator
        ->submit(
          [envelope = std::move(envelope)](QSqlDatabase& writeDatabase) {
            return applyJournalPageCommit(writeDatabase, envelope);
          })
        .get();
    if (committed.pinnedReader)
    {
      // Nothing was applied and the lease guard returns this page for
      // retry. Mirror Head's resumable external-reader outcome, not an error.
      result.errorMessage.clear();
      result.terminationReason = dedup::ScanTerminationReason::PartialCoverageBlocked;
      result.baselineCoverageComplete = false;
      result.changedFilesPending = 1;
      result.waitReason = dedup::ScanWaitReason::ExternalDatabaseReaderRetry;
      result.waitDetail = QStringLiteral(
        "An external database reader prevented a safe checkpoint before this journal page "
        "could be saved. Previous committed progress is safe; close the reader and retry.");
      if (scanControl != nullptr)
      {
        scanControl->markPartialCoverageBlocked();
      }
      return result;
    }
    if (!committed.errorMessage.isEmpty())
    {
      result.errorMessage = committed.errorMessage;
      return result;
    }
    // The same transaction owns cache publication, lane settlement and the
    // journal cursor. A later diagnostic/pruning failure cannot return this
    // already-durable page to Pending.
    journalLeaseIds.clear();
    uniqueJournalKeysById.clear();
    journalAcceptedIds.clear();
    journalRejectedIds.clear();
    if (committed.candidatePlanInvalidated)
    {
      clearInvalidatedCandidatePlanProgress();
    }
    applyCommittedDurableFileDelta(durableAcceptedIds, durableRejectedIds, committed.directoryCompletions);
    if (committed.walBytesAfter >= dedup::kMaximumWalBytesBeforePassiveCheckpoint)
    {
      result.errorMessage = QStringLiteral(
        "The journal page reached %1 bytes of WAL after commit, at or above the %2-byte hard "
        "ceiling. Changes are durable; scanning stopped before applying another page.")
                              .arg(committed.walBytesAfter)
                              .arg(dedup::kMaximumWalBytesBeforePassiveCheckpoint);
      return result;
    }
    // The cursor/checkpoint and terminal queue states are now durable. Keep
    // queue history bounded with one short, keyed prune per volume. A prune
    // failure never rolls back the already committed scan page; it is
    // logged and retried by a later journal page/startup maintenance pass.
    for (auto cursor = journalCursorByVolume.cbegin();
         cursor != journalCursorByVolume.cend();
         ++cursor)
    {
      try
      {
        const auto pruned =
          writeCoordinator
            ->submit([sessionId = durableSession.sessionId,
                      volumeKey = cursor.key(),
                      cursorUsn = cursor.value()](QSqlDatabase& writeDatabase) {
              QString error;
              return dedup::DurableScanState::pruneJournalQueue(
                writeDatabase,
                sessionId,
                volumeKey,
                cursorUsn,
                512,
                &error);
            })
            .get();
        if (!pruned.has_value())
        {
          qCWarning(dedup::diagnostics::scan).noquote()
            << QStringLiteral("Journal queue pruning deferred for volume %1.")
                 .arg(QString::fromLatin1(cursor.key().toHex()));
        }
      }
      catch (const std::exception& error)
      {
        qCWarning(dedup::diagnostics::scan).noquote()
          << QStringLiteral("Journal queue pruning failed after commit: %1")
               .arg(QString::fromUtf8(error.what()));
      }
    }
    durableAcceptedIds.clear();
    durableRejectedIds.clear();
    for (const QByteArray& key : cacheValidationRequeueAcceptedKeys)
    {
      cacheValidationRequeueLeasedKeys.remove(key);
    }
    for (const QByteArray& key : cacheValidationRequeueRejectedKeys)
    {
      cacheValidationRequeueLeasedKeys.remove(key);
    }
    cacheValidationRequeueAcceptedKeys.clear();
    cacheValidationRequeueRejectedKeys.clear();
    publicationCommitted = true;
    if (tableSwapPublicationRequiredForTesting && operationResources != nullptr)
    {
      operationResources->tableSwapPublicationRunId = 0;
    }
    result.committedFileResults =
      committed.mergedRows
          > std::numeric_limits<qint64>::max() - result.committedFileResults
        ? std::numeric_limits<qint64>::max()
        : result.committedFileResults + committed.mergedRows;
    result.phase = dedup::ScanPhase::Idle;
     result.baselineCoverageComplete =
       journalFallbackVolumeKeys.isEmpty()
       && (durableSession.coverage == dedup::DiscoveryCoverageState::Complete
           || (journalReconciliationActive && !journalReconciliationMorePending));
     result.committedResultsAvailable = true;
     result.changedFilesProcessed = static_cast<qint64>(resolvedJournalChanges.size());
     result.changedFilesPending = journalReconciliationMorePending ? 1 : 0;
     result.journalReconciliationMorePending =
       journalReconciliationActive && journalReconciliationMorePending;
     if (result.journalReconciliationMorePending)
     {
       result.journalContinuationToken = journalContinuationToken(journalBaselines);
     }
     // Reclaim terminal frontier rows through post-terminal idle maintenance.
     // Publication must not wait for an arbitrarily large cleanup backlog.
     if (const auto finalProgress = durableProgress(true))
     {
       result.directoriesCompleted = finalProgress->directoriesCompleted;
       result.directoriesPending = finalProgress->directoriesPending;
       result.directoriesSnapshotAuthoritative = true;
       // The applied change queue can be pruned before this authoritative
       // frontier refresh.  Preserve the current page's coalesced change
       // count instead of replacing it with the now-empty durable queue.
       result.changedFilesProcessed =
         qMax(result.changedFilesProcessed, finalProgress->changedFilesProcessed);
       result.changedFilesPending = finalProgress->changedFilesPending;
       applyDetailedDurableProgress(*finalProgress);
     }
     emitProgress(
       journalReconciliationMorePending
         ? QStringLiteral("Journal page applied. More changes remain.")
         : QStringLiteral("Changes applied."),
       result.processed,
       result.total);
     qCInfo(dedup::diagnostics::scan).noquote()
       << QStringLiteral("journal_delta_result session=%1 resolved=%2 durable=%3 more=%4")
            .arg(durableSession.sessionId)
            .arg(resolvedJournalChanges.size())
            .arg(result.changedFilesProcessed)
            .arg(result.journalReconciliationMorePending ? 1 : 0);
    return result;
  }
  catch (const DbWriteCoordinator::Cancelled&)
  {
    result.cancelled = true;
    return commitCancelledRun();
  }
  catch (const std::exception& error)
  {
    result.errorMessage = QString::fromUtf8(error.what());
    return result;
  }
}

if (!durableFrontierDrained)
{
  result.phase = result.kind == dedup::ScanKind::FallbackTraversal
                   ? dedup::ScanPhase::FallbackTraversal
                   : dedup::ScanPhase::BaselineHashing;
  result.baselineCoverageComplete = false;
  result.committedResultsAvailable = !tableSwapPublicationRequiredForTesting;
  const bool transactionallyAdvanced = result.processed > 0;
  const auto discoveryAcknowledgementPending = [&]() {
    const DurableDiscoveryProducer::ProducerSnapshot producerSnapshot =
      durableDiscoveryProducerOwner->snapshot();
    return producerSnapshot.hasPendingWork
           && (producerSnapshot.serviceRunning
               || producerSnapshot.pendingAppendCount > 0
               || producerSnapshot.pendingDirectoryCompletion
               || producerSnapshot.pendingDirectoryLease);
  };
  if (!transactionallyAdvanced && discoveryAcknowledgementPending())
  {
    // An aggregate queued behind a discovery transaction already includes
    // its rows. Reap its acknowledgement first, or the next pump would add
    // those rows to the refreshed cache a second time. Poll only a bounded
    // producer quantum here; an unfinished writer keeps its continuation.
    if (!pumpDurableDiscovery(1, true))
    {
      return result;
    }
  }
  // A completed bounded batch is itself a durable continuation proof. Even
  // when it drains the currently promoted queue, the retained directory
  // counters tell the next take to enumerate more frontier work without a
  // session-wide aggregate scan. A no-file settle take performs the
  // authoritative refresh needed to detect true completion. A retained
  // filesPending estimate is not proof of movement in this take: using it
  // here can perpetuate empty validation slots after the real queue drains.
  const auto continuationProgress = durableProgress(
    !transactionallyAdvanced && !discoveryAcknowledgementPending());
  if (!continuationProgress)
  {
    if (!result.cancelled)
    {
      result.errorMessage =
        QStringLiteral("Durable discovery progress could not be loaded after batch commit.");
    }
    return result;
  }
  result.directoriesCompleted = continuationProgress->directoriesCompleted;
  result.directoriesPending = continuationProgress->directoriesPending;
  result.directoriesSnapshotAuthoritative = true;
  applyDetailedDurableProgress(*continuationProgress);
  const qint64 actionableDirectories =
    continuationProgress->directoriesPending;
  if (!transactionallyAdvanced)
  {
    qCInfo(dedup::diagnostics::scan).noquote()
      << QStringLiteral(
           "empty_frontier_boundary session=%1 directories_pending=%2 files_pending=%3 "
           "directories_completed=%4 files_processed=%5 producer_pending=%6")
           .arg(durableSession.sessionId)
           .arg(actionableDirectories)
           .arg(continuationProgress->filesPending)
           .arg(continuationProgress->directoriesCompleted)
           .arg(continuationProgress->filesProcessed)
           .arg(durableDiscoveryProducerOwner->snapshot().hasPendingWork);
  }
  if (actionableDirectories > 0 || continuationProgress->filesPending > 0)
  {
    result.durableFrontierMorePending = true;
    durableFrontierHandedToContinuation = true;
    result.durableFrontierContinuationToken =
      QByteArray::number(continuationProgress->directoriesCompleted) + ':'
      + QByteArray::number(actionableDirectories) + ':'
      + QByteArray::number(continuationProgress->filesProcessed) + ':'
      + QByteArray::number(continuationProgress->filesPending);
    emitProgress(
      QStringLiteral("Validated batch committed. Continuing durable scan..."),
      result.processed,
      result.total);
    return result;
  }
  if (
    continuationProgress->directoriesRejected > 0 || result.skippedDirectories > 0
    || result.skippedInvalidEntries > 0)
  {
    // Terminal discovery rejections intentionally preserve partial
    // coverage and require an explicit retry/configuration decision. They
    // are not a frontier-settlement pass.
    result.cancelled = false;
    result.terminationReason = dedup::ScanTerminationReason::PartialCoverage;
    if (scanControl != nullptr)
    {
      scanControl->markPartialCoverage();
    }
    result.baselineCoverageComplete = false;
    result.committedResultsAvailable = true;
    result.durableFrontierMorePending = false;
    return result;
  }
  if (!preparedRollingPass && !journalDeltaMode
      && !durableDiscoveryProducerOwner->snapshot().hasPendingWork)
  {
    // Jobs parked on a durably deferred volume are never leased by an
    // ordinary take. When they are all that remains, end with the same
    // deferred-coverage outcome as the pass that deferred the volume rather
    // than repeating empty settle passes until the no-progress guard fails
    // the scan (for example on a plain Resume after a deferral).
    try
    {
      const auto deferredOnly =
        writeCoordinator
          ->submitCancellable(
            [sessionId = durableSession.sessionId](QSqlDatabase& writeDatabase) {
              QString error;
              return std::pair{
                dedup::DurableScanState::onlyDeferredVolumeWorkRemains(
                  writeDatabase, sessionId, &error),
                error};
            },
            scanStopToken,
            DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
          .get();
      if (!deferredOnly.second.isEmpty() || !deferredOnly.first.has_value())
      {
        result.errorMessage = deferredOnly.second.isEmpty()
          ? QStringLiteral("The deferred-volume frontier could not be verified.")
          : deferredOnly.second;
        return result;
      }
      if (*deferredOnly.first)
      {
        settleAsSlowVolumeDeferred();
        result.durableFrontierMorePending = false;
        result.durableFrontierContinuationToken.clear();
        return result;
      }
    }
    catch (const DbWriteCoordinator::Cancelled&)
    {
      result.cancelled = true;
      return commitCancelledRun();
    }
    catch (const std::exception& error)
    {
      result.errorMessage = QString::fromUtf8(error.what());
      return result;
    }
  }
  if (!preparedRollingPass && operationResources != nullptr
      && !durableDiscoveryProducerOwner->snapshot().hasPendingWork)
  {
    // An actor's FrontierDrained notification can be consumed while the
    // cached file counters still include a just-published Prepared prefix.
    // The conservative pre-validation hint then becomes false again. An
    // empty authoritative settle pass must promote a fresh indexed proof
    // to the foreground finalization fence, not repeat the same :settle
    // token indefinitely. Never derive completion from telemetry alone or
    // let Prepared own the filesystem/journal consistency fence.
    try
    {
      const auto terminalProof =
        writeCoordinator
          ->submitCancellable(
            [sessionId = durableSession.sessionId](QSqlDatabase& writeDatabase) {
              QString error;
              return std::pair{
                dedup::DurableScanState::outstandingWork(writeDatabase, sessionId, &error),
                error};
            },
            scanStopToken,
            DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
          .get();
      if (!terminalProof.second.isEmpty() || !terminalProof.first.has_value())
      {
        result.errorMessage = terminalProof.second.isEmpty()
          ? QStringLiteral("The settled durable frontier could not be verified.")
          : terminalProof.second;
        return result;
      }
      if (!terminalProof.first->any()
          && !durableDiscoveryProducerOwner->snapshot().hasPendingWork)
      {
        operationResources->rollingTerminalFinalizationPending = true;
        result.durableFrontierMorePending = true;
        durableFrontierHandedToContinuation = true;
        result.durableFrontierContinuationToken =
          QByteArrayLiteral("rolling-finalize:")
          + QByteArray::number(operationResources->rollingHeadSlotSequence);
        return result;
      }
    }
    catch (const DbWriteCoordinator::Cancelled&)
    {
      result.cancelled = true;
      return commitCancelledRun();
    }
    catch (const std::exception& error)
    {
      result.errorMessage = QString::fromUtf8(error.what());
      return result;
    }
  }
  // The take can reach its candidate watermark while enumerating the last
  // directory. After those candidates are consumed the authoritative
  // frontier is empty even though the pre-validation snapshot said it was
  // not drained. Cross the transaction boundary once more so finalization
  // starts from a pass that observed the empty frontier itself.
  result.durableFrontierMorePending = true;
  durableFrontierHandedToContinuation = true;
  result.durableFrontierContinuationToken =
    QByteArray::number(continuationProgress->directoriesCompleted) + ':'
    + QByteArray::number(continuationProgress->filesProcessed) + ":settle";
  emitProgress(
    QStringLiteral("Validated batch committed. Confirming the durable frontier..."),
    result.processed,
    result.total);
  return result;
}

const bool baselineHasJournalVolumes = !journalBaselines.isEmpty();
  finalFenceCaptureRetryRequired = false;
if (operationResources != nullptr
    && operationResources->durableSessionCreatedInOperation)
{
  for (const ScanJournalBaseline& baseline : std::as_const(journalBaselines))
  {
    if (journalFallbackVolumeKeys.contains(baseline.durableVolumeKey))
    {
      initialJournalReconciliationVolumeKeys.insert(baseline.durableVolumeKey);
    }
  }
}
  completedJournalFallbackVolumeKeys = completedConsistencyVolumeKeys;
completedJournalFallbackVolumeKeys.intersect(journalFallbackVolumeKeys);
completedJournalFallbackVolumeKeys.unite(localizedJournalFallbackVolumeKeys);
if (!journalBaselines.isEmpty())
{
  result.phase = dedup::ScanPhase::JournalReconciliation;
  QSet<QByteArray> failedFinalFenceVolumeKeys;
  for (ScanJournalBaseline& baseline : journalBaselines)
  {
    if (cancellationRequested())
    {
      result.cancelled = true;
      return commitCancelledRun();
    }
    BoundedUsnResult finalFence = executeScheduledUsn(
      workScheduler,
      operationHandleBudget,
      baseline.schedulerScopeIndex,
      boundedUsnOptions(),
      makeUsnQueryRequest(dedup::nativePath(baseline.representativeScope)));
    auto* queriedFence = std::get_if<UsnQueryResult>(&finalFence.value);
    if (
      finalFence.cancelled() || cancellationRequested()
      || (queriedFence != nullptr && !*queriedFence
          && queriedFence->error().code == dedup::UsnJournalErrorCode::Cancelled))
    {
      result.cancelled = true;
      return commitCancelledRun();
    }
    if (!finalFence.completed() || queriedFence == nullptr || !*queriedFence)
    {
      failedFinalFenceVolumeKeys.insert(baseline.durableVolumeKey);
      continue;
    }
    if (
      queriedFence->value().volumeSerial != baseline.state.volumeSerial
      || queriedFence->value().journalId != baseline.state.journalId
      || !dedup::UsnJournal::validateCheckpoint(
        queriedFence->value(),
        dedup::UsnCheckpoint{baseline.state.journalId, baseline.cursorUsn}))
    {
      failedFinalFenceVolumeKeys.insert(baseline.durableVolumeKey);
      continue;
    }
    baseline.state = queriedFence->value();
    QString witnessError;
    const auto materializationWitness =
      dedup::DurableScanState::loadJournalMaterializationWitness(
        db, durableSession.sessionId, baseline.durableVolumeKey, &witnessError);
    if (!witnessError.isEmpty())
    {
      result.errorMessage = witnessError;
      return result;
    }
    if (materializationWitness)
    {
      if (materializationWitness->generation != durableSession.generation
          || materializationWitness->authorizationEpoch != request.context.dataEpoch
          || materializationWitness->configurationDigest != durableSession.configurationDigest)
      {
        result.cancelled = true;
        return commitCancelledRun();
      }
      if (materializationWitness->volumeSerial != dedup::volumeSerialBytes(baseline.state.volumeSerial)
          || materializationWitness->journalId != dedup::volumeSerialBytes(baseline.state.journalId)
          || materializationWitness->fixedFenceUsn < baseline.cursorUsn
          || materializationWitness->fixedFenceUsn > baseline.state.nextUsn)
      {
        failedFinalFenceVolumeKeys.insert(baseline.durableVolumeKey);
        continue;
      }
      baseline.fenceUsn = materializationWitness->fixedFenceUsn;
      frozenJournalFenceVolumeKeys.insert(baseline.durableVolumeKey);
      if (baseline.cursorUsn < baseline.fenceUsn)
      {
        // A resumed fallback is not proof that changes in the independently
        // captured interval have been applied. Preserve its J0 until the
        // normal atomic journal publication owns those obligations.
        initialJournalReconciliationVolumeKeys.insert(baseline.durableVolumeKey);
      }
    }
    // One volume's fallback must not extend another volume's captured J1.
    // The refreshed head only proves identity/retention for a volume that
    // already owns a durable interval. Newly traversed fallback volumes
    // still capture their own final endpoint here.
    if (!materializationWitness
        && (!frozenJournalFenceVolumeKeys.contains(baseline.durableVolumeKey)
            || journalFallbackVolumeKeys.contains(baseline.durableVolumeKey)))
    {
      baseline.fenceUsn = baseline.state.nextUsn;
    }
  }
  if (!failedFinalFenceVolumeKeys.isEmpty())
  {
    // Keep the independently captured J0 checkpoint and publish only
    // partial coverage.  The next bounded pass retries the final fence; it
    // must never complete the session against a stale fence.
    finalFenceCaptureRetryRequired = true;
    for (const QByteArray& volumeKey : std::as_const(failedFinalFenceVolumeKeys))
    {
      journalFastPathAvailable = false;
      journalFallbackVolumeKeys.insert(volumeKey);
      journalFallbackReasons.insert(
        volumeKey,
         QStringLiteral("The final USN journal fence could not be captured with the application token; retrying."));
    }
  }
  completedJournalFallbackVolumeKeys.subtract(failedFinalFenceVolumeKeys);
  for (const QByteArray& volumeKey : std::as_const(completedJournalFallbackVolumeKeys))
  {
    journalFallbackVolumeKeys.remove(volumeKey);
    journalFallbackReasons.remove(volumeKey);
  }
  if (journalFallbackVolumeKeys.isEmpty())
  {
    journalFastPathAvailable = true;
  }
}
if (result.cancelled || abortFinalizationIfCancelled())
{
  return commitCancelledOrRollback();
}

// Production tails have already crossed the atomic row/frontier boundary
// above. Keep the table-swap publication seam isolated to tests that
// explicitly request it through publication hooks.
if (
  tableSwapPublicationRequiredForTesting
  && (!flushStageWriteBatch() || !flushDurableFileStates()))
{
  return commitCancelledOrRollback();
}
if (abortFinalizationIfCancelled())
{
  return commitCancelledOrRollback();
}
if (!tableSwapPublicationRequiredForTesting && !currentRunAlreadyFinalized)
{
  if (!commitProgressiveBatch(false, false))
  {
    return commitCancelledOrRollback();
  }
  if (preparedSuccessorPending)
  {
    if (servicePreparedDiscoveryWhileWaiting
        && !servicePreparedDiscoveryWhileWaiting())
    {
      return result;
    }
    return result;
  }
}

if (!tableSwapPublicationRequiredForTesting)
{
  result.phase = dedup::ScanPhase::Finalizing;
  if (!currentRunAlreadyFinalized)
  {
    try
    {
      struct DirectMergeResult
      {
        qint64 committedRows = 0;
        QString errorMessage;
      };
      const DirectMergeResult merged =
        writeCoordinator
          ->submitCancellable(
            [runId = this->runId, databasePath = request.databasePath](QSqlDatabase& writeDatabase) {
              DirectMergeResult value;
              const QString markerError = markStagedRunPartial(writeDatabase, runId);
              if (!markerError.isEmpty())
              {
                value.errorMessage = markerError;
                return value;
              }
              while (true)
              {
                QString storageError;
                if (!dedup::DurableScanState::maintainStorageReserve(
                      databasePath,
                      2LL * 1024LL * 1024LL,
                      nullptr,
                      &storageError))
                {
                  value.errorMessage = storageError;
                  return value;
                }
                const PartialMergeBatchResult batch =
                  mergePartialStagedRunAtomically(writeDatabase, runId, 256);
                if (!batch.errorMessage.isEmpty())
                {
                  value.errorMessage = batch.errorMessage;
                  return value;
                }
                value.committedRows =
                  batch.persistedRows > std::numeric_limits<qint64>::max() - value.committedRows
                    ? std::numeric_limits<qint64>::max()
                    : value.committedRows + batch.persistedRows;
                if (batch.state == StagedRunCleanupBatchState::Done)
                {
                  return value;
                }
              }
            },
            scanStopToken,
            DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
          .get();
      if (!merged.errorMessage.isEmpty())
      {
        result.errorMessage = merged.errorMessage;
        return result;
      }
      result.committedFileResults =
        merged.committedRows
            > std::numeric_limits<qint64>::max() - result.committedFileResults
          ? std::numeric_limits<qint64>::max()
          : result.committedFileResults + merged.committedRows;
    }
    catch (const DbWriteCoordinator::Cancelled&)
    {
      result.cancelled = true;
      return result;
    }
  }
  publicationCommitted = true;
  result.committedResultsAvailable = true;

  const auto deleteStaleRows =
    [&](const dedup::ScopeLikeFilter& includedFilter,
        const QString& extraPredicate,
        const QVariantList& extraValues) -> bool {
    if (includedFilter.clause.isEmpty())
    {
      return true;
    }
    qint64 deleteCursor = 0;
    while (!cancellationRequested())
    {
      struct DeleteBatchResult
      {
        int rows = 0;
        qint64 cursor = 0;
        QString errorMessage;
      };
      DeleteBatchResult deleted;
      try
      {
        deleted =
          writeCoordinator
            ->submitCancellable(
              [includedFilter,
               extraPredicate,
               extraValues,
               deleteCursor,
               databasePath = request.databasePath](QSqlDatabase& writeDatabase) {
                DeleteBatchResult value;
                QString storageError;
                if (!dedup::DurableScanState::maintainStorageReserve(
                      databasePath,
                      512LL * 1024LL,
                      nullptr,
                      &storageError))
                {
                  value.errorMessage = storageError;
                  return value;
                }
                if (!writeDatabase.transaction())
                {
                  value.errorMessage = writeDatabase.lastError().text();
                  return value;
                }
                QString predicate = QStringLiteral("(") + includedFilter.clause
                                    + QStringLiteral(")");
                if (!extraPredicate.isEmpty())
                {
                  predicate += QStringLiteral(" AND (") + extraPredicate + QStringLiteral(")");
                }
                QSqlQuery selectRows(writeDatabase);
                selectRows.prepare(
                  QStringLiteral(
                    "SELECT files.file_id FROM files "
                    "JOIN file_directories AS dir ON dir.dir_id = files.dir_id "
                    "WHERE files.file_id > ? AND ")
                  + predicate + QStringLiteral(" ORDER BY files.file_id LIMIT 512"));
                int bindIndex = 0;
                selectRows.bindValue(bindIndex++, deleteCursor);
                bindValues(selectRows, &bindIndex, includedFilter.values);
                bindValues(selectRows, &bindIndex, extraValues);
                if (!selectRows.exec())
                {
                  value.errorMessage = selectRows.lastError().text();
                  writeDatabase.rollback();
                  return value;
                }
                QVector<qint64> rowIds;
                rowIds.reserve(512);
                while (selectRows.next())
                {
                  rowIds.push_back(selectRows.value(0).toLongLong());
                }
                if (selectRows.lastError().isValid())
                {
                  value.errorMessage = selectRows.lastError().text();
                  writeDatabase.rollback();
                  return value;
                }
                if (!rowIds.isEmpty())
                {
                  value.cursor = rowIds.constLast();
                  QSqlQuery deleteRows(writeDatabase);
                  deleteRows.prepare(
                    QStringLiteral("DELETE FROM files WHERE file_id IN (")
                    + partialSqlPlaceholders(rowIds.size()) + QLatin1Char(')'));
                  for (int index = 0; index < rowIds.size(); ++index)
                  {
                    deleteRows.bindValue(index, rowIds.at(index));
                  }
                  if (!deleteRows.exec() || deleteRows.numRowsAffected() != rowIds.size())
                  {
                    value.errorMessage =
                      deleteRows.lastError().text().isEmpty()
                        ? QStringLiteral("The bounded stale-row batch changed unexpectedly.")
                        : deleteRows.lastError().text();
                    writeDatabase.rollback();
                    return value;
                  }
                }
                value.rows = rowIds.size();
                if (!writeDatabase.commit())
                {
                  value.errorMessage = writeDatabase.lastError().text();
                  writeDatabase.rollback();
                }
                return value;
              },
              scanStopToken,
              DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
            .get();
      }
      catch (const DbWriteCoordinator::Cancelled&)
      {
        result.cancelled = true;
        return false;
      }
      if (!deleted.errorMessage.isEmpty())
      {
        result.errorMessage = deleted.errorMessage;
        return false;
      }
      if (deleted.rows < 512)
      {
        return true;
      }
      deleteCursor = deleted.cursor;
    }
    result.cancelled = true;
    return false;
  };

  QSet<QByteArray> consistencyStaleVolumeKeys = completedConsistencyVolumeKeys;
  consistencyStaleVolumeKeys.subtract(localizedJournalFallbackVolumeKeys);
  QVector<qint64> consistencyVolumeSerials;
  consistencyVolumeSerials.reserve(consistencyStaleVolumeKeys.size());
  for (const QByteArray& volumeKey : std::as_const(consistencyStaleVolumeKeys))
  {
    std::uint64_t volumeSerial = 0;
    if (!dedup::volumeSerialFromBytes(volumeKey, &volumeSerial))
    {
      result.errorMessage =
        QStringLiteral("A completed consistency traversal had an invalid volume identity.");
      return result;
    }
    consistencyVolumeSerials.push_back(dedup::unsignedIdentityValueToSqlInteger(volumeSerial));
  }
  std::sort(consistencyVolumeSerials.begin(), consistencyVolumeSerials.end());

  const bool deletePriorSessionStaleRows = !localizedJournalFallback;
  const bool deleteConsistencyStaleRows = !consistencyVolumeSerials.isEmpty();
  if (deletePriorSessionStaleRows || deleteConsistencyStaleRows)
  {
    QString stalePredicate =
      QStringLiteral("(") + mediaWhereClause(request.mediaMode)
      + QStringLiteral(") AND last_seen_run < ? AND ");
    QVariantList staleValues{firstRunIdThisTake};
    if (deletePriorSessionStaleRows && deleteConsistencyStaleRows)
    {
      stalePredicate +=
        QStringLiteral("(discovery_session_id <> ? OR (discovery_session_id = ? "
                       "AND volume_serial IN (")
        + partialSqlPlaceholders(consistencyVolumeSerials.size())
        + QStringLiteral(")))");
      staleValues.push_back(durableSession.sessionId);
      staleValues.push_back(durableSession.sessionId);
      for (const qint64 volumeSerial : std::as_const(consistencyVolumeSerials))
      {
        staleValues.push_back(volumeSerial);
      }
    }
    else if (deletePriorSessionStaleRows)
    {
      stalePredicate += QStringLiteral("discovery_session_id <> ?");
      staleValues.push_back(durableSession.sessionId);
    }
    else
    {
      stalePredicate +=
        QStringLiteral("discovery_session_id = ? AND volume_serial IN (")
        + partialSqlPlaceholders(consistencyVolumeSerials.size()) + QLatin1Char(')');
      staleValues.push_back(durableSession.sessionId);
      for (const qint64 volumeSerial : std::as_const(consistencyVolumeSerials))
      {
        staleValues.push_back(volumeSerial);
      }
    }
    if (!deleteStaleRows(publicationScopeFilter, stalePredicate, staleValues))
    {
      return result;
    }
  }
  if (abortFinalizationIfCancelled())
  {
    return result;
  }

  try
  {
    const QString finalStateError =
      writeCoordinator
        ->submitCancellable(
          [sessionId = durableSession.sessionId,
           baselineHasJournalVolumes,
           finalBaselines = journalBaselines,
           fallbackVolumeKeys = journalFallbackVolumeKeys,
           completedFallbackVolumeKeys = completedJournalFallbackVolumeKeys,
           initialJournalReconciliationVolumeKeys = this->initialJournalReconciliationVolumeKeys,
           checkpointScopeSetKey = scopeSetKey,
           completedRunId = runId,
           firstRunId = firstRunIdThisTake](QSqlDatabase& writeDatabase) {
            if (!writeDatabase.transaction())
            {
              return writeDatabase.lastError().text();
            }
            const auto rollbackFinal = [&](const QString& error) {
              writeDatabase.rollback();
              return error;
            };
            if (baselineHasJournalVolumes)
            {
              QSqlQuery session(writeDatabase);
              session.prepare(QStringLiteral(
                "UPDATE scan_discovery_sessions SET state = 2, coverage_state = 0, "
                "completed_ms = NULL, updated_ms = ? WHERE id = ?"));
              session.bindValue(0, QDateTime::currentMSecsSinceEpoch());
              session.bindValue(1, sessionId);
              if (!session.exec() || session.numRowsAffected() != 1)
              {
                return rollbackFinal(session.lastError().text());
              }
              QSqlQuery volume(writeDatabase);
              for (const ScanJournalBaseline& baseline : finalBaselines)
              {
                const QByteArray volumeKey = baseline.durableVolumeKey;
                const bool preserveInitialJournalCheckpoint =
                  initialJournalReconciliationVolumeKeys.contains(volumeKey);
                const bool completedFallback =
                  !preserveInitialJournalCheckpoint
                  && completedFallbackVolumeKeys.contains(volumeKey);
                const bool restartedJournal =
                  preserveInitialJournalCheckpoint || fallbackVolumeKeys.contains(volumeKey);
                volume.prepare(
                  completedFallback
                    ? QStringLiteral(
                        "UPDATE scan_discovery_volumes SET volume_serial = ?, journal_id = ?, "
                        "cursor_usn = ?, fence_usn = ?, state = 2 "
                        "WHERE session_id = ? AND volume_key = ? AND journal_supported = 1")
                  : restartedJournal
                    ? QStringLiteral(
                        "UPDATE scan_discovery_volumes SET volume_serial = ?, journal_id = ?, "
                        "cursor_usn = ?, fence_usn = ?, state = 2 "
                        "WHERE session_id = ? AND volume_key = ? AND journal_supported = 1")
                    : QStringLiteral(
                        "UPDATE scan_discovery_volumes SET fence_usn = ?, state = 2 "
                        "WHERE session_id = ? AND volume_key = ? AND journal_supported = 1 "
                        "AND cursor_usn <= ?"));
                int bindIndex = 0;
                if (completedFallback)
                {
                  volume.bindValue(
                    bindIndex++, dedup::volumeSerialBytes(baseline.state.volumeSerial));
                  volume.bindValue(
                    bindIndex++, dedup::volumeSerialBytes(baseline.state.journalId));
                  volume.bindValue(bindIndex++, baseline.fenceUsn);
                  volume.bindValue(bindIndex++, baseline.fenceUsn);
                  volume.bindValue(bindIndex++, sessionId);
                  volume.bindValue(bindIndex++, volumeKey);
                }
                else if (restartedJournal)
                {
                  volume.bindValue(
                    bindIndex++, dedup::volumeSerialBytes(baseline.state.volumeSerial));
                  volume.bindValue(
                    bindIndex++, dedup::volumeSerialBytes(baseline.state.journalId));
                  volume.bindValue(bindIndex++, baseline.cursorUsn);
                  volume.bindValue(bindIndex++, baseline.fenceUsn);
                  volume.bindValue(bindIndex++, sessionId);
                  volume.bindValue(bindIndex++, volumeKey);
                }
                else
                {
                  volume.bindValue(bindIndex++, baseline.fenceUsn);
                  volume.bindValue(bindIndex++, sessionId);
                  volume.bindValue(bindIndex++, volumeKey);
                  volume.bindValue(bindIndex++, baseline.fenceUsn);
                }
                if (!volume.exec() || volume.numRowsAffected() != 1)
                {
                  return rollbackFinal(
                    volume.lastError().text().isEmpty()
                      ? QStringLiteral("The final journal fence could not be installed.")
                      : volume.lastError().text());
                }
                volume.finish();
              }
              // An empty rolling successor is deliberately deleted by
              // mergePartialStagedRunAtomically().  The run id captured by
              // this final fence can therefore refer to a run which no
              // longer exists, even though an earlier run in this same
              // operation has already published rows.  Do not violate the
              // scan_volume_journals FK (or borrow an unrelated historical
              // run); select only a finished run from this operation.
              qint64 journalCompletedRunId = 0;
              QSqlQuery currentCompletedRun(writeDatabase);
              if (!currentCompletedRun.prepare(QStringLiteral(
                    "SELECT id FROM scan_runs WHERE id = ? AND finished_ms > 0 LIMIT 1")))
              {
                return rollbackFinal(currentCompletedRun.lastError().text());
              }
              currentCompletedRun.bindValue(0, completedRunId);
              if (!currentCompletedRun.exec())
              {
                return rollbackFinal(currentCompletedRun.lastError().text());
              }
              if (currentCompletedRun.next())
              {
                journalCompletedRunId = currentCompletedRun.value(0).toLongLong();
              }
              currentCompletedRun.finish();

              if (journalCompletedRunId <= 0 && firstRunId > 0
                  && completedRunId >= firstRunId)
              {
                QSqlQuery priorCompletedRun(writeDatabase);
                if (!priorCompletedRun.prepare(QStringLiteral(
                      "SELECT id FROM scan_runs WHERE id >= ? AND id <= ? "
                      "AND finished_ms > 0 ORDER BY id DESC LIMIT 1")))
                {
                  return rollbackFinal(priorCompletedRun.lastError().text());
                }
                priorCompletedRun.bindValue(0, firstRunId);
                priorCompletedRun.bindValue(1, completedRunId);
                if (!priorCompletedRun.exec())
                {
                  return rollbackFinal(priorCompletedRun.lastError().text());
                }
                if (priorCompletedRun.next())
                {
                  journalCompletedRunId = priorCompletedRun.value(0).toLongLong();
                }
                priorCompletedRun.finish();
              }

              // If this operation has not published a finished run yet,
              // leave any existing volume-journal checkpoint untouched.  The
              // discovery-session fence above remains authoritative and a
              // later scan can safely fall back to a fresh journal baseline.
              if (journalCompletedRunId <= 0)
              {
                qCWarning(dedup::diagnostics::scan).noquote()
                  << QStringLiteral(
                       "Skipping volume journal checkpoint: no finished scan run exists "
                       "for operation range %1..%2.")
                       .arg(firstRunId)
                       .arg(completedRunId);
              }
              else
              {
                QSqlQuery volumeJournalCheckpoint(writeDatabase);
                if (!volumeJournalCheckpoint.prepare(QStringLiteral(
                      "INSERT INTO scan_volume_journals("
                      "volume_key, scope_set_key, volume_serial, journal_id, next_usn, "
                      "completed_run, updated_ms) VALUES(?, ?, ?, ?, ?, ?, ?) "
                      "ON CONFLICT(volume_key, scope_set_key) DO UPDATE SET "
                      "volume_serial = excluded.volume_serial, "
                      "journal_id = excluded.journal_id, "
                      "next_usn = excluded.next_usn, "
                      "completed_run = excluded.completed_run, "
                      "updated_ms = excluded.updated_ms")))
                {
                  return rollbackFinal(volumeJournalCheckpoint.lastError().text());
                }
                for (const ScanJournalBaseline& baseline : finalBaselines)
                {
                  const bool preserveInitialJournalCheckpoint =
                    initialJournalReconciliationVolumeKeys.contains(
                      baseline.durableVolumeKey);
                  const bool completedFallback =
                    !preserveInitialJournalCheckpoint
                    && completedFallbackVolumeKeys.contains(baseline.durableVolumeKey);
                  const qint64 checkpointUsn =
                    completedFallback ? baseline.fenceUsn : baseline.cursorUsn;
                  volumeJournalCheckpoint.bindValue(0, baseline.volumeKey);
                  volumeJournalCheckpoint.bindValue(1, checkpointScopeSetKey);
                  volumeJournalCheckpoint.bindValue(
                    2,
                    dedup::unsignedIdentityValueToSqlInteger(baseline.state.volumeSerial));
                  volumeJournalCheckpoint.bindValue(
                    3, dedup::volumeSerialBytes(baseline.state.journalId));
                  // Only a completed fallback may install its new endpoint.
                  // Every other volume retains the applied page cursor;
                  // querying a newer native head is not proof that its
                  // intervening records have been handled.
                  volumeJournalCheckpoint.bindValue(4, checkpointUsn);
                  volumeJournalCheckpoint.bindValue(5, journalCompletedRunId);
                  volumeJournalCheckpoint.bindValue(6, QDateTime::currentMSecsSinceEpoch());
                  if (!volumeJournalCheckpoint.exec())
                  {
                    return rollbackFinal(volumeJournalCheckpoint.lastError().text());
                  }
                  volumeJournalCheckpoint.finish();
                }
              }
            }
            else
            {
              QString completionError;
              if (!dedup::DurableScanState::completeSession(
                    writeDatabase, sessionId, &completionError, false))
              {
                return rollbackFinal(completionError);
              }
            }
            if (!writeDatabase.commit())
            {
              return rollbackFinal(writeDatabase.lastError().text());
            }
            return QString{};
          },
          scanStopToken,
          DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
        .get();
    if (!finalStateError.isEmpty())
    {
      result.errorMessage = finalStateError;
      return result;
    }
    qCInfo(dedup::diagnostics::scan).noquote()
      << QStringLiteral("baseline_final_state_committed session=%1 run=%2")
           .arg(durableSession.sessionId)
           .arg(runId);
  }
  catch (const DbWriteCoordinator::Cancelled&)
  {
    result.cancelled = true;
    return result;
  }

  // Post-terminal idle maintenance owns bounded frontier reclamation. Keep
  // finalization and plan closure independent of the amount left to reclaim.
  // The direct publication path is also a discovery fence.  Keep the plan
  // closure independent from completeSession(): all candidates may already
  // be published, but this boundary still has to latch the session-wide
  // membership count before the caller receives its terminal progress.
  if (!candidatePlanClosed && !tryCloseCandidatePlan())
  {
    return result;
  }
  publicationCommitted = true;
  result.committedResultsAvailable = true;
  result.baselineCoverageComplete = !baselineHasJournalVolumes;
  result.phase = baselineHasJournalVolumes ? dedup::ScanPhase::JournalReconciliation
                                           : dedup::ScanPhase::Idle;
  result.journalReconciliationMorePending =
    !journalBaselines.isEmpty() && !localizedJournalFallback;
  if (result.journalReconciliationMorePending)
  {
    result.journalContinuationToken = journalContinuationToken(journalBaselines);
  }
  emitProgress(
    baselineHasJournalVolumes
      ? QStringLiteral("Baseline committed. Journal reconciliation remains.")
      : QStringLiteral("Completed."),
    result.processed,
    result.total);
  durableFrontierHandedToContinuation = false;
  return result;
}
struct PublicationIdentityRow
{
  qint64 rowId = 0;
  qint64 dirId = 0;
  QString leafName;
  QString path;
  dedup::PhysicalFileIdentity identity;
  bool identityValid = false;
  bool requiresContentOpen = true;
};

struct PublicationIdentityBatch
{
  QVector<PublicationIdentityRow> rows;
  qint64 cursor = 0;
  QString errorMessage;
};
const QString publicationColumns = QStringLiteral(
  "dir_id, leaf_name, hash, size_bytes, media_type, width, height, "
  "created_ms, modified_ms, accessed_ms, last_seen_run, volume_serial, physical_file_id, "
  "change_time_100ns, link_count, reparse_tag, attributes, discovery_session_id, "
  "first_indexed_ms, last_attempt_ms, last_successful_ms, last_manual_run_id");
const QString publicationColumnsFromFiles = QStringLiteral(
  "files.file_id, files.dir_id, files.leaf_name, files.hash, files.size_bytes, files.media_type, "
  "files.width, files.height, files.created_ms, files.modified_ms, files.accessed_ms, "
  "files.last_seen_run, files.volume_serial, files.physical_file_id, files.change_time_100ns, "
  "files.link_count, files.reparse_tag, files.attributes, files.discovery_session_id, "
  "files.first_indexed_ms, files.last_attempt_ms, files.last_successful_ms, "
  "files.last_manual_run_id");
const QString publicationColumnsFromStage = QStringLiteral(
  "staged.dir_id, staged.leaf_name, staged.hash, staged.size_bytes, staged.media_type, "
  "staged.width, staged.height, staged.created_ms, staged.modified_ms, staged.accessed_ms, "
  "staged.last_seen_run, staged.volume_serial, staged.physical_file_id, "
  "staged.change_time_100ns, staged.link_count, staged.reparse_tag, staged.attributes, "
  "staged.discovery_session_id, "
  "CASE WHEN existing.file_id IS NOT NULL "
  "AND existing.volume_serial = staged.volume_serial "
  "AND existing.physical_file_id = staged.physical_file_id "
  "THEN existing.first_indexed_ms ELSE 0 END, "
  "CASE WHEN existing.file_id IS NOT NULL "
  "AND existing.volume_serial = staged.volume_serial "
  "AND existing.physical_file_id = staged.physical_file_id "
  "THEN existing.last_attempt_ms ELSE 0 END, "
  "CASE WHEN existing.file_id IS NOT NULL "
  "AND existing.volume_serial = staged.volume_serial "
  "AND existing.physical_file_id = staged.physical_file_id "
  "THEN existing.last_successful_ms ELSE 0 END, "
  "CASE WHEN existing.file_id IS NOT NULL "
  "AND existing.volume_serial = staged.volume_serial "
  "AND existing.physical_file_id = staged.physical_file_id "
  "THEN existing.last_manual_run_id ELSE 0 END");
try
{
  QSqlQuery publicationMaxFileIdQuery(db);
  if (!publicationMaxFileIdQuery.exec(
        QStringLiteral("SELECT COALESCE(MAX(file_id), 0) FROM files"))
      || !publicationMaxFileIdQuery.next())
  {
    result.errorMessage = publicationMaxFileIdQuery.lastError().text().isEmpty()
                            ? QStringLiteral("The canonical file ID high-water mark could not be read.")
                            : publicationMaxFileIdQuery.lastError().text();
    cleanupStagedRun();
    return result;
  }
  const qint64 publicationBaseFileId = publicationMaxFileIdQuery.value(0).toLongLong();
  const qint64 maximumFileId = std::numeric_limits<qint64>::max();
  if (publicationBaseFileId < 0)
  {
    result.errorMessage =
      QStringLiteral("The canonical file ID high-water mark is invalid.");
    cleanupStagedRun();
    return result;
  }

  while (true)
  {
    if (abortFinalizationIfCancelled())
    {
      return result.cancelled ? commitCancelledRun() : rollbackAndClose(result.errorMessage);
    }
    const PublicationBatchResult cleared = executeDeleteBatch(
      QStringLiteral(
        "DELETE FROM scan_publish_files WHERE file_id IN ("
        "SELECT file_id FROM scan_publish_files ORDER BY file_id LIMIT 512)"),
      {});
    if (!cleared.errorMessage.isEmpty())
    {
      result.errorMessage = cleared.errorMessage;
      cleanupStagedRun();
      return result;
    }
    if (cleared.rows < kPublicationBatchSize)
    {
      break;
    }
  }

  if (publicationScopeFilter.clause.isEmpty())
  {
    result.errorMessage =
      QStringLiteral("Cannot publish a scan without a physical scope filter.");
    cleanupStagedRun();
    return result;
  }

  const QString validPublishedRowWhere = QStringLiteral(
    "files.dir_id > 0 AND files.leaf_name IS NOT NULL AND files.leaf_name <> '' "
    "AND dir.dir_path IS NOT NULL AND dir.dir_path <> '' "
    "AND dir.dir_key IS NOT NULL AND length(dir.dir_key) > 0 "
    "AND files.size_bytes >= 0 "
    "AND files.media_type IN (1, 2) "
    "AND files.hash IS NOT NULL AND typeof(files.hash) = 'blob' AND length(files.hash) = 32 "
    "AND EXISTS (SELECT 1 FROM scan_runs "
    "WHERE scan_runs.id = files.last_seen_run AND scan_runs.finished_ms > 0)");

  QString retainedLiveSql =
    QStringLiteral(
      "SELECT files.file_id FROM files "
      "JOIN file_directories AS dir ON dir.dir_id = files.dir_id "
      "WHERE files.file_id > ? AND ")
    + validPublishedRowWhere
    + QStringLiteral(
      " AND NOT EXISTS ("
      "SELECT 1 FROM scan_stage_files AS staged "
      "WHERE staged.last_seen_run = ? AND staged.dir_id = files.dir_id "
      "AND staged.leaf_name = files.leaf_name AND staged.skip_reason IN (?, ?)) "
      "AND (NOT ((")
    + mediaWhereClause(request.mediaMode) + QStringLiteral(") AND (")
    + publicationScopeFilter.clause + QStringLiteral(")) OR (");
  if (!excludedScopeFilter.clause.isEmpty())
  {
    retainedLiveSql +=
      QStringLiteral("NOT (") + excludedScopeFilter.clause + QStringLiteral(") AND ");
  }
  retainedLiveSql += QStringLiteral(
    "EXISTS ("
    "SELECT 1 FROM scan_stage_files AS staged "
    "WHERE staged.last_seen_run = ? AND staged.dir_id = files.dir_id "
    "AND staged.leaf_name = files.leaf_name AND staged.skip_reason IN (?, ?)))) "
    "ORDER BY files.file_id LIMIT ?");

  qint64 liveCursor = 0;
  while (true)
  {
    if (abortFinalizationIfCancelled())
    {
      return result.cancelled ? commitCancelledRun() : rollbackAndClose(result.errorMessage);
    }

    const qint64 batchLiveCursor = liveCursor;
    const QStringList publicationScopeValues = publicationScopeFilter.values;
    const QStringList excludedScopeValues = excludedScopeFilter.values;
    const bool hasExcludedScopeFilter = !excludedScopeFilter.clause.isEmpty();
    const PublicationBatchResult copied =
      writeCoordinator
        ->submitCancellable(
          [retainedLiveSql,
           batchLiveCursor,
           runId = this->runId,
          publicationScopeValues,
           excludedScopeValues,
           hasExcludedScopeFilter,
           publicationColumns,
           publicationColumnsFromFiles](QSqlDatabase& db) -> PublicationBatchResult {
            PublicationBatchResult batchResult;
            if (!db.transaction())
            {
              batchResult.errorMessage = db.lastError().text();
              return batchResult;
            }

            QSqlQuery selectQuery(db);
            if (!selectQuery.prepare(retainedLiveSql))
            {
              batchResult.errorMessage = selectQuery.lastError().text();
              db.rollback();
              return batchResult;
            }
            int bindIndex = 0;
            selectQuery.bindValue(bindIndex++, batchLiveCursor);
            selectQuery.bindValue(bindIndex++, runId);
            selectQuery.bindValue(
              bindIndex++, static_cast<int>(CandidateSkipReason::MissingOrNotRegularFile));
            selectQuery.bindValue(bindIndex++, static_cast<int>(CandidateSkipReason::Unreadable));
            bindValues(selectQuery, &bindIndex, publicationScopeValues);
            if (hasExcludedScopeFilter)
            {
              bindValues(selectQuery, &bindIndex, excludedScopeValues);
            }
            selectQuery.bindValue(bindIndex++, runId);
            selectQuery.bindValue(
              bindIndex++, static_cast<int>(CandidateSkipReason::CloudPlaceholder));
            selectQuery.bindValue(bindIndex++, static_cast<int>(CandidateSkipReason::ProbeFailed));
            selectQuery.bindValue(bindIndex++, kPublicationBatchSize);
            if (!selectQuery.exec())
            {
              batchResult.errorMessage = selectQuery.lastError().text();
              db.rollback();
              return batchResult;
            }

            QVector<qint64> rowIds;
            rowIds.reserve(kPublicationBatchSize);
            while (selectQuery.next())
            {
              rowIds.push_back(selectQuery.value(0).toLongLong());
            }
            selectQuery.finish();
            if (rowIds.isEmpty())
            {
              if (!db.commit())
              {
                batchResult.errorMessage = db.lastError().text();
                db.rollback();
              }
              return batchResult;
            }

            batchResult.rows = static_cast<int>(rowIds.size());
            batchResult.cursor = rowIds.back();
            QSqlQuery insertQuery(db);
            const QString insertSql = QStringLiteral("INSERT INTO scan_publish_files(file_id,")
                                      + publicationColumns + QStringLiteral(") SELECT ")
                                      + publicationColumnsFromFiles
                                      + QStringLiteral(" FROM files WHERE file_id IN (")
                                      + placeholderList(rowIds.size()) + QLatin1Char(')');
            if (!insertQuery.prepare(insertSql))
            {
              batchResult.errorMessage = insertQuery.lastError().text();
              db.rollback();
              return batchResult;
            }
            for (const qint64 rowId : rowIds)
            {
              insertQuery.addBindValue(rowId);
            }
            if (!insertQuery.exec())
            {
              batchResult.errorMessage = insertQuery.lastError().text();
              db.rollback();
              return batchResult;
            }
            if (!db.commit())
            {
              batchResult.errorMessage = db.lastError().text();
              db.rollback();
            }
            return batchResult;
          },
          scanStopToken,
          DbWriteCoordinator::RunningCancellationPolicy::ReleaseCallerWhenRunning)
        .get();

    if (!copied.errorMessage.isEmpty())
    {
      result.errorMessage = copied.errorMessage;
      cleanupStagedRun();
      return result;
    }
    if (copied.rows == 0)
    {
      break;
    }
    liveCursor = copied.cursor;
    emitProgress(
      QStringLiteral("Publishing scan results..."), result.processed, result.total);
  }

  qint64 stageCursor = 0;
  qint64 stageAllocationOffset = 0;
  while (true)
  {
    if (abortFinalizationIfCancelled())
    {
      return result.cancelled ? commitCancelledRun() : rollbackAndClose(result.errorMessage);
    }

    const qint64 batchStageCursor = stageCursor;
    const PublicationBatchResult copied =
      writeCoordinator
        ->submitCancellable(
          [runId = this->runId,
           batchStageCursor,
           publicationColumns,
           publicationColumnsFromStage,
           publicationBaseFileId,
           maximumFileId,
           stageAllocationOffset](
            QSqlDatabase& db) -> PublicationBatchResult {
            PublicationBatchResult batchResult;
            if (!db.transaction())
            {
              batchResult.errorMessage = db.lastError().text();
              return batchResult;
            }

            QSqlQuery selectQuery(db);
            if (!selectQuery.prepare(QStringLiteral(
                  "SELECT staged.rowid FROM scan_stage_files AS staged "
                  "JOIN file_directories AS dir ON dir.dir_id = staged.dir_id "
                  "WHERE staged.last_seen_run = ? AND staged.rowid > ? "
                  "AND staged.skip_reason = 0 "
                  "AND staged.dir_id > 0 "
                  "AND staged.leaf_name IS NOT NULL AND staged.leaf_name <> '' "
                  "AND dir.dir_path IS NOT NULL AND dir.dir_path <> '' "
                  "AND dir.dir_key IS NOT NULL AND length(dir.dir_key) > 0 "
                  "AND staged.size_bytes >= 0 "
                  "AND staged.media_type IN (1, 2) "
                  "AND staged.hash IS NOT NULL AND typeof(staged.hash) = 'blob' "
                  "AND length(staged.hash) = 32 "
                  "ORDER BY staged.rowid LIMIT ?")))
            {
              batchResult.errorMessage = selectQuery.lastError().text();
              db.rollback();
              return batchResult;
            }
            selectQuery.bindValue(0, runId);
            selectQuery.bindValue(1, batchStageCursor);
            selectQuery.bindValue(2, kPublicationBatchSize);
            if (!selectQuery.exec())
            {
              batchResult.errorMessage = selectQuery.lastError().text();
              db.rollback();
              return batchResult;
            }

            QVector<qint64> rowIds;
            rowIds.reserve(kPublicationBatchSize);
            while (selectQuery.next())
            {
              rowIds.push_back(selectQuery.value(0).toLongLong());
            }
            selectQuery.finish();
            if (rowIds.isEmpty())
            {
              if (!db.commit())
              {
                batchResult.errorMessage = db.lastError().text();
                db.rollback();
              }
              return batchResult;
            }

            // New staged rows use the pre-publication high-water mark plus
            // a batch-global offset and ROW_NUMBER().  Existing path keys
            // keep their canonical id, but checking the entire selected
            // batch also protects the expression from integer overflow if
            // the cache is ever near SQLite's INTEGER limit.
            const qint64 rowCount = static_cast<qint64>(rowIds.size());
            if (
              publicationBaseFileId > maximumFileId - stageAllocationOffset
              || rowCount > maximumFileId - publicationBaseFileId - stageAllocationOffset)
            {
              batchResult.errorMessage =
                QStringLiteral("The staged canonical file ID allocation exceeded its safe range.");
              db.rollback();
              return batchResult;
            }

            batchResult.rows = static_cast<int>(rowIds.size());
            batchResult.cursor = rowIds.back();
            QSqlQuery insertQuery(db);
            const QString insertSql =
              QStringLiteral("INSERT INTO scan_publish_files(file_id,") + publicationColumns
              + QStringLiteral(") SELECT COALESCE(existing.file_id, ? + ? + "
                               "ROW_NUMBER() OVER (ORDER BY staged.rowid)), ")
              + publicationColumnsFromStage
              + QStringLiteral(" FROM scan_stage_files AS staged "
                               "LEFT JOIN files AS existing ON existing.dir_id = staged.dir_id "
                               "AND existing.leaf_name = staged.leaf_name "
                               "WHERE staged.rowid IN (")
              + placeholderList(rowIds.size())
              + QStringLiteral(") AND staged.last_seen_run = ?");
            if (!insertQuery.prepare(insertSql))
            {
              batchResult.errorMessage = insertQuery.lastError().text();
              db.rollback();
              return batchResult;
            }
            int insertBindIndex = 0;
            insertQuery.bindValue(insertBindIndex++, publicationBaseFileId);
            insertQuery.bindValue(insertBindIndex++, stageAllocationOffset);
            for (const qint64 rowId : rowIds)
            {
              insertQuery.bindValue(insertBindIndex++, rowId);
            }
            insertQuery.bindValue(insertBindIndex, runId);
            if (!insertQuery.exec())
            {
              batchResult.errorMessage = insertQuery.lastError().text();
              db.rollback();
              return batchResult;
            }
            if (!db.commit())
            {
              batchResult.errorMessage = db.lastError().text();
              db.rollback();
            }
            return batchResult;
          },
          scanStopToken,
          DbWriteCoordinator::RunningCancellationPolicy::ReleaseCallerWhenRunning)
        .get();

    if (!copied.errorMessage.isEmpty())
    {
      result.errorMessage = copied.errorMessage;
      cleanupStagedRun();
      return result;
    }
    if (copied.rows == 0)
    {
      break;
    }
    stageCursor = copied.cursor;
    if (
      stageAllocationOffset > maximumFileId - copied.rows
      || publicationBaseFileId > maximumFileId - stageAllocationOffset - copied.rows)
    {
      result.errorMessage =
        QStringLiteral("The staged canonical file ID allocation exceeded its safe range.");
      cleanupStagedRun();
      return result;
    }
    stageAllocationOffset += copied.rows;
    emitProgress(
      QStringLiteral("Publishing scan results..."), result.processed, result.total);
  }

  if (abortFinalizationIfCancelled())
  {
    return result.cancelled ? commitCancelledRun() : rollbackAndClose(result.errorMessage);
  }
  logScanStage("publication_staged");

  if (request.beforePublicationCommitForTesting)
  {
    request.beforePublicationCommitForTesting();
  }

  auto publicationIdentityMatches =
    [](const dedup::PhysicalFileIdentity& expected, const dedup::PhysicalFileIdentity& current) {
      return dedup::samePhysicalFile(expected, current)
             && expected.changeTime == current.changeTime
             && expected.sizeBytes == current.sizeBytes && expected.linkCount == current.linkCount
             && expected.reparseTag == current.reparseTag
             && expected.attributes == current.attributes && !current.deletePending
             && !dedup::isReparsePoint(current.attributes);
    };
  qint64 validationCursor = 0;
  while (true)
  {
    if (abortFinalizationIfCancelled())
    {
      return result.cancelled ? commitCancelledRun() : rollbackAndClose(result.errorMessage);
    }
    const qint64 batchValidationCursor = validationCursor;
    const PublicationIdentityBatch batch =
      writeCoordinator
        ->submitCancellable(
          [runId = this->runId, batchValidationCursor](QSqlDatabase& db) -> PublicationIdentityBatch {
            PublicationIdentityBatch loaded;
            QSqlQuery query(db);
            query.setForwardOnly(true);
            if (!query.prepare(QStringLiteral(
                  "SELECT published.file_id, published.dir_id, published.leaf_name, "
                  "dir.dir_path || published.leaf_name, "
                  "published.size_bytes, published.volume_serial, published.physical_file_id, "
                  "published.change_time_100ns, published.link_count, published.reparse_tag, "
                  "published.attributes, staged.skip_reason, staged.cloud_verified "
                  "FROM scan_publish_files AS published "
                  "JOIN file_directories AS dir ON dir.dir_id = published.dir_id "
                  "LEFT JOIN scan_stage_files AS staged "
                  "ON staged.last_seen_run = ? AND staged.dir_id = published.dir_id "
                  "AND staged.leaf_name = published.leaf_name "
                  "WHERE published.file_id > ? ORDER BY published.file_id LIMIT ?")))
            {
              loaded.errorMessage = query.lastError().text();
              return loaded;
            }
            query.bindValue(0, runId);
            query.bindValue(1, batchValidationCursor);
            query.bindValue(2, kPublicationBatchSize);
            if (!query.exec())
            {
              loaded.errorMessage = query.lastError().text();
              return loaded;
            }
            loaded.rows.reserve(kPublicationBatchSize);
            while (query.next())
            {
              PublicationIdentityRow row;
              row.rowId = query.value(0).toLongLong();
              row.dirId = query.value(1).toLongLong();
              row.leafName = query.value(2).toString();
              row.path = query.value(3).toString();
              row.identity.sizeBytes = query.value(4).toULongLong();
              row.identity.volumeSerial =
                dedup::unsignedIdentityValueFromSqlInteger(query.value(5).toLongLong());
              row.identityValid =
                dedup::fileIdFromBytes(query.value(6).toByteArray(), &row.identity.fileId);
              row.identity.changeTime = query.value(7).toLongLong();
              row.identity.linkCount = query.value(8).toULongLong();
              row.identity.reparseTag = query.value(9).toUInt();
              row.identity.attributes = query.value(10).toUInt();
              const int stagedSkipReason = query.value(11).isNull() ? 0 : query.value(11).toInt();
              row.requiresContentOpen =
                stagedSkipReason != static_cast<int>(CandidateSkipReason::CloudPlaceholder)
                && stagedSkipReason != static_cast<int>(CandidateSkipReason::ProbeFailed)
                && query.value(12).toInt() == 0;
              loaded.cursor = row.rowId;
              loaded.rows.push_back(std::move(row));
            }
            if (query.lastError().isValid())
            {
              loaded.errorMessage = query.lastError().text();
              loaded.rows.clear();
            }
            return loaded;
          },
          scanStopToken,
          DbWriteCoordinator::RunningCancellationPolicy::ReleaseCallerWhenRunning)
        .get();
    if (!batch.errorMessage.isEmpty())
    {
      result.errorMessage = batch.errorMessage;
      cleanupStagedRun();
      return result;
    }
    if (batch.rows.isEmpty())
    {
      break;
    }

    struct RejectedStageTarget
    {
      qint64 dirId = 0;
      QString leafName;
    };
    QVariantList rejectedPublicationRowIds;
    QVector<RejectedStageTarget> rejectedStageTargets;
    bool cancelledDuringValidationBatch = false;
    const auto rejectPublicationRow = [&](const PublicationIdentityRow& row) {
      rejectedPublicationRowIds.push_back(row.rowId);
      rejectedStageTargets.push_back(RejectedStageTarget{row.dirId, row.leafName});
    };
    for (const PublicationIdentityRow& row : batch.rows)
    {
      if (pathUnderAnyScope(row.path, normalizedExcludedScopePrefixes))
      {
        continue;
      }
      const auto rowLocator = dedup::parseWindowsAbsoluteLocator(QStringView(row.path));
      if (!rowLocator)
      {
        result.errorMessage = QStringLiteral("Published scan row contains an invalid locator.");
        cleanupStagedRun();
        return result;
      }

      qsizetype scopeIndex = -1;
      qsizetype matchedLocatorLength = -1;
      for (qsizetype index = 0; index < scanScopes.size(); ++index)
      {
        if (!completedScopeIndices.contains(static_cast<int>(index)))
        {
          continue;
        }
        const QString& scopeLocator = authorizedScopes.at(index).locator();
        if (
          dedup::pathContains(scopeLocator, row.path)
          && scopeLocator.size() > matchedLocatorLength)
        {
          scopeIndex = index;
          matchedLocatorLength = scopeLocator.size();
        }
      }
      if (scopeIndex < 0)
      {
        continue;
      }

      const QString& scopeLocator = authorizedScopes.at(scopeIndex).locator();
      QString relativeText = rowLocator->lexical().sliced(scopeLocator.size());
      while (relativeText.startsWith(QLatin1Char('/')))
      {
        relativeText.remove(0, 1);
      }
      const std::filesystem::path relativePath = dedup::nativePath(relativeText);
      if (!row.requiresContentOpen)
      {
        // Either preserved unresolved work or a row whose helper completed
        // hashing and final rooted identity verification under the current
        // attempt. Never reopen cloud ancestors/content on this thread.
        continue;
      }
      if (!row.identityValid)
      {
        result.errorMessage = QStringLiteral(
          "Published in-scope scan row contains an invalid physical file identifier.");
        cleanupStagedRun();
        return result;
      }
      const qsizetype reservation =
        coherentHashHandleReservation(*authorizationSnapshot, scopeIndex, relativePath);
      if (!handleReservationCanFit(reservation, 0))
      {
        if (cancellationRequested())
        {
          result.cancelled = true;
          cancelledDuringValidationBatch = true;
          break;
        }
        handleAdmissionFailed.store(true, std::memory_order_release);
        result.errorMessage = QStringLiteral(
          "Final publication native-handle reservation exceeds the operation budget; "
          "publication was denied.");
        qCWarning(dedup::diagnostics::scheduler).noquote() << result.errorMessage;
        cleanupStagedRun();
        return result;
      }
      dedup::OperationHandleBudget::AcquireResult admission =
        operationHandleBudget->tryAcquire(reservation);
      if (!admission)
      {
        if (
          admission.outcome == dedup::OperationHandleBudget::AcquireOutcome::Cancelled
          || cancellationRequested())
        {
          result.cancelled = true;
          cancelledDuringValidationBatch = true;
          break;
        }
        handleAdmissionFailed.store(true, std::memory_order_release);
        if (admission.outcome == dedup::OperationHandleBudget::AcquireOutcome::WouldBlock)
        {
          const dedup::OperationHandleBudget::Telemetry telemetry =
            operationHandleBudget->telemetry();
          result.errorMessage = QStringLiteral(
                                  "Final publication native-handle admission cannot make "
                                  "progress: reservation %1, live %2, limit %3.")
                                  .arg(reservation)
                                  .arg(telemetry.liveHandles)
                                  .arg(telemetry.limit);
        }
        else
        {
          result.errorMessage = QStringLiteral("Final publication handle admission failed (%1).")
                                  .arg(static_cast<int>(admission.outcome));
        }
        qCWarning(dedup::diagnostics::scheduler).noquote() << result.errorMessage;
        cleanupStagedRun();
        return result;
      }

      if (request.beforeFinalPublicationContentOpenForTesting)
      {
        request.beforeFinalPublicationContentOpenForTesting(row.path);
      }
      const qsizetype exactHandleReservation =
        dedup::authorizedPathHandleReservation(relativePath);
      dedup::OperationHandleBudget::Lease pathLease =
        admission.lease.splitOff(exactHandleReservation);
      if (!pathLease)
      {
        result.errorMessage = QStringLiteral(
          "Final publication handle reservation could not be split into ownership and "
          "headroom.");
        cleanupStagedRun();
        return result;
      }
      dedup::AuthorizedPathResult current = dedup::openAuthorizedPathForRead(
        *authorizationSnapshot, scopeIndex, relativePath, std::move(pathLease));
      if (!current)
      {
        rejectPublicationRow(row);
        continue;
      }
      if (current->normalizedLocator().binaryKey() != rowLocator->binaryKey())
      {
        result.errorMessage =
          QStringLiteral("A published locator did not match its handle-bound authorized path.");
        cleanupStagedRun();
        return result;
      }
      if (!dedup::authorizedPathMatchesSnapshot(*current, *authorizationSnapshot))
      {
        result.errorMessage =
          QStringLiteral("Scope authorization changed during final publication validation.");
        cleanupStagedRun();
        return result;
      }
      if (!publicationIdentityMatches(row.identity, current->openedIdentity()))
      {
        rejectPublicationRow(row);
        continue;
      }
      const dedup::PhysicalIdentityResult rebound =
        dedup::revalidateAuthorizedPathLocator(*current, *authorizationSnapshot, admission.lease);
      if (!rebound || !publicationIdentityMatches(row.identity, *rebound))
      {
        rejectPublicationRow(row);
        continue;
      }
    }
    validationCursor = batch.cursor;
    if (!rejectedPublicationRowIds.isEmpty())
    {
      const QString deleteSql = QStringLiteral("DELETE FROM scan_publish_files WHERE file_id IN (")
                                + placeholderList(rejectedPublicationRowIds.size())
                                + QLatin1Char(')');
      const QString tombstoneSql = QStringLiteral(
        "UPDATE scan_stage_files SET skip_reason = ? "
        "WHERE last_seen_run = ? AND dir_id = ? AND leaf_name = ?");
      const PublicationBatchResult rejected =
        writeCoordinator
          ->submit(
            [deleteSql, tombstoneSql, rejectedPublicationRowIds, rejectedStageTargets, runId = this->runId](
              QSqlDatabase& writeDatabase) {
              PublicationBatchResult batchResult;
              if (!writeDatabase.transaction())
              {
                batchResult.errorMessage = writeDatabase.lastError().text();
                return batchResult;
              }
              const auto rollback = [&](const QString& error) {
                writeDatabase.rollback();
                batchResult.errorMessage = error;
                return batchResult;
              };
              QSqlQuery deleteRejected(writeDatabase);
              if (!deleteRejected.prepare(deleteSql))
              {
                return rollback(deleteRejected.lastError().text());
              }
              for (const QVariant& rowId : rejectedPublicationRowIds)
              {
                deleteRejected.addBindValue(rowId);
              }
              if (!deleteRejected.exec())
              {
                return rollback(deleteRejected.lastError().text());
              }
              batchResult.rows = static_cast<int>(deleteRejected.numRowsAffected());

              QSqlQuery tombstoneRejected(writeDatabase);
              if (!tombstoneRejected.prepare(tombstoneSql))
              {
                return rollback(tombstoneRejected.lastError().text());
              }
              const int unreadableReason = static_cast<int>(CandidateSkipReason::Unreadable);
              for (const RejectedStageTarget& target : rejectedStageTargets)
              {
                tombstoneRejected.bindValue(0, unreadableReason);
                tombstoneRejected.bindValue(1, runId);
                tombstoneRejected.bindValue(2, target.dirId);
                tombstoneRejected.bindValue(3, target.leafName);
                if (!tombstoneRejected.exec())
                {
                  return rollback(tombstoneRejected.lastError().text());
                }
                tombstoneRejected.finish();
              }
              if (!writeDatabase.commit())
              {
                const QString error = writeDatabase.lastError().text();
                writeDatabase.rollback();
                batchResult.errorMessage = error;
              }
              return batchResult;
            })
          .get();
      if (
        !rejected.errorMessage.isEmpty()
        || static_cast<qsizetype>(rejected.rows) != rejectedPublicationRowIds.size())
      {
        result.errorMessage =
          !rejected.errorMessage.isEmpty()
            ? rejected.errorMessage
            : QStringLiteral("Final publication rejection removed an unexpected row count.");
        cleanupStagedRun();
        return result;
      }
      result.skippedUnreadableFiles += rejected.rows;
    }
    if (cancelledDuringValidationBatch)
    {
      return commitCancelledRun();
    }
  }

  if (abortFinalizationIfCancelled())
  {
    return result.cancelled ? commitCancelledRun() : rollbackAndClose(result.errorMessage);
  }

  logScanStage("publication_validated");

  if (request.afterFinalScopeProofBeforePublicationTransactionForTesting)
  {
    request.afterFinalScopeProofBeforePublicationTransactionForTesting();
  }
  if (cancellationRequested())
  {
    return commitCancelledRun();
  }

  // Re-prove the namespace inside the publication transaction immediately
  // before its table swap. The helper performs native/provider work only on
  // its quarantinable worker, destroys temporary handles there, and uses the
  // existing 400-ms bound for each root. The helper's 75-ms cancellation
  // grace still releases the DB write lock in less than 500 ms while leaving
  // enough room to revalidate large scope sets under instrumentation.
  enum class PublicationCommitOutcome : std::uint8_t
  {
    Committed,
    Cancelled,
    AuthorizationInvalid,
    DatabaseError,
  };
  struct PublicationCommitResult
  {
    PublicationCommitOutcome outcome = PublicationCommitOutcome::DatabaseError;
    qint64 committedRows = 0;
    QString errorMessage;
  };

  const quint64 expectedEpoch = request.context.dataEpoch;
  const std::shared_ptr<const std::atomic_bool> commitCancellationToken =
    scanControl == nullptr ? request.context.cancellationToken : nullptr;
  // A baseline publication can make rows visible before its final journal
  // fence is reconciled.  Do not consume ScanControl's terminal commit
  // ownership at that earlier durable boundary: the same user operation
  // still has to advance or install the journal checkpoint on its next
  // continuation.
  const bool publicationJournalReconciliationPending =
    finalFenceCaptureRetryRequired || std::any_of(
    journalBaselines.cbegin(),
    journalBaselines.cend(),
    [](const ScanJournalBaseline& baseline) {
      return baseline.cursorUsn < baseline.state.nextUsn;
    });
  const auto publicationNativeOpenHook = request.beforePublicationScopeNativeOpenForTesting;
  const std::function<void()> afterCommitOwnership =
    request.afterPublicationCommitOwnershipForTesting;
  const PublicationCommitResult publication = writeCoordinator
                                                ->submitCancellable(
                                                  [scanControl = this->scanControl,
                                                   authorizationSnapshot = this->authorizationSnapshot,
                                                   commitCancellationToken,
                                                   publicationNativeOpenHook,
                                                   commitCompletedScopes = completedScopeIndices,
                                                   includedScopeCount = scanScopes.size(),
                                                   commitJournalBaselines = journalBaselines,
                                                   commitScopeSetKey = scopeSetKey,
                                                   expectedEpoch,
                                                   runId = this->runId,
                                                   everyAuthorizedScopeCompleted = this->everyAuthorizedScopeCompleted,
                                                   publicationJournalReconciliationPending,
                                                   afterCommitOwnership](QSqlDatabase& db) {
                                                    PublicationCommitResult publicationResult;
                                                    if (!db.transaction())
                                                    {
                                                      publicationResult.errorMessage =
                                                        db.lastError().text();
                                                      return publicationResult;
                                                    }
                                                    const auto rollback =
                                                      [&](
                                                        const PublicationCommitOutcome outcome,
                                                        QString error = {}) {
                                                        db.rollback();
                                                        publicationResult.outcome = outcome;
                                                        publicationResult.errorMessage =
                                                          std::move(error);
                                                        return publicationResult;
                                                      };
                                                    const auto cancellationOrEpochChanged =
                                                      [&]() {
                                                        return (
                                                                  scanControl != nullptr
                                                                  && (scanControl
                                                                        ->cancellationRequested()
                                                                      || scanControl
                                                                           ->authorizationEpoch()
                                                                           != expectedEpoch))
                                                                || (commitCancellationToken
                                                                    && commitCancellationToken
                                                                         ->load(
                                                                           std::memory_order_acquire));
                                                      };
                                                    if (
                                                      !authorizationSnapshot
                                                      || authorizationSnapshot
                                                             ->authorizationEpoch()
                                                           != expectedEpoch)
                                                    {
                                                      return rollback(
                                                        PublicationCommitOutcome::
                                                          AuthorizationInvalid);
                                                    }
                                                    if (cancellationOrEpochChanged())
                                                    {
                                                      return rollback(
                                                        PublicationCommitOutcome::Cancelled);
                                                    }

                                                    const auto& commitAuthorizedScopes =
                                                      authorizationSnapshot->authorizedScopes();
                                                    for (qsizetype index = 0;
                                                         index < static_cast<qsizetype>(
                                                           commitAuthorizedScopes.size());
                                                         ++index)
                                                    {
                                                      if (
                                                        index < includedScopeCount
                                                        && !commitCompletedScopes.contains(
                                                          static_cast<int>(index)))
                                                      {
                                                        continue;
                                                      }
                                                      if (cancellationOrEpochChanged())
                                                      {
                                                        return rollback(
                                                          PublicationCommitOutcome::Cancelled);
                                                      }
                                                      dedup::ScopeAuthorizationOptions options;
                                                      options.stopToken =
                                                        scanControl != nullptr
                                                          ? scanControl->stopToken()
                                                          : std::stop_token{};
                                                      options.cancellationToken =
                                                        commitCancellationToken;
                                                      options.beforeNativeOpenForTesting =
                                                        publicationNativeOpenHook;
                                                      const dedup::BoundedScopeRevalidationResult
                                                        revalidation =
                                                          revalidateScanScope(
                                                            std::move(options),
                                                            authorizationSnapshot,
                                                            index,
                                                            u"publication_transaction");
                                                      if (
                                                        revalidation.cancelled()
                                                        || cancellationOrEpochChanged())
                                                      {
                                                        return rollback(
                                                          PublicationCommitOutcome::Cancelled);
                                                      }
                                                      if (!revalidation.matches())
                                                      {
                                                        return rollback(
                                                          PublicationCommitOutcome::
                                                            AuthorizationInvalid,
                                                          scopeRevalidationFailureDetails(
                                                            commitAuthorizedScopes.at(index),
                                                            revalidation));
                                                      }
                                                    }
                                                    if (cancellationOrEpochChanged())
                                                    {
                                                      return rollback(
                                                        PublicationCommitOutcome::Cancelled);
                                                    }

                                                    QSqlQuery query(db);
                                                    QSqlQuery committedRowsQuery(db);
                                                    if (!committedRowsQuery.prepare(
                                                          QStringLiteral(
                                                            "SELECT COUNT(*) FROM "
                                                            "scan_stage_files "
                                                            "WHERE last_seen_run = ?")))
                                                    {
                                                      return rollback(
                                                        PublicationCommitOutcome::DatabaseError,
                                                        committedRowsQuery.lastError().text());
                                                    }
                                                    committedRowsQuery.bindValue(0, runId);
                                                    if (
                                                      !committedRowsQuery.exec()
                                                      || !committedRowsQuery.next())
                                                    {
                                                      return rollback(
                                                        PublicationCommitOutcome::DatabaseError,
                                                        committedRowsQuery.lastError().text());
                                                    }
                                                    publicationResult.committedRows =
                                                      committedRowsQuery.value(0).toLongLong();
                                                    committedRowsQuery.finish();
                                                    if (!query.exec(QStringLiteral(
                                                          "ALTER TABLE files RENAME TO "
                                                          "files_swap_retired")))
                                                    {
                                                      return rollback(
                                                        PublicationCommitOutcome::DatabaseError,
                                                        query.lastError().text());
                                                    }
                                                    if (!query.exec(QStringLiteral(
                                                          "ALTER TABLE scan_publish_files RENAME "
                                                          "TO files")))
                                                    {
                                                      return rollback(
                                                        PublicationCommitOutcome::DatabaseError,
                                                        query.lastError().text());
                                                    }
                                                     if (!query.exec(QStringLiteral(
                                                           "ALTER TABLE files_swap_retired RENAME "
                                                           "TO scan_publish_files")))
                                                     {
                                                       return rollback(
                                                         PublicationCommitOutcome::DatabaseError,
                                                         query.lastError().text());
                                                     }

                                                     QString validationStateError;
                                                     if (!DatabaseManager::
                                                           markCacheValidationScanRunVerifiedToDatabase(
                                                             db,
                                                             runId,
                                                             QDateTime::currentMSecsSinceEpoch(),
                                                             0,
                                                             &validationStateError,
                                                             nullptr,
                                                             false))
                                                     {
                                                       return rollback(
                                                         PublicationCommitOutcome::DatabaseError,
                                                         validationStateError.isEmpty()
                                                           ? QStringLiteral(
                                                               "Failed to record cache validation "
                                                               "state for the completed scan.")
                                                           : validationStateError);
                                                     }

                                                     QSqlQuery finalizeRunQuery(db);
                                                    if (!finalizeRunQuery.prepare(QStringLiteral(
                                                          "UPDATE scan_runs SET finished_ms = ? "
                                                          "WHERE id = ?")))
                                                    {
                                                      return rollback(
                                                        PublicationCommitOutcome::DatabaseError,
                                                        finalizeRunQuery.lastError().text());
                                                    }
                                                    finalizeRunQuery.bindValue(
                                                      0, QDateTime::currentMSecsSinceEpoch());
                                                    finalizeRunQuery.bindValue(1, runId);
                                                    if (!finalizeRunQuery.exec())
                                                    {
                                                      return rollback(
                                                        PublicationCommitOutcome::DatabaseError,
                                                        finalizeRunQuery.lastError().text());
                                                    }

                                                    QSqlQuery journalQuery(db);
                                                    if (
                                                      !journalQuery.prepare(QStringLiteral(
                                                        "INSERT INTO scan_volume_journals("
                                                        "volume_key, scope_set_key, "
                                                        "volume_serial, journal_id, next_usn, "
                                                        "completed_run, updated_ms) VALUES(?, ?, "
                                                        "?, ?, ?, ?, ?) "
                                                        "ON CONFLICT(volume_key, scope_set_key) "
                                                        "DO UPDATE SET "
                                                        "volume_serial = excluded.volume_serial, "
                                                        "journal_id = excluded.journal_id, "
                                                        "next_usn = excluded.next_usn, "
                                                        "completed_run = excluded.completed_run, "
                                                        "updated_ms = excluded.updated_ms")))
                                                    {
                                                      return rollback(
                                                        PublicationCommitOutcome::DatabaseError,
                                                        journalQuery.lastError().text());
                                                    }
                                                    if (everyAuthorizedScopeCompleted)
                                                    {
                                                      for (const ScanJournalBaseline& baseline :
                                                           commitJournalBaselines)
                                                      {
                                                        if (cancellationOrEpochChanged())
                                                        {
                                                          return rollback(
                                                            PublicationCommitOutcome::Cancelled);
                                                        }
                                                        journalQuery.bindValue(
                                                          0, baseline.volumeKey);
                                                        journalQuery.bindValue(
                                                          1, commitScopeSetKey);
                                                        journalQuery.bindValue(
                                                          2,
                                                          dedup::
                                                            unsignedIdentityValueToSqlInteger(
                                                              baseline.state.volumeSerial));
                                                        journalQuery.bindValue(
                                                          3,
                                                          dedup::volumeSerialBytes(
                                                            baseline.state.journalId));
                                                        journalQuery.bindValue(
                                                          4, baseline.state.nextUsn);
                                                        journalQuery.bindValue(5, runId);
                                                        journalQuery.bindValue(
                                                          6, QDateTime::currentMSecsSinceEpoch());
                                                        if (!journalQuery.exec())
                                                        {
                                                          return rollback(
                                                            PublicationCommitOutcome::
                                                              DatabaseError,
                                                            journalQuery.lastError().text());
                                                        }
                                                        journalQuery.finish();
                                                      }
                                                    }
                                                    QSqlQuery pruneJournalHistory(db);
                                                    if (!pruneJournalHistory.exec(QStringLiteral(
                                                          "DELETE FROM scan_volume_journals "
                                                          "WHERE rowid IN ("
                                                          "SELECT rowid FROM "
                                                          "scan_volume_journals "
                                                          "ORDER BY updated_ms DESC, rowid DESC "
                                                          "LIMIT -1 OFFSET 64)")))
                                                    {
                                                      return rollback(
                                                        PublicationCommitOutcome::DatabaseError,
                                                        pruneJournalHistory.lastError().text());
                                                    }
                                                    if (cancellationOrEpochChanged())
                                                    {
                                                      return rollback(
                                                        PublicationCommitOutcome::Cancelled);
                                                    }
                                                    // The state hand-off is the only linearization point between a
                                                    // cancellable staged run and an irrevocable durable publication.
                                                    if (
                                                      scanControl != nullptr
                                                      && !publicationJournalReconciliationPending
                                                      && !scanControl->tryOwnCommit())
                                                    {
                                                      return rollback(
                                                        PublicationCommitOutcome::Cancelled);
                                                    }
                                                    if (afterCommitOwnership)
                                                    {
                                                      afterCommitOwnership();
                                                    }
                                                    if (!db.commit())
                                                    {
                                                      return rollback(
                                                        PublicationCommitOutcome::DatabaseError,
                                                        db.lastError().text());
                                                    }
                                                    publicationResult.outcome =
                                                      PublicationCommitOutcome::Committed;
                                                    return publicationResult;
                                                  },
                                                  scanStopToken,
                                                  DbWriteCoordinator::RunningCancellationPolicy::
                                                    WaitForCompletion)
                                                .get();
  if (publication.outcome == PublicationCommitOutcome::Cancelled)
  {
    result.cancelled = true;
    return commitCancelledOrRollback();
  }
  if (publication.outcome != PublicationCommitOutcome::Committed)
  {
    result.errorMessage =
      publication.outcome == PublicationCommitOutcome::AuthorizationInvalid
        ? QStringLiteral("Scope authorization could not be revalidated inside the publication transaction.")
        : publication.errorMessage;
    if (publication.outcome == PublicationCommitOutcome::AuthorizationInvalid
        && !publication.errorMessage.isEmpty())
    {
      result.errorMessage += u' ' + publication.errorMessage;
    }
    cleanupStagedRun();
    return result;
  }
  publicationCommitted = true;
  if (tableSwapPublicationRequiredForTesting && operationResources != nullptr)
  {
    operationResources->tableSwapPublicationRunId = 0;
  }
  result.committedFileResults =
    publication.committedRows
        > std::numeric_limits<qint64>::max() - result.committedFileResults
      ? std::numeric_limits<qint64>::max()
      : result.committedFileResults + publication.committedRows;
  logScanStage("publication_committed");

  try
  {
    const QString discoveryCompletionError =
      writeCoordinator
        ->submit(
          [sessionId = durableSession.sessionId,
           completionBaselines = journalBaselines,
           publicationJournalReconciliationPending](QSqlDatabase& writeDatabase) {
            QString error;
            if (!dedup::DurableScanState::setSessionState(
                  writeDatabase,
                  sessionId,
                  dedup::DiscoverySessionState::JournalReconciliation,
                  &error))
            {
              return error;
            }
            QSqlQuery fence(writeDatabase);
            fence.prepare(QStringLiteral(
              "UPDATE scan_discovery_volumes SET fence_usn = MAX(fence_usn, ?), state = 2 "
              "WHERE session_id = ? AND volume_key = ? AND journal_supported = 1 "
              "AND cursor_usn <= ?"));
            for (const ScanJournalBaseline& baseline : completionBaselines)
            {
              const QByteArray volumeKey = baseline.durableVolumeKey;
              fence.bindValue(0, baseline.state.nextUsn);
              fence.bindValue(1, sessionId);
              fence.bindValue(2, volumeKey);
              fence.bindValue(3, baseline.state.nextUsn);
              if (!fence.exec())
              {
                return fence.lastError().text();
              }
              if (fence.numRowsAffected() == 0)
              {
                // Test providers may expose a synthetic journal volume that
                // is not one of the retained authorized roots. It is valid
                // for the volume-journal checkpoint,
                // but it must not invent durable-volume state.
                QSqlQuery supported(writeDatabase);
                supported.prepare(QStringLiteral(
                  "SELECT COUNT(*) FROM scan_discovery_volumes "
                  "WHERE session_id = ? AND volume_key = ? AND journal_supported = 1"));
                supported.bindValue(0, sessionId);
                supported.bindValue(1, volumeKey);
                if (!supported.exec() || !supported.next())
                {
                  return supported.lastError().text();
                }
                if (supported.value(0).toLongLong() != 0)
                {
                  return QStringLiteral("The baseline journal fence could not be installed.");
                }
              }
              fence.finish();
            }
            if (
              !publicationJournalReconciliationPending
              && !dedup::DurableScanState::completeSession(
                writeDatabase, sessionId, &error))
            {
              return error;
            }
            return QString{};
          })
        .get();
    if (!discoveryCompletionError.isEmpty())
    {
      logDatabaseWarningNoexcept(
        QStringLiteral("Published scan rows are durable, but discovery completion is pending: %1")
          .arg(discoveryCompletionError));
      result.baselineCoverageComplete = false;
      result.committedResultsAvailable = true;
      return result;
    }
    result.phase = publicationJournalReconciliationPending
                     ? dedup::ScanPhase::JournalReconciliation
                     : dedup::ScanPhase::Idle;
    result.baselineCoverageComplete = !publicationJournalReconciliationPending;
    result.committedResultsAvailable = true;
    result.journalReconciliationMorePending = publicationJournalReconciliationPending;
    if (publicationJournalReconciliationPending)
    {
      result.journalContinuationToken = journalContinuationToken(journalBaselines);
    }
  }
  catch (const std::exception& error)
  {
    logDatabaseWarningNoexcept(
      QStringLiteral("Published scan rows are durable, but discovery completion is pending: %1")
        .arg(QString::fromUtf8(error.what())));
    result.baselineCoverageComplete = false;
    result.committedResultsAvailable = true;
    return result;
  }

  // Only the discovery-side membership ledger and its authoritative fence
  // can close the operation's candidate plan.  Terminal publication is a
  // separate boundary: a bounded take may finish while another durable
  // discovery continuation is still pending, and it must not manufacture
  // an exact total from that local absence of work.
  if (!publicationJournalReconciliationPending && !tryCloseCandidatePlan())
  {
    return result;
  }
  emitProgress(
    publicationJournalReconciliationPending
      ? QStringLiteral("Baseline committed. Journal reconciliation remains.")
      : QStringLiteral("Completed."),
    result.processed,
    result.total);

  // Publication is already visible. Reclaim the retired image and staging rows in short,
  // independently committed chunks so readers and subsequent scope writes stay responsive.
  while (true)
  {
    const PublicationBatchResult cleared = executeDeleteBatch(
      QStringLiteral(
        "DELETE FROM scan_stage_files WHERE rowid IN ("
        "SELECT rowid FROM scan_stage_files WHERE last_seen_run = ? "
        "ORDER BY rowid LIMIT 512)"),
      {runId});
    if (!cleared.errorMessage.isEmpty() || cleared.rows < kPublicationBatchSize)
    {
      break;
    }
  }
  bool retiredImageDrained = true;
  while (true)
  {
    const PublicationBatchResult cleared = executeDeleteBatch(
      QStringLiteral(
        "DELETE FROM scan_publish_files WHERE file_id IN ("
        "SELECT file_id FROM scan_publish_files ORDER BY file_id LIMIT 512)"),
      {});
    if (!cleared.errorMessage.isEmpty())
    {
      retiredImageDrained = false;
      break;
    }
    if (cleared.rows < kPublicationBatchSize)
    {
      break;
    }
  }

  // The two publication index families stay attached to their original
  // table objects.  They therefore alternate between `files` and
  // `scan_publish_files` on every table swap; no post-swap rebuild or index
  // rename is needed (and none may walk the multi-gigabyte cache).
  if (!retiredImageDrained)
  {
    logDatabaseWarningNoexcept(QStringLiteral(
      "Published scan rows are durable, but the retired image could not be drained; "
      "bounded cleanup will resume on the next maintenance pass."));
  }
  // This slot reached terminal publication and did not transfer ownership of
  // any durable frontier to a successor.  Earlier rolling hand-offs within
  // the same slot must not suppress the operation's one final lease sweep.
  durableFrontierHandedToContinuation = false;
  return result;
}
catch (const DbWriteCoordinator::Cancelled&)
{
  if (publicationCommitted)
  {
    durableFrontierHandedToContinuation = false;
    return result;
  }
  result.cancelled = true;
  return commitCancelledRun();
}
catch (const std::exception& error)
{
  if (publicationCommitted)
  {
    durableFrontierHandedToContinuation = false;
    return result;
  }
  result.errorMessage = QString::fromUtf8(error.what());
  cleanupStagedRun();
  return result;
}
}

}  // namespace scan_internal
