#include "ScanSlotRunner.h"

#include "DatabaseManager.h"
#include "Diagnostics.h"
#include "DurableScanState.h"
#include "FileIdentity.h"
#include "FileIdentityQt.h"
#include "IntrinsicPathPolicy.h"
#include "JournalCursorPolicy.h"
#include "NativeDirectoryWalker.h"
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
#include <QtCore/QStorageInfo>
#include <QtCore/QUuid>
#include <QtSql/QSqlDatabase>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <thread>
#include <utility>
#include <variant>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace scan_internal {

using namespace std::chrono_literals;

namespace {

[[nodiscard]] QString currentProcessUsnTokenDiagnostic()
{
#ifdef Q_OS_WIN
  HANDLE rawToken = nullptr;
  if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &rawToken) == FALSE)
  {
    return QStringLiteral("pid=%1 token_query_error=%2")
      .arg(GetCurrentProcessId())
      .arg(GetLastError());
  }
  const auto tokenGuard = qScopeGuard([&]() { static_cast<void>(CloseHandle(rawToken)); });
  TOKEN_ELEVATION elevation{};
  DWORD returned = 0;
  const bool elevated =
    GetTokenInformation(rawToken, TokenElevation, &elevation, sizeof(elevation), &returned) != FALSE
    && elevation.TokenIsElevated != 0;

  LUID manageVolumeLuid{};
  const bool luidAvailable =
    LookupPrivilegeValueW(nullptr, SE_MANAGE_VOLUME_NAME, &manageVolumeLuid) != FALSE;
  QString privilegeState = QStringLiteral("lookup-failed");
  DWORD privilegeBytes = 0;
  static_cast<void>(GetTokenInformation(rawToken, TokenPrivileges, nullptr, 0, &privilegeBytes));
  if (luidAvailable && privilegeBytes > 0 && GetLastError() == ERROR_INSUFFICIENT_BUFFER)
  {
    QByteArray storage(static_cast<qsizetype>(privilegeBytes), Qt::Uninitialized);
    if (GetTokenInformation(
          rawToken, TokenPrivileges, storage.data(), privilegeBytes, &privilegeBytes) != FALSE)
    {
      const auto* privileges = reinterpret_cast<const TOKEN_PRIVILEGES*>(storage.constData());
      privilegeState = QStringLiteral("absent");
      for (DWORD index = 0; index < privileges->PrivilegeCount; ++index)
      {
        const LUID_AND_ATTRIBUTES& privilege = privileges->Privileges[index];
        if (
          privilege.Luid.LowPart == manageVolumeLuid.LowPart
          && privilege.Luid.HighPart == manageVolumeLuid.HighPart)
        {
          privilegeState = (privilege.Attributes & SE_PRIVILEGE_ENABLED) != 0
                             ? QStringLiteral("enabled")
                             : QStringLiteral("present-disabled");
          break;
        }
      }
    }
    else
    {
      privilegeState = QStringLiteral("query-failed-%1").arg(GetLastError());
    }
  }
  return QStringLiteral("pid=%1 elevated=%2 SeManageVolumePrivilege=%3")
    .arg(GetCurrentProcessId())
    .arg(elevated ? 1 : 0)
    .arg(privilegeState);
#else
  return QStringLiteral("application-token=not-applicable");
#endif
}

}  // namespace

std::optional<bool> PipelineSlotRunner::reapRetiredPrepared(const bool waitForReturn)
{
  if (operationResources == nullptr || !operationResources->rollingRetiredPrepared)
  {
    return true;
  }
  const std::shared_ptr<OperationResources::RetiredPreparedSlot> retired =
    operationResources->rollingRetiredPrepared;
  if (retired->readinessWatchdog.valid())
  {
    if (!waitForReturn
        && retired->readinessWatchdog.wait_for(std::chrono::milliseconds{0})
             != std::future_status::ready)
    {
      return std::nullopt;
    }
    retired->readinessWatchdog.wait();
    retired->readinessWatchdog = {};
  }
  if (retired->future.valid())
  {
    if (!waitForReturn
        && retired->future.wait_for(std::chrono::milliseconds{0})
             != std::future_status::ready)
    {
      return std::nullopt;
    }
    retired->future.wait();
    try
    {
      const ScanResult& retiredResult = retired->future.get();
      if (!retiredResult.errorMessage.isEmpty() && !retiredResult.cancelled)
      {
        qCWarning(dedup::diagnostics::scan).noquote()
          << QStringLiteral("Prepared rolling slot %1 returned with an error: %2")
               .arg(retired->sequence)
               .arg(retiredResult.errorMessage);
      }
    }
    catch (const std::exception& error)
    {
      qCWarning(dedup::diagnostics::scan).noquote()
        << QStringLiteral("Prepared rolling slot %1 failed while returning: %2")
             .arg(retired->sequence)
             .arg(QString::fromUtf8(error.what()));
    }
    catch (...)
    {
      qCWarning(dedup::diagnostics::scan).noquote()
        << QStringLiteral("Prepared rolling slot %1 failed while returning.")
             .arg(retired->sequence);
    }
  }

  const std::shared_ptr<DbWriteCoordinator> retiredCoordinator =
    retired->resources ? retired->resources->writeCoordinator : nullptr;
  const std::shared_ptr<PreparedLeaseRecoveryState> retiredLeaseRecovery =
    retired->resources ? retired->resources->preparedLeaseRecovery : nullptr;
  const std::optional<PreparedLeaseRecoverySnapshot> retiredPendingLeaseReturn =
    retiredLeaseRecovery ? retiredLeaseRecovery->snapshot() : std::nullopt;
  if (retiredPendingLeaseReturn.has_value() && !retiredCoordinator)
  {
    qCWarning(dedup::diagnostics::scan).noquote()
      << QStringLiteral("Prepared exact lease recovery cannot run without a database writer.");
    return std::nullopt;
  }
  if ((retired->runId > 0 || retiredPendingLeaseReturn.has_value()) && retiredCoordinator)
  {
    // Queue this delete once and let the next rolling boundary pick up the result. Waiting for it
    // here would hold up Head's next commit, and a cleanup error would discard a valid Head
    // boundary.
    if (!retired->cleanupFuture.valid())
    {
      invokeBeforePreparedLeaseCleanupForTesting(request, retired->runId);
      try
      {
        auto cleanupFuture =
          retiredCoordinator
            ->submitCancellable(
              [abandonedRunId = retired->runId,
               retiredPendingLeaseReturn,
               beforeReturnCurrentTakeFileLeasesForTesting =
                 request.beforeReturnCurrentTakeFileLeasesForTesting](
                QSqlDatabase& writeDatabase) {
                if (beforeReturnCurrentTakeFileLeasesForTesting)
                {
                  // First safe place to return the leases once the Prepared future is done. The
                  // test hook runs here too, so a failed first return exercises this retry.
                  beforeReturnCurrentTakeFileLeasesForTesting(true);
                }
                return cleanupPreparedLeaseAndRun(
                  writeDatabase, abandonedRunId, retiredPendingLeaseReturn);
              },
              std::stop_token{},
              DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion);
        retired->cleanupFuture = std::move(cleanupFuture).share();
      }
      catch (const std::exception& error)
      {
        qCWarning(dedup::diagnostics::scan).noquote()
          << QStringLiteral("Could not queue empty prepared rolling slot %1 cleanup: %2")
               .arg(retired->runId)
               .arg(QString::fromUtf8(error.what()));
        // Keep the retired slot occupied and let Head publish. The terminal guard makes one last
        // synchronous cleanup attempt.
        return std::nullopt;
      }
    }
    if (!waitForReturn
        && retired->cleanupFuture.wait_for(std::chrono::milliseconds{0})
             != std::future_status::ready)
    {
      return std::nullopt;
    }
    if (waitForReturn)
    {
      retired->cleanupFuture.wait();
    }
    try
    {
      const QString cleanupError = retired->cleanupFuture.get();
      retired->cleanupFuture = {};
      if (!cleanupError.isEmpty())
      {
        qCWarning(dedup::diagnostics::scan).noquote()
          << QStringLiteral("Could not return empty prepared rolling slot %1: %2")
               .arg(retired->runId)
               .arg(cleanupError);
        return std::nullopt;
      }
      if (retiredLeaseRecovery && retiredPendingLeaseReturn.has_value())
      {
        // The lease return and any run cleanup finished in the same cleanup future, so the recovery
        // proof can go now.
        retiredLeaseRecovery->clear();
      }
    }
    catch (const std::exception& error)
    {
      retired->cleanupFuture = {};
      qCWarning(dedup::diagnostics::scan).noquote()
        << QStringLiteral("Could not return empty prepared rolling slot %1: %2")
             .arg(retired->runId)
             .arg(QString::fromUtf8(error.what()));
      return std::nullopt;
    }
  }
  operationResources->rollingRetiredPrepared.reset();
  const std::shared_ptr<RollingSlotCommitGate> retiredReturnGate =
    retired->resources ? retired->resources->rollingCommitGate : nullptr;
  if (request.observeRollingSlotForTesting && retired->sequence > 0
      && retiredReturnGate && retiredReturnGate->claimReturnedNotification())
  {
    request.observeRollingSlotForTesting(retired->sequence, QStringLiteral("returned"));
  }
  return true;
}

void PipelineSlotRunner::settleQueuedPrepared()
{
  if (operationResources == nullptr || !operationResources->rollingPreparedHandoff)
  {
    return;
  }
  std::shared_ptr<OperationResources::RollingPreparedHandoff::QueuedSlot> queuedSlot;
  {
    std::lock_guard lock(operationResources->rollingPreparedHandoff->mutex);
    // Leave ownership in the handoff. The outer retirement path has to find this slot there to
    // retry its lease proof once the future is done.
    queuedSlot = operationResources->rollingPreparedHandoff->queued;
  }
  if (!queuedSlot || !queuedSlot->resources)
  {
    return;
  }
  const std::shared_ptr<OperationResources> queued = queuedSlot->resources;
  if (queued->rollingCommitGate)
  {
    queued->rollingCommitGate->requestPreparedAbort();
  }
  if (queuedSlot->future.valid())
  {
    queuedSlot->future.wait();
    try
    {
      static_cast<void>(queuedSlot->future.get());
    }
    catch (const std::exception& error)
    {
      qCWarning(dedup::diagnostics::scan).noquote()
        << QStringLiteral("Queued Prepared rolling slot failed while returning: %1")
             .arg(QString::fromUtf8(error.what()));
    }
    catch (...)
    {
      qCWarning(dedup::diagnostics::scan).noquote()
        << QStringLiteral("Queued Prepared rolling slot failed while returning.");
    }
  }
  if (queuedSlot->readinessWatchdog.valid())
  {
    queuedSlot->readinessWatchdog.wait();
  }
  qCInfo(dedup::diagnostics::scan).noquote()
    << QStringLiteral("Settled queued Prepared rolling successor during abort.");
}

bool PipelineSlotRunner::retirePreparedAfterReadinessDeadline()
{
  if (operationResources == nullptr
      || !operationResources->rollingPreparedFuture.valid())
  {
    return true;
  }
  if (operationResources->rollingRetiredPrepared)
  {
    result.errorMessage = QStringLiteral(
      "A previous Prepared rolling slot is still awaiting its return boundary.");
    return false;
  }
  const std::shared_ptr<OperationResources> preparedResources =
    operationResources->rollingPreparedResources;
  if (!preparedResources || !preparedResources->rollingCommitGate)
  {
    result.errorMessage = QStringLiteral(
      "The Prepared rolling successor has no returnable operation resources.");
    return false;
  }
  preparedResources->rollingCommitGate->requestPreparedAbort();

  auto retired = std::make_shared<OperationResources::RetiredPreparedSlot>();
  retired->runId = std::exchange(operationResources->preparedRunId, qint64{0});
  retired->resources = std::move(operationResources->rollingPreparedResources);
  retired->future = std::exchange(
    operationResources->rollingPreparedFuture, std::shared_future<ScanResult>{});
  retired->readinessWatchdog = std::exchange(
    operationResources->rollingPreparedReadinessWatchdog, std::shared_future<void>{});
  retired->sequence = preparedResources->rollingHeadSlotSequence;
  if (operationResources->rollingPreparedHandoff)
  {
    std::lock_guard lock(operationResources->rollingPreparedHandoff->mutex);
    const auto& queued = operationResources->rollingPreparedHandoff->queued;
    if (queued && queued->resources == preparedResources)
    {
      // The predecessor resource is about to go away. Pass this return obligation on through the
      // handoff and never promote its timed-out future back into an active slot.
      retired->runId = queued->runId;
      retired->sequence = queued->sequence;
      queued->retired = retired;
    }
  }
  operationResources->rollingPreparedReadinessDeadlineMs = 0;
  operationResources->rollingPreparedSlotSequence = 0;
  operationResources->rollingPreparedSlotState = QStringLiteral("returning");
  operationResources->rollingPreparedReservedCandidates = 0;
  operationResources->rollingPreparedResources.reset();
  operationResources->rollingRetiredPrepared = std::move(retired);
  return true;
}

void PipelineSlotRunner::serviceForwardedDiscovery()
{
  if (operationResources == nullptr || !operationResources->durableDiscoveryProducer
      || !operationResources->forwardedDiscovery)
  {
    return;
  }
  const auto producer = operationResources->durableDiscoveryProducer;
  const auto forwarded = operationResources->forwardedDiscovery;
  forwarded->bindContext(
    operationResources->durableSession.sessionId,
    request.context.dataEpoch,
    operationResources->durableSession.generation,
    operationResources->durableSession.configurationDigest);
  if (forwarded->terminal())
  {
    return;
  }
  const auto servicePlanFence = [&]() {
    const auto ticket = operationResources->candidatePlanFence;
    std::unique_lock ticketLock(ticket->mutex);
    if (ticket->retiring)
    {
      return;
    }
    if (ticket->future.valid())
    {
      if (ticket->future.wait_for(std::chrono::milliseconds{0})
          != std::future_status::ready)
      {
        return;
      }
      const auto completed = ticket->future.get();
      ticket->future = {};
      if (ticket->stopSource.stop_requested()
          || (scanControl && (scanControl->cancellationRequested()
              || scanControl->authorizationEpoch() != completed.identity.authorizationEpoch)))
      {
        ticket->attemptedSessionId = 0;
        ticket->retryNotBefore = {};
        ticket->retryDelay = std::chrono::milliseconds{250};
        return;
      }
      std::unique_lock lock(forwarded->mutex);
      if (completed.sessionId != forwarded->sessionId
          || completed.identity.authorizationEpoch != forwarded->authorizationEpoch
          || completed.identity.generation != forwarded->candidatePlanGeneration
          || completed.identity.configurationDigest != forwarded->configurationDigest)
      {
        return;
      }
      if (!completed.error.isEmpty())
      {
        forwarded->error = completed.error;
        return;
      }
      if (completed.plan && completed.plan->candidatePlanIdentityStale)
      {
        // Retrying can't make this ticket valid again. End the old operation at its safe boundary.
        // A fresh request owns whatever generation/configuration replaced this plan.
        forwarded->cancelled = true;
        ++forwarded->revision;
        ticket->retryNotBefore = {};
        // Stop callbacks run inline and may take other coordinator locks. Never run them while
        // holding the forwarded-state mutex.
        lock.unlock();
        ticketLock.unlock();
        if (scanControl)
        {
          static_cast<void>(scanControl->requestCancellation(
            dedup::ScanCancellationOrigin::ConfigurationMutation));
        }
        if (request.observeAsyncCandidatePlanIdentityStaleForTesting)
        {
          request.observeAsyncCandidatePlanIdentityStaleForTesting();
        }
        return;
      }
      if (completed.plan && completed.plan->candidateCountValid
          && completed.plan->discoveredCandidatesExact)
      {
        forwarded->exactCandidateCount = completed.plan->discoveredCandidates;
        forwarded->provisionalCandidateCount = -1;
        forwarded->discoveredCandidates = qMax(
          forwarded->discoveredCandidates, forwarded->exactCandidateCount);
        forwarded->frontierClosedGeneration = completed.identity.generation;
        // Keep frontierDrained for the foreground reducer. The exact count no longer waits for the
        // current validator to return.
        ++forwarded->revision;
      }
      else
      {
        const bool invalidPlanSettled =
          completed.plan && !completed.plan->candidateCountValid
          && completed.plan->candidatePlanState == dedup::DiscoveryCandidatePlanState::Partial;
        if (completed.plan)
        {
          // A fence that ran to the end but stayed open knows whether only traversal retries are
          // left. Deferred proofs keep the last estimate.
          const qint64 provisional =
            completed.plan->candidateCountValid && completed.plan->candidatePlanProvisional
              ? completed.plan->discoveredCandidates : qint64{-1};
          if (provisional != forwarded->provisionalCandidateCount)
          {
            forwarded->provisionalCandidateCount = provisional;
            if (provisional >= 0)
            {
              forwarded->discoveredCandidates = qMax(
                forwarded->discoveredCandidates, provisional);
            }
            ++forwarded->revision;
          }
        }
        if (invalidPlanSettled)
        {
          // An invalidated plan can't close in this generation. Stop retrying until a new session,
          // epoch or generation starts.
          ticket->retryNotBefore = SteadyClock::time_point::max();
        }
        else
        {
          // Root-proof contention or an uncommitted producer fence doesn't mean rejection. Retry
          // the same context later without spinning on the native probe or the single writer.
          ticket->retryNotBefore = SteadyClock::now() + ticket->retryDelay;
          ticket->retryDelay = std::min(
            ticket->retryDelay * 2, std::chrono::milliseconds{60'000});
        }
      }
      return;
    }
    if (producer->hasPendingWork() || producer->serviceRunning()
        || (scanControl && (scanControl->cancellationRequested()
            || scanControl->pauseRequested.load(std::memory_order_acquire))))
    {
      return;
    }
    qint64 sessionId = 0;
    dedup::DiscoveryCandidatePlanIdentity identity;
    {
      std::lock_guard lock(forwarded->mutex);
      if (!forwarded->frontierDrained || forwarded->cancelled
          || forwarded->storageBlocked || !forwarded->error.isEmpty()
          || forwarded->frontierClosedGeneration == forwarded->candidatePlanGeneration)
      {
        return;
      }
      sessionId = forwarded->sessionId;
      identity.generation = forwarded->candidatePlanGeneration;
      identity.authorizationEpoch = forwarded->authorizationEpoch;
      identity.configurationDigest = operationResources->durableSession.configurationDigest;
    }
    if (ticket->attemptedSessionId == sessionId
        && ticket->attemptedEpoch == identity.authorizationEpoch
        && ticket->attemptedGeneration == identity.generation)
    {
      if (SteadyClock::now() < ticket->retryNotBefore)
      {
        return;
      }
    }
    else
    {
      ticket->retryDelay = std::chrono::milliseconds{250};
    }
    ticket->attemptedSessionId = sessionId;
    ticket->attemptedEpoch = identity.authorizationEpoch;
    ticket->attemptedGeneration = identity.generation;
    ticket->stopSource = std::stop_source{};
    // The consumed FrontierDrained service and the drained event mailbox give the final membership
    // acknowledgement. No new producer command is admitted while needsForegroundFence() is true.
    // The ticket proves all physical roots again, then checks the context inside the same
    // transaction as the directory/journal/volume closure fence.
    ticket->future = std::async(
      std::launch::async,
      [inputs = producer->inputs(), sessionId, identity,
       stopSource = ticket->stopSource, scanControl = this->scanControl,
       writer = operationResources->writeCoordinator,
       scheduler = operationResources->workScheduler,
       journalBaselines = operationResources->journalBaselines,
       materializer = operationResources->journalMaterializer, forwarded,
       mediaMode = request.mediaMode,
       nativeOptions = [&]() {
         BoundedUsnOptions options;
         options.taskGroupId = ticket->taskGroupId;
         options.beforeNativeOperationForTesting = request.beforeUsnNativeOperationForTesting;
         options.observeAdmissionForTesting = request.observeUsnAdmissionForTesting;
         options.afterPromiseCompletionForTesting = request.afterUsnPromiseCompletionForTesting;
         options.queryOverrideForTesting = request.usnQueryOverrideForTesting;
         options.readOverrideForTesting = request.usnReadOverrideForTesting;
         options.resolveOverrideForTesting = request.usnResolveOverrideForTesting;
         return options;
       }(),
       beforeAsyncFence = request.beforeAsyncCandidatePlanFenceForTesting,
       beforeRoot = request.beforeScopeLocatorRevalidationForTesting,
       beforeClose = request.beforeCandidatePlanClosureForTesting]() mutable {
        const dedup::diagnostics::OperationScope operation(inputs.operationId);
        const auto startedAt = SteadyClock::now();
        OperationResources::CandidatePlanFenceTicket::Result outcome;
        outcome.sessionId = sessionId;
        outcome.identity = identity;
        QString fenceOutcome = QStringLiteral("root-proof-deferred");
        const auto logFence = qScopeGuard([&]() {
          qCInfo(dedup::diagnostics::scan).noquote()
            << QStringLiteral(
                 "candidate_plan_async_fence session=%1 generation=%2 epoch=%3 outcome=%4 elapsed_ms=%5")
                 .arg(sessionId).arg(identity.generation).arg(identity.authorizationEpoch)
                 .arg(fenceOutcome)
                 .arg(std::chrono::duration_cast<std::chrono::milliseconds>(
                   SteadyClock::now() - startedAt).count());
          if (!outcome.error.isEmpty())
          {
            qCWarning(dedup::diagnostics::scan).noquote()
              << QStringLiteral("candidate_plan_async_fence_failure session=%1 generation=%2 detail=%3")
                   .arg(sessionId).arg(identity.generation).arg(outcome.error);
          }
        });
        try
        {
          std::stop_callback parentStop(inputs.stopToken, [stopSource]() mutable {
            stopSource.request_stop();
          });
          const auto cancelled = [&]() {
            return stopSource.stop_requested()
              || (inputs.cancellationToken && inputs.cancellationToken->load())
              || (scanControl && (scanControl->cancellationRequested()
                  || scanControl->pauseRequested.load(std::memory_order_acquire)
                  || scanControl->authorizationEpoch() != identity.authorizationEpoch));
          };
          if (beforeAsyncFence && !beforeAsyncFence())
          {
            return outcome;
          }
          const auto snapshot = inputs.authorizationSnapshot;
          if (cancelled() || !snapshot
              || snapshot->authorizationEpoch() != identity.authorizationEpoch)
          {
            return outcome;
          }
          for (qsizetype index = 0;
               index < static_cast<qsizetype>(snapshot->authorizedScopes().size()); ++index)
          {
            if (cancelled())
            {
              return outcome;
            }
            if (beforeRoot)
            {
              beforeRoot(static_cast<int>(index));
            }
            dedup::ScopeAuthorizationOptions options;
            options.stopToken = stopSource.get_token();
            options.cancellationToken = inputs.cancellationToken;
            if (!revalidateScanScope(
                  std::move(options), snapshot, index, u"async_candidate_plan").matches())
            {
              // An occupied or mismatched root proves nothing. The foreground quarantine/recovery
              // path deals with it.
              return outcome;
            }
          }
          if (cancelled())
          {
            return outcome;
          }
          nativeOptions.stopToken = stopSource.get_token();
          nativeOptions.cancellationToken = inputs.cancellationToken;
          const auto journalFence = captureJournalPlanFences(
            writer, scheduler, snapshot->handleBudget(), sessionId, identity,
            journalBaselines, nativeOptions, cancelled);
          if (journalFence.staleIdentity)
          {
            outcome.plan = dedup::DiscoveryProgress{};
            outcome.plan->candidatePlanIdentityStale = true;
            fenceOutcome = QStringLiteral("stale-plan-identity");
            return outcome;
          }
          if (!journalFence.error.isEmpty())
          {
            outcome.error = journalFence.error;
            fenceOutcome = QStringLiteral("failed");
            return outcome;
          }
          if (!journalFence.ready || cancelled())
          {
            fenceOutcome = QStringLiteral("journal-fence-deferred");
            return outcome;
          }
          JournalPlanMaterializationInputs materializationInputs;
          materializationInputs.writer = writer;
          materializationInputs.scheduler = scheduler;
          materializationInputs.authorizationSnapshot = snapshot;
          materializationInputs.scanControl = scanControl;
          materializationInputs.nativeOptions = nativeOptions;
          // The fence ticket is a short poll. Only the operation/pause token controls the actor's
          // lifetime.
          materializationInputs.nativeOptions.stopToken = inputs.stopToken;
          materializationInputs.sessionId = sessionId;
          materializationInputs.identity = identity;
          materializationInputs.baselines = journalBaselines;
          materializationInputs.databasePath = inputs.databasePath;
          materializationInputs.scopes = inputs.scopes;
          for (const QString& scope : inputs.scopes)
          {
            materializationInputs.normalizedScopePrefixes.push_back(normalizedScopePrefix(scope));
          }
          for (const QString& excluded : inputs.excludedScopes + inputs.locatorOnlyExcludedScopes)
          {
            materializationInputs.normalizedExcludedScopePrefixes.push_back(
              normalizedScopePrefix(excluded));
          }
          materializationInputs.mediaMode = mediaMode;
          materializationInputs.operationId = inputs.operationId;
          materializationInputs.observeCommittedMembership =
            [forwarded, scanControl, sessionId, identity](const qint64 count) {
              std::lock_guard lock(forwarded->mutex);
              if ((scanControl && (scanControl->cancellationRequested()
                      || scanControl->pauseRequested.load(std::memory_order_acquire)))
                  || forwarded->sessionId != sessionId
                  || forwarded->authorizationEpoch != identity.authorizationEpoch
                  || forwarded->candidatePlanGeneration != identity.generation
                  || forwarded->configurationDigest != identity.configurationDigest)
              {
                return;
              }
              if (count > forwarded->discoveredCandidates)
              {
                forwarded->discoveredCandidates = count;
                ++forwarded->revision;
              }
            };
          const auto materialized = materializer->service(std::move(materializationInputs));
          if (materialized.staleIdentity)
          {
            outcome.plan = dedup::DiscoveryProgress{};
            outcome.plan->candidatePlanIdentityStale = true;
            fenceOutcome = QStringLiteral("stale-materialization-identity");
            return outcome;
          }
          if (!materialized.error.isEmpty())
          {
            outcome.error = materialized.error;
            fenceOutcome = QStringLiteral("journal-materialization-failed");
            return outcome;
          }
          if (!materialized.complete || cancelled())
          {
            fenceOutcome = QStringLiteral("journal-materialization-pending");
            return outcome;
          }
          outcome = writer->submitCancellable(
            [sessionId, identity, beforeClose](QSqlDatabase& database) {
              OperationResources::CandidatePlanFenceTicket::Result closed;
              closed.sessionId = sessionId;
              closed.identity = identity;
              if (beforeClose)
              {
                beforeClose();
              }
              closed.plan = dedup::DurableScanState::closeCandidatePlanIfDiscoverySettled(
                database, sessionId, &closed.error, true, &identity);
              return closed;
            }, stopSource.get_token(),
            DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion).get();
          fenceOutcome = outcome.plan && outcome.plan->discoveredCandidatesExact
            ? QStringLiteral("closed") : QStringLiteral("durable-producers-pending");
          if (outcome.plan && outcome.plan->candidatePlanIdentityStale)
          {
            fenceOutcome = QStringLiteral("stale-plan-identity");
          }
          if (!outcome.error.isEmpty())
          {
            fenceOutcome = QStringLiteral("failed");
          }
        }
        catch (const DbWriteCoordinator::Cancelled&)
        {
          fenceOutcome = QStringLiteral("cancelled");
        }
        catch (const std::exception& error)
        {
          outcome.error = QString::fromUtf8(error.what());
        }
        return outcome;
      }).share();
  };
  [[maybe_unused]] const auto forwardedObservationGuard = qScopeGuard([&]() {
    if (!request.observeForwardedDiscoveryServiceForTesting)
    {
      return;
    }
    quint64 revision = 0;
    qint64 discovered = 0;
    {
      std::lock_guard lock(forwarded->mutex);
      revision = forwarded->revision;
      discovered = forwarded->discoveredCandidates;
    }
    request.observeForwardedDiscoveryServiceForTesting(
      operationResources->rollingHeadSlotSequence, revision, discovered);
  });
  [[maybe_unused]] const auto forwardedProgressGuard = qScopeGuard([&]() {
    try
    {
      servicePlanFence();
    }
    catch (const std::exception& error)
    {
      std::lock_guard lock(forwarded->mutex);
      forwarded->error = QString::fromUtf8(error.what());
    }
    catch (...)
    {
      std::lock_guard lock(forwarded->mutex);
      forwarded->error = QStringLiteral("The asynchronous candidate-plan fence failed.");
    }
    const auto sink = operationResources->rollingProgressSink;
    if (!sink)
    {
      return;
    }
    quint64 revision = 0;
    qint64 discovered = 0;
    QString directory;
    qint64 directoryEntries = 0;
    qint64 directoryFiles = 0;
    qint64 exactCount = -1;
    qint64 provisionalCount = -1;
    {
      std::lock_guard lock(forwarded->mutex);
      revision = forwarded->revision;
      discovered = forwarded->discoveredCandidates;
      directory = forwarded->currentDirectory;
      directoryEntries = forwarded->currentDirectoryEntries;
      directoryFiles = forwarded->currentDirectoryFiles;
      exactCount = forwarded->exactCandidateCount;
      provisionalCount = forwarded->provisionalCandidateCount;
    }
    const qint64 nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
      SteadyClock::now().time_since_epoch()).count();
    const auto publicationFence = operationResources->preparedProgressPublicationFence;
    const auto publicationState =
      operationResources->rollingPreparedResources
        && operationResources->rollingPreparedResources->rollingCommitGate
      ? operationResources->rollingPreparedResources->rollingCommitGate
          ->progressPublicationState
      : std::shared_ptr<PreparedProgressPublicationState>{};
    if (publicationFence
        && !publicationFence->tryBegin(
          publicationState,
          scanControl != nullptr
            && scanControl->pauseRequested.load(std::memory_order_acquire)))
    {
      return;
    }
    [[maybe_unused]] const auto publicationGuard = qScopeGuard([publicationFence]() {
      if (publicationFence)
      {
        publicationFence->finish();
      }
    });
    static_cast<void>(sink->publishDiscoveryOverlay(
      operationResources->durableSession.sessionId,
      request.context.dataEpoch,
      operationResources->durableSession.generation,
      revision,
      nowMs,
      discovered,
      directory,
      directoryEntries,
      directoryFiles,
      exactCount,
      provisionalCount));
  });
  if (forwarded->discoveryClosed() || forwarded->needsForegroundFence()
      || (scanControl != nullptr
          && (scanControl->cancellationRequested()
              || scanControl->pauseRequested.load(std::memory_order_acquire))))
  {
    return;
  }

  auto foldEvents = [&]() {
    const auto events = producer->takeEvents();
    if (producer->eventContractFailed())
    {
      std::lock_guard lock(forwarded->mutex);
      forwarded->recoverLeases = true;
      forwarded->error = QStringLiteral(
        "The forwarded discovery event sequence is invalid.");
    }
    if (events.empty())
    {
      return;
    }
    std::lock_guard lock(forwarded->mutex);
    const auto add64 = [](const qint64 left, const qint64 right) {
      return right > std::numeric_limits<qint64>::max() - left
        ? std::numeric_limits<qint64>::max()
        : left + right;
    };
    for (const DurableDiscoveryProducer::Event& event : events)
    {
      if (event.sessionId != operationResources->durableSession.sessionId
          || event.authorizationEpoch != request.context.dataEpoch)
      {
        forwarded->recoverLeases = true;
        forwarded->error = QStringLiteral(
          "The forwarded discovery event does not match the current scan context.");
        continue;
      }
      forwarded->sessionId = event.sessionId;
      forwarded->authorizationEpoch = event.authorizationEpoch;
      forwarded->revision = qMax(forwarded->revision, event.sequence);
      std::visit(
        [&](const auto& payload) {
          using Payload = std::decay_t<decltype(payload)>;
          if constexpr (std::is_same_v<Payload, DurableDiscoveryProducer::DirectoryLeased>)
          {
            if (payload.directory.has_value() && payload.directory->scopeOrdinal >= 0)
            {
              forwarded->touchedScopes.insert(payload.directory->scopeOrdinal);
            }
          }
          else if constexpr (
            std::is_same_v<Payload, DurableDiscoveryProducer::EnumerationAppended>)
          {
            forwarded->durableMutation = true;
            forwarded->discoveredCandidates = qMax(
              forwarded->discoveredCandidates, payload.discoveredCandidatesAfterCommit);
            operationResources->durableBreakdown->delta(
              event.sessionId, event.authorizationEpoch, forwarded->candidatePlanGeneration,
              payload.scopeIndex,
              0, payload.insertedChildDirectories, 0, payload.insertedCandidates,
              payload.appendSequence);
          }
          else if constexpr (
            std::is_same_v<Payload, DurableDiscoveryProducer::DirectoryFinished>)
          {
            forwarded->durableMutation = true;
            forwarded->partialAttention =
              forwarded->partialAttention || payload.traversalIncomplete;
            // A directory queued for a traversal retry is pending again.
            const bool completedEmpty = !payload.traversalRetryScheduled
              && payload.committedChildDirectories == 0
              && payload.committedCandidates == 0;
            operationResources->durableBreakdown->delta(
              event.sessionId, event.authorizationEpoch, forwarded->candidatePlanGeneration,
              payload.scopeIndex,
              completedEmpty ? 1 : 0, completedEmpty ? -1 : 0, 0, 0,
              payload.mutationSequence);
            if (payload.traversalIncomplete)
            {
              forwarded->skippedDirectories = add64(forwarded->skippedDirectories, 1);
            }
            if (payload.scopeIndex >= 0)
            {
              forwarded->touchedScopes.insert(payload.scopeIndex);
            }
          }
          else if constexpr (
            std::is_same_v<Payload, DurableDiscoveryProducer::DirectoryDisposition>)
          {
            forwarded->durableMutation = true;
            // A vanished directory left the frontier without a rejection and a replaced one is
            // pending again, so neither counts as rejected or as skipped coverage.
            if (!payload.vanished && !payload.replaced)
            {
              forwarded->skippedDirectories = add64(forwarded->skippedDirectories, 1);
            }
            if (!payload.replaced)
            {
              operationResources->durableBreakdown->delta(
                event.sessionId, event.authorizationEpoch, forwarded->candidatePlanGeneration,
                payload.scopeIndex,
                0, -1, payload.vanished ? 0 : 1, 0, payload.mutationSequence);
            }
          }
          else if constexpr (std::is_same_v<Payload, DurableDiscoveryProducer::Progress>)
          {
            if (forwarded->currentDirectory != payload.directoryPath)
            {
              forwarded->currentDirectory = payload.directoryPath;
              forwarded->currentDirectoryEntries = 0;
              forwarded->currentDirectoryFiles = 0;
            }
            forwarded->currentDirectoryEntries = add64(
              forwarded->currentDirectoryEntries, qMax<qint64>(0, payload.entriesProcessed));
            forwarded->currentDirectoryFiles = add64(
              forwarded->currentDirectoryFiles, qMax<qint64>(0, payload.filesDiscovered));
            forwarded->skippedInvalidEntries = add64(
              forwarded->skippedInvalidEntries, qMax<qint64>(0, payload.skippedInvalidEntries));
            forwarded->partialAttention =
              forwarded->partialAttention || payload.containsInvalidEntries;
          }
          else if constexpr (std::is_same_v<Payload, DurableDiscoveryProducer::StorageBlocked>)
          {
            forwarded->storageBlocked = true;
            forwarded->storageMessage = payload.message;
          }
          else if constexpr (std::is_same_v<Payload, DurableDiscoveryProducer::Error>)
          {
            forwarded->recoverLeases = forwarded->recoverLeases || payload.recoverLeases;
            if (forwarded->error.isEmpty())
            {
              forwarded->error = payload.message;
            }
          }
          else if constexpr (std::is_same_v<Payload, DurableDiscoveryProducer::Cancelled>)
          {
            forwarded->cancelled = true;
          }
        },
        event.payload);
    }
  };

  const auto consumePoll = [&](const DurableDiscoveryProducer::ServicePoll& poll) {
    if (poll.status != DurableDiscoveryProducer::PollStatus::Ready
        && poll.status != DurableDiscoveryProducer::PollStatus::Failed)
    {
      return;
    }
    std::lock_guard lock(forwarded->mutex);
    const auto& service = poll.result;
    if (service.sessionId != operationResources->durableSession.sessionId
        || service.authorizationEpoch != request.context.dataEpoch)
    {
      forwarded->recoverLeases = true;
      forwarded->error = QStringLiteral(
        "The forwarded discovery service does not match the current scan context.");
      return;
    }
    forwarded->sessionId = service.sessionId;
    forwarded->authorizationEpoch = service.authorizationEpoch;
    forwarded->frontierDrained = forwarded->frontierDrained
      || service.status == DurableDiscoveryProducer::ServiceStatus::FrontierDrained;
    forwarded->nativeWait = service.nativeWait;
    if (poll.status == DurableDiscoveryProducer::PollStatus::Failed
        || service.status == DurableDiscoveryProducer::ServiceStatus::Failed)
    {
      forwarded->recoverLeases = true;
      if (forwarded->error.isEmpty())
      {
        forwarded->error = service.error.isEmpty()
          ? QStringLiteral("The forwarded discovery service failed.")
          : service.error;
      }
    }
    else if (service.status == DurableDiscoveryProducer::ServiceStatus::StorageBlocked)
    {
      forwarded->storageBlocked = true;
      forwarded->storageMessage = service.error;
    }
    else if (service.status == DurableDiscoveryProducer::ServiceStatus::Cancelled
             || service.cancelled)
    {
      forwarded->cancelled = true;
    }
  };

  DurableDiscoveryProducer::ServicePoll poll = producer->pollService(false);
  consumePoll(poll);
  foldEvents();
  if (poll.status == DurableDiscoveryProducer::PollStatus::Waiting
      || producer->serviceRunning() || forwarded->needsForegroundFence())
  {
    return;
  }
  const auto advanceRequest = DurableDiscoveryProducer::AdvanceRequest{
    .directoryBudget = 8,
    .settleCurrentDirectoryOnly = false,
    .maximumServiceMs = 10};
  if (!producer->enqueueService(advanceRequest))
  {
    if (producer->mailboxFailed() || producer->eventContractFailed())
    {
      std::lock_guard lock(forwarded->mutex);
      forwarded->recoverLeases = true;
      forwarded->error = QStringLiteral(
        "The forwarded discovery service mailbox could not accept a request.");
    }
    return;
  }
  poll = producer->pollService(false);
  consumePoll(poll);
  foldEvents();
}

BoundedUsnOptions PipelineSlotRunner::boundedUsnOptions()
{
  BoundedUsnOptions options;
  options.stopToken = scanStopToken;
  options.taskGroupId = schedulerTaskGroupId;
  options.cancellationToken =
    scanControl == nullptr ? request.context.cancellationToken : nullptr;
  options.beforeNativeOperationForTesting = request.beforeUsnNativeOperationForTesting;
  options.observeAdmissionForTesting = request.observeUsnAdmissionForTesting;
  options.afterPromiseCompletionForTesting = request.afterUsnPromiseCompletionForTesting;
  options.queryOverrideForTesting = request.usnQueryOverrideForTesting;
  options.readOverrideForTesting = request.usnReadOverrideForTesting;
  options.resolveOverrideForTesting = request.usnResolveOverrideForTesting;
  return options;
}

void PipelineSlotRunner::captureProcessedBaseline(const dedup::DiscoveryProgress& progress)
{
  // DiscoveryProgress covers the session and has no generation column. The ScanResult generation is
  // refreshed right after each session/fallback boundary, so use that one.
  const int generation = qMax(0, result.candidatePlanGeneration);
  const int baselineGeneration = generation;
  if (operationResources != nullptr)
  {
    const bool generationChanged =
      baselineGeneration > 0
      && operationResources->processedBaselineGeneration != baselineGeneration;
    if (!operationResources->processedBaselineKnown || generationChanged)
    {
      const qint64 durableProcessed = qMax<qint64>(0, progress.filesProcessed);
      const qint64 currentPassProcessed = qMax<qint64>(
        0, static_cast<qint64>(result.processed));
      const qint64 priorPassProcessed = qMax<qint64>(
        0, operationResources->processedBeforeCurrentPass);
      const qint64 operationLocalProcessed =
        currentPassProcessed > std::numeric_limits<qint64>::max() - priorPassProcessed
          ? std::numeric_limits<qint64>::max()
          : priorPassProcessed + currentPassProcessed;
      // `filesProcessed` is the session's saved total, while `result.processed` counts this
      // operation only. After a generation change the total can include work from the old
      // generation. Subtract what this operation already shows in its local counter before latching
      // the new baseline.
      operationResources->processedBaseline = durableProcessed > operationLocalProcessed
        ? durableProcessed - operationLocalProcessed
        : 0;
      operationResources->processedBaselineGeneration = baselineGeneration;
      operationResources->processedBaselineKnown = true;
    }
    result.processedBaseline = operationResources->processedBaseline;
    result.processedBaselineKnown = operationResources->processedBaselineKnown;
    return;
  }

  // Production keeps OperationResources across takes. The local fallback is for direct/test calls,
  // so later snapshots of the same generation don't turn newly finished rows into a second
  // baseline.
  if (!result.processedBaselineKnown)
  {
    result.processedBaseline = qMax<qint64>(0, progress.filesProcessed);
    result.processedBaselineKnown = true;
  }
}

DurableDiscoveryProducer::Inputs PipelineSlotRunner::makeDurableDiscoveryProducerInputs()
{
  const qint64 maxSpool = request.maximumSpooledDiscoveryFilesOverrideForTesting > 0
    ? request.maximumSpooledDiscoveryFilesOverrideForTesting
    : dedup::kMaximumSpooledDiscoveryFiles;
  const qint64 resumeSpool = request.resumeSpooledDiscoveryFilesOverrideForTesting > 0
    ? (std::min)(request.resumeSpooledDiscoveryFilesOverrideForTesting, maxSpool)
    : (std::min)(dedup::kResumeSpooledDiscoveryFiles, maxSpool);
  return DurableDiscoveryProducer::Inputs{
    .sessionId = durableSession.sessionId,
    .authorizationEpoch = request.context.dataEpoch,
    .operationId = request.context.operationId,
    .databasePath = request.databasePath,
    .scopes = request.scopes,
    .excludedScopes = request.excludedScopes,
    .locatorOnlyExcludedScopes = request.locatorOnlyExcludedScopes,
    .authorizationSnapshot = authorizationSnapshot,
    .scanVolumePlan = operationResources != nullptr
      ? operationResources->scanVolumePlan
      : request.scanVolumePlanOverrideForTesting,
    .cancellationToken = scanControl == nullptr ? request.context.cancellationToken : nullptr,
    .stopToken = scanStopToken,
    .maximumSpooledDiscoveryFiles = maxSpool,
    .resumeSpooledDiscoveryFiles = resumeSpool,
  };
}

void PipelineSlotRunner::retainDurableProgressCache()
{
  if (operationResources == nullptr || !cachedDurableProgress.has_value())
  {
    return;
  }
  operationResources->durableProgressSessionId = durableSession.sessionId;
  operationResources->durableProgressGeneration = durableSession.generation;
  operationResources->durableProgressCache = cachedDurableProgress;
  operationResources->durableProgressCommittedAppendSequence =
    cachedDurableProgressCommittedAppendSequence;
}

void PipelineSlotRunner::clearInvalidatedCandidatePlanProgress()
{
  // The old membership rows stay in the database for later cleanup but no longer describe this
  // plan. Drop every in-memory copy of the count here, or the next progress packet would bring the
  // old number back.
  cachedDurableProgress.reset();
  cachedDurableProgressCommittedAppendSequence = 0;
  durableCandidateCountForProgress.store(0, std::memory_order_release);
  knownCandidatesForProgress.store(0, std::memory_order_release);
  durableCandidateExactCountForProgress.store(-1, std::memory_order_release);
  durableCandidateCountKnown.store(false, std::memory_order_release);
  candidatePlanClosed = false;
  result.candidatePlanInvalidated = true;
  candidatePlanInvalidationNotificationPending = true;
  result.candidatePlanCountSessionWide = false;
  result.plannedTotalFinal = false;
  result.discoveredCandidates = qMax<qint64>(0, static_cast<qint64>(result.processed));
  result.plannedTotal = result.discoveredCandidates;
  result.remainingKnown = 0;
  if (operationResources != nullptr)
  {
    operationResources->durableProgressCache.reset();
    operationResources->durableProgressSessionId = 0;
    operationResources->durableProgressCommittedAppendSequence = 0;
    operationResources->durableBreakdown->invalidate();
    if (operationResources->forwardedDiscovery)
    {
      operationResources->forwardedDiscovery->resetPlan(durableSession.generation);
    }
  }
}

void PipelineSlotRunner::publishDurableCandidatePlan(const dedup::DiscoveryProgress& progress)
{
  if (journalDeltaMode)
  {
    return;
  }
  qint64 observed = durableCandidateCountForProgress.load(std::memory_order_acquire);
  const qint64 candidateCount = qMax<qint64>(0, progress.discoveredCandidates);
  while (observed < candidateCount
         && !durableCandidateCountForProgress.compare_exchange_weak(
           observed, candidateCount, std::memory_order_release, std::memory_order_acquire))
  {
  }
  durableCandidateCountKnown.store(true, std::memory_order_release);
  // discovered_candidates is a session-wide lower bound kept up to date in the transactions, even
  // while candidate_count_valid is false. Only exactness depends on that flag. Ignoring the bound
  // would make every continuation restart the visible plan from the files found in that one take.
  if (progress.candidateCountValid && progress.discoveredCandidatesExact)
  {
    durableCandidateExactCountForProgress.store(candidateCount, std::memory_order_release);
    candidatePlanClosed = true;
    if (operationResources != nullptr && operationResources->forwardedDiscovery)
    {
      operationResources->forwardedDiscovery->acknowledgeFrontierClosed(
        durableSession.generation);
    }
  }
  else
  {
    durableCandidateExactCountForProgress.store(-1, std::memory_order_release);
    candidatePlanClosed = false;
  }
}

std::optional<dedup::DiscoveryProgress> PipelineSlotRunner::durableProgress(bool forceAuthoritative)
{
  DurableDiscoveryContinuation& durableDiscoveryContinuation = currentDiscoveryContinuation();
  if (std::exchange(preparedProgressRefreshForTestingPending, false))
  {
    if (*request.refreshPreparedDurableProgressForTesting)
    {
      cachedDurableProgress.reset();
      cachedDurableProgressCommittedAppendSequence = 0;
    }
    forceAuthoritative = true;
  }
  // All frontier changes of a foreground operation go through the write coordinator and are
  // mirrored into this cache below. Running the session-wide aggregates after every 2,048-file take
  // scans millions of frontier rows and cost 25-80 seconds per redispatch when measured. Recovery
  // and phase boundaries can still force a full refresh. Normal continuation uses the counters kept
  // in OperationResources.
  if (!forceAuthoritative && cachedDurableProgress.has_value())
  {
    captureProcessedBaseline(*cachedDurableProgress);
    publishDurableCandidatePlan(*cachedDurableProgress);
    return cachedDurableProgress;
  }
  // Only an invalidation racing the first read needs another query. Normal continuations, and
  // receipts that race an existing cache, add no aggregate work. A matching shared snapshot covers
  // races on the first read.
  for (int queryAttempt = 0; queryAttempt < 3; ++queryAttempt)
  {
    const quint64 beforeQueryRevision =
      operationResources ? operationResources->durableBreakdown->currentRevision() : 0;
    try
    {
      if (request.observeDurableProgressQueryForTesting)
      {
        request.observeDurableProgressQueryForTesting();
      }
      DurableDiscoveryProgressResult progressResponse;
      if (durableDiscoveryContinuation.writerContext)
      {
        progressResponse =
          durableDiscoveryContinuation.writerContext->progress(configuredAllExcludedScopes).get();
      }
      else
      {
        progressResponse =
          writeCoordinator
            ->submitCancellable(
              [sessionId = durableSession.sessionId,
               enabledExclusions = configuredAllExcludedScopes](QSqlDatabase& writeDatabase) {
                DurableDiscoveryProgressResult response;
                response.progress = dedup::DurableScanState::progress(
                  writeDatabase, sessionId, &response.error, enabledExclusions);
                return response;
              },
              scanStopToken,
              DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
            .get();
      }
      if (!progressResponse.error.isEmpty())
      {
        qCWarning(dedup::diagnostics::scan).noquote()
          << QStringLiteral("durable_progress_failed session=%1 error=%2")
               .arg(durableSession.sessionId)
               .arg(progressResponse.error);
        return std::nullopt;
      }
      dedup::DiscoveryProgress progress = progressResponse.progress;
      if (request.afterDurableProgressQueryForTesting)
      {
        request.afterDurableProgressQueryForTesting(
          preparedRollingPass, cachedDurableProgress.has_value());
      }
      const std::optional<dedup::DiscoveryProgress> previousCacheForTesting =
        request.observeDurableProgressCacheDecisionForTesting ? cachedDurableProgress
                                                              : std::nullopt;
      const auto observeCacheDecision = [&](const bool accepted) {
        if (request.observeDurableProgressCacheDecisionForTesting)
        {
          request.observeDurableProgressCacheDecisionForTesting(
            accepted,
            previousCacheForTesting ? &*previousCacheForTesting : nullptr,
            cachedDurableProgress ? &*cachedDurableProgress : nullptr);
        }
      };
      if (
        operationResources
        && !operationResources->durableBreakdown->seed(
          progress,
          durableSession.sessionId,
          request.context.dataEpoch,
          durableSession.generation,
          progressResponse.committedAppendSequence,
          beforeQueryRevision))
      {
        // Never use the rejected SQL response. A slot without its own cache can take the newer
        // matching operation snapshot, together with its acknowledgement sequence. Otherwise keep
        // the old local cache so later receipts are still applied only once.
        if (!cachedDurableProgress)
        {
          const auto current = operationResources->durableBreakdown->currentSnapshot(
            durableSession.sessionId, request.context.dataEpoch, durableSession.generation);
          if (current)
          {
            cachedDurableProgress = current->first;
            cachedDurableProgressCommittedAppendSequence = current->second;
            durableDirectoriesCompleted = cachedDurableProgress->directoriesCompleted;
            durableDirectoriesPending = cachedDurableProgress->directoriesPending;
            captureProcessedBaseline(*cachedDurableProgress);
            publishDurableCandidatePlan(*cachedDurableProgress);
            retainDurableProgressCache();
          }
        }
        observeCacheDecision(false);
        if (cachedDurableProgress)
        {
          return cachedDurableProgress;
        }
        continue;
      }
      cachedDurableProgress = progress;
      cachedDurableProgressCommittedAppendSequence = progressResponse.committedAppendSequence;
      observeCacheDecision(true);
      durableDirectoriesCompleted = progress.directoriesCompleted;
      durableDirectoriesPending = progress.directoriesPending;
      captureProcessedBaseline(progress);
      publishDurableCandidatePlan(progress);
      retainDurableProgressCache();
      return cachedDurableProgress;
    }
    catch (const DbWriteCoordinator::Cancelled&)
    {
      result.cancelled = true;
      return std::nullopt;
    }
    catch (...)
    {
      return std::nullopt;
    }
  }
  return std::nullopt;
}

void PipelineSlotRunner::publishLocalActiveCandidateEstimate()
{
  if (!operationResources || !activeCandidateEstimate.has_value())
  {
    return;
  }
  // A lease only moves rows from Pending to Leased, so adjust the estimate here without another
  // writer task. Spool promotion inside leaseFileCandidates() isn't included. A queue estimate that
  // is too low is safer than promising work that may have been filtered or deferred.
  const qint64 activeReady = qMin<qint64>(
    8'192, qMax<qint64>(0, activeCandidateEstimate->total()));
  operationResources->rollingQueueReadyCandidates = activeReady;
  operationResources->rollingQueueReadyKnown = true;
  if (request.rollingQueueReadyCandidatesOverrideForTesting)
  {
    const qint64 overrideValue = request.rollingQueueReadyCandidatesOverrideForTesting();
    operationResources->rollingQueueReadyKnown = overrideValue >= 0;
    operationResources->rollingQueueReadyCandidates =
      overrideValue >= 0
        ? qMin<qint64>(overrideValue, dedup::kMaximumPendingDiscoveryFiles)
        : 0;
  }
}

void PipelineSlotRunner::applyLocalDurableDelta(const int scopeOrdinal, const qint64 completedDirectories, const qint64 pendingDirectories, const qint64 rejectedDirectories, const qint64 pendingFiles, const qint64 discoveredCandidatesAfterCommit, const quint64 appendSequence)
{
  if (operationResources)
  {
    operationResources->durableBreakdown->delta(
      durableSession.sessionId, request.context.dataEpoch, durableSession.generation, scopeOrdinal,
      completedDirectories, pendingDirectories, rejectedDirectories, pendingFiles,
      appendSequence);
  }
  if (!cachedDurableProgress.has_value())
  {
    return;
  }
  const auto addNonNegative = [](const qint64 value, const qint64 delta) {
    if (delta >= 0)
    {
      return delta > std::numeric_limits<qint64>::max() - value
               ? std::numeric_limits<qint64>::max()
               : value + delta;
    }
    return value >= -delta ? value + delta : qint64{0};
  };
  dedup::DiscoveryProgress& progress = *cachedDurableProgress;
  // A forced progress read can see an append after its commit but before its acknowledgement leaves
  // the mailbox. Applying that acknowledgement would count candidates and directories twice. The
  // writer serializes progress reads with appends and records the last committed append sequence,
  // so anything at or below it is already in the snapshot.
  const bool appendAlreadyObserved =
    appendSequence > 0
    && appendSequence <= cachedDurableProgressCommittedAppendSequence;
  if (appendAlreadyObserved)
  {
    return;
  }
  progress.directoriesCompleted =
    addNonNegative(progress.directoriesCompleted, completedDirectories);
  progress.directoriesPending =
    addNonNegative(progress.directoriesPending, pendingDirectories);
  progress.directoriesRejected =
    addNonNegative(progress.directoriesRejected, rejectedDirectories);
  progress.filesPending = addNonNegative(progress.filesPending, pendingFiles);
  if (discoveredCandidatesAfterCommit >= 0)
  {
    progress.discoveredCandidates = qMax(
      progress.discoveredCandidates, discoveredCandidatesAfterCommit);
  }
  if (appendSequence > 0)
  {
    cachedDurableProgressCommittedAppendSequence = qMax(
      cachedDurableProgressCommittedAppendSequence, appendSequence);
  }
  QByteArray scopeVolumeKey;
  for (dedup::DiscoveryProgress::Scope& scope : progress.scopes)
  {
    if (scope.ordinal != scopeOrdinal)
    {
      continue;
    }
    scope.directoriesCompleted =
      addNonNegative(scope.directoriesCompleted, completedDirectories);
    scope.directoriesPending = addNonNegative(scope.directoriesPending, pendingDirectories);
    scope.directoriesRejected =
      addNonNegative(scope.directoriesRejected, rejectedDirectories);
    scope.filesPending = addNonNegative(scope.filesPending, pendingFiles);
    scopeVolumeKey = scope.volumeKey;
    break;
  }
  for (dedup::DiscoveryProgress::Volume& volume : progress.volumes)
  {
    if (volume.volumeKey != scopeVolumeKey)
    {
      continue;
    }
    volume.directoriesCompleted =
      addNonNegative(volume.directoriesCompleted, completedDirectories);
    volume.directoriesPending = addNonNegative(volume.directoriesPending, pendingDirectories);
    volume.directoriesRejected =
      addNonNegative(volume.directoriesRejected, rejectedDirectories);
    volume.filesPending = addNonNegative(volume.filesPending, pendingFiles);
    break;
  }
  retainDurableProgressCache();
}

void PipelineSlotRunner::applyDetailedDurableProgress(const dedup::DiscoveryProgress& progress, const bool refreshBreakdown)
{
  const std::vector<dedup::AuthorizedScope>& authorizedScopes =
    authorizationSnapshot->authorizedScopes();
  captureProcessedBaseline(progress);
  result.directoriesCompleted = qMax<qint64>(0, progress.directoriesCompleted);
  result.directoriesPending = qMax<qint64>(0, progress.directoriesPending);
  result.directoriesSnapshotAuthoritative = true;
  publishDurableCandidatePlan(progress);
  if (!journalDeltaMode && progress.candidateCountValid)
  {
    result.candidatePlanCountSessionWide = true;
    result.discoveredCandidates = qMax(
      result.discoveredCandidates, qMax<qint64>(0, progress.discoveredCandidates));
    result.plannedTotal = qMax(
      result.plannedTotal, qMax<qint64>(0, progress.discoveredCandidates));
    if (progress.discoveredCandidatesExact)
    {
      candidatePlanClosed = true;
    }
  }
  // The progress query computes this together with the per-scope breakdown. Keep it in the
  // ScanResult so every progress packet can update the badge without opening the issue dialog.
  result.activeDirectoryIssues = qMax<qint64>(0, progress.activeIssues);
  if (!refreshBreakdown)
  {
    return;
  }
  const dedup::WorkScheduler::TelemetrySnapshot& schedulerProgress =
    currentSchedulerProgressTelemetry();
  QHash<QByteArray, dedup::WorkScheduler::DeviceTelemetry> schedulerByVolume;
  for (qsizetype scopeIndex = 0;
       scopeIndex < static_cast<qsizetype>(authorizedScopes.size());
       ++scopeIndex)
  {
    const qsizetype deviceSlot = scanVolumePlan.deviceSlotForScope(scopeIndex);
    const auto schedulerDevice = std::find_if(
      schedulerProgress.devices.cbegin(),
      schedulerProgress.devices.cend(),
      [deviceSlot](const dedup::WorkScheduler::DeviceTelemetry& device) {
        return device.slot == deviceSlot;
      });
    if (schedulerDevice != schedulerProgress.devices.cend())
    {
      schedulerByVolume.insert(
        dedup::volumeSerialBytes(authorizedScopes.at(scopeIndex).identity().volumeSerial),
        *schedulerDevice);
    }
  }
  QHash<QByteArray, dedup::DiscoveryProgress::Volume> durableVolumeByKey;
  for (const dedup::DiscoveryProgress::Volume& volume : progress.volumes)
  {
    durableVolumeByKey.insert(volume.volumeKey, volume);
  }
  result.scopeProgress.clear();
  result.scopeProgress.reserve(progress.scopes.size());
  for (const dedup::DiscoveryProgress::Scope& scope : progress.scopes)
  {
    const dedup::DiscoveryProgress::Volume volume =
      durableVolumeByKey.value(scope.volumeKey);
    result.scopeProgress.push_back(ScanScopeProgress{
      .ordinal = scope.ordinal,
      .locator = scope.locator,
      .enabled = scope.enabled,
      .journalSupported = scope.journalSupported,
      .volumeState = scope.volumeState,
      .directoriesCompleted = scope.directoriesCompleted,
      .directoriesPending = scope.directoriesPending,
      .directoriesRejected = scope.directoriesRejected,
      .activeIssues = scope.activeIssues,
      .volumeDeferred = scope.volumeDeferred,
      .deferralReason = scope.deferralReason,
      .filesProcessed = volume.filesProcessed,
      .filesPending = volume.filesPending,
      .filesDeferred = volume.filesDeferred,
    });
  }
  result.volumeProgress.clear();
  result.volumeProgress.reserve(progress.volumes.size());
  for (const dedup::DiscoveryProgress::Volume& volume : progress.volumes)
  {
    const dedup::WorkScheduler::DeviceTelemetry schedulerDevice =
      schedulerByVolume.value(volume.volumeKey);
    const bool schedulerTelemetryAvailable = schedulerByVolume.contains(volume.volumeKey);
    const qint64 liveMetadataP95Ms = static_cast<qint64>(qMin<std::uint64_t>(
      schedulerDevice.metadataValidationP95Nanoseconds / 1'000'000ULL,
      static_cast<std::uint64_t>(std::numeric_limits<qint64>::max())));
    result.volumeProgress.push_back(ScanVolumeProgress{
      .volumeKey = volume.volumeKey,
      .sampleLocator = volume.sampleLocator,
      .includedScopeCount = volume.includedScopeCount,
      .journalSupported = volume.journalSupported,
      .state = volume.state,
      .cursorUsn = volume.cursorUsn,
      .fenceUsn = volume.fenceUsn,
      .directoriesCompleted = volume.directoriesCompleted,
      .directoriesPending = volume.directoriesPending,
      .directoriesRejected = volume.directoriesRejected,
      .activeIssues = volume.activeIssues,
      .changesProcessed = volume.changesProcessed,
      .changesPending = volume.changesPending,
      .filesProcessed = volume.filesProcessed,
      .filesPending = volume.filesPending,
      .filesDeferred = volume.filesDeferred,
      .deferred = volume.deferred,
      .deferralReason = volume.deferralReason,
      .deferredMs = volume.deferredMs,
      .metadataP95Ms = qMax(volume.metadataP95Ms, liveMetadataP95Ms),
      .metadataThroughputPerSecond =
        schedulerDevice.metadataValidationThroughputPerSecond != 0
          ? static_cast<double>(schedulerDevice.metadataValidationThroughputPerSecond)
          : volume.metadataThroughputPerSecond,
      .deferralRetryCount = volume.deferralRetryCount,
      .metadataValidationTelemetryAvailable = schedulerTelemetryAvailable,
      .metadataValidationLimit = schedulerTelemetryAvailable
        ? static_cast<int>(qMin<std::uint32_t>(
            schedulerDevice.metadataValidationLimit,
            static_cast<std::uint32_t>(std::numeric_limits<int>::max())))
        : 0,
      .metadataValidationBestLimit = schedulerTelemetryAvailable
        ? static_cast<int>(qMin<std::uint32_t>(
            schedulerDevice.metadataValidationBestLimit,
            static_cast<std::uint32_t>(std::numeric_limits<int>::max())))
        : 0,
      .activeMetadataValidations = schedulerTelemetryAvailable
        ? static_cast<int>(qMin<std::uint32_t>(
            schedulerDevice.activeMetadataValidations,
            static_cast<std::uint32_t>(std::numeric_limits<int>::max())))
        : 0,
      .queuedValidations = static_cast<int>(qMin<std::uint64_t>(
        schedulerDevice.queuedMetadataValidations,
        static_cast<std::uint64_t>(std::numeric_limits<int>::max()))),
      .metadataValidationTrialActive = schedulerTelemetryAvailable
        && schedulerDevice.metadataValidationTrialActive,
      .metadataPathological = schedulerDevice.metadataValidationPathological,
      .metadataValidationDecisionReason = schedulerTelemetryAvailable
        ? schedulerDevice.metadataValidationDecisionReason
        : QString{},
      .journalFallbackReason = journalFallbackReasons.value(volume.volumeKey),
      .schedulerDeviceSlot = schedulerTelemetryAvailable ? schedulerDevice.slot : -1,
    });
  }
  if (operationResources)
  {
    operationResources->durableBreakdown->overlay(result);
  }
}

bool PipelineSlotRunner::refreshDurableProgressForGeneration()
{
  // restartScope can replace the scope's directory frontier, so never relabel its old counts as the
  // current generation. This is rare enough for one full refresh. Normal slot continuation uses
  // receipt deltas only.
  cachedDurableProgress.reset();
  cachedDurableProgressCommittedAppendSequence = 0;
  // The same ScanResult continues through a consistency restart. Reset all discovery numbers before
  // loading the new generation. The query below may report a smaller exact count after a deleted
  // path is dropped, and carrying over the maximum would bring the old high-water mark back. Local
  // validation counters stay. Only the plan identity and its discovery snapshot change.
  durableCandidateCountForProgress.store(0, std::memory_order_release);
  knownCandidatesForProgress.store(0, std::memory_order_release);
  durableCandidateExactCountForProgress.store(-1, std::memory_order_release);
  durableCandidateCountKnown.store(false, std::memory_order_release);
  candidatePlanClosed = false;
  result.candidatePlanCountSessionWide = false;
  result.discoveredCandidates = 0;
  result.plannedTotal = 0;
  result.plannedTotalFinal = false;
  result.remainingKnown = 0;
  result.estimatedRemainingMs = -1;
  result.etaStable = false;
  if (operationResources)
  {
    operationResources->durableProgressCache.reset();
    operationResources->durableProgressSessionId = 0;
    operationResources->durableProgressGeneration = 0;
    operationResources->durableProgressCommittedAppendSequence = 0;
    operationResources->durableBreakdown->bindContext(
      durableSession.sessionId, request.context.dataEpoch, durableSession.generation);
    if (!uniqueSlot || uniqueSlot->context.sessionId != durableSession.sessionId
        || uniqueSlot->context.dataEpoch != request.context.dataEpoch
        || uniqueSlot->context.generation != durableSession.generation)
    {
      uniqueSlot = operationResources->durableBreakdown->beginUniqueSlot();
      uniqueFileKeysById.clear();
      uniqueJournalKeysById.clear();
    }
  }
  result.directoriesSnapshotAuthoritative = false;
  result.durableBreakdownRevision = 0;
  result.scopeProgress.clear();
  result.volumeProgress.clear();
  const auto current = durableProgress(true);
  if (!current)
  {
    if (!result.cancelled)
    {
      result.errorMessage = QStringLiteral("The new scan generation's progress could not be loaded.");
    }
    return false;
  }
  applyDetailedDurableProgress(*current);
  return true;
}

bool PipelineSlotRunner::tryCloseCandidatePlan(const bool revalidatedFallbackTraversalBarrier)
{
  DurableDiscoveryContinuation& localDurableDiscoveryContinuation =
    *localDurableDiscoveryProducer->continuationOwner();
  const bool skipClosure =
    journalDeltaMode || preparedRollingPass || candidatePlanClosed || cancellationRequested()
    || (durableDiscoveryProducerOwner
          ? durableDiscoveryProducerOwner->hasPendingWork()
          : localDurableDiscoveryContinuation.hasPendingWork());
  if (request.observeCandidatePlanClosureDecisionForTesting)
  {
    request.observeCandidatePlanClosureDecisionForTesting(preparedRollingPass, skipClosure);
  }
  // Prepared only replays files whose membership Head owns. Never queue a session-wide closure
  // query from it. Head has the only writer, so the query can sit ahead of Prepared's own feeder
  // work and stall an open-plan replay.
  if (skipClosure)
  {
    return true;
  }
  try
  {
    const auto response =
      writeCoordinator
        ->submitCancellable(
          [sessionId = durableSession.sessionId,
           revalidatedFallbackTraversalBarrier,
           beforeCandidatePlanClosureForTesting =
             request.beforeCandidatePlanClosureForTesting](QSqlDatabase& writeDatabase) {
            // Run this hook in order with all earlier discovery writes. On the producer thread a
            // queued membership write could land between the observation and the close and reopen a
            // frozen plan.
            if (beforeCandidatePlanClosureForTesting)
            {
              beforeCandidatePlanClosureForTesting();
            }
            QString error;
            auto snapshot = dedup::DurableScanState::closeCandidatePlanIfDiscoverySettled(
              writeDatabase,
              sessionId,
              &error,
              revalidatedFallbackTraversalBarrier);
            return std::pair{std::move(snapshot), std::move(error)};
          },
          scanStopToken,
          DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
        .get();
    if (!response.second.isEmpty())
    {
      result.errorMessage = response.second;
      return false;
    }
    if (!response.first.has_value())
    {
      result.errorMessage = QStringLiteral("The candidate plan could not be settled.");
      return false;
    }
    const dedup::DiscoveryProgress& plan = *response.first;
    captureProcessedBaseline(plan);
    publishDurableCandidatePlan(plan);
    if (plan.candidateCountValid)
    {
      const qint64 count = qMax<qint64>(0, plan.discoveredCandidates);
      result.candidatePlanCountSessionWide = true;
      result.discoveredCandidates = qMax(result.discoveredCandidates, count);
      if (plan.discoveredCandidatesExact)
      {
        result.plannedTotal = count;
        candidatePlanClosed = true;
        result.plannedTotalFinal = true;
        normalizeScanPlanTelemetry(
          planProcessedWithBaseline(
            result.processed, result.processedBaseline, result.processedBaselineKnown),
          result.discoveredCandidates,
          result.plannedTotal,
          result.remainingKnown,
          result.plannedTotalFinal,
          result.candidatePlanCountSessionWide, result.uniqueChecked);
        emitProgress(
          QStringLiteral("Scan plan confirmed."),
          result.processed,
          result.total);
      }
    }
    return true;
  }
  catch (const DbWriteCoordinator::Cancelled&)
  {
    result.cancelled = true;
    return false;
  }
  catch (const std::exception& error)
  {
    result.errorMessage = QString::fromUtf8(error.what());
    return false;
  }
}

bool PipelineSlotRunner::drainProducerEvents()
{
  bool nativeProgressObserved = false;
  if (operationResources != nullptr && operationResources->forwardedDiscovery)
  {
    const auto forwarded = operationResources->forwardedDiscovery;
    qint64 forwardedCandidateCount = 0;
    qint64 forwardedSkippedDirectories = 0;
    qint64 forwardedSkippedInvalidEntries = 0;
    qint64 forwardedDirectoryEntries = 0;
    qint64 forwardedDirectoryFiles = 0;
    QString forwardedDirectory;
    QString forwardedError;
    QString forwardedStorageMessage;
    QSet<int> forwardedTouchedScopes;
    bool forwardedMutation = false;
    bool forwardedPartialAttention = false;
    bool forwardedFrontierDrained = false;
    bool forwardedCancelled = false;
    bool forwardedStorageBlocked = false;
    bool forwardedRecoverLeases = false;
    {
      std::lock_guard lock(forwarded->mutex);
      if (forwarded->sessionId != durableSession.sessionId
          || forwarded->authorizationEpoch != request.context.dataEpoch
          || forwarded->candidatePlanGeneration != durableSession.generation)
      {
        durableLeaseRecoveryRequested = true;
        result.errorMessage = QStringLiteral(
          "Forwarded discovery progress does not match the current scan plan.");
        return false;
      }
      forwardedCandidateCount = forwarded->discoveredCandidates;
      forwardedSkippedDirectories = std::exchange(forwarded->skippedDirectories, 0);
      forwardedSkippedInvalidEntries = std::exchange(forwarded->skippedInvalidEntries, 0);
      forwardedDirectory = forwarded->currentDirectory;
      forwardedDirectoryEntries = forwarded->currentDirectoryEntries;
      forwardedDirectoryFiles = forwarded->currentDirectoryFiles;
      forwardedTouchedScopes = std::move(forwarded->touchedScopes);
      forwarded->touchedScopes.clear();
      forwardedMutation = std::exchange(forwarded->durableMutation, false);
      forwardedPartialAttention = std::exchange(forwarded->partialAttention, false);
      // Closing the frontier asks for the next foreground consistency fence once. After the
      // foreground reducer has taken it, it must not keep aborting later Prepared validators of the
      // same plan.
      forwardedFrontierDrained = std::exchange(forwarded->frontierDrained, false);
      forwardedCancelled = forwarded->cancelled;
      forwardedStorageBlocked = forwarded->storageBlocked;
      forwardedRecoverLeases = forwarded->recoverLeases;
      forwardedError = forwarded->error;
      forwardedStorageMessage = forwarded->storageMessage;
    }
    if (forwardedMutation && !durableProgress(true).has_value())
    {
      result.errorMessage = QStringLiteral(
        "Forwarded discovery progress could not be reconciled.");
      return false;
    }
    qint64 observed = durableCandidateCountForProgress.load(std::memory_order_acquire);
    while (observed < forwardedCandidateCount
           && !durableCandidateCountForProgress.compare_exchange_weak(
             observed,
             forwardedCandidateCount,
             std::memory_order_release,
             std::memory_order_acquire))
    {
    }
    if (forwardedCandidateCount > 0)
    {
      durableCandidateCountKnown.store(true, std::memory_order_release);
    }
    durableTouchedScopeIndices.unite(forwardedTouchedScopes);
    const auto addInt64 = [](const int left, const qint64 right) {
      const qint64 room = std::numeric_limits<int>::max() - qMax(0, left);
      return right >= room ? std::numeric_limits<int>::max()
                           : qMax(0, left) + static_cast<int>(qMax<qint64>(0, right));
    };
    result.skippedDirectories =
      addInt64(result.skippedDirectories, forwardedSkippedDirectories);
    result.skippedInvalidEntries =
      addInt64(result.skippedInvalidEntries, forwardedSkippedInvalidEntries);
    durablePartialAttentionRequired =
      durablePartialAttentionRequired || forwardedPartialAttention;
    if (!forwardedDirectory.isEmpty())
    {
      currentDirectoryProgress = forwardedDirectory;
      currentDirectoryEntriesProcessed = forwardedDirectoryEntries;
      currentDirectoryFilesDiscovered = forwardedDirectoryFiles;
      nativeProgressObserved = true;
    }
    durableFrontierDrained = durableFrontierDrained || forwardedFrontierDrained;
    durableLeaseRecoveryRequested = durableLeaseRecoveryRequested || forwardedRecoverLeases;
    if (!forwardedError.isEmpty())
    {
      result.errorMessage = forwardedError;
    }
    if (forwardedStorageBlocked)
    {
      if (result.errorMessage.isEmpty())
      {
        result.terminationReason = dedup::ScanTerminationReason::PartialCoverageBlocked;
        result.baselineCoverageComplete = false;
        result.durableFrontierMorePending = true;
        result.waitDetail = forwardedStorageMessage;
      }
    }
    if (forwardedCancelled)
    {
      result.cancelled = true;
    }
    if (!result.errorMessage.isEmpty() || result.cancelled || forwardedStorageBlocked)
    {
      return false;
    }
  }
  const auto events = durableDiscoveryProducerOwner->takeEvents();
  if (durableDiscoveryProducerOwner->eventContractFailed())
  {
    durableLeaseRecoveryRequested = true;
    result.errorMessage = QStringLiteral(
      "The durable discovery producer emitted a stale or mismatched operation event.");
    return false;
  }
  if (!events.empty())
  {
    durableDiscoveryProducerOwner->notifyNativeAdmissionWake();
  }
  for (const auto& event : events)
  {
    // The producer checks its own identity when events leave the mailbox, but a rolling handoff can
    // move the coordinator to a newer session/epoch after the producer was created. Reject such
    // events before diagnostics or accounting see them.
    if (event.sessionId != durableSession.sessionId
        || event.authorizationEpoch != request.context.dataEpoch)
    {
      durableLeaseRecoveryRequested = true;
      result.errorMessage = QStringLiteral(
        "The durable discovery producer event does not match the current scan context.");
      return false;
    }
    if (request.observeDurableDiscoveryProducerEventForTesting)
    {
      request.observeDurableDiscoveryProducerEventForTesting(
        event.sessionId, event.authorizationEpoch, event.sequence);
    }
    std::visit(
      [&](const auto& payload) {
        using Payload = std::decay_t<decltype(payload)>;
        if constexpr (std::is_same_v<Payload, DurableDiscoveryProducer::DirectoryLeased>)
        {
          // Only the service actor handles lease transitions. Mark the scope as touched from its
          // lease event, so that even an empty directory proves an included scope was enumerated.
          if (payload.directory.has_value() && payload.directory->scopeOrdinal >= 0)
          {
            durableTouchedScopeIndices.insert(payload.directory->scopeOrdinal);
          }
        }
        else if constexpr (std::is_same_v<Payload, DurableDiscoveryProducer::EnumerationAppended>)
        {
          if (request.forceAuthoritativeProgressBeforeEnumerationAckForTesting
              && !durableProgress(true).has_value())
          {
            result.errorMessage = QStringLiteral(
              "The forced discovery acknowledgement progress snapshot failed.");
            return;
          }
          const qint64 committedChildren = payload.insertedChildDirectories;
          const qint64 committedFiles = payload.insertedCandidates;
          const bool appendAlreadyObserved =
            payload.appendSequence > 0
            && payload.appendSequence <= cachedDurableProgressCommittedAppendSequence;
          if (!appendAlreadyObserved)
          {
            durableDirectoriesPending = qMin<qint64>(
              std::numeric_limits<qint64>::max(),
              durableDirectoriesPending + qMax<qint64>(0, committedChildren));
          }
          if (committedFiles > 0)
          {
            qint64 observed = durableCandidateCountForProgress.load(
              std::memory_order_acquire);
            const qint64 acknowledged = payload.discoveredCandidatesAfterCommit;
            while (acknowledged >= 0 && observed < acknowledged)
            {
              if (durableCandidateCountForProgress.compare_exchange_weak(
                    observed, acknowledged, std::memory_order_release, std::memory_order_acquire))
              {
                break;
              }
            }
            durableCandidateCountKnown.store(true, std::memory_order_release);
          }
          if (payload.scopeIndex >= 0)
          {
            applyLocalDurableDelta(
              payload.scopeIndex, 0, committedChildren, 0, committedFiles,
              payload.discoveredCandidatesAfterCommit, payload.appendSequence);
          }
          result.directoriesPending = durableDirectoriesPending;
          result.directoriesSnapshotAuthoritative = true;
        }
        else if constexpr (std::is_same_v<Payload, DurableDiscoveryProducer::DirectoryFinished>)
        {
          if (request.forceAuthoritativeProgressBeforeEnumerationAckForTesting
              && !durableProgress(true).has_value())
          {
            result.errorMessage = QStringLiteral(
              "The forced directory-finish progress snapshot failed.");
            return;
          }
          const bool mutationAlreadyObserved =
            payload.mutationSequence > 0
            && payload.mutationSequence <= cachedDurableProgressCommittedAppendSequence;
          if (payload.scopeIndex >= 0)
          {
            // DirectoryLeased does this too. A drained completion is just as safe a proof when the
            // earlier lease event is still stuck behind the limited mailbox.
            durableTouchedScopeIndices.insert(payload.scopeIndex);
          }
          if (payload.traversalIncomplete)
          {
            result.skippedDirectories = qMin(
              std::numeric_limits<int>::max(), result.skippedDirectories + 1);
          }
          // A directory queued for a traversal retry is pending again.
          if (!mutationAlreadyObserved && !payload.traversalRetryScheduled
              && payload.committedChildDirectories == 0
              && payload.committedCandidates == 0)
          {
            durableDirectoriesCompleted = qMin<qint64>(
              std::numeric_limits<qint64>::max(), durableDirectoriesCompleted + 1);
            durableDirectoriesPending = qMax<qint64>(0, durableDirectoriesPending - 1);
            if (payload.scopeIndex >= 0)
            {
              applyLocalDurableDelta(payload.scopeIndex, 1, -1, 0, 0, -1, payload.mutationSequence);
            }
          }
          cachedDurableProgressCommittedAppendSequence = qMax(
            cachedDurableProgressCommittedAppendSequence, payload.mutationSequence);
          result.directoriesCompleted = durableDirectoriesCompleted;
          result.directoriesPending = durableDirectoriesPending;
          result.directoriesSnapshotAuthoritative = true;
        }
        else if constexpr (std::is_same_v<Payload, DurableDiscoveryProducer::DirectoryDisposition>)
        {
          if (request.forceAuthoritativeProgressBeforeEnumerationAckForTesting
              && !durableProgress(true).has_value())
          {
            result.errorMessage = QStringLiteral(
              "The forced directory-disposition progress snapshot failed.");
            return;
          }
          if (!payload.vanished && !payload.replaced)
          {
            result.skippedDirectories = qMin(
              std::numeric_limits<int>::max(), result.skippedDirectories + 1);
          }
          const bool mutationAlreadyObserved =
            payload.mutationSequence > 0
            && payload.mutationSequence <= cachedDurableProgressCommittedAppendSequence;
          if (!mutationAlreadyObserved && !payload.replaced)
          {
            durableDirectoriesPending = qMax<qint64>(0, durableDirectoriesPending - 1);
            if (payload.scopeIndex >= 0)
            {
              applyLocalDurableDelta(
                payload.scopeIndex, 0, -1, payload.vanished ? 0 : 1, 0, -1,
                payload.mutationSequence);
            }
          }
          cachedDurableProgressCommittedAppendSequence = qMax(
            cachedDurableProgressCommittedAppendSequence, payload.mutationSequence);
        }
        else if constexpr (std::is_same_v<Payload, DurableDiscoveryProducer::StorageBlocked>)
        {
          result.errorMessage.clear();
          result.terminationReason = dedup::ScanTerminationReason::PartialCoverageBlocked;
          result.baselineCoverageComplete = false;
          result.durableFrontierMorePending = true;
          result.waitReason = dedup::ScanWaitReason::None;
          result.waitDetail = payload.message;
          if (scanControl != nullptr)
          {
            scanControl->markPartialCoverageBlocked();
          }
        }
        else if constexpr (std::is_same_v<Payload, DurableDiscoveryProducer::Error>)
        {
          durableLeaseRecoveryRequested =
            durableLeaseRecoveryRequested || payload.recoverLeases;
          if (result.errorMessage.isEmpty())
          {
            result.errorMessage = payload.message;
          }
        }
        else if constexpr (std::is_same_v<Payload, DurableDiscoveryProducer::Progress>)
        {
          nativeProgressObserved = true;
          if (currentDirectoryProgress != payload.directoryPath)
          {
            currentDirectoryProgress = payload.directoryPath;
            currentDirectoryEntriesProcessed = 0;
            currentDirectoryFilesDiscovered = 0;
          }
          if (payload.entriesProcessed > 0)
          {
            currentDirectoryEntriesProcessed = qMin<qint64>(
              std::numeric_limits<qint64>::max(),
              currentDirectoryEntriesProcessed + payload.entriesProcessed);
          }
          if (payload.filesDiscovered > 0)
          {
            currentDirectoryFilesDiscovered = qMin<qint64>(
              std::numeric_limits<qint64>::max(),
              currentDirectoryFilesDiscovered + payload.filesDiscovered);
          }
          if (payload.skippedInvalidEntries > 0)
          {
            result.skippedInvalidEntries = qMin(
              std::numeric_limits<int>::max(),
              result.skippedInvalidEntries
                + static_cast<int>(qMin<qint64>(
                  payload.skippedInvalidEntries,
                  std::numeric_limits<int>::max())));
          }
          durablePartialAttentionRequired =
            durablePartialAttentionRequired || payload.containsInvalidEntries;
        }
        else if constexpr (std::is_same_v<Payload, DurableDiscoveryProducer::Cancelled>)
        {
          result.cancelled = true;
        }
      },
      event.payload);
  }
  if (nativeProgressObserved)
  {
    // Send one metadata-only packet for all drained events. The UI merges packets at its normal
    // rate, and live directory counters need no duplicate-group snapshot or filesystem read.
    emitProgress(QStringLiteral("Enumerating directory..."),
                 result.processed, result.total);
  }
  return result.errorMessage.isEmpty() && !result.cancelled;
}

bool PipelineSlotRunner::pumpDurableDiscovery(const int directoryBudget, const bool settleCurrentDirectoryOnly, const qint64 maximumServiceMs)
{
  if (preparedRollingPass)
  {
    return true;
  }
  [[maybe_unused]] auto feederPhase = preparedFeederPhaseScope(
    RollingPreparedFeederPhase::DiscoveryControl);
  // Applies to this service quantum only. An earlier yield must not hide a successor result that
  // has finished since.
  durableDiscoveryChunkYielded = false;
  durableDiscoveryNeedValidationLease = false;
  if (durableFrontierDrained || result.cancelled)
  {
    return result.errorMessage.isEmpty() && !result.cancelled;
  }
  if (operationResources != nullptr && operationResources->forwardedDiscovery
      && operationResources->forwardedDiscovery->needsForegroundFence())
  {
    // Handle a forwarded stop or fence before admitting another producer command. This keeps the
    // foreground error/cancellation boundary and uses up the frontier closure only once.
    return drainProducerEvents();
  }
  const auto serviceRequest = DurableDiscoveryProducer::AdvanceRequest{
    .directoryBudget = directoryBudget,
    .settleCurrentDirectoryOnly = settleCurrentDirectoryOnly,
    .maximumServiceMs = maximumServiceMs > 0
      ? maximumServiceMs
      : request.durableDiscoveryPumpMaximumMsOverrideForTesting};
  auto consumeServicePoll = [&](const DurableDiscoveryProducer::ServicePoll& poll) -> bool {
    if (poll.status == DurableDiscoveryProducer::PollStatus::Waiting)
    {
      durableDiscoveryChunkYielded = true;
      durableFrontierHandedToContinuation = true;
      return true;
    }
    if (poll.status == DurableDiscoveryProducer::PollStatus::Failed)
    {
      durableLeaseRecoveryRequested = true;
      result.errorMessage = poll.result.error.isEmpty()
        ? QStringLiteral("The durable discovery service actor failed.")
        : poll.result.error;
      return false;
    }
    if (poll.status != DurableDiscoveryProducer::PollStatus::Ready)
    {
      return true;
    }
    const auto& serviceResult = poll.result;
    if (serviceResult.sessionId != durableSession.sessionId
        || serviceResult.authorizationEpoch != request.context.dataEpoch)
    {
      durableLeaseRecoveryRequested = true;
      result.errorMessage = QStringLiteral(
        "The durable discovery service result does not match the current scan context.");
      return false;
    }
    if (!drainProducerEvents())
    {
      return false;
    }
    // The actor may have stopped for a foreground pause and returned plain Progressed, without a
    // validation/writer wait. Report it to the seed/replay caller so it can reach waitIfPaused()
    // and publish the snapshot. Otherwise it keeps polling the same continuation forever.
    if (scanControl != nullptr
        && scanControl->pauseRequested.load(std::memory_order_acquire))
    {
      durableDiscoveryChunkYielded = true;
      durableFrontierHandedToContinuation = true;
    }
    if (serviceResult.status == DurableDiscoveryProducer::ServiceStatus::Cancelled
        || serviceResult.cancelled)
    {
      result.cancelled = true;
      return true;
    }
    if (serviceResult.status == DurableDiscoveryProducer::ServiceStatus::StorageBlocked)
    {
      result.errorMessage.clear();
      result.terminationReason = dedup::ScanTerminationReason::PartialCoverageBlocked;
      result.baselineCoverageComplete = false;
      result.durableFrontierMorePending = true;
      result.waitReason = dedup::ScanWaitReason::None;
      result.waitDetail = QStringLiteral(
        "Scanning paused with Partial coverage before the scan cache crossed its storage "
        "reserve. Committed work remains resumable. %1")
                            .arg(serviceResult.error);
      if (scanControl != nullptr)
      {
        scanControl->markPartialCoverageBlocked();
      }
      return false;
    }
    if (serviceResult.status == DurableDiscoveryProducer::ServiceStatus::Failed)
    {
      durableLeaseRecoveryRequested = true;
      if (result.errorMessage.isEmpty())
      {
        result.errorMessage = serviceResult.error.isEmpty()
          ? QStringLiteral("The durable discovery service failed.")
          : serviceResult.error;
      }
      return false;
    }
    if (serviceResult.status == DurableDiscoveryProducer::ServiceStatus::FrontierDrained)
    {
      durableFrontierDrained = true;
    }
    if (serviceResult.status == DurableDiscoveryProducer::ServiceStatus::NeedValidationLease)
    {
      durableDiscoveryNeedValidationLease = true;
    }
    if (serviceResult.status == DurableDiscoveryProducer::ServiceStatus::NeedValidationLease
        || serviceResult.status == DurableDiscoveryProducer::ServiceStatus::WaitingForWriter
        || serviceResult.status == DurableDiscoveryProducer::ServiceStatus::WaitingForNative
        || serviceResult.status == DurableDiscoveryProducer::ServiceStatus::WaitingForAdmission)
    {
      durableDiscoveryChunkYielded = true;
      durableFrontierHandedToContinuation = true;
    }
    return result.errorMessage.isEmpty() && !result.cancelled;
  };

  // Reap the previous command before submitting another. The service mailbox holds only two
  // tickets, and a finished native result must not get hidden behind a new request.
  DurableDiscoveryProducer::ServicePoll previous =
    durableDiscoveryProducerOwner->pollService(false);
  if (previous.status == DurableDiscoveryProducer::PollStatus::Ready
      || previous.status == DurableDiscoveryProducer::PollStatus::Failed)
  {
    if (!consumeServicePoll(previous))
    {
      return false;
    }
    if (durableFrontierDrained || result.cancelled)
    {
      return result.errorMessage.isEmpty() && !result.cancelled;
    }
    if (durableDiscoveryChunkYielded)
    {
      // Deliver this handoff once before admitting the next. After NeedValidationLease the feeder
      // has to get its turn at the writer, so don't start another pump right away.
      return result.errorMessage.isEmpty();
    }
  }
  if (durableDiscoveryProducerOwner->serviceRunning())
  {
    durableDiscoveryChunkYielded = true;
    durableFrontierHandedToContinuation = true;
    return result.errorMessage.isEmpty() && !result.cancelled;
  }
  if (!durableDiscoveryProducerOwner->enqueueService(serviceRequest))
  {
    // A full mailbox only means waiting. The next foreground/validation boundary polls the command
    // we already own.
    if (durableDiscoveryProducerOwner->mailboxFailed()
        || durableDiscoveryProducerOwner->eventContractFailed())
    {
      durableLeaseRecoveryRequested = true;
      result.errorMessage = QStringLiteral(
        "The durable discovery service mailbox could not accept a request.");
      return false;
    }
    durableDiscoveryChunkYielded = true;
    durableFrontierHandedToContinuation = true;
    return true;
  }
  const DurableDiscoveryProducer::ServicePoll poll =
    durableDiscoveryProducerOwner->pollService(true);
  if (!consumeServicePoll(poll))
  {
    return false;
  }
  return result.errorMessage.isEmpty() && !result.cancelled;
}

bool PipelineSlotRunner::advanceDiscoveryWhileWaitingImpl()
{
  if (preparedRollingPass || durableDiscoveryProducerOwner->advancing() || journalDeltaMode
      || result.cancelled || cancellationRequested())
  {
    return true;
  }
  if (!durableFrontierDrained
      && !pumpDurableDiscovery(kDiscoveryPrefetchDirectoryBudget))
  {
    return false;
  }
  // The last native/append step can finish while the last validators are still running. Publish the
  // closed plan then, since no further candidate may come to trigger the regular probe.
  return candidatePlanClosed
    || tryCloseCandidatePlan(discoveryFallbackBarrierRevalidated);
}

bool PipelineSlotRunner::servicePreparedDiscoveryWhileWaitingImpl()
{
  if (preparedRollingPass || result.cancelled
      || !result.errorMessage.isEmpty() || operationResources == nullptr)
  {
    return true;
  }
  const bool pendingPrepared = preparedSuccessorPending
    && operationResources->rollingPreparedFuture.valid();
  const bool completedPrepared = operationResources->completedPreparedResult.has_value()
    && !operationResources->completedPreparedResult->cancelled
    && operationResources->completedPreparedResult->errorMessage.isEmpty()
    && operationResources->completedPreparedResult->terminationReason
         != dedup::ScanTerminationReason::PreparedSlotTimeout;
  if (!pendingPrepared && !completedPrepared)
  {
    return true;
  }

  // Keep this loop on the foreground runPipelineSlot stack. The continuation and every lambda used
  // by its pump are local to this call, so no callback goes into OperationResources and no stack
  // reference outlives the return.
  const std::shared_future<ScanResult> preparedFuture =
    operationResources->rollingPreparedFuture;
  bool discoveryQuantumServiced = false;
  while (preparedFuture.valid()
         && preparedFuture.wait_for(std::chrono::milliseconds{0})
           != std::future_status::ready)
  {
    if (cancellationRequested())
    {
      result.cancelled = true;
      beginCancellationMode();
      return false;
    }
    // The normal pause path at the pass boundary retires the local Prepared successor. Don't hold a
    // native directory lease across a user pause.
    if (scanControl != nullptr
        && scanControl->pauseRequested.load(std::memory_order_acquire))
    {
      return true;
    }

    if (advanceDiscoveryWhileWaiting && !advanceDiscoveryWhileWaiting())
    {
      return false;
    }
    discoveryQuantumServiced = true;
    if (result.cancelled || cancellationRequested())
    {
      result.cancelled = true;
      beginCancellationMode();
      return false;
    }

    // The pump limits each discovery quantum. Give the Prepared worker a short turn before the next
    // one, also when the stream has no batch ready.
    static_cast<void>(preparedFuture.wait_for(std::chrono::milliseconds{10}));
  }
  // Prepared is already done, so there is no validation to overlap with, and Head's transaction is
  // saved. Run one limited producer quantum before promoting another small prefix. It can span
  // several async lease/native/append acknowledgements, because a submitted lease alone adds no
  // files. Never call get() on a pending future. Yield in short, cancellable steps and keep
  // ownership when the time limit is reached.
  if (!discoveryQuantumServiced && !durableFrontierDrained
      && !result.cancelled && !cancellationRequested()
      && (scanControl == nullptr
          || !scanControl->pauseRequested.load(std::memory_order_acquire)))
  {
    constexpr qint64 kReadyDiscoveryServiceMaximumMs = 100;
    const qint64 membershipAtStart =
      durableCandidateCountForProgress.load(std::memory_order_acquire);
    const qint64 desiredMembership = qBound<qint64>(
      1, durableFrontierTakeFileLimit, kDiscoveryEnvelopeMaximumEntries);
    QElapsedTimer serviceTimer;
    serviceTimer.start();
    while (!durableFrontierDrained && !cancellationRequested()
           && (scanControl == nullptr
               || !scanControl->pauseRequested.load(std::memory_order_acquire)))
    {
      const qint64 remainingMs = kReadyDiscoveryServiceMaximumMs - serviceTimer.elapsed();
      if (remainingMs <= 0)
      {
        break;
      }
      if (!pumpDurableDiscovery(kDiscoveryPrefetchDirectoryBudget, false, remainingMs))
      {
        return false;
      }
      if (durableFrontierDrained
          || durableDiscoveryNeedValidationLease
          || durableCandidateCountForProgress.load(std::memory_order_acquire)
               - membershipAtStart >= desiredMembership)
      {
        break;
      }
      // The writer or native producer can finish without signalling a local validator future. A
      // short sleep avoids a busy poll, and also avoids waiting on a validator whose completion may
      // be held.
      QThread::msleep(2);
    }
    if (!candidatePlanClosed && !tryCloseCandidatePlan(discoveryFallbackBarrierRevalidated))
    {
      return false;
    }
  }
  // Prepared can finish between the last token check and the ready probe. This foreground discovery
  // owner still has to handle a cancel. Passing on a successful Head result would skip its
  // directory-lease guard, and the replay-only Prepared cleanup can return only file leases.
  if (cancellationRequested())
  {
    durableLeaseRecoveryRequested = true;
    result.cancelled = true;
    beginCancellationMode();
    return false;
  }
  return true;
}

void PipelineSlotRunner::applyTraversalTerminalResult(const std::shared_ptr<ScopeTraversalJob>& job, const dedup::NativeDirectoryWalker::AuthorizedAdvanceResult& walkResult)
{
    const std::uint64_t skippedDirectories =
      walkResult.statistics.reparseDirectoriesSkipped
      + walkResult.statistics.inaccessibleDirectoriesSkipped
      + walkResult.statistics.vanishedDirectoriesSkipped
      + walkResult.statistics.identityChangedDirectoriesSkipped
      + walkResult.statistics.caseSensitiveDirectoriesSkipped;
    job->result.skippedDirectories = static_cast<int>(std::min<std::uint64_t>(
      skippedDirectories, static_cast<std::uint64_t>(std::numeric_limits<int>::max())));
    job->result.skippedInvalidEntries = static_cast<int>(std::min<std::uint64_t>(
      walkResult.statistics.invalidNameEntriesSkipped,
      static_cast<std::uint64_t>(std::numeric_limits<int>::max())));
    if (
      job->callbackFailed
      || walkResult.status == dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus::Cancelled)
    {
      return;
    }
    if (walkResult.status == dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus::Completed)
    {
      job->result.completed = true;
      return;
    }
    if (walkResult.status != dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus::Failed)
    {
      return;
    }
    const bool caseSensitiveRootRejected =
#ifdef Q_OS_WIN
      walkResult.statistics.caseSensitiveDirectoriesObserved
        > walkResult.statistics.caseSensitiveDirectoriesSkipped
      && walkResult.error.has_value()
      && walkResult.error->operation == dedup::NativeDirectoryWalkOperation::ReadMetadata
      && walkResult.error->errorCode.value() == ERROR_NOT_SUPPORTED;
#else
      false;
#endif
    if (caseSensitiveRootRejected)
    {
      job->result.errorMessage = QStringLiteral(
        "Case-sensitive directories are not supported as scan roots; the scan was "
        "discarded.");
      return;
    }
    const QString path =
      walkResult.error.has_value() ? nativePathToQString(walkResult.error->path) : job->scopePath;
    const QString detail = walkResult.error.has_value()
                             ? QString::fromStdString(walkResult.error->errorCode.message())
                             : QStringLiteral("unknown native traversal error");
    const int operation =
      walkResult.error.has_value() ? static_cast<int>(walkResult.error->operation) : -1;
    const int nativeError =
      walkResult.error.has_value() ? walkResult.error->errorCode.value() : 0;
    job->result.errorMessage =
      QStringLiteral(
        "Native traversal failed (operation %1, native error %2: %3; directories %4, pending %5, "
        "pending bytes %6, spilled %7, peak spilled %8, spool bytes %9, inline %10, "
        "inaccessible %11, vanished %12, identity-rejected %13, invalid names %14). "
        "Location: %15")
        .arg(operation)
        .arg(nativeError)
        .arg(detail)
        .arg(walkResult.statistics.directoriesOpened)
        .arg(walkResult.statistics.peakPendingDirectories)
        .arg(walkResult.statistics.peakPendingDirectoryBytes)
        .arg(walkResult.statistics.spilledDirectories)
        .arg(walkResult.statistics.peakSpilledDirectories)
        .arg(walkResult.statistics.frontierSpoolPeakBytes)
        .arg(walkResult.statistics.inlineDirectoryFallbacks)
        .arg(walkResult.statistics.inaccessibleDirectoriesSkipped)
        .arg(walkResult.statistics.vanishedDirectoriesSkipped)
        .arg(walkResult.statistics.identityChangedDirectoriesSkipped)
        .arg(walkResult.statistics.invalidNameEntriesSkipped)
        .arg(path);
}

bool PipelineSlotRunner::countCompletedSpoolRecordsByScope(QVector<qint64>* countsByScope)
{
    if (countsByScope == nullptr)
    {
      return false;
    }
    countsByScope->fill(0, scanScopes.size());
    if (!eligibilitySpool.rewind(&eligibilitySpoolError))
    {
      return false;
    }
    while (true)
    {
      DiscoveredCandidate indexedCandidate;
      const EligibilitySpoolReadResult readResult =
        eligibilitySpool.readNext(&indexedCandidate, &eligibilitySpoolError);
      if (readResult == EligibilitySpoolReadResult::End)
      {
        break;
      }
      if (readResult == EligibilitySpoolReadResult::Error)
      {
        return false;
      }
      if (
        indexedCandidate.sourceScopeIndex >= 0
        && indexedCandidate.sourceScopeIndex < countsByScope->size()
        && completedScopeIndices.contains(indexedCandidate.sourceScopeIndex))
      {
        qint64& count = (*countsByScope)[indexedCandidate.sourceScopeIndex];
        if (count == std::numeric_limits<qint64>::max())
        {
          result.errorMessage =
            QStringLiteral("Scan replay candidate count exceeded its safe numeric bound.");
          return false;
        }
        ++count;
      }
    }
    return eligibilitySpool.rewind(&eligibilitySpoolError);
}

void PipelineSlotRunner::collectScopeResult(const ScopeEnumerationResult& scopeResult)
{
  {
    QMutexLocker locker(&scopeResultsMutex);
    completedSkippedDirectories = static_cast<int>(qMin<qint64>(
      std::numeric_limits<int>::max(),
      static_cast<qint64>(completedSkippedDirectories) + scopeResult.skippedDirectories));
    completedSkippedInvalidEntries = static_cast<int>(qMin<qint64>(
      std::numeric_limits<int>::max(),
      static_cast<qint64>(completedSkippedInvalidEntries) + scopeResult.skippedInvalidEntries));
    if (scopeResult.completed)
    {
      completedScopeIndices.insert(scopeResult.sourceScopeIndex);
      completedCandidateCounts.insert(
        scopeResult.sourceScopeIndex, scopeResult.discoveredCandidates);
      completedCandidateCount = static_cast<int>(qMin<qint64>(
        std::numeric_limits<int>::max(),
        static_cast<qint64>(completedCandidateCount) + scopeResult.discoveredCandidates));
    }
    else if (!cancellationRequested())
    {
      everyAuthorizedScopeCompleted = false;
      completedSkippedScopes = qMin(std::numeric_limits<int>::max(), completedSkippedScopes + 1);
    }
  }
  liveTraversalJobs.fetch_sub(1, std::memory_order_acq_rel);
  candidateQueue.producerFinished();
}

void PipelineSlotRunner::finishPendingTraversalJobs(const QString& errorMessage)
{
  while (!pendingTraversalJobs.empty())
  {
    std::shared_ptr<ScopeTraversalJob> pendingJob = std::move(pendingTraversalJobs.front());
    pendingTraversalJobs.pop_front();
    if (!pendingJob || pendingJob->finished.load(std::memory_order_acquire))
    {
      continue;
    }
    if (!errorMessage.isEmpty())
    {
      pendingJob->result.errorMessage = errorMessage;
    }
    pendingJob->finishOnce();
  }
}

bool PipelineSlotRunner::fillPendingTraversalJobs()
{
  const std::vector<dedup::AuthorizedScope>& authorizedScopes =
    authorizationSnapshot->authorizedScopes();
  while (createdTraversalScopeCount < scopeCount
         && liveTraversalJobs.load(std::memory_order_acquire) < globalTraversalSessionLimit)
  {
    if (cancellationRequested())
    {
      return true;
    }
    bool admittedMetadata = false;
    for (qsizetype attempt = 0; attempt < scanScopesByDeviceSlot.size(); ++attempt)
    {
      const qsizetype deviceSlot =
        (nextTraversalDeviceCursor + attempt) % scanScopesByDeviceSlot.size();
      const QVector<int>& siblingScopes = scanScopesByDeviceSlot.at(deviceSlot);
      const qsizetype siblingPosition = nextTraversalScopeByDevice.at(deviceSlot);
      if (siblingPosition >= siblingScopes.size())
      {
        continue;
      }
      const int scopeIndex = siblingScopes.at(siblingPosition);
      const QString& scopePath = scanScopes.at(scopeIndex);
      const std::uint64_t metadataBytes = qMax<std::uint64_t>(
        1,
        sizeof(ScopeTraversalJob) + sizeof(ScopePromiseCompletion) + stringStorageBytes(scopePath)
          + 256);
      dedup::WorkScheduler::DescriptorAcquireResult metadataAdmission =
        workScheduler->tryReserveDescriptors(
          dedup::WorkScheduler::DescriptorRequest{
            .scopeIndex = scopeIndex,
            .descriptorCount = 1,
            .queuedDescriptorBytes = metadataBytes,
          });
      if (!metadataAdmission)
      {
        if (
          metadataAdmission.outcome == dedup::WorkScheduler::DescriptorAcquireOutcome::WouldBlock)
        {
          continue;
        }
        if (
          metadataAdmission.outcome != dedup::WorkScheduler::DescriptorAcquireOutcome::Cancelled
          && !cancellationRequested())
        {
          result.errorMessage = QStringLiteral("Traversal metadata admission failed (%1).")
                                  .arg(static_cast<int>(metadataAdmission.outcome));
        }
        return false;
      }

      nextTraversalScopeByDevice[deviceSlot] = siblingPosition + 1;
      nextTraversalDeviceCursor = (deviceSlot + 1) % scanScopesByDeviceSlot.size();
      ++createdTraversalScopeCount;
      liveTraversalJobs.fetch_add(1, std::memory_order_acq_rel);
      auto completion = std::make_shared<ScopePromiseCompletion>(scopeIndex, [this](const ScopeEnumerationResult& r) { collectScopeResult(r); });
      auto job = std::make_shared<ScopeTraversalJob>();
      job->scopeIndex = scopeIndex;
      job->deviceSlot = cleanupDeviceSlotsByScope.value(scopeIndex, -1);
      job->scopePath = scopePath;
      job->result.sourceScopeIndex = scopeIndex;
      job->completion = std::move(completion);
      job->admissionCounters = traversalAdmissions;
      job->metadataLease = std::move(metadataAdmission.lease);
      if (directoryUnderAnyScope(job->scopePath, normalizedExcludedScopePrefixes))
      {
        job->result.completed = true;
        job->finishOnce();
      }
      else if (
        scopeIndex >= static_cast<qsizetype>(authorizedScopes.size())
        || !authorizedScopes.at(scopeIndex).openedScope().handle.valid())
      {
        job->result.errorMessage = QStringLiteral("Authorized scope handle is unavailable.");
        job->finishOnce();
      }
      else
      {
        job->startupHandleReservation = qMax(
          kAuthorizedTraversalHandleReservation,
          dedup::absolutePathHandleReservation(
            authorizedScopes.at(scopeIndex).normalizedLocator()));
        pendingTraversalJobs.push_back(std::move(job));
      }
      admittedMetadata = true;
      break;
    }
    if (!admittedMetadata)
    {
      return true;
    }
  }
  return true;
}

bool PipelineSlotRunner::tryAdmitPendingTraversalScopes()
{
  const std::vector<dedup::AuthorizedScope>& authorizedScopes =
    authorizationSnapshot->authorizedScopes();
  if (!fillPendingTraversalJobs())
  {
    finishPendingTraversalJobs(result.errorMessage);
    return false;
  }
  const std::size_t attempts = pendingTraversalJobs.size();
  const int activeAtStart = traversalAdmissions->active();
  std::size_t handleBlockedJobs = 0;
  bool admittedTraversal = false;
  qsizetype minimumBlockedReservation = dedup::OperationHandleBudget::MaximumHandles;
  for (std::size_t attempt = 0; attempt < attempts; ++attempt)
  {
    std::shared_ptr<ScopeTraversalJob> job = std::move(pendingTraversalJobs.front());
    pendingTraversalJobs.pop_front();
    if (!job || job->finished.load(std::memory_order_acquire))
    {
      continue;
    }
    if (cancellationRequested())
    {
      job->finishOnce();
      continue;
    }
    if (!traversalAdmissions->tryReserve(
          job->deviceSlot, globalTraversalSessionLimit, perDeviceTraversalSessionLimit))
    {
      pendingTraversalJobs.push_back(std::move(job));
      continue;
    }
    job->admissionCounted.store(true, std::memory_order_release);
    if (!handleReservationCanFit(job->startupHandleReservation, 0))
    {
      handleAdmissionFailed.store(true, std::memory_order_release);
      job->result.errorMessage =
        QStringLiteral("Traversal native-handle reservation exceeds the operation budget.");
      job->finishOnce();
      continue;
    }
    dedup::OperationHandleBudget::AcquireResult handleAdmission =
      operationHandleBudget->tryAcquire(job->startupHandleReservation);
    if (!handleAdmission)
    {
      job->releaseAdmission();
      if (handleAdmission.outcome == dedup::OperationHandleBudget::AcquireOutcome::WouldBlock)
      {
        ++handleBlockedJobs;
        minimumBlockedReservation =
          qMin(minimumBlockedReservation, job->startupHandleReservation);
        pendingTraversalJobs.push_back(std::move(job));
        continue;
      }
      if (
        handleAdmission.outcome != dedup::OperationHandleBudget::AcquireOutcome::Cancelled
        && !cancellationRequested())
      {
        handleAdmissionFailed.store(true, std::memory_order_release);
        job->result.errorMessage =
          QStringLiteral("Traversal native-handle admission failed (%1).")
            .arg(static_cast<int>(handleAdmission.outcome));
      }
      job->finishOnce();
      continue;
    }
    job->startupLease = std::move(handleAdmission.lease);
    const std::uint64_t descriptorBytes = qMax<std::uint64_t>(
      1,
      sizeof(ScopeEnumerationResult)
        + static_cast<std::uint64_t>(job->scopePath.size()) * sizeof(QChar));
    const std::uint64_t traversalDescriptorBytes =
      boundedTraversalMemoryBytes > std::numeric_limits<std::uint64_t>::max() - descriptorBytes
        ? std::numeric_limits<std::uint64_t>::max()
        : boundedTraversalMemoryBytes + descriptorBytes;
    const dedup::WorkScheduler::SubmitOutcome submitOutcome = workScheduler->submitResumable(
      dedup::WorkScheduler::TaskRequest{
        .scopeIndex = job->scopeIndex,
        .taskGroupId = schedulerTaskGroupId,
        .workload = dedup::ResourceGovernor::WorkloadClass::ScopeEnumeration,
        .descriptorCount = traversalTaskDescriptorCount,
        .queuedDescriptorBytes = traversalDescriptorBytes,
        .outstandingReadBufferBytes = 0,
        .stopToken = schedulerStopSource.get_token(),
      },
      [&, job](dedup::ResourceGovernor::Permit permit) mutable {
        if (!job->session.has_value())
        {
          if (
            request.rejectScopeTraversalForTesting
            && request.rejectScopeTraversalForTesting(job->scopeIndex))
          {
            job->result.errorMessage =
              QStringLiteral("Scope traversal was rejected by the test seam.");
            job->startupLease.release();
            job->finishOnce(&permit);
            return dedup::WorkScheduler::TaskDisposition::Complete;
          }
          const dedup::AuthorizedScope& authorizedScope = authorizedScopes.at(job->scopeIndex);
          dedup::OperationHandleBudget::Lease traversalLease =
            job->startupLease.splitOff(kAuthorizedTraversalHandleReservation);
          if (!traversalLease.valid())
          {
            job->result.errorMessage =
              QStringLiteral("Exact traversal native-handle lease transfer failed.");
            job->finishOnce(&permit);
            return dedup::WorkScheduler::TaskDisposition::Complete;
          }
          auto sessionResult = dedup::NativeDirectoryWalker::beginAuthorizedRoot(
            authorizedScope.openedScope().handle.get(),
            dedup::nativePath(job->scopePath),
            dedup::NativeDirectoryWalker::AuthorizedHandleLease::own(
              dedup::NativeDirectoryWalker::AuthorizedTraversalHandleLeaseCount,
              std::move(traversalLease)),
            traversalOptions);
          job->startupLease.release();
          if (!sessionResult)
          {
            const dedup::NativeDirectoryWalker::AuthorizedAdvanceResult failed{
              .status = dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus::Failed,
              .error = sessionResult.error()};
            applyTraversalTerminalResult(job, failed);
            job->finishOnce(&permit);
            return dedup::WorkScheduler::TaskDisposition::Complete;
          }
          job->session.emplace(std::move(*sessionResult));
        }

        const auto onEntry = [&](const dedup::NativeDirectoryEntry& entry) {
          if (job->callbackFailed || entry.isDirectory()
              || (entry.isReparsePoint()
                  && !dedup::isCloudFile(entry.attributes, entry.reparseTag)))
          {
            return;
          }
          const QString discoveredPath = nativePathToQString(entry.path);
          dedup::MediaType mediaType = dedup::MediaType::Photo;
          if (
            !classifyMediaPath(discoveredPath, request.mediaMode, &mediaType)
            || pathUnderAnyScope(discoveredPath, normalizedExcludedScopePrefixes))
          {
            return;
          }
          const auto pathKey = dedup::binaryPathKeyForDatabase(QStringView(discoveredPath));
          if (!pathKey || pathKey->isEmpty())
          {
            job->callbackFailed = true;
            job->result.errorMessage =
              QStringLiteral("Cannot scan file with empty path identity.");
            return;
          }

          DiscoveredCandidate candidate;
          candidate.path = discoveredPath;
          candidate.pathKey = *pathKey;
          candidate.relativePath = entry.relativePath;
          candidate.volumeKey = scanScopeVolumeKeys.value(job->scopeIndex);
          candidate.mediaType = mediaType;
          candidate.sourceScopeIndex = job->scopeIndex;
          const bool cloudFromEnumeration =
            dedup::isCloudFile(entry.attributes, entry.reparseTag);
          {
            if (request.beforeEnumeratedCandidateOpen)
            {
              request.beforeEnumeratedCandidateOpen(discoveredPath);
            }
            if (!entry.identity.available || !entry.parentIdentity.available)
            {
              job->callbackFailed = true;
              job->result.errorMessage = QStringLiteral(
                "Native traversal did not provide a complete candidate and parent identity.");
              return;
            }
            candidate.identity.volumeSerial = entry.identity.volumeSerial;
            candidate.identity.fileId = entry.identity.fileId;
            candidate.identity.sizeBytes = entry.size;
            candidate.identity.attributes = entry.attributes;
            candidate.identity.reparseTag = entry.reparseTag;
            candidate.identityValid = true;
            candidate.parentIdentity.volumeSerial = entry.parentIdentity.volumeSerial;
            candidate.parentIdentity.fileId = entry.parentIdentity.fileId;
            candidate.parentIdentityValid = true;
          }

          const dedup::LocalFileState overriddenState =
            request.pathStateOverride ? request.pathStateOverride(discoveredPath)
                                      : dedup::LocalFileState::RegularFile;
          if (cloudFromEnumeration || overriddenState == dedup::LocalFileState::CloudPlaceholder)
          {
            candidate.cloudBacked = true;
          }
          else if (overriddenState == dedup::LocalFileState::MissingOrNotRegularFile)
          {
            candidate.skipReason = CandidateSkipReason::MissingOrNotRegularFile;
            ++job->result.skippedUnreadableFiles;
          }
          else if (overriddenState == dedup::LocalFileState::Unknown)
          {
            candidate.skipReason = CandidateSkipReason::ProbeFailed;
            ++job->result.skippedUnreadableFiles;
          }
          if (candidate.skipReason == CandidateSkipReason::None)
          {
            candidate.sizeBytes = static_cast<qint64>(qMin<std::uint64_t>(
              candidate.identity.sizeBytes,
              static_cast<std::uint64_t>(std::numeric_limits<qint64>::max())));
            candidate.createdMs = nativeTimestampToMs(entry.creationTimeUtc);
            candidate.modifiedMs = nativeTimestampToMs(entry.lastWriteTimeUtc);
            candidate.accessedMs = nativeTimestampToMs(entry.lastAccessTimeUtc);
            candidate.oldestMs = dedup::minPositive3(
              candidate.createdMs, candidate.modifiedMs, candidate.accessedMs);
            candidate.newestMs =
              dedup::max3(candidate.createdMs, candidate.modifiedMs, candidate.accessedMs);
          }
          ++job->result.discoveredCandidates;
          dedup::WorkScheduler::DescriptorAcquireResult candidateAdmission =
            workScheduler->reserveDescriptors(
              dedup::WorkScheduler::DescriptorRequest{
                .scopeIndex = job->scopeIndex,
                .descriptorCount = 1,
                .queuedDescriptorBytes = discoveredCandidateDescriptorBytes(candidate),
              },
              schedulerStopSource.get_token());
          if (!candidateAdmission)
          {
            job->callbackFailed = true;
            if (
              candidateAdmission.outcome
                != dedup::WorkScheduler::DescriptorAcquireOutcome::Cancelled
              && !cancellationRequested())
            {
              job->result.errorMessage =
                QStringLiteral("Discovery descriptor admission failed (%1).")
                  .arg(static_cast<int>(candidateAdmission.outcome));
            }
            return;
          }
          if (!candidateQueue.push(
                std::move(candidate), std::move(candidateAdmission.lease), enumerationCancelPtr))
          {
            job->callbackFailed = true;
          }
        };
        const auto isCancelled = [&]() {
          return job->callbackFailed || cancellationRequested() || !waitIfPausedQuietly();
        };
        const auto shouldDescend = [&](const dedup::NativeDirectoryEntry& directoryEntry) {
          return !directoryUnderAnyScope(
            nativePathToQString(directoryEntry.path), normalizedExcludedScopePrefixes);
        };
        const dedup::NativeDirectoryWalker::AuthorizedAdvanceResult walkResult =
          job->session->advance(onEntry, isCancelled, traversalQuantum, shouldDescend);
        if (
          !job->callbackFailed
          && walkResult.status == dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus::Yielded)
        {
          return dedup::WorkScheduler::TaskDisposition::Yield;
        }
        applyTraversalTerminalResult(job, walkResult);
        job->finishOnce(&permit);
        return dedup::WorkScheduler::TaskDisposition::Complete;
      },
      [job]() { job->finishOnce(); });
    if (submitOutcome == dedup::WorkScheduler::SubmitOutcome::Accepted)
    {
      admittedTraversal = true;
      continue;
    }
    // Queue pressure is temporary. Don't hold the startup lease in the pending list, so other
    // operations can make progress before the retry.
    job->startupLease.release();
    job->releaseAdmission();
    if (submitOutcome == dedup::WorkScheduler::SubmitOutcome::QueueFull)
    {
      pendingTraversalJobs.push_back(std::move(job));
      continue;
    }
    if (
      submitOutcome != dedup::WorkScheduler::SubmitOutcome::Cancelled && !cancellationRequested())
    {
      job->result.errorMessage = QStringLiteral("Traversal scheduler admission failed (%1).")
                                   .arg(static_cast<int>(submitOutcome));
      result.errorMessage = job->result.errorMessage;
    }
    job->finishOnce();
    finishPendingTraversalJobs(result.errorMessage);
    return false;
  }

  if (
    !pendingTraversalJobs.empty() && handleBlockedJobs == pendingTraversalJobs.size()
    && activeAtStart == 0 && !admittedTraversal && traversalAdmissions->active() == 0)
  {
    if (cancellationRequested())
    {
      finishPendingTraversalJobs({});
      return true;
    }
    const dedup::OperationHandleBudget::Telemetry telemetry = operationHandleBudget->telemetry();
    handleAdmissionFailed.store(true, std::memory_order_release);
    const QString errorMessage =
      QStringLiteral(
        "Traversal native-handle admission cannot make progress: minimum reservation %1, live "
        "%2, limit %3.")
        .arg(minimumBlockedReservation)
        .arg(telemetry.liveHandles)
        .arg(telemetry.limit);
    qCWarning(dedup::diagnostics::scheduler).noquote() << errorMessage;
    finishPendingTraversalJobs(errorMessage);
  }
  return true;
}

bool PipelineSlotRunner::joinScopeEnumeration()
{
  if (scopeEnumerationJoined)
  {
    return true;
  }

  closeTraversalQueues();
  finishPendingTraversalJobs({});
  workScheduler->waitForIdle(schedulerTaskGroupId);
  if (liveTraversalJobs.load(std::memory_order_acquire) != 0)
  {
    result.errorMessage = QStringLiteral("Traversal descriptor ownership did not join.");
    return false;
  }
  {
    QMutexLocker locker(&scopeResultsMutex);
    result.skippedDirectories = static_cast<int>(qMin<qint64>(
      std::numeric_limits<int>::max(),
      static_cast<qint64>(result.skippedDirectories) + completedSkippedDirectories));
    result.skippedInvalidEntries = static_cast<int>(qMin<qint64>(
      std::numeric_limits<int>::max(),
      static_cast<qint64>(result.skippedInvalidEntries) + completedSkippedInvalidEntries));
    result.skippedScopes = static_cast<int>(qMin<qint64>(
      std::numeric_limits<int>::max(),
      static_cast<qint64>(result.skippedScopes) + completedSkippedScopes));
    if (!cancellationRequested() && createdTraversalScopeCount < scopeCount)
    {
      everyAuthorizedScopeCompleted = false;
      result.skippedScopes = static_cast<int>(qMin<qint64>(
        std::numeric_limits<int>::max(),
        static_cast<qint64>(result.skippedScopes) + scopeCount - createdTraversalScopeCount));
    }
  }
  scopeEnumerationJoined = true;
  return true;
}

void PipelineSlotRunner::reportDiscoveryProgress(const bool force)
{
  // The private eligibility spool is a replay buffer for this take. It can hold repeated records
  // and doesn't know the scan-wide membership. Report only the count the writer has acknowledged,
  // so a replay can't make the visible plan jump ahead.
  const qint64 discovered = qMax<qint64>(
    0, durableCandidateCountForProgress.load(std::memory_order_acquire));
  knownCandidatesForProgress.store(discovered, std::memory_order_release);
  if (
    !force && discovered == lastReportedDiscoveryCount
    && discoveryProgressTimer.elapsed() < 1'000)
  {
    return;
  }
  if (
    !force && discovered - lastReportedDiscoveryCount < 4'096
    && discoveryProgressTimer.elapsed() < 500)
  {
    return;
  }
  const int boundedDiscovered =
    static_cast<int>(std::min<qint64>(discovered, std::numeric_limits<int>::max()));
  const QString stage =
    hashDuringDiscoveryActive
      ? (discovered > 0
           ? QStringLiteral("Discovering files safely (%1 found; checking as they are found)...")
               .arg(discovered)
           : QStringLiteral(
               "Discovering included scopes safely; files are checked as they are found..."))
    : discovered > 0
      ? QStringLiteral("Discovering files safely (%1 found; groups start after discovery)...")
          .arg(discovered)
      : QStringLiteral("Discovering included scopes safely; groups start after discovery...");
  emitProgress(stage, 0, boundedDiscovered);
  lastReportedDiscoveryCount = discovered;
  discoveryProgressTimer.restart();
}

void PipelineSlotRunner::closeTraversalQueues()
{
  candidateQueue.close();
}

std::optional<ScanResult> PipelineSlotRunner::bootstrapJournalAndSession()
{
  const std::vector<dedup::AuthorizedScope>& authorizedScopes =
    authorizationSnapshot->authorizedScopes();
journalBaselines.reserve(scanScopes.size());
QSet<QString> probedJournalVolumes;
  journalFastPathAvailable = !scanScopes.isEmpty();
if (operationResources != nullptr && operationResources->journalBootstrapComplete)
{
  journalBaselines = operationResources->journalBaselines;
  journalFallbackVolumeKeys = operationResources->journalFallbackVolumeKeys;
  journalFallbackReasons = operationResources->journalFallbackReasons;
  localizedJournalFallbackVolumeKeys =
    operationResources->localizedJournalFallbackVolumeKeys;
  journalFastPathAvailable = operationResources->journalFastPathAvailable;
}
else
{
  for (qsizetype scopeIndex = 0; scopeIndex < scanScopes.size(); ++scopeIndex)
  {
  if (cancellationRequested())
  {
    result.cancelled = true;
    return result;
  }
  if (scanScopeVolumeKeys.value(scopeIndex).isEmpty())
  {
    journalFastPathAvailable = false;
    if (scopeIndex < static_cast<qsizetype>(authorizedScopes.size()))
    {
      const QByteArray durableVolumeKey =
        dedup::volumeSerialBytes(authorizedScopes.at(scopeIndex).identity().volumeSerial);
      journalFallbackVolumeKeys.insert(durableVolumeKey);
      journalFallbackReasons.insert(
        durableVolumeKey, QStringLiteral("No scheduler device binding was available."));
    }
    continue;
  }
  BoundedUsnResult scheduledState = executeScheduledUsn(
    workScheduler,
    operationHandleBudget,
    scopeIndex,
    boundedUsnOptions(),
    makeUsnQueryRequest(dedup::nativePath(scanScopes.at(scopeIndex))));
  if (scheduledState.cancelled() || cancellationRequested())
  {
    result.cancelled = true;
    return result;
  }
  auto* scheduledStateValue = std::get_if<UsnQueryResult>(&scheduledState.value);
  if (!scheduledState.completed() || scheduledStateValue == nullptr)
  {
    journalFastPathAvailable = false;
    const QByteArray durableVolumeKey =
      dedup::volumeSerialBytes(authorizedScopes.at(scopeIndex).identity().volumeSerial);
    journalFallbackVolumeKeys.insert(durableVolumeKey);
    journalFallbackReasons.insert(
      durableVolumeKey,
      QStringLiteral(
        "USN operation=query scope=%1 filesystem=%2 volume_serial=%3 did not complete "
        "(completion=%4; %5).")
        .arg(
          scanScopes.at(scopeIndex),
          QString::fromLatin1(QStorageInfo(scanScopes.at(scopeIndex)).fileSystemType()),
          QString::fromLatin1(durableVolumeKey.toHex()))
        .arg(static_cast<int>(scheduledState.completion))
        .arg(currentProcessUsnTokenDiagnostic()));
    continue;
  }
  UsnQueryResult state = std::move(*scheduledStateValue);
  if (!state)
  {
    if (state.error().code == dedup::UsnJournalErrorCode::Cancelled)
    {
      result.cancelled = true;
      return result;
    }
    journalFastPathAvailable = false;
    const QByteArray durableVolumeKey =
      dedup::volumeSerialBytes(authorizedScopes.at(scopeIndex).identity().volumeSerial);
    journalFallbackVolumeKeys.insert(durableVolumeKey);
    // Plain words first; the technical text stays for support.
    const QString plainReason =
      state.error().code == dedup::UsnJournalErrorCode::NonNtfsVolume
        ? QStringLiteral(
            "This drive's file system has no change journal, so every folder is checked "
            "on each scan. ")
        : state.error().code == dedup::UsnJournalErrorCode::AccessDenied
            ? QStringLiteral(
                "This app's fast rescan of this drive needs administrator rights, and the "
                "app has to run without them to use the Recycle Bin, so every folder is "
                "checked on each scan. ")
            : QString();
    journalFallbackReasons.insert(
      durableVolumeKey,
      plainReason + QStringLiteral(
        "USN operation=query scope=%1 filesystem=%2 volume_serial=%3 failed "
        "(code=%4 native_error=%5; %6).")
        .arg(
          scanScopes.at(scopeIndex),
          QString::fromLatin1(QStorageInfo(scanScopes.at(scopeIndex)).fileSystemType()),
          QString::fromLatin1(durableVolumeKey.toHex()))
        .arg(static_cast<int>(state.error().code))
        .arg(state.error().nativeError)
        .arg(currentProcessUsnTokenDiagnostic()));
    continue;
  }
  const QString journalVolumeKey = usnVolumeKey(state->volumeSerial);
  if (probedJournalVolumes.contains(journalVolumeKey))
  {
    // Drive letters and mount points of the same authorized volume share one checkpoint. Separate
    // partitions on one physical device keep their own journals.
    continue;
  }
  probedJournalVolumes.insert(journalVolumeKey);
    journalBaselines.push_back(
      ScanJournalBaseline{
        journalVolumeKey,
        scanScopes.at(scopeIndex),
        scopeIndex,
        dedup::volumeSerialBytes(authorizedScopes.at(scopeIndex).identity().volumeSerial),
        state->nextUsn,
        state->nextUsn,
        *state});
  }
  if (operationResources != nullptr)
  {
    operationResources->journalBaselines = journalBaselines;
    operationResources->localizedJournalFallbackVolumeKeys =
      localizedJournalFallbackVolumeKeys;
    operationResources->journalFallbackVolumeKeys = journalFallbackVolumeKeys;
    operationResources->journalFallbackReasons = journalFallbackReasons;
    operationResources->journalFastPathAvailable = journalFastPathAvailable;
    operationResources->journalBootstrapComplete = true;
  }
}
durableSeed.generation = 1;
durableSeed.mediaMode = request.mediaMode;
durableSeed.authorizationEpoch = request.context.dataEpoch;
durableSeed.retainedCacheScopes = request.retainedCacheScopes;
for (const ScanJournalBaseline& baseline : std::as_const(journalBaselines))
{
  journalByVolumeKey.insert(baseline.durableVolumeKey, baseline);
}
for (qsizetype index = 0; index < static_cast<qsizetype>(authorizedScopes.size()); ++index)
{
  const dedup::AuthorizedScope& scope = authorizedScopes.at(index);
  const QByteArray pathKey =
    dedup::binaryPathKeyForDatabase(QStringView(scope.locator())).value_or(QByteArray{});
  const QByteArray volumeSerial = dedup::volumeSerialBytes(scope.identity().volumeSerial);
  const QByteArray fileId = dedup::fileIdBytes(scope.identity().fileId);
  const QByteArray volumeKey = volumeSerial;
  durableSeed.scopes.push_back(dedup::DiscoveryScopeSeed{
    .scopeKind = 0,
    .ordinal = static_cast<int>(index),
    .locator = scope.locator(),
    .pathKey = pathKey,
    .rootVolumeSerial = volumeSerial,
    .rootFileId = fileId,
    .volumeKey = volumeKey,
    .enabled = true,
    .locatorOnly = false,
  });
  // Only included roots seed discovery volumes. The exclusion sentinels below have no frontier or
  // physical volume to keep the plan open.
  if (!volumeSeeds.contains(volumeKey))
  {
    dedup::DiscoveryVolumeSeed volume;
    volume.volumeKey = volumeKey;
    volume.volumeSerial = volumeSerial;
    const auto journal = journalByVolumeKey.constFind(volumeKey);
    if (journal != journalByVolumeKey.cend())
    {
      volume.journalSupported = true;
      volume.journalId = dedup::volumeSerialBytes(journal->state.journalId);
      volume.baselineUsn = journal->state.nextUsn;
    }
    volumeSeeds.insert(volumeKey, std::move(volume));
  }
}
for (qsizetype index = 0; index < scanLocatorOnlyExcludedScopes.size(); ++index)
{
  const QString& locator = scanLocatorOnlyExcludedScopes.at(index);
  const QByteArray pathKey =
    dedup::binaryPathKeyForDatabase(QStringView(locator)).value_or(QByteArray{});
  durableSeed.scopes.push_back(dedup::DiscoveryScopeSeed{
    .scopeKind = 1,
    .ordinal = static_cast<int>(index),
    .locator = locator,
    .pathKey = pathKey,
    .rootVolumeSerial = QByteArray(8, '\0'),
    .rootFileId = QByteArray(16, '\0'),
    .volumeKey = QByteArrayLiteral("locator-only"),
    .enabled = true,
    .locatorOnly = true,
  });
}
durableSeed.configurationDigest =
  dedup::DurableScanState::configurationDigest(request.mediaMode, durableSeed.scopes);
durableSeed.volumes.reserve(volumeSeeds.size());
for (const dedup::DiscoveryVolumeSeed& volume : std::as_const(volumeSeeds))
{
  durableSeed.volumes.push_back(volume);
  if (!volume.journalSupported)
  {
    unsupportedConsistencyVolumeKeys.insert(volume.volumeKey);
    journalFallbackVolumeKeys.insert(volume.volumeKey);
  }
}
for (const QString& locator : configuredIncludedScopes)
{
  if (const auto key = dedup::binaryPathKeyForDatabase(QStringView(locator)))
  {
    configuredIncludedScopeKeys.insert(*key);
  }
}
for (const QString& locator : configuredExcludedScopes)
{
  if (const auto key = dedup::binaryPathKeyForDatabase(QStringView(locator)))
  {
    configuredExcludedScopeKeys.insert(*key);
  }
}
  includedScopeTemporarilyUnavailable = result.skippedScopes > 0;
if (includedScopeTemporarilyUnavailable && operationResources != nullptr)
{
  operationResources->configuredScopeUnavailable->store(true, std::memory_order_release);
}
const auto beforeDurableStartupRecovery = request.beforeDurableStartupRecoveryForTesting;
const auto afterDurableStartupRecovery = request.afterDurableStartupRecoveryForTesting;
if (preparedRollingPass)
{
  // Prepared gets a fixed session descriptor from the foreground coordinator. It can't run startup
  // recovery, configuration reconciliation or session bootstrap, or change the parent's descriptor.
  durableSession = operationResources->durableSession;
  durableSession.created = false;
}
else if (operationResources != nullptr && operationResources->durableSessionOpened)
{
  // Startup recovery and configuration reconciliation run once. Session phase and coverage can
  // change: an earlier take may have moved the baseline into journal reconciliation or advanced a
  // journal cursor. Reload that one row before deciding which journal table and fence rules apply.
  try
  {
    const auto refreshed =
      writeCoordinator
        ->submitCancellable(
          [sessionId = operationResources->durableSession.sessionId](QSqlDatabase& writeDatabase) {
            QString error;
            const auto session =
              dedup::DurableScanState::sessionById(writeDatabase, sessionId, &error);
            return std::pair{session, error};
          },
          scanStopToken,
          DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
        .get();
    if (!refreshed.first)
    {
      result.errorMessage = refreshed.second.isEmpty()
                              ? QStringLiteral("The resumable scan session is no longer available.")
                              : refreshed.second;
      return result;
    }
    const QByteArray expectedConfigurationDigest =
      !operationResources->durableSession.configurationDigest.isEmpty()
        ? operationResources->durableSession.configurationDigest
        : durableSeed.configurationDigest;
    if (refreshed.first->configurationDigest != expectedConfigurationDigest)
    {
      result.errorMessage =
        QStringLiteral("The resumable scan configuration changed while the scan was running.");
      return result;
    }
    durableSession.sessionId = refreshed.first->id;
    durableSession.generation = refreshed.first->generation;
    durableSession.state = refreshed.first->state;
    durableSession.coverage = refreshed.first->coverage;
    durableSession.configurationDigest = refreshed.first->configurationDigest;
    operationResources->durableSession = durableSession;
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
  // `created` only means something in the first setup pass. A continuation that reuses the same
  // descriptor must not run the new-session fallback again.
  durableSession.created = false;
  qCInfo(dedup::diagnostics::scan)
    << "Durable continuation reusing established session" << durableSession.sessionId;
}
else
{
  try
  {
  durableSession =
    writeCoordinator
      ->submitCancellable(
        [durableSeed = this->durableSeed,
         restartFromBeginning = request.restartFromBeginning,
         databasePath = request.databasePath,
         configuredIncludedScopeKeys = this->configuredIncludedScopeKeys,
         configuredExcludedScopeKeys = this->configuredExcludedScopeKeys,
         includedScopeTemporarilyUnavailable = this->includedScopeTemporarilyUnavailable,
         beforeDurableStartupRecovery,
         afterDurableStartupRecovery,
         scanStopToken = this->scanStopToken](QSqlDatabase& writeDatabase) {
          DurableSessionStart started;
          const auto reconcileCancelled = [scanStopToken]() {
            return scanStopToken.stop_requested();
          };
          const auto createBaseline = [&](const dedup::DiscoverySessionSeed& seed) {
            auto nextSeed = seed;
            const auto latest =
              dedup::DurableScanState::latestSession(writeDatabase, &started.errorMessage);
            if (!started.errorMessage.isEmpty())
            {
              return started;
            }
            if (latest)
            {
              if (latest->generation == std::numeric_limits<int>::max())
              {
                started.errorMessage = QStringLiteral("The scan generation limit was reached.");
                return started;
              }
              // Sessions are picked by generation first, then id. A replacement has to follow the
              // current generation, including any bump from the media transition just before.
              nextSeed.generation = std::max(nextSeed.generation, latest->generation + 1);
            }
            const auto created = dedup::DurableScanState::createBaselineSession(
              writeDatabase, nextSeed, &started.errorMessage);
            if (created)
            {
              started.sessionId = created->id;
              started.generation = created->generation;
              started.state = created->state;
              started.coverage = created->coverage;
              started.configurationDigest = created->configurationDigest;
              started.created = true;
            }
            return started;
          };
          qint64 requiredFreeBytes = 0;
          if (!dedup::DurableScanState::maintainStorageReserve(
                databasePath, 4LL * 1024LL * 1024LL, &requiredFreeBytes,
                &started.errorMessage))
          {
            return started;
          }
          if (beforeDurableStartupRecovery)
          {
            beforeDurableStartupRecovery();
          }
          if (!dedup::DurableScanState::recoverInterruptedWork(
                writeDatabase, &started.errorMessage))
          {
            return started;
          }
          if (afterDurableStartupRecovery)
          {
            afterDurableStartupRecovery();
          }
          if (restartFromBeginning)
          {
            // Only this branch, before any session is open, uses the restart intent. Later Head and
            // Prepared slots share the new session.
            return createBaseline(durableSeed);
          }
          if (const auto latest =
                dedup::DurableScanState::latestSession(writeDatabase, &started.errorMessage);
              latest && latest->mediaMode != durableSeed.mediaMode)
          {
            bool hasExclusions = std::ranges::any_of(
              durableSeed.scopes,
              [](const dedup::DiscoveryScopeSeed& scope) { return scope.scopeKind == 1; });
            if (!hasExclusions)
            {
              QSqlQuery existingExclusions(writeDatabase);
              existingExclusions.prepare(QStringLiteral(
                "SELECT EXISTS(SELECT 1 FROM scan_discovery_scopes "
                "WHERE session_id = ? AND scope_kind = 1 AND enabled = 1)"));
              existingExclusions.bindValue(0, latest->id);
              if (!existingExclusions.exec() || !existingExclusions.next())
              {
                started.errorMessage = existingExclusions.lastError().text().isEmpty()
                  ? QStringLiteral("The existing scan exclusions could not be inspected.")
                  : existingExclusions.lastError().text();
                return started;
              }
              hasExclusions = existingExclusions.value(0).toBool();
            }
            if (hasExclusions)
            {
              // Locator-only exclusions can't take part in physical frontier reconciliation. Keep
              // the media transition's cache pruning, but tie it to the existing scope identities
              // before creating the new baseline. With the desired digest, an upgrade would label
              // old physical exclusion rows as locator-only.
              QVector<dedup::DiscoveryScopeSeed> existingScopes;
              QSqlQuery scopeIdentities(writeDatabase);
              scopeIdentities.prepare(QStringLiteral(
                "SELECT scope_kind, path_key, root_volume_serial, root_file_id "
                "FROM scan_discovery_scopes WHERE session_id = ? AND enabled = 1 "
                "ORDER BY scope_kind, ordinal"));
              scopeIdentities.bindValue(0, latest->id);
              if (!scopeIdentities.exec())
              {
                started.errorMessage = scopeIdentities.lastError().text();
                return started;
              }
              while (scopeIdentities.next())
              {
                dedup::DiscoveryScopeSeed scope{
                  .scopeKind = scopeIdentities.value(0).toInt(),
                  .pathKey = scopeIdentities.value(1).toByteArray(),
                  .rootVolumeSerial = scopeIdentities.value(2).toByteArray(),
                  .rootFileId = scopeIdentities.value(3).toByteArray(),
                };
                scope.locatorOnly = scope.scopeKind == 1
                  && scope.rootVolumeSerial == QByteArray(8, '\0')
                  && scope.rootFileId == QByteArray(16, '\0');
                existingScopes.push_back(std::move(scope));
              }
              if (scopeIdentities.lastError().isValid() || existingScopes.isEmpty())
              {
                started.errorMessage = scopeIdentities.lastError().text().isEmpty()
                  ? QStringLiteral("The existing scan scope identities are unavailable.")
                  : scopeIdentities.lastError().text();
                return started;
              }
              scopeIdentities.finish();
              const QByteArray transitionedDigest = dedup::DurableScanState::configurationDigest(
                durableSeed.mediaMode, existingScopes);
              if (!dedup::DurableScanState::transitionMediaMode(
                    writeDatabase, latest->id, durableSeed.mediaMode,
                    transitionedDigest, &started.errorMessage))
              {
                return started;
              }
              return createBaseline(durableSeed);
            }
            if (!dedup::DurableScanState::transitionMediaMode(
                  writeDatabase,
                  latest->id,
                  durableSeed.mediaMode,
                  durableSeed.configurationDigest,
                  &started.errorMessage))
            {
              return started;
            }
            bool handled = false;
            const auto reconciled = dedup::DurableScanState::reconcileIncludedScopes(
              writeDatabase, durableSeed, &handled, nullptr, &started.errorMessage,
              reconcileCancelled);
            if (reconciled)
            {
              started.sessionId = reconciled->id;
              started.generation = reconciled->generation;
              started.state = reconciled->state;
              started.coverage = reconciled->coverage;
              started.configurationDigest = reconciled->configurationDigest;
              return started;
            }
            if (handled || !started.errorMessage.isEmpty())
            {
              return started;
            }
            // This contract can't be reconciled and needs a new baseline. Don't pick up the digest
            // just stamped as a compatible session.
            return createBaseline(durableSeed);
          }
          if (const auto existing = dedup::DurableScanState::findCompatibleSession(
                writeDatabase, durableSeed.configurationDigest, &started.errorMessage))
          {
            // A compatible session keeps the saved plan but still has the previous operation's
            // authorization epoch. Recovery has drained its leases, so update the identity before
            // admitting new work.
            if (existing->authorizationEpoch != durableSeed.authorizationEpoch
                && !dedup::DurableScanState::rebindCompatibleSessionAuthorization(
                  writeDatabase, *existing, durableSeed.authorizationEpoch, &started.errorMessage))
            {
              return started;
            }
            started.sessionId = existing->id;
            started.generation = existing->generation;
            started.state = existing->state;
            started.coverage = existing->coverage;
            started.configurationDigest = existing->configurationDigest;
            return started;
          }
          if (!started.errorMessage.isEmpty())
          {
            return started;
          }
          if (includedScopeTemporarilyUnavailable)
          {
            QString latestError;
            const auto latest =
              dedup::DurableScanState::latestSession(writeDatabase, &latestError);
            if (!latestError.isEmpty())
            {
              started.errorMessage = latestError;
              return started;
            }
            if (latest && latest->mediaMode == durableSeed.mediaMode)
            {
              QSet<QByteArray> existingIncluded;
              QSet<QByteArray> existingExcluded;
              QSqlQuery scopes(writeDatabase);
              scopes.prepare(QStringLiteral(
                "SELECT scope_kind, path_key FROM scan_discovery_scopes "
                "WHERE session_id = ? AND enabled = 1"));
              scopes.bindValue(0, latest->id);
              if (!scopes.exec())
              {
                started.errorMessage = scopes.lastError().text();
                return started;
              }
              while (scopes.next())
              {
                (scopes.value(0).toInt() == 0 ? existingIncluded : existingExcluded)
                  .insert(scopes.value(1).toByteArray());
              }
              if (scopes.lastError().isValid())
              {
                started.errorMessage = scopes.lastError().text();
                return started;
              }
              if (
                existingIncluded == configuredIncludedScopeKeys
                && existingExcluded == configuredExcludedScopeKeys)
              {
                // The scope wasn't removed from the configuration, it only lost authorization. Keep
                // the unavailable root and its committed rows while healthy roots continue.
                started.sessionId = latest->id;
                started.generation = latest->generation;
                started.state = latest->state;
                started.coverage = latest->coverage;
                started.configurationDigest = latest->configurationDigest;
                return started;
              }
            }
          }
          bool configurationHandled = false;
          if (const auto reconciled = dedup::DurableScanState::reconcileIncludedScopes(
                writeDatabase,
                durableSeed,
                &configurationHandled,
                nullptr,
                &started.errorMessage,
                reconcileCancelled))
          {
            started.sessionId = reconciled->id;
            started.generation = reconciled->generation;
            started.state = reconciled->state;
            started.coverage = reconciled->coverage;
            started.configurationDigest = reconciled->configurationDigest;
            return started;
          }
          if (configurationHandled || !started.errorMessage.isEmpty())
          {
            return started;
          }
          return createBaseline(durableSeed);
        },
        scanStopToken,
        DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
      .get();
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
}
if (durableSession.sessionId <= 0 && durableSession.errorMessage.isEmpty()
    && scanStopToken.stop_requested())
{
  result.cancelled = true;
  return result;
}
if (durableSession.sessionId <= 0)
{
  result.errorMessage = durableSession.errorMessage.isEmpty()
                          ? QStringLiteral("The resumable scan session could not be opened.")
                          : durableSession.errorMessage;
  return result;
}
// shortcut: a reused session keeps a journal_supported = 0 volume on the
// non-journal route even when the journal query now succeeds (for example
// one elevated launch), because every journal fence writer updates only
// journal_supported = 1 rows; upgrade when a journal route for an existing
// session is designed (plan E40). A new session seeds the flag from this
// run's query, so it still gets the journal route.
if (!durableSession.created)
{
  for (qsizetype demotedIndex = journalBaselines.size() - 1; demotedIndex >= 0; --demotedIndex)
  {
    const QByteArray demotedVolumeKey = journalBaselines.at(demotedIndex).durableVolumeKey;
    QSqlQuery durableJournalSupport(db);
    if (!durableJournalSupport.prepare(QStringLiteral(
          "SELECT journal_supported FROM scan_discovery_volumes "
          "WHERE session_id = ? AND volume_key = ? LIMIT 1")))
    {
      result.errorMessage = durableJournalSupport.lastError().text();
      return result;
    }
    durableJournalSupport.bindValue(0, durableSession.sessionId);
    durableJournalSupport.bindValue(1, demotedVolumeKey);
    if (!durableJournalSupport.exec())
    {
      result.errorMessage = durableJournalSupport.lastError().text();
      return result;
    }
    if (!durableJournalSupport.next() || durableJournalSupport.value(0).toBool())
    {
      continue;
    }
    durableJournalSupport.finish();
    // Same state as a failed journal query for this volume.
    journalBaselines.removeAt(demotedIndex);
    journalFastPathAvailable = false;
    journalFallbackVolumeKeys.insert(demotedVolumeKey);
    unsupportedConsistencyVolumeKeys.insert(demotedVolumeKey);
    journalFallbackReasons.insert(
      demotedVolumeKey,
      QStringLiteral(
        "USN journal not used for volume_serial=%1: this scan session was created without it.")
        .arg(QString::fromLatin1(demotedVolumeKey.toHex())));
  }
}
result.candidatePlanGeneration = durableSession.generation;
if (operationResources != nullptr && !operationResources->durableSessionOpened)
{
  operationResources->durableSession = durableSession;
  operationResources->durableSessionOpened = true;
  operationResources->durableSessionCreatedInOperation = durableSession.created;
}
if (operationResources == nullptr || !operationResources->deferredVolumesRetried)
for (const QByteArray& volumeKey : request.retryDeferredVolumeKeys)
{
  if (volumeKey.isEmpty())
  {
    continue;
  }
  try
  {
    const auto retryResult =
      writeCoordinator
        ->submitCancellable(
          [sessionId = durableSession.sessionId, volumeKey](QSqlDatabase& writeDatabase) {
            QString error;
            const bool retried = dedup::DurableScanState::retryDeferredVolume(
              writeDatabase, sessionId, volumeKey, &error);
            return std::pair{retried, error};
          },
          scanStopToken,
          DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
        .get();
    if (!retryResult.first)
    {
      result.errorMessage = retryResult.second.isEmpty()
                              ? QStringLiteral("A deferred volume could not be retried.")
                              : retryResult.second;
      return result;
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
}
if (operationResources != nullptr)
{
  operationResources->deferredVolumesRetried = true;
}
if (operationResources == nullptr || !operationResources->excludedWorkRepaired)
{
  try
  {
    constexpr int kExcludedWorkRepairBatchRows = 1'024;
    bool moreExcludedWork = false;
    do
    {
      const auto repair =
        writeCoordinator
          ->submitCancellable(
            [sessionId = durableSession.sessionId](QSqlDatabase& writeDatabase) {
              QString error;
              const auto repaired = dedup::DurableScanState::repairExcludedWork(
                writeDatabase, sessionId, kExcludedWorkRepairBatchRows, &error);
              return std::pair{repaired, error};
            },
            scanStopToken,
            DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
          .get();
      if (!repair.first)
      {
        result.errorMessage =
          repair.second.isEmpty()
            ? QStringLiteral("Excluded durable scan work could not be repaired.")
            : repair.second;
        return result;
      }
      moreExcludedWork = repair.first->moreRemaining;
    } while (moreExcludedWork && !cancellationRequested());
    if (moreExcludedWork)
    {
      result.cancelled = true;
      return result;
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
}
if (operationResources != nullptr)
{
  operationResources->excludedWorkRepaired = true;
}
result.kind = durableSession.created
                ? dedup::ScanKind::NewBaseline
                : (durableSession.coverage == dedup::DiscoveryCoverageState::Complete
                     ? dedup::ScanKind::JournalDelta
                     : dedup::ScanKind::ResumeBaseline);
result.phase =
  durableSession.state == dedup::DiscoverySessionState::JournalReconciliation
    ? dedup::ScanPhase::JournalReconciliation
    : (durableSession.coverage == dedup::DiscoveryCoverageState::Complete
         ? dedup::ScanPhase::DeltaApplying
         : dedup::ScanPhase::BaselineDiscovery);
result.baselineCoverageComplete =
  durableSession.coverage == dedup::DiscoveryCoverageState::Complete;
localDurableDiscoveryProducer =
  std::make_shared<DurableDiscoveryProducer>(makeDurableDiscoveryProducerInputs());
if (operationResources != nullptr)
{
  const auto producerInputs = makeDurableDiscoveryProducerInputs();
  if (operationResources->durableDiscoveryProducer
      && (operationResources->durableDiscoveryProducer->inputs().sessionId
            != producerInputs.sessionId
          || operationResources->durableDiscoveryProducer->inputs().authorizationEpoch
            != producerInputs.authorizationEpoch
          || operationResources->durableDiscoveryProducer->inputs().operationId
            != producerInputs.operationId
          || operationResources->durableDiscoveryProducer->inputs().databasePath
            != producerInputs.databasePath))
  {
    if (operationResources->durableDiscoveryProducer->hasPendingWork())
    {
      result.errorMessage = QStringLiteral(
        "Pending durable discovery belongs to a different scan operation context.");
      return result;
    }
    operationResources->durableDiscoveryProducer.reset();
  }
  if (!operationResources->durableDiscoveryProducer)
  {
    operationResources->durableDiscoveryProducer =
      std::make_shared<DurableDiscoveryProducer>(producerInputs);
  }
  durableDiscoveryProducerOwner = operationResources->durableDiscoveryProducer;
}
else
{
  durableDiscoveryProducerOwner = localDurableDiscoveryProducer;
}
  durableDiscoveryContinuationOwner = durableDiscoveryProducerOwner->continuationOwner();
  const bool durableDiscoveryContinuationRetained = durableDiscoveryProducerOwner->hasPendingWork();
  durableFrontierHandedToContinuation =
    (operationResources != nullptr && operationResources->deferRollingTailCommit)
    || durableDiscoveryContinuationRetained;
  durableLeaseRecoveryRequested = false;
  return std::nullopt;
}

std::optional<ScanResult> PipelineSlotRunner::prepareJournalAndFallbackRoutes()
{
  const std::vector<dedup::AuthorizedScope>& authorizedScopes =
    authorizationSnapshot->authorizedScopes();
  durableJournalReconciliation =
    durableSession.state == dedup::DiscoverySessionState::JournalReconciliation;
  journalReconciliationActive = durableJournalReconciliation;
qCInfo(dedup::diagnostics::scan).noquote()
  << QStringLiteral(
       "journal_route mode=%1 session=%2 state=%3 coverage=%4 fast=%5 fallbacks=%6 created=%7")
       .arg(preparedRollingPass ? QStringLiteral("prepared_replay") : QStringLiteral("discovery"))
       .arg(durableSession.sessionId)
       .arg(static_cast<int>(durableSession.state))
       .arg(static_cast<int>(durableSession.coverage))
       .arg(journalFastPathAvailable ? 1 : 0)
       .arg(journalFallbackVolumeKeys.size())
       .arg(durableSession.created ? 1 : 0);
if (!preparedRollingPass && !journalBaselines.isEmpty())
{
  qsizetype journalRecordsRemaining = dedup::kMaximumJournalPageRecords;
  const qsizetype firstJournalVolume = operationResources != nullptr
    ? operationResources->nextJournalVolumeIndex % journalBaselines.size() : 0;
  for (qsizetype journalOffset = 0; journalOffset < journalBaselines.size(); ++journalOffset)
  {
    const qsizetype journalIndex = (firstJournalVolume + journalOffset) % journalBaselines.size();
    ScanJournalBaseline& baseline = journalBaselines[journalIndex];
    const QByteArray baselineVolumeKey = baseline.durableVolumeKey;
    // An earlier pass may have restarted this volume for a full or subtree fallback. Its journal
    // interval waits on purpose until that traversal drains. Reading the volume-journal checkpoint
    // here would replay the triggering page on every continuation.
    if (journalFallbackVolumeKeys.contains(baselineVolumeKey))
    {
      continue;
    }
    const auto markJournalFallback = [&]() {
      journalFastPathAvailable = false;
      journalFallbackVolumeKeys.insert(baselineVolumeKey);
      // The stored cursor may belong to a wrapped or replaced journal. Restart only this volume at
      // the current journal's own J0. The final fallback traversal captures J1 later.
      baseline.cursorUsn = baseline.state.nextUsn;
      baseline.fenceUsn = baseline.state.nextUsn;
    };
    QString witnessError;
    const auto materializationWitness =
      durableSession.state == dedup::DiscoverySessionState::Complete
        ? std::optional<dedup::JournalMaterializationWitness>{}
        : dedup::DurableScanState::loadJournalMaterializationWitness(
            db, durableSession.sessionId, baselineVolumeKey, &witnessError);
    if (!witnessError.isEmpty())
    {
      result.errorMessage = witnessError;
      return result;
    }
    if (materializationWitness
        && (materializationWitness->generation != durableSession.generation
            || materializationWitness->authorizationEpoch != request.context.dataEpoch
            || materializationWitness->configurationDigest != durableSession.configurationDigest))
    {
      result.cancelled = true;
      return result;
    }
    bool useDurableJournalCheckpoint =
      durableJournalReconciliation || materializationWitness.has_value();
    if (!useDurableJournalCheckpoint
        && durableSession.coverage == dedup::DiscoveryCoverageState::Partial)
    {
      // restartScope() puts the session back into baseline discovery but resets only the affected
      // volume. Healthy siblings keep their captured J1. Choosing a checkpoint by session phase
      // alone would import a newer native head on every fallback take.
      QSqlQuery volumePhase(db);
      if (!volumePhase.prepare(QStringLiteral(
            "SELECT state FROM scan_discovery_volumes "
            "WHERE session_id=? AND volume_key=? AND journal_supported=1 LIMIT 1")))
      {
        result.errorMessage = volumePhase.lastError().text();
        return result;
      }
      volumePhase.bindValue(0, durableSession.sessionId);
      volumePhase.bindValue(1, baselineVolumeKey);
      if (!volumePhase.exec())
      {
        result.errorMessage = volumePhase.lastError().text();
        return result;
      }
      if (volumePhase.next())
      {
        const int phase = volumePhase.value(0).toInt();
        useDurableJournalCheckpoint = phase == 2 || phase == 3;
      }
      volumePhase.finish();
    }
    if (useDurableJournalCheckpoint)
    {
      // Check journal identity and retention again on every page, but don't move the captured J1
      // endpoint. Later changes belong to the next scan generation.
      BoundedUsnResult refreshedState = executeScheduledUsn(
        workScheduler,
        operationHandleBudget,
        baseline.schedulerScopeIndex,
        boundedUsnOptions(),
        makeUsnQueryRequest(dedup::nativePath(baseline.representativeScope)));
      if (refreshedState.cancelled() || cancellationRequested())
      {
        result.cancelled = true;
        return result;
      }
      auto* refreshedValue = std::get_if<UsnQueryResult>(&refreshedState.value);
      if (!refreshedState.completed() || refreshedValue == nullptr || !*refreshedValue)
      {
        markJournalFallback();
        continue;
      }
      if (refreshedValue->value().volumeSerial != baseline.state.volumeSerial)
      {
        markJournalFallback();
        continue;
      }
      if (refreshedValue->value().journalId != baseline.state.journalId)
      {
        // Same volume, but its old journal is gone. Start the fallback at the new journal's J0.
        // With the old identity, every final-fence retry would reject the same replacement forever.
        // The volume isn't complete yet and still needs its full traversal.
        baseline.state = refreshedValue->value();
        markJournalFallback();
        continue;
      }
      baseline.state = refreshedValue->value();
    }
    QSqlQuery checkpointQuery(db);
    const QString checkpointSql =
      useDurableJournalCheckpoint
        ? QStringLiteral(
            "SELECT volume_serial, journal_id, cursor_usn, fence_usn "
            "FROM scan_discovery_volumes "
            "WHERE session_id = ? AND volume_key = ? AND journal_supported = 1 LIMIT 1")
        : QStringLiteral(
            "SELECT journal.volume_serial, journal.journal_id, journal.next_usn "
            "FROM scan_volume_journals AS journal "
            "JOIN scan_runs AS run ON run.id = journal.completed_run "
            "WHERE journal.volume_key = ? AND journal.scope_set_key = ? "
            "AND run.finished_ms > 0 LIMIT 1");
    if (!checkpointQuery.prepare(checkpointSql))
    {
      result.errorMessage = checkpointQuery.lastError().text();
      return result;
    }
    if (useDurableJournalCheckpoint)
    {
      checkpointQuery.bindValue(0, durableSession.sessionId);
      checkpointQuery.bindValue(1, baseline.durableVolumeKey);
    }
    else
    {
      checkpointQuery.bindValue(0, baseline.volumeKey);
      checkpointQuery.bindValue(1, scopeSetKey);
    }
    if (!checkpointQuery.exec())
    {
      result.errorMessage = checkpointQuery.lastError().text();
      checkpointQuery.finish();
      return result;
    }
    if (!checkpointQuery.next())
    {
      checkpointQuery.finish();
      markJournalFallback();
      continue;
    }

    std::uint64_t storedVolumeSerial = 0;
    const bool volumeSerialValid =
      useDurableJournalCheckpoint
        ? dedup::volumeSerialFromBytes(
            checkpointQuery.value(0).toByteArray(), &storedVolumeSerial)
        : ((storedVolumeSerial = dedup::unsignedIdentityValueFromSqlInteger(
              checkpointQuery.value(0).toLongLong())),
           true);
    std::uint64_t storedJournalId = 0;
    const bool journalIdValid =
      dedup::volumeSerialFromBytes(checkpointQuery.value(1).toByteArray(), &storedJournalId);
    std::uint64_t expectedDurableVolumeSerial = baseline.state.volumeSerial;
    const bool expectedDurableVolumeSerialValid =
      !useDurableJournalCheckpoint
      || dedup::volumeSerialFromBytes(
        baseline.durableVolumeKey, &expectedDurableVolumeSerial);
    const qint64 storedNextUsn = checkpointQuery.value(2).toLongLong();
    const qint64 storedFenceUsn =
      materializationWitness ? materializationWitness->fixedFenceUsn
        : (useDurableJournalCheckpoint ? checkpointQuery.value(3).toLongLong()
                                       : baseline.state.nextUsn);
    checkpointQuery.finish();
    const dedup::UsnCheckpoint storedCheckpoint{storedJournalId, storedNextUsn};
    if (
      !volumeSerialValid || !journalIdValid || !expectedDurableVolumeSerialValid
      || storedVolumeSerial != expectedDurableVolumeSerial
      || !dedup::UsnJournal::validateCheckpoint(baseline.state, storedCheckpoint))
    {
      markJournalFallback();
      continue;
    }
    baseline.cursorUsn = storedNextUsn;
    const qint64 capturedFenceUsn = baseline.state.nextUsn;
    baseline.fenceUsn =
      useDurableJournalCheckpoint ? storedFenceUsn : capturedFenceUsn;
    if (
      baseline.fenceUsn < storedCheckpoint.nextUsn
      || baseline.fenceUsn > capturedFenceUsn)
    {
      markJournalFallback();
      continue;
    }
    if (useDurableJournalCheckpoint)
    {
      frozenJournalFenceVolumeKeys.insert(baselineVolumeKey);
    }
    if (storedCheckpoint.nextUsn == baseline.fenceUsn)
    {
      continue;
    }
    if (journalRecordsRemaining == 0)
    {
      // Capture every volume's fixed endpoint even when this envelope's record budget is used up.
      // The next take finishes the interval and must not pick a newer journal head.
      journalReconciliationMorePending = true;
      continue;
    }

    dedup::UsnReadOptions readOptions;
    readOptions.maxRecords = static_cast<std::uint64_t>(journalRecordsRemaining);
    readOptions.maxBatches = 64;
    readOptions.maxBytes = 8ULL * 1024ULL * 1024ULL;
    readOptions.targetNextUsn = baseline.fenceUsn;
    readOptions.cancellationToken =
      scanControl != nullptr ? scanControl->cancellationFlag() : nullptr;
    const qsizetype journalScopeIndex = baseline.schedulerScopeIndex;
    if (journalScopeIndex < 0)
    {
      markJournalFallback();
      continue;
    }
    auto materializedReplay = materializationWitness
      ? loadMaterializedJournalReplay(db, *materializationWitness, baseline,
          static_cast<int>(journalRecordsRemaining), &result.errorMessage)
      : std::optional<MaterializedJournalReplay>{};
    if (!result.errorMessage.isEmpty())
    {
      return result;
    }
    if (request.afterMaterializedJournalReplayForTesting)
    {
      request.afterMaterializedJournalReplayForTesting(
        materializedReplay.has_value(),
        materializedReplay.has_value() && materializedReplay->deferred);
    }
    if (cancellationRequested())
    {
      result.cancelled = true;
      return result;
    }
    if (materializedReplay && materializedReplay->deferred)
    {
      // Another validator already owns this queue row. Don't fall through to native journal
      // resolution, which could admit a second candidate for the same USN/path. This runs before
      // the local continuation fields are copied to the result, so return a named resumable wait.
      // Otherwise it looks like a finished scan, or loops at once over the same lease and cursor.
      journalReconciliationActive = true;
      journalReconciliationMorePending = true;
      result.journalReconciliationMorePending = true;
      result.terminationReason = dedup::ScanTerminationReason::PartialCoverageBlocked;
      result.phase = dedup::ScanPhase::JournalReconciliation;
      result.baselineCoverageComplete = false;
      result.changedFilesPending = 1;
      result.waitReason = dedup::ScanWaitReason::CandidateBackpressure;
      result.waitDetail = QStringLiteral(
        "Some changed files are still owned by an earlier validation. "
        "Progress is saved; resume after that work has settled.");
      if (scanControl != nullptr)
      {
        scanControl->markPartialCoverageBlocked();
      }
      return result;
    }
    const bool boundedNativeFallback =
      materializedReplay && materializedReplay->nativeFallback;
    if (boundedNativeFallback)
    {
      // This marker doesn't mean an empty page was applied. It stops the native reader at the first
      // later queued USN, so unresolved effects can't make a later owned event disappear when
      // events are coalesced.
      readOptions.targetNextUsn = materializedReplay->page.checkpoint.nextUsn;
    }
    // Hold the page's memory reservation while its records are resolved. The lease has no device
    // reader, so resolving file IDs on a single-reader volume doesn't deadlock.
    [[maybe_unused]] dedup::WorkScheduler::DescriptorLease retainedJournalPageMemory;
    UsnReadResult delta = materializedReplay && !boundedNativeFallback
      ? UsnReadResult{materializedReplay->page}
      : UsnReadResult{std::unexpected(dedup::UsnJournalError{})};
    if (!materializedReplay || boundedNativeFallback)
    {
      BoundedUsnResult scheduledDelta = executeScheduledUsn(
        workScheduler, operationHandleBudget, journalScopeIndex, boundedUsnOptions(),
        makeUsnReadRequest(
          dedup::nativePath(baseline.representativeScope), storedCheckpoint, readOptions));
      if (scheduledDelta.cancelled() || cancellationRequested())
      {
        result.cancelled = true;
        return result;
      }
      auto* scheduledDeltaValue = std::get_if<UsnReadResult>(&scheduledDelta.value);
      if (!scheduledDelta.completed() || scheduledDeltaValue == nullptr)
      {
        markJournalFallback();
        continue;
      }
      retainedJournalPageMemory = std::move(scheduledDelta.resultMemoryLease);
      delta = std::move(*scheduledDeltaValue);
    }
    if (!delta)
    {
      if (delta.error().code == dedup::UsnJournalErrorCode::Cancelled)
      {
        result.cancelled = true;
        return result;
      }
      markJournalFallback();
      continue;
    }
    qCInfo(dedup::diagnostics::scan).noquote()
      << QStringLiteral("journal_page_read session=%1 from=%2 to=%3 changes=%4 complete=%5")
           .arg(durableSession.sessionId)
           .arg(storedCheckpoint.nextUsn)
           .arg(delta->checkpoint.nextUsn)
           .arg(delta->changes.size())
           .arg(delta->complete ? 1 : 0);
    if (delta->changes.size() > readOptions.maxRecords)
    {
      result.errorMessage = QStringLiteral("The journal reader exceeded its bounded page admission.");
      return result;
    }
    journalRecordsRemaining -= static_cast<qsizetype>(delta->changes.size());
    if (
      delta->checkpoint.journalId != storedCheckpoint.journalId
      || delta->checkpoint.nextUsn <= storedCheckpoint.nextUsn
      || delta->checkpoint.nextUsn > baseline.fenceUsn
      || (delta->complete && !boundedNativeFallback
          && delta->checkpoint.nextUsn != baseline.fenceUsn))
    {
      markJournalFallback();
      continue;
    }
    if (delta->checkpoint.nextUsn < baseline.fenceUsn)
    {
      // Apply this page and save its lossless resume cursor. The session stays Partial and the next
      // take continues from there without falling back to a whole-root traversal.
      journalReconciliationMorePending = true;
    }
    else
    {
      // After the last page commits, a continuation without a read checks journal
      // identity/retention again and finishes the captured fence. It must not extend the fence to a
      // newer head seen during publication.
      journalReconciliationMorePending = true;
    }

    journalPageFromCursorByVolume.insert(baselineVolumeKey, storedCheckpoint.nextUsn);
    const JournalPageResolutionInputs resolutionInputs{
      .baseline = baseline,
      .authorizedVolumeKey = dedup::volumeSerialBytes(
        authorizedScopes.at(journalScopeIndex).identity().volumeSerial),
      .normalizedScopePrefixes = normalizedScopePrefixes,
      .normalizedExcludedScopePrefixes = normalizedExcludedScopePrefixes,
      .mediaMode = request.mediaMode,
      .workScheduler = workScheduler,
      .handleBudget = operationHandleBudget,
      .scanControl = scanControl,
      .authorizationSnapshot = authorizationSnapshot,
      .authorizationEpoch = request.context.dataEpoch,
      .nativeOptions = boundedUsnOptions(),
      .observeIdentityLookupSql = request.observeJournalIdentityLookupSqlForTesting,
    };
    JournalPageResolutionResult resolvedPage = materializedReplay && !boundedNativeFallback
      ? std::move(materializedReplay->resolved) : resolveJournalPage(db, *delta, resolutionInputs);
    if (resolvedPage.cancelled || cancellationRequested())
    {
      result.cancelled = true;
      return result;
    }
    if (!resolvedPage.errorMessage.isEmpty())
    {
      result.errorMessage = resolvedPage.errorMessage;
      return result;
    }
    const bool relevantOrAmbiguousChange = resolvedPage.relevantOrAmbiguousChange;
    for (ResolvedJournalChange& change : resolvedPage.changes)
    {
      resolvedJournalChanges.push_back(std::move(change));
    }
    if (relevantOrAmbiguousChange)
    {
      journalCursorEligibleVolumes.insert(baseline.durableVolumeKey);
      journalFastPathAvailable = false;
      journalDeltaAvailable = true;
      // A page read from a complete session is a journal delta. Send it through the atomic delta
      // publication so the session stays in journal reconciliation and the cursor moves past the
      // page. In the baseline pipeline it would reset the session to partial and be replayed from
      // the same checkpoint on every continuation.
      if (durableSession.coverage == dedup::DiscoveryCoverageState::Complete
          || useDurableJournalCheckpoint)
      {
        journalDeltaModeRequested = true;
        journalReconciliationActive = true;
      }
      baseline.state = delta->journal;
      // Keep the observed journal head in `state` and track the applied cursor separately. If
      // nextUsn became the page cursor, the saved final fence would look impossible on the next
      // continuation and force a full fallback traversal.
      baseline.cursorUsn = delta->checkpoint.nextUsn;
      if (operationResources != nullptr)
      {
        operationResources->nextJournalVolumeIndex = (journalIndex + 1) % journalBaselines.size();
      }
      // Other volumes can still close empty intervals or add records within the global page budget.
      // Stopping at the first relevant row would strand their captured fences if the first volume
      // falls back on the next take.
      continue;
    }

    journalCheckpointNeedsAdvance = true;
    journalCursorEligibleVolumes.insert(baseline.durableVolumeKey);
    baseline.state = delta->journal;
    baseline.cursorUsn = delta->checkpoint.nextUsn;
  }
}
if (!preparedRollingPass && journalDeltaModeRequested
    && durableSession.coverage == dedup::DiscoveryCoverageState::Complete
    && journalFallbackVolumeKeys.isEmpty())
{
  // The previous plan is a frozen snapshot. A later journal-only scan gets its own plan, empty at
  // first. Copying the full membership would pause the writer globally, and reopening the old plan
  // would change a total already confirmed. Keep the old cursor until the new session's delta
  // commit. Capture the J1 endpoints in the reservation transaction so a cancel before that commit
  // can't lose the interval.
  QHash<QByteArray, qint64> successorFences;
  for (const ScanJournalBaseline& baseline : std::as_const(journalBaselines))
  {
    successorFences.insert(baseline.durableVolumeKey, baseline.fenceUsn);
  }
  try
  {
    const auto transition = writeCoordinator
      ->submitCancellable(
        [sessionId = durableSession.sessionId,
         generation = durableSession.generation,
         configurationDigest = durableSession.configurationDigest,
         successorFences = std::move(successorFences)](QSqlDatabase& writeDatabase) {
          QString error;
          auto session = dedup::DurableScanState::sessionById(
            writeDatabase, sessionId, &error);
          if (session && (session->configurationDigest != configurationDigest
              || session->generation != generation
              || session->state != dedup::DiscoverySessionState::Complete
              || session->coverage != dedup::DiscoveryCoverageState::Complete))
          {
            error = QStringLiteral("The completed journal scan configuration changed before admission.");
            session.reset();
          }
          if (session)
          {
            session = dedup::DurableScanState::createJournalSuccessorSession(
              writeDatabase, sessionId, configurationDigest, &error, successorFences);
          }
          return std::pair{session, error};
        },
        scanStopToken,
        DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
      .get();
    if (!transition.first)
    {
      result.errorMessage = transition.second.isEmpty()
        ? QStringLiteral("The next journal scan plan could not be reserved.")
        : transition.second;
      return result;
    }
    if (transition.first->id != durableSession.sessionId)
    {
      const qint64 previousSessionId = durableSession.sessionId;
      durableSession.sessionId = transition.first->id;
      durableSession.generation = transition.first->generation;
      durableSession.state = transition.first->state;
      durableSession.coverage = transition.first->coverage;
      result.candidatePlanGeneration = durableSession.generation;
      result.kind = dedup::ScanKind::JournalDelta;
      result.phase = dedup::ScanPhase::JournalReconciliation;
      result.baselineCoverageComplete = false;
      result.processedBaseline = 0;
      result.processedBaselineKnown = true;
      if (operationResources != nullptr)
      {
        operationResources->durableSession = durableSession;
        operationResources->durableSessionCreatedInOperation = false;
        operationResources->processedBaseline = 0;
        operationResources->processedBaselineKnown = true;
        operationResources->processedBaselineGeneration = durableSession.generation;
        operationResources->durableProgressCache.reset();
        operationResources->durableProgressSessionId = durableSession.sessionId;
      }
      qCInfo(dedup::diagnostics::scan).noquote()
        << QStringLiteral("journal_plan_successor previous_session=%1 session=%2 generation=%3")
             .arg(previousSessionId).arg(durableSession.sessionId).arg(durableSession.generation);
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
}
if (!durableDiscoveryProducerOwner->finalizeSessionIdentity(
      durableSession.sessionId, request.context.dataEpoch))
{
  durableLeaseRecoveryRequested = true;
  result.errorMessage = QStringLiteral(
    "The durable discovery producer could not finalize its scan operation context.");
  return result;
}
if (operationResources != nullptr && operationResources->forwardedDiscovery)
{
  operationResources->forwardedDiscovery->bindContext(
    durableSession.sessionId, request.context.dataEpoch, durableSession.generation,
    durableSession.configurationDigest);
}
successfulFilePruner->bind(durableSession.sessionId, durableSession.generation);
// Install the native inputs only after recovery has picked the final session. Otherwise a rolling
// successor could keep provisional session state or get around the producer's identity check.
if (!durableDiscoveryProducerOwner->configureNativeInputs(
      DurableDiscoveryProducer::NativeInputs{
        .scanControl = scanControl,
        .cancellationToken = scanControl == nullptr ? request.context.cancellationToken : nullptr,
        .authorizationSnapshot = authorizationSnapshot,
        .scanScopes = scanScopes,
        .normalizedExcludedScopePrefixes = normalizedExcludedScopePrefixes,
        .mediaMode = request.mediaMode,
        .invalidateEntry = request.invalidateDurableEnumerationEntryForTesting,
        .observeBufferedEntries = request.observeDurableEnumerationBufferedEntriesForTesting,
        .observeNativeAdvance = request.observeDurableDiscoveryNativeAdvanceForTesting,
      }))
{
  durableLeaseRecoveryRequested = true;
  result.errorMessage = QStringLiteral(
    "The durable discovery producer could not bind immutable native inputs.");
  return result;
}
if (!preparedRollingPass && journalFastPathAvailable && durableJournalReconciliation)
{
  // Even with no changes, the captured fence has to be saved and the session moved from Partial to
  // Complete.
  journalCheckpointNeedsAdvance = true;
}
if (
  durableSession.coverage == dedup::DiscoveryCoverageState::Partial
  && durableSession.state != dedup::DiscoverySessionState::JournalReconciliation)
{
  // Selective configuration changes may have seeded a small frontier even when the journal has no
  // new records.
  journalFastPathAvailable = false;
}
if (
  !preparedRollingPass && journalFastPathAvailable
  && request.forceJournalCheckpointAdvanceForTesting
  && !journalBaselines.isEmpty())
{
  journalCheckpointNeedsAdvance = true;
}

if (!preparedRollingPass && journalFastPathAvailable)
{
  if (cancellationRequested())
  {
    result.cancelled = true;
    return result;
  }
  for (qsizetype scopeIndex = 0; scopeIndex < scanScopes.size(); ++scopeIndex)
  {
    if (request.beforeScopeLocatorRevalidationForTesting)
    {
      request.beforeScopeLocatorRevalidationForTesting(scopeIndex);
    }
    dedup::ScopeAuthorizationOptions revalidationOptions;
    revalidationOptions.stopToken = scanStopToken;
    revalidationOptions.cancellationToken =
      scanControl == nullptr ? request.context.cancellationToken : nullptr;
    const dedup::BoundedScopeRevalidationResult revalidation =
      revalidateScanScope(std::move(revalidationOptions), authorizationSnapshot, scopeIndex,
                          u"journal_included");
    lastScopeRevalidationCompletion = revalidation.completion;
    if (revalidation.cancelled() || cancellationRequested())
    {
      result.cancelled = true;
      return result;
    }
    if (!revalidation.matches())
    {
      // A stale include can't use or advance the all-scope checkpoint, but it must not hold back
      // healthy siblings. Fall through to the retained-handle traversal and quarantine it at the
      // content-open barrier.
      journalFastPathAvailable = false;
      journalCheckpointNeedsAdvance = false;
      break;
    }
  }
}

if (!preparedRollingPass && journalFastPathAvailable)
{
  // A new operation without changes can reuse a completed checkpoint, but the old membership there
  // isn't work of this scan. A resumed partial generation, or a last take without a read after this
  // operation did validation, still owns its whole plan.
  const bool reusesCompletedPlan =
    durableSession.coverage == dedup::DiscoveryCoverageState::Complete
    && !durableSession.created
    && (operationResources == nullptr
        || (!operationResources->durableSessionCreatedInOperation
            && operationResources->processedBeforeCurrentPass == 0));
  if (reusesCompletedPlan)
  {
    result.processedBaseline = 0;
    result.processedBaselineKnown = true;
    if (operationResources != nullptr)
    {
      operationResources->processedBaseline = 0;
      operationResources->processedBaselineKnown = true;
      operationResources->processedBaselineGeneration = durableSession.generation;
    }
  }
  // Journal-only takes return before the general progress callback is installed. Read the session's
  // existing prefix once so a resumed journal operation can still show an exact checked count. That
  // is one snapshot per operation and no COUNT per page.
  if (!reusesCompletedPlan
      && (operationResources == nullptr || !operationResources->processedBaselineKnown))
  {
    try
    {
      const auto baselineResponse =
        writeCoordinator
          ->submitCancellable(
            [sessionId = durableSession.sessionId,
             enabledExclusions = configuredAllExcludedScopes](QSqlDatabase& writeDatabase) {
              QString error;
              const dedup::DiscoveryProgress progress = dedup::DurableScanState::progress(
                writeDatabase, sessionId, &error, enabledExclusions);
              return std::pair{progress, error};
            },
            scanStopToken,
            DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
          .get();
      if (baselineResponse.second.isEmpty())
      {
        captureProcessedBaseline(baselineResponse.first);
      }
      else
      {
        qCWarning(dedup::diagnostics::scan).noquote()
          << QStringLiteral("durable_progress_baseline_failed session=%1 error=%2")
               .arg(durableSession.sessionId)
               .arg(baselineResponse.second);
      }
    }
    catch (const DbWriteCoordinator::Cancelled&)
    {
      result.cancelled = true;
      return result;
    }
    catch (const std::exception& error)
    {
      qCWarning(dedup::diagnostics::scan).noquote()
        << QStringLiteral("durable_progress_baseline_failed session=%1 error=%2")
             .arg(durableSession.sessionId)
             .arg(QString::fromUtf8(error.what()));
    }
  }
  enum class FastPathCommitOutcome : std::uint8_t
  {
    Committed,
    Cancelled,
    AuthorizationInvalid,
    DatabaseError,
  };
  struct FastPathCommitResult
  {
    FastPathCommitOutcome outcome = FastPathCommitOutcome::DatabaseError;
    QString errorMessage;
  };

  if (journalCheckpointNeedsAdvance)
  {
    try
    {
      const quint64 expectedEpoch = request.context.dataEpoch;
      const std::shared_ptr<const std::atomic_bool> commitCancellationToken =
        scanControl == nullptr ? request.context.cancellationToken : nullptr;
      const FastPathCommitResult checkpoint = writeCoordinator
                                                ->submitCancellable(
                                                  [checkpointBaselines = journalBaselines,
                                                   checkpointScopeSetKey = scopeSetKey,
                                                   durableSessionId = durableSession.sessionId,
                                                   journalReconciliationActive = this->journalReconciliationActive,
                                                   journalReconciliationMorePending = this->journalReconciliationMorePending,
                                                   scanControl = this->scanControl,
                                                   commitCancellationToken,
                                                   beforeCommit =
                                                     request
                                                       .beforeJournalFastPathCommitForTesting,
                                                   expectedEpoch,
                                                   checkpointGeneration = durableSession.generation,
                                                   checkpointConfigurationDigest =
                                                     durableSession.configurationDigest](
                                                     QSqlDatabase& writeDatabase) {
                                                    FastPathCommitResult committed;
                                                    if (!writeDatabase.transaction())
                                                    {
                                                      committed.errorMessage =
                                                        writeDatabase.lastError().text();
                                                      return committed;
                                                    }
                                                    const auto rollback =
                                                      [&](
                                                        const FastPathCommitOutcome outcome,
                                                        QString error = {}) {
                                                        writeDatabase.rollback();
                                                        committed.outcome = outcome;
                                                        committed.errorMessage = std::move(error);
                                                        return committed;
                                                      };
                                                    const auto cancellationOrEpochChanged =
                                                      [&]() noexcept {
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
                                                    if (beforeCommit)
                                                    {
                                                      beforeCommit();
                                                    }
                                                    if (cancellationOrEpochChanged())
                                                    {
                                                      return rollback(
                                                        FastPathCommitOutcome::Cancelled);
                                                    }
                                                    if (journalReconciliationActive)
                                                    {
                                                      QString stateError;
                                                      if (!dedup::DurableScanState::setSessionState(
                                                            writeDatabase,
                                                            durableSessionId,
                                                            dedup::DiscoverySessionState::
                                                              JournalReconciliation,
                                                            &stateError))
                                                      {
                                                        return rollback(
                                                          FastPathCommitOutcome::DatabaseError,
                                                          stateError);
                                                      }
                                                    }
                                                    QSqlQuery update(writeDatabase);
                                                    if (!update.prepare(QStringLiteral(
                                                          "UPDATE scan_volume_journals SET "
                                                          "volume_serial = ?, journal_id = ?, "
                                                          "next_usn = ?, updated_ms = ? WHERE "
                                                          "volume_key = ? AND scope_set_key = "
                                                          "?")))
                                                    {
                                                      return rollback(
                                                        FastPathCommitOutcome::DatabaseError,
                                                        update.lastError().text());
                                                    }
                                                    for (const ScanJournalBaseline& baseline :
                                                         checkpointBaselines)
                                                    {
                                                      if (cancellationOrEpochChanged())
                                                      {
                                                        return rollback(
                                                          FastPathCommitOutcome::Cancelled);
                                                      }
                                                      update.bindValue(
                                                        0,
                                                        dedup::unsignedIdentityValueToSqlInteger(
                                                          baseline.state.volumeSerial));
                                                      update.bindValue(
                                                        1,
                                                        dedup::volumeSerialBytes(
                                                          baseline.state.journalId));
                                                      // The observed head can be past this page.
                                                      // Only the applied cursor may be saved as a
                                                      // checkpoint.
                                                      update.bindValue(2, baseline.cursorUsn);
                                                      update.bindValue(
                                                        3, QDateTime::currentMSecsSinceEpoch());
                                                      update.bindValue(4, baseline.volumeKey);
                                                      update.bindValue(5, checkpointScopeSetKey);
                                                      if (!update.exec())
                                                      {
                                                        const QString error = update.lastError().text();
                                                        return rollback(
                                                          FastPathCommitOutcome::DatabaseError,
                                                          error);
                                                      }
                                                      if (update.numRowsAffected() != 1)
                                                      {
                                                        // A fresh baseline may have a saved
                                                        // materialization witness before any
                                                        // completed scan run created the
                                                        // scan_volume_journals row. Accept the
                                                        // missing row only in this
                                                        // journal-reconciliation case, and only
                                                        // after checking the witness and the
                                                        // matching volume row in this same
                                                        // transaction. Never INSERT a checkpoint
                                                        // row or invent a completed_run value.
                                                        if (!journalReconciliationActive)
                                                        {
                                                          return rollback(
                                                            FastPathCommitOutcome::DatabaseError,
                                                            QStringLiteral(
                                                              "Journal checkpoint row disappeared."));
                                                        }
                                                        QString witnessError;
                                                        const auto witness =
                                                          dedup::DurableScanState::
                                                            loadJournalMaterializationWitness(
                                                              writeDatabase,
                                                              durableSessionId,
                                                              baseline.durableVolumeKey,
                                                              &witnessError);
                                                        if (!witnessError.isEmpty() || !witness)
                                                        {
                                                          return rollback(
                                                            FastPathCommitOutcome::DatabaseError,
                                                            witnessError.isEmpty()
                                                              ? QStringLiteral(
                                                                  "Journal checkpoint row disappeared.")
                                                              : witnessError);
                                                        }
                                                        const QByteArray expectedVolumeSerial =
                                                          dedup::volumeSerialBytes(
                                                            baseline.state.volumeSerial);
                                                        const QByteArray expectedJournalId =
                                                          dedup::volumeSerialBytes(
                                                            baseline.state.journalId);
                                                        const bool witnessCompatible =
                                                          witness->generation == checkpointGeneration
                                                          && witness->authorizationEpoch == expectedEpoch
                                                          && witness->configurationDigest
                                                               == checkpointConfigurationDigest
                                                          && witness->volumeSerial
                                                               == expectedVolumeSerial
                                                          && witness->journalId == expectedJournalId
                                                          && witness->initialCursorUsn >= 0
                                                          && witness->allObligationsOwned
                                                          && witness->materializedCursorUsn
                                                               == witness->fixedFenceUsn
                                                          && witness->fixedFenceUsn >= baseline.cursorUsn
                                                          && witness->fixedFenceUsn <= baseline.state.nextUsn;
                                                        if (!witnessCompatible)
                                                        {
                                                          return rollback(
                                                            FastPathCommitOutcome::DatabaseError,
                                                            QStringLiteral(
                                                              "Journal checkpoint row disappeared."));
                                                        }
                                                        QSqlQuery durableVolume(writeDatabase);
                                                        if (!durableVolume.prepare(QStringLiteral(
                                                              "SELECT volume_serial,journal_id,cursor_usn "
                                                              "FROM scan_discovery_volumes WHERE "
                                                              "session_id=? AND volume_key=? AND "
                                                              "journal_supported=1 LIMIT 1")))
                                                        {
                                                          return rollback(
                                                            FastPathCommitOutcome::DatabaseError,
                                                            durableVolume.lastError().text());
                                                        }
                                                        durableVolume.bindValue(0, durableSessionId);
                                                        durableVolume.bindValue(1, baseline.durableVolumeKey);
                                                        if (!durableVolume.exec() || !durableVolume.next())
                                                        {
                                                          return rollback(
                                                            FastPathCommitOutcome::DatabaseError,
                                                            durableVolume.lastError().text().isEmpty()
                                                              ? QStringLiteral(
                                                                  "The durable journal checkpoint could not be advanced.")
                                                              : durableVolume.lastError().text());
                                                        }
                                                        std::uint64_t durableSerial = 0;
                                                        std::uint64_t durableJournal = 0;
                                                        if (!dedup::volumeSerialFromBytes(
                                                              durableVolume.value(0).toByteArray(),
                                                              &durableSerial)
                                                            || !dedup::volumeSerialFromBytes(
                                                              durableVolume.value(1).toByteArray(),
                                                              &durableJournal)
                                                            || durableSerial != baseline.state.volumeSerial
                                                            || durableJournal != baseline.state.journalId
                                                            || durableVolume.value(2).toLongLong()
                                                                 > baseline.cursorUsn)
                                                        {
                                                          return rollback(
                                                            FastPathCommitOutcome::DatabaseError,
                                                            QStringLiteral(
                                                              "The durable journal checkpoint could not be advanced."));
                                                        }
                                                      }
                                                      update.finish();
                                                      // Move the per-volume cursor together with
                                                      // the volume-journal checkpoint even while
                                                      // the session is Complete. An irrelevant page
                                                      // still counts as applied. If a later page is
                                                      // cancelled, this one must not be replayed.
                                                      const QByteArray durableVolumeKey =
                                                        baseline.durableVolumeKey;
                                                      // A checkpoint without changes goes through
                                                      // the same tombstone fence as a normal
                                                      // journal page. It catches a queued delete
                                                      // that wasn't in the page just read before
                                                      // the cursor can pass it.
                                                      QSqlQuery pendingTombstone(writeDatabase);
                                                      pendingTombstone.prepare(QStringLiteral(
                                                        "SELECT EXISTS(SELECT 1 FROM "
                                                        "scan_change_queue WHERE session_id = ? "
                                                        "AND volume_key = ? AND state = 0 "
                                                        "AND usn < ?)"));
                                                      pendingTombstone.bindValue(0, durableSessionId);
                                                      pendingTombstone.bindValue(1, durableVolumeKey);
                                                      pendingTombstone.bindValue(2, baseline.cursorUsn);
                                                      if (
                                                        !pendingTombstone.exec()
                                                        || !pendingTombstone.next())
                                                      {
                                                        return rollback(
                                                          FastPathCommitOutcome::DatabaseError,
                                                          pendingTombstone.lastError().text().isEmpty()
                                                            ? QStringLiteral(
                                                                "The journal checkpoint tombstone assertion failed.")
                                                            : pendingTombstone.lastError().text());
                                                      }
                                                      if (pendingTombstone.value(0).toBool())
                                                      {
                                                        return rollback(
                                                          FastPathCommitOutcome::DatabaseError,
                                                          QStringLiteral(
                                                            "The journal checkpoint cannot pass a pending tombstone."));
                                                      }
                                                      QSqlQuery durableFence(writeDatabase);
                                                      durableFence.prepare(QStringLiteral(
                                                        "UPDATE scan_discovery_volumes SET "
                                                        "fence_usn = MAX(fence_usn, ?), "
                                                        "cursor_usn = ?, state = CASE "
                                                        "WHEN MAX(fence_usn, ?) > ? THEN 2 ELSE 3 END "
                                                        "WHERE session_id = ? AND volume_key = ? "
                                                        "AND journal_supported = 1 "
                                                        "AND cursor_usn <= ?"));
                                                      durableFence.bindValue(
                                                        0, baseline.fenceUsn);
                                                      durableFence.bindValue(
                                                        1, baseline.cursorUsn);
                                                      durableFence.bindValue(
                                                        2, baseline.fenceUsn);
                                                      durableFence.bindValue(
                                                        3, baseline.cursorUsn);
                                                      durableFence.bindValue(
                                                        4, durableSessionId);
                                                      durableFence.bindValue(
                                                        5, durableVolumeKey);
                                                      durableFence.bindValue(
                                                        6, baseline.cursorUsn);
                                                      if (
                                                        !durableFence.exec()
                                                        || durableFence.numRowsAffected() != 1)
                                                      {
                                                        return rollback(
                                                          FastPathCommitOutcome::DatabaseError,
                                                          durableFence.lastError().text().isEmpty()
                                                            ? QStringLiteral(
                                                                "The durable journal checkpoint "
                                                                "could not be advanced.")
                                                            : durableFence.lastError().text());
                                                      }
                                                    }
                                                    if (cancellationOrEpochChanged())
                                                    {
                                                      return rollback(
                                                        FastPathCommitOutcome::Cancelled);
                                                    }
                                                    if (
                                                      scanControl != nullptr
                                                      && !journalReconciliationMorePending
                                                      && !scanControl->commitOwned()
                                                      && !scanControl->tryOwnCommit())
                                                    {
                                                      return rollback(
                                                        FastPathCommitOutcome::Cancelled);
                                                    }
                                                    if (cancellationOrEpochChanged())
                                                    {
                                                      return rollback(
                                                        FastPathCommitOutcome::Cancelled);
                                                    }
                                                    if (
                                                      journalReconciliationActive
                                                      && !journalReconciliationMorePending)
                                                    {
                                                      QString completionError;
                                                      if (!dedup::DurableScanState::completeSession(
                                                            writeDatabase,
                                                            durableSessionId,
                                                            &completionError,
                                                            false))
                                                      {
                                                        return rollback(
                                                          FastPathCommitOutcome::DatabaseError,
                                                          completionError);
                                                      }
                                                    }
                                                    if (!writeDatabase.commit())
                                                    {
                                                      return rollback(
                                                        FastPathCommitOutcome::DatabaseError,
                                                        writeDatabase.lastError().text());
                                                    }
                                                    committed.outcome =
                                                      FastPathCommitOutcome::Committed;
                                                    return committed;
                                                  },
                                                  scanStopToken,
                                                  DbWriteCoordinator::RunningCancellationPolicy::
                                                    WaitForCompletion)
                                                .get();
      if (checkpoint.outcome != FastPathCommitOutcome::Committed)
      {
        result.cancelled = checkpoint.outcome == FastPathCommitOutcome::Cancelled;
        result.errorMessage = checkpoint.errorMessage;
        return result;
      }
      for (const ScanJournalBaseline& baseline : std::as_const(journalBaselines))
      {
        try
        {
          const auto pruned =
            writeCoordinator
              ->submit([sessionId = durableSession.sessionId,
                        volumeKey = baseline.durableVolumeKey,
                        cursorUsn = baseline.cursorUsn](QSqlDatabase& writeDatabase) {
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
              << QStringLiteral("Journal queue pruning deferred after checkpoint for volume %1.")
                   .arg(QString::fromLatin1(baseline.durableVolumeKey.toHex()));
          }
        }
        catch (const std::exception& error)
        {
          qCWarning(dedup::diagnostics::scan).noquote()
            << QStringLiteral("Journal queue pruning failed after checkpoint: %1")
                 .arg(QString::fromUtf8(error.what()));
        }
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
  }
  else if (
    cancellationRequested()
    || (scanControl != nullptr && !scanControl->commitOwned() && !scanControl->tryOwnCommit()))
  {
    result.cancelled = true;
    return result;
  }
  // The fast path has no eligibility spool, and its change list isn't this generation's candidate
  // ledger (it is normally empty for an irrelevant page). Read the plan after the checkpoint, also
  // for intermediate pages, so an empty last page can't erase earlier membership or make an open
  // plan look exact.
  std::optional<dedup::DiscoveryProgress> journalPlan;
  try
  {
    if (cancellationRequested() || !authorizationEpochMatches())
    {
      result.cancelled = true;
      return result;
    }
    const dedup::DiscoveryCandidatePlanIdentity planIdentity{
      .generation = durableSession.generation,
      .authorizationEpoch = request.context.dataEpoch,
      .configurationDigest = durableSession.configurationDigest,
    };
    const auto response = writeCoordinator
      ->submitCancellable(
        [sessionId = durableSession.sessionId,
         planIdentity,
         beforeClose = request.beforeCandidatePlanClosureForTesting](QSqlDatabase& writeDatabase) {
          if (beforeClose)
          {
            beforeClose();
          }
          QString error;
          auto plan = dedup::DurableScanState::closeCandidatePlanIfDiscoverySettled(
            writeDatabase, sessionId, &error, false, &planIdentity);
          return std::pair{std::move(plan), std::move(error)};
        }, scanStopToken,
        DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
      .get();
    if (cancellationRequested() || !authorizationEpochMatches())
    {
      result.cancelled = true;
      return result;
    }
    if (!response.first || !response.second.isEmpty())
    {
      result.errorMessage = response.second.isEmpty()
        ? QStringLiteral("The journal scan plan could not be confirmed.") : response.second;
      return result;
    }
    if (response.first->candidatePlanIdentityStale)
    {
      // This request no longer owns the plan. Don't publish an empty session-wide count or continue
      // journal work in a stale generation.
      result.cancelled = true;
      return result;
    }
    journalPlan = response.first;
    result.candidatePlanCountSessionWide = !reusesCompletedPlan;
    result.discoveredCandidates = reusesCompletedPlan
      ? 0 : qMax<qint64>(0, journalPlan->discoveredCandidates);
    result.plannedTotal = result.discoveredCandidates;
    if (!journalReconciliationMorePending
        && (!journalPlan->candidateCountValid || !journalPlan->discoveredCandidatesExact))
    {
      result.baselineCoverageComplete = false;
      result.plannedTotalFinal = false;
      result.errorMessage = QStringLiteral(
        "The journal scan plan still has unconfirmed discovery work. Scan again to resume.");
      return result;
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
  if (journalReconciliationActive && !journalReconciliationMorePending)
  {
    result.phase = dedup::ScanPhase::Idle;
    result.baselineCoverageComplete = true;
    result.committedResultsAvailable = true;
  }
  result.changedFilesProcessed = static_cast<qint64>(resolvedJournalChanges.size());
  // A page read from a Complete session still needs a continuation while its cursor is short of the
  // captured fence. `journalReconciliationActive` only controls the saved session state and must
  // not hide this signal for an irrelevant intermediate page.
  result.journalReconciliationMorePending = journalReconciliationMorePending;
  if (result.journalReconciliationMorePending)
  {
    result.journalContinuationToken = journalContinuationToken(journalBaselines);
  }
  result.plannedTotalFinal = journalPlan->candidateCountValid
                             && journalPlan->discoveredCandidatesExact
                             && !result.cancelled && result.errorMessage.isEmpty()
                             && !result.journalReconciliationMorePending;
  normalizeScanPlanTelemetry(
    planProcessedWithBaseline(
      result.processed, result.processedBaseline, result.processedBaselineKnown),
    result.discoveredCandidates,
    result.plannedTotal,
    result.remainingKnown,
    result.plannedTotalFinal,
    result.candidatePlanCountSessionWide, result.uniqueChecked);
  if (progressCallback)
  {
    ScanProgress progress;
    progress.processed = result.processed;
    progress.total = result.total;
    progress.processedBaseline = result.processedBaseline;
    progress.processedBaselineKnown = result.processedBaselineKnown;
    progress.discoveredCandidates = result.discoveredCandidates;
    progress.plannedTotal = result.plannedTotal;
    progress.plannedTotalFinal = result.plannedTotalFinal;
    progress.candidatePlanGeneration = result.candidatePlanGeneration;
    progress.candidatePlanCountSessionWide = result.candidatePlanCountSessionWide;
    progress.rollingCommitMetricsAuthoritative = !preparedRollingPass;
    if (operationResources != nullptr)
    {
      progress.rollingCommitMetricsValid = operationResources->rollingCommitMetricsValid;
      progress.rollingLastCompletedHeadSlotSequence =
        operationResources->rollingLastCompletedHeadSlotSequence;
      progress.rollingCommitDurationMs = operationResources->rollingCommitDurationMs;
      progress.rollingCommitOverlapMs = operationResources->rollingCommitOverlapMs;
    }
    progress.remainingKnown = result.remainingKnown;
    progress.stage =
      result.journalReconciliationMorePending
        ? QStringLiteral("Journal page checkpointed. Verifying the final fence...")
        : QStringLiteral("Completed.");
    progressCallback(progress);
  }
  qCInfo(dedup::diagnostics::scan).noquote()
    << QStringLiteral("journal_fast_result session=%1 resolved=%2 more=%3")
         .arg(durableSession.sessionId)
         .arg(resolvedJournalChanges.size())
         .arg(result.journalReconciliationMorePending ? 1 : 0);
  return result;
}
  baselineStartedWithinThisOperation =
    operationResources != nullptr && operationResources->durableSessionOpened
    && operationResources->durableSessionCreatedInOperation;
  fallbackConsistencyStateEstablished = false;
  fallbackTraversalRequired =
    !preparedRollingPass && durableSession.coverage == dedup::DiscoveryCoverageState::Complete;
// Stale rows are the ones older than this operation's first run, so one operation has to walk the
// whole pass. Recovery restarts an interrupted pass only on volumes without a journal. A volume
// that had one when the session was created is restarted here.
const bool firstTakeOfOperation =
  operationResources != nullptr && operationResources->firstRunIdInOperation <= 0;
if (firstTakeOfOperation && !preparedRollingPass && !fallbackTraversalRequired)
{
  QSqlQuery interruptedPass(db);
  interruptedPass.prepare(QStringLiteral(
    "SELECT volume_key FROM scan_discovery_volumes "
    "WHERE session_id = ? AND journal_supported = 1 AND state = 1"));
  interruptedPass.bindValue(0, durableSession.sessionId);
  const bool queried = interruptedPass.exec();
  while (queried && interruptedPass.next())
  {
    fallbackTraversalRequired =
      fallbackTraversalRequired
      || journalFallbackVolumeKeys.contains(interruptedPass.value(0).toByteArray());
  }
  if (interruptedPass.lastError().isValid())
  {
    result.errorMessage = interruptedPass.lastError().text();
    return result;
  }
}
if (
  !preparedRollingPass && !fallbackTraversalRequired && !durableSession.created
  && !baselineStartedWithinThisOperation && !journalFallbackVolumeKeys.isEmpty())
{
  // A partial session with a drained frontier is done resuming and now needs its consistency
  // traversal. Seed it here, or the take returns empty and the user has to start the scan again.
  QSqlQuery activeFallbackFrontier(db);
  if (!activeFallbackFrontier.prepare(QStringLiteral(
        "SELECT 1 "
        "FROM scan_discovery_dirs AS dirs "
        "JOIN scan_discovery_scopes AS scopes "
        "ON scopes.session_id = dirs.session_id "
        "AND scopes.ordinal = dirs.scope_ordinal "
        "WHERE dirs.session_id = ? AND scopes.scope_kind = 0 "
        "AND scopes.enabled = 1 AND scopes.volume_key = ? "
        "AND (dirs.state IN (0, 1, 2) OR dirs.error <> '') LIMIT 1")))
  {
    result.errorMessage = activeFallbackFrontier.lastError().text();
    return result;
  }
  bool affectedFrontierActive = false;
  bool allFallbackVolumesHaveConsistencyState = true;
  QSqlQuery fallbackVolumeState(db);
  if (!fallbackVolumeState.prepare(QStringLiteral(
        "SELECT state FROM scan_discovery_volumes "
        "WHERE session_id = ? AND volume_key = ?")))
  {
    result.errorMessage = fallbackVolumeState.lastError().text();
    return result;
  }
  for (const QByteArray& volumeKey : std::as_const(journalFallbackVolumeKeys))
  {
    activeFallbackFrontier.bindValue(0, durableSession.sessionId);
    activeFallbackFrontier.bindValue(1, volumeKey);
    if (!activeFallbackFrontier.exec())
    {
      result.errorMessage = activeFallbackFrontier.lastError().text();
      activeFallbackFrontier.finish();
      return result;
    }
    affectedFrontierActive = activeFallbackFrontier.next();
    activeFallbackFrontier.finish();
    if (affectedFrontierActive)
    {
      break;
    }
    fallbackVolumeState.bindValue(0, durableSession.sessionId);
    fallbackVolumeState.bindValue(1, volumeKey);
    if (!fallbackVolumeState.exec() || !fallbackVolumeState.next())
    {
      result.errorMessage = fallbackVolumeState.lastError().text().isEmpty()
                              ? QStringLiteral(
                                  "A fallback volume lost its durable consistency state.")
                              : fallbackVolumeState.lastError().text();
      fallbackVolumeState.finish();
      return result;
    }
    const int volumeState = fallbackVolumeState.value(0).toInt();
    // State 3 left by an earlier operation says nothing about files changed since then.
    const bool finishedEarlier =
      volumeState == 3 && firstTakeOfOperation && !durableJournalReconciliation;
    allFallbackVolumesHaveConsistencyState =
      allFallbackVolumesHaveConsistencyState && !finishedEarlier
      && (volumeState == 1 || volumeState == 3);
    fallbackVolumeState.finish();
  }
  // The previous foreground pass can mark a drained consistency volume complete while its Prepared
  // tail is still being promoted. The empty directory frontier seen here must not make the final
  // fence seed the same root again.
  fallbackConsistencyStateEstablished = allFallbackVolumesHaveConsistencyState;
  fallbackTraversalRequired =
    !affectedFrontierActive && !allFallbackVolumesHaveConsistencyState;
}

if (fallbackTraversalRequired && !journalFallbackVolumeKeys.isEmpty())
{
  QVector<dedup::JournalFallbackScopeCandidate> fallbackScopeCandidates;
  fallbackScopeCandidates.reserve(durableSeed.scopes.size());
  for (const dedup::DiscoveryScopeSeed& scope : std::as_const(durableSeed.scopes))
  {
    fallbackScopeCandidates.push_back(dedup::JournalFallbackScopeCandidate{
      .volumeKey = scope.volumeKey,
      .scopeOrdinal = scope.ordinal,
      .includedAndEnabled = scope.scopeKind == 0 && scope.enabled,
    });
  }
  const QSet<int> affectedFallbackScopeOrdinals =
    dedup::affectedJournalFallbackScopes(
      fallbackScopeCandidates, journalFallbackVolumeKeys);
  try
  {
    const QString fallbackError =
      writeCoordinator
        ->submitCancellable(
          [sessionId = durableSession.sessionId,
           scopeSeeds = durableSeed.scopes,
           generation = durableSession.generation + 1,
           affectedScopeOrdinals =
             affectedFallbackScopeOrdinals](QSqlDatabase& writeDatabase) {
            for (const dedup::DiscoveryScopeSeed& scope : scopeSeeds)
            {
              if (
                scope.scopeKind != 0 || !scope.enabled
                || !affectedScopeOrdinals.contains(scope.ordinal))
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
            return QString{};
          },
          scanStopToken,
          DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
        .get();
    if (!fallbackError.isEmpty())
    {
      result.errorMessage = fallbackError;
      return result;
    }
    // restartScope() has installed a new membership generation. Update the descriptor before this
    // take emits more progress, or the rest of the pass is labelled with the old plan and the
    // controller may treat it as stale.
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
    if (!journalDeltaAvailable)
    {
      durableSession.coverage = dedup::DiscoveryCoverageState::Partial;
    }
    durableSession.state = dedup::DiscoverySessionState::FallbackTraversal;
    result.kind = dedup::ScanKind::FallbackTraversal;
    result.phase = dedup::ScanPhase::FallbackTraversal;
    result.baselineCoverageComplete = false;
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
}
  return std::nullopt;
}

std::optional<ScanResult> PipelineSlotRunner::initializePipelineWorkersAndJournalIntake()
{
  const std::vector<dedup::AuthorizedScope>& authorizedScopes =
    authorizationSnapshot->authorizedScopes();
const int idealCoreCount = qMax(1, QThread::idealThreadCount());
int cpuHashWorkerLimit = 0;
if (idealCoreCount <= 4)
{
  cpuHashWorkerLimit = qMax(1, idealCoreCount - 1);
}
else if (idealCoreCount <= 8)
{
  cpuHashWorkerLimit = qMax(2, idealCoreCount - 1);
}
else
{
  const int maxUsableWorkers = qMax(1, idealCoreCount - 1);
  const int aggressiveTarget = (idealCoreCount / 2) + 4;
  cpuHashWorkerLimit = qMin(maxUsableWorkers, aggressiveTarget);
}
cpuHashWorkerLimit = qMin(cpuHashWorkerLimit, 16);
const int computedHashWorkerCount =
  qMax(1, qMin(cpuHashWorkerLimit, aggregateVolumeReaderCapacity));
// Validation and hashing can overlap, so keep two scheduler descriptors per in-flight slot plus two
// for replay. Even a tiny test scheduler then makes progress without a submit/replay cycle.
// Production has at least 512.
const int schedulerHashSlotLimit = qMax<int>(
  1,
  static_cast<int>(qMin<std::size_t>(
    static_cast<std::size_t>(std::numeric_limits<int>::max()),
    (schedulerDescriptorLimit - 2) / 2)));
const int requestedHashWorkerCount = request.hashWorkerCountOverrideForTesting > 0
                                       ? qBound(1, request.hashWorkerCountOverrideForTesting, 16)
                                       : computedHashWorkerCount;
const int hashWorkerCount = qMin(requestedHashWorkerCount, schedulerHashSlotLimit);
const int requestedMaxInFlightHashTasks =
  request.maxInFlightHashTasksOverrideForTesting > 0
    ? qBound(hashWorkerCount, request.maxInFlightHashTasksOverrideForTesting, 64)
    : qBound(hashWorkerCount, hashWorkerCount * 4, 64);
  maxInFlightHashTasks = qMin(requestedMaxInFlightHashTasks, schedulerHashSlotLimit);
const int requestedMetadataWorkerCount =
  request.hashWorkerCountOverrideForTesting > 0
    ? qBound(1, request.hashWorkerCountOverrideForTesting, 16)
    : cpuHashWorkerLimit;
const int requestedMaxInFlightCandidateValidations =
  request.maxInFlightHashTasksOverrideForTesting > 0
    ? qBound(
        requestedMetadataWorkerCount,
        request.maxInFlightHashTasksOverrideForTesting,
        64)
    : qBound(
        requestedMetadataWorkerCount, requestedMetadataWorkerCount * 4, 64);
  maxInFlightCandidateValidations =
    qMin(requestedMaxInFlightCandidateValidations, schedulerHashSlotLimit);
  maxInFlightPipelineTasks =
    maxInFlightHashTasks > std::numeric_limits<int>::max() - maxInFlightCandidateValidations
      ? std::numeric_limits<int>::max()
      : maxInFlightHashTasks + maxInFlightCandidateValidations;
if (scanControl != nullptr)
{
  // ScanControl fires its stop token on the caller's thread. Cancel the scheduler group there too,
  // as well as waking this slot's loops: a slot blocked in a synchronous native read, or waiting
  // for the other rolling slot, can't reach beginCancellationMode() itself. Group cancellation
  // drops queued work and issues CancelSynchronousIo to active workers without touching another
  // operation's group.
  const std::shared_ptr<dedup::WorkScheduler> schedulerForStopCallback = workScheduler;
  schedulerStopForwarder =
    std::make_unique<SchedulerStopCallback>(
      scanControl->stopToken(),
      [schedulerForStopCallback, schedulerTaskGroupId = this->schedulerTaskGroupId, &schedulerStopSource = this->schedulerStopSource]() {
        static_cast<void>(schedulerStopSource.request_stop());
        schedulerForStopCallback->cancelPending(schedulerTaskGroupId);
      });
}
if (
  operationResources != nullptr && operationResources->deferRollingTailCommit
  && operationResources->rollingCommitGate)
{
  // A Prepared slot can be stopped before its validation gate, while its first replay scratch
  // reservation waits for descriptors held by Head. Connect the slot's readiness stop source to
  // that wait, so the watchdog doesn't depend on a saturated scheduler freeing a slot.
  const std::shared_ptr<dedup::WorkScheduler> schedulerForPreparedStop = workScheduler;
  const dedup::WorkScheduler::TaskGroupId preparedTaskGroupId = schedulerTaskGroupId;
  const std::shared_ptr<RollingSlotCommitGate> preparedGate =
    operationResources->rollingCommitGate;
  preparedSchedulerStopForwarder = std::make_unique<SchedulerStopCallback>(
    preparedGate->preparedStopSource.get_token(),
    std::function<void()>{[
      schedulerForPreparedStop, preparedTaskGroupId, &schedulerStopSource = this->schedulerStopSource]() {
      static_cast<void>(schedulerStopSource.request_stop());
      schedulerForPreparedStop->cancelPending(preparedTaskGroupId);
    }});
}
  inFlightHashTasks.reserve(maxInFlightHashTasks);
  inFlightCandidateValidations.reserve(maxInFlightCandidateValidations);
  pendingHashCapacity = qMax<qsizetype>(1, maxInFlightCandidateValidations);
  progressiveCommitTimer.start();
  durableBatchCandidates.reserve(static_cast<qsizetype>(dedup::kMaximumPendingDiscoveryFiles));
journalDeltaMode =
  (durableSession.coverage == dedup::DiscoveryCoverageState::Complete
   || journalReconciliationActive)
  && (journalDeltaAvailable || journalDeltaModeRequested);
  localizedJournalFallback = !localizedJournalFallbackVolumeKeys.isEmpty();
  preparedProgressRefreshForTestingPending =
    preparedRollingPass && request.refreshPreparedDurableProgressForTesting.has_value();
if (preparedProgressRefreshForTestingPending && !durableProgress(true))
{
  if (!result.cancelled)
  {
    result.errorMessage = QStringLiteral("The test Prepared progress refresh failed.");
  }
  return result;
}
if (journalDeltaMode)
{
  if (journalReconciliationActive)
  {
    QHash<QByteArray, qint64> reconciliationFences;
    for (const ScanJournalBaseline& baseline : std::as_const(journalBaselines))
    {
      const QByteArray volumeKey = baseline.durableVolumeKey;
      if (journalCursorEligibleVolumes.contains(volumeKey))
      {
        reconciliationFences.insert(volumeKey, baseline.fenceUsn);
      }
    }
    try
    {
      const QString fenceError =
        writeCoordinator
          ->submitCancellable(
            [sessionId = durableSession.sessionId,
             reconciliationFences](QSqlDatabase& writeDatabase) {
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
              for (
                auto cursor = reconciliationFences.cbegin();
                cursor != reconciliationFences.cend();
                ++cursor)
              {
                fence.bindValue(0, cursor.value());
                fence.bindValue(1, sessionId);
                fence.bindValue(2, cursor.key());
                fence.bindValue(3, cursor.value());
                if (!fence.exec() || fence.numRowsAffected() != 1)
                {
                  return fence.lastError().text().isEmpty()
                           ? QStringLiteral("The baseline journal fence could not be extended.")
                           : fence.lastError().text();
                }
                fence.finish();
              }
              return QString{};
            },
            scanStopToken,
            DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
          .get();
      if (!fenceError.isEmpty())
      {
        result.errorMessage = fenceError;
        return result;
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
  }

  QVector<dedup::DiscoveryChange> queuedChanges;
  queuedChanges.reserve(resolvedJournalChanges.size());
  for (const ResolvedJournalChange& resolved : std::as_const(resolvedJournalChanges))
  {
    queuedChanges.push_back(dedup::DiscoveryChange{
      .volumeKey = resolved.volumeKey,
      .usn = resolved.change.usn,
      .reasonMask = resolved.change.nativeReasons,
      .fileId = dedup::fileIdBytes(resolved.change.key.fileId),
      .parentFileId = dedup::fileIdBytes(resolved.change.parentKey.fileId),
      .oldPathKey = (!resolved.renameFromPath.isEmpty() ? resolved.renameFromPath
                                                        : resolved.indexedPath)
                      .isEmpty()
                      ? QByteArray{}
                      : dedup::binaryPathKeyForDatabase(QStringView(
                          !resolved.renameFromPath.isEmpty() ? resolved.renameFromPath
                                                             : resolved.indexedPath))
                          .value_or(QByteArray{}),
      .newPathKey = resolved.resolvedPath.isEmpty()
                      ? QByteArray{}
                      : dedup::binaryPathKeyForDatabase(QStringView(resolved.resolvedPath))
                          .value_or(QByteArray{}),
      .changeKind = resolved.directoryChange
                      ? 4
                      : (resolved.currentMediaFile ? 1 : (resolved.indexedInScope ? 3 : 0)),
    });
  }
  try
  {
    const QString enqueueError =
      writeCoordinator
        ->submitCancellable(
          [sessionId = durableSession.sessionId,
           queuedChanges,
           databasePath = request.databasePath](QSqlDatabase& writeDatabase) {
            QString error;
            if (!dedup::DurableScanState::maintainStorageReserve(
                  databasePath,
                  qMax<qint64>(
                    64LL * 1024LL, static_cast<qint64>(queuedChanges.size()) * 2048LL),
                  nullptr,
                  &error))
            {
              return error;
            }
            if (!dedup::DurableScanState::enqueueJournalChanges(
                  writeDatabase, sessionId, queuedChanges, &error))
            {
              return error;
            }
            return QString{};
          },
          scanStopToken,
          DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
        .get();
    if (!enqueueError.isEmpty())
    {
      result.errorMessage = enqueueError;
      return result;
    }
  }
  catch (const DbWriteCoordinator::Cancelled&)
  {
    result.cancelled = true;
    return result;
  }

  struct ProvenSubtreeFallback
  {
    int scopeIndex = -1;
    QString relativePath;
    QByteArray relativePathKey;
    QByteArray directoryFileId;
    QByteArray volumeKey;
  };
  QVector<ProvenSubtreeFallback> provenSubtreeFallbacks;
  QStringList staleSubtreePaths;
  QSet<int> fallbackScopeIndices;
  QSet<int> fileTombstoneFallbackScopeIndices;
  for (const ResolvedJournalChange& resolved : std::as_const(resolvedJournalChanges))
  {
    const auto pathUnderExclusion = [&](const QString& path, const bool directory) {
      return directory
               ? directoryUnderAnyScope(path, normalizedExcludedScopePrefixes)
               : pathUnderAnyScope(path, normalizedExcludedScopePrefixes);
    };
    const auto appendDeletePathIfScoped = [&](const QString& path, const bool directory) {
      if (
        !path.isEmpty() && pathUnderAnyScope(path, normalizedScopePrefixes)
        && !pathUnderExclusion(path, directory))
      {
        journalDeltaDeletePaths.push_back(path);
        const auto oldPathKey = dedup::binaryPathKeyForDatabase(QStringView(path));
        const auto currentPathKey =
          dedup::binaryPathKeyForDatabase(QStringView(resolved.resolvedPath));
        const bool retiresFileLocator = !directory
          && (dedup::hasUsnChangeKind(resolved.change.kinds, dedup::UsnChangeKind::Delete)
              || dedup::hasUsnChangeKind(
                   resolved.change.kinds, dedup::UsnChangeKind::HardLinkChange)
              || dedup::hasUsnChangeKind(
                   resolved.change.kinds, dedup::UsnChangeKind::ReparsePointChange)
              || !resolved.renameFromPath.isEmpty()
              || (oldPathKey && currentPathKey && *oldPathKey != *currentPathKey));
        if (retiresFileLocator)
        {
          for (int index = 0; index < scanScopes.size(); ++index)
          {
            if (dedup::pathContains(scanScopes.at(index), path))
            {
              fileTombstoneFallbackScopeIndices.insert(index);
              break;
            }
          }
        }
      }
    };

    // Prefer the journal's rename-from locator. Looking up by identity can return nothing (pruned
    // cache row) or several hard-link aliases, and deleting the first match would be unsafe. If the
    // old locator can't be rebuilt, the resolved parent/name of a delete event is the only exact
    // tombstone. Other cached aliases are left alone and checked again by the next normal scan.
    if (!resolved.renameFromPath.isEmpty())
    {
      appendDeletePathIfScoped(resolved.renameFromPath, resolved.directoryChange);
    }
    else if (
      dedup::hasUsnChangeKind(resolved.change.kinds, dedup::UsnChangeKind::Delete)
      && !resolved.resolvedPath.isEmpty())
    {
      appendDeletePathIfScoped(resolved.resolvedPath, resolved.directoryChange);
    }
    else if (resolved.indexedInScope && !resolved.indexedPath.isEmpty())
    {
      // For delete/modify records without a rename-from record. Only this one locator, never every
      // hard-link alias with the same identity.
      appendDeletePathIfScoped(resolved.indexedPath, resolved.directoryChange);
    }
    const bool hardLinkChange =
      dedup::hasUsnChangeKind(resolved.change.kinds, dedup::UsnChangeKind::HardLinkChange);
    const bool reparsePointChange =
      dedup::hasUsnChangeKind(resolved.change.kinds, dedup::UsnChangeKind::ReparsePointChange);
    const auto addFallbackScopesForPath = [&](const QString& path) {
      if (path.isEmpty() || !pathUnderAnyScope(path, normalizedScopePrefixes)
          || pathUnderExclusion(path, false))
      {
        return;
      }
      for (int index = 0; index < scanScopes.size(); ++index)
      {
        if (dedup::pathContains(scanScopes.at(index), path))
        {
          fallbackScopeIndices.insert(index);
          break;
        }
      }
    };
    if (resolved.directoryChange || (resolved.resolvedPath.isEmpty() && !resolved.indexedInScope))
    {
      const QString staleDirectoryPath =
        !resolved.renameFromPath.isEmpty() ? resolved.renameFromPath : resolved.indexedPath;
      if (
        resolved.directoryChange && !staleDirectoryPath.isEmpty()
        && pathUnderAnyScope(staleDirectoryPath, normalizedScopePrefixes)
        && !pathUnderExclusion(staleDirectoryPath, true))
      {
        staleSubtreePaths.push_back(staleDirectoryPath);
      }

      if (resolved.directoryChange && reparsePointChange)
      {
        bool addedFallbackScope = false;
        for (const QString& candidatePath :
             {resolved.provenDirectoryPath, staleDirectoryPath, resolved.resolvedPath})
        {
          if (
            candidatePath.isEmpty() || !pathUnderAnyScope(candidatePath, normalizedScopePrefixes)
            || pathUnderExclusion(candidatePath, true))
          {
            continue;
          }
          for (int index = 0; index < scanScopes.size(); ++index)
          {
            if (dedup::pathContains(scanScopes.at(index), candidatePath))
            {
              fallbackScopeIndices.insert(index);
              addedFallbackScope = true;
              break;
            }
          }
        }
        if (!addedFallbackScope && resolved.schedulerScopeIndex >= 0)
        {
          fallbackScopeIndices.insert(static_cast<int>(resolved.schedulerScopeIndex));
        }
        continue;
      }

      int provenScopeIndex = -1;
      for (int index = 0; index < scanScopes.size(); ++index)
      {
        if (
          !resolved.provenDirectoryPath.isEmpty()
          && dedup::pathContains(scanScopes.at(index), resolved.provenDirectoryPath)
          && !pathUnderExclusion(resolved.provenDirectoryPath, true))
        {
          provenScopeIndex = index;
          break;
        }
      }
      if (provenScopeIndex >= 0)
      {
        const QString relative =
          QDir(scanScopes.at(provenScopeIndex))
            .relativeFilePath(resolved.provenDirectoryPath);
        const auto relativeKey =
          dedup::binaryPathKeyForDatabase(QStringView(resolved.provenDirectoryPath));
        if (
          !relative.isEmpty() && relative != QStringLiteral(".")
          && !relative.startsWith(QStringLiteral("../"))
          && !relative.startsWith(QStringLiteral("..\\")) && relativeKey.has_value())
        {
          provenSubtreeFallbacks.push_back(ProvenSubtreeFallback{
            .scopeIndex = provenScopeIndex,
            .relativePath = relative,
            .relativePathKey = *relativeKey,
            .directoryFileId =
              dedup::fileIdBytes(resolved.provenDirectoryIdentity.fileId),
            .volumeKey = dedup::volumeSerialBytes(
              resolved.provenDirectoryIdentity.volumeSerial),
          });
          continue;
        }
      }
      if (resolved.schedulerScopeIndex >= 0)
      {
        fallbackScopeIndices.insert(static_cast<int>(resolved.schedulerScopeIndex));
      }
      continue;
    }
    if (hardLinkChange && resolved.indexedInScope)
    {
      if (!resolved.indexedIdentityPaths.isEmpty())
      {
        for (const QString& aliasPath : std::as_const(resolved.indexedIdentityPaths))
        {
          addFallbackScopesForPath(aliasPath);
        }
      }
      else
      {
        addFallbackScopesForPath(resolved.indexedPath);
      }
    }
    else if (reparsePointChange && resolved.indexedInScope && !resolved.currentMediaFile)
    {
      addFallbackScopesForPath(resolved.indexedPath);
    }
    if (!resolved.currentMediaFile)
    {
      continue;
    }
    int scopeIndex = -1;
    for (int index = 0; index < scanScopes.size(); ++index)
    {
      if (dedup::pathContains(scanScopes.at(index), resolved.resolvedPath))
      {
        scopeIndex = index;
        break;
      }
    }
    if (scopeIndex < 0)
    {
      continue;
    }
    // Never reopen intrinsic Windows roots from journal paths. The directory walker has the same
    // rule for fresh discovery. This also covers journal events whose destination is under such a
    // root.
    if (dedup::isIntrinsicProtectedRootFilesystemPath(
          dedup::nativePath(resolved.resolvedPath)))
    {
      continue;
    }
    const QString relativeText =
      QDir(scanScopes.at(scopeIndex)).relativeFilePath(resolved.resolvedPath);
    if (
      relativeText.isEmpty() || relativeText == QStringLiteral(".")
      || relativeText.startsWith(QStringLiteral("../"))
      || relativeText.startsWith(QStringLiteral("..\\")))
    {
      fallbackScopeIndices.insert(scopeIndex);
      continue;
    }
    // A journal leaf identity doesn't prove that its ancestors are local. Send changed media
    // through durable discovery before opening it, because only that path can keep a cloud-provider
    // failure as pending work. The old indexed row stays until the traversal publishes a verified
    // result.
    const QString& parentPath = resolved.provenDirectoryPath;
    const QString parentRelative = QDir(scanScopes.at(scopeIndex)).relativeFilePath(parentPath);
    const auto parentKey = dedup::binaryPathKeyForDatabase(QStringView(parentPath));
    if (!parentPath.isEmpty() && dedup::pathContains(scanScopes.at(scopeIndex), parentPath)
        && !pathUnderExclusion(parentPath, true) && parentKey
        && !parentRelative.isEmpty() && parentRelative != QStringLiteral(".")
        && !parentRelative.startsWith(QStringLiteral("../"))
        && !parentRelative.startsWith(QStringLiteral("..\\")))
    {
      const bool alreadyQueued = std::ranges::any_of(provenSubtreeFallbacks,
        [&](const ProvenSubtreeFallback& subtree) {
          return subtree.scopeIndex == scopeIndex && subtree.relativePathKey == *parentKey;
        });
      if (!alreadyQueued)
      {
        provenSubtreeFallbacks.push_back(ProvenSubtreeFallback{
          .scopeIndex = scopeIndex,
          .relativePath = parentRelative,
          .relativePathKey = *parentKey,
          .directoryFileId = dedup::fileIdBytes(resolved.provenDirectoryIdentity.fileId),
          .volumeKey = dedup::volumeSerialBytes(resolved.provenDirectoryIdentity.volumeSerial),
        });
      }
      localizedJournalFallbackVolumeKeys.insert(resolved.volumeKey);
    }
    else
    {
      fallbackScopeIndices.insert(scopeIndex);
    }
  }
  journalDeltaDeletePaths.removeDuplicates();
  journalDeltaUpsertPaths.removeDuplicates();
  const auto collectJournalPathKeys = [&](
    const QStringList& paths, QVector<QByteArray>* keys) {
    keys->reserve(paths.size());
    for (const QString& path : paths)
    {
      const auto key = dedup::binaryPathKeyForDatabase(QStringView(path));
      if (!key || key->isEmpty())
      {
        journalDeltaLedgerIdentityComplete = false;
        continue;
      }
      keys->push_back(*key);
    }
  };
  collectJournalPathKeys(journalDeltaDeletePaths, &journalDeltaDeletePathKeys);
  collectJournalPathKeys(journalDeltaUpsertPaths, &journalDeltaUpsertPathKeys);
  if (!fallbackScopeIndices.isEmpty() || !provenSubtreeFallbacks.isEmpty())
  {
    // A fallback drops this journal page without publishing its delta tombstones. Cover their old
    // locations before advancing the checkpoint, including a rename source outside the destination
    // subtree. A finished traversal removes stale rows. Unresolved cloud work keeps the old records
    // until that coverage is complete.
    fallbackScopeIndices.unite(fileTombstoneFallbackScopeIndices);
    QSet<QByteArray> fullFallbackVolumeKeys;
    for (const int scopeIndex : std::as_const(fallbackScopeIndices))
    {
      const QByteArray volumeKey =
        scopeIndex >= 0 && scopeIndex < static_cast<int>(authorizedScopes.size())
          ? dedup::volumeSerialBytes(authorizedScopes.at(scopeIndex).identity().volumeSerial)
          : QByteArray{};
      if (!volumeKey.isEmpty())
      {
        fullFallbackVolumeKeys.insert(volumeKey);
        journalFallbackVolumeKeys.insert(volumeKey);
      }
    }
    for (const ProvenSubtreeFallback& subtree : std::as_const(provenSubtreeFallbacks))
    {
      if (!subtree.volumeKey.isEmpty())
      {
        journalFallbackVolumeKeys.insert(subtree.volumeKey);
      }
    }
    for (const ResolvedJournalChange& resolved : std::as_const(resolvedJournalChanges))
    {
      if (
        resolved.directoryChange
        || (resolved.resolvedPath.isEmpty() && !resolved.indexedInScope))
      {
        if (!resolved.volumeKey.isEmpty())
        {
          localizedJournalFallbackVolumeKeys.insert(resolved.volumeKey);
        }
      }
    }
    // A volume restarted from a complete scope decides about all its stale rows itself. A
    // directory-change marker for the same volume must not suppress that cleanup.
    localizedJournalFallbackVolumeKeys.subtract(fullFallbackVolumeKeys);
    localizedJournalFallback = !localizedJournalFallbackVolumeKeys.isEmpty();
    journalDeltaMode = false;
    result.kind = dedup::ScanKind::FallbackTraversal;
    result.phase = dedup::ScanPhase::FallbackTraversal;
    staleSubtreePaths.removeDuplicates();
    for (const QString& staleSubtreePath : std::as_const(staleSubtreePaths))
    {
      bool moreRemaining = false;
      do
      {
        try
        {
          const auto pruned =
            writeCoordinator
              ->submitCancellable(
                [staleSubtreePath](QSqlDatabase& writeDatabase) {
                  int deletedRows = 0;
                  bool more = false;
                  QString error;
                  const bool ok = DatabaseManager::deleteFilesUnderScopesChunkFromDatabase(
                    writeDatabase,
                    {staleSubtreePath},
                    1000,
                    &deletedRows,
                    &more,
                    &error);
                  return std::tuple{ok, more, error};
                },
                scanStopToken,
                DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
              .get();
          if (!std::get<0>(pruned))
          {
            result.errorMessage = std::get<2>(pruned);
            return result;
          }
          moreRemaining = std::get<1>(pruned);
        }
        catch (const DbWriteCoordinator::Cancelled&)
        {
          result.cancelled = true;
          return result;
        }
      } while (moreRemaining);
    }
    const int fallbackGeneration = durableSession.generation + 1;
    for (const ProvenSubtreeFallback& subtree : std::as_const(provenSubtreeFallbacks))
    {
      try
      {
        const QString restartError =
          writeCoordinator
            ->submitCancellable(
              [sessionId = durableSession.sessionId,
               subtree,
               generation = fallbackGeneration](
                QSqlDatabase& writeDatabase) {
                QString error;
                if (!dedup::DurableScanState::restartSubtree(
                      writeDatabase,
                      sessionId,
                      subtree.scopeIndex,
                      generation,
                      subtree.relativePath,
                      subtree.relativePathKey,
                      subtree.directoryFileId,
                      subtree.volumeKey,
                      &error,
                      true))
                {
                  return error;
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
        return result;
      }
    }
    for (const int scopeIndex : std::as_const(fallbackScopeIndices))
    {
      const dedup::AuthorizedScope& scope = authorizedScopes.at(scopeIndex);
      try
      {
        const QString restartError =
          writeCoordinator
            ->submitCancellable(
              [sessionId = durableSession.sessionId,
               scopeIndex,
               generation = fallbackGeneration,
               rootFileId = dedup::fileIdBytes(scope.identity().fileId),
               volumeKey = dedup::volumeSerialBytes(scope.identity().volumeSerial)](
                QSqlDatabase& writeDatabase) {
                QString error;
                if (!dedup::DurableScanState::restartScope(
                      writeDatabase,
                      sessionId,
                      scopeIndex,
                      generation,
                      rootFileId,
                      volumeKey,
                      &error))
                {
                  return error;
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
        return result;
      }
    }
    // The localized restart above created a new membership fence. Publish its generation before
    // rebuilding the candidate plan, so a concurrent Prepared callback isn't taken for the old
    // plan.
    durableSession.generation = fallbackGeneration;
    successfulFilePruner->bind(durableSession.sessionId, durableSession.generation);
    result.candidatePlanGeneration = fallbackGeneration;
    if (operationResources != nullptr)
    {
      operationResources->durableSession.generation = fallbackGeneration;
      if (operationResources->forwardedDiscovery)
      {
        operationResources->forwardedDiscovery->bindContext(
          durableSession.sessionId, request.context.dataEpoch, durableSession.generation,
          durableSession.configurationDigest);
      }
    }
    if (!refreshDurableProgressForGeneration())
    {
      return result;
    }
    durableBatchCandidates.clear();
    durableCandidateCounts.clear();
    durableTouchedScopeIndices.clear();
  }
  else
  {
    durableFrontierDrained = true;
    QVector<dedup::JournalCursorCandidate> cursorCandidates;
    cursorCandidates.reserve(journalBaselines.size());
    for (const ScanJournalBaseline& baseline : std::as_const(journalBaselines))
    {
      journalFenceByVolume.insert(baseline.durableVolumeKey, baseline.fenceUsn);
      cursorCandidates.push_back(dedup::JournalCursorCandidate{
        .volumeKey = baseline.durableVolumeKey,
        .cursorUsn = baseline.cursorUsn,
        .pageFullyProcessed =
          journalCursorEligibleVolumes.contains(baseline.durableVolumeKey),
      });
    }
    journalCursorByVolume = dedup::acceptedJournalCursors(cursorCandidates);
    try
    {
      const auto queueRows =
        writeCoordinator
          ->submitCancellable(
            [sessionId = durableSession.sessionId,
             pageFromByVolume = journalPageFromCursorByVolume,
             pageToByVolume = journalCursorByVolume](QSqlDatabase& writeDatabase) {
              QHash<QByteArray, QVector<qint64>> rows;
              QString error;
              for (auto cursor = pageToByVolume.cbegin();
                   cursor != pageToByVolume.cend(); ++cursor)
              {
                const auto from = pageFromByVolume.constFind(cursor.key());
                if (from == pageFromByVolume.cend())
                {
                  error = QStringLiteral("The journal page has no captured starting cursor.");
                  break;
                }
                auto page = dedup::DurableScanState::loadPendingJournalChangeIdsForPage(
                  writeDatabase, sessionId, cursor.key(), from.value(), cursor.value(), &error);
                if (!page)
                {
                  break;
                }
                rows.insert(cursor.key(), std::move(*page));
              }
              return std::pair{std::move(rows), std::move(error)};
            },
            scanStopToken,
            DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
          .get();
      if (!queueRows.second.isEmpty())
      {
        result.errorMessage = queueRows.second;
        return result;
      }
      // A validation take owns only the interval it resolved. Records from a later materialized
      // page stay pending until that page publishes its rows and commits its cursor.
      journalQueueIdsByVolume = queueRows.first;
    }
    catch (const DbWriteCoordinator::Cancelled&)
    {
      result.cancelled = true;
      return result;
    }
  }
}

if (journalDeltaMode && !durableBatchCandidates.isEmpty())
{
  QVector<dedup::JournalCandidateRecord> candidates;
  candidates.reserve(durableBatchCandidates.size());
  for (const DiscoveredCandidate& candidate : std::as_const(durableBatchCandidates))
  {
    const auto event = journalCandidateEvents.constFind(candidate.pathKey);
    if (event == journalCandidateEvents.cend() || !candidate.identityValid
        || !candidate.parentIdentityValid)
    {
      result.errorMessage = QStringLiteral("The resolved journal candidate lost its event identity.");
      return result;
    }
    candidates.push_back(dedup::JournalCandidateRecord{
      .scopeOrdinal = candidate.sourceScopeIndex,
      .volumeKey = dedup::volumeSerialBytes(candidate.identity.volumeSerial),
      .path = candidate.path,
      .pathKey = candidate.pathKey,
      .relativePath = nativePathToQString(candidate.relativePath),
      .volumeSerial = dedup::volumeSerialBytes(candidate.identity.volumeSerial),
      .fileId = dedup::fileIdBytes(candidate.identity.fileId),
      .parentVolumeSerial = dedup::volumeSerialBytes(candidate.parentIdentity.volumeSerial),
      .parentFileId = dedup::fileIdBytes(candidate.parentIdentity.fileId),
      .mediaType = candidate.mediaType,
      .sizeBytes = candidate.sizeBytes,
      .fileCreatedMs = candidate.createdMs,
      .fileModifiedMs = candidate.modifiedMs,
      .fileAccessedMs = candidate.accessedMs,
      .attributes = candidate.identity.attributes,
      .sourceUsn = event->first,
      .operation = event->second,
    });
  }
  journalLeaseIdentity = dedup::DiscoveryCandidatePlanIdentity{
    .generation = durableSession.generation,
    .authorizationEpoch = request.context.dataEpoch,
    .configurationDigest = durableSession.configurationDigest,
  };
  journalLeaseRunId = runId;
  try
  {
    struct JournalAdmission
    {
      std::optional<dedup::JournalCandidateLeaseResult> lease;
      QString error;
    };
    const auto admitted = writeCoordinator->submitCancellable(
      [sessionId = durableSession.sessionId, identity = journalLeaseIdentity,
       admissionRun = runId, operationId = request.context.operationId.isEmpty()
         ? QStringLiteral("journal-run:%1").arg(runId) : request.context.operationId,
       token = journalLeaseToken, candidates = std::move(candidates)](QSqlDatabase& database) mutable {
        JournalAdmission outcome;
        for (auto& candidate : candidates)
        {
          const auto previous = dedup::DurableScanState::findJournalCandidateByEvent(
            database, sessionId, identity, candidate.volumeKey, candidate.sourceUsn,
            candidate.operation, candidate.pathKey, &outcome.error);
          if (!outcome.error.isEmpty())
          {
            return outcome;
          }
          if (previous)
          {
            if (previous->state != dedup::JournalCandidateState::Pending)
            {
              outcome.error = QStringLiteral("The replayed journal event still has a validation owner.");
              return outcome;
            }
            // Opening a file again can change its access time. Replay the saved event snapshot. The
            // validation itself still uses the freshly inspected descriptor.
            candidate = *previous;
            candidate.admissionScanRunId = 0;
            candidate.operationId.clear();
          }
        }
        dedup::JournalCandidateAdmissionResult admission;
        if (!dedup::DurableScanState::admitJournalCandidates(
              database, sessionId, identity, admissionRun, operationId, candidates,
              &admission, &outcome.error))
        {
          return outcome;
        }
        if (!admission.conflictingPathKeys.isEmpty()
            || admission.admittedIds.size() != candidates.size())
        {
          outcome.error = QStringLiteral("A journal path already has a different validation owner.");
          return outcome;
        }
        outcome.lease = dedup::DurableScanState::leaseJournalCandidates(
          database, sessionId, identity, admissionRun, token,
          dedup::kMaximumJournalPageRecords, admission.admittedIds, &outcome.error);
        return outcome;
      }, scanStopToken, DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion).get();
    // Record every returned lease before reading the receipt, so a short or malformed page still
    // returns the leases it got on unwind.
    if (admitted.lease)
    {
      QHash<QByteArray, const dedup::JournalCandidateRecord*> checkedHints;
      checkedHints.reserve(admitted.lease->candidates.size());
      for (const auto& candidate : admitted.lease->candidates)
      {
        journalLeaseIds.push_back(candidate.id);
        journalCandidateIdsByPathKey.insert(candidate.pathKey, candidate.id);
        checkedHints.insert(candidate.pathKey, &candidate);
      }
      for (auto& candidate : durableBatchCandidates)
      {
        if (const auto hint = checkedHints.value(candidate.pathKey))
        {
          candidate.checkedGenerationAtLease = hint->checkedGenerationAtLease;
          candidate.checkedGenerationAtLeaseKnown = hint->checkedGenerationAtLeaseKnown;
          candidate.membershipPresentAtLease = hint->membershipPresentAtLease;
        }
      }
    }
    if (!admitted.error.isEmpty() || !admitted.lease
        || journalLeaseIds.size() != durableBatchCandidates.size()
        || journalCandidateIdsByPathKey.size() != durableBatchCandidates.size())
    {
      result.errorMessage = admitted.error.isEmpty()
        ? QStringLiteral("The complete journal page could not be leased safely.") : admitted.error;
      return result;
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
}
  return std::nullopt;
}

std::optional<ScanResult> PipelineSlotRunner::configureDiscoveryProducer()
{
  DurableDiscoveryContinuation& durableDiscoveryContinuation = currentDiscoveryContinuation();
if (!preparedRollingPass)
{
  auto& writerContext = durableDiscoveryContinuation.writerContext;
  if (writerContext
      && !writerContext->matches(writeCoordinator, request, durableSession.sessionId, scanStopToken))
  {
    if (durableDiscoveryContinuation.hasPendingWork())
    {
      durableLeaseRecoveryRequested = true;
      result.errorMessage = QStringLiteral(
        "Pending discovery belongs to a different scan authorization or session.");
      return result;
    }
    writerContext.reset();
  }
  if (!writerContext)
  {
    writerContext = std::make_shared<const DurableDiscoveryWriterContext>(
      writeCoordinator, request, durableSession.sessionId, scanStopToken,
      cachedDurableProgressCommittedAppendSequence,
      operationResources ? operationResources->cloudRediscoveryRequested : nullptr,
      successfulFilePruner);
    if (request.observeDurableDiscoveryWriterContextForTesting)
    {
      request.observeDurableDiscoveryWriterContextForTesting(
        durableSession.sessionId, request.context.dataEpoch);
    }
  }
  if (!durableDiscoveryProducerOwner->bindWriterContext(writerContext))
  {
    durableLeaseRecoveryRequested = true;
    result.errorMessage = QStringLiteral(
      "The durable discovery producer could not bind its operation writer context.");
    return result;
  }
}
if (!durableDiscoveryProducerOwner->configureNativeAdmissionInputs(
      DurableDiscoveryProducer::NativeAdmissionInputs{
        .scanControl = scanControl,
        .cancellationToken = scanControl == nullptr ? request.context.cancellationToken : nullptr,
        .authorizationSnapshot = authorizationSnapshot,
        .workScheduler = workScheduler,
        .operationHandleBudget = operationHandleBudget,
        .discoveryHandleGate = discoveryHandleGate,
        .schedulerDescriptorLimit = schedulerDescriptorLimit,
        .traversalMemoryBytes = traversalMemoryBytes,
        .globalQueuedMemoryBytes = governorLimits.globalQueuedMemoryBytes,
        .perVolumeOutstandingBytes = governorLimits.perVolumeOutstandingBytes,
        .stopToken = scanStopToken,
        .observeAdmission = request.observeDurableNativeAdmissionForTesting,
        .observeInspection = request.observeDurableNativeInspectionForTesting}))
{
  durableLeaseRecoveryRequested = true;
  result.errorMessage = QStringLiteral(
    "The durable discovery producer could not bind native admission inputs.");
  return result;
}
if (!durableDiscoveryProducerOwner->configureServiceInputs(
      DurableDiscoveryProducer::ServiceInputs{
        .scanControl = scanControl,
        .cancellationToken = scanControl == nullptr ? request.context.cancellationToken : nullptr,
        .authorizationSnapshot = authorizationSnapshot,
        .workScheduler = workScheduler,
        .operationHandleBudget = operationHandleBudget,
        .discoveryHandleGate = discoveryHandleGate,
        .schedulerDescriptorLimit = schedulerDescriptorLimit,
        .traversalMemoryBytes = traversalMemoryBytes,
        .globalQueuedMemoryBytes = governorLimits.globalQueuedMemoryBytes,
        .perVolumeOutstandingBytes = governorLimits.perVolumeOutstandingBytes,
        .scanScopes = scanScopes,
        .normalizedExcludedScopePrefixes = normalizedExcludedScopePrefixes,
        .mediaMode = request.mediaMode,
        .rejectScopeTraversal = request.rejectScopeTraversalForTesting,
        .directoryWalkErrorOverride = request.durableDirectoryWalkErrorOverrideForTesting,
        .afterDirectoryLease = request.afterDirectoryLeaseForTesting,
        .observeDirectoryLease = request.observeDurableDirectoryLeaseForTesting,
        .beforeDirectoryEnumerationCommit = request.beforeDirectoryEnumerationCommitForTesting,
        .observeEnumerationWriteQueueDepth =
          request.observeDurableEnumerationWriteQueueDepthForTesting,
        .observeEnumerationAppend = request.observeDurableEnumerationAppendForTesting,
        .observePump = request.observeDurableDiscoveryPumpForTesting,
        .observeEnvelope = request.observeDurableDiscoveryEnvelopeForTesting,
        .observeServiceWait = request.observeDurableDiscoveryServiceWaitForTesting,
        .settleDetachedCompletionBeforePoll =
          request.settleDetachedDirectoryCompletionBeforePollForTesting,
        .observeFrontierDrained = request.observeDurableDiscoveryFrontierDrainedForTesting,
        .maximumEnvelopeAgeMs = request.durableDiscoveryEnvelopeMaximumAgeMsOverrideForTesting > 0
          ? request.durableDiscoveryEnvelopeMaximumAgeMsOverrideForTesting
          : 100}))
{
  durableLeaseRecoveryRequested = true;
  result.errorMessage = QStringLiteral(
    "The durable discovery producer could not bind service inputs.");
  return result;
}
  discoveryWriterContext = durableDiscoveryContinuation.writerContext;
  advanceDiscoveryWhileWaiting = [this]() -> bool { return advanceDiscoveryWhileWaitingImpl(); };
  servicePreparedDiscoveryWhileWaiting = [this]() -> bool {
    return servicePreparedDiscoveryWhileWaitingImpl();
  };
  return std::nullopt;
}

std::optional<ScanResult> PipelineSlotRunner::intakeDiscoveryAndLeaseBatch()
{
  const std::vector<dedup::AuthorizedScope>& authorizedScopes =
    authorizationSnapshot->authorizedScopes();
if (!rollingTerminalFinalizationPass
    && operationResources != nullptr
    && !operationResources->cacheValidationRequeueOperationPrepared
    && !operationResources->deferRollingTailCommit)
{
  try
  {
    const auto affected = writeCoordinator
      ->submitCancellable(
        [scanScopes = this->scanScopes, normalizedExcludedScopePrefixes = this->normalizedExcludedScopePrefixes, mediaMode = request.mediaMode,
         sessionId = durableSession.sessionId,
         cancel = operationCancelPtr](
          QSqlDatabase& writeDatabase) {
          QSet<int> scopes;
          QString error;
          if (!dedup::DurableScanState::beginCacheValidationRequeueOperation(
                writeDatabase, &error))
            return std::pair{scopes, error};
          QSqlQuery directoryRequests(writeDatabase);
          directoryRequests.prepare(QStringLiteral(
            "SELECT DISTINCT scope_ordinal FROM scan_discovery_cloud_work "
            "WHERE session_id=? AND work_kind=? AND rediscovery_required=1 "
            "AND directory_id IS NOT NULL "
            "UNION SELECT owner.scope_ordinal FROM scan_discovery_files AS pending "
            "JOIN scan_discovery_dirs AS owner ON owner.id=pending.directory_id "
            "AND owner.session_id=pending.session_id "
            "WHERE pending.session_id=? AND pending.state IN(0,1) "
            "AND (pending.attributes & 1024)<>0 AND pending.reparse_tag=0 "
            "UNION SELECT owner.scope_ordinal FROM scan_discovery_file_spool AS pending "
            "JOIN scan_discovery_dirs AS owner ON owner.id=pending.directory_id "
            "AND owner.session_id=pending.session_id "
            "WHERE pending.session_id=? "
            "AND (pending.attributes & 1024)<>0 AND pending.reparse_tag=0"));
          directoryRequests.addBindValue(sessionId);
          directoryRequests.addBindValue(static_cast<int>(dedup::CloudWorkKind::Directory));
          directoryRequests.addBindValue(sessionId);
          directoryRequests.addBindValue(sessionId);
          if (!directoryRequests.exec())
            return std::pair{scopes, directoryRequests.lastError().text()};
          while (directoryRequests.next())
          {
            const int scopeIndex = directoryRequests.value(0).toInt();
            if (scopeIndex < 0 || scopeIndex >= scanScopes.size())
              return std::pair{scopes, QStringLiteral(
                "Cloud rediscovery references an unavailable scope.")};
            scopes.insert(scopeIndex);
          }
          if (directoryRequests.lastError().isValid())
            return std::pair{scopes, directoryRequests.lastError().text()};
          directoryRequests.finish();
          // restartScope orphans these obligations atomically. Orphans don't ask for another
          // restart. Rediscovery binds them again, or clears confirmed absence after full coverage.
          // Queued reparse entries without a tag can't go to the helper. Rediscover their scopes
          // and don't loosen the helper's request validation.
          QByteArray cursor = QByteArrayLiteral("");
          while (true)
          {
            if (cancel != nullptr && cancel->load(std::memory_order_acquire))
              return std::pair{QSet<int>{}, QString{}};
            QSqlQuery page(writeDatabase);
            page.prepare(QStringLiteral(
              "SELECT path_key,path FROM cache_validation_requeue "
              "WHERE state=0 AND path_key>? ORDER BY path_key LIMIT ?"));
            page.addBindValue(cursor);
            page.addBindValue(dedup::kDiscoveryFileCommitBatchSize);
            if (!page.exec())
              return std::pair{scopes, page.lastError().text()};
            bool any = false;
            while (page.next())
            {
              any = true;
              cursor = page.value(0).toByteArray();
              const QString path = page.value(1).toString();
              const auto key = dedup::binaryPathKeyForDatabase(QStringView(path));
              if (!key || *key != cursor
                  || !classifyMediaPath(path, mediaMode, nullptr)
                  || pathUnderAnyScope(path, normalizedExcludedScopePrefixes)
                  || dedup::isIntrinsicProtectedRootFilesystemPath(dedup::nativePath(path)))
                continue;
              for (int index = 0; index < scanScopes.size(); ++index)
              {
                if (dedup::pathContains(scanScopes.at(index), path))
                {
                  scopes.insert(index);
                  break;
                }
              }
            }
            if (page.lastError().isValid())
              return std::pair{scopes, page.lastError().text()};
            if (!any || scopes.size() == scanScopes.size())
              break;
          }
          return std::pair{scopes, error};
        },
        scanStopToken,
        DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
      .get();
    if (cancellationRequested())
    {
      result.cancelled = true;
      return result;
    }
    if (!affected.second.isEmpty())
    {
      result.errorMessage = affected.second;
      return result;
    }
    if (!affected.first.isEmpty())
    {
      const int generation = durableSession.generation + 1;
      for (const int scopeIndex : affected.first)
      {
        const auto& scope = authorizedScopes.at(scopeIndex);
        const QByteArray volumeKey = dedup::volumeSerialBytes(scope.identity().volumeSerial);
        const QString restartError = writeCoordinator
          ->submitCancellable(
            [sessionId = durableSession.sessionId, scopeIndex, generation,
             rootFileId = dedup::fileIdBytes(scope.identity().fileId), volumeKey](
              QSqlDatabase& writeDatabase) {
              QString error;
              if (!dedup::DurableScanState::restartScope(
                    writeDatabase, sessionId, scopeIndex, generation,
                    rootFileId, volumeKey, &error))
                return error;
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
        journalFallbackVolumeKeys.insert(volumeKey);
        localizedJournalFallbackVolumeKeys.remove(volumeKey);
        operationResources->completedEnumerationScopeIndices.remove(scopeIndex);
        operationResources->cacheValidationRequeueDiscoveryScopes.insert(
          scanScopes.at(scopeIndex), generation);
      }
      localizedJournalFallback = !localizedJournalFallbackVolumeKeys.isEmpty();
      journalDeltaMode = false;
      durableFrontierDrained = false;
      result.kind = dedup::ScanKind::FallbackTraversal;
      result.phase = dedup::ScanPhase::FallbackTraversal;
      durableSession.generation = generation;
      successfulFilePruner->bind(durableSession.sessionId, durableSession.generation);
      result.candidatePlanGeneration = generation;
      operationResources->durableSession.generation = generation;
      if (operationResources->forwardedDiscovery)
        operationResources->forwardedDiscovery->bindContext(
          durableSession.sessionId, request.context.dataEpoch, generation,
          durableSession.configurationDigest);
      if (!refreshDurableProgressForGeneration())
        return result;
    }
    operationResources->cacheValidationRequeueOperationPrepared = true;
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
}

if (rollingTerminalFinalizationPass)
{
  // Prepared's indexed probe decides when to enter this foreground-only fence. Don't let an old
  // foreground continuation lease another directory here. That would create new work after the
  // probe and let the final path finish on its earlier empty snapshot. It would also reopen a
  // completed root, and the lease guard would return the lease and replay every candidate of that
  // directory on the next pass.
  // The producer may still hold the finished native continuation whose directory-finish future
  // drained while Prepared was validating. Reap it before dropping its handles so completed-scope
  // bookkeeping matches the saved rows. `settleCurrentDirectoryOnly` keeps this pass from leasing
  // or walking another directory.
  if (preparedRollingPass)
  {
    // A Prepared slot has no discovery continuation. If a stale terminal marker ever gets here,
    // keep the replay boundary and don't call the filesystem producer.
    durableFrontierDrained = true;
  }
  while (!preparedRollingPass && durableDiscoveryProducerOwner->snapshot().hasPendingWork)
  {
    if (!pumpDurableDiscovery(1, true))
    {
      return result;
    }
    if (durableDiscoveryProducerOwner->snapshot().hasPendingWork)
    {
      if (cancellationRequested())
      {
        result.cancelled = true;
        return result;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
  }
  durableFrontierDrained = true;
}
else if (preparingRollingSuccessor)
{
  // Prepared may only use candidates that are already published. Directory discovery belongs to the
  // foreground coordinator. A helper that leases or enumerates a directory needs its own copy of
  // mutable session state, and that causes duplicate continuation chains.
  // Don't refresh the session-wide progress aggregate here either. Head owns that query and it can
  // sit behind Head's directory completion transaction for a long time. The candidate lease below
  // decides what this slot gets. An empty lease just makes the foreground check the frontier again
  // after promotion.
  if (cachedDurableProgress.has_value())
  {
    // Prepared inherits the sealed Head snapshot but doesn't own its discovery fence. Publish that
    // plan before replay starts. Skipping the closure query must not turn session counters into
    // slot counts or lose the exact-plan latch.
    captureProcessedBaseline(*cachedDurableProgress);
    publishDurableCandidatePlan(*cachedDurableProgress);
    durableDirectoriesCompleted = cachedDurableProgress->directoriesCompleted;
    durableDirectoriesPending = cachedDurableProgress->directoriesPending;
    result.directoriesCompleted = qMax<qint64>(0, durableDirectoriesCompleted);
    result.directoriesPending = qMax<qint64>(0, durableDirectoriesPending);
    result.directoriesSnapshotAuthoritative = true;
  }
}
else
{
  // By default discovery finishes before any candidate is validated or hashed. Cleanup ordering
  // needs the complete cohort view, and with a complete plan the later replay slots only read the
  // sealed frontier. The disk-backed producer keeps memory flat meanwhile.
  // With hashDuringDiscovery (never in Cleanup mode) the loop stops once a full take of files is
  // waiting, or after a short time budget if any files are waiting. This take validates and hashes
  // that prefix while the producer keeps traversing. The frontier isn't drained, so the end of the
  // take schedules a continuation that resumes discovery where it stopped.
  // The loop polls the producer every few milliseconds. Scalar counters are refreshed each time,
  // but the per-scope/per-volume breakdown only every kSeedBreakdownRefreshMs and at a pause.
  // Rebuilding it on every poll keeps a core busy and fights the discovery writer for the heap. The
  // refresh after the loop always applies the full breakdown.
  constexpr qint64 kSeedBreakdownRefreshMs = 100;
  QElapsedTimer seedBreakdownRefreshTimer;
  const bool interleaveDiscoveryWithHashing =
    request.hashDuringDiscovery
    && request.schedulingMode != dedup::ScanSchedulingMode::Cleanup;
  if (request.hashDuringDiscovery && !interleaveDiscoveryWithHashing)
  {
    qCInfo(dedup::diagnostics::scan).noquote()
      << QStringLiteral("hash_during_discovery=suppressed_by_cleanup");
  }
  constexpr qint64 kDiscoveryInterleaveTimeBudgetMs = 2'000;
  const qint64 discoveryInterleaveTimeBudgetMs =
    request.discoveryInterleaveTimeBudgetMsOverrideForTesting > 0
      ? request.discoveryInterleaveTimeBudgetMsOverrideForTesting
      : kDiscoveryInterleaveTimeBudgetMs;
  QElapsedTimer discoveryInterleaveTimer;
  discoveryInterleaveTimer.start();
  while (!journalDeltaMode && !cancellationRequested())
  {
    const auto pendingBeforeSeed = durableProgress(false);
    if (!pendingBeforeSeed)
    {
      result.errorMessage = QStringLiteral("Durable discovery progress could not be loaded.");
      return result;
    }
    durableDirectoriesCompleted = pendingBeforeSeed->directoriesCompleted;
    durableDirectoriesPending = pendingBeforeSeed->directoriesPending;
    const bool refreshSeedBreakdown =
      !seedBreakdownRefreshTimer.isValid()
      || seedBreakdownRefreshTimer.hasExpired(kSeedBreakdownRefreshMs)
      || (scanControl != nullptr
          && scanControl->pauseRequested.load(std::memory_order_acquire));
    applyDetailedDurableProgress(*pendingBeforeSeed, refreshSeedBreakdown);
    if (refreshSeedBreakdown)
    {
      seedBreakdownRefreshTimer.start();
    }
    if (!pumpDurableDiscovery(kDiscoveryPrefetchDirectoryBudget))
    {
      return result;
    }
    const DurableDiscoveryProducer::ProducerSnapshot producerState =
      durableDiscoveryProducerOwner->snapshot();
    if (scanControl != nullptr
        && scanControl->pauseRequested.load(std::memory_order_acquire))
    {
      // Acknowledge the pause here and continue the traversal on Resume. The service actor keeps
      // its lease and futures. A partial prefix is never validated early.
      if (!refreshSeedBreakdown)
      {
        applyDetailedDurableProgress(*pendingBeforeSeed);
        seedBreakdownRefreshTimer.start();
      }
      if (!waitIfPausedDuringDiscovery(result.processed, result.total))
      {
        result.cancelled = cancellationRequested();
        break;
      }
      durableDiscoveryPauseObserved = false;
      continue;
    }
    if (producerState.nativeAdmissionPending || producerState.nativeAdvancePending
        || producerState.pendingDirectoryLease)
    {
      // Back off while another task holds the shared descriptor bytes, or a native/filter command
      // or lease write is still running. Otherwise this spins through progress queries.
      std::this_thread::sleep_for(std::chrono::milliseconds{5});
      continue;
    }
    if (durableFrontierDrained)
    {
      break;
    }
    if (durableDiscoveryNeedValidationLease)
    {
      qCInfo(dedup::diagnostics::scan).noquote()
        << QStringLiteral("durable_discovery_seed_backpressure_exit files_waiting=%1 "
                          "directories_pending=%2")
             .arg(pendingBeforeSeed->filesPending)
             .arg(pendingBeforeSeed->directoriesPending);
      break;
    }
    if (interleaveDiscoveryWithHashing && pendingBeforeSeed->filesPending > 0)
    {
      // The producer is idle between commands here, so stopping now leaves no half-applied
      // directory lease.
      const bool batchFull = pendingBeforeSeed->filesPending >= durableFrontierTakeFileLimit;
      if (batchFull || discoveryInterleaveTimer.hasExpired(discoveryInterleaveTimeBudgetMs))
      {
        const QString reason =
          batchFull ? QStringLiteral("batch_full") : QStringLiteral("time_budget");
        qCInfo(dedup::diagnostics::scan).noquote()
          << QStringLiteral("hash_during_discovery_exit reason=%1 files_waiting=%2 "
                            "directories_pending=%3")
               .arg(reason)
               .arg(pendingBeforeSeed->filesPending)
               .arg(pendingBeforeSeed->directoriesPending);
        if (request.observeInterleavedDiscoveryExitForTesting)
        {
          request.observeInterleavedDiscoveryExitForTesting(
            reason, pendingBeforeSeed->filesPending);
        }
        break;
      }
    }
    durableDiscoveryPauseObserved = false;
  }
}

QElapsedTimer preparedReplayLeaseTimer;
qint64 replayLeaseWriterQueueNs = 0;
qint64 replayLeaseDatabaseNs = 0;
qint64 replayLeaseActiveCountNs = 0;
qint64 replayLeaseCandidateBuildNs = 0;
qint64 replayLeaseBatchCount = 0;
qint64 replayLeaseWriterTurnCount = 0;
// leaseFileCandidates counts only active Pending/Leased rows. Prepared therefore sees Head's leases
// in that count, but its own spool rows only once they are promoted. Ask for the combined target of
// both slots so Head's rows can't crowd out the Prepared prefix. Each slot stays capped at 8,192
// and both together at 16,384.
const qint64 preparedActivePromotionTarget =
  preparingRollingSuccessor && operationResources != nullptr
    ? qMin<qint64>(
        kMaximumRollingActiveCandidates,
        qMax<qint64>(
          1,
          qBound<qint64>(
            0,
            operationResources->rollingPrecedingHeadReservedCandidates,
            kMaximumRollingSlotCandidates)
            + qBound<qint64>(
              1,
              durableFrontierTakeFileLimit,
              kMaximumRollingSlotCandidates)))
    : durableFrontierTakeFileLimit;
if (preparingRollingSuccessor && operationResources != nullptr
    && request.observeRollingPreparedPromotionTargetForTesting)
{
  request.observeRollingPreparedPromotionTargetForTesting(
    operationResources->rollingHeadSlotSequence,
    preparedActivePromotionTarget);
}
if (preparingRollingSuccessor)
{
  preparedReplayLeaseTimer.start();
  qCInfo(dedup::diagnostics::scan).noquote()
    << QStringLiteral(
         "rolling_prepared_replay_lease_begin slot=%1 target=%2 promotion_target=%3")
         .arg(operationResources != nullptr ? operationResources->rollingHeadSlotSequence : 0)
         .arg(durableFrontierTakeFileLimit)
         .arg(preparedActivePromotionTarget);
}
const bool forceEmptyPreparedReplay =
  preparingRollingSuccessor && request.forceEmptyRollingPreparedReplayForTesting
  && request.forceEmptyRollingPreparedReplayForTesting();
if (forceEmptyPreparedReplay)
{
  // This test hook sits before the lease transaction. The worker still takes its normal empty-page
  // path, and a fixture can test a finished Prepared successor without faking a lease or changing
  // foreground frontier state.
  qCInfo(dedup::diagnostics::scan).noquote()
    << QStringLiteral("rolling_prepared_replay_test_forced_empty");
}
while (
  !journalDeltaMode
  &&
  !rollingTerminalFinalizationPass
  &&
  !result.cancelled
  && durableBatchCandidates.size() < durableFrontierTakeFileLimit
  && !forceEmptyPreparedReplay)
{
  [[maybe_unused]] auto replayLeasePhase = preparedFeederPhaseScope(
    RollingPreparedFeederPhase::HydrateScheduleRead);
  if (cancellationRequested()
      || !waitIfPausedDuringDiscovery(result.processed, result.total))
  {
    result.cancelled = cancellationRequested();
    break;
  }
  struct FileLeaseSnapshot final
  {
    QVector<dedup::DiscoveryFileCandidate> files;
    std::optional<dedup::DiscoveryActiveCandidateCounts> active;
    QString error;
    qint64 writerQueueNs = 0;
    qint64 leaseNs = 0;
    qint64 activeCountNs = 0;
    qint64 leaseBatchCount = 0;
  };
  FileLeaseSnapshot leaseSnapshot;
  QVector<dedup::DiscoveryFileCandidate> leasedFiles;
  const auto leaseSubmittedAt = std::chrono::steady_clock::now();
  try
  {
    leaseSnapshot =
      writeCoordinator
        ->submitCancellable(
          [sessionId = durableSession.sessionId,
           leaseSubmittedAt,
           remainingInSlot = qMax<qint64>(
             1, durableFrontierTakeFileLimit - durableBatchCandidates.size()),
           // Test limits mean a fixed-size take and must not change how it promotes rows.
           // Production/adaptive slots have no override and use the target to promote enough spool
           // rows ahead of time for Head and Prepared together.
           desiredActiveCount =
             request.rollingPipelinePhysicalLeaseLimitOverrideForTesting > 0
               || request.durableFrontierTakeFileLimitOverrideForTesting > 0
               || request.rollingPipelineSlotLimitOverrideForTesting > 0
             ? qint64{0}
             : preparedActivePromotionTarget,
           leaseStopToken = preparedSlotStopToken,
           operationStopToken = scanStopToken,
           contextCancellationToken =
             scanControl == nullptr ? request.context.cancellationToken : nullptr,
           beforeCandidateCount = request.beforeDurableCandidateCountAfterLeaseForTesting,
           preparedStageOwner = this->preparedStageOwner,
           preparedSlot = preparingRollingSuccessor](
             QSqlDatabase& writeDatabase) {
            FileLeaseSnapshot snapshot;
            snapshot.writerQueueNs = qMax<qint64>(
              0, std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now() - leaseSubmittedAt).count());
            QElapsedTimer leaseStageTimer;
            QElapsedTimer leaseQuantumTimer;
            leaseQuantumTimer.start();
            try
            {
              // Prepared needs its prefix before Head commits. Going back to the FIFO writer for
              // every 256-row page lets discovery cut in sixteen times during a 4,096-row
              // reservation. So lease one extra page per writer turn. Each page keeps its own
              // transaction, cancellation is checked in between, and after 75 ms no second page is
              // started. Head admission and writer priorities stay the same.
              const int maximumLeasePages = preparedSlot ? 2 : 1;
              constexpr qint64 kPreparedLeaseQuantumMs = 75;
              snapshot.files.reserve(qMin<qint64>(
                remainingInSlot,
                maximumLeasePages * dedup::kDiscoveryFileCommitBatchSize));
              for (int page = 0; page < maximumLeasePages; ++page)
              {
                if (page > 0
                    && (leaseStopToken.stop_requested()
                        || operationStopToken.stop_requested()
                        || (contextCancellationToken
                            && contextCancellationToken->load(std::memory_order_acquire))
                        || leaseQuantumTimer.elapsed() >= kPreparedLeaseQuantumMs
                        || snapshot.files.size() >= remainingInSlot))
                {
                  break;
                }
                leaseStageTimer.start();
                QVector<dedup::DiscoveryFileCandidate> pageFiles =
                  dedup::DurableScanState::leaseFileCandidates(
                    writeDatabase,
                    sessionId,
                    qMin<qint64>(
                      dedup::kDiscoveryFileCommitBatchSize,
                      remainingInSlot - snapshot.files.size()),
                    &snapshot.error,
                    desiredActiveCount,
                    preparedSlot && preparedStageOwner ? &*preparedStageOwner : nullptr);
                snapshot.leaseNs += leaseStageTimer.nsecsElapsed();
                ++snapshot.leaseBatchCount;
                const bool emptyPage = pageFiles.isEmpty();
                snapshot.files.append(std::move(pageFiles));
                if (!snapshot.error.isEmpty())
                {
                  break;
                }
                // Read the per-volume counters, which triggers maintain, in the same writer turn.
                // They include rows the lease just promoted, so no file scan or second task is
                // needed. Catch exceptions inside the writer callable: the lease is already
                // committed, and the caller needs the rows so that Prepared can return its own
                // prefix.
                if (beforeCandidateCount)
                {
                  beforeCandidateCount(preparedSlot);
                }
                leaseStageTimer.restart();
                snapshot.active = dedup::DurableScanState::activeCandidateCounts(
                  writeDatabase, sessionId, &snapshot.error);
                snapshot.activeCountNs += leaseStageTimer.nsecsElapsed();
                if (emptyPage || !snapshot.error.isEmpty() || !snapshot.active.has_value())
                {
                  break;
                }
              }
            }
            catch (const std::exception& error)
            {
              snapshot.active.reset();
              snapshot.error = QStringLiteral(
                                 "Active durable candidate capacity failed: %1")
                                 .arg(QString::fromUtf8(error.what()));
            }
            catch (...)
            {
              snapshot.active.reset();
              snapshot.error = QStringLiteral(
                "Active durable candidate capacity failed.");
            }
            return snapshot;
          },
          preparedSlotStopToken,
          DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
        .get();
  }
  catch (const DbWriteCoordinator::Cancelled&)
  {
    result.cancelled = true;
    break;
  }
  catch (const std::exception& error)
  {
    // A failure in the coordinator itself must still go through the lease recovery latch.
    // Exceptions from the writer callable already arrive in the FileLeaseSnapshot above with the
    // leased IDs, so those can be returned. This matters most for Prepared.
    result.errorMessage = QStringLiteral(
                            "Durable candidate lease failed: %1")
                            .arg(QString::fromUtf8(error.what()));
    if (!preparedRollingPass)
    {
      return rollbackAndClose(result.errorMessage);
    }
    durableLeaseRecoveryRequested = true;
    settlePreparedLeasesBeforeEarlyReturn();
    return result;
  }
  catch (...)
  {
    result.errorMessage = QStringLiteral("Durable candidate lease failed.");
    if (!preparedRollingPass)
    {
      return rollbackAndClose(result.errorMessage);
    }
    durableLeaseRecoveryRequested = true;
    settlePreparedLeasesBeforeEarlyReturn();
    return result;
  }
  replayLeaseWriterQueueNs += leaseSnapshot.writerQueueNs;
  replayLeaseDatabaseNs += leaseSnapshot.leaseNs;
  replayLeaseActiveCountNs += leaseSnapshot.activeCountNs;
  replayLeaseBatchCount += leaseSnapshot.leaseBatchCount;
  ++replayLeaseWriterTurnCount;
  leasedFiles = std::move(leaseSnapshot.files);
  if (preparedWorkGate && !leasedFiles.isEmpty())
  {
    preparedWorkGate->notePreparedLeaseCount(leasedFiles.size());
  }
  // Register the lease before any pause wait or cache lookup. A cancel can arrive while paused, and
  // the current-take cleanup then has to return these IDs without waiting for the broader startup
  // recovery.
  for (const dedup::DiscoveryFileCandidate& durable : std::as_const(leasedFiles))
  {
    durableLeasedJobIds.insert(durable.id);
    if (preparedRollingPass)
    {
      preparedLeaseRecoveryIds.push_back(durable.id);
    }
  }
  if (!leaseSnapshot.error.isEmpty() || !leaseSnapshot.active.has_value())
  {
    result.errorMessage = leaseSnapshot.error.isEmpty()
      ? QStringLiteral("Active durable candidate capacity could not be loaded.")
      : leaseSnapshot.error;
    // Head reserved a scan run before leasing its first candidate. Don't return directly here, or
    // an unfinished scan_runs row stays behind after a writer exception. The normal rollback path
    // deletes the empty reservation and the lease-return guard restores the leased jobs. Prepared
    // retires its run and leases separately and has to keep its exact-prefix handling.
    if (!preparedRollingPass)
    {
      return rollbackAndClose(result.errorMessage);
    }
    settlePreparedLeasesBeforeEarlyReturn();
    durableLeaseRecoveryRequested = true;
    return result;
  }
  activeCandidateEstimate = leaseSnapshot.active;
  publishLocalActiveCandidateEstimate();
  if (leasedFiles.isEmpty())
  {
    break;
  }
  // A context-only caller has no ScanControl pause gate. Check for cancellation again after
  // recording the leased prefix, so it can't admit another quantum or materialize returned work.
  if (cancellationRequested()
      || !waitIfPausedDuringDiscovery(result.processed, result.total))
  {
    result.cancelled = cancellationRequested();
    break;
  }
  if (request.observeRollingSlotCandidateLeaseForTesting && operationResources != nullptr
      && operationResources->rollingHeadSlotSequence > 0)
  {
    request.observeRollingSlotCandidateLeaseForTesting(
      operationResources->rollingHeadSlotSequence, leasedFiles.size());
  }
  // The capacity above already includes this lease. Don't apply its Pending -> Leased move to the
  // local snapshot twice.
  QElapsedTimer candidateBuildTimer;
  candidateBuildTimer.start();
  for (const dedup::DiscoveryFileCandidate& durable : std::as_const(leasedFiles))
  {
    // The lease query already joins the owning directory. Using its scope and volume binding saves
    // a read-only SQLite lookup per candidate, and this check still rejects a stale or mixed
    // directory/file row before it reaches the scheduler.
    const int scopeIndex = durable.scopeOrdinal;
    if (scopeIndex < 0 || scopeIndex >= scanScopes.size())
    {
      result.errorMessage = QStringLiteral("A durable candidate lost its scope binding.");
      // These file leases were taken before the scope binding was checked. Lease recovery must not
      // depend on the returned QString.
      if (!preparedRollingPass)
      {
        return rollbackAndClose(result.errorMessage);
      }
      settlePreparedLeasesBeforeEarlyReturn();
      durableLeaseRecoveryRequested = true;
      return result;
    }
    // A directory's pending_file_jobs covers active and spool rows until they are accepted or
    // rejected. Leasing only changes the active row's state, so don't lower the cached directory
    // count here. Discovery admission uses the separate active-candidate count.
    if (
      durable.volumeKey.isEmpty()
      || durable.volumeKey
           != dedup::volumeSerialBytes(authorizedScopes.at(scopeIndex).identity().volumeSerial))
    {
      result.errorMessage = QStringLiteral("A durable candidate volume binding is stale.");
      if (!preparedRollingPass)
      {
        return rollbackAndClose(result.errorMessage);
      }
      settlePreparedLeasesBeforeEarlyReturn();
      durableLeaseRecoveryRequested = true;
      return result;
    }
    dedup::PhysicalFileIdentity identity;
    dedup::PhysicalFileIdentity parentIdentity;
    if (
      !dedup::volumeSerialFromBytes(durable.volumeSerial, &identity.volumeSerial)
      || !dedup::volumeSerialFromBytes(
        durable.parentVolumeSerial, &parentIdentity.volumeSerial))
    {
      result.errorMessage = QStringLiteral("A durable candidate volume identity is invalid.");
      if (!preparedRollingPass)
      {
        return rollbackAndClose(result.errorMessage);
      }
      settlePreparedLeasesBeforeEarlyReturn();
      durableLeaseRecoveryRequested = true;
      return result;
    }
    if (
      !dedup::fileIdFromBytes(durable.fileId, &identity.fileId)
      || !dedup::fileIdFromBytes(durable.parentFileId, &parentIdentity.fileId))
    {
      result.errorMessage = QStringLiteral("A durable candidate identity is invalid.");
      if (!preparedRollingPass)
      {
        return rollbackAndClose(result.errorMessage);
      }
      settlePreparedLeasesBeforeEarlyReturn();
      durableLeaseRecoveryRequested = true;
      return result;
    }
    identity.sizeBytes = static_cast<std::uint64_t>(durable.sizeBytes);
    identity.attributes = durable.attributes;
    identity.reparseTag = durable.reparseTag;
    const QString path =
      nativePathToQString(
        dedup::nativePath(scanScopes.at(scopeIndex)) / dedup::nativePath(durable.relativePath));
    DiscoveredCandidate candidate;
    candidate.durableJobId = durable.id;
    candidate.checkedGenerationAtLease = durable.checkedGenerationAtLease;
    candidate.checkedGenerationAtLeaseKnown = durable.checkedGenerationAtLeaseKnown;
    candidate.membershipPresentAtLease = durable.membershipPresentAtLease;
    candidate.path = path;
    candidate.pathKey =
      dedup::binaryPathKeyForDatabase(QStringView(path)).value_or(QByteArray{});
    candidate.relativePath = dedup::nativePath(durable.relativePath);
    candidate.volumeKey = scanScopeVolumeKeys.value(scopeIndex);
    candidate.mediaType = durable.mediaType;
    candidate.sizeBytes = durable.sizeBytes;
    candidate.createdMs = durable.createdMs;
    candidate.modifiedMs = durable.modifiedMs;
    candidate.accessedMs = durable.accessedMs;
    candidate.oldestMs =
      dedup::minPositive3(candidate.createdMs, candidate.modifiedMs, candidate.accessedMs);
    candidate.newestMs =
      dedup::max3(candidate.createdMs, candidate.modifiedMs, candidate.accessedMs);
    candidate.sourceScopeIndex = scopeIndex;
    candidate.identity = identity;
    candidate.identityValid = true;
    candidate.parentIdentity = parentIdentity;
    candidate.parentIdentityValid = true;
    const dedup::LocalFileState overriddenState =
      request.pathStateOverride ? request.pathStateOverride(path)
                                : dedup::LocalFileState::RegularFile;
    dedup::MediaType currentMediaType;
    if (!classifyMediaPath(path, request.mediaMode, &currentMediaType)
        || pathUnderAnyScope(path, normalizedExcludedScopePrefixes))
    {
      candidate.skipReason = CandidateSkipReason::MissingOrNotRegularFile;
    }
    else if (durable.cloudBacked || isCloudPlaceholderAttributes(durable.attributes)
             || dedup::isReparsePoint(durable.attributes)
             || overriddenState == dedup::LocalFileState::CloudPlaceholder)
    {
      candidate.cloudBacked = true;
    }
    else if (overriddenState == dedup::LocalFileState::MissingOrNotRegularFile)
    {
      candidate.skipReason = CandidateSkipReason::MissingOrNotRegularFile;
    }
    else if (overriddenState == dedup::LocalFileState::Unknown)
    {
      candidate.skipReason = CandidateSkipReason::ProbeFailed;
    }
    durableTouchedScopeIndices.insert(scopeIndex);
    durableCandidateCounts[scopeIndex] =
      qMin(std::numeric_limits<int>::max(), durableCandidateCounts.value(scopeIndex) + 1);
    durableJobScopeIndexById.insert(candidate.durableJobId, scopeIndex);
    durableBatchCandidates.push_back(std::move(candidate));
  }
  replayLeaseCandidateBuildNs += candidateBuildTimer.nsecsElapsed();
}

// The Prepared lease loop stops at this slot's take limit. If it got that far, no more leases can
// come even though validation may still be running. A short or empty page doesn't prove that,
// because the active capacity may just be full for now, so those slots stay unclassified.
if (preparedWorkGate && preparingRollingSuccessor && !result.cancelled
    && !cancellationRequested() && durableFrontierTakeFileLimit > 0
    && durableBatchCandidates.size() >= durableFrontierTakeFileLimit)
{
  preparedWorkGate->markPreparedCohortSealed();
}

if (preparingRollingSuccessor)
{
  if (preparedWorkGate)
  {
    preparedWorkGate->notePreparedLeaseReady();
  }
  qCInfo(dedup::diagnostics::scan).noquote()
    << QStringLiteral(
         "rolling_prepared_replay_lease_end slot=%1 candidates=%2 elapsed_ms=%3")
         .arg(operationResources != nullptr ? operationResources->rollingHeadSlotSequence : 0)
         .arg(durableBatchCandidates.size())
         .arg(preparedReplayLeaseTimer.isValid() ? preparedReplayLeaseTimer.elapsed() : 0);
  // Log writer admission, SQL and local materialization separately. The enclosing replay timer also
  // covers pauses and control boundaries, so its full duration isn't all SQLite time.
  qCInfo(dedup::diagnostics::scan).noquote()
    << QStringLiteral(
         "{\"event\":\"rolling_prepared_replay_lease_summary\","
         "\"slot\":%1,\"candidates\":%2,\"batches\":%3,"
         "\"writer_queue_ns\":%4,\"lease_database_ns\":%5,"
         "\"active_count_ns\":%6,\"candidate_build_ns\":%7,\"writer_turns\":%8}")
         .arg(operationResources != nullptr ? operationResources->rollingHeadSlotSequence : 0)
         .arg(durableBatchCandidates.size())
         .arg(replayLeaseBatchCount)
         .arg(replayLeaseWriterQueueNs)
         .arg(replayLeaseDatabaseNs)
         .arg(replayLeaseActiveCountNs)
         .arg(replayLeaseCandidateBuildNs)
         .arg(replayLeaseWriterTurnCount);
}

if (!journalDeltaMode && operationResources != nullptr
    && !durableBatchCandidates.isEmpty())
{
  QVector<qint64> candidateDescriptorBytes;
  candidateDescriptorBytes.reserve(durableBatchCandidates.size());
  for (const DiscoveredCandidate& candidate : std::as_const(durableBatchCandidates))
  {
    candidateDescriptorBytes.push_back(static_cast<qint64>(qMin<std::uint64_t>(
      discoveredCandidateDescriptorBytes(candidate),
      static_cast<std::uint64_t>(std::numeric_limits<qint64>::max()))));
  }
  std::ranges::sort(candidateDescriptorBytes);
  const qsizetype p95Index = qBound<qsizetype>(
    qsizetype{0},
    (candidateDescriptorBytes.size() * 95 + 99) / 100 - 1,
    candidateDescriptorBytes.size() - 1);
  operationResources->rollingLastCandidateP95Bytes =
    candidateDescriptorBytes.at(p95Index);
  operationResources->rollingCandidateBytesSamples.push_back(
    operationResources->rollingLastCandidateP95Bytes);
  while (operationResources->rollingCandidateBytesSamples.size() > 32)
  {
    operationResources->rollingCandidateBytesSamples.removeFirst();
  }
  QVector<qint64> sortedSamples = operationResources->rollingCandidateBytesSamples;
  std::ranges::sort(sortedSamples);
  const qsizetype observedP95Index = qBound<qsizetype>(
    qsizetype{0},
    (sortedSamples.size() * 95 + 99) / 100 - 1,
    sortedSamples.size() - 1);
  operationResources->rollingObservedP95CandidateBytes =
    sortedSamples.at(observedP95Index);
}

if (journalDeltaMode)
{
  durableFrontierDrained = true;
}
else if (result.cancelled || cancellationRequested())
{
  // A cancel can arrive after directory work was committed but before the last progress snapshot.
  // The snapshot uses the scan stop token, so this isn't a database failure. Keep the committed
  // frontier and take the normal cancellation path, which returns leased file jobs and publishes
  // validated rows.
  result.cancelled = true;
}
else if (preparingRollingSuccessor)
{
  // Head owns coverage progress and plan closure. Prepared only leased the prefix above, so don't
  // queue another session-wide aggregate before its validation.
  durableFrontierDrained = false;
}
else if (const auto remaining = durableProgress(false))
{
  durableDirectoriesCompleted = remaining->directoriesCompleted;
  durableDirectoriesPending = remaining->directoriesPending;
  applyDetailedDurableProgress(*remaining);
  // This pass starts only after Prepared's indexed `outstandingWork()` probe found no directory,
  // file or spool work. The `progress()` counters are for telemetry and update asynchronously. They
  // can lag behind the Prepared commit and must not bring published work back. The second indexed
  // probe below has the final say.
  durableFrontierDrained =
    durableFrontierDrained
    && !durablePartialAttentionRequired
    && remaining->directoriesRejected == 0
    && (rollingTerminalFinalizationPass
        || remaining->filesPending == durableBatchCandidates.size());
}
else
{
  result.errorMessage = QStringLiteral("Durable discovery progress could not be finalized.");
  // Leases may already be registered when progress finalization fails. Return them now, because the
  // ScanResult may be moved before the local scope guard runs.
  settlePreparedLeasesBeforeEarlyReturn();
  durableLeaseRecoveryRequested = true;
  return result;
}
result.directoriesCompleted = durableDirectoriesCompleted;
result.directoriesPending = durableDirectoriesPending;
result.directoriesSnapshotAuthoritative = true;
  scopeCount = 0;
  constexpr int candidateQueueMultiplier = 4;
  const std::size_t candidateQueueDescriptorLimit = qMax<std::size_t>(1, schedulerDescriptorLimit / 2);
const int maxQueuedDiscoveredCandidates = static_cast<int>(qMin<std::size_t>(
  candidateQueueDescriptorLimit,
  static_cast<std::size_t>(
    qMax(
      512,
      qMin(8192, maxInFlightCandidateValidations * candidateQueueMultiplier)))));
  candidateQueue.setCapacity(maxQueuedDiscoveredCandidates);
  candidateQueue.setProducerCount(rollingPreparedReplayOnly ? 0 : scopeCount);
  return std::nullopt;
}

std::optional<ScanResult> PipelineSlotRunner::drainDiscoveryQueueAndBarrier()
{
  preparedCacheSnapshotAvailable = static_cast<bool>(preparedCacheSnapshotPermit);
if (preparedCacheSnapshotAvailable)
{
  [[maybe_unused]] auto feederPhase = preparedFeederPhaseScope(
    RollingPreparedFeederPhase::HydrateScheduleRead);
  QElapsedTimer preparedCacheTimer;
  preparedCacheTimer.start();
  preparedCacheSnapshot.reserve(durableBatchCandidates.size());
  bool snapshotDeadlineExpired = false;
  // Don't spend the whole two-second readiness allowance on an optional speedup. If the snapshot is
  // slow, fall back to normal batch reads. Cancellation still returns the owned leases.
  if (!loadCachedEntriesForCandidates(
        durableBatchCandidates, &preparedCacheSnapshot, 250, &snapshotDeadlineExpired))
  {
    if (result.cancelled)
    {
      return commitCancelledRun();
    }
    return rollbackAndClose(result.errorMessage);
  }
  qCInfo(dedup::diagnostics::scan).noquote()
    << QStringLiteral(
         "rolling_prepared_cache_snapshot slot=%1 candidates=%2 cached=%3 bytes=%4 elapsed_ms=%5 complete=%6")
         .arg(operationResources != nullptr ? operationResources->rollingHeadSlotSequence : 0)
         .arg(durableBatchCandidates.size())
         .arg(preparedCacheSnapshot.size())
         .arg(preparedCacheSnapshotPermit.queuedMemoryBytes())
         .arg(preparedCacheTimer.elapsed())
         .arg(snapshotDeadlineExpired ? 0 : 1);
  durableBatchCandidates.clear();
  if (snapshotDeadlineExpired)
  {
    preparedCacheSnapshot.clear();
    preparedCacheSnapshot.squeeze();
    preparedCacheSnapshotPermit.release();
    preparedCacheSnapshotAvailable = false;
  }
}
maxInFlightReplayTasks = static_cast<std::size_t>(
  qMax(maxInFlightHashTasks, maxInFlightCandidateValidations));
rollingReplayPipeline =
  !cleanupScheduling
  && (preparingRollingSuccessor
      || (operationResources != nullptr
          && operationResources->rollingSuccessorReservationEnabled.load(
            std::memory_order_acquire)));
replayDescriptorCapacity =
  ScanWorker::boundedRollingReplayScratchDescriptorCapacity(
    schedulerDescriptorLimit, maxInFlightReplayTasks, rollingReplayPipeline);
const qsizetype desiredReplayBatchLimit = !cleanupScheduling && scanScopesByDeviceSlot.size() > 1
                                            ? qsizetype{512}
                                            : kCacheLookupBatchSize;
replayBatchLimit = qMax<qsizetype>(
  1, qMin<qsizetype>(desiredReplayBatchLimit, static_cast<qsizetype>(replayDescriptorCapacity)));
creditAwareDeduplicateReplay =
  !cleanupScheduling && scanScopesByDeviceSlot.size() > 1;
  replayValidationRefillLimit = replayBatchLimit;
if (rollingPreparedReplayOnly && preparedCacheSnapshotAvailable
    && scanScopesByDeviceSlot.size() == 1)
{
  const auto device = workScheduler->metadataAdmissionSnapshot(0);
  if (device.valid)
  {
    replayValidationRefillLimit = ScanWorker::boundedPreparedReplayRefillLimit(
      replayBatchLimit,
      maxInFlightCandidateValidations,
      qMax<qsizetype>(1, device.metadataValidationLimit));
  }
}
  discoveryProgressTimer.start();
DiscoveredCandidate candidate;
dedup::WorkScheduler::DescriptorLease candidateDescriptorLease;
while (true)
{
  const CandidateQueuePopResult popResult =
    candidateQueue.pop(&candidate, &candidateDescriptorLease, 50);
  if (popResult == CandidateQueuePopResult::Timeout)
  {
    if (!tryAdmitPendingTraversalScopes())
    {
      cancelScheduledWork();
      closeTraversalQueues();
      joinScopeEnumeration();
      return rollbackAndClose(result.errorMessage);
    }
    reportDiscoveryProgress(false);
    if (!serviceIdleControl())
    {
      if (!result.errorMessage.isEmpty())
      {
        joinScopeEnumeration();
        return rollbackAndClose(result.errorMessage);
      }
      if (result.cancelled)
      {
        break;
      }
    }
    continue;
  }
  if (popResult == CandidateQueuePopResult::Drained)
  {
    break;
  }

  qint64 spoolOffset = -1;
  if (!eligibilitySpool.append(candidate, &eligibilitySpoolError, &spoolOffset))
  {
    result.errorMessage = eligibilitySpoolError;
    closeTraversalQueues();
    joinScopeEnumeration();
    return rollbackAndClose(result.errorMessage);
  }
  if (request.observeEligibilityAppendForTesting)
  {
    request.observeEligibilityAppendForTesting(candidate.path);
  }
  // The descriptor and its locator are saved in the private spool now. Release its scheduler
  // admission before traversal continues.
  candidateDescriptorLease.release();
  if (!tryAdmitPendingTraversalScopes())
  {
    cancelScheduledWork();
    closeTraversalQueues();
    joinScopeEnumeration();
    return rollbackAndClose(result.errorMessage);
  }
  reportDiscoveryProgress(false);
}
reportDiscoveryProgress(true);

if (cancellationRequested())
{
  result.cancelled = true;
  beginCancellationMode();
}
if (!joinScopeEnumeration())
{
  return rollbackAndClose(result.errorMessage);
}
if (!result.errorMessage.isEmpty())
{
  return rollbackAndClose(result.errorMessage);
}
if (
  !result.cancelled && !rollingPreparedReplayOnly && !journalDeltaMode && durableFrontierDrained
  && completedScopeIndices.isEmpty() && !fallbackConsistencyStateEstablished
  && !rollingTerminalFinalizationPass)
{
  return rollbackAndClose(
    QStringLiteral("No included scope completed enumeration; the previous index was preserved."));
}
if (request.observeEligibilitySpoolUsageForTesting)
{
  request.observeEligibilitySpoolUsageForTesting(
    eligibilitySpool.recordCount(),
    eligibilitySpool.bytesWritten(),
    eligibilitySpool.segmentCount());
}
if (request.afterTraversalCompleteForTesting)
{
  request.afterTraversalCompleteForTesting();
}

// The first discovery hand-off yields before queuing the directory-finalization transaction, so the
// file lease gets into the writer FIFO first. Once the candidate queue and traversal workers have
// joined, apply that completion before asking the plan fence for an exact count. Otherwise the
// query sees a stale pending directory and the exact total waits until validation has drained.
const DurableDiscoveryProducer::ProducerSnapshot terminalProducerSnapshot =
  durableDiscoveryProducerOwner->snapshot();
if (
  !result.cancelled && !rollingPreparedReplayOnly && !journalDeltaMode
  && terminalProducerSnapshot.directoryEnumerationCompleted
  && terminalProducerSnapshot.committedFileCandidateCount == 0
  && !terminalProducerSnapshot.pendingDirectoryCompletion
  && !terminalProducerSnapshot.serviceRunning)
{
  if (!pumpDurableDiscovery(kEmptyDirectoryContinuationBudget, true))
  {
    if (result.cancelled || cancellationRequested())
    {
      result.cancelled = true;
      return commitCancelledRun();
    }
    return rollbackAndClose(
      result.errorMessage.isEmpty()
        ? QStringLiteral("The final discovery directory boundary could not be submitted.")
        : result.errorMessage);
  }
}
// Prepared replays the files Head reserved and never walks the filesystem. Log that separately so a
// slow producer isn't mistaken for Prepared startup.
logScanStage(rollingPreparedReplayOnly ? "prepared_replay_ready" : "traversal_barrier");

if (!result.cancelled && !rollingPreparedReplayOnly && cancellationRequested())
{
  result.cancelled = true;
  beginCancellationMode();
  return commitCancelledRun();
}

// `completedScopeIndices` lists the scopes covered by this take. A missing scope hasn't necessarily
// failed. Journal tombstones, moves across scopes and a volume fallback can all leave healthy
// scopes out, and the next reconciliation still needs their roots. Only the revalidation failures
// below drop a root handle.

QVector<int> invalidatedCompletedScopes;
if (operationResources != nullptr)
{
  if (
    operationResources->completedScopeLocatorRevalidationSnapshot.get()
      != authorizationSnapshot.get()
    || operationResources->completedScopeLocatorRevalidationEpoch != request.context.dataEpoch)
  {
    operationResources->completedScopeLocatorRevalidationSnapshot = authorizationSnapshot;
    operationResources->completedScopeLocatorRevalidationEpoch = request.context.dataEpoch;
    operationResources->completedScopeLocatorRevalidated.clear();
  }
}
for (const int scopeIndex : std::as_const(completedScopeIndices))
{
  if (
    operationResources != nullptr
    && operationResources->completedScopeLocatorRevalidated.contains(scopeIndex))
  {
    continue;
  }
  if (request.beforeScopeLocatorRevalidationForTesting)
  {
    request.beforeScopeLocatorRevalidationForTesting(scopeIndex);
  }
  dedup::ScopeAuthorizationOptions revalidationOptions;
  revalidationOptions.stopToken = scanStopToken;
  revalidationOptions.cancellationToken =
    scanControl == nullptr ? request.context.cancellationToken : nullptr;
  const dedup::BoundedScopeRevalidationResult revalidation =
    revalidateScanScope(std::move(revalidationOptions), authorizationSnapshot, scopeIndex,
                        u"post_traversal_included");
  if (revalidation.cancelled() || cancellationRequested())
  {
    result.cancelled = true;
    beginCancellationMode();
    break;
  }
  if (!revalidation.matches())
  {
    // Any result other than cancelled means this root couldn't be proven. Quarantine only this
    // scope. No candidate content is open yet, its staged candidates are ignored and its published
    // rows stay.
    invalidatedCompletedScopes.push_back(scopeIndex);
    if (operationResources != nullptr)
    {
      operationResources->completedScopeLocatorRevalidated.remove(scopeIndex);
    }
  }
  else if (operationResources != nullptr)
  {
    operationResources->completedScopeLocatorRevalidated.insert(scopeIndex);
  }
}
for (const int scopeIndex : invalidatedCompletedScopes)
{
  completedScopeIndices.remove(scopeIndex);
  if (operationResources != nullptr)
  {
    operationResources->completedEnumerationScopeIndices.remove(scopeIndex);
  }
  completedCandidateCount =
    qMax(0, completedCandidateCount - completedCandidateCounts.value(scopeIndex));
  completedCandidateCounts.remove(scopeIndex);
  result.skippedScopes = qMin(std::numeric_limits<int>::max(), result.skippedScopes + 1);
  everyAuthorizedScopeCompleted = false;
}
if (
  !result.cancelled && !journalDeltaMode && durableFrontierDrained
  && completedScopeIndices.isEmpty() && !fallbackConsistencyStateEstablished
  && !rollingTerminalFinalizationPass)
{
  return rollbackAndClose(QStringLiteral(
    "No included scope remained authorized after traversal; the previous index was preserved."));
}
if (operationResources != nullptr && !result.cancelled)
{
  operationResources->completedEnumerationScopeIndices.unite(completedScopeIndices);
}
if (!invalidatedCompletedScopes.isEmpty())
{
  std::vector<qsizetype> invalidatedScopeIndexes;
  invalidatedScopeIndexes.reserve(
    static_cast<std::size_t>(invalidatedCompletedScopes.size()));
  for (const int scopeIndex : std::as_const(invalidatedCompletedScopes))
  {
    invalidatedScopeIndexes.push_back(scopeIndex);
  }
  const bool retired = dedup::retireFailedIncludedScopeHandlesAfterTraversal(
    authorizationSnapshot, invalidatedScopeIndexes);
  if (request.observeFailedScopeHandleRetirementForTesting)
  {
    request.observeFailedScopeHandleRetirementForTesting(
      retired, authorizationSnapshot->retainedHandleReservation());
  }

  // These candidates were collected under a root proof that no longer matches. Keep the old rows
  // for later maintenance, but invalidate the count before a final boundary can publish it as
  // exact.
  try
  {
    const QString invalidationError =
      writeCoordinator
        ->submitCancellable(
          [sessionId = durableSession.sessionId](QSqlDatabase& writeDatabase) {
            if (!writeDatabase.transaction())
            {
              return writeDatabase.lastError().text();
            }
            QString error;
            if (!dedup::DurableScanState::invalidateDiscoveryCandidatePlan(
                  writeDatabase, sessionId, &error))
            {
              writeDatabase.rollback();
              return error;
            }
            if (!writeDatabase.commit())
            {
              const QString commitError = writeDatabase.lastError().text();
              writeDatabase.rollback();
              return commitError;
            }
            return QString{};
          },
          scanStopToken,
          DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
        .get();
    if (!invalidationError.isEmpty())
    {
      return rollbackAndClose(invalidationError);
    }
    clearInvalidatedCandidatePlanProgress();
  }
  catch (const DbWriteCoordinator::Cancelled&)
  {
    result.cancelled = true;
    beginCancellationMode();
    return commitCancelledRun();
  }
}

discoveryFallbackBarrierRevalidated =
  !result.cancelled && invalidatedCompletedScopes.isEmpty() && !journalDeltaMode;
// The producer has joined and every included root in this take was just revalidated. This is the
// earliest safe point for a non-journal fallback volume to publish its exact session-wide count
// while file validation continues.
if (
  !result.cancelled && invalidatedCompletedScopes.isEmpty() && !journalDeltaMode
  // Applies to new baselines and resumed non-journal consistency passes. The producer has joined
  // even when a rolling replay has no `completedScopeIndices` of its own. The database fence keeps
  // the plan open until all producers are done.
  && !candidatePlanClosed && !tryCloseCandidatePlan(true))
{
  return rollbackAndClose(result.errorMessage);
}
// Raw locators: the builder folds them itself and needs the configured case.
QStringList completedScopeLocators;
completedScopeLocators.reserve(completedScopeIndices.size());
for (int scopeIndex = 0; scopeIndex < scanScopes.size(); ++scopeIndex)
{
  if (completedScopeIndices.contains(scopeIndex))
  {
    completedScopeLocators.push_back(scanScopes.at(scopeIndex));
  }
}
  publicationScopeFilter = dedup::buildScopeLikeFilter(completedScopeLocators, u"dir.dir_path");
if (eligibilitySpool.recordCount() > std::numeric_limits<int>::max())
{
  return rollbackAndClose(QStringLiteral("Scan candidate count exceeds the supported limit."));
}
result.total = static_cast<int>(completedCandidateCount);
// Traversal has joined, so this is the last known candidate count for the take. Publish it before
// the scheduling packet. The outer operation marks the total exact only once all discovery/journal
// continuations are closed.
knownCandidatesForProgress.store(
  qMax<qint64>(0, durableCandidateCountForProgress.load(std::memory_order_acquire)),
  std::memory_order_release);
// The count is complete for this take, but the plan is exact only if the discovery fence has
// closed. Keep an earlier closed marker, because a repeated replay can't reopen a closed plan. The
// final publication checks the fence again before reporting the result.
if (!result.cancelled)
{
  emitProgress(
    request.schedulingMode == dedup::ScanSchedulingMode::Cleanup
      ? QStringLiteral("Preparing Cleanup schedule")
      : QStringLiteral("Preparing scan schedule"),
    result.processed,
    result.total);
}
  return std::nullopt;
}

}  // namespace scan_internal
