#include "ScanDiscoveryProducer.h"

#include "Diagnostics.h"
#include "FileIdentityQt.h"
#include "IntrinsicPathPolicy.h"
#include "PathUtils.h"
#include "ScanCandidate.h"
#include "ScanJournalReplay.h"
#include "ScanStagedMerge.h"
#include "WindowsLocator.h"

#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QScopeGuard>
#include <QtCore/QThread>
#include <QtCore/QUuid>
#include <QtSql/QSqlDatabase>
#include <algorithm>
#include <cmath>
#include <limits>
#include <ranges>
#include <utility>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace scan_internal {

qint64 nativeTimestampToMs(const dedup::NativeDirectoryTimestamp& timestamp)
{
  if (!timestamp.available())
  {
    return 0;
  }
  constexpr qint64 kMillisecondsPerSecond = 1000;
  if (
    timestamp.secondsSinceUnixEpoch > std::numeric_limits<qint64>::max() / kMillisecondsPerSecond
    || timestamp.secondsSinceUnixEpoch
         < std::numeric_limits<qint64>::min() / kMillisecondsPerSecond)
  {
    return 0;
  }
  return timestamp.secondsSinceUnixEpoch * kMillisecondsPerSecond
         + static_cast<qint64>(timestamp.nanoseconds / 1'000'000U);
}

dedup::CloudFileWorkerRequest cloudRequestForPath(
  const dedup::CloudFileOperation operation, const QString& path,
  const std::filesystem::path& relativePath, const dedup::PhysicalFileIdentity& identity,
  const std::optional<dedup::PhysicalFileIdentity>& parentIdentity, const QString& scope,
  const QStringList& exclusions, const QString& attemptToken)
{
  dedup::CloudFileWorkerRequest request;
  request.operation = operation;
  request.relativePath = nativePathToQString(relativePath);
  request.expectedIdentity = identity;
  request.expectedParentIdentity = parentIdentity;
  request.attemptToken = attemptToken;
  if (operation != dedup::CloudFileOperation::EnumerateDirectory)
    request.allowedMediaExtensions = {extensionViewForPath(path).toString().toLower()};
  for (const QString& excluded : exclusions)
  {
    if (dedup::pathContains(scope, excluded))
      request.excludedRelativePaths.push_back(QDir(scope).relativeFilePath(excluded));
  }
  return request;
}

void DurableDiscoveryHandleAdmissionGate::announceProducerDemand(const qsizetype requested) noexcept{
  if (requested <= 0)
  {
    return;
  }
  QMutexLocker locker(&m_state->mutex);
  m_state->pendingProducerDemand = qMax(m_state->pendingProducerDemand, requested);
}

DurableDiscoveryHandleAdmissionGate::Budget::AcquireResult DurableDiscoveryHandleAdmissionGate::tryAcquireProducer(
  const std::shared_ptr<Budget>& budget, const qsizetype requested) noexcept{
  if (!budget || requested <= 0)
  {
    return {Budget::AcquireOutcome::InvalidRequest, {}};
  }
  QMutexLocker locker(&m_state->mutex);
  // By now the previous producer lease has been released or its continuation detached. Don't carry
  // its headroom into the next directory admission.
  m_state->producerHeadroom = 0;
  m_state->pendingProducerDemand = requested;
  Budget::AcquireResult result = budget->tryAcquire(requested);
  if (result)
  {
    m_state->pendingProducerDemand = 0;
    m_state->producerHeadroom = requested;
  }
  return result;
}

DurableDiscoveryHandleAdmissionGate::Budget::AcquireResult DurableDiscoveryHandleAdmissionGate::tryAcquireCandidate(
  const std::shared_ptr<Budget>& budget,
  const qsizetype requested,
  CandidateToken* const tokenOut,
  CandidateBlockReason* const blockReason) noexcept{
  if (blockReason != nullptr)
  {
    *blockReason = CandidateBlockReason::None;
  }
  if (!budget || requested <= 0 || tokenOut == nullptr || *tokenOut)
  {
    return {Budget::AcquireOutcome::InvalidRequest, {}};
  }
  QMutexLocker locker(&m_state->mutex);
  if (m_state->pendingProducerDemand > 0)
  {
    if (blockReason != nullptr)
    {
      *blockReason = CandidateBlockReason::ProducerDemand;
    }
    return {Budget::AcquireOutcome::WouldBlock, {}};
  }

  // A candidate may borrow headroom only when no earlier candidate holds a reservation. A budget
  // for one candidate then stays usable after each release, but a queued burst has to leave room
  // for the full producer request.
  if (m_state->activeCandidateReservations > 0)
  {
    const Budget::Telemetry telemetry = budget->telemetry();
    const qsizetype available = telemetry.limit - telemetry.liveHandles;
    if (m_state->producerHeadroom > available
        || requested > available - m_state->producerHeadroom)
    {
      if (blockReason != nullptr)
      {
        *blockReason = CandidateBlockReason::ProducerHeadroom;
      }
      return {Budget::AcquireOutcome::WouldBlock, {}};
    }
  }
  Budget::AcquireResult result = budget->tryAcquire(requested);
  if (result)
  {
    try
    {
      const std::shared_ptr<State> state = m_state;
      *tokenOut = std::make_shared<DurableDiscoveryCandidateReservation>(state);
      ++m_state->activeCandidateReservations;
    }
    catch (...)
    {
      result.lease.release();
      result.outcome = Budget::AcquireOutcome::InvalidRequest;
    }
  }
  if (blockReason != nullptr
      && result.outcome == Budget::AcquireOutcome::WouldBlock)
  {
    *blockReason = CandidateBlockReason::PhysicalBudget;
  }
  return result;
}

bool DurableDiscoveryHandleAdmissionGate::producerDemandPending() const noexcept{
  QMutexLocker locker(&m_state->mutex);
  return m_state->pendingProducerDemand > 0;
}

bool DurableDiscoveryHandleAdmissionGate::clear() noexcept{
  QMutexLocker locker(&m_state->mutex);
  const bool changed = m_state->pendingProducerDemand > 0 || m_state->producerHeadroom > 0;
  m_state->pendingProducerDemand = 0;
  m_state->producerHeadroom = 0;
  return changed;
}

DurableDiscoveryWriterContext::DurableDiscoveryWriterContext(
  std::shared_ptr<DbWriteCoordinator> writer,
  const ScanRequest& request,
  const qint64 sessionId,
  const std::stop_token stopToken,
  const quint64 initialAppendSequence,
  std::shared_ptr<std::atomic_bool> cloudRediscoveryRequested,
  std::shared_ptr<SuccessfulFilePrunePump> successfulFilePruner): m_writer(std::move(writer)),
    m_inputs(std::make_shared<const Inputs>(Inputs{
      .sessionId = sessionId,
      .authorizationEpoch = request.context.dataEpoch,
      .databasePath = request.databasePath,
      .operationId = request.context.operationId,
      .stopToken = stopToken,
      .beforeLease = request.beforeDurableDirectoryLeaseForTesting,
      .beforeAppend = request.beforeDirectoryEnumerationAppendForTesting,
      .beforeFinish = request.beforeDirectoryEnumerationFinishForTesting,
      .storageFailure = request.directoryEnumerationStorageReserveFailureForTesting,
      .cloudRediscoveryRequested = std::move(cloudRediscoveryRequested),
      .successfulFilePruner = std::move(successfulFilePruner)})),
    m_submittedAppendSequence(initialAppendSequence),
    m_committedAppendSequence(
      std::make_shared<std::atomic<quint64>>(initialAppendSequence))
{}

bool DurableDiscoveryWriterContext::matches(
  const std::shared_ptr<DbWriteCoordinator>& writer,
  const ScanRequest& request,
  const qint64 sessionId,
  const std::stop_token stopToken) const noexcept{
  return m_writer == writer && m_inputs->sessionId == sessionId
    && m_inputs->authorizationEpoch == request.context.dataEpoch
    && m_inputs->databasePath == request.databasePath
    && m_inputs->operationId == request.context.operationId
    && m_inputs->stopToken == stopToken;
}

std::future<DurableDiscoveryDirectoryLeaseResult> DurableDiscoveryWriterContext::lease(
  const bool allowPrefetch,
  const qint64 maximumSpooledDiscoveryFiles) const{
  return m_writer->submitCancellable(
    [inputs = m_inputs, leaseToken = QUuid::createUuid().toRfc4122(),
     allowPrefetch, maximumSpooledDiscoveryFiles,
     queuedAt = SteadyClock::now()](QSqlDatabase& database) {
      const dedup::diagnostics::OperationScope operation(inputs->operationId);
      const auto startedAt = SteadyClock::now();
      if (inputs->beforeLease)
        inputs->beforeLease();
      DurableDiscoveryDirectoryLeaseResult outcome;
      outcome.directory = dedup::DurableScanState::leaseNextDirectory(
        database, inputs->sessionId, leaseToken, &outcome.error,
        &outcome.capacityReached, allowPrefetch, maximumSpooledDiscoveryFiles);
      const qint64 queuedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        startedAt - queuedAt).count();
      const qint64 workMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        SteadyClock::now() - startedAt).count();
      if (queuedMs >= 100 || workMs >= 100 || !outcome.error.isEmpty())
      {
        qCInfo(dedup::diagnostics::scan).noquote()
          << QStringLiteral("durable_directory_lease session=%1 prefetch=%2 queue_ms=%3 "
                            "work_ms=%4 acquired=%5 capacity=%6 failed=%7")
               .arg(inputs->sessionId).arg(allowPrefetch ? 1 : 0).arg(queuedMs).arg(workMs)
               .arg(outcome.directory.has_value() ? 1 : 0)
               .arg(outcome.capacityReached ? 1 : 0).arg(!outcome.error.isEmpty() ? 1 : 0);
      }
      return outcome;
    }, m_inputs->stopToken, DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion);
}

std::future<DurableDiscoveryEnumerationAppendResult> DurableDiscoveryWriterContext::append(
  dedup::DiscoveryDirectory directory,
  QVector<dedup::DiscoveryChildDirectory> children,
  QVector<dedup::DiscoveryFileCandidate> files,
  const QByteArray& cloudAttemptToken) const{
  std::scoped_lock submissionLock(m_submissionMutex);
  const quint64 appendSequence = ++m_submittedAppendSequence;
  return m_writer->submitCancellable(
    [inputs = m_inputs, directory = std::move(directory),
     children = std::move(children), files = std::move(files), appendSequence, cloudAttemptToken,
     committedSequence = m_committedAppendSequence](QSqlDatabase& database) {
      const dedup::diagnostics::OperationScope operation(inputs->operationId);
      DurableDiscoveryEnumerationAppendResult outcome;
      outcome.appendSequence = appendSequence;
      if (directory.sessionId != inputs->sessionId)
      {
        outcome.error = QStringLiteral("Discovery publication belongs to a different scan session.");
        return outcome;
      }
      if (!cloudAttemptToken.isEmpty())
      {
        const auto current = dedup::DurableScanState::cloudAttemptIsCurrent(
          database, dedup::CloudWorkKind::Directory, directory.sessionId,
          directory.id, cloudAttemptToken, &outcome.error);
        if (!current || !*current)
        {
          if (outcome.error.isEmpty())
            outcome.error = QStringLiteral("The cloud directory attempt was superseded.");
          return outcome;
        }
      }
      if (inputs->beforeAppend)
        inputs->beforeAppend(directory.id, children.size(), files.size());
      const qint64 rows = static_cast<qint64>(children.size())
        + static_cast<qint64>(files.size());
      if (inputs->storageFailure)
        outcome.error = inputs->storageFailure();
      if (!outcome.error.isEmpty()
          || !dedup::DurableScanState::maintainStorageReserve(
            inputs->databasePath, qMax<qint64>(64LL * 1024LL, rows * 4096LL),
            nullptr, &outcome.error))
      {
        outcome.storageBlocked = true;
        return outcome;
      }
      const bool appended = dedup::DurableScanState::appendDirectoryEnumerationChunk(
        database, directory, children, files, &outcome.error,
        &outcome.insertedCandidates, &outcome.insertedChildDirectories,
        &outcome.discoveredCandidatesAfterCommit);
      if (!appended && outcome.error.isEmpty())
        outcome.error = QStringLiteral("Discovery membership could not be committed.");
      if (appended)
      {
        committedSequence->store(appendSequence, std::memory_order_release);
      }
      return outcome;
    }, m_inputs->stopToken, DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion);
}

std::future<DurableDiscoveryProgressResult> DurableDiscoveryWriterContext::progress(
  const QStringList& enabledExclusions) const{
  std::scoped_lock submissionLock(m_submissionMutex);
  return m_writer->submitCancellable(
    [inputs = m_inputs, enabledExclusions,
     committedSequence = m_committedAppendSequence](QSqlDatabase& database) {
      DurableDiscoveryProgressResult result;
      result.progress = dedup::DurableScanState::progress(
        database, inputs->sessionId, &result.error, enabledExclusions);
      result.committedAppendSequence = committedSequence->load(std::memory_order_acquire);
      return result;
    }, m_inputs->stopToken, DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion);
}

std::future<DurableDiscoveryEnumerationFinishResult> DurableDiscoveryWriterContext::finish(
  dedup::DiscoveryDirectory directory,
  const bool containsInvalidEntries,
  const bool traversalIncomplete,
  const QByteArray& cloudAttemptToken,
  const QString& cloudDeferredReason,
  const bool cloudIdentityInvalidated) const{
  std::scoped_lock submissionLock(m_submissionMutex);
  const quint64 mutationSequence = ++m_submittedAppendSequence;
  return m_writer->submitCancellable(
    [inputs = m_inputs, directory = std::move(directory),
     containsInvalidEntries, traversalIncomplete, mutationSequence,
     cloudAttemptToken, cloudDeferredReason, cloudIdentityInvalidated,
     committedSequence = m_committedAppendSequence](QSqlDatabase& database) {
      const dedup::diagnostics::OperationScope operation(inputs->operationId);
      DurableDiscoveryEnumerationFinishResult outcome;
      outcome.mutationSequence = mutationSequence;
      if (directory.sessionId != inputs->sessionId)
      {
        outcome.error = QStringLiteral("Discovery completion belongs to a different scan session.");
        return outcome;
      }
      if (inputs->storageFailure)
        outcome.error = inputs->storageFailure();
      if (!outcome.error.isEmpty()
          || !dedup::DurableScanState::maintainStorageReserve(
            inputs->databasePath, 64LL * 1024LL, nullptr, &outcome.error))
      {
        outcome.storageBlocked = true;
        return outcome;
      }
      if (inputs->beforeFinish)
        inputs->beforeFinish();
      if (!cloudAttemptToken.isEmpty())
      {
        if (traversalIncomplete || !cloudDeferredReason.isEmpty() || cloudIdentityInvalidated)
        {
          const bool postponed = dedup::DurableScanState::postponeCloudAttempt(
            database, dedup::CloudWorkKind::Directory, directory.sessionId,
            directory.id, cloudAttemptToken,
            cloudDeferredReason.isEmpty()
              ? QStringLiteral("Cloud directory enumeration is temporarily unavailable.")
              : cloudDeferredReason, &outcome.error, 0, cloudIdentityInvalidated);
          if (postponed)
          {
            // Keep the old frontier and cached children until a safe Head restarts this scope and a
            // new traversal covers it. The saved marker survives a crash before this wake-up.
            if (cloudIdentityInvalidated && inputs->cloudRediscoveryRequested)
              inputs->cloudRediscoveryRequested->store(true, std::memory_order_release);
            outcome.traversalRetryScheduled = true;
            committedSequence->store(mutationSequence, std::memory_order_release);
          }
          else if (outcome.error.isEmpty())
            outcome.error = QStringLiteral("The cloud directory could not be postponed.");
          return outcome;
        }
        if (!dedup::DurableScanState::finishCloudAttempt(
              database, dedup::CloudWorkKind::Directory, directory.sessionId,
              directory.id, cloudAttemptToken, &outcome.error))
        {
          if (outcome.error.isEmpty())
            outcome.error = QStringLiteral("The cloud directory attempt was superseded.");
          return outcome;
        }
      }
      dedup::DirectoryEnumerationFinishResult finish;
      const bool finished = dedup::DurableScanState::finishDirectoryEnumeration(
        database, directory,
        traversalIncomplete
          ? dedup::DirectoryEnumerationOutcome::TraversalFailed
          : (containsInvalidEntries ? dedup::DirectoryEnumerationOutcome::InvalidEntries
                                    : dedup::DirectoryEnumerationOutcome::Complete),
        &outcome.error, &finish);
      if (!finished && outcome.error.isEmpty())
        outcome.error = QStringLiteral("Discovery completion could not be committed.");
      if (finished)
      {
        committedSequence->store(mutationSequence, std::memory_order_release);
        outcome.traversalRetryScheduled = finish.traversalRetryScheduled;
        if (inputs->successfulFilePruner)
          inputs->successfulFilePruner->completed(
            directory.sessionId, finish.completedDirectoryIds);
        if (finish.traversalRetryScheduled)
        {
          qCInfo(dedup::diagnostics::scan).noquote()
            << QStringLiteral(
                 "durable_directory_traversal_retry session=%1 scope=%2 path=%3 "
                 "attempt=%4/%5 requeued=%6")
                 .arg(directory.sessionId)
                 .arg(directory.scopeOrdinal)
                 .arg(directory.relativePath)
                 .arg(finish.traversalRetryAttempt)
                 .arg(dedup::kMaximumDirectoryTraversalRetries)
                 .arg(finish.requeuedImmediately ? 1 : 0);
        }
        else if (traversalIncomplete)
        {
          qCWarning(dedup::diagnostics::scan).noquote()
            << QStringLiteral(
                 "durable_directory_traversal_retries_exhausted session=%1 scope=%2 path=%3 "
                 "retries=%4")
                 .arg(directory.sessionId)
                 .arg(directory.scopeOrdinal)
                 .arg(directory.relativePath)
                 .arg(dedup::kMaximumDirectoryTraversalRetries);
        }
      }
      return outcome;
    }, m_inputs->stopToken, DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion);
}

std::future<QString> DurableDiscoveryWriterContext::beginCloudDirectory(
  const dedup::DiscoveryDirectory& directory, const QByteArray& token) const{
  return m_writer->submitCancellable(
    [directory, token](QSqlDatabase& database) {
      QString error;
      if (!dedup::DurableScanState::beginCloudAttempt(
            database, dedup::CloudWorkKind::Directory, directory.sessionId,
            directory.id, token, &error) && error.isEmpty())
        error = QStringLiteral("The cloud directory attempt could not be started.");
      return error;
    }, m_inputs->stopToken, DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion);
}

std::future<QString> DurableDiscoveryWriterContext::reject(
  dedup::DiscoveryDirectory directory,
  QString reason,
  std::optional<dedup::DirectoryIssueFailureDetails> details,
  quint64* mutationSequenceOut) const{
  std::scoped_lock submissionLock(m_submissionMutex);
  const quint64 mutationSequence = ++m_submittedAppendSequence;
  if (mutationSequenceOut != nullptr)
    *mutationSequenceOut = mutationSequence;
  return m_writer->submitCancellable(
    [inputs = m_inputs, directory = std::move(directory), reason = std::move(reason),
     details = std::move(details), mutationSequence,
     committedSequence = m_committedAppendSequence](QSqlDatabase& database) {
      const dedup::diagnostics::OperationScope operation(inputs->operationId);
      if (directory.sessionId != inputs->sessionId)
        return QStringLiteral("Discovery rejection belongs to a different scan session.");
      QString error;
      dedup::DirectoryCompletionDrainResult completion;
      const bool rejected = dedup::DurableScanState::rejectLeasedDirectory(
        database, directory, reason, details.value_or(dedup::DirectoryIssueFailureDetails{}),
        &error, &completion);
      if (rejected)
      {
        committedSequence->store(mutationSequence, std::memory_order_release);
        if (inputs->successfulFilePruner)
          inputs->successfulFilePruner->completed(directory.sessionId, completion.completedDirectoryIds);
      }
      return rejected ? QString{}
        : (error.isEmpty() ? QStringLiteral("Discovery rejection could not be committed.") : error);
    }, m_inputs->stopToken, DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion);
}

std::future<QString> DurableDiscoveryWriterContext::retireIntrinsic(
  dedup::DiscoveryDirectory directory, quint64* mutationSequenceOut) const{
  std::scoped_lock submissionLock(m_submissionMutex);
  const quint64 mutationSequence = ++m_submittedAppendSequence;
  if (mutationSequenceOut != nullptr)
    *mutationSequenceOut = mutationSequence;
  return m_writer->submitCancellable(
    [inputs = m_inputs, directory = std::move(directory), mutationSequence,
     committedSequence = m_committedAppendSequence](QSqlDatabase& database) {
      const dedup::diagnostics::OperationScope operation(inputs->operationId);
      if (directory.sessionId != inputs->sessionId)
        return QStringLiteral("Discovery retirement belongs to a different scan session.");
      QString error;
      const bool retired = dedup::DurableScanState::retireIntrinsicProtectedDirectory(
        database, directory, &error);
      if (retired)
      {
        committedSequence->store(mutationSequence, std::memory_order_release);
      }
      return retired ? QString{}
        : (error.isEmpty() ? QStringLiteral("Discovery retirement could not be committed.") : error);
    }, m_inputs->stopToken, DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion);
}

std::future<QString> DurableDiscoveryWriterContext::retireVanished(
  dedup::DiscoveryDirectory directory,
  dedup::DirectoryIssueFailureDetails details,
  quint64* mutationSequenceOut) const{
  std::scoped_lock submissionLock(m_submissionMutex);
  const quint64 mutationSequence = ++m_submittedAppendSequence;
  if (mutationSequenceOut != nullptr)
    *mutationSequenceOut = mutationSequence;
  return m_writer->submitCancellable(
    [inputs = m_inputs, directory = std::move(directory), details = std::move(details),
     mutationSequence, committedSequence = m_committedAppendSequence](QSqlDatabase& database) {
      const dedup::diagnostics::OperationScope operation(inputs->operationId);
      if (directory.sessionId != inputs->sessionId)
        return QStringLiteral("Discovery retirement belongs to a different scan session.");
      QString error;
      dedup::DirectoryCompletionDrainResult completion;
      const bool retired = dedup::DurableScanState::retireVanishedDirectory(
        database, directory, details, &error, &completion);
      if (retired)
      {
        committedSequence->store(mutationSequence, std::memory_order_release);
        if (inputs->successfulFilePruner)
          inputs->successfulFilePruner->completed(directory.sessionId, completion.completedDirectoryIds);
        qCInfo(dedup::diagnostics::scan).noquote()
          << QStringLiteral("durable_directory_vanished session=%1 scope=%2 path=%3")
               .arg(directory.sessionId)
               .arg(directory.scopeOrdinal)
               .arg(directory.relativePath);
      }
      return retired ? QString{}
        : (error.isEmpty() ? QStringLiteral("Discovery retirement could not be committed.") : error);
    }, m_inputs->stopToken, DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion);
}

std::future<QString> DurableDiscoveryWriterContext::requeueReplaced(
  dedup::DiscoveryDirectory directory,
  QByteArray observedFileId,
  quint64* mutationSequenceOut) const{
  std::scoped_lock submissionLock(m_submissionMutex);
  const quint64 mutationSequence = ++m_submittedAppendSequence;
  if (mutationSequenceOut != nullptr)
    *mutationSequenceOut = mutationSequence;
  return m_writer->submitCancellable(
    [inputs = m_inputs, directory = std::move(directory),
     observedFileId = std::move(observedFileId), mutationSequence,
     committedSequence = m_committedAppendSequence](QSqlDatabase& database) {
      const dedup::diagnostics::OperationScope operation(inputs->operationId);
      if (directory.sessionId != inputs->sessionId)
        return QStringLiteral("Discovery requeue belongs to a different scan session.");
      QString error;
      const bool requeued = dedup::DurableScanState::requeueReplacedDirectory(
        database, directory, observedFileId, &error);
      if (requeued)
      {
        committedSequence->store(mutationSequence, std::memory_order_release);
        qCInfo(dedup::diagnostics::scan).noquote()
          << QStringLiteral("durable_directory_replaced session=%1 scope=%2 path=%3 attempt=%4")
               .arg(directory.sessionId)
               .arg(directory.scopeOrdinal)
               .arg(directory.relativePath)
               .arg(directory.retryCount + 1);
      }
      return requeued ? QString{}
        : (error.isEmpty() ? QStringLiteral("Discovery requeue could not be committed.") : error);
    }, m_inputs->stopToken, DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion);
}

std::future<bool> DurableDiscoveryWriterContext::returnOutstandingLeases() const{
  // Runs on the same writer after every command already submitted. Don't pass the cancelled
  // admission token here, or a stopped producer could strand the leases this step has to return.
  return m_writer->submit([inputs = m_inputs](QSqlDatabase& database) {
    const dedup::diagnostics::OperationScope operation(inputs->operationId);
    QString error;
    return dedup::DurableScanState::returnOutstandingLeases(database, inputs->sessionId, &error);
  });
}

bool DurableDiscoveryContinuation::active() const noexcept{
  // A finished walker may have released its native handles while the saved completion is still
  // pending. Stay active until that is reaped, so the next pump goes to the completion path and
  // doesn't lease the same frontier again.
  return leasedDirectory.has_value()
    && (nativeAdvancePending.load(std::memory_order_acquire)
        || walker != nullptr || directoryEnumerationCompleted);
}

bool DurableDiscoveryContinuation::hasPendingWork() const noexcept{
  return active()
    || nativeAdvancePending.load(std::memory_order_acquire)
    || !pendingEnumerationWrites.empty()
    || pendingDirectoryCompletion.valid()
    || pendingDirectoryCompletionContext.has_value()
    || prefetchedDirectory.has_value()
    || pendingDirectoryLease.valid()
    || pendingDirectoryLeaseSessionId > 0
    || pendingDirectoryDisposition.valid()
    || pendingDirectoryDispositionContext.has_value()
    || directoryEnumerationCompleted
    || !childDirectories.isEmpty()
    || !fileCandidates.isEmpty();
}

bool DurableDiscoveryContinuation::nativeWorkInFlight() const noexcept{
  return nativeStreamAdmissionPending
    || nativeAdvancePending.load(std::memory_order_acquire)
    || (walker && (!walker->finished() || walker->hasQueuedBatches()));
}

void DurableDiscoveryContinuation::noteProgress(const qint64 amount) noexcept{
  if (amount <= 0)
  {
    return;
  }
  const quint64 increment = static_cast<quint64>(amount);
  progressRevision = increment > std::numeric_limits<quint64>::max() - progressRevision
                       ? std::numeric_limits<quint64>::max()
                       : progressRevision + increment;
}

void DurableDiscoveryContinuation::clearCurrentDirectory(){
  cloudAttemptToken.clear();
  cloudDeferredReason.clear();
  cloudIdentityInvalidated = false;
  directoryEnumerationCompleted = false;
  walker.reset();
  nativeStreamMemory.release();
  nativeStreamAdmissionPending = false;
  nativeAdvancePending = false;
  openedDirectory.reset();
  openedDirectoryHandleBudget.release();
  leasedDirectory.reset();
  childDirectories.clear();
  fileCandidates.clear();
  discoveryEnvelopeStartedAt.reset();
  enumerationContainsInvalidEntries = false;
  enumerationTraversalIncomplete = false;
  committedChildDirectoryCount = 0;
  committedFileCandidateCount = 0;
  scopeIndex = -1;
  isRootDirectory = false;
  relativeDirectory.clear();
  lexicalDirectory.clear();
}

bool DurableDiscoveryContinuation::releaseDormantNativeHandles() noexcept{
  // Don't let go of the walker while its last entries or an append transaction are pending. They
  // belong to the same directory and must be published before its completion record goes through
  // the writer FIFO.
  if (
    !directoryEnumerationCompleted || !childDirectories.isEmpty()
    || !fileCandidates.isEmpty() || !pendingEnumerationWrites.empty())
  {
    return false;
  }
  const bool hadNativeHandles =
    walker != nullptr || openedDirectory.has_value() || openedDirectoryHandleBudget;
  walker.reset();
  nativeStreamMemory.release();
  openedDirectory.reset();
  openedDirectoryHandleBudget.release();
  return hadNativeHandles;
}

void DurableDiscoveryContinuation::clear(){
  // Callers empty this queue before clearing a completed directory. Release the futures here
  // anyway, so the continuation owns all writer work when a cancel gets here.
  pendingEnumerationWrites.clear();
  pendingDirectoryCompletion = {};
  pendingDirectoryCompletionContext.reset();
  pendingDirectoryDisposition = {};
  pendingDirectoryDispositionContext.reset();
  prefetchedDirectory.reset();
  Q_ASSERT(!pendingDirectoryLease.valid());
  pendingDirectoryLeaseSessionId = 0;
  pendingDirectoryLeasePrefetch = false;
  pendingDirectoryLeasePrecedesCompletion = false;
  spoolBackpressureActive = false;
  clearCurrentDirectory();
}

DurableDiscoveryProducer::DurableDiscoveryProducer(Inputs inputs): m_inputs(std::make_shared<const Inputs>(std::move(inputs))),
    m_continuation(std::make_shared<DurableDiscoveryContinuation>())
{}

DurableDiscoveryProducer::~DurableDiscoveryProducer(){
  // After a successful run an admission thread can still be idle even though every directory lease
  // is finished. A jthread stop request alone can't wake its ordinary condition_variable wait.
  stopAndJoinServiceActor();
  stopAndJoinNativeAdvanceActor();
  stopAndJoinNativeAdmissionActor();
}

const DurableDiscoveryProducer::Inputs& DurableDiscoveryProducer::inputs() const noexcept{ return *m_inputs; }

bool DurableDiscoveryProducer::configureNativeInputs(NativeInputs inputs) noexcept{
  std::scoped_lock lock(m_nativeMutex);
  if (!m_identityFinalized.load(std::memory_order_acquire))
  {
    return false;
  }
  if (m_nativeInputs.has_value())
  {
    return true;
  }
  try
  {
    m_nativeInputs = std::move(inputs);
    return true;
  }
  catch (...)
  {
    return false;
  }
}

bool DurableDiscoveryProducer::configureNativeAdmissionInputs(
  NativeAdmissionInputs inputs) noexcept{
  std::scoped_lock lock(m_admissionMutex);
  if (m_admissionStopRequested.load(std::memory_order_acquire)
      || !m_identityFinalized.load(std::memory_order_acquire))
  {
    return false;
  }
  if (m_nativeAdmissionInputs.has_value())
  {
    return true;
  }
  try
  {
    m_nativeAdmissionInputs = std::move(inputs);
    return true;
  }
  catch (...)
  {
    return false;
  }
}

bool DurableDiscoveryProducer::configureServiceInputs(ServiceInputs inputs) noexcept{
  std::scoped_lock lock(m_serviceMutex);
  if (m_serviceStopRequested.load(std::memory_order_acquire)
      || !m_identityFinalized.load(std::memory_order_acquire))
  {
    return false;
  }
  if (m_serviceInputs.has_value())
  {
    return true;
  }
  try
  {
    m_serviceInputs = std::move(inputs);
    return true;
  }
  catch (...)
  {
    return false;
  }
}

void DurableDiscoveryProducer::syncNativeAdmissionPauseLocked() noexcept{
  if (!m_nativeAdmissionInputs.has_value() || !m_nativeAdmissionInputs->scanControl)
  {
    return;
  }
  if (m_nativeAdmissionInputs->scanControl->pauseRequested.load(
        std::memory_order_acquire))
  {
    // The shared operation pause still counts, even if an older local owner already released its
    // token during a Prepared handoff.
    m_admissionPauseRequested = true;
    return;
  }
  // Reopen the stream gate here, while the shared ScanControl says Resume. The code below drops the
  // old owner tokens, so releaseNativeAdmissionPause() won't find one to release and the native
  // producer would stay parked forever.
  {
    const std::scoped_lock pauseLock(*m_nativePauseMutex);
    m_nativePauseRequested->store(false, std::memory_order_release);
  }
  if (!m_admissionPauseRequested)
  {
    return;
  }
  m_admissionPauseRequested = false;
  m_admissionPauseTokenCount = 0;
  m_admissionActorPaused = false;
}

DurableDiscoveryProducer::NativeAdmissionEnqueueStatus DurableDiscoveryProducer::enqueueNativeAdmission(
  NativeAdmissionRequest request) noexcept{
  std::scoped_lock lock(m_admissionMutex);
  if (m_admissionStopRequested.load(std::memory_order_acquire))
  {
    return NativeAdmissionEnqueueStatus::Stopped;
  }
  syncNativeAdmissionPauseLocked();
  if (!m_nativeAdmissionInputs.has_value())
  {
    return NativeAdmissionEnqueueStatus::Failed;
  }
  if (m_admissionOutstanding >= 2)
  {
    return NativeAdmissionEnqueueStatus::Backpressure;
  }
  try
  {
    std::promise<NativeAdmissionResult> completion;
    std::future<NativeAdmissionResult> result = completion.get_future();
    m_admissionResults.emplace_back(std::move(result));
    try
    {
      m_admissionCommands.push_back(NativeAdmissionCommand{
        .request = std::move(request),
        .completion = std::move(completion)});
    }
    catch (...)
    {
      m_admissionResults.pop_back();
      throw;
    }
    ++m_admissionOutstanding;
    if (!m_admissionActor.joinable())
    {
      try
      {
        m_admissionActor = std::jthread(
          [this](std::stop_token stopToken) { admissionActorLoop(stopToken); });
      }
      catch (...)
      {
        // Thread creation can fail after the command and its result future are published. Roll both
        // back while still holding the admission mutex. Otherwise the next slot sees a producer
        // window that is always occupied and no actor to finish its future.
        if (!m_admissionCommands.empty())
        {
          m_admissionCommands.pop_back();
        }
        if (!m_admissionResults.empty())
        {
          m_admissionResults.pop_back();
        }
        if (m_admissionOutstanding > 0)
        {
          --m_admissionOutstanding;
        }
        return NativeAdmissionEnqueueStatus::Failed;
      }
    }
    m_admissionCondition.notify_one();
    return NativeAdmissionEnqueueStatus::Accepted;
  }
  catch (...)
  {
    return NativeAdmissionEnqueueStatus::Failed;
  }
}

DurableDiscoveryProducer::NativeAdmissionPoll DurableDiscoveryProducer::pollNativeAdmission(
  const bool waitForReady, const qint64 boundedWaitMs) noexcept{
  std::future<NativeAdmissionResult> resultFuture;
  {
    std::unique_lock lock(m_admissionMutex);
    if (m_admissionResults.empty())
    {
      return {};
    }
    std::future<NativeAdmissionResult>& pending = m_admissionResults.front();
    // Release the mailbox lock while waiting. The actor needs it to take this command off the
    // queue, so holding it would use up the whole timeout before work can start.
    const auto ready = [&]() {
      return pending.wait_for(std::chrono::milliseconds{0}) == std::future_status::ready;
    };
    if (!waitForReady && !ready()
        && !m_admissionCondition.wait_for(
          lock, std::chrono::milliseconds{boundedWaitMs}, ready))
    {
      return NativeAdmissionPoll{.status = NativeAdmissionStatus::Waiting};
    }
    resultFuture = std::move(pending);
    m_admissionResults.pop_front();
  }
  try
  {
    NativeAdmissionResult result = resultFuture.get();
    {
      std::scoped_lock lock(m_admissionMutex);
      if (m_admissionOutstanding > 0)
      {
        --m_admissionOutstanding;
      }
    }
    return NativeAdmissionPoll{.status = result.status, .result = std::move(result)};
  }
  catch (const std::exception& exception)
  {
    {
      std::scoped_lock lock(m_admissionMutex);
      if (m_admissionOutstanding > 0)
      {
        --m_admissionOutstanding;
      }
    }
    NativeAdmissionResult result;
    result.status = NativeAdmissionStatus::Failed;
    result.error = QString::fromUtf8(exception.what());
    return NativeAdmissionPoll{.status = result.status, .result = std::move(result)};
  }
  catch (...)
  {
    {
      std::scoped_lock lock(m_admissionMutex);
      if (m_admissionOutstanding > 0)
      {
        --m_admissionOutstanding;
      }
    }
    NativeAdmissionResult result;
    result.status = NativeAdmissionStatus::Failed;
    result.error = QStringLiteral("The native admission actor failed unexpectedly.");
    return NativeAdmissionPoll{.status = result.status, .result = std::move(result)};
  }
}

std::unique_ptr<DurableDiscoveryProducer::NativeAdvanceState> DurableDiscoveryProducer::takeNativeAdvanceState(){
  auto state = std::make_unique<NativeAdvanceState>();
  auto& continuation = *m_continuation;
  state->walker = std::move(continuation.walker);
  state->cloudBacked = !continuation.cloudAttemptToken.isEmpty();
  state->cloudDeferredReason = std::move(continuation.cloudDeferredReason);
  state->cloudIdentityInvalidated = continuation.cloudIdentityInvalidated;
  state->nativeStreamMemory = std::move(continuation.nativeStreamMemory);
  state->openedDirectory = std::move(continuation.openedDirectory);
  state->openedDirectoryHandleBudget =
    std::move(continuation.openedDirectoryHandleBudget);
  state->relativeDirectory = std::move(continuation.relativeDirectory);
  state->lexicalDirectory = continuation.lexicalDirectory;
  state->childDirectories = std::move(continuation.childDirectories);
  state->fileCandidates = std::move(continuation.fileCandidates);
  state->discoveryEnvelopeStartedAt = std::move(
    continuation.discoveryEnvelopeStartedAt);
  state->enumerationContainsInvalidEntries =
    continuation.enumerationContainsInvalidEntries;
  state->enumerationTraversalIncomplete =
    continuation.enumerationTraversalIncomplete;
  state->directoryEnumerationCompleted =
    continuation.directoryEnumerationCompleted;
  state->progressRevision = continuation.progressRevision;

  continuation.walker.reset();
  continuation.nativeStreamMemory.release();
  continuation.openedDirectory.reset();
  continuation.openedDirectoryHandleBudget.release();
  continuation.relativeDirectory.clear();
  continuation.childDirectories.clear();
  continuation.fileCandidates.clear();
  continuation.discoveryEnvelopeStartedAt.reset();
  continuation.enumerationContainsInvalidEntries = false;
  continuation.enumerationTraversalIncomplete = false;
  continuation.directoryEnumerationCompleted = false;
  return state;
}

void DurableDiscoveryProducer::restoreNativeAdvanceState(std::unique_ptr<NativeAdvanceState> state) noexcept{
  if (!state)
  {
    return;
  }
  auto& continuation = *m_continuation;
  continuation.walker = std::move(state->walker);
  continuation.cloudDeferredReason = std::move(state->cloudDeferredReason);
  continuation.cloudIdentityInvalidated = state->cloudIdentityInvalidated;
  continuation.nativeStreamMemory = std::move(state->nativeStreamMemory);
  continuation.openedDirectory = std::move(state->openedDirectory);
  continuation.openedDirectoryHandleBudget =
    std::move(state->openedDirectoryHandleBudget);
  continuation.relativeDirectory = std::move(state->relativeDirectory);
  continuation.childDirectories = std::move(state->childDirectories);
  continuation.fileCandidates = std::move(state->fileCandidates);
  continuation.discoveryEnvelopeStartedAt = std::move(
    state->discoveryEnvelopeStartedAt);
  continuation.enumerationContainsInvalidEntries =
    state->enumerationContainsInvalidEntries;
  continuation.enumerationTraversalIncomplete =
    state->enumerationTraversalIncomplete;
  continuation.directoryEnumerationCompleted =
    state->directoryEnumerationCompleted;
  continuation.progressRevision = state->progressRevision;
}

bool DurableDiscoveryProducer::enqueueNativeAdvance() noexcept{
  std::scoped_lock lock(m_nativeAdvanceMutex);
  if (m_nativeAdvanceStopRequested.load(std::memory_order_acquire)
      || !m_identityFinalized.load(std::memory_order_acquire)
      || !m_nativeInputs.has_value()
      || m_nativeAdvanceOutstanding)
  {
    return false;
  }
  std::unique_ptr<NativeAdvanceState> state;
  bool commandAdded = false;
  try
  {
    // Start the actor before detaching the continuation. If thread creation fails, the coordinator
    // still owns the whole state and no walker or descriptor lease is stranded.
    if (!m_nativeAdvanceActor.joinable())
    {
      m_nativeAdvanceActor = std::jthread(
        [this](std::stop_token stopToken) { nativeAdvanceActorLoop(stopToken); });
    }

    // Set this before moving any field out of the coordinator's shell. Telemetry and retirement
    // readers then take the pending path and never see a half-detached continuation.
    m_continuation->nativeAdvancePending = true;
    state = takeNativeAdvanceState();
    std::promise<NativeAdvanceResult> completion;
    std::future<NativeAdvanceResult> result = completion.get_future();
    m_nativeAdvanceResult.emplace(std::move(result));
    m_nativeAdvanceCommands.emplace_back();
    commandAdded = true;
    NativeAdvanceCommand& command = m_nativeAdvanceCommands.back();
    command.state = std::move(state);
    command.completion = std::move(completion);
    m_nativeAdvanceOutstanding = true;
    m_nativeAdvanceCondition.notify_one();
    return true;
  }
  catch (...)
  {
    if (commandAdded && !m_nativeAdvanceCommands.empty())
    {
      state = std::move(m_nativeAdvanceCommands.back().state);
      m_nativeAdvanceCommands.pop_back();
    }
    m_nativeAdvanceResult.reset();
    m_nativeAdvanceOutstanding = false;
    m_continuation->nativeAdvancePending = false;
    restoreNativeAdvanceState(std::move(state));
    return false;
  }
}

DurableDiscoveryProducer::NativeAdvancePoll DurableDiscoveryProducer::pollNativeAdvance(
  const bool waitForReady, const qint64 boundedWaitMs) noexcept{
  std::future<NativeAdvanceResult> resultFuture;
  {
    std::unique_lock lock(m_nativeAdvanceMutex);
    if (!m_nativeAdvanceResult.has_value())
    {
      return NativeAdvancePoll{.status = NativeAdvanceStatus::NotPending};
    }
    std::future<NativeAdvanceResult>& pending = *m_nativeAdvanceResult;
    const auto ready = [&]() {
      return pending.wait_for(std::chrono::milliseconds{0}) == std::future_status::ready;
    };
    if (!waitForReady && !ready()
        && !m_nativeAdvanceCondition.wait_for(
          lock, std::chrono::milliseconds{boundedWaitMs}, ready))
    {
      return NativeAdvancePoll{.status = NativeAdvanceStatus::Waiting};
    }
    resultFuture = std::move(pending);
    m_nativeAdvanceResult.reset();
  }
  try
  {
    NativeAdvanceResult result = resultFuture.get();
    {
      std::scoped_lock lock(m_nativeAdvanceMutex);
      m_nativeAdvanceOutstanding = false;
    }
    return NativeAdvancePoll{.status = result.status, .result = std::move(result)};
  }
  catch (const std::exception& exception)
  {
    {
      std::scoped_lock lock(m_nativeAdvanceMutex);
      m_nativeAdvanceOutstanding = false;
    }
    NativeAdvanceResult result;
    result.status = NativeAdvanceStatus::Failed;
    result.error = QString::fromUtf8(exception.what());
    return NativeAdvancePoll{.status = result.status, .result = std::move(result)};
  }
  catch (...)
  {
    {
      std::scoped_lock lock(m_nativeAdvanceMutex);
      m_nativeAdvanceOutstanding = false;
    }
    NativeAdvanceResult result;
    result.status = NativeAdvanceStatus::Failed;
    result.error = QStringLiteral("The native discovery actor failed unexpectedly.");
    return NativeAdvancePoll{.status = result.status, .result = std::move(result)};
  }
}

void DurableDiscoveryProducer::stopAndJoinNativeAdvanceActor() noexcept{
  {
    std::scoped_lock lock(m_nativeAdvanceMutex);
    m_nativeAdvanceStopRequested.store(true, std::memory_order_release);
  }
  m_nativeAdvanceActor.request_stop();
  m_nativeAdvanceCondition.notify_all();
  if (m_nativeAdvanceActor.joinable())
  {
#ifdef Q_OS_WIN
    // The stream provider may be blocked in a synchronous filesystem call. Interrupt it before
    // joining. Destroy its result only after the actor has returned, so the operation still owns
    // the native state.
    static_cast<void>(CancelSynchronousIo(m_nativeAdvanceActor.native_handle()));
#endif
    m_nativeAdvanceActor.join();
  }

  std::optional<std::future<NativeAdvanceResult>> result;
  std::deque<NativeAdvanceCommand> commands;
  {
    std::scoped_lock lock(m_nativeAdvanceMutex);
    result = std::move(m_nativeAdvanceResult);
    m_nativeAdvanceResult.reset();
    commands.swap(m_nativeAdvanceCommands);
    m_nativeAdvanceOutstanding = false;
  }
  // A command left in the queue owns its promise. Break it before waiting on the result future, or
  // a stopped actor could block teardown forever.
  commands.clear();
  if (result.has_value() && result->valid())
  {
    result->wait();
    try
    {
      static_cast<void>(result->get());
    }
    catch (...)
    {
    }
  }
  // The actor has been joined. Any detached state was either reaped by the caller or discarded by
  // terminal recovery.
  m_continuation->nativeAdvancePending = false;
}

void DurableDiscoveryProducer::nativeAdvanceActorLoop(const std::stop_token stopToken) noexcept{
#ifdef Q_OS_WIN
  if (::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL) == FALSE)
  {
    qCWarning(dedup::diagnostics::scheduler).noquote()
      << QStringLiteral("native producer actor below-normal priority failed native_error=%1")
           .arg(::GetLastError());
  }
#endif
  while (true)
  {
    NativeAdvanceCommand command;
    {
      std::unique_lock lock(m_nativeAdvanceMutex);
      m_nativeAdvanceCondition.wait(lock, [this, stopToken]() {
        return stopToken.stop_requested()
          || m_nativeAdvanceStopRequested.load(std::memory_order_acquire)
          || !m_nativeAdvanceCommands.empty();
      });
      if (m_nativeAdvanceCommands.empty()
          && (stopToken.stop_requested()
              || m_nativeAdvanceStopRequested.load(std::memory_order_acquire)))
      {
        return;
      }
      if (m_nativeAdvanceCommands.empty())
      {
        continue;
      }
      command = std::move(m_nativeAdvanceCommands.front());
      m_nativeAdvanceCommands.pop_front();
    }

    std::unique_ptr<NativeAdvanceState> state = std::move(command.state);
    NativeAdvanceResult result;
    if (stopToken.stop_requested()
        || m_nativeAdvanceStopRequested.load(std::memory_order_acquire))
    {
      result.status = NativeAdvanceStatus::Cancelled;
    }
    else if (!state)
    {
      result.status = NativeAdvanceStatus::Failed;
      result.error = QStringLiteral(
        "The native discovery actor received an empty continuation state.");
    }
    else
    {
      try
      {
        result = advanceNative(*state);
      }
      catch (const std::exception& exception)
      {
        result.status = NativeAdvanceStatus::Failed;
        result.error = QString::fromUtf8(exception.what());
      }
      catch (...)
      {
        result.status = NativeAdvanceStatus::Failed;
        result.error = QStringLiteral(
          "The native discovery actor failed unexpectedly.");
      }
    }
    result.sessionId = m_inputs->sessionId;
    result.authorizationEpoch = m_inputs->authorizationEpoch;
    result.state = std::move(state);
    try
    {
      command.completion.set_value(std::move(result));
    }
    catch (...)
    {
      // The coordinator owns the matching future. pollNativeAdvance() treats a broken promise as a
      // producer failure.
    }
    m_nativeAdvanceCondition.notify_all();
  }
}

void DurableDiscoveryProducer::stopAndJoinNativeAdmissionActor() noexcept{
  {
    std::scoped_lock lock(m_admissionMutex);
    m_admissionStopRequested.store(true, std::memory_order_release);
    m_admissionPauseRequested = false;
    m_admissionPauseTokenCount = 0;
    m_admissionActorPaused = false;
    m_admissionHandlePressure.store(false, std::memory_order_release);
  }
  m_admissionActor.request_stop();
  m_admissionCondition.notify_all();
  if (m_admissionActor.joinable())
  {
#ifdef Q_OS_WIN
    // A no-follow open can be blocked in a filesystem provider. Interrupt it before joining, and
    // keep its leases until the admission actor has returned.
    static_cast<void>(CancelSynchronousIo(m_admissionActor.native_handle()));
#endif
    m_admissionActor.join();
  }

  // The actor normally finishes every command before it returns. Drain the results anyway, so no
  // descriptor or handle lease is left owned only by a discarded future. Don't hold the mutex while
  // waiting or while destroying move-only results.
  std::deque<std::future<NativeAdmissionResult>> results;
  std::deque<NativeAdmissionCommand> commands;
  {
    std::scoped_lock lock(m_admissionMutex);
    results.swap(m_admissionResults);
    commands.swap(m_admissionCommands);
    m_admissionOutstanding = 0;
    m_nativeAdmissionInputs.reset();
  }
  // Break leftover promises before waiting on their futures. Once the actor has exited, a promise
  // in a queued command would keep its future pending forever.
  commands.clear();
  for (auto& result : results)
  {
    if (!result.valid())
    {
      continue;
    }
    result.wait();
    try
    {
      static_cast<void>(result.get());
    }
    catch (...)
    {
      // A broken promise has no native leases to release. The operation's terminal recovery handles
      // the directory lease.
    }
  }
}

bool DurableDiscoveryProducer::nativeAdmissionPending() const noexcept{
  std::scoped_lock lock(m_admissionMutex);
  return m_admissionOutstanding != 0
    || !m_admissionCommands.empty()
    || !m_admissionResults.empty();
}

bool DurableDiscoveryProducer::nativeAdvancePending() const noexcept{
  std::scoped_lock lock(m_nativeAdvanceMutex);
  return m_nativeAdvanceOutstanding
    || !m_nativeAdvanceCommands.empty()
    || m_nativeAdvanceResult.has_value();
}

bool DurableDiscoveryProducer::nativeAdmissionHandlePressure() const noexcept{
  return m_admissionHandlePressure.load(std::memory_order_acquire);
}

void DurableDiscoveryProducer::notifyNativeAdmissionWake() noexcept{
  {
    std::scoped_lock lock(m_admissionMutex);
    ++m_admissionWakeGeneration;
  }
  m_admissionCondition.notify_all();
}

quint64 DurableDiscoveryProducer::acquireNativeAdmissionPause() noexcept{
  quint64 token = 0;
  {
    std::scoped_lock lock(m_admissionMutex);
    syncNativeAdmissionPauseLocked();
    if (m_admissionPauseTokenCount >= m_admissionPauseTokens.size())
    {
      return 0;
    }
    ++m_admissionPauseGeneration;
    if (m_admissionPauseGeneration == 0)
    {
      ++m_admissionPauseGeneration;
    }
    token = m_admissionPauseGeneration;
    m_admissionPauseTokens[m_admissionPauseTokenCount++] = token;
    m_admissionPauseRequested = true;
  }
  m_admissionCondition.notify_all();
  return token;
}

void DurableDiscoveryProducer::releaseNativeAdmissionPause(const quint64 token) noexcept{
  if (token == 0)
  {
    return;
  }
  bool reopenNativeGate = false;
  {
    std::scoped_lock lock(m_admissionMutex);
    syncNativeAdmissionPauseLocked();
    for (std::size_t index = 0; index < m_admissionPauseTokenCount; ++index)
    {
      if (m_admissionPauseTokens[index] != token)
      {
        continue;
      }
      m_admissionPauseTokens[index] =
        m_admissionPauseTokens[m_admissionPauseTokenCount - 1];
      --m_admissionPauseTokenCount;
      if (m_admissionPauseTokenCount == 0)
      {
        // A local owner may leave after another pause handoff has acknowledged the shared pause.
        // Keep native admission closed until ScanControl itself resumes.
        m_admissionPauseRequested =
          m_nativeAdmissionInputs.has_value()
          && m_nativeAdmissionInputs->scanControl
          && m_nativeAdmissionInputs->scanControl->pauseRequested.load(
                std::memory_order_acquire);
        m_admissionActorPaused = false;
        reopenNativeGate = !m_admissionPauseRequested;
      }
      break;
    }
  }
  if (reopenNativeGate)
  {
    const std::scoped_lock pauseLock(*m_nativePauseMutex);
    m_nativePauseRequested->store(false, std::memory_order_release);
  }
  m_admissionCondition.notify_all();
}

DurableDiscoveryProducer::NativeAdmissionResult DurableDiscoveryProducer::admitNativeDirectory(
  NativeAdmissionRequest request) noexcept{
  m_admissionHandlePressure.store(false, std::memory_order_release);
  NativeAdmissionInputs inputs;
  {
    std::scoped_lock lock(m_admissionMutex);
    if (!m_nativeAdmissionInputs.has_value())
    {
      return NativeAdmissionResult{
        .status = NativeAdmissionStatus::Failed,
        .error = QStringLiteral("The durable producer has no admission inputs.")};
    }
    inputs = *m_nativeAdmissionInputs;
  }
  NativeAdmissionResult result;
  result.directory = std::move(request.directory);
  result.scopeIndex = request.scopeIndex;
  result.relativeDirectory = request.relativeDirectory;
  result.isRootDirectory = request.isRootDirectory;
  const auto cancelled = [&]() noexcept {
    return m_admissionStopRequested.load(std::memory_order_acquire)
      || inputs.stopToken.stop_requested()
      || (inputs.scanControl != nullptr
          && (inputs.scanControl->cancellationRequested()
              || inputs.scanControl->authorizationEpoch()
                   != m_inputs->authorizationEpoch))
      || (inputs.cancellationToken != nullptr
          && inputs.cancellationToken->load(std::memory_order_acquire));
  };
  if (cancelled())
  {
    result.status = NativeAdmissionStatus::Cancelled;
    return result;
  }
  if (inputs.observeAdmission)
  {
    try
    {
      inputs.observeAdmission(
        static_cast<qsizetype>(request.scopeIndex),
        result.directory ? result.directory->id : 0,
        m_inputs->authorizationEpoch);
    }
    catch (const std::exception& exception)
    {
      result.status = NativeAdmissionStatus::Failed;
      result.error = QString::fromUtf8(exception.what());
      return result;
    }
    catch (...)
    {
      result.status = NativeAdmissionStatus::Failed;
      result.error = QStringLiteral("The native admission observer failed unexpectedly.");
      return result;
    }
  }
  result.streamMaxBufferedEntries = std::max<std::size_t>(
    1, std::min<std::size_t>(4096, inputs.schedulerDescriptorLimit / 4));
  result.requestedHandleCount = static_cast<qsizetype>(
    (request.isRootDirectory ? 0 : dedup::authorizedPathHandleReservation(
      request.relativeDirectory))
    + dedup::NativeDirectoryWalker::AuthorizedTraversalHandleLeaseCount);
  result.openedHandleCount = request.isRootDirectory
    ? 0
    : dedup::authorizedPathHandleReservation(request.relativeDirectory);
  result.streamMaxBufferedBytes = 1;
  if (cancelled())
  {
    result.status = NativeAdmissionStatus::Cancelled;
    return result;
  }
  if (!inputs.authorizationSnapshot || !inputs.workScheduler
      || !inputs.operationHandleBudget || !inputs.discoveryHandleGate
      || request.scopeIndex < 0
      || request.scopeIndex
           >= static_cast<int>(inputs.authorizationSnapshot->authorizedScopes().size()))
  {
    result.status = NativeAdmissionStatus::Failed;
    result.error = QStringLiteral("The native admission context is incomplete.");
    return result;
  }
  const auto& scopeIdentity = inputs.authorizationSnapshot->authorizedScopes()
                                .at(request.scopeIndex).openedScope().identity;
  const bool cloudDirectory = result.directory->cloudBacked
    || dedup::isCloudFile(scopeIdentity.attributes, scopeIdentity.reparseTag);
  result.directory->cloudBacked = cloudDirectory;
  if (cloudDirectory)
  {
    // This process only duplicates the authorized root for the helper. Opening descendants and
    // starting cloud-backed traversal happens in the helper alone.
    result.requestedHandleCount = 1;
    result.openedHandleCount = 1;
  }

  try
  {
    const std::uint64_t nativeStreamReservationBytes = std::max<std::uint64_t>(
      1,
      std::min({
        inputs.traversalMemoryBytes,
        inputs.globalQueuedMemoryBytes / 4,
        inputs.perVolumeOutstandingBytes / 4}));
    result.streamMaxBufferedBytes = static_cast<std::size_t>(std::max<std::uint64_t>(
      1, nativeStreamReservationBytes / 2));
    auto nativeMemoryAdmission = inputs.workScheduler->tryReserveDescriptors({
      .scopeIndex = request.scopeIndex,
      .descriptorCount = 1,
      .queuedDescriptorBytes = nativeStreamReservationBytes});
    std::uint64_t adjustedReservationBytes = nativeStreamReservationBytes;
    while (nativeMemoryAdmission.outcome
             == dedup::WorkScheduler::DescriptorAcquireOutcome::InvalidRequest
           && adjustedReservationBytes > 4096)
    {
      adjustedReservationBytes /= 2;
      nativeMemoryAdmission = inputs.workScheduler->tryReserveDescriptors({
        .scopeIndex = request.scopeIndex,
        .descriptorCount = 1,
        .queuedDescriptorBytes = adjustedReservationBytes});
    }
    if (adjustedReservationBytes < 4096)
    {
      result.status = NativeAdmissionStatus::Failed;
      result.error = QStringLiteral(
        "The scan memory budget is too small for directory discovery.");
      return result;
    }
    result.streamMaxBufferedBytes = static_cast<std::size_t>(std::max<std::uint64_t>(
      1, adjustedReservationBytes / 2));
    if (!nativeMemoryAdmission)
    {
      if (nativeMemoryAdmission.outcome
          == dedup::WorkScheduler::DescriptorAcquireOutcome::WouldBlock)
      {
        result.status = NativeAdmissionStatus::Waiting;
        return result;
      }
      result.status = nativeMemoryAdmission.outcome
                        == dedup::WorkScheduler::DescriptorAcquireOutcome::Cancelled
                      ? NativeAdmissionStatus::Cancelled
                      : NativeAdmissionStatus::Failed;
      result.error = QStringLiteral("Directory discovery memory admission failed (%1).")
                       .arg(static_cast<int>(nativeMemoryAdmission.outcome));
      return result;
    }
    if (cancelled())
    {
      result.status = NativeAdmissionStatus::Cancelled;
      return result;
    }

    const auto telemetry = inputs.operationHandleBudget->telemetry();
    const qsizetype retained =
      inputs.authorizationSnapshot->retainedHandleReservation();
    if (result.requestedHandleCount <= 0 || retained > telemetry.limit
        || result.requestedHandleCount > telemetry.limit - retained)
    {
      result.status = NativeAdmissionStatus::RequestTooLarge;
      result.error = QStringLiteral(
        "Durable directory native-handle admission cannot make progress: "
        "reservation %1, authorized scope handles %2, limit %3.")
                       .arg(result.requestedHandleCount)
                       .arg(retained)
                       .arg(telemetry.limit);
      return result;
    }
    dedup::OperationHandleBudget::AcquireResult handleAdmission =
      inputs.discoveryHandleGate->tryAcquireProducer(
        inputs.operationHandleBudget, result.requestedHandleCount);
    if (!handleAdmission)
    {
      if (handleAdmission.outcome
          == dedup::OperationHandleBudget::AcquireOutcome::WouldBlock)
      {
        m_admissionHandlePressure.store(true, std::memory_order_release);
        result.status = NativeAdmissionStatus::Waiting;
        return result;
      }
      result.status = handleAdmission.outcome
                        == dedup::OperationHandleBudget::AcquireOutcome::Cancelled
                      ? NativeAdmissionStatus::Cancelled
                      : (handleAdmission.outcome
                           == dedup::OperationHandleBudget::AcquireOutcome::RequestTooLarge
                         ? NativeAdmissionStatus::RequestTooLarge
                         : NativeAdmissionStatus::Failed);
      result.error = QStringLiteral(
        "Durable directory native-handle admission failed (%1; requested=%2).")
                       .arg(static_cast<int>(handleAdmission.outcome))
                       .arg(result.requestedHandleCount);
      return result;
    }

    if (!cloudDirectory)
      result.walkerBudget = handleAdmission.lease.splitOff(
        dedup::NativeDirectoryWalker::AuthorizedTraversalHandleLeaseCount);
    result.openedDirectoryHandleBudget = std::move(handleAdmission.lease);
    if (!request.isRootDirectory && !cloudDirectory)
    {
      const dedup::AuthorizedScope& authorizedScope =
        inputs.authorizationSnapshot->authorizedScopes().at(request.scopeIndex);
      dedup::FileInspectionResult opened =
        dedup::inspectPhysicalDirectoryChildForTraversal(
          authorizedScope.openedScope(), request.relativeDirectory);
      if (inputs.observeInspection)
      {
        try
        {
          inputs.observeInspection(static_cast<bool>(opened));
        }
        catch (const std::exception& exception)
        {
          result.status = NativeAdmissionStatus::Failed;
          result.error = QString::fromUtf8(exception.what());
          return result;
        }
        catch (...)
        {
          result.status = NativeAdmissionStatus::Failed;
          result.error = QStringLiteral("The native inspection observer failed unexpectedly.");
          return result;
        }
      }
      // A cancelled native open (including CancelSynchronousIo errors) doesn't mean the directory
      // is inaccessible for good. Return its lease for resume and don't record an issue or
      // rejection.
      if (cancelled())
      {
        result.status = NativeAdmissionStatus::Cancelled;
        return result;
      }
      if (!opened)
      {
        const dedup::FileIdentityError identityError = opened.error();
        const QString reason = dedup::fileIdentityErrorDescription(identityError);
        result.status = NativeAdmissionStatus::Rejected;
        result.error = reason;
        result.issueDetails = dedup::DirectoryIssueFailureDetails{
          .failureCode = static_cast<int>(identityError.code),
          .failureOperation = static_cast<int>(identityError.operation),
          .nativeErrorDomain = static_cast<int>(identityError.nativeErrorDomain),
          .nativeError = identityError.nativeError,
          .detail = reason};
        result.vanished = dedup::isAuthoritativeMissingComponent(identityError)
                          && dedup::anchorHandleStillLive(authorizedScope.openedScope());
        return result;
      }
      if (dedup::nativeHandleCount(*opened)
          != result.requestedHandleCount
               - static_cast<qsizetype>(
                 dedup::NativeDirectoryWalker::AuthorizedTraversalHandleLeaseCount))
      {
        const QString reason = QStringLiteral(
          "Directory traversal proof failed: retained handle count changed.");
        result.status = NativeAdmissionStatus::Rejected;
        result.error = reason;
        result.issueDetails = dedup::DirectoryIssueFailureDetails{
          .failureCode = static_cast<int>(dedup::FileIdentityErrorCode::OpenFailed),
          .failureOperation = static_cast<int>(dedup::FileIdentityOperation::OpenRelative),
          .nativeErrorDomain = static_cast<int>(dedup::NativeErrorDomain::None),
          .nativeError = 0,
          .detail = reason};
        return result;
      }
      dedup::FileId128 expectedDirectoryId{};
      if (!dedup::fileIdFromBytes(result.directory->directoryFileId, &expectedDirectoryId)
          || opened->identity.fileId != expectedDirectoryId)
      {
        const QString reason = QStringLiteral(
          "The directory identity changed before enumeration.");
        result.status = NativeAdmissionStatus::Rejected;
        result.error = reason;
        result.issueDetails = dedup::DirectoryIssueFailureDetails{
          .failureCode = static_cast<int>(
            dedup::FileIdentityErrorCode::PathChangedDuringInspection),
          .failureOperation = static_cast<int>(dedup::FileIdentityOperation::OpenRelative),
          .nativeErrorDomain = static_cast<int>(dedup::NativeErrorDomain::None),
          .nativeError = 0,
          .detail = reason};
        result.replacementFileId = dedup::fileIdBytes(opened->identity.fileId);
        result.replaced =
          result.replacementFileId.size() == 16
          && result.directory->retryCount < dedup::kMaximumDirectoryReplacementRequeues;
        return result;
      }
      result.openedDirectory = std::move(*opened);
    }
    result.nativeStreamMemory = std::move(nativeMemoryAdmission.lease);
    m_admissionHandlePressure.store(false, std::memory_order_release);
    result.status = NativeAdmissionStatus::Acquired;
    return result;
  }
  catch (const std::exception& exception)
  {
    result.status = NativeAdmissionStatus::Failed;
    result.error = QString::fromUtf8(exception.what());
    return result;
  }
  catch (...)
  {
    result.status = NativeAdmissionStatus::Failed;
    result.error = QStringLiteral("The native admission actor failed unexpectedly.");
    return result;
  }
}

void DurableDiscoveryProducer::admissionActorLoop(const std::stop_token stopToken) noexcept{
#ifdef Q_OS_WIN
  // Native admission only feeds the scan. Run it below normal priority like the stream producer, so
  // a burst of directory opens can't push aside validation or the UI.
  if (::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL) == FALSE)
  {
    qCWarning(dedup::diagnostics::scheduler).noquote()
      << QStringLiteral("native admission actor below-normal priority failed native_error=%1")
           .arg(::GetLastError());
  }
#endif
  // Mailbox waits also have to notice a cancel that comes only through the context. A paused actor
  // may have no queued command to trigger another native check, and would then spin on the pause
  // gate until its owner is destroyed.
  const auto admissionCancelledLocked = [this, stopToken]() noexcept {
    return stopToken.stop_requested()
      || m_admissionStopRequested.load(std::memory_order_acquire)
      || (m_nativeAdmissionInputs.has_value()
          && (m_nativeAdmissionInputs->stopToken.stop_requested()
              || (m_nativeAdmissionInputs->scanControl
                  && m_nativeAdmissionInputs->scanControl->cancellationRequested())
              || (m_nativeAdmissionInputs->cancellationToken
                  && m_nativeAdmissionInputs->cancellationToken->load(
                       std::memory_order_acquire))));
  };
  const auto waitUntilAdmissionResumed = [&]() noexcept {
    std::unique_lock lock(m_admissionMutex);
    syncNativeAdmissionPauseLocked();
    if (!m_admissionPauseRequested)
    {
      return !(stopToken.stop_requested()
               || m_admissionStopRequested.load(std::memory_order_acquire)
               || (m_nativeAdmissionInputs.has_value()
                   && m_nativeAdmissionInputs->stopToken.stop_requested())
               || (m_nativeAdmissionInputs.has_value()
                   && m_nativeAdmissionInputs->scanControl
                   && m_nativeAdmissionInputs->scanControl->cancellationRequested())
               || (m_nativeAdmissionInputs.has_value()
                   && m_nativeAdmissionInputs->cancellationToken
                   && m_nativeAdmissionInputs->cancellationToken->load(
                        std::memory_order_acquire)));
    }
    m_admissionActorPaused = true;
    m_admissionCondition.notify_all();
    while (m_admissionPauseRequested)
    {
      m_admissionCondition.wait_for(
        lock,
        std::chrono::milliseconds{25},
        [this, stopToken]() {
          return stopToken.stop_requested()
            || m_admissionStopRequested.load(std::memory_order_acquire)
            || (m_nativeAdmissionInputs.has_value()
                && m_nativeAdmissionInputs->stopToken.stop_requested())
            || (m_nativeAdmissionInputs.has_value()
                && m_nativeAdmissionInputs->scanControl
                && m_nativeAdmissionInputs->scanControl->cancellationRequested())
            || (m_nativeAdmissionInputs.has_value()
                && m_nativeAdmissionInputs->cancellationToken
                && m_nativeAdmissionInputs->cancellationToken->load(
                     std::memory_order_acquire))
            || (m_nativeAdmissionInputs.has_value()
                && m_nativeAdmissionInputs->scanControl
                && !m_nativeAdmissionInputs->scanControl->pauseRequested.load(
                     std::memory_order_acquire))
            || !m_admissionPauseRequested;
        });
      syncNativeAdmissionPauseLocked();
      if (stopToken.stop_requested()
          || m_admissionStopRequested.load(std::memory_order_acquire)
          || (m_nativeAdmissionInputs.has_value()
              && m_nativeAdmissionInputs->stopToken.stop_requested())
          || (m_nativeAdmissionInputs.has_value()
              && m_nativeAdmissionInputs->scanControl
              && m_nativeAdmissionInputs->scanControl->cancellationRequested())
          || (m_nativeAdmissionInputs.has_value()
              && m_nativeAdmissionInputs->cancellationToken
              && m_nativeAdmissionInputs->cancellationToken->load(
                   std::memory_order_acquire)))
      {
        break;
      }
    }
    m_admissionActorPaused = false;
    m_admissionCondition.notify_all();
    return !(stopToken.stop_requested()
             || m_admissionStopRequested.load(std::memory_order_acquire)
             || (m_nativeAdmissionInputs.has_value()
                 && m_nativeAdmissionInputs->stopToken.stop_requested())
             || (m_nativeAdmissionInputs.has_value()
                 && m_nativeAdmissionInputs->scanControl
                 && m_nativeAdmissionInputs->scanControl->cancellationRequested())
             || (m_nativeAdmissionInputs.has_value()
                 && m_nativeAdmissionInputs->cancellationToken
                 && m_nativeAdmissionInputs->cancellationToken->load(
                      std::memory_order_acquire)));
  };
  while (true)
  {
    NativeAdmissionCommand command;
    {
      std::unique_lock lock(m_admissionMutex);
      syncNativeAdmissionPauseLocked();
      m_admissionCondition.wait_for(lock, std::chrono::milliseconds{25}, [&]() {
        return admissionCancelledLocked()
          || m_admissionPauseRequested
          || !m_admissionCommands.empty();
      });
      if (m_admissionPauseRequested)
      {
        m_admissionActorPaused = true;
        m_admissionCondition.notify_all();
        while (m_admissionPauseRequested)
        {
          m_admissionCondition.wait_for(
            lock,
            std::chrono::milliseconds{25},
            [this, stopToken]() {
              return stopToken.stop_requested()
                || m_admissionStopRequested.load(std::memory_order_acquire)
                || (m_nativeAdmissionInputs.has_value()
                    && m_nativeAdmissionInputs->stopToken.stop_requested())
                || (m_nativeAdmissionInputs.has_value()
                    && m_nativeAdmissionInputs->scanControl
                    && m_nativeAdmissionInputs->scanControl->cancellationRequested())
                || (m_nativeAdmissionInputs.has_value()
                    && m_nativeAdmissionInputs->cancellationToken
                    && m_nativeAdmissionInputs->cancellationToken->load(
                         std::memory_order_acquire))
                || (m_nativeAdmissionInputs.has_value()
                    && m_nativeAdmissionInputs->scanControl
                    && !m_nativeAdmissionInputs->scanControl->pauseRequested.load(
                         std::memory_order_acquire))
                || !m_admissionPauseRequested;
            });
          syncNativeAdmissionPauseLocked();
          if (stopToken.stop_requested()
              || m_admissionStopRequested.load(std::memory_order_acquire)
              || (m_nativeAdmissionInputs.has_value()
                  && m_nativeAdmissionInputs->stopToken.stop_requested())
              || (m_nativeAdmissionInputs.has_value()
                  && m_nativeAdmissionInputs->scanControl
                  && m_nativeAdmissionInputs->scanControl->cancellationRequested())
              || (m_nativeAdmissionInputs.has_value()
                  && m_nativeAdmissionInputs->cancellationToken
                  && m_nativeAdmissionInputs->cancellationToken->load(
                       std::memory_order_acquire)))
          {
            break;
          }
        }
        m_admissionActorPaused = false;
        m_admissionCondition.notify_all();
      }
      if (m_admissionCommands.empty() && admissionCancelledLocked())
      {
        return;
      }
      if (m_admissionCommands.empty())
      {
        continue;
      }
      command = std::move(m_admissionCommands.front());
      m_admissionCommands.pop_front();
    }
    NativeAdmissionResult result;
    if (!waitUntilAdmissionResumed())
    {
      result.status = NativeAdmissionStatus::Cancelled;
      result.directory = std::move(command.request.directory);
    }
    else
    {
      while (true)
      {
        if (!waitUntilAdmissionResumed())
        {
          result = NativeAdmissionResult{
            .status = NativeAdmissionStatus::Cancelled,
            .directory = std::move(command.request.directory)};
          break;
        }
        result = admitNativeDirectory(std::move(command.request));
        if (!waitUntilAdmissionResumed())
        {
          NativeAdmissionResult cancelled;
          cancelled.status = NativeAdmissionStatus::Cancelled;
          cancelled.directory = std::move(result.directory);
          cancelled.scopeIndex = result.scopeIndex;
          cancelled.relativeDirectory = std::move(result.relativeDirectory);
          cancelled.isRootDirectory = result.isRootDirectory;
          result = std::move(cancelled);
          break;
        }
        if (result.status != NativeAdmissionStatus::Waiting)
        {
          break;
        }
        if (!result.directory.has_value())
        {
          result.status = NativeAdmissionStatus::Failed;
          result.error = QStringLiteral(
            "The pending native admission lost its directory reservation.");
          break;
        }
        command.request.directory = std::move(*result.directory);
        // admitNativeDirectory takes the request by value on every retry, so restore the metadata
        // along with the saved row. Otherwise a child that waited once for memory or handles would
        // be retried with an empty relative path and could be taken for a root.
        command.request.scopeIndex = result.scopeIndex;
        command.request.relativeDirectory = result.relativeDirectory;
        command.request.isRootDirectory = result.isRootDirectory;
        std::unique_lock waitLock(m_admissionMutex);
        const quint64 observedWake = m_admissionWakeGeneration;
        m_admissionCondition.wait_for(
          waitLock,
          std::chrono::milliseconds{10},
          [this, stopToken, observedWake]() {
            return stopToken.stop_requested()
              || m_admissionStopRequested.load(std::memory_order_acquire)
              || m_admissionPauseRequested
              || m_admissionWakeGeneration != observedWake;
          });
        if (stopToken.stop_requested()
            || m_admissionStopRequested.load(std::memory_order_acquire))
        {
          result = NativeAdmissionResult{
            .status = NativeAdmissionStatus::Cancelled,
            .directory = std::move(command.request.directory)};
          break;
        }
      }
    }
    try
    {
      command.completion.set_value(std::move(result));
    }
    catch (...)
    {
      // The matching future is in m_admissionResults. A broken promise is better than keeping the
      // command loop alive while a caller waits for a result that never comes.
    }
    m_admissionCondition.notify_all();
  }
}

bool DurableDiscoveryProducer::attachCloudStream(
  dedup::DiscoveryDirectory directory, const int scopeIndex,
  const std::filesystem::path& relativeDirectory, const bool isRootDirectory,
  const std::filesystem::path& lexicalDirectory,
  dedup::OperationHandleBudget::Lease rootHandleBudget,
  dedup::WorkScheduler::DescriptorLease streamMemory,
  const std::size_t maxBufferedEntries, const std::size_t maxBufferedBytes,
  QString* error){
  try
  {
    NativeInputs inputs;
    {
      std::scoped_lock lock(m_nativeMutex);
      if (!m_nativeInputs)
        throw std::runtime_error("The cloud directory producer has no native inputs.");
      inputs = *m_nativeInputs;
    }
    auto& continuation = *m_continuation;
    if (continuation.active() || continuation.leasedDirectory || !continuation.writerContext)
      throw std::runtime_error("The cloud directory producer has no free writer continuation.");
    const auto& authorizedRoot =
      inputs.authorizationSnapshot->authorizedScopes().at(scopeIndex).openedScope();
    dedup::PhysicalFileIdentity identity = authorizedRoot.identity;
    if (!isRootDirectory
        && (!dedup::volumeSerialFromBytes(directory.volumeKey, &identity.volumeSerial)
            || !dedup::fileIdFromBytes(directory.directoryFileId, &identity.fileId)))
      throw std::runtime_error("The cloud directory has no durable physical identity.");
    const QString attempt = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const QByteArray token = attempt.toUtf8();
    const QString beginError = continuation.writerContext->beginCloudDirectory(directory, token).get();
    if (!beginError.isEmpty())
    {
      if (error) *error = beginError;
      return false;
    }
    auto request = cloudRequestForPath(
      dedup::CloudFileOperation::EnumerateDirectory, nativePathToQString(lexicalDirectory),
      isRootDirectory ? std::filesystem::path{} : relativeDirectory,
      identity, std::nullopt, inputs.scanScopes.at(scopeIndex),
      inputs.normalizedExcludedScopePrefixes, attempt);
    const quint64 epoch = m_inputs->authorizationEpoch;
    auto stream = std::make_unique<dedup::DirectoryDiscoveryStream>(
      authorizedRoot, std::move(request),
      [scanControl = inputs.scanControl, cancellation = inputs.cancellationToken, epoch]() {
        return (scanControl && (scanControl->cancellationRequested()
                                || scanControl->authorizationEpoch() != epoch))
          || (cancellation && cancellation->load(std::memory_order_acquire));
      },
      [scanControl = inputs.scanControl, pauseGate = m_nativePauseRequested]() {
        return (scanControl && scanControl->pauseRequested.load(std::memory_order_acquire))
          || (pauseGate && pauseGate->load(std::memory_order_acquire));
      }, maxBufferedEntries, maxBufferedBytes,
      m_nativePauseRequested, m_nativeActivity, m_nativePauseMutex);
    directory.cloudBacked = true;
    continuation.leasedDirectory = std::move(directory);
    continuation.cloudAttemptToken = token;
    continuation.cloudDeferredReason.clear();
    continuation.cloudIdentityInvalidated = false;
    continuation.scopeIndex = scopeIndex;
    continuation.relativeDirectory = relativeDirectory;
    continuation.isRootDirectory = isRootDirectory;
    continuation.lexicalDirectory = lexicalDirectory;
    continuation.openedDirectoryHandleBudget = std::move(rootHandleBudget);
    continuation.nativeStreamMemory = std::move(streamMemory);
    continuation.walker = std::move(stream);
    continuation.nativeStreamAdmissionPending = false;
    return true;
  }
  catch (const std::exception& exception)
  {
    if (error) *error = QString::fromUtf8(exception.what());
    return false;
  }
  catch (...)
  {
    if (error) *error = QStringLiteral("The cloud directory stream could not be started.");
    return false;
  }
}

bool DurableDiscoveryProducer::attachNativeStream(
  dedup::DiscoveryDirectory leasedDirectory,
  const int scopeIndex,
  std::filesystem::path relativeDirectory,
  const bool isRootDirectory,
  std::filesystem::path lexicalDirectory,
  std::optional<dedup::InspectedFile> openedDirectory,
  dedup::OperationHandleBudget::Lease openedDirectoryHandleBudget,
  dedup::WorkScheduler::DescriptorLease nativeStreamMemory,
  dedup::NativeDirectoryWalker::AuthorizedSession&& session,
  const std::size_t maxBufferedEntries,
  const std::size_t maxBufferedBytes,
  QString* error) noexcept{
  if (error != nullptr)
  {
    error->clear();
  }
  std::shared_ptr<ScanControl> scanControl;
  std::shared_ptr<std::atomic_bool> cancellationToken;
  {
    std::scoped_lock lock(m_nativeMutex);
    if (!m_nativeInputs.has_value())
    {
      if (error != nullptr)
      {
        *error = QStringLiteral("The durable producer has no native inputs.");
      }
      return false;
    }
    scanControl = m_nativeInputs->scanControl;
    cancellationToken = m_nativeInputs->cancellationToken;
  }
  auto& continuation = *m_continuation;
  if (continuation.active() || continuation.leasedDirectory.has_value())
  {
    if (error != nullptr)
    {
      *error = QStringLiteral("The durable producer already owns a native directory.");
    }
    return false;
  }
  try
  {
    const quint64 epoch = m_inputs->authorizationEpoch;
    const auto pauseGate = m_nativePauseRequested;
    const auto nativeActivity = m_nativeActivity;
    const auto pauseMutex = m_nativePauseMutex;
    std::unique_ptr<dedup::DirectoryDiscoveryStream> stream =
      std::make_unique<dedup::DirectoryDiscoveryStream>(
        std::move(session),
        [scanControl, cancellationToken, epoch]() {
          return scanControl
                   ? (scanControl->cancellationRequested()
                      || scanControl->authorizationEpoch() != epoch)
                   : (cancellationToken
                      && cancellationToken->load(std::memory_order_acquire));
        },
        [scanControl, pauseGate]() {
          return (scanControl
                  && scanControl->pauseRequested.load(std::memory_order_acquire))
            || (pauseGate && pauseGate->load(std::memory_order_acquire));
        },
        std::max<std::size_t>(1, maxBufferedEntries),
        std::max<std::size_t>(1, maxBufferedBytes),
        std::function<void()>{}, pauseGate, nativeActivity, pauseMutex);
    continuation.leasedDirectory = std::move(leasedDirectory);
    continuation.scopeIndex = scopeIndex;
    continuation.relativeDirectory = std::move(relativeDirectory);
    continuation.isRootDirectory = isRootDirectory;
    continuation.lexicalDirectory = std::move(lexicalDirectory);
    continuation.openedDirectory = std::move(openedDirectory);
    continuation.openedDirectoryHandleBudget = std::move(openedDirectoryHandleBudget);
    continuation.nativeStreamMemory = std::move(nativeStreamMemory);
    continuation.walker = std::move(stream);
    continuation.nativeStreamAdmissionPending = false;
    return true;
  }
  catch (const std::exception& exception)
  {
    if (error != nullptr)
    {
      *error = QString::fromUtf8(exception.what());
    }
    return false;
  }
  catch (...)
  {
    if (error != nullptr)
    {
      *error = QStringLiteral("The authorized discovery stream could not be started.");
    }
    return false;
  }
}

DurableDiscoveryProducer::NativeAdvanceResult DurableDiscoveryProducer::advanceNative(NativeAdvanceState& continuation){
  NativeInputs nativeInputs;
  {
    std::scoped_lock lock(m_nativeMutex);
    if (!m_nativeInputs.has_value())
    {
      return NativeAdvanceResult{
        .status = NativeAdvanceStatus::Failed,
        .error = QStringLiteral("The durable producer has no native inputs.")};
    }
    nativeInputs = *m_nativeInputs;
  }
  if (!continuation.walker)
  {
    return NativeAdvanceResult{
      .status = NativeAdvanceStatus::Failed,
      .error = QStringLiteral("The durable producer has no active native stream.")};
  }
  const auto cancelled = [&]() noexcept {
    return m_inputs->stopToken.stop_requested()
      || (nativeInputs.scanControl != nullptr
          && (nativeInputs.scanControl->cancellationRequested()
              || nativeInputs.scanControl->authorizationEpoch()
                   != m_inputs->authorizationEpoch))
      || (nativeInputs.cancellationToken != nullptr
          && nativeInputs.cancellationToken->load(std::memory_order_acquire));
  };
  if (cancelled())
  {
    return NativeAdvanceResult{.status = NativeAdvanceStatus::Cancelled};
  }

  std::optional<dedup::DirectoryDiscoveryStream::Batch> nativeBatch;
  try
  {
    nativeBatch = continuation.walker->tryTake();
  }
  catch (const std::exception& exception)
  {
    return NativeAdvanceResult{
      .status = NativeAdvanceStatus::Failed,
      .error = QString::fromUtf8(exception.what())};
  }
  catch (...)
  {
    return NativeAdvanceResult{
      .status = NativeAdvanceStatus::Failed,
      .error = QStringLiteral("The native discovery stream failed unexpectedly.")};
  }
  // Read the finished flag once, before the last empty tryTake(). FinishedWithoutBatch is only
  // valid in that order. Reading finished() again after an empty take is a TOCTOU race, because the
  // producer can publish its last batch and finish between the two reads.
  const bool finishedObserved =
    !nativeBatch.has_value() && continuation.walker->finished();
  if (finishedObserved)
  {
    // The stream publishes its last batch before it sets the finished flag. Check once more after
    // seeing the flag, so a valid last batch isn't turned into a false recovery error.
    try
    {
      nativeBatch = continuation.walker->tryTake();
    }
    catch (...)
    {
      return NativeAdvanceResult{
        .status = NativeAdvanceStatus::Failed,
        .error = QStringLiteral("The native discovery stream failed unexpectedly.")};
    }
  }
  if (!nativeBatch.has_value())
  {
    if (!finishedObserved)
    {
      return NativeAdvanceResult{.status = NativeAdvanceStatus::NoBatch};
    }
    const bool terminalConsumed = continuation.walker->terminalConsumed();
    qCWarning(dedup::diagnostics::scan).noquote()
      << QStringLiteral(
           "{\"event\":\"discovery_finished_without_batch\","
           "\"terminal_consumed\":%1,\"buffered_children\":%2,"
           "\"buffered_files\":%3,\"published_entries\":%4}")
           .arg(terminalConsumed ? QStringLiteral("true") : QStringLiteral("false"))
           .arg(continuation.childDirectories.size())
           .arg(continuation.fileCandidates.size())
           .arg(static_cast<qulonglong>(continuation.walker->publishedEntries()));
    if (terminalConsumed)
    {
      // An earlier quantum already consumed the end of the stream but didn't record completion.
      // Finish this as an incomplete traversal, the same way as a failed native walk, so the whole
      // scan doesn't fail.
      continuation.directoryEnumerationCompleted = true;
      continuation.enumerationTraversalIncomplete = true;
      return NativeAdvanceResult{.status = NativeAdvanceStatus::Batch};
    }
    return NativeAdvanceResult{.status = NativeAdvanceStatus::FinishedWithoutBatch};
  }
  if (!nativeBatch->error.isEmpty() && !continuation.cloudBacked)
  {
    return NativeAdvanceResult{
      .status = NativeAdvanceStatus::Failed,
      .error = nativeBatch->error};
  }

  qint64 skippedInvalidEntries = 0;
  qint64 refusedNames = 0;
  qint64 discoveredFiles = 0;
  qint64 entriesProcessed = 0;
  try
  {
    for (const dedup::NativeDirectoryEntry& entry : nativeBatch->entries)
    {
      if (entriesProcessed < std::numeric_limits<qint64>::max())
      {
        ++entriesProcessed;
      }
      if (cancelled() || (entry.isReparsePoint()
                         && !dedup::isCloudFile(entry.attributes, entry.reparseTag)))
      {
        continue;
      }
      const QString fullPath = nativePathToQString(
        continuation.cloudBacked ? continuation.lexicalDirectory / entry.relativePath
                                 : entry.path);
      // Parse once: the exclusion test and the database key both need the
      // same normalized locator, and parsing dominates per-entry cost.
      const auto locator = dedup::parseWindowsAbsoluteLocator(QStringView(fullPath));
      if (locator
          && (entry.isDirectory()
                ? lexicalDirectoryUnderAnyScope(
                    locator->lexical(), nativeInputs.normalizedExcludedScopePrefixes)
                : lexicalPathUnderAnyScope(
                    locator->lexical(), nativeInputs.normalizedExcludedScopePrefixes)))
      {
        continue;
      }
      const std::filesystem::path scopeRelative =
        continuation.relativeDirectory / entry.relativePath;
      const QString relativePath = nativePathToQString(scopeRelative);
      const std::optional<QByteArray> pathKey =
        locator ? std::optional<QByteArray>(locator->binaryKey()) : std::nullopt;
      const bool invalidatedForTesting =
        nativeInputs.invalidateEntry && nativeInputs.invalidateEntry(fullPath);
      if (!pathKey || !entry.identity.available || invalidatedForTesting)
      {
        continuation.enumerationContainsInvalidEntries = true;
        if (skippedInvalidEntries < std::numeric_limits<qint64>::max())
        {
          ++skippedInvalidEntries;
        }
        continue;
      }
      if (entry.isDirectory())
      {
        continuation.childDirectories.push_back(dedup::DiscoveryChildDirectory{
          .relativePath = relativePath,
          .relativePathKey = *pathKey,
          .volumeKey = dedup::volumeSerialBytes(entry.identity.volumeSerial),
          .directoryFileId = dedup::fileIdBytes(entry.identity.fileId),
          .cloudBacked = continuation.cloudBacked
            || dedup::isCloudFile(entry.attributes, entry.reparseTag),
        });
      }
      else
      {
        dedup::MediaType mediaType = dedup::MediaType::Photo;
        if (!classifyMediaPath(fullPath, nativeInputs.mediaMode, &mediaType))
        {
          continue;
        }
        if (!entry.parentIdentity.available)
        {
          continuation.enumerationContainsInvalidEntries = true;
          if (skippedInvalidEntries < std::numeric_limits<qint64>::max())
          {
            ++skippedInvalidEntries;
          }
          continue;
        }
        continuation.fileCandidates.push_back(dedup::DiscoveryFileCandidate{
          .relativePath = relativePath,
          .pathKey = *pathKey,
          .volumeSerial = dedup::volumeSerialBytes(entry.identity.volumeSerial),
          .fileId = dedup::fileIdBytes(entry.identity.fileId),
          .parentVolumeSerial = dedup::volumeSerialBytes(entry.parentIdentity.volumeSerial),
          .parentFileId = dedup::fileIdBytes(entry.parentIdentity.fileId),
          .mediaType = mediaType,
          .sizeBytes = static_cast<qint64>(qMin<std::uint64_t>(
            entry.size, static_cast<std::uint64_t>(std::numeric_limits<qint64>::max()))),
          .createdMs = nativeTimestampToMs(entry.creationTimeUtc),
          .modifiedMs = nativeTimestampToMs(entry.lastWriteTimeUtc),
          .accessedMs = nativeTimestampToMs(entry.lastAccessTimeUtc),
          .attributes = entry.attributes,
          .reparseTag = entry.reparseTag,
          .cloudBacked = continuation.cloudBacked
            || dedup::isCloudFile(entry.attributes, entry.reparseTag),
        });
        if (discoveredFiles < std::numeric_limits<qint64>::max())
        {
          ++discoveredFiles;
        }
      }
      if (!continuation.discoveryEnvelopeStartedAt.has_value())
      {
        continuation.discoveryEnvelopeStartedAt = SteadyClock::now();
      }
      if (nativeInputs.observeBufferedEntries)
      {
        nativeInputs.observeBufferedEntries(
          continuation.childDirectories.size() + continuation.fileCandidates.size());
      }
    }
  }
  catch (const std::exception& exception)
  {
    return NativeAdvanceResult{
      .status = NativeAdvanceStatus::Failed,
      .error = QString::fromUtf8(exception.what())};
  }
  catch (...)
  {
    return NativeAdvanceResult{
      .status = NativeAdvanceStatus::Failed,
      .error = QStringLiteral("The native discovery envelope could not be staged.")};
  }

  const bool cancelledAfterBatch = cancelled();
  if (continuation.cloudBacked && nativeBatch->cloudStatus.has_value()
      && *nativeBatch->cloudStatus != dedup::CloudFileStatus::Completed
      && !cancelledAfterBatch)
  {
    continuation.cloudDeferredReason = nativeBatch->error.isEmpty()
      ? QStringLiteral("Cloud directory enumeration is waiting for the provider.")
      : nativeBatch->error;
    continuation.cloudIdentityInvalidated =
      *nativeBatch->cloudStatus == dedup::CloudFileStatus::ConfirmedMissing
      || *nativeBatch->cloudStatus == dedup::CloudFileStatus::ConfirmedIdentityChange;
  }
  if (nativeBatch->advance.status
        != dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus::Yielded
      && !cancelledAfterBatch)
  {
    continuation.directoryEnumerationCompleted = true;
    continuation.enumerationTraversalIncomplete =
      nativeBatch->advance.status
      != dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus::Completed;
    // Names the walker refuses never reach a batch. Its counter covers the whole directory, so read
    // it once, from the last batch. Only report the number: marking the enumeration as invalid would
    // keep the session partial, and later scans would stop finding new files.
    refusedNames =
      static_cast<qint64>(nativeBatch->advance.statistics.invalidNameEntriesSkipped);
  }
  continuation.noteProgress(nativeBatch->advance.quantumEntries);
  if (!publish(Progress{
        .sessionId = m_inputs->sessionId,
        .authorizationEpoch = m_inputs->authorizationEpoch,
        .producerRevision = continuation.progressRevision,
        .directoryPath = nativePathToQString(continuation.lexicalDirectory),
        .nativeEntries = static_cast<qint64>(nativeBatch->advance.quantumEntries),
        .entriesProcessed = entriesProcessed,
        .skippedInvalidEntries = skippedInvalidEntries + refusedNames,
        .filesDiscovered = discoveredFiles,
        .containsInvalidEntries = skippedInvalidEntries > 0,
      .traversalIncomplete = continuation.enumerationTraversalIncomplete}))
  {
    return NativeAdvanceResult{
      .status = NativeAdvanceStatus::Failed,
      .error = QStringLiteral("The durable discovery producer event mailbox failed.")};
  }
  if (nativeInputs.observeNativeAdvance)
  {
    try
    {
      nativeInputs.observeNativeAdvance(
        static_cast<qint64>(nativeBatch->advance.quantumEntries),
        discoveredFiles,
        continuation.progressRevision);
    }
    catch (const std::exception& exception)
    {
      return NativeAdvanceResult{
        .status = NativeAdvanceStatus::Failed,
        .error = QString::fromUtf8(exception.what())};
    }
    catch (...)
    {
      return NativeAdvanceResult{
        .status = NativeAdvanceStatus::Failed,
        .error = QStringLiteral("The native discovery observer failed unexpectedly.")};
    }
  }
  return NativeAdvanceResult{
    .status = NativeAdvanceStatus::Batch,
    .advance = std::move(nativeBatch->advance)};
}

bool DurableDiscoveryProducer::finalizeSessionIdentity(
  const qint64 sessionId,
  const quint64 authorizationEpoch) noexcept{
  std::scoped_lock lock(m_mutex);
  if (m_identityFinalized.load(std::memory_order_acquire))
  {
    return m_inputs->sessionId == sessionId
      && m_inputs->authorizationEpoch == authorizationEpoch;
  }
  if (m_advancing || serviceRunning() || !m_events.empty() || m_continuation->hasPendingWork())
  {
    return false;
  }
  try
  {
    auto finalizedInputs = std::make_shared<Inputs>(*m_inputs);
    finalizedInputs->sessionId = sessionId;
    finalizedInputs->authorizationEpoch = authorizationEpoch;
    m_inputs = std::move(finalizedInputs);
    m_identityFinalized.store(true, std::memory_order_release);
    return true;
  }
  catch (...)
  {
    return false;
  }
}

std::shared_ptr<DurableDiscoveryContinuation> DurableDiscoveryProducer::continuationOwner() const noexcept{
  return m_continuation;
}

DurableDiscoveryContinuation& DurableDiscoveryProducer::continuation() noexcept{
  return *m_continuation;
}

const DurableDiscoveryContinuation& DurableDiscoveryProducer::continuation() const noexcept{
  return *m_continuation;
}

bool DurableDiscoveryProducer::bindWriterContext(
  std::shared_ptr<const DurableDiscoveryWriterContext> writerContext) noexcept{
  if (!writerContext)
  {
    return false;
  }
  std::scoped_lock lock(m_mutex);
  if (!m_identityFinalized.load(std::memory_order_acquire))
  {
    return false;
  }
  if (m_continuation->writerContext
      && m_continuation->writerContext != writerContext)
  {
    return false;
  }
  if (m_continuation->hasPendingWork()
      && !m_continuation->writerContext)
  {
    return false;
  }
  m_continuation->writerContext = std::move(writerContext);
  return true;
}

void DurableDiscoveryProducer::publishErrorEvent(const QString& message, const bool recoverLeases) noexcept{
  try
  {
    static_cast<void>(publish(Error{
      .sessionId = m_inputs->sessionId,
      .authorizationEpoch = m_inputs->authorizationEpoch,
      .message = message,
      .recoverLeases = recoverLeases}));
  }
  catch (...)
  {
  }
}

void DurableDiscoveryProducer::publishCancelledEvent() noexcept{
  try
  {
    static_cast<void>(publish(Cancelled{
      .sessionId = m_inputs->sessionId,
      .authorizationEpoch = m_inputs->authorizationEpoch}));
  }
  catch (...)
  {
  }
}

bool DurableDiscoveryProducer::enqueueDirectoryLease(
  const bool allowPrefetch,
  QString* error,
  bool* cancelled){
  if (error != nullptr)
  {
    error->clear();
  }
  if (cancelled != nullptr)
  {
    *cancelled = false;
  }
  auto& continuation = *m_continuation;
  if (continuation.pendingDirectoryLease.valid())
  {
    if (continuation.pendingDirectoryLeaseSessionId != m_inputs->sessionId)
    {
      if (error != nullptr)
      {
        *error = QStringLiteral("A pending directory lease belongs to another producer session.");
      }
      return false;
    }
    return true;
  }
  if (m_inputs->stopToken.stop_requested())
  {
    publishCancelledEvent();
    if (cancelled != nullptr)
    {
      *cancelled = true;
    }
    return false;
  }
  if (!continuation.writerContext)
  {
    const QString message = QStringLiteral("The durable discovery producer has no writer context.");
    publishErrorEvent(message, true);
    if (error != nullptr)
    {
      *error = message;
    }
    return false;
  }
  try
  {
    const qint64 spoolLimit = continuation.spoolBackpressureActive
      ? m_inputs->resumeSpooledDiscoveryFiles
      : m_inputs->maximumSpooledDiscoveryFiles;
    continuation.pendingDirectoryLeaseSessionId = m_inputs->sessionId;
    continuation.pendingDirectoryLeasePrefetch = allowPrefetch;
    continuation.pendingDirectoryLeasePrecedesCompletion = false;
    continuation.pendingDirectoryLease =
      continuation.writerContext->lease(allowPrefetch, spoolLimit);
    return true;
  }
  catch (const DbWriteCoordinator::Cancelled&)
  {
    continuation.pendingDirectoryLeaseSessionId = 0;
    continuation.pendingDirectoryLeasePrefetch = false;
    publishCancelledEvent();
    if (cancelled != nullptr)
    {
      *cancelled = true;
    }
    return false;
  }
  catch (const std::exception& exception)
  {
    continuation.pendingDirectoryLeaseSessionId = 0;
    continuation.pendingDirectoryLeasePrefetch = false;
    const QString message = QString::fromUtf8(exception.what());
    publishErrorEvent(
      message.isEmpty() ? QStringLiteral("The durable directory lease could not be submitted.")
                        : message,
      true);
    if (error != nullptr)
    {
      *error = message.isEmpty()
        ? QStringLiteral("The durable directory lease could not be submitted.")
        : message;
    }
    return false;
  }
  catch (...)
  {
    continuation.pendingDirectoryLeaseSessionId = 0;
    continuation.pendingDirectoryLeasePrefetch = false;
    const QString message = QStringLiteral("The durable directory lease could not be submitted.");
    publishErrorEvent(message, true);
    if (error != nullptr)
    {
      *error = message;
    }
    return false;
  }
}

DurableDiscoveryProducer::DirectoryLeasePoll DurableDiscoveryProducer::pollDirectoryLease(
  const bool waitForReady, const qint64 boundedWaitMs){
  DirectoryLeasePoll poll;
  auto& continuation = *m_continuation;
  if (!continuation.pendingDirectoryLease.valid())
  {
    return poll;
  }
  if (continuation.pendingDirectoryLeaseSessionId != m_inputs->sessionId)
  {
    poll.status = PollStatus::Failed;
    poll.error = QStringLiteral("A pending directory lease belongs to another producer session.");
    return poll;
  }
  if (!waitForReady
      && continuation.pendingDirectoryLease.wait_for(std::chrono::milliseconds{boundedWaitMs})
           != std::future_status::ready)
  {
    poll.status = PollStatus::Waiting;
    return poll;
  }
  try
  {
    const bool wasPrefetch = continuation.pendingDirectoryLeasePrefetch;
    const bool precededCompletion = continuation.pendingDirectoryLeasePrecedesCompletion;
    DurableDiscoveryDirectoryLeaseResult response =
      continuation.pendingDirectoryLease.get();
    continuation.pendingDirectoryLease = {};
    continuation.pendingDirectoryLeaseSessionId = 0;
    continuation.pendingDirectoryLeasePrefetch = false;
    continuation.pendingDirectoryLeasePrecedesCompletion = false;
    poll.status = PollStatus::Ready;
    poll.directory = std::move(response.directory);
    poll.error = std::move(response.error);
    poll.capacityReached = response.capacityReached;
    poll.precededCompletion = precededCompletion;
    if (wasPrefetch && poll.capacityReached)
    {
      continuation.spoolBackpressureActive = true;
    }
    else if (wasPrefetch && poll.directory.has_value())
    {
      continuation.spoolBackpressureActive = false;
    }
    if (!publish(DirectoryLeased{
          .sessionId = m_inputs->sessionId,
          .authorizationEpoch = m_inputs->authorizationEpoch,
          .prefetch = wasPrefetch,
          .capacityReached = poll.capacityReached,
          .directory = poll.directory}))
    {
      poll.status = PollStatus::Failed;
      poll.error = QStringLiteral("The durable discovery producer event mailbox failed.");
    }
    return poll;
  }
  catch (const DbWriteCoordinator::Cancelled&)
  {
    continuation.pendingDirectoryLease = {};
    continuation.pendingDirectoryLeaseSessionId = 0;
    continuation.pendingDirectoryLeasePrefetch = false;
    continuation.pendingDirectoryLeasePrecedesCompletion = false;
    publishCancelledEvent();
    poll.status = PollStatus::Cancelled;
    return poll;
  }
  catch (const std::exception& exception)
  {
    continuation.pendingDirectoryLease = {};
    continuation.pendingDirectoryLeaseSessionId = 0;
    continuation.pendingDirectoryLeasePrefetch = false;
    continuation.pendingDirectoryLeasePrecedesCompletion = false;
    poll.status = PollStatus::Failed;
    poll.error = QString::fromUtf8(exception.what());
    publishErrorEvent(poll.error, true);
    return poll;
  }
  catch (...)
  {
    continuation.pendingDirectoryLease = {};
    continuation.pendingDirectoryLeaseSessionId = 0;
    continuation.pendingDirectoryLeasePrefetch = false;
    continuation.pendingDirectoryLeasePrecedesCompletion = false;
    poll.status = PollStatus::Failed;
    poll.error = QStringLiteral("The durable directory lease could not be completed.");
    publishErrorEvent(poll.error, true);
    return poll;
  }
}

bool DurableDiscoveryProducer::waitForDirectoryLease(const qint64 waitMs) const{
  if (!m_continuation->pendingDirectoryLease.valid())
  {
    return true;
  }
  return m_continuation->pendingDirectoryLease.wait_for(
           std::chrono::milliseconds{qMax<qint64>(0, waitMs)})
    == std::future_status::ready;
}

DurableDiscoveryProducer::CommandResult DurableDiscoveryProducer::submitEnumerationChunk(const bool cancellationRequested){
  CommandResult command;
  auto& continuation = *m_continuation;
  if (cancellationRequested || m_inputs->stopToken.stop_requested())
  {
    continuation.childDirectories.clear();
    continuation.fileCandidates.clear();
    continuation.discoveryEnvelopeStartedAt.reset();
    publishCancelledEvent();
    command.status = PollStatus::Cancelled;
    return command;
  }
  if (continuation.childDirectories.isEmpty() && continuation.fileCandidates.isEmpty())
  {
    command.status = PollStatus::NotPending;
    continuation.discoveryEnvelopeStartedAt.reset();
    return command;
  }
  constexpr qsizetype kMaximumQueuedDiscoveryWrites = 2;
  if (continuation.pendingEnumerationWrites.size() >= kMaximumQueuedDiscoveryWrites)
  {
    command.status = PollStatus::Waiting;
    return command;
  }
  if (!continuation.leasedDirectory.has_value() || !continuation.writerContext)
  {
    command.status = PollStatus::Failed;
    command.error = QStringLiteral(
      "The durable discovery producer cannot append without an active directory writer.");
    return command;
  }
  QVector<dedup::DiscoveryChildDirectory> children =
    std::move(continuation.childDirectories);
  QVector<dedup::DiscoveryFileCandidate> files =
    std::move(continuation.fileCandidates);
  command.submittedFileCandidates = !files.isEmpty();
  continuation.childDirectories = {};
  continuation.fileCandidates = {};
  continuation.childDirectories.reserve(4'096);
  continuation.fileCandidates.reserve(4'096);
  try
  {
    // Reserve the deque node before submitting the writer command. If the allocation failed after
    // append() had returned a future, the continuation would lose track of that write.
    continuation.pendingEnumerationWrites.emplace_back();
    std::future<DurableDiscoveryEnumerationAppendResult> appendFuture =
      continuation.writerContext->append(
        *continuation.leasedDirectory, std::move(children), std::move(files),
        continuation.cloudAttemptToken);
    continuation.pendingEnumerationWrites.back() = std::move(appendFuture);
    continuation.discoveryEnvelopeStartedAt.reset();
    command.status = PollStatus::Ready;
    return command;
  }
  catch (const std::exception& exception)
  {
    if (!continuation.pendingEnumerationWrites.empty()
        && !continuation.pendingEnumerationWrites.back().valid())
    {
      continuation.pendingEnumerationWrites.pop_back();
    }
    command.status = PollStatus::Failed;
    command.error = QString::fromUtf8(exception.what());
    publishErrorEvent(command.error, true);
    return command;
  }
  catch (...)
  {
    if (!continuation.pendingEnumerationWrites.empty()
        && !continuation.pendingEnumerationWrites.back().valid())
    {
      continuation.pendingEnumerationWrites.pop_back();
    }
    command.status = PollStatus::Failed;
    command.error = QStringLiteral("The durable enumeration append could not be submitted.");
    publishErrorEvent(command.error, true);
    return command;
  }
}

void DurableDiscoveryProducer::waitForWriterProgress(const std::chrono::milliseconds bound){
  auto& continuation = *m_continuation;
  if (!continuation.pendingEnumerationWrites.empty()
      && continuation.pendingEnumerationWrites.front().valid())
  {
    static_cast<void>(continuation.pendingEnumerationWrites.front().wait_for(bound));
    return;
  }
  if (continuation.pendingDirectoryCompletion.valid())
  {
    static_cast<void>(continuation.pendingDirectoryCompletion.wait_for(bound));
    return;
  }
  std::this_thread::sleep_for(bound);
}

DurableDiscoveryProducer::EnumerationAppendPoll DurableDiscoveryProducer::pollEnumerationWrite(
  const bool forceWait, const qint64 boundedWaitMs){
  EnumerationAppendPoll poll;
  auto& continuation = *m_continuation;
  if (continuation.pendingEnumerationWrites.empty())
  {
    return poll;
  }
  if (!forceWait
      && continuation.pendingEnumerationWrites.front().wait_for(
           std::chrono::milliseconds{boundedWaitMs}) != std::future_status::ready)
  {
    poll.status = PollStatus::Waiting;
    return poll;
  }
  std::future<DurableDiscoveryEnumerationAppendResult> pending =
    std::move(continuation.pendingEnumerationWrites.front());
  continuation.pendingEnumerationWrites.pop_front();
  try
  {
    poll.result = pending.get();
    if (!poll.result.storageBlocked && poll.result.error.isEmpty())
    {
      const qint64 childCount = poll.result.insertedChildDirectories;
      const qint64 fileCount = poll.result.insertedCandidates;
      continuation.committedChildDirectoryCount = qMin<qint64>(
        std::numeric_limits<qint64>::max() - continuation.committedChildDirectoryCount,
        childCount) + continuation.committedChildDirectoryCount;
      continuation.committedFileCandidateCount = qMin<qint64>(
        std::numeric_limits<qint64>::max() - continuation.committedFileCandidateCount,
        fileCount) + continuation.committedFileCandidateCount;
      if (!publish(EnumerationAppended{
            .sessionId = m_inputs->sessionId,
            .authorizationEpoch = m_inputs->authorizationEpoch,
            .scopeIndex = continuation.scopeIndex,
            .insertedChildDirectories = childCount,
            .insertedCandidates = fileCount,
            .discoveredCandidatesAfterCommit =
              poll.result.discoveredCandidatesAfterCommit,
            .appendSequence = poll.result.appendSequence,
            .producerRevision = continuation.progressRevision}))
      {
        poll.status = PollStatus::Failed;
        poll.error = QStringLiteral("The durable discovery producer event mailbox failed.");
        return poll;
      }
    }
    poll.status = PollStatus::Ready;
    return poll;
  }
  catch (const DbWriteCoordinator::Cancelled&)
  {
    publishCancelledEvent();
    poll.status = PollStatus::Cancelled;
    return poll;
  }
  catch (const std::exception& exception)
  {
    poll.status = PollStatus::Failed;
    poll.error = QString::fromUtf8(exception.what());
    publishErrorEvent(poll.error, true);
    return poll;
  }
  catch (...)
  {
    poll.status = PollStatus::Failed;
    poll.error = QStringLiteral("The durable enumeration append could not be completed.");
    publishErrorEvent(poll.error, true);
    return poll;
  }
}

DurableDiscoveryProducer::CommandResult DurableDiscoveryProducer::queueDirectoryCompletion(
  const int scopeIndex,
  const bool containsInvalidEntries,
  const bool traversalIncomplete){
  CommandResult command;
  auto& continuation = *m_continuation;
  if (continuation.pendingDirectoryCompletion.valid())
  {
    command.status = PollStatus::Waiting;
    return command;
  }
  if (!continuation.pendingEnumerationWrites.empty()
      || !continuation.childDirectories.isEmpty()
      || !continuation.fileCandidates.isEmpty())
  {
    // Completion counts are a saved snapshot. Don't publish the finish until every append and
    // buffered envelope is acknowledged, even if the producer was woken separately.
    command.status = PollStatus::Waiting;
    return command;
  }
  if (!continuation.leasedDirectory.has_value() || !continuation.writerContext)
  {
    command.status = PollStatus::Failed;
    command.error = QStringLiteral(
      "The durable discovery producer cannot finish without an active directory writer.");
    return command;
  }
  try
  {
    continuation.pendingDirectoryCompletion = continuation.writerContext->finish(
      *continuation.leasedDirectory, containsInvalidEntries, traversalIncomplete,
      continuation.cloudAttemptToken, continuation.cloudDeferredReason,
      continuation.cloudIdentityInvalidated);
    // The writer is FIFO: a lease that was already submitted runs before this finish, so it can't
    // see the children this directory just published.
    continuation.pendingDirectoryLeasePrecedesCompletion =
      continuation.pendingDirectoryLease.valid();
    continuation.pendingDirectoryCompletionContext = DurableDirectoryCompletionContext{
      .scopeIndex = scopeIndex,
      .traversalIncomplete = traversalIncomplete,
      .committedChildDirectoryCount = continuation.committedChildDirectoryCount,
      .committedFileCandidateCount = continuation.committedFileCandidateCount,
      .detached = continuation.prefetchedDirectory.has_value()
        || continuation.pendingDirectoryLease.valid()};
    command.status = PollStatus::Ready;
    return command;
  }
  catch (const std::exception& exception)
  {
    command.status = PollStatus::Failed;
    command.error = QString::fromUtf8(exception.what());
    publishErrorEvent(command.error, true);
    return command;
  }
  catch (...)
  {
    command.status = PollStatus::Failed;
    command.error = QStringLiteral("The durable directory completion could not be submitted.");
    publishErrorEvent(command.error, true);
    return command;
  }
}

DurableDiscoveryProducer::DirectoryCompletionPoll DurableDiscoveryProducer::pollDirectoryCompletion(const qint64 waitMs){
  DirectoryCompletionPoll poll;
  auto& continuation = *m_continuation;
  if (!continuation.pendingDirectoryCompletionContext.has_value())
  {
    return poll;
  }
  if (!continuation.pendingDirectoryCompletion.valid())
  {
    continuation.pendingDirectoryCompletionContext.reset();
    poll.status = PollStatus::Completed;
    return poll;
  }
  if (waitMs >= 0
      && continuation.pendingDirectoryCompletion.wait_for(
           std::chrono::milliseconds{waitMs}) != std::future_status::ready)
  {
    poll.status = PollStatus::Waiting;
    return poll;
  }
  poll.context = *continuation.pendingDirectoryCompletionContext;
  try
  {
    poll.result = continuation.pendingDirectoryCompletion.get();
    continuation.pendingDirectoryCompletion = {};
    continuation.pendingDirectoryCompletionContext.reset();
    if (!poll.result.storageBlocked && poll.result.error.isEmpty())
    {
      // Every completion passes through here.  A walk failure queued for an
      // automatic retry is neither incomplete coverage nor a finished
      // directory, so every consumer sees it that way.
      if (poll.result.traversalRetryScheduled)
      {
        poll.context->traversalIncomplete = false;
        poll.context->traversalRetryScheduled = true;
      }
      const auto& context = *poll.context;
      if (!publish(DirectoryFinished{
            .sessionId = m_inputs->sessionId,
            .authorizationEpoch = m_inputs->authorizationEpoch,
            .scopeIndex = context.scopeIndex,
            .committedChildDirectories = context.committedChildDirectoryCount,
            .committedCandidates = context.committedFileCandidateCount,
            .traversalIncomplete = context.traversalIncomplete,
            .traversalRetryScheduled = context.traversalRetryScheduled,
            .mutationSequence = poll.result.mutationSequence}))
      {
        poll.status = PollStatus::Failed;
        poll.error = QStringLiteral("The durable discovery producer event mailbox failed.");
        return poll;
      }
    }
    poll.status = PollStatus::Completed;
    return poll;
  }
  catch (const DbWriteCoordinator::Cancelled&)
  {
    continuation.pendingDirectoryCompletion = {};
    continuation.pendingDirectoryCompletionContext.reset();
    publishCancelledEvent();
    poll.status = PollStatus::Cancelled;
    return poll;
  }
  catch (const std::exception& exception)
  {
    continuation.pendingDirectoryCompletion = {};
    continuation.pendingDirectoryCompletionContext.reset();
    poll.status = PollStatus::Failed;
    poll.error = QString::fromUtf8(exception.what());
    publishErrorEvent(poll.error, true);
    return poll;
  }
  catch (...)
  {
    continuation.pendingDirectoryCompletion = {};
    continuation.pendingDirectoryCompletionContext.reset();
    poll.status = PollStatus::Failed;
    poll.error = QStringLiteral("The durable directory completion could not be completed.");
    publishErrorEvent(poll.error, true);
    return poll;
  }
}

bool DurableDiscoveryProducer::enqueueService(const AdvanceRequest& request) noexcept{
  std::scoped_lock lock(m_serviceMutex);
  if (m_serviceStopRequested.load(std::memory_order_acquire)
      || !m_identityFinalized.load(std::memory_order_acquire)
      || !m_serviceInputs.has_value()
      || !m_continuation->writerContext
      || m_serviceOutstanding >= 2)
  {
    return false;
  }
  try
  {
    std::promise<ServiceResult> completion;
    std::future<ServiceResult> result = completion.get_future();
    m_serviceResults.emplace_back(std::move(result));
    try
    {
      m_serviceCommands.push_back(ServiceCommand{
        .request = request,
        .completion = std::move(completion)});
    }
    catch (...)
    {
      m_serviceResults.pop_back();
      throw;
    }
    ++m_serviceOutstanding;
    if (!m_serviceActor.joinable())
    {
      try
      {
        m_serviceActor = std::jthread(
          [this](std::stop_token stopToken) { serviceActorLoop(stopToken); });
      }
      catch (...)
      {
        m_serviceCommands.pop_back();
        m_serviceResults.pop_back();
        --m_serviceOutstanding;
        return false;
      }
    }
    m_serviceCondition.notify_one();
    return true;
  }
  catch (...)
  {
    return false;
  }
}

DurableDiscoveryProducer::ServicePoll DurableDiscoveryProducer::pollService(const bool waitForReady) noexcept{
  std::future<ServiceResult> resultFuture;
  {
    std::unique_lock lock(m_serviceMutex);
    if (m_serviceResults.empty())
    {
      return {};
    }
    std::future<ServiceResult>& pending = m_serviceResults.front();
    if (!waitForReady
        && pending.wait_for(std::chrono::milliseconds{0}) != std::future_status::ready)
    {
      return ServicePoll{.status = PollStatus::Waiting};
    }
    if (waitForReady
        // The completion wait must also let the actor dequeue its request.
        && !m_serviceCondition.wait_for(lock, std::chrono::milliseconds{2}, [&]() {
          return pending.wait_for(std::chrono::milliseconds{0}) == std::future_status::ready;
        }))
    {
      return ServicePoll{.status = PollStatus::Waiting};
    }
    resultFuture = std::move(pending);
    m_serviceResults.pop_front();
  }
  try
  {
    ServiceResult result = resultFuture.get();
    {
      std::scoped_lock lock(m_serviceMutex);
      if (m_serviceOutstanding > 0)
      {
        --m_serviceOutstanding;
      }
    }
    return ServicePoll{.status = PollStatus::Ready, .result = std::move(result)};
  }
  catch (const std::exception& exception)
  {
    {
      std::scoped_lock lock(m_serviceMutex);
      if (m_serviceOutstanding > 0)
      {
        --m_serviceOutstanding;
      }
    }
    ServiceResult result;
    result.status = ServiceStatus::Failed;
    result.sessionId = m_inputs->sessionId;
    result.authorizationEpoch = m_inputs->authorizationEpoch;
    result.error = QString::fromUtf8(exception.what());
    return ServicePoll{.status = PollStatus::Failed, .result = std::move(result)};
  }
  catch (...)
  {
    {
      std::scoped_lock lock(m_serviceMutex);
      if (m_serviceOutstanding > 0)
      {
        --m_serviceOutstanding;
      }
    }
    ServiceResult result;
    result.status = ServiceStatus::Failed;
    result.sessionId = m_inputs->sessionId;
    result.authorizationEpoch = m_inputs->authorizationEpoch;
    result.error = QStringLiteral("The durable discovery service actor failed unexpectedly.");
    return ServicePoll{.status = PollStatus::Failed, .result = std::move(result)};
  }
}

DurableDiscoveryProducer::ProducerSnapshot DurableDiscoveryProducer::snapshot() const noexcept{
  ProducerSnapshot result;
  {
    std::scoped_lock lock(m_snapshotMutex);
    result = m_snapshot;
  }
  {
    std::scoped_lock lock(m_serviceMutex);
    result.hasPendingWork = result.hasPendingWork || m_serviceOutstanding != 0
      || !m_serviceCommands.empty() || m_serviceRunning;
    result.serviceRunning = m_serviceRunning;
  }
  {
    std::scoped_lock lock(m_mutex);
    result.hasPendingWork = result.hasPendingWork
      || m_advancing || !m_events.empty() || m_mailboxFailure || m_eventContractFailure;
  }
  result.nativeAdvancePending = result.nativeAdvancePending || nativeAdvancePending();
  result.nativeAdmissionPending = result.nativeAdmissionPending || nativeAdmissionPending();
  return result;
}

bool DurableDiscoveryProducer::serviceRunning() const noexcept{
  std::scoped_lock lock(m_serviceMutex);
  return m_serviceRunning || m_serviceOutstanding != 0;
}

bool DurableDiscoveryProducer::pauseBoundaryQuiescent() const noexcept{
  {
    // The stream and the coordinator share this mutex with the native activity claim. Closing the
    // gate under it keeps a new native quantum, or its last queue push, from starting after the
    // quiescence check.
    const std::scoped_lock pauseLock(*m_nativePauseMutex);
    m_nativePauseRequested->store(true, std::memory_order_release);
    if (m_nativeActivity->load(std::memory_order_acquire) == 1)
    {
      return false;
    }
  }
  {
    std::scoped_lock lock(m_serviceMutex);
    // An outstanding result may already be ready and only waiting for the coordinator to poll it.
    // The actor can still enumerate only if a command is running or queued.
    if (m_serviceRunning || !m_serviceCommands.empty())
    {
      return false;
    }
  }
  {
    std::scoped_lock lock(m_nativeAdvanceMutex);
    if (m_nativeAdvanceOutstanding
        && (!m_nativeAdvanceResult.has_value()
            || m_nativeAdvanceResult->wait_for(std::chrono::milliseconds{0})
                 != std::future_status::ready))
    {
      return false;
    }
  }
  // Native admission opens directories and checks their identity separately from the walker actor.
  // A pause may acknowledge a ready result, which the coordinator can reap on resume, but never
  // while a command or an unresolved admission future can still open a directory.
  {
    std::scoped_lock admissionLock(m_admissionMutex);
    // A request blocked by pressure may keep its directory ticket while validation is paused. Once
    // the actor is in its pause gate it can't open or retry a directory, so leave its future for
    // resume. Waiting for it would deadlock on a permit that paused validation won't release.
    if (m_admissionPauseRequested && m_admissionActorPaused)
    {
      return true;
    }
    if (!m_admissionCommands.empty())
    {
      return false;
    }
    for (const std::future<NativeAdmissionResult>& admissionResult : m_admissionResults)
    {
      if (!admissionResult.valid()
          || admissionResult.wait_for(std::chrono::milliseconds{0})
               != std::future_status::ready)
      {
        return false;
      }
    }
    if (m_admissionOutstanding != 0 && m_admissionResults.empty())
    {
      // pollNativeAdmission() may hold the future outside the mailbox lock for a moment. Say no for
      // now. The next pause check will see the finished result.
      return false;
    }
  }
  return true;
}

void DurableDiscoveryProducer::stopAndJoinServiceActor() noexcept{
  {
    std::scoped_lock lock(m_serviceMutex);
    m_serviceStopRequested.store(true, std::memory_order_release);
  }
  m_serviceCondition.notify_all();
  if (m_serviceActor.joinable())
  {
    m_serviceActor.request_stop();
    m_serviceActor.join();
  }

  std::deque<std::future<ServiceResult>> results;
  std::deque<ServiceCommand> commands;
  {
    std::scoped_lock lock(m_serviceMutex);
    results.swap(m_serviceResults);
    commands.swap(m_serviceCommands);
    m_serviceOutstanding = 0;
    m_serviceRunning = false;
    m_serviceInputs.reset();
  }
  commands.clear();
  for (auto& result : results)
  {
    if (!result.valid())
    {
      continue;
    }
    result.wait();
    try
    {
      static_cast<void>(result.get());
    }
    catch (...)
    {
    }
  }
}

DurableDiscoveryProducer::AdvanceGuard DurableDiscoveryProducer::beginAdvance(const AdvanceRequest& request) noexcept{
  std::scoped_lock lock(m_mutex);
  if (m_mailboxFailure)
  {
    return AdvanceGuard(nullptr, 0, true);
  }
  if (m_advancing)
  {
    return {};
  }
  m_advancing = true;
  const quint64 sequence = ++m_advanceSequence;
  if (!publishLocked(AdvanceStarted{.sequence = sequence, .request = request}))
  {
    // The initial event is part of the same admission step as the advance. If the mailbox has
    // already failed, don't leave the producer looking busy.
    m_advancing = false;
    return AdvanceGuard(nullptr, sequence, true);
  }
  return AdvanceGuard(this, sequence);
}

bool DurableDiscoveryProducer::advancing() const noexcept{
  bool directAdvancing = false;
  {
    std::scoped_lock lock(m_mutex);
    directAdvancing = m_advancing;
  }
  std::scoped_lock lock(m_serviceMutex);
  // A completed promise counts against mailbox capacity until the coordinator polls it, but it
  // isn't a running advance. Reporting it as active would keep writer-wait callbacks from polling
  // the result that clears the ticket.
  return directAdvancing || m_serviceRunning || !m_serviceCommands.empty();
}

bool DurableDiscoveryProducer::publish(EventPayload payload) noexcept{
  std::scoped_lock lock(m_mutex);
  return publishLocked(std::move(payload));
}

bool DurableDiscoveryProducer::mailboxFailed() const noexcept{
  std::scoped_lock lock(m_mutex);
  return m_mailboxFailure;
}

std::deque<DurableDiscoveryProducer::Event> DurableDiscoveryProducer::takeEvents() noexcept{
  std::scoped_lock lock(m_mutex);
  std::deque<Event> result;
  result.swap(m_events);
  for (auto iterator = result.begin(); iterator != result.end();)
  {
    if (iterator->sessionId != m_inputs->sessionId
        || iterator->authorizationEpoch != m_inputs->authorizationEpoch
        || iterator->sequence <= m_lastConsumedEventSequence)
    {
      m_eventContractFailure = true;
      iterator = result.erase(iterator);
      continue;
    }
    m_lastConsumedEventSequence = iterator->sequence;
    ++iterator;
  }
  return result;
}

bool DurableDiscoveryProducer::eventContractFailed() const noexcept{
  std::scoped_lock lock(m_mutex);
  return m_eventContractFailure;
}

bool DurableDiscoveryProducer::active() const noexcept{ return m_continuation->active(); }

bool DurableDiscoveryProducer::hasPendingWork() const noexcept{
  // Once the service context is bound, only the actor owns the continuation, so read its immutable
  // snapshot. continuationOwner() is only for setup before that and for terminal recovery after the
  // actor has been joined.
  bool serviceConfigured = false;
  {
    std::scoped_lock lock(m_serviceMutex);
    serviceConfigured = m_serviceInputs.has_value();
  }
  if (serviceConfigured)
  {
    // Don't hold m_serviceMutex here, because snapshot() takes the other producer locks. The
    // service actor never calls this method while holding its mailbox mutex.
    return snapshot().hasPendingWork;
  }
  // Check who owns the continuation before touching it, because it isn't synchronized. A pending
  // native quantum may be changing the walker or envelope on the producer thread, so report busy
  // without reading those fields.
  if (nativeAdvancePending() || nativeAdmissionPending())
  {
    return true;
  }
  if (m_continuation->hasPendingWork())
  {
    return true;
  }
  std::scoped_lock lock(m_mutex);
  return m_advancing || !m_events.empty() || m_mailboxFailure || m_eventContractFailure;
}

bool DurableDiscoveryProducer::nativeWorkInFlight() const noexcept{
  bool serviceConfigured = false;
  {
    std::scoped_lock lock(m_serviceMutex);
    serviceConfigured = m_serviceInputs.has_value();
  }
  if (serviceConfigured)
  {
    const ProducerSnapshot state = snapshot();
    return state.nativeAdmissionPending || state.nativeAdvancePending
      || state.currentDirectoryActive;
  }
  if (nativeAdvancePending())
  {
    return true;
  }
  return m_continuation->nativeWorkInFlight();
}

bool DurableDiscoveryProducer::releaseDormantNativeHandles() noexcept{
  // Once configured, the service actor does this itself when the last envelope is queued. Return
  // false so a validation thread doesn't race it.
  {
    std::scoped_lock lock(m_serviceMutex);
    if (m_serviceInputs.has_value())
    {
      return false;
    }
  }
  // The native advance actor owns the walker and its leases until its result is reaped. Scheduler
  // or telemetry code may ask to release dormant handles while it is still running. Refuse, because
  // the coordinator's shell is empty now.
  if (nativeAdvancePending())
  {
    return false;
  }
  return m_continuation->releaseDormantNativeHandles();
}

void DurableDiscoveryProducer::clear(){ m_continuation->clear(); }

std::optional<DurableDiscoveryProducer::ServiceInputs> DurableDiscoveryProducer::serviceInputsCopy() const noexcept{
  std::scoped_lock lock(m_serviceMutex);
  if (!m_serviceInputs.has_value())
  {
    return std::nullopt;
  }
  try
  {
    return *m_serviceInputs;
  }
  catch (...)
  {
    return std::nullopt;
  }
}

bool DurableDiscoveryProducer::serviceCancelled(const ServiceInputs& inputs) const noexcept{
  return m_inputs->stopToken.stop_requested()
    || (inputs.scanControl != nullptr
        && (inputs.scanControl->cancellationRequested()
            || inputs.scanControl->authorizationEpoch() != m_inputs->authorizationEpoch))
    || (inputs.cancellationToken != nullptr
        && inputs.cancellationToken->load(std::memory_order_acquire));
}

void DurableDiscoveryProducer::refreshProducerSnapshot() const noexcept{
  ProducerSnapshot next;
  next.sessionId = m_inputs->sessionId;
  next.authorizationEpoch = m_inputs->authorizationEpoch;
  next.nativeAdvancePending = nativeAdvancePending();
  next.nativeAdmissionPending = nativeAdmissionPending();
  if (!next.nativeAdvancePending)
  {
    const DurableDiscoveryContinuation& continuation = *m_continuation;
    next.currentDirectoryActive = continuation.active();
    next.pendingDirectoryLease = continuation.pendingDirectoryLease.valid();
    next.pendingDirectoryLeaseSessionId = continuation.pendingDirectoryLeaseSessionId;
    next.pendingDirectoryCompletion = continuation.pendingDirectoryCompletion.valid();
    next.detachedCompletion = continuation.pendingDirectoryCompletionContext.has_value()
      && continuation.pendingDirectoryCompletionContext->detached;
    next.directoryEnumerationCompleted = continuation.directoryEnumerationCompleted;
    next.prefetchedDirectory = continuation.prefetchedDirectory.has_value();
    next.bufferedEntries = continuation.childDirectories.size()
      + continuation.fileCandidates.size();
    next.pendingAppendCount = continuation.pendingEnumerationWrites.size();
    next.committedChildDirectoryCount = continuation.committedChildDirectoryCount;
    next.committedFileCandidateCount = continuation.committedFileCandidateCount;
    next.producerRevision = continuation.progressRevision;
    next.hasPendingWork = continuation.hasPendingWork();
  }
  else
  {
    // The detached NativeAdvanceState owns the walker and the filtered vectors, so the shell shows
    // nothing until the result is reaped. The atomics still show that work is in flight.
    next.hasPendingWork = true;
    next.currentDirectoryActive = true;
  }
  {
    std::scoped_lock lock(m_snapshotMutex);
    m_snapshot = next;
  }
}

DurableDiscoveryProducer::ServiceResult DurableDiscoveryProducer::runServiceCore(
  const AdvanceRequest& request,
  const quint64 sequence,
  const bool emitStart) noexcept{
  // Only the actor may read the mutable continuation state. Publish its snapshot on every exit,
  // including early admission and observer failures, because the coordinator must not read the
  // state while a queued successor runs.
  const auto snapshotGuard = qScopeGuard([&]() { refreshProducerSnapshot(); });
  ServiceResult result{
    .status = ServiceStatus::Idle,
    .sessionId = m_inputs->sessionId,
    .authorizationEpoch = m_inputs->authorizationEpoch,
    .sequence = sequence};
  const std::optional<ServiceInputs> inputCopy = serviceInputsCopy();
  if (!inputCopy.has_value())
  {
    result.status = ServiceStatus::Failed;
    result.error = QStringLiteral("The durable discovery service has no operation inputs.");
    publishErrorEvent(result.error, true);
    return result;
  }
  const ServiceInputs& inputs = *inputCopy;
  if (!inputs.authorizationSnapshot || !inputs.workScheduler
      || !inputs.operationHandleBudget || !inputs.discoveryHandleGate)
  {
    result.status = ServiceStatus::Failed;
    result.error = QStringLiteral("The durable discovery service has incomplete admission inputs.");
    publishErrorEvent(result.error, true);
    return result;
  }
  if (!m_continuation->writerContext)
  {
    result.status = ServiceStatus::Failed;
    result.error = QStringLiteral("The durable discovery service has no writer context.");
    publishErrorEvent(result.error, true);
    return result;
  }

  if (emitStart && !publish(AdvanceStarted{.sequence = sequence, .request = request}))
  {
    result.status = ServiceStatus::Failed;
    result.error = QStringLiteral("The durable discovery producer event mailbox failed.");
    return result;
  }
  if (emitStart && inputs.observePump)
  {
    try
    {
      inputs.observePump(false);
    }
    catch (...)
    {
      result.status = ServiceStatus::Failed;
      result.error = QStringLiteral("The durable discovery pump observer failed.");
      publishErrorEvent(result.error, true);
      return result;
    }
  }

  const qint64 maximumServiceMs = request.maximumServiceMs > 0
    ? request.maximumServiceMs
    : qint64{250};
  QElapsedTimer serviceTimer;
  serviceTimer.start();
  int directoriesServiced = 0;
  bool progressed = false;
  bool waitingForDetachedCompletion = false;

  const auto fail = [&](const QString& message) {
    result.status = ServiceStatus::Failed;
    result.error = message.isEmpty()
      ? QStringLiteral("The durable discovery service failed.") : message;
    publishErrorEvent(result.error, true);
    return false;
  };
  const auto cancel = [&]() {
    result.status = ServiceStatus::Cancelled;
    result.cancelled = true;
    publishCancelledEvent();
    return false;
  };
  const auto storageBlocked = [&](const QString& message) {
    result.status = ServiceStatus::StorageBlocked;
    result.error = message;
    if (!publish(StorageBlocked{
          .sessionId = m_inputs->sessionId,
          .authorizationEpoch = m_inputs->authorizationEpoch,
          .message = message}))
    {
      result.status = ServiceStatus::Failed;
      result.error = QStringLiteral("The durable discovery producer event mailbox failed.");
    }
    return false;
  };
  const auto stopFor = [&](const ServiceStatus status) {
    result.status = status;
    result.currentDirectoryActive = m_continuation->active();
    result.completionPending = m_continuation->pendingDirectoryCompletion.valid();
    result.nativeWait = status == ServiceStatus::WaitingForNative;
    return false;
  };
  const auto serviceDeadlineReached = [&]() noexcept {
    return serviceTimer.elapsed() >= maximumServiceMs;
  };
  const auto observeQueuedEnumerationDepth = [&]() -> bool {
    if (!inputs.observeEnumerationWriteQueueDepth)
    {
      return true;
    }
    try
    {
      inputs.observeEnumerationWriteQueueDepth(
        static_cast<qsizetype>(m_continuation->pendingEnumerationWrites.size()));
      return true;
    }
    catch (...)
    {
      return fail(QStringLiteral("The enumeration write-queue observer failed."));
    }
  };

  // Every transition below happens on the service actor. A native advance may own the move-only
  // state for a while, and no return path here looks at the continuation until that result has been
  // reaped.
  while (!serviceDeadlineReached())
  {
    if (serviceCancelled(inputs))
    {
      cancel();
      break;
    }
    // Leave room for the native Progress event plus the append and finish events of one transition.
    // A slow coordinator drains the mailbox on its next poll, so yield here and don't let ordinary
    // backpressure become a terminal mailbox failure.
    {
      std::scoped_lock eventLock(m_mutex);
      if (m_events.size() >= kMaximumEvents - 4)
      {
        result.status = progressed ? ServiceStatus::Progressed : ServiceStatus::Idle;
        break;
      }
    }

    // Reap a native quantum before acting on a pause or reserved prefetch. Otherwise a ready last
    // result could be abandoned with its envelope still detached from the producer shell.
    if (m_continuation->nativeAdvancePending.load(std::memory_order_acquire))
    {
      NativeAdvancePoll advancePoll = pollNativeAdvance(false, 2);
      if (advancePoll.status == NativeAdvanceStatus::Waiting)
      {
        if (!serviceDeadlineReached())
        {
          continue;
        }
        stopFor(ServiceStatus::WaitingForNative);
        break;
      }
      if (advancePoll.status == NativeAdvanceStatus::NotPending)
      {
        fail(QStringLiteral(
          "The native discovery advance disappeared before the service reaped it."));
        break;
      }
      NativeAdvanceResult advanceResult = std::move(advancePoll.result);
      m_continuation->nativeAdvancePending = false;
      if (advanceResult.sessionId != m_inputs->sessionId
          || advanceResult.authorizationEpoch != m_inputs->authorizationEpoch)
      {
        // Dropping the actor-owned state runs its ordered destructor, which releases the walker
        // handles before their budgets. The directory lease can still be recovered through the
        // terminal fence.
        fail(QStringLiteral(
          "The native discovery advance result does not match the producer identity."));
        break;
      }
      if (advanceResult.state)
      {
        restoreNativeAdvanceState(std::move(advanceResult.state));
      }
      if (advancePoll.status == NativeAdvanceStatus::Cancelled)
      {
        cancel();
        break;
      }
      if (advancePoll.status == NativeAdvanceStatus::Failed)
      {
        fail(advanceResult.error);
        break;
      }
      if (advancePoll.status == NativeAdvanceStatus::NoBatch)
      {
        result.nativeWait = true;
        if (!m_continuation->childDirectories.isEmpty()
            || !m_continuation->fileCandidates.isEmpty())
        {
          const CommandResult append = submitEnumerationChunk(false);
          if (append.status == PollStatus::Failed)
          {
            fail(append.error);
            break;
          }
          if (append.status == PollStatus::Ready)
          {
            if (!observeQueuedEnumerationDepth())
            {
              break;
            }
          }
        }
        if (!serviceDeadlineReached())
        {
          // Wake when the native stream publishes. A plain sleep would cost a Windows timer tick at
          // every directory.
          static_cast<void>(m_continuation->walker->waitForData(
            std::chrono::milliseconds{2}));
          continue;
        }
        stopFor(ServiceStatus::WaitingForNative);
        break;
      }
      if (advancePoll.status == NativeAdvanceStatus::FinishedWithoutBatch)
      {
        if (serviceCancelled(inputs))
        {
          cancel();
        }
        else
        {
          fail(QStringLiteral(
            "Directory discovery ended before completion could be confirmed."));
        }
        break;
      }
      if (advancePoll.status == NativeAdvanceStatus::Batch)
      {
        progressed = true;
      }
    }

    // A foreground pause stops here, before leasing or admitting a successor or opening another
    // native quantum. Existing futures stay in place for the next service command. The check has to
    // come after reaping the native advance: returning earlier would let the coordinator publish a
    // paused snapshot while the producer actor was still enumerating a 512-entry quantum.
    // Cancellation still wins through serviceCancelled above.
    if (inputs.scanControl != nullptr
        && inputs.scanControl->pauseRequested.load(std::memory_order_acquire))
    {
      stopFor(ServiceStatus::Progressed);
      break;
    }

    // Disposition writes go through the same writer FIFO as append and finish. The leased row is
    // kept until the future is acknowledged, so a cancel can't lose a rejection lease.
    if (m_continuation->pendingDirectoryDispositionContext.has_value())
    {
      auto& pending = m_continuation->pendingDirectoryDisposition;
      if (!pending.valid())
      {
        fail(QStringLiteral("The durable directory disposition future disappeared."));
        break;
      }
      if (pending.wait_for(std::chrono::milliseconds{2}) != std::future_status::ready)
      {
        if (!serviceDeadlineReached())
        {
          continue;
        }
        stopFor(ServiceStatus::WaitingForWriter);
        break;
      }
      const DurableDirectoryDispositionContext context =
        *m_continuation->pendingDirectoryDispositionContext;
      QString dispositionError;
      try
      {
        dispositionError = pending.get();
      }
      catch (const DbWriteCoordinator::Cancelled&)
      {
        cancel();
        break;
      }
      catch (const std::exception& exception)
      {
        dispositionError = QString::fromUtf8(exception.what());
      }
      catch (...)
      {
        dispositionError = QStringLiteral("The durable directory disposition failed.");
      }
      m_continuation->pendingDirectoryDisposition = {};
      m_continuation->pendingDirectoryDispositionContext.reset();
      if (!dispositionError.isEmpty())
      {
        fail(dispositionError);
        break;
      }
      if (!publish(DirectoryDisposition{
            .sessionId = m_inputs->sessionId,
            .authorizationEpoch = m_inputs->authorizationEpoch,
            .scopeIndex = context.scopeIndex,
            .sessionDirectoryId = context.directory.id,
            .intrinsic = context.intrinsic,
            .vanished = context.vanished,
            .replaced = context.replaced,
            .mutationSequence = context.mutationSequence}))
      {
        fail(QStringLiteral("The durable discovery producer event mailbox failed."));
        break;
      }
      progressed = true;
      ++directoriesServiced;
      continue;
    }

    // Poll an existing completion before working on a successor. A prefetched successor may go on
    // with native admission in the meantime, but it can't queue its own completion until this one
    // is done.
    if (m_continuation->pendingDirectoryCompletionContext.has_value())
    {
      if (inputs.settleDetachedCompletionBeforePoll
          && m_continuation->pendingDirectoryCompletionContext->detached
          && m_continuation->pendingDirectoryCompletion.valid())
      {
        m_continuation->pendingDirectoryCompletion.wait();
      }
      const DirectoryCompletionPoll completionPoll = pollDirectoryCompletion(2);
      if (completionPoll.status == PollStatus::Waiting)
      {
        waitingForDetachedCompletion = true;
      }
      else if (completionPoll.status == PollStatus::Cancelled)
      {
        cancel();
        break;
      }
      else if (completionPoll.status == PollStatus::Failed)
      {
        if (completionPoll.result.storageBlocked)
        {
          storageBlocked(completionPoll.result.error);
        }
        else
        {
          fail(completionPoll.error);
        }
        break;
      }
      else if (completionPoll.status == PollStatus::Completed)
      {
        if (completionPoll.result.storageBlocked)
        {
          storageBlocked(completionPoll.result.error);
          break;
        }
        if (!completionPoll.result.error.isEmpty())
        {
          fail(completionPoll.result.error);
          break;
        }
        progressed = true;
        // The current native handles were released when the completion was queued. A successor in
        // prefetchedDirectory is kept, so don't clear it here.
        const bool detached = completionPoll.context.has_value()
          && completionPoll.context->detached;
        if (!detached)
        {
          m_continuation->clearCurrentDirectory();
        }
        waitingForDetachedCompletion = false;
        continue;
      }
    }

    if (waitingForDetachedCompletion
        && !m_continuation->active()
        && !m_continuation->prefetchedDirectory.has_value()
        && !m_continuation->pendingDirectoryLease.valid())
    {
      if (!serviceDeadlineReached())
      {
        continue;
      }
      stopFor(ServiceStatus::WaitingForWriter);
      break;
    }

    // A ready admission result installs the authorized stream. The admission actor does all
    // descriptor and handle reservations and identity checks, and this step never retries them.
    if (m_continuation->nativeStreamAdmissionPending)
    {
      NativeAdmissionPoll admissionPoll = pollNativeAdmission(false, 2);
      if (admissionPoll.status == NativeAdmissionStatus::Waiting)
      {
        if (!serviceDeadlineReached())
        {
          continue;
        }
        stopFor(ServiceStatus::WaitingForAdmission);
        break;
      }
      m_continuation->nativeStreamAdmissionPending = false;
      NativeAdmissionResult admission = std::move(admissionPoll.result);
      if (admissionPoll.status == NativeAdmissionStatus::Cancelled
          || serviceCancelled(inputs))
      {
        cancel();
        break;
      }
      if (admissionPoll.status == NativeAdmissionStatus::RequestTooLarge
          || admissionPoll.status == NativeAdmissionStatus::Failed)
      {
        fail(admission.error.isEmpty()
               ? QStringLiteral("Durable directory native admission failed.")
               : admission.error);
        break;
      }
      if (admissionPoll.status == NativeAdmissionStatus::Rejected)
      {
        if (!m_continuation->prefetchedDirectory.has_value()
            || !m_continuation->writerContext)
        {
          fail(QStringLiteral("The native admission rejection lost its directory lease."));
          break;
        }
        const bool intrinsic = false;
        const bool vanished = admission.vanished && admission.issueDetails.has_value();
        const bool replaced = !vanished && admission.replaced;
        DurableDirectoryDispositionContext context{
          .directory = std::move(*m_continuation->prefetchedDirectory),
          .scopeIndex = admission.scopeIndex,
          .intrinsic = intrinsic,
          .vanished = vanished,
          .replaced = replaced};
        try
        {
          auto pending = vanished
            ? m_continuation->writerContext->retireVanished(
                context.directory, *admission.issueDetails, &context.mutationSequence)
            : replaced
            ? m_continuation->writerContext->requeueReplaced(
                context.directory, admission.replacementFileId, &context.mutationSequence)
            : m_continuation->writerContext->reject(
                context.directory,
                admission.error.isEmpty()
                  ? QStringLiteral("The directory could not be admitted for native traversal.")
                  : admission.error,
                admission.issueDetails, &context.mutationSequence);
          m_continuation->pendingDirectoryDispositionContext = context;
          m_continuation->pendingDirectoryDisposition = std::move(pending);
          m_continuation->prefetchedDirectory.reset();
        }
        catch (const std::exception& exception)
        {
          m_continuation->pendingDirectoryDispositionContext.reset();
          fail(QString::fromUtf8(exception.what()));
          break;
        }
        catch (...)
        {
          m_continuation->pendingDirectoryDispositionContext.reset();
          fail(QStringLiteral("The durable directory rejection could not be submitted."));
          break;
        }
        continue;
      }
      if (admissionPoll.status != NativeAdmissionStatus::Acquired
          || !admission.directory.has_value())
      {
        fail(admission.error.isEmpty()
               ? QStringLiteral("The native admission produced no directory.")
               : admission.error);
        break;
      }
      const int scopeIndex = admission.scopeIndex;
      if (scopeIndex < 0
          || scopeIndex >= inputs.scanScopes.size()
          || scopeIndex >= static_cast<int>(inputs.authorizationSnapshot->authorizedScopes().size()))
      {
        fail(QStringLiteral("A durable directory references an unavailable scope."));
        break;
      }
      const dedup::AuthorizedScope& authorizedScope =
        inputs.authorizationSnapshot->authorizedScopes().at(scopeIndex);
      const std::filesystem::path relativeDirectory = admission.relativeDirectory;
      const bool isRootDirectory = admission.isRootDirectory;
      const std::filesystem::path lexicalDirectory =
        isRootDirectory
          ? dedup::nativePath(inputs.scanScopes.at(scopeIndex))
          : dedup::nativePath(inputs.scanScopes.at(scopeIndex)) / relativeDirectory;
      if (admission.directory->cloudBacked)
      {
        QString attachError;
        if (!attachCloudStream(
              std::move(*admission.directory), scopeIndex, relativeDirectory,
              isRootDirectory, lexicalDirectory,
              std::move(admission.openedDirectoryHandleBudget),
              std::move(admission.nativeStreamMemory), admission.streamMaxBufferedEntries,
              admission.streamMaxBufferedBytes, &attachError))
        {
          if (serviceCancelled(inputs)) cancel();
          else fail(attachError);
          break;
        }
        m_continuation->prefetchedDirectory.reset();
        ++directoriesServiced;
        progressed = true;
        continue;
      }
      const std::uintptr_t directoryHandle = admission.openedDirectory.has_value()
        ? admission.openedDirectory->handle.get()
        : authorizedScope.openedScope().handle.get();
      dedup::NativeDirectoryWalkOptions options;
      options.workerCount = 1;
      options.maxPendingDirectories = 1;
      options.rejectCaseSensitiveDirectories = false;
      if (inputs.directoryWalkErrorOverride)
      {
        options.extendedDirectoryErrorOverrideForTesting = inputs.directoryWalkErrorOverride(
          admission.directory->relativePath, admission.directory->traversalRetryCount);
      }
      auto walk = dedup::NativeDirectoryWalker::beginAuthorizedRoot(
        directoryHandle,
        lexicalDirectory,
        dedup::NativeDirectoryWalker::AuthorizedHandleLease::own(
          dedup::NativeDirectoryWalker::AuthorizedTraversalHandleLeaseCount,
          std::move(admission.walkerBudget)),
        options);
      if (!walk)
      {
        const auto walkError = walk.error();
        const QString reason = QStringLiteral(
          "Directory walker proof failed: operation=%1 native_error=%2 detail=%3")
                                 .arg(static_cast<int>(walkError.operation))
                                 .arg(walkError.errorCode.value())
                                 .arg(QString::fromStdString(walkError.errorCode.message()));
        try
        {
          DurableDirectoryDispositionContext context{
            .directory = std::move(*admission.directory),
            .scopeIndex = scopeIndex,
            .intrinsic = false};
          auto pending = m_continuation->writerContext->reject(
            context.directory, reason, std::nullopt, &context.mutationSequence);
          m_continuation->pendingDirectoryDispositionContext = context;
          m_continuation->pendingDirectoryDisposition = std::move(pending);
        }
        catch (...)
        {
          m_continuation->pendingDirectoryDispositionContext.reset();
          fail(reason);
          break;
        }
        continue;
      }
      QString attachError;
      if (!attachNativeStream(
            std::move(*admission.directory),
            scopeIndex,
            relativeDirectory,
            isRootDirectory,
            lexicalDirectory,
            std::move(admission.openedDirectory),
            std::move(admission.openedDirectoryHandleBudget),
            std::move(admission.nativeStreamMemory),
            std::move(*walk),
            std::max<std::size_t>(1, std::min<std::size_t>(4096,
              inputs.schedulerDescriptorLimit / 4)),
            std::max<std::size_t>(1, admission.streamMaxBufferedBytes),
            &attachError))
      {
        fail(attachError.isEmpty()
               ? QStringLiteral("The authorized discovery stream could not be started.")
               : attachError);
        break;
      }
      m_continuation->prefetchedDirectory.reset();
      ++directoriesServiced;
      progressed = true;
      continue;
    }

    // Take the oldest append without waiting. The continuation can hold one active and one waiting
    // append, and nothing in the service submits a third.
    if (!m_continuation->pendingEnumerationWrites.empty())
    {
      const EnumerationAppendPoll appendPoll = pollEnumerationWrite(false, 2);
      if (appendPoll.status == PollStatus::Waiting)
      {
        if (!serviceDeadlineReached())
        {
          continue;
        }
        stopFor(ServiceStatus::WaitingForWriter);
        break;
      }
      if (appendPoll.status == PollStatus::Cancelled)
      {
        cancel();
        break;
      }
      if (appendPoll.status == PollStatus::Failed)
      {
        fail(appendPoll.error);
        break;
      }
      if (appendPoll.result.storageBlocked)
      {
        storageBlocked(appendPoll.result.error);
        break;
      }
      if (!appendPoll.result.error.isEmpty())
      {
        fail(appendPoll.result.error);
        break;
      }
      if (!observeQueuedEnumerationDepth())
      {
        break;
      }
      if (inputs.observeEnumerationAppend)
      {
        try
        {
          inputs.observeEnumerationAppend(
            appendPoll.result.insertedChildDirectories,
            appendPoll.result.insertedCandidates);
        }
        catch (...)
        {
          fail(QStringLiteral("The enumeration append observer failed."));
          break;
        }
      }
      progressed = true;
      continue;
    }

    // After the last native batch, publish any final envelope. Queue completion only when all
    // append writes are done.
    if (m_continuation->directoryEnumerationCompleted)
    {
      if (!m_continuation->childDirectories.isEmpty()
          || !m_continuation->fileCandidates.isEmpty())
      {
        const CommandResult submit = submitEnumerationChunk(serviceCancelled(inputs));
        if (submit.status == PollStatus::Cancelled)
        {
          cancel();
          break;
        }
        if (submit.status == PollStatus::Failed)
        {
          fail(submit.error);
          break;
        }
        if (submit.status == PollStatus::Ready)
        {
          if (!observeQueuedEnumerationDepth())
          {
            break;
          }
        }
        if (submit.status == PollStatus::Waiting)
        {
          if (!serviceDeadlineReached())
          {
            waitForWriterProgress(std::chrono::milliseconds{2});
            continue;
          }
          stopFor(ServiceStatus::WaitingForWriter);
          break;
        }
        progressed = true;
        continue;
      }
      if (!m_continuation->pendingEnumerationWrites.empty())
      {
        if (!serviceDeadlineReached())
        {
          waitForWriterProgress(std::chrono::milliseconds{2});
          continue;
        }
        stopFor(ServiceStatus::WaitingForWriter);
        break;
      }
      if (waitingForDetachedCompletion)
      {
        // A successor may be active natively but can't queue its finish until the previous
        // completion is acknowledged.
        if (!serviceDeadlineReached())
        {
          continue;
        }
        stopFor(ServiceStatus::WaitingForWriter);
        break;
      }
      if (!m_continuation->pendingDirectoryCompletion.valid())
      {
        if (inputs.beforeDirectoryEnumerationCommit)
        {
          try
          {
            inputs.beforeDirectoryEnumerationCommit();
          }
          catch (...)
          {
            fail(QStringLiteral("The directory completion observer failed."));
            break;
          }
        }
        if (m_continuation->committedFileCandidateCount > 0
            && !request.settleCurrentDirectoryOnly
            && !m_continuation->prefetchedDirectory.has_value()
            && !m_continuation->pendingDirectoryLease.valid())
        {
          QString successorLeaseError;
          bool successorLeaseCancelled = false;
          if (!enqueueDirectoryLease(
                true, &successorLeaseError, &successorLeaseCancelled))
          {
            // The writer can still reject this speculative successor because of a cancel that came
            // after the check at loop entry. Treat that as a cleanly cancelled scan.
            if (successorLeaseCancelled || serviceCancelled(inputs))
            {
              cancel();
            }
            else
            {
              fail(successorLeaseError);
            }
            break;
          }
        }
        const CommandResult completion = queueDirectoryCompletion(
          m_continuation->scopeIndex,
          m_continuation->enumerationContainsInvalidEntries,
          m_continuation->enumerationTraversalIncomplete);
        if (completion.status == PollStatus::Failed)
        {
          fail(completion.error);
          break;
        }
        if (completion.status == PollStatus::Waiting)
        {
          if (!serviceDeadlineReached())
          {
            waitForWriterProgress(std::chrono::milliseconds{2});
            continue;
          }
          stopFor(ServiceStatus::WaitingForWriter);
          break;
        }
        // The completion transaction has its own copy of the directory. Release the native handles
        // before moving to the successor, but keep the completion context and the successor's lease
        // ticket.
        m_continuation->clearCurrentDirectory();
        progressed = true;
        continue;
      }
      stopFor(ServiceStatus::WaitingForWriter);
      break;
    }

    // A detached completion belongs to the previous directory. Its successor may enter native
    // admission while that write is pending. Only the successor's own completion has to wait.
    if (m_continuation->prefetchedDirectory.has_value())
    {
      const dedup::DiscoveryDirectory& directory = *m_continuation->prefetchedDirectory;
      const int scopeIndex = directory.scopeOrdinal;
      if (scopeIndex < 0 || scopeIndex >= inputs.scanScopes.size()
          || scopeIndex >= static_cast<int>(inputs.authorizationSnapshot->authorizedScopes().size()))
      {
        fail(QStringLiteral("A durable directory references an unavailable scope."));
        break;
      }
      const std::filesystem::path relativeDirectory = dedup::nativePath(directory.relativePath);
      const bool isRootDirectory = relativeDirectory.empty();
      const std::filesystem::path lexicalDirectory =
        isRootDirectory
          ? dedup::nativePath(inputs.scanScopes.at(scopeIndex))
          : dedup::nativePath(inputs.scanScopes.at(scopeIndex)) / relativeDirectory;
      // Drop a frontier row under an exclusion without opening it. Adding the exclusion matched
      // rows by text and folded only ASCII, so a row that differs in the case of a non-ASCII letter
      // can be left behind. Scan location roots are handled separately.
      if (dedup::isIntrinsicProtectedRootFilesystemPath(lexicalDirectory)
          || (!isRootDirectory
              && directoryUnderAnyScope(
                nativePathToQString(lexicalDirectory), inputs.normalizedExcludedScopePrefixes)))
      {
        DurableDirectoryDispositionContext context{
          .directory = std::move(*m_continuation->prefetchedDirectory),
          .scopeIndex = scopeIndex,
          .intrinsic = true};
        try
        {
          auto pending = m_continuation->writerContext->retireIntrinsic(
            context.directory, &context.mutationSequence);
          m_continuation->pendingDirectoryDispositionContext = context;
          m_continuation->pendingDirectoryDisposition = std::move(pending);
          m_continuation->prefetchedDirectory.reset();
        }
        catch (...)
        {
          m_continuation->pendingDirectoryDispositionContext.reset();
          fail(QStringLiteral("The intrinsic directory retirement could not be submitted."));
        }
        continue;
      }
      bool rejectTraversal = false;
      if (inputs.rejectScopeTraversal)
      {
        try
        {
          rejectTraversal = inputs.rejectScopeTraversal(scopeIndex);
        }
        catch (...)
        {
          fail(QStringLiteral("The traversal-rejection observer failed."));
          break;
        }
      }
      if (rejectTraversal)
      {
        DurableDirectoryDispositionContext context{
          .directory = std::move(*m_continuation->prefetchedDirectory),
          .scopeIndex = scopeIndex,
          .intrinsic = false};
        try
        {
          auto pending = m_continuation->writerContext->reject(
              context.directory,
              QStringLiteral("The directory was rejected by the traversal test seam."),
              std::nullopt, &context.mutationSequence);
          m_continuation->pendingDirectoryDispositionContext = context;
          m_continuation->pendingDirectoryDisposition = std::move(pending);
          m_continuation->prefetchedDirectory.reset();
        }
        catch (...)
        {
          m_continuation->pendingDirectoryDispositionContext.reset();
          fail(QStringLiteral("The traversal rejection could not be submitted."));
        }
        continue;
      }
      NativeAdmissionRequest admissionRequest{
        .directory = *m_continuation->prefetchedDirectory,
        .scopeIndex = scopeIndex,
        .relativeDirectory = relativeDirectory,
        .isRootDirectory = isRootDirectory};
      const NativeAdmissionEnqueueStatus admissionStatus =
        enqueueNativeAdmission(std::move(admissionRequest));
      if (admissionStatus != NativeAdmissionEnqueueStatus::Accepted)
      {
        if (admissionStatus == NativeAdmissionEnqueueStatus::Stopped)
        {
          cancel();
          break;
        }
        if (admissionStatus == NativeAdmissionEnqueueStatus::Failed)
        {
          fail(QStringLiteral("The durable native admission actor could not accept a directory request."));
          break;
        }
        if (!serviceDeadlineReached())
        {
          std::this_thread::sleep_for(std::chrono::milliseconds{2});
          continue;
        }
        stopFor(ServiceStatus::WaitingForAdmission);
        break;
      }
      m_continuation->nativeStreamAdmissionPending = true;
      if (!serviceDeadlineReached())
      {
        continue;
      }
      stopFor(ServiceStatus::WaitingForAdmission);
      break;
    }

    if (!m_continuation->active()
        && !m_continuation->prefetchedDirectory.has_value())
    {
      // Submitting and polling a lease are separate steps. A lease queued by an earlier quantum
      // must still be polled, so don't guard this whole branch with !pendingDirectoryLease. That
      // would strand every first asynchronous lease after its initial Waiting result.
      if (!m_continuation->pendingDirectoryLease.valid())
      {
        // Without a reserved successor, a completion must finish before a new lease is submitted. A
        // detached completion may continue only with the one lease queued before it.
        if (m_continuation->pendingDirectoryCompletionContext.has_value())
        {
          if (!serviceDeadlineReached())
          {
            waitForWriterProgress(std::chrono::milliseconds{2});
            continue;
          }
          stopFor(ServiceStatus::WaitingForWriter);
          break;
        }
        if (request.directoryBudget > 0
            && directoriesServiced >= request.directoryBudget)
        {
          result.status = progressed ? ServiceStatus::Progressed : ServiceStatus::Idle;
          break;
        }
        QString leaseError;
        bool leaseCancelled = false;
        if (!enqueueDirectoryLease(true, &leaseError, &leaseCancelled))
        {
          if (leaseCancelled)
          {
            cancel();
          }
          else
          {
            fail(leaseError);
          }
          break;
        }
      }
      const DirectoryLeasePoll leasePoll = pollDirectoryLease(false, 2);
      if (leasePoll.status == PollStatus::Waiting)
      {
        if (!serviceDeadlineReached())
        {
          continue;
        }
        stopFor(ServiceStatus::WaitingForWriter);
        break;
      }
      if (leasePoll.status == PollStatus::Cancelled)
      {
        cancel();
        break;
      }
      if (leasePoll.status == PollStatus::Failed)
      {
        fail(leasePoll.error);
        break;
      }
      if (!leasePoll.error.isEmpty())
      {
        fail(leasePoll.error);
        break;
      }
      if (!leasePoll.directory.has_value())
      {
        if (m_continuation->pendingDirectoryCompletionContext.has_value())
        {
          // A speculative lease can't end discovery before the previous directory's completion is
          // acknowledged.
          stopFor(ServiceStatus::WaitingForWriter);
          break;
        }
        if (leasePoll.capacityReached)
        {
          // Nothing was leased because the candidate queue is full. The discovery producers haven't
          // closed, so validation must consume some candidates before the next lease.
          result.status = ServiceStatus::NeedValidationLease;
          break;
        }
        if (leasePoll.precededCompletion)
        {
          // This empty answer was computed before the previous directory's finish committed (FIFO:
          // speculative lease, then finish), when that directory was still state=1 and its children
          // couldn't be leased. The guard above shows that the completion is acknowledged now, so
          // ask the frontier again before closing discovery. The new lease has no completion
          // context and is never flagged, so a second empty answer really means drained.
          continue;
        }
        if (inputs.observeFrontierDrained)
        {
          try
          {
            inputs.observeFrontierDrained(m_inputs->sessionId);
          }
          catch (...)
          {
            fail(QStringLiteral("The frontier-drained observer failed."));
            break;
          }
        }
        result.status = ServiceStatus::FrontierDrained;
        result.frontierDrained = true;
        break;
      }
      m_continuation->prefetchedDirectory = std::move(leasePoll.directory);
      if (inputs.afterDirectoryLease)
      {
        try
        {
          inputs.afterDirectoryLease();
        }
        catch (...)
        {
          fail(QStringLiteral("The directory-lease observer failed."));
          break;
        }
      }
      if (inputs.observeDirectoryLease)
      {
        try
        {
          inputs.observeDirectoryLease(
            m_continuation->prefetchedDirectory->scopeOrdinal,
            m_continuation->prefetchedDirectory->relativePath);
        }
        catch (...)
        {
          fail(QStringLiteral("The directory-lease observer failed."));
          break;
        }
      }
      progressed = true;
      continue;
    }

    if (m_continuation->active())
    {
      const qsizetype bufferedEntries = m_continuation->childDirectories.size()
        + m_continuation->fileCandidates.size();
      if (bufferedEntries > 0 && inputs.observeEnvelope)
      {
        const qint64 envelopeAgeMs = m_continuation->discoveryEnvelopeStartedAt.has_value()
          ? qMax<qint64>(
              0,
              std::chrono::duration_cast<std::chrono::milliseconds>(
                SteadyClock::now() - *m_continuation->discoveryEnvelopeStartedAt)
                .count())
          : qint64{0};
        try
        {
          inputs.observeEnvelope(bufferedEntries, envelopeAgeMs);
        }
        catch (...)
        {
          fail(QStringLiteral("The durable discovery envelope observer failed."));
          break;
        }
      }
      // The native stream returns up to 512 entries at a time, and the envelope may already hold
      // some from a shorter quantum. Flush early enough to fit the next one. Checking only
      // `bufferedEntries >= 4096` could let 4080 rows through, append another 512 and break the
      // writer's 4096-row limit.
      constexpr qsizetype kMaximumDiscoveryEnvelopeEntries = 4'096;
      constexpr qsizetype kMaximumNativeQuantumEntries = 512;
      const bool envelopeReady = bufferedEntries >=
            kMaximumDiscoveryEnvelopeEntries - kMaximumNativeQuantumEntries
        || (bufferedEntries > 0 && m_continuation->discoveryEnvelopeStartedAt.has_value()
            && std::chrono::duration_cast<std::chrono::milliseconds>(
                 SteadyClock::now() - *m_continuation->discoveryEnvelopeStartedAt)
                 .count() >= inputs.maximumEnvelopeAgeMs);
      if (envelopeReady)
      {
        const CommandResult append = submitEnumerationChunk(serviceCancelled(inputs));
        if (append.status == PollStatus::Cancelled)
        {
          cancel();
          break;
        }
        if (append.status == PollStatus::Failed)
        {
          fail(append.error);
          break;
        }
        if (append.status == PollStatus::Ready)
        {
          if (!observeQueuedEnumerationDepth())
          {
            break;
          }
        }
        if (append.status == PollStatus::Waiting)
        {
          if (!serviceDeadlineReached())
          {
            waitForWriterProgress(std::chrono::milliseconds{2});
            continue;
          }
          stopFor(ServiceStatus::WaitingForWriter);
          break;
        }
        progressed = true;
        continue;
      }
      if (!enqueueNativeAdvance())
      {
        fail(QStringLiteral("The durable native discovery producer could not accept an advance command."));
        break;
      }
      m_continuation->nativeAdvancePending = true;
      if (!serviceDeadlineReached())
      {
        continue;
      }
      stopFor(ServiceStatus::WaitingForNative);
      break;
    }

    // Fallback: with no active walker and no lease ticket, the continuation needs a new lease
    // before it can make progress.
    result.status = progressed ? ServiceStatus::Progressed : ServiceStatus::Idle;
    break;
  }

  if (result.status == ServiceStatus::Idle)
  {
    result.status = progressed ? ServiceStatus::Progressed : ServiceStatus::Idle;
  }
  result.currentDirectoryActive = result.currentDirectoryActive
    || m_continuation->active();
  result.completionPending = result.completionPending
    || m_continuation->pendingDirectoryCompletion.valid();
  result.nativeWait = result.nativeWait
    || m_continuation->nativeAdvancePending.load(std::memory_order_acquire);
  return result;
}

void DurableDiscoveryProducer::serviceActorLoop(const std::stop_token stopToken) noexcept{
#ifdef Q_OS_WIN
  if (::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL) == FALSE)
  {
    qCWarning(dedup::diagnostics::scheduler).noquote()
      << QStringLiteral("durable producer service actor below-normal priority failed native_error=%1")
           .arg(::GetLastError());
  }
#endif
  while (true)
  {
    ServiceCommand command;
    {
      std::unique_lock lock(m_serviceMutex);
      m_serviceCondition.wait(lock, [this, stopToken]() {
        return stopToken.stop_requested()
          || m_serviceStopRequested.load(std::memory_order_acquire)
          || !m_serviceCommands.empty();
      });
      if (m_serviceCommands.empty()
          && (stopToken.stop_requested()
              || m_serviceStopRequested.load(std::memory_order_acquire)))
      {
        return;
      }
      if (m_serviceCommands.empty())
      {
        continue;
      }
      command = std::move(m_serviceCommands.front());
      m_serviceCommands.pop_front();
      m_serviceRunning = true;
    }
    ServiceResult result;
    const std::optional<ServiceInputs> actorInputs = serviceInputsCopy();
    try
    {
      const quint64 sequence = ++m_completedServiceSequence;
      result = runServiceCore(command.request, sequence, true);

      // By default a service command keeps running on this actor while a writer, native or
      // admission ticket is pending. The coordinator may be blocked in Head or validation, so going
      // on must not depend on another enqueue. Commands with an explicit limit, used for pause and
      // detached prefetch, run one quantum.
      const auto retryable = [](const ServiceStatus status) noexcept {
        return status == ServiceStatus::WaitingForWriter
          || status == ServiceStatus::WaitingForNative
          || status == ServiceStatus::WaitingForAdmission;
      };
      const auto observeServiceWait = [&]() {
        if (actorInputs.has_value() && retryable(result.status)
            && actorInputs->observeServiceWait)
        {
          actorInputs->observeServiceWait();
        }
      };
      observeServiceWait();
      while (command.request.maximumServiceMs == 0
             && actorInputs.has_value()
             && retryable(result.status)
             && !stopToken.stop_requested()
             && !m_serviceStopRequested.load(std::memory_order_acquire)
             && !serviceCancelled(*actorInputs))
      {
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
        result = runServiceCore(command.request, sequence, false);
        observeServiceWait();
      }
    }
    catch (const std::exception& exception)
    {
      result.status = ServiceStatus::Failed;
      result.sessionId = m_inputs->sessionId;
      result.authorizationEpoch = m_inputs->authorizationEpoch;
      result.error = QString::fromUtf8(exception.what());
      publishErrorEvent(result.error, true);
    }
    catch (...)
    {
      result.status = ServiceStatus::Failed;
      result.sessionId = m_inputs->sessionId;
      result.authorizationEpoch = m_inputs->authorizationEpoch;
      result.error = QStringLiteral("The durable discovery service actor failed unexpectedly.");
      publishErrorEvent(result.error, true);
    }
    {
      std::scoped_lock lock(m_serviceMutex);
      m_serviceRunning = false;
    }
    try
    {
      command.completion.set_value(std::move(result));
    }
    catch (...)
    {
    }
    m_serviceCondition.notify_all();
  }
}

void DurableDiscoveryProducer::endAdvance(const quint64 sequence) noexcept{
  std::scoped_lock lock(m_mutex);
  if (m_advancing && sequence == m_advanceSequence)
  {
    m_advancing = false;
  }
}

}  // namespace scan_internal
