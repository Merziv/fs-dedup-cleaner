#include "ScanSlotRunner.h"

#include "DatabaseManager.h"
#include "Diagnostics.h"
#include "DurableScanState.h"
#include "FileIdentity.h"
#include "FileIdentityQt.h"
#include "PathUtils.h"
#include "ResourceGovernor.h"
#include "ScanCandidate.h"
#include "ScanDiscoveryProducer.h"
#include "ScanJournalReplay.h"
#include "ScanSpools.h"
#include "ScanStagedMerge.h"
#include "WorkScheduler.h"

#include <QtCore/QDateTime>
#include <QtCore/QElapsedTimer>
#include <QtCore/QHash>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QScopeGuard>
#include <QtCore/QSet>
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

namespace scan_internal {

using namespace std::chrono_literals;

namespace {

void logRollingSlotAdmissionDiagnostic(
  const qint64 targetCandidates,
  const qint64 sampleCount,
  const qint64 observedP95WalBytesPerRow,
  const qint64 observedP95CandidateBytes,
  const dedup::RollingSlotResourceAdmission& admission,
  const QString& outcome,
  const QString& reason)
{
  // Keep resource-admission decisions inspectable without putting WAL,
  // memory, or calibration details in the normal progress strip. The
  // observed values are recorded alongside effective estimates so a fallback
  // decision cannot be mistaken for a measured one.
  qCInfo(dedup::diagnostics::scan).noquote()
    << QStringLiteral(
         "{\"event\":\"rolling_slot_admission\",\"target_candidates\":%1,"
         "\"current_wal_bytes\":%2,\"sample_count\":%3,"
         "\"observed_p95_wal_bytes_per_row\":%4,"
         "\"effective_p95_wal_bytes_per_row\":%5,"
         "\"observed_p95_candidate_bytes\":%6,"
         "\"effective_p95_candidate_bytes\":%7,"
         "\"predicted_wal_growth_bytes\":%8,\"predicted_wal_bytes\":%9,"
         "\"two_slot_memory_bytes\":%10,\"fits_wal_without_checkpoint\":%11,"
         "\"fits_wal_after_checkpoint\":%12,\"fits_memory_budget\":%13,"
         "\"used_fallback_wal\":%14,\"used_fallback_candidate\":%15,"
         "\"outcome\":\"%16\",\"reason\":\"%17\"}")
      .arg(targetCandidates)
      .arg(admission.currentWalBytes)
      .arg(sampleCount)
      .arg(observedP95WalBytesPerRow)
      .arg(admission.effectiveP95WalBytesPerRow)
      .arg(observedP95CandidateBytes)
      .arg(admission.effectiveP95CandidateBytes)
      .arg(admission.predictedWalGrowthBytes)
      .arg(admission.predictedWalBytes)
      .arg(admission.twoSlotMemoryBytes)
      .arg(admission.fitsWalWithoutCheckpoint ? 1 : 0)
      .arg(admission.fitsWalAfterCheckpoint ? 1 : 0)
      .arg(admission.fitsMemoryBudget ? 1 : 0)
      .arg(admission.usedFallbackWalEstimate ? 1 : 0)
      .arg(admission.usedFallbackCandidateEstimate ? 1 : 0)
      .arg(outcome)
      .arg(reason);
}

}  // namespace

bool PipelineSlotRunner::preparedWorkOutstanding() const
{
  if (operationResources == nullptr)
  {
    return false;
  }
  // A non-null operation-owned resource/future is detached only after the
  // Prepared future, its exact lease proof, and any queued/retired successor
  // cross the retirement boundary. Defer Head recovery conservatively while
  // any such state remains visible; this avoids racing a final writer/stage
  // cleanup when the producer snapshot has already lost its directory.
  if (operationResources->preparedRunId > 0
      || operationResources->rollingPreparedFuture.valid()
      || operationResources->rollingPreparedReadinessWatchdog.valid()
      || operationResources->rollingPreparedResources
      || operationResources->completedPreparedResult.has_value()
      || operationResources->rollingRetiredPrepared)
  {
    return true;
  }
  if (operationResources->preparedLeaseRecovery
      && operationResources->preparedLeaseRecovery->snapshot().has_value())
  {
    return true;
  }
  if (operationResources->rollingPreparedHandoff)
  {
    std::lock_guard lock(operationResources->rollingPreparedHandoff->mutex);
    return operationResources->rollingPreparedHandoff->queued != nullptr;
  }
  return false;
}

bool PipelineSlotRunner::returnDurableLeases()
{
  DurableDiscoveryContinuation& localDurableDiscoveryContinuation =
    *localDurableDiscoveryProducer->continuationOwner();
  const auto beforeReturnOutstandingDurableLeasesForTesting =
    request.beforeReturnOutstandingDurableLeasesForTesting;
    try
    {
      // The independent reader cannot retain or advance a native cursor
      // after its directory lease is returned to Pending. Stop and join it
      // before the recovery transaction; previously submitted appends still
      // precede that transaction in the single writer's FIFO.
      const auto continuationOwner = durableDiscoveryProducerOwner
        ? durableDiscoveryProducerOwner->continuationOwner()
        : nullptr;
      auto& continuation = continuationOwner
                             ? *continuationOwner
                             : localDurableDiscoveryContinuation;
      if (durableDiscoveryProducerOwner)
      {
        // The service actor owns lease/native/filter/append/completion
        // transitions. Join it before touching the continuation for
        // terminal recovery; otherwise a held Head writer could race this
        // lambda while it returns the same lease on the coordinator.
        durableDiscoveryProducerOwner->stopAndJoinServiceActor();
        durableDiscoveryProducerOwner->stopAndJoinNativeAdvanceActor();
        durableDiscoveryProducerOwner->stopAndJoinNativeAdmissionActor();
      }
      continuation.walker.reset();
      continuation.nativeStreamMemory.release();
      continuation.nativeStreamAdmissionPending = false;
      continuation.nativeAdvancePending = false;
      if (beforeReturnOutstandingDurableLeasesForTesting)
      {
        beforeReturnOutstandingDurableLeasesForTesting();
      }
      const bool returned = continuation.writerContext
        ? continuation.writerContext->returnOutstandingLeases().get()
        : writeCoordinator
            ->submit([sessionId = durableSession.sessionId](QSqlDatabase& writeDatabase) {
              QString ignored;
              return dedup::DurableScanState::returnOutstandingLeases(
                writeDatabase, sessionId, &ignored);
            }).get();
      if (returned)
      {
        // The return transaction follows the queued lease in writer FIFO.
        // Its result must never be installed after that lease was reset.
        continuation.pendingDirectoryLease = {};
        continuation.pendingDirectoryLeaseSessionId = 0;
        continuation.pendingDirectoryLeasePrecedesCompletion = false;
      }
      return returned;
    }
    catch (...)
    {
      logDatabaseWarningNoexcept(
        "Durable scan leases could not be returned; startup recovery will reset them.");
      return false;
    }
}

bool PipelineSlotRunner::cleanupStagedRun()
{
  const bool preparedStageCleanup =
    operationResources != nullptr && operationResources->deferRollingTailCommit;
  // An empty current reservation must disappear before an explicit Cancel
  // is reported complete.  Queue-only cleanup can be abandoned when the
  // process-owned writer begins shutdown, leaving an is_partial=0 run with
  // no stage rows behind.  First perform one tiny serialized conditional
  // delete with a non-cancelled token.  Runs that still own staged rows retain
  // the bounded asynchronous pump below.
  if (!preparedStageCleanup)
  {
    try
    {
      struct EmptyRunCleanupResult final
      {
        bool terminal = false;
        QString errorMessage;
      };
      const EmptyRunCleanupResult emptyCleanup =
        writeCoordinator
          ->submitCancellable(
            [runId = this->runId](QSqlDatabase& writeDatabase) {
              EmptyRunCleanupResult value;
              if (!writeDatabase.transaction())
            {
              value.errorMessage = writeDatabase.lastError().text();
              return value;
            }
            QSqlQuery removeRun(writeDatabase);
            removeRun.prepare(QStringLiteral(
              "DELETE FROM scan_runs WHERE id=? AND finished_ms=0 "
              "AND NOT EXISTS(SELECT 1 FROM scan_stage_files WHERE last_seen_run=?)"));
            removeRun.bindValue(0, runId);
            removeRun.bindValue(1, runId);
            if (!removeRun.exec())
            {
              value.errorMessage = removeRun.lastError().text();
              writeDatabase.rollback();
              return value;
            }
            value.terminal = removeRun.numRowsAffected() == 1;
            if (!value.terminal)
            {
              QSqlQuery unfinished(writeDatabase);
              unfinished.prepare(
                QStringLiteral("SELECT 1 FROM scan_runs WHERE id=? AND finished_ms=0 LIMIT 1"));
              unfinished.bindValue(0, runId);
              if (!unfinished.exec())
              {
                value.errorMessage = unfinished.lastError().text();
                writeDatabase.rollback();
                return value;
              }
              const bool hasUnfinishedRun = unfinished.next();
              if (unfinished.lastError().isValid())
              {
                value.errorMessage = unfinished.lastError().text();
                writeDatabase.rollback();
                return value;
              }
              value.terminal = !hasUnfinishedRun;
            }
            if (!writeDatabase.commit())
            {
              value.errorMessage = writeDatabase.lastError().text();
              writeDatabase.rollback();
              value.terminal = false;
            }
            return value;
          },
          std::stop_token{},
          DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
        .get();
    if (emptyCleanup.errorMessage.isEmpty() && emptyCleanup.terminal)
    {
      return true;
    }
    if (!emptyCleanup.errorMessage.isEmpty())
    {
      qCWarning(dedup::diagnostics::scan).noquote()
        << QStringLiteral("Synchronous empty-run cleanup failed for run %1: %2")
             .arg(runId)
             .arg(emptyCleanup.errorMessage);
    }
  }
  catch (const std::exception& error)
  {
    qCWarning(dedup::diagnostics::scan).noquote()
      << QStringLiteral("Synchronous empty-run cleanup threw for run %1: %2")
           .arg(runId)
           .arg(QString::fromUtf8(error.what()));
    }
  }

  // Prepared cancellation owns a reserved partial run whose stage rows may
  // span several bounded cleanup batches.  Do not hand that run to the
  // fire-and-forget pump: terminal Prepared retirement immediately needs an
  // exact proof that every stage row and the reservation were settled, and a
  // competing pump can leave the outer cleanup observing the gap between
  // two batches.  Submit one uncancellable writer transaction per batch so
  // normal writer work can still interleave, but leave the run and role
  // marker intact until the caller atomically returns its exact leases.
  if (preparedStageCleanup)
  {
    while (true)
    {
      StagedRunCleanupBatchState state = StagedRunCleanupBatchState::Error;
      try
      {
        if (request.beforeAsyncStagedRunCleanupBatchForTesting)
        {
          request.beforeAsyncStagedRunCleanupBatchForTesting();
        }
        state =
          writeCoordinator
            ->submitCancellable(
              [runId = this->runId, batchSize = stagedCleanupBatchSize](QSqlDatabase& writeDatabase) {
                return deleteStagedRunBatch(writeDatabase, runId, batchSize, false);
              },
              std::stop_token{},
              DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
            .get();
      }
      catch (const std::exception& error)
      {
        qCWarning(dedup::diagnostics::scan).noquote()
          << QStringLiteral("Prepared staged cleanup threw for run %1: %2")
               .arg(runId)
               .arg(QString::fromUtf8(error.what()));
        return false;
      }
      catch (...)
      {
        qCWarning(dedup::diagnostics::scan).noquote()
          << QStringLiteral("Prepared staged cleanup threw for run %1.").arg(runId);
        return false;
      }
      if (state == StagedRunCleanupBatchState::Done)
      {
        return true;
      }
      if (state == StagedRunCleanupBatchState::Error)
      {
        qCWarning(dedup::diagnostics::scan).noquote()
          << QStringLiteral("Prepared staged cleanup failed for run %1.").arg(runId);
        return false;
      }
    }
  }

  // Head/general cleanup remains bounded and recoverable. The pump owns only
  // value state and runs transactions at the writer queue tail; a crash is
  // still recovered by unfinished-run adoption on the next scan. Prepared
  // cancellation took the synchronous bounded path above so terminal
  // retirement cannot race this pump.
  StagedRunCleanupPump::start(
    writeCoordinator,
    runId,
    stagedCleanupBatchSize,
    request.beforeAsyncStagedRunCleanupBatchForTesting);
  return false;
}

ScanResult PipelineSlotRunner::rollbackAndClose(const QString& error)
{
  cleanupStagedRun();
  if (!error.isEmpty())
  {
    durableLeaseRecoveryRequested = true;
  }
  result.errorMessage = error;
  return result;
}

qint64 PipelineSlotRunner::stageRecordRetainedBytes(const StageRecord& record)
{
  std::uint64_t bytes = sizeof(StageRecord) + 128;
  const auto add = [&](const std::uint64_t additional) {
    bytes = additional > std::numeric_limits<std::uint64_t>::max() - bytes
              ? std::numeric_limits<std::uint64_t>::max()
              : bytes + additional;
  };
  add(static_cast<std::uint64_t>(qMax<qsizetype>(0, record.path.capacity())) * sizeof(QChar));
  add(static_cast<std::uint64_t>(qMax<qsizetype>(0, record.pathKey.capacity())));
  add(static_cast<std::uint64_t>(qMax<qsizetype>(0, record.hash.capacity())));
  return bytes > static_cast<std::uint64_t>(std::numeric_limits<qint64>::max())
           ? std::numeric_limits<qint64>::max()
           : static_cast<qint64>(bytes);
}

qint64 PipelineSlotRunner::stageRecordsRetainedBytes(const QVector<StageRecord>& records)
{
  std::uint64_t bytes = static_cast<std::uint64_t>(qMax<qsizetype>(0, records.capacity()))
                        * sizeof(StageRecord);
  const auto add = [&](const std::uint64_t additional) {
    bytes = additional > std::numeric_limits<std::uint64_t>::max() - bytes
              ? std::numeric_limits<std::uint64_t>::max()
              : bytes + additional;
  };
  for (const StageRecord& record : records)
  {
    add(static_cast<std::uint64_t>(qMax<qint64>(0, stageRecordRetainedBytes(record))));
  }
  return bytes > static_cast<std::uint64_t>(std::numeric_limits<qint64>::max())
           ? std::numeric_limits<qint64>::max()
           : static_cast<qint64>(bytes);
}

void PipelineSlotRunner::refreshPendingStageRowTelemetry()
{
  const qint64 bufferedRows = static_cast<qint64>(pendingStageRecords.size());
  const qint64 deferredPreparedRows = preparedDeferredStageRows;
  const qint64 submittedRows =
    inFlightStageWrite.has_value()
      ? static_cast<qint64>(inFlightStageWrite->records->size())
      : 0;
  const qint64 bufferedAndDeferred =
    deferredPreparedRows > std::numeric_limits<qint64>::max() - bufferedRows
      ? std::numeric_limits<qint64>::max()
      : bufferedRows + deferredPreparedRows;
  result.stageRowsPending = submittedRows
                                > std::numeric_limits<qint64>::max()
                                    - bufferedAndDeferred
                              ? std::numeric_limits<qint64>::max()
                              : bufferedAndDeferred + submittedRows;
  if (request.observePreparedStageBufferUsageForTesting != nullptr
      && operationResources != nullptr && operationResources->deferRollingTailCommit)
  {
    const qint64 preparedRows =
      preparedDeferredStageRows > std::numeric_limits<qint64>::max()
                                    - preparedInFlightStageRows
        ? std::numeric_limits<qint64>::max()
        : preparedDeferredStageRows + preparedInFlightStageRows;
    const qint64 preparedBytes =
      preparedDeferredStageBytes > std::numeric_limits<qint64>::max()
                                    - preparedInFlightStageBytes
        ? std::numeric_limits<qint64>::max()
        : preparedDeferredStageBytes + preparedInFlightStageBytes;
    request.observePreparedStageBufferUsageForTesting(preparedRows, preparedBytes);
  }
}

void PipelineSlotRunner::clearPendingStageRecords()
{
  pendingStageRecords.clear();
  pendingStageRowsByPathKey.clear();
  pendingStageBufferBudget.reset();
  refreshPendingStageRowTelemetry();
}

void PipelineSlotRunner::clearAllBufferedStageRecords()
{
  pendingStageRecords.clear();
  pendingStageRowsByPathKey.clear();
  pendingStageBufferBudget.reset();
  preparedDeferredStageBatches.clear();
  preparedDeferredStageRows = 0;
  preparedDeferredStageBytes = 0;
  if (!inFlightStageWrite.has_value())
  {
    preparedInFlightStageRows = 0;
    preparedInFlightStageBytes = 0;
  }
  refreshPendingStageRowTelemetry();
}

void PipelineSlotRunner::restoreStageWriteRecords(const QVector<StageRecord>& records, const std::shared_ptr<PreparedStageBufferBudget>& bufferBudget)
{
  if (bufferBudget)
  {
    pendingStageBufferBudget = bufferBudget;
  }
  for (const StageRecord& record : records)
  {
    if (pendingStageRowsByPathKey.contains(record.pathKey))
    {
      continue;
    }
    pendingStageRowsByPathKey.insert(
      record.pathKey, static_cast<int>(pendingStageRecords.size()));
    pendingStageRecords.push_back(record);
  }
  refreshPendingStageRowTelemetry();
}

bool PipelineSlotRunner::reapInFlightStageWrite(const QVector<StageRecord>* newerRecords, const std::shared_ptr<PreparedStageBufferBudget>& newerBudget)
{
  [[maybe_unused]] auto feederPhase = preparedFeederPhaseScope(
    RollingPreparedFeederPhase::StageWriterWait);
  if (!inFlightStageWrite.has_value())
  {
    return true;
  }

  auto write = std::move(*inFlightStageWrite);
  inFlightStageWrite.reset();
  if (write.bufferBudget)
  {
    preparedInFlightStageRows = qMax<qint64>(
      0, preparedInFlightStageRows - static_cast<qint64>(write.records->size()));
    preparedInFlightStageBytes = qMax<qint64>(
      0, preparedInFlightStageBytes - write.retainedBytes);
  }
  QElapsedTimer databaseWaitTimer;
  databaseWaitTimer.start();
  const auto databaseWaitGuard = qScopeGuard([&]() {
    accumulateDatabaseWait(databaseWaitTimer.elapsed());
  });
  try
  {
    waitForWriterFuture(write.future);
    const QString writeError = write.future.get();
    if (operationResources != nullptr && write.timings)
    {
      const qint64 queueDelay =
        write.timings->writerQueueDelayMs.load(std::memory_order_acquire);
      const qint64 writeDuration =
        write.timings->stageWriteDurationMs.load(std::memory_order_acquire);
      if (queueDelay >= 0)
      {
        operationResources->rollingWriterQueueDelayMs = queueDelay;
      }
      if (writeDuration >= 0)
      {
        operationResources->rollingStageWriteDurationMs = writeDuration;
      }
    }
    if (!writeError.isEmpty())
    {
      result.errorMessage = writeError;
      refreshPendingStageRowTelemetry();
      return false;
    }
    const qint64 committedRows = static_cast<qint64>(write.records->size());
    result.stageRowsCommitted =
      committedRows > std::numeric_limits<qint64>::max() - result.stageRowsCommitted
        ? std::numeric_limits<qint64>::max()
        : result.stageRowsCommitted + committedRows;
    refreshPendingStageRowTelemetry();
    return true;
  }
  catch (const DbWriteCoordinator::Cancelled&)
  {
    // The caller may already have moved the next validated batch out of
    // pending storage. Retain it before restoring the older in-flight
    // batch, so newest pending rows still win on canonical-key overlap.
    // Otherwise returning false here drops an entire validated batch while
    // its durable candidate IDs can still enter cancellation persistence.
    if (newerRecords != nullptr)
    {
      restoreStageWriteRecords(*newerRecords, newerBudget);
    }
    restoreStageWriteRecords(*write.records, write.bufferBudget);
    result.cancelled = true;
    return false;
  }
  catch (const std::exception& error)
  {
    result.errorMessage = QString::fromUtf8(error.what());
    refreshPendingStageRowTelemetry();
    return false;
  }
}

bool PipelineSlotRunner::submitStageRecordBatch(QVector<StageRecord> recordsToSubmit, const std::shared_ptr<PreparedStageBufferBudget>& bufferBudget)
{
  if (recordsToSubmit.isEmpty())
  {
    return true;
  }
  // Exactly one writer batch may be active. When the second 256-row buffer
  // fills, retire the first writer before handing off the second batch.
  if (inFlightStageWrite.has_value() && request.beforeStageWriteReapForTesting)
  {
    request.beforeStageWriteReapForTesting();
  }
  if (inFlightStageWrite.has_value()
      && !reapInFlightStageWrite(&recordsToSubmit, bufferBudget))
  {
    return false;
  }

  const auto records =
    std::make_shared<QVector<StageRecord>>(std::move(recordsToSubmit));
  const qint64 retainedBytes = bufferBudget ? stageRecordsRetainedBytes(*records) : 0;
  const auto timings = std::make_shared<InFlightStageWrite::Timings>();
  const qint64 queuedAtMs = QDateTime::currentMSecsSinceEpoch();
  try
  {
    std::future<QString> future = writeCoordinator->submitCancellable(
      [records,
       bufferBudget,
       timings,
       queuedAtMs,
       runId = this->runId,
       databasePath = request.databasePath,
       beforeStageWriteForTesting = this->beforeStageWriteForTesting](QSqlDatabase& writeDatabase) {
        // A released caller future must not release the Prepared buffer
        // reservation while this sole-writer callable still owns records.
        static_cast<void>(bufferBudget);
        timings->writerQueueDelayMs.store(
          qMax<qint64>(0, QDateTime::currentMSecsSinceEpoch() - queuedAtMs),
          std::memory_order_release);
        QElapsedTimer stageWriteTimer;
        stageWriteTimer.start();
        const auto stageWriteTimerGuard = qScopeGuard([&]() {
          timings->stageWriteDurationMs.store(
            stageWriteTimer.elapsed(), std::memory_order_release);
        });
        if (beforeStageWriteForTesting)
        {
          beforeStageWriteForTesting();
        }
        QString storageError;
        const qint64 estimatedGrowthBytes =
          qMax<qint64>(64LL * 1024LL, static_cast<qint64>(records->size()) * 4096LL);
        if (!dedup::DurableScanState::maintainStorageReserve(
              databasePath,
              estimatedGrowthBytes,
              nullptr,
              &storageError))
        {
          return storageError;
        }
        return writeStagedFileRecords(writeDatabase, *records, runId);
      },
      scanStopToken,
            DbWriteCoordinator::RunningCancellationPolicy::ReleaseCallerWhenRunning);
    inFlightStageWrite.emplace(
      InFlightStageWrite{records, bufferBudget, retainedBytes, timings, std::move(future)});
    if (bufferBudget)
    {
      preparedInFlightStageRows =
        preparedInFlightStageRows > std::numeric_limits<qint64>::max()
                                    - static_cast<qint64>(records->size())
          ? std::numeric_limits<qint64>::max()
          : preparedInFlightStageRows + static_cast<qint64>(records->size());
      preparedInFlightStageBytes = retainedBytes > std::numeric_limits<qint64>::max()
                                           - preparedInFlightStageBytes
                                     ? std::numeric_limits<qint64>::max()
                                     : preparedInFlightStageBytes + retainedBytes;
    }
    refreshPendingStageRowTelemetry();
    return true;
  }
  catch (const std::exception& error)
  {
    restoreStageWriteRecords(*records, bufferBudget);
    result.errorMessage = QString::fromUtf8(error.what());
    return false;
  }
}

std::shared_ptr<PreparedStageBufferBudget> PipelineSlotRunner::preparedStageBudget()
{
  if (operationResources == nullptr || !operationResources->deferRollingTailCommit)
  {
    return nullptr;
  }
  return operationResources->preparedStageBufferBudget;
}

void PipelineSlotRunner::enqueuePreparedDeferredBatch(QVector<StageRecord> records, const std::shared_ptr<PreparedStageBufferBudget>& bufferBudget)
{
  const qint64 retainedBytes = stageRecordsRetainedBytes(records);
  auto sharedRecords = std::make_shared<QVector<StageRecord>>(std::move(records));
  preparedDeferredStageBatches.push_back(
    PreparedDeferredStageBatch{sharedRecords, bufferBudget, retainedBytes});
  const qint64 batchRows = static_cast<qint64>(sharedRecords->size());
  preparedDeferredStageRows = batchRows > std::numeric_limits<qint64>::max()
                                       - preparedDeferredStageRows
                             ? std::numeric_limits<qint64>::max()
                             : preparedDeferredStageRows + batchRows;
  preparedDeferredStageBytes = retainedBytes > std::numeric_limits<qint64>::max()
                                        - preparedDeferredStageBytes
                                  ? std::numeric_limits<qint64>::max()
                                  : preparedDeferredStageBytes + retainedBytes;
  pendingStageBufferBudget.reset();
  refreshPendingStageRowTelemetry();
}

bool PipelineSlotRunner::submitPendingStageWrite(const bool forceBoundary)
{
  [[maybe_unused]] auto feederPhase = preparedFeederPhaseScope(
    RollingPreparedFeederPhase::StageWriterWait);
  if (pendingStageRecords.isEmpty() && preparedDeferredStageBatches.empty())
  {
    return true;
  }
  if (!authorizationEpochMatches())
  {
    clearAllBufferedStageRecords();
    result.errorMessage =
      QStringLiteral("Scope authorization epoch changed; staged scan rows were discarded.");
    return false;
  }

  // Prepared may retain a bounded deque of immutable 256-row batches while
  // Head owns the final transaction.  The optional shared budget accounts
  // only this extra backlog; without it, preserve the historical one-batch
  // fallback. No Prepared stage write can overtake Head in the single
  // writer queue.
  if (operationResources != nullptr && operationResources->deferRollingTailCommit
      && operationResources->rollingCommitGate)
  {
    const auto waitForHeadCommit = [&]() -> bool {
      [[maybe_unused]] auto waitPhase = preparedFeederPhaseScope(
        RollingPreparedFeederPhase::StageWriterWait);
      std::unique_lock lock(operationResources->rollingCommitGate->mutex);
      const auto gateReady = [&]() {
        return operationResources->rollingCommitGate->headCommitFinished
               || operationResources->rollingCommitGate->abortPrepared
               || cancellationRequested();
      };
      if (operationResources->rollingCommitGate->headCommitFinished)
      {
        return true;
      }
      if (request.observeRollingProducerWaitForTesting)
      {
        request.observeRollingProducerWaitForTesting(
          operationResources->rollingHeadSlotSequence);
      }
      QElapsedTimer producerWaitTimer;
      producerWaitTimer.start();
      // ScanControl::publishCancellation sets its flag without notifying
      // this gate, so bound the wait instead of relying on a wake-up.
      while (!gateReady())
      {
        operationResources->rollingCommitGate->condition.wait_for(
          lock, std::chrono::milliseconds(250));
      }
      const qint64 producerWaitMs = qMax<qint64>(0, producerWaitTimer.elapsed());
      operationResources->rollingValidatorIdleMs =
        producerWaitMs > std::numeric_limits<qint64>::max()
                             - operationResources->rollingValidatorIdleMs
          ? std::numeric_limits<qint64>::max()
          : operationResources->rollingValidatorIdleMs + producerWaitMs;
      if (!operationResources->rollingCommitGate->headCommitFinished)
      {
        result.cancelled = true;
        return false;
      }
      return true;
    };

    const auto budget = preparedStageBudget();
    // Include vector capacity and every retained string/hash buffer. The
    // queued batch uses the same accounting function, so admission cannot
    // approve a record-only estimate that later exceeds its permit.
    const qint64 pendingBytes = stageRecordsRetainedBytes(pendingStageRecords);
    const qint64 extraRowsInUse =
      preparedDeferredStageRows > std::numeric_limits<qint64>::max()
                                    - preparedInFlightStageRows
        ? std::numeric_limits<qint64>::max()
        : preparedDeferredStageRows + preparedInFlightStageRows;
    const qint64 extraBytesInUse =
      preparedDeferredStageBytes > std::numeric_limits<qint64>::max()
                                     - preparedInFlightStageBytes
        ? std::numeric_limits<qint64>::max()
        : preparedDeferredStageBytes + preparedInFlightStageBytes;
    const bool pendingFull = pendingStageRecords.size() >= kStageWriteBatchSize;
    bool canParkPending = false;
    if (pendingFull && !cancellationRequested())
    {
      if (budget)
      {
        const qint64 requestedRows = static_cast<qint64>(pendingStageRecords.size());
        const bool rowsFit = requestedRows <= budget->maximumExtraRows
                             && extraRowsInUse <= budget->maximumExtraRows - requestedRows;
        const auto requestedBytes = static_cast<std::uint64_t>(pendingBytes);
        const auto retainedBytes = static_cast<std::uint64_t>(extraBytesInUse);
        const bool bytesFit = requestedBytes <= budget->reservedBytes
                              && retainedBytes <= budget->reservedBytes - requestedBytes;
        canParkPending = rowsFit && bytesFit;
        if (!canParkPending && extraRowsInUse == 0 && extraBytesInUse == 0)
        {
          // An unexpectedly large path record must not turn optional
          // capacity into a deadlock. Release the optional permit and use
          // the bounded fallback for this slot.
          operationResources->preparedStageBufferBudget.reset();
          canParkPending = true;
        }
      }
      else
      {
        canParkPending = preparedDeferredStageBatches.empty();
      }
    }

    if (canParkPending)
    {
      QVector<StageRecord> deferred = std::move(pendingStageRecords);
      pendingStageRecords.clear();
      pendingStageRowsByPathKey.clear();
      const auto batchBudget = preparedStageBudget();
      enqueuePreparedDeferredBatch(std::move(deferred), batchBudget);
      if (!forceBoundary)
      {
        return true;
      }
    }
    // The gate flag is protected by its mutex. Do not inspect it here
    // without locking; a non-forced partial buffer can always remain local
    // while the producer continues, and the locked helper below handles
    // every boundary that must wait.
    if (!forceBoundary && !pendingFull)
    {
      return true;
    }
    if (!waitForHeadCommit())
    {
      return false;
    }
  }

  while (!preparedDeferredStageBatches.empty())
  {
    PreparedDeferredStageBatch deferred = std::move(preparedDeferredStageBatches.front());
    preparedDeferredStageBatches.pop_front();
    preparedDeferredStageRows = qMax<qint64>(
      0, preparedDeferredStageRows - static_cast<qint64>(deferred.records->size()));
    preparedDeferredStageBytes = qMax<qint64>(
      0, preparedDeferredStageBytes - deferred.retainedBytes);
    refreshPendingStageRowTelemetry();
    if (!submitStageRecordBatch(
          std::move(*deferred.records), deferred.budget))
    {
      return false;
    }
  }
  if (pendingStageRecords.isEmpty())
  {
    return true;
  }
  QVector<StageRecord> pending = std::move(pendingStageRecords);
  pendingStageRecords.clear();
  pendingStageRowsByPathKey.clear();
  const auto pendingBudget = std::move(pendingStageBufferBudget);
  refreshPendingStageRowTelemetry();
  return submitStageRecordBatch(std::move(pending), pendingBudget);
}

bool PipelineSlotRunner::flushStageWriteBatch()
{
  if (!authorizationEpochMatches())
  {
    clearAllBufferedStageRecords();
    result.errorMessage =
      QStringLiteral("Scope authorization epoch changed; staged scan rows were discarded.");
    return false;
  }
  return submitPendingStageWrite(true) && reapInFlightStageWrite();
}

bool PipelineSlotRunner::queueStageRecord(StageRecord record)
{
  if (record.pathKey.isEmpty())
  {
    return true;
  }

  const auto existingIt = pendingStageRowsByPathKey.constFind(record.pathKey);
  if (existingIt != pendingStageRowsByPathKey.cend())
  {
    pendingStageRecords[existingIt.value()] = std::move(record);
    return true;
  }

  pendingStageRowsByPathKey.insert(record.pathKey, static_cast<int>(pendingStageRecords.size()));
  pendingStageRecords.push_back(std::move(record));
  refreshPendingStageRowTelemetry();
  if (pendingStageRecords.size() >= kStageWriteBatchSize)
  {
    return submitPendingStageWrite();
  }
  return true;
}

bool PipelineSlotRunner::returnCurrentTakeFileLeases()
{
  QSet<qint64> ids = durableLeasedJobIds;
  for (const qint64 id : std::as_const(durableAcceptedIds))
  {
    ids.insert(id);
  }
  for (const qint64 id : std::as_const(durableRejectedIds))
  {
    ids.insert(id);
  }
  QVector<qint64> orderedIds(ids.cbegin(), ids.cend());
  std::sort(orderedIds.begin(), orderedIds.end());
  const auto beforeReturnCurrentTakeFileLeases =
    request.beforeReturnCurrentTakeFileLeasesForTesting;
  const bool returningPreparedLeases = preparedRollingPass;
  const auto retainPrimaryLeaseReturnError = [&](const QString& cleanupError) {
    // The returned ScanResult may have moved before scope guards run.
    // Keep recovery intent independent of its moved-from error string.
    durableLeaseRecoveryRequested = true;
    if (result.errorMessage.isEmpty())
    {
      result.errorMessage = cleanupError;
      return;
    }
    if (!cleanupError.isEmpty() && cleanupError != result.errorMessage)
    {
      qCWarning(dedup::diagnostics::scan).noquote()
        << QStringLiteral("Lease return failed after the primary scan error: %1")
             .arg(cleanupError);
    }
  };
  try
  {
    const QString leaseError =
      writeCoordinator
        ->submit(
          [sessionId = durableSession.sessionId,
           orderedIds,
           beforeReturnCurrentTakeFileLeases,
           returningPreparedLeases](QSqlDatabase& writeDatabase) {
            if (beforeReturnCurrentTakeFileLeases)
            {
              beforeReturnCurrentTakeFileLeases(returningPreparedLeases);
            }
            QString error;
            if (!dedup::DurableScanState::returnLeasedFileJobs(
                  writeDatabase, sessionId, orderedIds, &error))
            {
              return error;
            }
            return QString{};
          })
        .get();
    if (!leaseError.isEmpty())
    {
      retainPrimaryLeaseReturnError(leaseError);
      return false;
    }
    return true;
  }
  catch (const std::exception& error)
  {
    retainPrimaryLeaseReturnError(QString::fromUtf8(error.what()));
    return false;
  }
}

void PipelineSlotRunner::settlePreparedLeasesBeforeEarlyReturn()
{
  if (
    !preparedRollingPass
    || (durableLeasedJobIds.isEmpty() && durableAcceptedIds.isEmpty()
        && durableRejectedIds.isEmpty()))
  {
    return;
  }
  if (returnCurrentTakeFileLeases())
  {
    durableLeaseReturnGuardDismissed = true;
    durableLeasedJobIds.clear();
    durableAcceptedIds.clear();
    durableRejectedIds.clear();
    preparedLeaseRecoveryIds.clear();
  }
}

bool PipelineSlotRunner::returnCurrentTakeCacheValidationLeases()
{
  QVector<QByteArray> keys(
    cacheValidationRequeueLeasedKeys.cbegin(), cacheValidationRequeueLeasedKeys.cend());
  std::ranges::sort(keys);
  try
  {
    const QString leaseError =
      writeCoordinator
        ->submit([keys](QSqlDatabase& writeDatabase) {
          QString error;
          if (!dedup::DurableScanState::returnCacheValidationRequeue(
                writeDatabase, keys, &error))
          {
            return error;
          }
          return QString{};
        })
        .get();
    if (!leaseError.isEmpty())
    {
      result.errorMessage = leaseError;
      return false;
    }
    cacheValidationRequeueLeasedKeys.clear();
    cacheValidationRequeueAcceptedKeys.clear();
    cacheValidationRequeueRejectedKeys.clear();
    return true;
  }
  catch (const std::exception& error)
  {
    result.errorMessage = QString::fromUtf8(error.what());
    return false;
  }
}

ScanResult PipelineSlotRunner::commitCancelledRun()
{
  result.cancelled = true;
  // Prepared-slot work is intentionally never made actionable on Cancel.
  // It may have validated records in its two local buffers, and its bounded
  // stage prefix may already have crossed Head's gate. Keep its exact file
  // leases while synchronously draining the partial run; the final atomic
  // cleanup returns those leases together with the Prepared role marker so
  // a concurrent Head cannot re-lease them in an intermediate state.
  if (operationResources != nullptr && operationResources->deferRollingTailCommit)
  {
    const qsizetype preparedLeaseCount = durableLeasedJobIds.size();
    bool preparedExactCleanupSucceeded = false;
    result.cancellationStep = dedup::ScanCancellationStep::ReturningPrepared;
    result.waitDetail = QStringLiteral("Returning Prepared slot leases to the durable frontier.");
    clearAllBufferedStageRecords();
    static_cast<void>(reapInFlightStageWrite());
    // Head and Prepared lease from the same durable session. Returning the
    // whole session here races Head's ordered commit and can reset its jobs
    // to Pending just before finishFileCandidates(). Keep this Prepared
    // prefix leased while its stage rows are discarded; the final helper
    // returns only these exact IDs in the same transaction that retires the
    // reserved run and its role marker.
    if (!cleanupStagedRun())
    {
      durableLeaseRecoveryRequested = true;
      if (result.errorMessage.isEmpty())
      {
        result.errorMessage = QStringLiteral(
          "Cancelled prepared staged cleanup could not finish; exact recovery remains pending.");
      }
    }
    else
    {
      const qint64 exactCleanupRunId = exactPreparedRunId > 0 ? exactPreparedRunId : runId;
      QVector<qint64> exactPreparedLeaseIds = preparedLeaseRecoveryIds;
      std::ranges::sort(exactPreparedLeaseIds);
      const std::optional<PreparedLeaseRecoverySnapshot> exactProof =
        preparedLeaseRecoveryIds.isEmpty()
          ? std::nullopt
          : std::optional<PreparedLeaseRecoverySnapshot>{
              PreparedLeaseRecoverySnapshot{
                durableSession.sessionId, exactCleanupRunId,
                std::move(exactPreparedLeaseIds)}};
      QString exactCleanupError;
      if (exactCleanupRunId <= 0)
      {
        exactCleanupError = QStringLiteral(
          "Cancelled prepared scan work has no valid reserved run for exact cleanup.");
      }
      else
      {
        try
        {
          const auto preparedLeaseReturnHook =
            request.beforeReturnCurrentTakeFileLeasesForTesting;
          exactCleanupError =
            writeCoordinator
              ->submitCancellable(
                [exactCleanupRunId, exactProof, preparedLeaseReturnHook](
                  QSqlDatabase& writeDatabase) {
                  if (preparedLeaseReturnHook)
                  {
                    preparedLeaseReturnHook(true);
                  }
                  return cleanupPreparedLeaseAndRun(
                    writeDatabase, exactCleanupRunId, exactProof);
                },
                std::stop_token{},
                DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
              .get();
        }
        catch (const std::exception& error)
        {
          exactCleanupError = QString::fromUtf8(error.what());
        }
        catch (...)
        {
          exactCleanupError = QStringLiteral(
            "An unknown writer failure interrupted Prepared exact cleanup.");
        }
      }
      if (!exactCleanupError.isEmpty())
      {
        durableLeaseRecoveryRequested = true;
        if (result.errorMessage.isEmpty())
        {
          result.errorMessage = QStringLiteral(
            "Cancelled prepared lease/run cleanup could not finish; exact recovery remains pending. %1")
              .arg(exactCleanupError);
        }
      }
      else
      {
        durableLeaseReturnGuardDismissed = true;
        durableLeasedJobIds.clear();
        durableAcceptedIds.clear();
        durableRejectedIds.clear();
        preparedLeaseRecoveryIds.clear();
        preparedExactCleanupSucceeded = true;
      }
    }
    if (operationResources->rollingCommitGate)
    {
      operationResources->rollingCommitGate->requestPreparedAbort();
    }
    // A failed exact return or asynchronous run cleanup remains owned by
    // the outer coordinator.  A locally returned slot may announce its
    // boundary only after both exact cleanup proofs succeed; retirement
    // remains the fallback owner for slots that finish returning later.
    const bool localPreparedReturn =
      result.terminationReason == dedup::ScanTerminationReason::PreparedSlotTimeout
      && !sharedCancellationRequested() && authorizationEpochMatches();
    if (localPreparedReturn)
    {
      // The helper used its cancellation-shaped cleanup path internally,
      // but the returned slot result is not an operation cancellation.  Its
      // validated prefix never crossed Head's publication gate, so these
      // local work counters must not be merged into Head and then counted
      // again when the durable frontier is replayed.  Keep plan/wait
      // telemetry and the typed reason, but report only the durable prefix.
      const bool preparedPublicationCrossed =
        result.committedResultsAvailable
        || result.committedResultsGeneration > 0
        || result.committedFileResults > 0;
      if (!preparedPublicationCrossed)
      {
        result.processed = 0;
        result.total = 0;
        result.skippedCloudFiles = 0;
        result.skippedUnreadableFiles = 0;
        result.skippedDirectories = 0;
        result.skippedInvalidEntries = 0;
        result.changedFilesProcessed = 0;
        result.validatedCandidates = 0;
        result.reusedHashes = 0;
        result.contentHashedFiles = 0;
        result.contentHashedBytes = 0;
        result.validationFilesPerSecond = 0.0;
        result.hashMiBPerSecond = 0.0;
        result.stageRowsCommitted = 0;
        result.committedResultsAvailable = false;
        result.committedResultsGeneration = 0;
        result.committedFileResults = 0;
      }
      result.cancelled = false;
      result.cancellationOrigin = dedup::ScanCancellationOrigin::None;
      if (preparedExactCleanupSucceeded && request.observeRollingSlotForTesting
          && operationResources->rollingCommitGate
          && operationResources->rollingHeadSlotSequence > 0
          && operationResources->rollingCommitGate->claimReturnedNotification())
      {
        request.observeRollingSlotForTesting(
          operationResources->rollingHeadSlotSequence, QStringLiteral("returned"));
      }
      qCInfo(dedup::diagnostics::scan).noquote()
        << QStringLiteral(
             "Prepared rolling slot returned locally (run=%1 sequence=%2 leases=%3); shared scan remains running.")
             .arg(runId)
             .arg(operationResources->rollingHeadSlotSequence)
             .arg(preparedLeaseCount);
    }
    return result;
  }
  // Cancellation may arrive while the writer owns the first batch and the
  // scan thread is filling the second. Reaping releases or completes that
  // task and restores any non-observed rows before partial persistence takes
  // ownership. The single coordinator serializes a still-running idempotent
  // stage upsert ahead of the persistence task.
  static_cast<void>(reapInFlightStageWrite());
  if (!journalLeaseIds.isEmpty())
  {
    // A journal page is one indivisible cache/lease/cursor boundary. Keep
    // earlier committed pages, but never pass this page's stage rows to the
    // generic partial merge. The exact journal guard discards them before
    // returning its lease, including any in-flight writer prefix.
    clearAllBufferedStageRecords();
    if (returnCurrentTakeFileLeases())
    {
      durableLeaseReturnGuardDismissed = true;
      durableLeasedJobIds.clear();
      durableAcceptedIds.clear();
      durableRejectedIds.clear();
    }
    result.cancellationStep = dedup::ScanCancellationStep::StoppingAdmissions;
    result.waitDetail = QStringLiteral("Returning the uncommitted journal page for retry.");
    emitProgress(
      QStringLiteral("Cancelled. Previously committed progress was preserved."),
      result.processed, result.total);
    return result;
  }
  const bool epochStillAuthorized = authorizationEpochMatches();
  const bool ownsPartialCommit = result.errorMessage.isEmpty() && epochStillAuthorized
                                 && scanControl != nullptr
                                 && scanControl->tryOwnPartialCommit(request.context.dataEpoch);
  if (!ownsPartialCommit)
  {
    clearPendingStageRecords();
    cleanupStagedRun();
    emitProgress(
      QStringLiteral("Scan stopped safely; current partial rows were not eligible to persist."),
      result.processed,
      result.total);
    return result;
  }
  result.cancellationStep = dedup::ScanCancellationStep::SavingHead;
  result.waitDetail = QStringLiteral("Saving the validated Head slot atomically.");
  if (
    currentRunAlreadyFinalized && pendingStageRecords.isEmpty()
    && durableAcceptedIds.isEmpty() && durableRejectedIds.isEmpty())
  {
    const bool deferSessionRecovery = preparedWorkOutstanding();
    if (deferSessionRecovery)
    {
      // A completed Head can still be retiring a Prepared successor. Do not
      // wait for or reset that shared session here; operation retirement will
      // recover the explicit session after the successor's exact cleanup.
      if (operationResources != nullptr)
      {
        operationResources->deferredDurableLeaseRecoverySessionId =
          durableSession.sessionId;
      }
    }
    else if (!returnDurableLeases())
    {
      result.errorMessage =
        QStringLiteral("Cancelled scan work could not be returned to the durable frontier.");
      return result;
    }
    if (!deferSessionRecovery)
    {
      durableLeaseReturnGuardDismissed = true;
    }
    durableLeasedJobIds.clear();
    emitProgress(
      QStringLiteral("Cancelled. Previously committed verified progress was preserved."),
      result.processed,
      result.total);
    return result;
  }

  QVector<StageRecord> pendingRecords = std::move(pendingStageRecords);
  clearPendingStageRecords();
  QVector<qint64> acceptedIds = std::move(durableAcceptedIds);
  QVector<qint64> rejectedIds = std::move(durableRejectedIds);
  std::shared_ptr<std::promise<void>> ownedCompletion;
  std::future<void> ownedCompletionFuture;
  if (ownsWriteCoordinator)
  {
    ownedCompletion = std::make_shared<std::promise<void>>();
    ownedCompletionFuture = ownedCompletion->get_future();
  }
  const auto requestedCompletion = request.partialPersistenceFinished;
  auto completion = [ownedCompletion,
                     requestedCompletion](const PartialScanPersistenceResult& persistenceResult) {
    if (ownedCompletion)
    {
      try
      {
        ownedCompletion->set_value();
      }
      catch (const std::future_error&)
      {
        // The pump guarantees one completion. A defensive promise failure
        // must not suppress the caller-provided observation.
        logDatabaseWarningNoexcept(
          "Partial scan persistence completion promise rejected its terminal value; "
          "continuing external notification.");
      }
    }
    if (requestedCompletion)
    {
      requestedCompletion(persistenceResult);
    }
  };

  // A bounded scan can cross several durable takes before cancellation is
  // observed at the final publication fence.  Those takes may have staged
  // rows under their own unfinished run ids.  Fold the rows belonging to
  // this operation into the current cancellation run before starting the
  // partial merge; otherwise the current run can be empty while earlier
  // staged prefixes are later mistaken for disposable stale work.
  if (firstRunIdThisTake > 0 && firstRunIdThisTake < runId && durableSession.sessionId > 0)
  {
    try
    {
      const QString absorbError =
        writeCoordinator
          ->submitCancellable(
            [sessionId = durableSession.sessionId,
             firstRunId = firstRunIdThisTake,
             currentRunId = runId](QSqlDatabase& writeDatabase) {
              if (!writeDatabase.transaction())
              {
                return writeDatabase.lastError().text();
              }
              const auto rollback = [&](const QString& error) {
                writeDatabase.rollback();
                return error;
              };
              // Each bounded take normally owns a distinct run id, while
              // the path key remains unique within that run.  A cancellation
              // at the final publication fence must fold those prefixes
              // into one partial run; retain the newest staged row for each
              // path first so the run-local uniqueness constraint is not
              // violated by the rebinding below.
              QSqlQuery deduplicate(writeDatabase);
              if (!deduplicate.prepare(QStringLiteral(
                    "DELETE FROM scan_stage_files "
                    "WHERE discovery_session_id = ? AND last_seen_run >= ? "
                    "AND last_seen_run <= ? AND rowid NOT IN ("
                    "SELECT MAX(rowid) FROM scan_stage_files "
                    "WHERE discovery_session_id = ? AND last_seen_run >= ? "
                    "AND last_seen_run <= ? GROUP BY dir_id, leaf_name)")))
              {
                return rollback(deduplicate.lastError().text());
              }
              deduplicate.bindValue(0, sessionId);
              deduplicate.bindValue(1, firstRunId);
              deduplicate.bindValue(2, currentRunId);
              deduplicate.bindValue(3, sessionId);
              deduplicate.bindValue(4, firstRunId);
              deduplicate.bindValue(5, currentRunId);
              if (!deduplicate.exec())
              {
                return rollback(deduplicate.lastError().text());
              }
              QSqlQuery absorb(writeDatabase);
              if (!absorb.prepare(QStringLiteral(
                    "UPDATE scan_stage_files SET last_seen_run = ? "
                    "WHERE discovery_session_id = ? AND last_seen_run >= ? "
                    "AND last_seen_run < ?")))
              {
                return rollback(absorb.lastError().text());
              }
              absorb.bindValue(0, currentRunId);
              absorb.bindValue(1, sessionId);
              absorb.bindValue(2, firstRunId);
              absorb.bindValue(3, currentRunId);
              if (!absorb.exec())
              {
                return rollback(absorb.lastError().text());
              }

              // The absorbed rows no longer belong to their old unfinished
              // reservations. Remove only run records that have no staged
              // or canonical rows left, preserving any run that already
              // crossed a real publication boundary.
              QSqlQuery removeEmptyRuns(writeDatabase);
              if (!removeEmptyRuns.prepare(QStringLiteral(
                    "DELETE FROM scan_runs WHERE id >= ? AND id < ? "
                    "AND finished_ms = 0 "
                    "AND NOT EXISTS(SELECT 1 FROM scan_stage_files "
                                   "WHERE last_seen_run = scan_runs.id) "
                    "AND NOT EXISTS(SELECT 1 FROM files "
                                   "WHERE last_seen_run = scan_runs.id)")))
              {
                return rollback(removeEmptyRuns.lastError().text());
              }
              removeEmptyRuns.bindValue(0, firstRunId);
              removeEmptyRuns.bindValue(1, currentRunId);
              if (!removeEmptyRuns.exec())
              {
                return rollback(removeEmptyRuns.lastError().text());
              }
              if (!writeDatabase.commit())
              {
                const QString error = writeDatabase.lastError().text();
                writeDatabase.rollback();
                return error;
              }
              return QString{};
            },
            std::stop_token{},
            DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
          .get();
      if (!absorbError.isEmpty())
      {
        result.errorMessage = absorbError;
        cleanupStagedRun();
        return result;
      }
    }
    catch (const std::exception& error)
    {
      result.errorMessage = QString::fromUtf8(error.what());
      cleanupStagedRun();
      return result;
    }
  }

  // A Prepared successor shares this discovery session with the cancelling
  // Head.  The asynchronous partial pump must not reset the whole session
  // while Prepared still owns its exact file prefix; operation retirement
  // returns the remaining Head/directory leases after that prefix settles.
  const bool deferSessionLeaseReturn = preparedWorkOutstanding();
  result.partialPersistenceScheduled = StagedRunCleanupPump::startPartial(
    writeCoordinator,
    runId,
    durableSession.sessionId,
    stagedCleanupBatchSize,
    std::move(pendingRecords),
    std::move(acceptedIds),
    std::move(rejectedIds),
    std::move(completion),
    request.beforeAsyncStagedRunCleanupBatchForTesting,
    [summary = operationResources ? operationResources->durableBreakdown : nullptr,
     session = durableSession.sessionId, epoch = request.context.dataEpoch,
     generation = durableSession.generation](const dedup::CandidateMembershipCheckDelta& receipt) {
      if (!summary)
      {
        return ScanUniqueCheckedSnapshot{};
      }
      // Cancellation already stopped new completions; its atomic saved
      // prefix is the new durable base. Retract all provisional ownership
      // before publishing the terminal receipt, including returned Prepared
      // work, which can never be made actionable by this Head boundary.
      summary->applyUniqueCheckedReceipt(
        receipt, session, epoch, generation, std::nullopt, {}, true);
      return summary->currentUniqueSnapshot();
    },
    deferSessionLeaseReturn);
  if (!result.partialPersistenceScheduled)
  {
    cleanupStagedRun();
    emitProgress(
      QStringLiteral("Cancelled; partial-result persistence could not be queued."),
      result.processed,
      result.total);
    return result;
  }
  if (operationResources != nullptr)
  {
    if (deferSessionLeaseReturn)
    {
      operationResources->deferredDurableLeaseRecoverySessionId =
        durableSession.sessionId;
    }
    else
    {
      operationResources->partialPersistenceLeaseOwnerSessionId =
        durableSession.sessionId;
    }
  }
  durableLeaseReturnGuardDismissed = true;
  durableLeasedJobIds.clear();

  emitProgress(
    QStringLiteral("Cancelled. Saving validated results without removing older index entries..."),
    result.processed,
    result.total);

  if (ownsWriteCoordinator)
  {
    // Direct ScanWorker callers own no longer-lived writer. Wait here so
    // destruction cannot cancel the queued persistence task. Production
    // AppController supplies a process-owned writer and remains asynchronous.
    static_cast<void>(ownedCompletionFuture.get());
  }
  return result;
}

ScanResult PipelineSlotRunner::commitCancelledOrRollback()
{
  if (preparedSuccessorPending)
  {
    // The current Head transaction already committed.  Returning this
    // continuation is a successful hand-off, not a cancellation or
    // rollback. Keep the foreground discovery owner active while Prepared
    // is still validating; the operation wrapper will only wait at the
    // next pass boundary after this bounded service opportunity.
    if (servicePreparedDiscoveryWhileWaiting
        && !servicePreparedDiscoveryWhileWaiting())
    {
      return result;
    }
    return result;
  }
  // commitCancelledRun owns the final fail-closed arbitration: only a
  // CancelRequested ScanControl with the unchanged epoch may persist.
  return result.cancelled ? commitCancelledRun() : rollbackAndClose(result.errorMessage);
}

void PipelineSlotRunner::beginCancellationMode()
{
  if (cancellationMode)
  {
    return;
  }
  cancellationMode = true;
  const bool localPreparedReturn =
    preparedAbortRequested() && !sharedCancellationRequested() && authorizationEpochMatches();
  if (localPreparedReturn)
  {
    // The successor slot has its own bounded lifetime.  Returning it must
    // stop only this helper's scheduler work; propagating the local timeout
    // through the shared ScanControl would cancel the foreground Head too.
    result.terminationReason = dedup::ScanTerminationReason::PreparedSlotTimeout;
    result.waitReason = dedup::ScanWaitReason::None;
    result.cancellationStep = dedup::ScanCancellationStep::ReturningPrepared;
    result.rollingHeadSlotState = QStringLiteral("returning");
    result.rollingHeadSlotStateCode = dedup::RollingSlotState::Returning;
    result.waitDetail = QStringLiteral(
      "Prepared rolling slot readiness deadline elapsed; returning its leases locally.");
    qCInfo(dedup::diagnostics::scan).noquote()
      << QStringLiteral(
           "Prepared rolling slot readiness timed out; returning locally without cancelling "
           "the foreground scan (run=%1 sequence=%2).")
           .arg(runId)
           .arg(operationResources != nullptr ? operationResources->rollingHeadSlotSequence : 0);
  }
  else
  {
    result.phase = dedup::ScanPhase::Cancelling;
    result.waitReason = dedup::ScanWaitReason::CancellationPersistence;
    result.waitDetail = QStringLiteral("Stopping new scan admissions.");
    result.cancellationStep = dedup::ScanCancellationStep::StoppingAdmissions;
  }
  cancelScheduledWork();
  resourceGovernor->notifyWaiters();
  operationHandleBudget->notifyWaiters();
  // Keep queued hash futures observable. Clearing the pool can remove queued QtConcurrent work
  // while inFlightHashTasks still waits on the associated futures during cancellation/shutdown.
  // The queued tasks all observe the cancel token at entry and exit quickly without hashing.
}

void PipelineSlotRunner::applyRollingAdaptiveTarget(const qint64 commitDurationMs, const qint64 slotStartedMs, const qint64 committedCandidates, const qint64 validatedCandidates, const qint64 reusedHashes, OperationResources* metricSource, const qint64 reservedSlotCandidates, const qint64 queueReadyCandidates)
{
    if (operationResources == nullptr)
    {
      return;
    }
    metricSource = metricSource != nullptr ? metricSource : operationResources;
    const dedup::WorkScheduler::TelemetrySnapshot adaptiveSchedulerTelemetry =
      workScheduler->telemetrySnapshot();
    qint64 metadataP95Ms = 0;
    double metadataThroughput = 0.0;
    for (const dedup::WorkScheduler::DeviceTelemetry& device : adaptiveSchedulerTelemetry.devices)
    {
      metadataP95Ms = qMax<qint64>(
        metadataP95Ms,
        static_cast<qint64>(qMin<std::uint64_t>(
          device.metadataValidationP95Nanoseconds / 1'000'000ULL,
          static_cast<std::uint64_t>(std::numeric_limits<qint64>::max()))));
      metadataThroughput +=
        static_cast<double>(device.metadataValidationThroughputPerSecond);
    }
    const bool throughputRegressed =
      operationResources->rollingMetadataThroughputReference > 0.0
      && metadataThroughput > 0.0
      && metadataThroughput
           < operationResources->rollingMetadataThroughputReference * 0.90;
    if (metadataThroughput > 0.0
        && operationResources->rollingMetadataThroughputReference <= 0.0)
    {
      operationResources->rollingMetadataThroughputReference = metadataThroughput;
    }
    const qint64 slotNowMs = operationResources->rollingCoordinator
                               ? operationResources->rollingCoordinator->monotonicMilliseconds(
                                   request.rollingMonotonicMillisecondsForTesting)
                               : metricSource->rollingSlotStartedMs + 1;
    const qint64 evaluatedReservedSlotCandidates =
      reservedSlotCandidates > 0
        ? reservedSlotCandidates
        : (metricSource->rollingReservedTargetCandidates > 0
             ? metricSource->rollingReservedTargetCandidates
             : committedCandidates);
    const qint64 adaptiveCommittedCandidates =
      request.rollingAdaptiveTreatPhysicalLeaseAsFullSlotForTesting
        && evaluatedReservedSlotCandidates > 0
      ? evaluatedReservedSlotCandidates
      : committedCandidates;
    const qint64 rateCommittedCandidates =
      request.rollingAdaptiveTreatPhysicalLeaseAsFullSlotForTesting
        ? adaptiveCommittedCandidates
        : committedCandidates;
    const qint64 estimatedQueueReadyCandidates =
      queueReadyCandidates > 0
        ? queueReadyCandidates
        : metricSource->rollingQueueReadyCandidates;
    const bool queueReadyEstimateKnown =
      queueReadyCandidates > 0 || metricSource->rollingQueueReadyKnown;
    const bool writerQueueDelayed = metricSource->rollingWriterQueueDelayMs >= 250;
    metricSource->rollingConsecutiveWriterBacklogSamples = writerQueueDelayed
                                                             ? metricSource->rollingConsecutiveWriterBacklogSamples + 1
                                                             : 0;
    const RollingAdaptiveCommitTelemetry telemetry{
      .committedSlotCandidates = adaptiveCommittedCandidates,
      .reservedSlotCandidates = evaluatedReservedSlotCandidates,
      .queueReadyCandidates = estimatedQueueReadyCandidates,
      .queueReadyEstimateKnown = queueReadyEstimateKnown,
      .commitDurationMs = commitDurationMs,
      .slotDurationMs = qMax<qint64>(1, slotNowMs - slotStartedMs),
      .writerQueueDelayMs = metricSource->rollingWriterQueueDelayMs,
      .writerBacklog = metricSource->rollingConsecutiveWriterBacklogSamples >= 2,
      .metadataP95Ms = metadataP95Ms,
      .validatedCandidates = validatedCandidates,
      .reusedHashes = request.rollingAdaptiveAssumeCacheReuseForTesting
                        ? validatedCandidates
                        : reusedHashes,
      .committedRowsPerSecond =
        rateCommittedCandidates > 0 && slotNowMs > slotStartedMs
          ? static_cast<double>(rateCommittedCandidates) * 1000.0
              / static_cast<double>(slotNowMs - slotStartedMs)
          : 0.0,
      .validationThroughputRegressed = throughputRegressed,
      .walSampleSufficient = operationResources->rollingWalSampleCount >= 3,
       .resourceAdmissionAllowed = metricSource->rollingSlotResourceAdmissionAllowed,
       .slotAdmissionAllowed = metricSource->rollingSlotResourceAdmissionAllowed,
       .walPressure = !metricSource->rollingSlotResourceAdmissionAllowed,
       .hardResourcePressure = !metricSource->rollingSlotResourceAdmissionAllowed,
       .slowVolumePressure = metricSource->rollingSlowVolumePressure,
     };
    RollingAdaptiveDecision decision = ScanWorker::evaluateRollingAdaptiveCommit(
      operationResources->rollingAdaptivePolicy, telemetry);
    if (request.rollingPipelineSlotLimitOverrideForTesting > 0)
    {
      decision.state.nextSlotCandidates = qBound<qint64>(
        qint64{1},
        request.rollingPipelineSlotLimitOverrideForTesting,
        dedup::kMaximumPendingDiscoveryFiles);
    }
    operationResources->rollingAdaptivePolicy = decision.state;
    operationResources->rollingAdaptiveTargetCandidates =
      ScanWorker::boundedRollingSlotTarget(decision.state.nextSlotCandidates, 0);
    operationResources->rollingHealthyCommittedSlots =
      decision.state.consecutiveHealthy4096Commits;
    metricSource->rollingAdaptivePolicySourceSequence = qMax(
      metricSource->rollingAdaptivePolicySourceSequence,
      metricSource->rollingHeadSlotSequence);
    if (request.observeRollingAdaptiveDecisionForTesting)
    {
      request.observeRollingAdaptiveDecisionForTesting(decision);
    }
    if (request.observeRollingAdaptiveHistoryForTesting)
    {
      request.observeRollingAdaptiveHistoryForTesting(
        metricSource->rollingHeadSlotSequence,
        metricSource->rollingWalBytesPerRowSamples.size(),
        metricSource->rollingCandidateBytesSamples.size(),
        metricSource->rollingObservedP95WalBytesPerRow,
        metricSource->rollingObservedP95CandidateBytes);
    }
    const auto adaptiveReasonName = [](const RollingAdaptiveDecisionReason reason) {
      switch (reason)
      {
      case RollingAdaptiveDecisionReason::HealthyCommit:
        return QStringLiteral("healthy commit");
      case RollingAdaptiveDecisionReason::GrewToNormal:
        return QStringLiteral("returned to normal 4096 floor");
      case RollingAdaptiveDecisionReason::GrewToMaximum:
        return QStringLiteral("grew to 8192");
      case RollingAdaptiveDecisionReason::EmergencyPressure:
        return QStringLiteral("hard resource pressure");
      case RollingAdaptiveDecisionReason::Cooldown:
        return QStringLiteral("trial cooldown");
      case RollingAdaptiveDecisionReason::UnhealthyCommit:
        return QStringLiteral("slow commit telemetry");
      case RollingAdaptiveDecisionReason::TrialAccepted:
        return QStringLiteral("8192 trial accepted");
      case RollingAdaptiveDecisionReason::TrialRejected:
        return QStringLiteral("8192 trial rejected");
      case RollingAdaptiveDecisionReason::TrialAwaitingActualSlot:
        return QStringLiteral("8K trial armed; waiting for an actual 8192 reservation");
      case RollingAdaptiveDecisionReason::TrialInconclusive:
        return QStringLiteral("8192 trial incomplete; retaining trial for next full slot");
      case RollingAdaptiveDecisionReason::WaitingForQueueReady:
        return QStringLiteral("waiting for 8192 candidates to be ready");
      case RollingAdaptiveDecisionReason::WaitingForWalSamples:
        return QStringLiteral("waiting for WAL samples");
      case RollingAdaptiveDecisionReason::RecoveredFromHardPressure:
        return QStringLiteral("hard pressure cleared; retrying 4096");
      case RollingAdaptiveDecisionReason::Unchanged:
      default:
        return QStringLiteral("unchanged");
      }
    };
    const QString adaptiveReason = adaptiveReasonName(decision.reason);
    metricSource->rollingAdaptiveDecisionReason = adaptiveReason;
    operationResources->rollingAdaptiveDecisionReason = adaptiveReason;
    if (operationResources->rollingCoordinator != nullptr)
    {
      std::lock_guard lock(operationResources->rollingCoordinator->mutex);
      const qint64 nowMs = qMax<qint64>(1, slotNowMs);
      // The first rolling publication used to start the rate clock at the
      // same timestamp as its commit and then divide by a one-millisecond
      // floor.  A normal 4,096-row commit could therefore be presented as
      // millions of files per second for the first telemetry packet.  Rate
      // this operation from its monotonic origin and withhold the value
      // until a meaningful one-second interval has elapsed.
      if (operationResources->rollingCoordinator->committedRateStartMs < 0)
      {
        operationResources->rollingCoordinator->committedRateStartMs = 0;
      }
      operationResources->rollingCoordinator->committedCandidates =
        operationResources->rollingCoordinator->committedCandidates >
            std::numeric_limits<qint64>::max() - committedCandidates
          ? std::numeric_limits<qint64>::max()
          : operationResources->rollingCoordinator->committedCandidates + committedCandidates;
      const qint64 elapsedMs = qMax<qint64>(0,
        nowMs - operationResources->rollingCoordinator->committedRateStartMs);
      constexpr qint64 kMinimumMeaningfulCommittedRateIntervalMs = 1'000;
      operationResources->rollingCoordinator->committedFilesPerSecond =
        elapsedMs >= kMinimumMeaningfulCommittedRateIntervalMs
          ? static_cast<double>(operationResources->rollingCoordinator->committedCandidates)
              * 1000.0 / static_cast<double>(elapsedMs)
          : 0.0;
      metricSource->rollingCommittedFilesPerSecond =
        operationResources->rollingCoordinator->committedFilesPerSecond;
      operationResources->rollingCommittedFilesPerSecond =
        operationResources->rollingCoordinator->committedFilesPerSecond;
    }
    qCInfo(dedup::diagnostics::scan).noquote()
      << QStringLiteral(
           "Adaptive rolling slot reserved=%1 next=%2 after commit=%3 ms, slot=%4 ms, writer-delay=%5 ms, queue-ready=%6, reason=%7.")
           .arg(evaluatedReservedSlotCandidates)
           .arg(operationResources->rollingAdaptiveTargetCandidates)
           .arg(commitDurationMs)
           .arg(qMax<qint64>(1, slotNowMs - slotStartedMs))
           .arg(metricSource->rollingWriterQueueDelayMs)
           .arg(estimatedQueueReadyCandidates)
           .arg(adaptiveReason);
}

bool PipelineSlotRunner::commitProgressiveBatch(const bool announceCommittedResults, bool createNextRun)
{
  [[maybe_unused]] auto feederPhase = preparedFeederPhaseScope(
    RollingPreparedFeederPhase::StageWriterWait);
  if (!flushStageWriteBatch())
  {
    return false;
  }
  const QVector<qint64> acceptedIds = durableAcceptedIds;
  const QVector<qint64> rejectedIds = durableRejectedIds;
  QVector<qint64> returnedPreparedIds = preparedDeferredReturnIds;
  std::ranges::sort(returnedPreparedIds);
  const QVector<QByteArray> acceptedCacheRequeueKeys =
    cacheValidationRequeueAcceptedKeys;
  const QVector<QByteArray> rejectedCacheRequeueKeys =
    cacheValidationRequeueRejectedKeys;
  // A replay successor with no leases, validation work, or publication rows
  // has a real readiness boundary even though it has no native task that
  // could set preparedValidationStarted. Signal this before the FIFO gate;
  // the future still returns through that gate and settles normally after
  // Head publishes its predecessor.
  const bool hasPublicationWork =
    !acceptedIds.isEmpty()
    || !rejectedIds.isEmpty()
    || !acceptedCacheRequeueKeys.isEmpty()
    || !rejectedCacheRequeueKeys.isEmpty();
  const bool emptyPreparedReplayReady =
    preparedRollingPass && !hasPublicationWork
    && durableLeasedJobIds.isEmpty()
    && preparedLeaseRecoveryIds.isEmpty()
    && cacheValidationRequeueLeasedKeys.isEmpty()
    && inFlightCandidateValidations.isEmpty()
    && inFlightHashTasks.isEmpty()
    && pendingHashCandidates.empty();
  if (emptyPreparedReplayReady && operationResources != nullptr
      && operationResources->rollingCommitGate)
  {
    operationResources->rollingCommitGate->notePreparedNoWorkReady();
  }
  if (preparedRollingPass && operationResources != nullptr
      && operationResources->rollingCommitGate)
  {
    // A fast Prepared prefix may finish while its predecessor still owns
    // the sealed commit payload. Wait on the Prepared thread, never Head,
    // until the operation grants the now-free second slot. Computing the
    // tail's createNextRun argument before this boundary loses every other
    // overlap opportunity when that argument observes the initial false.
    const auto gate = operationResources->rollingCommitGate;
    std::unique_lock lock(gate->mutex);
    QElapsedTimer successorWaitTimer;
    successorWaitTimer.start();
    if (!operationResources->rollingSuccessorReservationEnabled.load(std::memory_order_acquire)
        && request.observeRollingProducerWaitForTesting)
    {
      request.observeRollingProducerWaitForTesting(operationResources->rollingHeadSlotSequence);
    }
    while (!operationResources->rollingSuccessorReservationEnabled.load(
             std::memory_order_acquire)
           && !gate->abortPrepared.load(std::memory_order_acquire)
           && !cancellationRequested())
    {
      gate->condition.wait_for(lock, std::chrono::milliseconds(50));
    }
    const qint64 successorWaitMs = qMax<qint64>(0, successorWaitTimer.elapsed());
    operationResources->rollingValidatorIdleMs =
      successorWaitMs > std::numeric_limits<qint64>::max()
                          - operationResources->rollingValidatorIdleMs
        ? std::numeric_limits<qint64>::max()
        : operationResources->rollingValidatorIdleMs + successorWaitMs;
    if (gate->abortPrepared.load(std::memory_order_acquire) || cancellationRequested())
    {
      return false;
    }
    // Head publishes the adaptive result only after its durable commit has
    // completed.  Consume that one-shot immutable snapshot before sizing
    // this Prepared slot's successor.  The gate lock must be released
    // first: takeAdaptivePolicy() owns the same mutex and is deliberately
    // usable without exposing the gate's synchronization internals to the
    // slot worker.
    lock.unlock();
    if (const auto publication = gate->takeAdaptivePolicy())
    {
      operationResources->rollingAdaptivePolicy = publication->policy;
      operationResources->rollingAdaptiveTargetCandidates =
        publication->targetCandidates;
      operationResources->rollingHealthyCommittedSlots =
        publication->policy.consecutiveHealthy4096Commits;
      operationResources->rollingMetadataThroughputReference =
        publication->metadataThroughputReference;
      operationResources->rollingObservedP95WalBytesPerRow =
        publication->observedP95WalBytesPerRow;
      operationResources->rollingObservedP95CandidateBytes =
        publication->observedP95CandidateBytes;
      operationResources->rollingWalSampleCount = publication->walSampleCount;
      operationResources->rollingConsecutiveWriterBacklogSamples =
        publication->writerBacklogSamples;
      operationResources->rollingWalBytesPerRowSamples =
        publication->walBytesPerRowSamples;
      operationResources->rollingCandidateBytesSamples =
        publication->candidateBytesSamples;
      operationResources->rollingAdaptivePolicySourceSequence = qMax(
        operationResources->rollingAdaptivePolicySourceSequence,
        publication->sourceSequence);
      // Candidate-size telemetry is collected before the Prepared slot
      // reaches this gate.  Re-attach that slot-local sample after adopting
      // the predecessor history; the predecessor cannot contain it, and
      // value-based deduplication would incorrectly discard legitimate
      // equal samples from different slots.
      if (operationResources->rollingLastCandidateP95Bytes > 0)
      {
        operationResources->rollingCandidateBytesSamples.push_back(
          operationResources->rollingLastCandidateP95Bytes);
        while (operationResources->rollingCandidateBytesSamples.size() > 32)
        {
          operationResources->rollingCandidateBytesSamples.removeFirst();
        }
        QVector<qint64> sortedCandidateSamples =
          operationResources->rollingCandidateBytesSamples;
        std::ranges::sort(sortedCandidateSamples);
        const qsizetype candidateP95Index = qBound<qsizetype>(
          qsizetype{0},
          (sortedCandidateSamples.size() * 95 + 99) / 100 - 1,
          sortedCandidateSamples.size() - 1);
        operationResources->rollingObservedP95CandidateBytes =
          sortedCandidateSamples.at(candidateP95Index);
      }
      operationResources->rollingWalSampleCount =
        operationResources->rollingWalBytesPerRowSamples.size();
    }
    createNextRun = true;
  }
  rollingSuccessorReservedForLastCommit = false;
  const bool rollingSlotBoundary =
    !announceCommittedResults && result.kind != dedup::ScanKind::JournalDelta;
  // Journal reconciliation is not a rolling slot, but its bounded page
  // publication still performs a real SQLite write. Keep that path behind
  // the same safe WAL admission/checkpoint and post-commit ceiling without
  // changing rolling-slot state or telemetry.
  const bool journalPageBoundary = result.kind == dedup::ScanKind::JournalDelta;
  // A rolling boundary with no accepted/rejected rows (and no cache
  // requeue outcome) is only a scheduling/frontier boundary.  It must not
  // reserve an empty Prepared run or create a successor in the Head
  // transaction: doing so churns scan_runs while no durable work can be
  // published, especially when discovery yields exclusion-only
  // directories.
  const qint64 sealedHeadFrontierRows =
    static_cast<qint64>(acceptedIds.size()) + static_cast<qint64>(rejectedIds.size());
  // filesPending includes this sealed Head's still-leased rows. A cached
  // snapshot that is already positive remains sufficient, but a cached
  // negative is only a lower-bound observation: discovery may have
  // published more rows since it was captured. Refresh that negative with
  // the maintained active-volume counters and one indexed spool probe. The
  // fresh proof excludes the sealed Head prefix and never scans directories
  // or recounts the complete frontier. If the optional probe is unavailable,
  // retain the cached result for this boundary; a cached negative safely
  // defers Prepared while Head publication remains independent and a later
  // boundary can retry the proof.
  const bool successorAdmissionEligible =
    rollingSlotBoundary && createNextRun && hasPublicationWork
    && operationResources != nullptr
    && !operationResources->cloudRediscoveryRequested->load(std::memory_order_acquire)
    && operationResources->rollingSuccessorReservationEnabled.load(
      std::memory_order_acquire)
    && !rollingTerminalFinalizationPass && runtimeDeferredVolumeKeys.isEmpty();
  std::optional<bool> freshSuccessorFrontierVisible;
  if (
    successorAdmissionEligible
    && (preparedRollingPass || durableFrontierDrained
        || (cachedDurableProgress.has_value()
            && cachedDurableProgress->filesPending <= sealedHeadFrontierRows)))
  {
    try
    {
      const auto freshProbe =
        writeCoordinator
          ->submitCancellable(
            [sessionId = durableSession.sessionId](QSqlDatabase& writeDatabase) {
              QString error;
              const auto work = dedup::DurableScanState::successorWork(
                writeDatabase, sessionId, &error);
              return std::pair{work, error};
            },
            scanStopToken,
            DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
          .get();
      if (freshProbe.second.isEmpty() && freshProbe.first.has_value())
      {
        freshSuccessorFrontierVisible =
          freshProbe.first->hasWorkBeyondSealedHead(sealedHeadFrontierRows);
      }
      else
      {
        qCWarning(dedup::diagnostics::scan).noquote()
          << QStringLiteral("Rolling successor frontier probe unavailable: %1")
               .arg(freshProbe.second.isEmpty()
                      ? QStringLiteral("no proof returned")
                      : freshProbe.second);
      }
    }
    catch (const DbWriteCoordinator::Cancelled&)
    {
      // Head publication remains the authoritative cancellation boundary;
      // do not turn an optional admission probe cancellation into a failed
      // Head. Preserve the existing hint and let the normal cancellation
      // boundary settle the operation.
    }
    catch (const std::exception& error)
    {
      qCWarning(dedup::diagnostics::scan).noquote()
        << QStringLiteral("Rolling successor frontier probe failed: %1")
             .arg(QString::fromUtf8(error.what()));
    }
  }
  bool successorFrontierVisible =
    !cachedDurableProgress.has_value()
    || cachedDurableProgress->filesPending > sealedHeadFrontierRows;
  if (freshSuccessorFrontierVisible.has_value())
  {
    successorFrontierVisible = *freshSuccessorFrontierVisible;
  }
  else if (successorAdmissionEligible && durableFrontierDrained)
  {
    // A drained hint without a fresh proof is not safe to use as a new
    // negative admission result. Keep the durable drained state unchanged;
    // the separate drained guard below still requires an actual positive
    // proof before reopening successor admission.
    successorFrontierVisible = true;
  }
  if (freshSuccessorFrontierVisible.value_or(false))
  {
    // A current proof of work beyond the Head invalidates only the stale
    // drained hint; it does not alter any durable cursor or completion state.
    durableFrontierDrained = false;
  }
  bool reserveRollingSuccessor =
    successorAdmissionEligible && !durableFrontierDrained && successorFrontierVisible;
  // A Prepared slot may create one queued successor, but the handoff must
  // be allocated and occupancy-checked before reserving its run or
  // launching the worker future.  Otherwise an allocation failure (or an
  // already occupied handoff) after std::async would leave a live future
  // with no operation-owned wrapper from which to settle its leases.
  std::shared_ptr<OperationResources::RollingPreparedHandoff::QueuedSlot>
    preallocatedQueuedPreparedSlot;
  if (reserveRollingSuccessor && preparedRollingPass && operationResources != nullptr
      && operationResources->rollingPreparedHandoff)
  {
    try
    {
      preallocatedQueuedPreparedSlot =
        std::make_shared<OperationResources::RollingPreparedHandoff::QueuedSlot>();
    }
    catch (const std::exception& error)
    {
      reserveRollingSuccessor = false;
      operationResources->rollingAdaptiveDecisionReason = QStringLiteral(
        "Prepared successor deferred because its bounded handoff could not be allocated.");
      qCWarning(dedup::diagnostics::scan).noquote()
        << QStringLiteral("Could not allocate rolling Prepared handoff: %1")
             .arg(QString::fromUtf8(error.what()));
    }
    if (preallocatedQueuedPreparedSlot)
    {
      std::lock_guard lock(operationResources->rollingPreparedHandoff->mutex);
      if (operationResources->rollingPreparedHandoff->queued)
      {
        preallocatedQueuedPreparedSlot.reset();
        reserveRollingSuccessor = false;
        operationResources->rollingAdaptiveDecisionReason = QStringLiteral(
          "Prepared successor deferred while the existing bounded handoff returns.");
      }
    }
  }
  if (successorAdmissionEligible
      && (!successorFrontierVisible || durableFrontierDrained))
  {
    operationResources->rollingAdaptiveDecisionReason =
      freshSuccessorFrontierVisible.has_value()
        ? QStringLiteral("no durable candidates beyond the sealed head; successor deferred")
        : QStringLiteral("successor deferred: pending work could not be confirmed");
  }
  if (reserveRollingSuccessor && operationResources->forwardedDiscovery
      && operationResources->forwardedDiscovery->needsForegroundFence())
  {
    reserveRollingSuccessor = false;
    operationResources->rollingAdaptiveDecisionReason = QStringLiteral(
      "successor deferred while the foreground discovery fence settles");
  }
  if (operationResources->rollingRetiredPrepared)
  {
    // A successor that missed its readiness deadline may still be returning
    // cooperatively.  Do not stall this Head's validation or publication to
    // reap it, but never admit a second Prepared successor beside it.  A
    // later boundary retries this non-blocking reap; the operation terminal
    // guard remains the final blocking cleanup boundary.
    const std::optional<bool> retiredReaped = reapRetiredPrepared(false);
    if (retiredReaped.has_value() && !*retiredReaped)
    {
      return false;
    }
    if (!retiredReaped.has_value())
    {
      if (reserveRollingSuccessor)
      {
        reserveRollingSuccessor = false;
        operationResources->rollingAdaptiveDecisionReason =
          QStringLiteral("previous prepared slot is still returning; successor deferred");
      }
    }
  }
  qint64 reservedRollingSuccessorTarget =
    reserveRollingSuccessor
      ? ScanWorker::boundedRollingSlotTarget(
          operationResources->rollingAdaptiveTargetCandidates,
          qMax<qint64>(
            0,
            operationResources->rollingReservedTargetCandidates))
    : 0;
  const auto prepareSuccessorWalWithReaderBarrier =
    [&](const qint64 target,
        const qint64 p95BytesPerRow,
        dedup::RollingSlotResourceAdmission* admitted,
        bool* externalPinExhausted,
        std::optional<RollingReaderBarrierRequest>* retainedBarrier = nullptr,
        const qint64 retryBudgetMs = 10'000) -> bool {
    if (externalPinExhausted != nullptr)
    {
      *externalPinExhausted = false;
    }
    rollingReaderBarrierWaitReason = dedup::ScanWaitReason::None;
    rollingReaderBarrierWaitDetail.clear();
    QElapsedTimer barrierTimer;
    barrierTimer.start();
    int attempt = 0;
    std::optional<RollingReaderBarrierRequest> activeBarrierRequest;
    const auto releaseReaderBarrier = [&]() {
      if (!activeBarrierRequest.has_value() || !request.rollingReaderBarrierReleased)
      {
        activeBarrierRequest.reset();
        rollingReaderBarrierWaitReason = dedup::ScanWaitReason::None;
        rollingReaderBarrierWaitDetail.clear();
        return;
      }
      try
      {
        request.rollingReaderBarrierReleased(*activeBarrierRequest);
      }
      catch (...)
      {
        qCWarning(dedup::diagnostics::scan).noquote()
          << QStringLiteral("Rolling reader barrier release callback failed.");
      }
      activeBarrierRequest.reset();
      rollingReaderBarrierWaitReason = dedup::ScanWaitReason::None;
      rollingReaderBarrierWaitDetail.clear();
    };
    const auto barrierReleaseGuard = qScopeGuard(releaseReaderBarrier);
    while (true)
    {
      dedup::RollingWalPreparationResult preparation;
      try
      {
        preparation =
          writeCoordinator
            ->submitCancellable(
              [databasePath = request.databasePath, target, p95BytesPerRow](
                QSqlDatabase& writeDatabase) {
                return dedup::DurableScanState::prepareWalForRollingCommitDetailed(
                  writeDatabase, databasePath, target, p95BytesPerRow);
              },
              scanStopToken,
              DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
            .get();
      }
      catch (const DbWriteCoordinator::Cancelled&)
      {
        result.cancelled = true;
        releaseReaderBarrier();
        return false;
      }
      catch (const std::exception& error)
      {
        result.errorMessage = QString::fromUtf8(error.what());
        releaseReaderBarrier();
        return false;
      }
      if (preparation.ready())
      {
        if (admitted != nullptr)
        {
          *admitted = preparation.admission;
        }
        if (retainedBarrier != nullptr && activeBarrierRequest.has_value())
        {
          // Head's writer-side admission can discover a pin after initial
          // reservation. Keep app readers closed through the retried
          // transaction, not merely until this checkpoint succeeds.
          *retainedBarrier = std::move(activeBarrierRequest);
          activeBarrierRequest.reset();
          return true;
        }
        releaseReaderBarrier();
        return true;
      }
      if (preparation.status != dedup::RollingWalPreparationStatus::PinnedReader)
      {
        result.errorMessage = preparation.errorMessage;
        releaseReaderBarrier();
        return false;
      }
      const qint64 elapsedMs = barrierTimer.elapsed();
      if (elapsedMs >= retryBudgetMs)
      {
        if (externalPinExhausted != nullptr)
        {
          *externalPinExhausted = true;
        }
        releaseReaderBarrier();
        return false;
      }
      rollingReaderBarrierWaitReason = dedup::ScanWaitReason::AppDatabaseReaderDrain;
      rollingReaderBarrierWaitDetail =
        QStringLiteral("Waiting for duplicate-results reader to close before saving (attempt %1).")
          .arg(attempt + 1);
      emitProgress(
        QStringLiteral("Waiting for duplicate-results reader to close before saving"),
        result.processed,
        result.total);
      RollingReaderBarrierResult barrier;
      if (request.rollingReaderBarrier)
      {
        try
        {
          barrier = request.rollingReaderBarrier(RollingReaderBarrierRequest{
            .databasePath = request.databasePath,
            .targetCandidates = target,
            .attempt = attempt,
            .elapsedMs = elapsedMs,
          });
        }
        catch (const std::exception& error)
        {
          result.errorMessage = QString::fromUtf8(error.what());
          releaseReaderBarrier();
          return false;
        }
        catch (...)
        {
          result.errorMessage = QStringLiteral("Reader barrier callback failed.");
          releaseReaderBarrier();
          return false;
        }
        if (barrier.outcome == RollingReaderBarrierOutcome::Failed)
        {
          result.errorMessage = barrier.detail.isEmpty()
                                  ? preparation.errorMessage
                                  : barrier.detail;
          releaseReaderBarrier();
          return false;
        }
        if (barrier.outcome != RollingReaderBarrierOutcome::NotNeeded)
        {
          activeBarrierRequest = RollingReaderBarrierRequest{
            .databasePath = request.databasePath,
            .targetCandidates = target,
            .attempt = attempt,
            .elapsedMs = elapsedMs,
          };
        }
        if (barrier.outcome == RollingReaderBarrierOutcome::ExternalPinned)
        {
          rollingReaderBarrierWaitReason = dedup::ScanWaitReason::ExternalDatabaseReaderRetry;
          rollingReaderBarrierWaitDetail = barrier.detail.isEmpty()
            ? QStringLiteral("Waiting for an external database reader to release the WAL checkpoint (attempt %1).")
                .arg(attempt + 1)
            : QStringLiteral("%1 (attempt %2).")
                .arg(barrier.detail)
                .arg(attempt + 1);
          if (barrier.walFrames > 0 || barrier.walBusyFrames > 0)
          {
            rollingReaderBarrierWaitDetail +=
              QStringLiteral(" WAL frames %1, checkpointed %2, busy %3.")
                .arg(barrier.walFrames)
                .arg(barrier.walCheckpointedFrames)
                .arg(barrier.walBusyFrames);
          }
        }
        else if (barrier.outcome == RollingReaderBarrierOutcome::Drained)
        {
          rollingReaderBarrierWaitReason = dedup::ScanWaitReason::AppDatabaseReaderDrain;
          rollingReaderBarrierWaitDetail =
            QStringLiteral("Application database readers drained; retrying the safe checkpoint (attempt %1).")
              .arg(attempt + 1);
        }
        else
        {
          rollingReaderBarrierWaitReason = dedup::ScanWaitReason::ExternalDatabaseReaderRetry;
          rollingReaderBarrierWaitDetail =
            QStringLiteral("Retrying the WAL checkpoint while a database reader remains pinned (attempt %1).")
              .arg(attempt + 1);
        }
        emitProgress(
          rollingReaderBarrierWaitReason == dedup::ScanWaitReason::AppDatabaseReaderDrain
            ? QStringLiteral("Waiting for duplicate-results reader to close before saving")
            : QStringLiteral("Waiting for external database reader to release the WAL checkpoint"),
          result.processed,
          result.total);
      }
      else
      {
        rollingReaderBarrierWaitReason = dedup::ScanWaitReason::ExternalDatabaseReaderRetry;
        rollingReaderBarrierWaitDetail =
          QStringLiteral("Retrying the WAL checkpoint while a database reader remains pinned (attempt %1).")
            .arg(attempt + 1);
        emitProgress(
          QStringLiteral("Waiting for external database reader to release the WAL checkpoint"),
          result.processed,
          result.total);
      }
      if (scanStopToken.stop_requested()
          || (scanControl != nullptr && scanControl->cancellationRequested()))
      {
        result.cancelled = true;
        releaseReaderBarrier();
        return false;
      }
      ++attempt;
      const qint64 waitMs = barrier.outcome == RollingReaderBarrierOutcome::Drained
                              ? qint64{1}
                              : qMin<qint64>(500, retryBudgetMs - elapsedMs);
      if (waitMs > 0)
      {
        QThread::msleep(static_cast<unsigned long>(waitMs));
      }
    }
  };
  if (reserveRollingSuccessor)
  {
    const qint64 observedP95WalBytesPerRow =
      operationResources->rollingWalSampleCount >= 3
        ? operationResources->rollingObservedP95WalBytesPerRow
        : qint64{0};
    dedup::RollingSlotResourceAdmission admission;
    bool externalPinExhausted = false;
    const auto evaluateSuccessor = [&](const qint64 target) {
      const qint64 headReservedTarget =
        operationResources->rollingReservedTargetCandidates > 0
          ? operationResources->rollingReservedTargetCandidates
          : operationResources->rollingHeadReservedCandidates;
      // Equal-slot projections must still cover the larger live Head when
      // the optional Prepared target is reduced. Keep WAL, memory and the
      // storage reserve on the same conservative two-slot target.
      const qint64 effectiveAdmissionTarget = qMax(target, headReservedTarget);
      // WAL can grow while the fallback target is being evaluated. Inspect
      // it per target so a 4,096 -> 2,048 retry cannot inherit a stale
      // pre-checkpoint size.
      const dedup::WalFileSizeResult wal =
        dedup::DurableScanState::inspectWalFileSize(request.databasePath);
      if (!wal.known)
      {
        result.errorMessage = wal.errorMessage;
        return false;
      }
      admission = dedup::DurableScanState::evaluateRollingSlotAdmission(
        wal.bytes,
        effectiveAdmissionTarget,
        observedP95WalBytesPerRow,
        operationResources->rollingObservedP95CandidateBytes);
      externalPinExhausted = false;
      if (admission.fitsWalAfterCheckpoint && !admission.fitsWalWithoutCheckpoint)
      {
        if (!prepareSuccessorWalWithReaderBarrier(
              effectiveAdmissionTarget,
              observedP95WalBytesPerRow,
              &admission,
              &externalPinExhausted))
        {
          logRollingSlotAdmissionDiagnostic(
            target,
            operationResources->rollingWalSampleCount,
            observedP95WalBytesPerRow,
            operationResources->rollingObservedP95CandidateBytes,
            admission,
            QStringLiteral("rejected"),
            externalPinExhausted
              ? QStringLiteral("external-reader-pin")
              : QStringLiteral("wal-checkpoint"));
          return false;
        }
      }
      const bool fits = admission.fitsMemoryBudget && admission.fitsWalAfterCheckpoint;
      logRollingSlotAdmissionDiagnostic(
        target,
        operationResources->rollingWalSampleCount,
        observedP95WalBytesPerRow,
        operationResources->rollingObservedP95CandidateBytes,
        admission,
        fits ? QStringLiteral("fits") : QStringLiteral("rejected"),
        fits ? QStringLiteral("successor-ready")
             : QStringLiteral("resource-budget"));
      return fits;
    };
    bool successorAdmissionAllowed = evaluateSuccessor(reservedRollingSuccessorTarget);
    if (!successorAdmissionAllowed && !externalPinExhausted
        && result.errorMessage.isEmpty() && !result.cancelled
        && reservedRollingSuccessorTarget > 2'048)
    {
      // Initial Head admission already falls back from 4,096 to 2,048 under
      // hard resource pressure.  Apply the same bounded fallback to the
      // optional Prepared slot; otherwise every 2,048-row Head repeatedly
      // asks for an inadmissible 4,096-row successor and overlap remains at
      // zero for the whole scan.
      reservedRollingSuccessorTarget = ScanWorker::boundedRollingSlotTarget(
        2'048,
        qMax<qint64>(0, operationResources->rollingReservedTargetCandidates));
      successorAdmissionAllowed = evaluateSuccessor(reservedRollingSuccessorTarget);
      if (successorAdmissionAllowed)
      {
        operationResources->rollingAdaptiveDecisionReason =
          QStringLiteral("prepared slot reduced to 2048 by resource admission");
      }
    }
    if (!successorAdmissionAllowed && (!result.errorMessage.isEmpty() || result.cancelled))
    {
      return false;
    }
    if (!successorAdmissionAllowed && externalPinExhausted)
    {
      // A successor reservation is optional. An external reader must not
      // turn the already-valid Head commit into a failed scan; leave the
      // successor empty and let the next foreground boundary retry after
      // the reader barrier has had another chance to drain.
      operationResources->rollingAdaptiveDecisionReason =
        QStringLiteral("external database reader pin; successor deferred");
    }
    if (!successorAdmissionAllowed)
    {
      reserveRollingSuccessor = false;
      operationResources->rollingPreparedReservedCandidates = 0;
    }
    else
    {
      const auto maintainPreparedStorageReserve =
        [&](const qint64 target, QString* reserveError) -> bool {
        const qint64 headReservedTarget =
          operationResources->rollingReservedTargetCandidates > 0
            ? operationResources->rollingReservedTargetCandidates
            : operationResources->rollingHeadReservedCandidates;
        // The storage projection is for both live slots. A smaller
        // Prepared fallback may only reduce the reserve when the already
        // admitted Head is no larger; otherwise use the larger Head target
        // so the two-slot estimate cannot be undercounted.
        const qint64 effectiveStorageTarget = qMax(target, headReservedTarget);
        if (request.rollingPreparedStorageReserveFailureForTesting)
        {
          const QString simulatedFailure =
            request.rollingPreparedStorageReserveFailureForTesting(effectiveStorageTarget)
              .trimmed();
          if (!simulatedFailure.isEmpty())
          {
            if (reserveError != nullptr)
            {
              *reserveError = simulatedFailure;
            }
            return false;
          }
        }
        return dedup::DurableScanState::maintainRollingSlotStorageReserve(
          request.databasePath,
          effectiveStorageTarget,
          operationResources->rollingWalSampleCount >= 3
            ? operationResources->rollingObservedP95WalBytesPerRow
            : qint64{0},
          operationResources->rollingObservedP95CandidateBytes,
          admission.currentWalBytes,
          nullptr,
          reserveError);
      };
      QString reserveError;
      bool storageReserved = maintainPreparedStorageReserve(
        reservedRollingSuccessorTarget, &reserveError);
      if (!storageReserved && reservedRollingSuccessorTarget > 2'048
          && result.errorMessage.isEmpty() && !result.cancelled)
      {
        logRollingSlotAdmissionDiagnostic(
          reservedRollingSuccessorTarget,
          operationResources->rollingWalSampleCount,
          observedP95WalBytesPerRow,
          operationResources->rollingObservedP95CandidateBytes,
          admission,
          QStringLiteral("rejected"),
          QStringLiteral("disk-reserve"));
        // The current Head has already passed its own atomic admission. A
        // Prepared successor is optional, but retry its storage reserve at
        // the same durable 2,048-row floor before giving up. Re-evaluate
        // WAL/memory first because a checkpoint or concurrent growth may
        // have changed those inputs since the larger target was checked.
        const qint64 fallbackTarget = ScanWorker::boundedRollingSlotTarget(
          2'048,
          qMax<qint64>(0, operationResources->rollingReservedTargetCandidates));
        if (fallbackTarget > 0 && fallbackTarget < reservedRollingSuccessorTarget)
        {
          const bool fallbackAdmissionAllowed = evaluateSuccessor(fallbackTarget);
          reservedRollingSuccessorTarget = fallbackTarget;
          if (!fallbackAdmissionAllowed)
          {
            // Preserve a typed cancellation or reader/WAL failure from the
            // re-evaluation; do not overwrite it with the original disk
            // reserve message below.
            if (!result.errorMessage.isEmpty() || result.cancelled)
            {
              return false;
            }
            if (externalPinExhausted)
            {
              reserveError = QStringLiteral(
                "A 2,048-file rolling successor could not pass the external database reader "
                "barrier after the larger successor failed storage admission.");
            }
            else
            {
              reserveError = QStringLiteral(
                "A 2,048-file rolling successor could not fit within the WAL or memory "
                "budget after the larger successor failed storage admission.");
            }
          }
          else
          {
            QString fallbackReserveError;
            storageReserved = maintainPreparedStorageReserve(
              fallbackTarget, &fallbackReserveError);
            if (storageReserved)
            {
              reserveError.clear();
              operationResources->rollingAdaptiveDecisionReason =
                QStringLiteral("prepared successor reduced to 2048 after disk reserve pressure");
            }
            else
            {
              reserveError = fallbackReserveError;
            }
          }
        }
      }
      if (!storageReserved)
      {
        result.errorMessage = reserveError;
        logRollingSlotAdmissionDiagnostic(
          reservedRollingSuccessorTarget,
          operationResources->rollingWalSampleCount,
          observedP95WalBytesPerRow,
          operationResources->rollingObservedP95CandidateBytes,
          admission,
          QStringLiteral("rejected"),
          QStringLiteral("disk-reserve"));
        return false;
      }
      operationResources->rollingPreparedReservedCandidates =
        reservedRollingSuccessorTarget;
      operationResources->rollingPredictedWalBytes = admission.predictedWalBytes;
      operationResources->rollingPredictedCandidateMemoryBytes = admission.twoSlotMemoryBytes;
      logRollingSlotAdmissionDiagnostic(
        reservedRollingSuccessorTarget,
        operationResources->rollingWalSampleCount,
        observedP95WalBytesPerRow,
        operationResources->rollingObservedP95CandidateBytes,
        admission,
        QStringLiteral("accepted"),
        QStringLiteral("reserved"));
    }
  }
  std::shared_ptr<PreparedStageBufferBudget> preparedStageBufferBudget;
  if (reserveRollingSuccessor && operationResources != nullptr
      && reservedRollingSuccessorTarget > dedup::kDiscoveryFileCommitBatchSize)
  {
    // Admission is deliberately non-blocking.  A memory wait here would
    // hold up Head readiness and can deadlock against the writer that must
    // release the memory.  The existing two-256-row path remains the safe
    // fallback when this optional backlog cannot be reserved.
    const qint64 maximumExtraRows = qMax<qint64>(
      0,
      reservedRollingSuccessorTarget - dedup::kDiscoveryFileCommitBatchSize);
    const qint64 sampledCandidateBytes = qMax<qint64>(
      dedup::kRollingCandidateFallbackBytes,
      qMax(
        operationResources->rollingObservedP95CandidateBytes,
        operationResources->rollingLastCandidateP95Bytes));
    const qint64 minimumRecordBytes =
      static_cast<qint64>(sizeof(StagedFileRecord)) + 512;
    const qint64 bytesPerRecord = qMax(sampledCandidateBytes, minimumRecordBytes);
    const qint64 maximumQint64 = std::numeric_limits<qint64>::max();
    const qint64 requestedBytes =
      maximumExtraRows > maximumQint64 / qMax<qint64>(1, bytesPerRecord)
        ? maximumQint64
        : maximumExtraRows * bytesPerRecord;
    const std::uint64_t globalMemoryCap =
      resourceGovernor->limits().globalQueuedMemoryBytes;
    const std::uint64_t boundedRequestBytes = std::min<std::uint64_t>(
      static_cast<std::uint64_t>(qMax<qint64>(1, requestedBytes)),
      globalMemoryCap / 2);
    if (boundedRequestBytes > 0)
    {
      if (request.beforePreparedStageBufferAdmissionForTesting != nullptr)
      {
        request.beforePreparedStageBufferAdmissionForTesting(
          boundedRequestBytes > static_cast<std::uint64_t>(std::numeric_limits<qint64>::max())
            ? std::numeric_limits<qint64>::max()
            : static_cast<qint64>(boundedRequestBytes));
      }
      dedup::ResourceGovernor::WorkRequest budgetRequest;
      budgetRequest.workload = dedup::ResourceGovernor::WorkloadClass::ScopeEnumeration;
      budgetRequest.queuedMemoryBytes = boundedRequestBytes;
      budgetRequest.needsReader = false;
      dedup::ResourceGovernor::AcquireResult budgetResult =
        resourceGovernor->tryReserveWork(budgetRequest);
      const bool budgetAcquired = budgetResult.acquired();
      if (request.observePreparedStageBufferAdmissionForTesting != nullptr)
      {
        const qint64 requestBytesForObserver =
          boundedRequestBytes > static_cast<std::uint64_t>(std::numeric_limits<qint64>::max())
            ? std::numeric_limits<qint64>::max()
            : static_cast<qint64>(boundedRequestBytes);
        request.observePreparedStageBufferAdmissionForTesting(
          requestBytesForObserver,
          budgetAcquired ? requestBytesForObserver : qint64{0},
          maximumExtraRows,
          budgetAcquired);
      }
      if (budgetAcquired)
      {
        preparedStageBufferBudget = std::make_shared<PreparedStageBufferBudget>();
        preparedStageBufferBudget->permit = std::move(budgetResult.permit);
        preparedStageBufferBudget->reservedBytes = boundedRequestBytes;
        preparedStageBufferBudget->maximumExtraRows = maximumExtraRows;
      }
      else
      {
        operationResources->rollingAdaptiveDecisionReason = QStringLiteral(
          "Prepared deferred buffer unavailable; using bounded two-batch fallback.");
      }
    }
  }
  qint64 reservedRollingSuccessorRunId = 0;
  if (reserveRollingSuccessor)
  {
    try
    {
      const int mediaMode = static_cast<int>(request.mediaMode);
      reservedRollingSuccessorRunId =
        writeCoordinator
          ->submitCancellable(
            [mediaMode](QSqlDatabase& writeDatabase) {
              if (!writeDatabase.transaction())
              {
                throw std::runtime_error(writeDatabase.lastError().text().toStdString());
              }
              QSqlQuery insertRun(writeDatabase);
              if (!insertRun.prepare(QStringLiteral(
                    "INSERT INTO scan_runs(started_ms, media_mode, is_partial) VALUES(?, ?, 1)")))
              {
                const QString error = insertRun.lastError().text();
                writeDatabase.rollback();
                throw std::runtime_error(error.toStdString());
              }
              insertRun.bindValue(0, QDateTime::currentMSecsSinceEpoch());
              insertRun.bindValue(1, mediaMode);
              if (!insertRun.exec() || !writeDatabase.commit())
              {
                const QString error = insertRun.lastError().text();
                writeDatabase.rollback();
                throw std::runtime_error(error.toStdString());
              }
              const qint64 reservedRunId = insertRun.lastInsertId().toLongLong();
              if (reservedRunId <= 0)
              {
                throw std::runtime_error("The prepared rolling scan run is invalid.");
              }
              return reservedRunId;
            },
            scanStopToken,
            DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
          .get();
      operationResources->preparedRunId = reservedRollingSuccessorRunId;
      operationResources->rollingPreparedSlotSequence =
        operationResources->rollingCoordinator
          ? operationResources->rollingCoordinator->reserveSequence()
          : operationResources->rollingHeadSlotSequence + 1;
      operationResources->rollingPreparedSlotState = QStringLiteral("preparing");
      if (request.observeRollingSlotForTesting)
      {
        request.observeRollingSlotForTesting(
          operationResources->rollingPreparedSlotSequence, QStringLiteral("reserved"));
      }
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
    if (reservedRollingSuccessorRunId <= 0)
    {
      result.errorMessage = QStringLiteral("The prepared rolling scan run is invalid.");
      return false;
    }
    // Start the Prepared slot before Head enters its commit. It shares the
    // verified operation session and scheduler, but holds stage writes at
    // the gate so no successor data can overtake Head publication.
    if (!operationResources->rollingProgressSink)
    {
      operationResources->rollingProgressSink =
        std::make_shared<OperationResources::RollingProgressSink>();
      std::lock_guard lock(operationResources->rollingProgressSink->mutex);
      operationResources->rollingProgressSink->callback = progressCallback;
    }
    auto preparedResources = std::make_shared<OperationResources>();
    preparedResources->authorizationSnapshot = operationResources->authorizationSnapshot;
    preparedResources->writeCoordinator = operationResources->writeCoordinator;
    preparedResources->successfulFilePruner = operationResources->successfulFilePruner;
    preparedResources->workScheduler = operationResources->workScheduler;
    preparedResources->scanVolumePlan = operationResources->scanVolumePlan;
    preparedResources->rollingCoordinator = operationResources->rollingCoordinator;
    preparedResources->rollingProgressSink = operationResources->rollingProgressSink;
    preparedResources->rollingPreparedHandoff = operationResources->rollingPreparedHandoff;
    preparedResources->preparedProgressPublicationFence =
      operationResources->preparedProgressPublicationFence;
    preparedResources->durableDiscoveryHandleGate =
      operationResources->durableDiscoveryHandleGate;
    preparedResources->staleSpoolsScavenged = operationResources->staleSpoolsScavenged;
    preparedResources->stagedRunsResumed = true;
    preparedResources->schedulerConfigured = operationResources->schedulerConfigured;
    preparedResources->journalBootstrapComplete = operationResources->journalBootstrapComplete;
    preparedResources->journalFastPathAvailable = operationResources->journalFastPathAvailable;
    preparedResources->journalBaselines = operationResources->journalBaselines;
    preparedResources->journalFallbackVolumeKeys = operationResources->journalFallbackVolumeKeys;
    preparedResources->journalFallbackReasons = operationResources->journalFallbackReasons;
    preparedResources->localizedJournalFallbackVolumeKeys =
      operationResources->localizedJournalFallbackVolumeKeys;
    preparedResources->durableSessionOpened = operationResources->durableSessionOpened;
    preparedResources->durableSessionCreatedInOperation = operationResources->durableSessionCreatedInOperation;
    preparedResources->firstRunIdInOperation = operationResources->firstRunIdInOperation;
    preparedResources->durableSession = operationResources->durableSession;
    preparedResources->deferredVolumesRetried = operationResources->deferredVolumesRetried;
    preparedResources->excludedWorkRepaired = operationResources->excludedWorkRepaired;
    preparedResources->configuredScopeUnavailable = operationResources->configuredScopeUnavailable;
    preparedResources->cacheValidationRequeueOperationPrepared =
      operationResources->cacheValidationRequeueOperationPrepared;
    preparedResources->cloudRediscoveryRequested = operationResources->cloudRediscoveryRequested;
    preparedResources->completedEnumerationScopeIndices = operationResources->completedEnumerationScopeIndices;
    preparedResources->completedScopeLocatorRevalidationSnapshot =
      operationResources->completedScopeLocatorRevalidationSnapshot;
    preparedResources->completedScopeLocatorRevalidationEpoch =
      operationResources->completedScopeLocatorRevalidationEpoch;
    preparedResources->completedScopeLocatorRevalidated =
      operationResources->completedScopeLocatorRevalidated;
    preparedResources->durableProgressSessionId = operationResources->durableProgressSessionId;
    preparedResources->durableProgressGeneration = operationResources->durableProgressGeneration;
    preparedResources->durableProgressCache = operationResources->durableProgressCache;
    preparedResources->durableProgressCommittedAppendSequence =
      operationResources->durableProgressCommittedAppendSequence;
    preparedResources->forwardedDiscovery = operationResources->forwardedDiscovery;
    preparedResources->durableBreakdown = operationResources->durableBreakdown;
    preparedResources->candidatePlanFence = operationResources->candidatePlanFence;
    preparedResources->journalMaterializer = operationResources->journalMaterializer;
    // The Prepared slot shares the Head slot's durable candidate-plan
    // generation. Carry the latched pre-operation prefix across the slot
    // hand-off; Prepared must never recapture its own post-Head snapshot as
    // a second resume baseline.
    preparedResources->processedBaseline = operationResources->processedBaseline;
    preparedResources->processedBaselineGeneration =
      operationResources->processedBaselineGeneration;
    preparedResources->processedBaselineKnown = operationResources->processedBaselineKnown;
    preparedResources->processedBeforeCurrentPass =
      operationResources->processedBeforeCurrentPass;
    preparedResources->preparedRunId = reservedRollingSuccessorRunId;
    preparedResources->rollingHeadSlotSequence = operationResources->rollingPreparedSlotSequence;
    preparedResources->rollingPreparedSlotSequence = operationResources->rollingPreparedSlotSequence;
    preparedResources->rollingHeadSlotState = QStringLiteral("preparing");
    preparedResources->rollingAdaptiveTargetCandidates = reservedRollingSuccessorTarget;
    preparedResources->rollingReservedTargetCandidates = reservedRollingSuccessorTarget;
    preparedResources->rollingPreparedReservedCandidates = reservedRollingSuccessorTarget;
    preparedResources->rollingHeadReservedCandidates = reservedRollingSuccessorTarget;
    preparedResources->rollingPrecedingHeadReservedCandidates = qMax<qint64>(
      0,
      operationResources->rollingHeadReservedCandidates > 0
        ? operationResources->rollingHeadReservedCandidates
        : operationResources->rollingReservedTargetCandidates);
    preparedResources->rollingPredictedWalBytes =
      operationResources->rollingPredictedWalBytes;
    preparedResources->rollingPredictedCandidateMemoryBytes =
      operationResources->rollingPredictedCandidateMemoryBytes;
    preparedResources->rollingQueueReadyCandidates =
      operationResources->rollingQueueReadyCandidates;
    preparedResources->rollingQueueReadyKnown =
      operationResources->rollingQueueReadyKnown;
    preparedResources->rollingCommittedFilesPerSecond =
      operationResources->rollingCommittedFilesPerSecond;
    preparedResources->rollingAdaptiveDecisionReason =
      operationResources->rollingAdaptiveDecisionReason;
    preparedResources->rollingAdaptivePolicy = operationResources->rollingAdaptivePolicy;
    preparedResources->rollingObservedP95WalBytesPerRow =
      operationResources->rollingObservedP95WalBytesPerRow;
    preparedResources->rollingWalSampleCount = operationResources->rollingWalSampleCount;
    preparedResources->rollingWalBytesPerRowSamples =
      operationResources->rollingWalBytesPerRowSamples;
    // This is a fresh slot-local observation.  Do not let a sample from the
    // Head (or an earlier Prepared slot) be counted again when this slot is
    // promoted.
    preparedResources->rollingLastCommittedWalBytesPerRow = 0;
    preparedResources->rollingLastCommittedWalSampleRepresentative = false;
    preparedResources->rollingObservedP95CandidateBytes =
      operationResources->rollingObservedP95CandidateBytes;
    preparedResources->rollingLastCandidateP95Bytes = 0;
    preparedResources->rollingCandidateBytesSamples =
      operationResources->rollingCandidateBytesSamples;
    preparedResources->rollingAdaptivePolicySourceSequence =
      operationResources->rollingAdaptivePolicySourceSequence;
    preparedResources->rollingConsecutiveWriterBacklogSamples =
      operationResources->rollingConsecutiveWriterBacklogSamples;
    preparedResources->rollingSlotResourceAdmissionAllowed =
      operationResources->rollingSlotResourceAdmissionAllowed;
    preparedResources->rollingSuccessorReservationEnabled = false;
    preparedResources->deferRollingTailCommit = true;
    preparedResources->rollingTelemetrySuppressed =
      std::make_shared<std::atomic_bool>(preparedRollingPass);
    preparedResources->rollingTelemetryBase =
      std::make_shared<OperationResources::RollingTelemetryBase>();
    preparedResources->rollingTelemetryBase->value = result;
    preparedResources->rollingCommitGate = std::make_shared<RollingSlotCommitGate>();
    preparedResources->rollingCommitGate->setPreparedQueueDeviceSlots(preparedQueueDeviceSlots);
    // Keep one exact-return latch for the active Prepared resource and its
    // parent. A retired resource retains its own shared latch until the
    // reaper has durably returned it; no later successor may overwrite that
    // proof while the retired slot still occupies the second slot.
    preparedResources->preparedLeaseRecovery =
      std::make_shared<PreparedLeaseRecoveryState>();
    if (!preparedRollingPass)
    {
      operationResources->preparedLeaseRecovery = preparedResources->preparedLeaseRecovery;
    }
    // A Prepared slot may now admit its own successor. Retain this slot's
    // exact-return proof until its publication/retirement; the successor's
    // distinct proof travels with its queued resource to outer promotion.
    preparedResources->preparedStageBufferBudget = std::move(preparedStageBufferBudget);
    operationResources->rollingPreparedResources = preparedResources;
    if (request.observeRollingSlotTargetForTesting)
    {
      request.observeRollingSlotTargetForTesting(
        preparedResources->rollingHeadSlotSequence,
        preparedResources->rollingReservedTargetCandidates);
    }
    // `result` and the Head slot are sealed at this point. Capture that
    // immutable snapshot for Prepared progress forwarding instead of
    // reading foreground OperationResources from the helper thread.
    const ScanResult preparedHeadBase = result;
    const auto preparedTelemetryBase = preparedResources->rollingTelemetryBase;
    const auto rollingProgressSink = preparedResources->rollingProgressSink;
    const qint64 preparedHeadSequence = operationResources->rollingHeadSlotSequence;
    const qint64 preparedSequence = preparedResources->rollingHeadSlotSequence;
    const QString preparedOperationId = dedup::diagnostics::currentOperationId();
    const auto preparedProgressMergeHook =
      request.beforeRollingPreparedProgressMergeForTesting;
    const auto preparedProgressPublicationFence =
      operationResources->preparedProgressPublicationFence;
    const auto preparedProgressPublicationState =
      preparedResources->rollingCommitGate
        ? preparedResources->rollingCommitGate->progressPublicationState
        : std::shared_ptr<PreparedProgressPublicationState>{};
    const auto preparedTelemetrySuppressed =
      preparedResources->rollingTelemetrySuppressed;
    const auto forwardedDiscovery = preparedResources->forwardedDiscovery;
    const auto preparedProgressCallback =
      [rollingProgressSink,
       rollingCoordinator = operationResources->rollingCoordinator,
       initialPreparedHeadBase = preparedHeadBase,
       preparedTelemetryBase,
       preparedHeadSequence,
       preparedSequence,
       preparedProgressMergeHook,
       preparedProgressPublicationFence,
       preparedProgressPublicationState,
       preparedTelemetrySuppressed,
       forwardedDiscovery,
       preparedGate = preparedResources->rollingCommitGate,
       scanControl = this->scanControl](
        const ScanProgress& childProgressInput) {
        if (!rollingProgressSink)
        {
          return;
        }
        // A queued successor has a valid local progress stream, but its
        // base still belongs to the predecessor until that slot is
        // promoted by the operation coordinator.  Do not leak stale
        // cross-generation counts into the UI while it is queued.
        if (preparedTelemetrySuppressed
            && preparedTelemetrySuppressed->load(std::memory_order_acquire))
        {
          return;
        }
        ScanResult preparedHeadBase = initialPreparedHeadBase;
        if (preparedTelemetryBase)
        {
          std::lock_guard lock(preparedTelemetryBase->mutex);
          preparedHeadBase = preparedTelemetryBase->value;
        }
        const ScanProgress* childProgressForMerge = &childProgressInput;
        ScanProgress mutatedChildProgress;
        if (preparedProgressMergeHook)
        {
          // Keep the production path allocation-free.  The copy exists
          // only for deterministic tests of a cross-generation callback.
          mutatedChildProgress = childProgressInput;
          preparedProgressMergeHook(mutatedChildProgress);
          childProgressForMerge = &mutatedChildProgress;
        }
        const ScanProgress& childProgress = *childProgressForMerge;
        const auto addInt = [](const int left, const int right) {
          return right > std::numeric_limits<int>::max() - left
                   ? std::numeric_limits<int>::max()
                   : left + right;
        };
        const auto add64 = [](const qint64 left, const qint64 right) {
          return right > std::numeric_limits<qint64>::max() - left
                   ? std::numeric_limits<qint64>::max()
                   : left + right;
        };
        ScanProgress combined = childProgress;
        // Prepared validation does not own discovery.  Prefer the sealed
        // Head snapshot when it is available so a child packet cannot
        // regress the live frontier to its default 0/0 values.
        if (preparedHeadBase.directoriesSnapshotAuthoritative
            && preparedHeadBase.durableBreakdownRevision >= childProgress.durableBreakdownRevision)
        {
          combined.directoriesCompleted = preparedHeadBase.directoriesCompleted;
          combined.directoriesPending = preparedHeadBase.directoriesPending;
          combined.directoriesSnapshotAuthoritative = true;
          combined.durableBreakdownRevision = preparedHeadBase.durableBreakdownRevision;
          combined.scopeProgress = preparedHeadBase.scopeProgress;
          combined.volumeProgress = preparedHeadBase.volumeProgress;
        }
        combined.processed = addInt(preparedHeadBase.processed, childProgress.processed);
        combined.total = addInt(preparedHeadBase.total, childProgress.total);
         // A Prepared slot runs against the same durable discovery session
         // as its Head.  Once either side carries the session-wide candidate
         // marker, its plan fields are absolute snapshots; adding the two
         // values double-counts the same membership ledger (for example, a
         // 12,000-file plan plus a 4,096-file Prepared prefix becomes the
         // impossible 16,096 shown in the UI).  Keep local per-slot counts
         // additive only until the durable session count is known, then
         // merge the shared snapshot by maximum.  A closed plan is likewise
         // sticky for the operation: Prepared progress cannot reopen it.
        const bool sessionWidePlan =
          preparedHeadBase.candidatePlanCountSessionWide
          || childProgress.candidatePlanCountSessionWide;
        combined.candidatePlanCountSessionWide = sessionWidePlan;
        const int headPlanGeneration = qMax(
          0, preparedHeadBase.candidatePlanGeneration);
        const int childPlanGeneration = qMax(
          0, childProgress.candidatePlanGeneration);
        const bool distinctPlanGenerations =
          headPlanGeneration > 0
          && childPlanGeneration > 0
          && headPlanGeneration != childPlanGeneration;
        const bool childPlanIsNewer = childPlanGeneration > headPlanGeneration;
        combined.candidatePlanGeneration = qMax(
          headPlanGeneration, childPlanGeneration);
        // The baseline is a durable prefix, not work performed by either
        // slot. Prefer the newer plan generation when the two snapshots
        // differ, otherwise retain the sealed Head baseline. Never add the
        // Head and Prepared values: both describe the same session prefix.
        if (distinctPlanGenerations)
        {
          if (childPlanIsNewer && childProgress.processedBaselineKnown)
          {
            combined.processedBaseline = childProgress.processedBaseline;
            combined.processedBaselineKnown = true;
          }
          else if (childPlanIsNewer)
          {
            // A newer open generation owns the snapshot; its missing
            // baseline cannot be replaced by the retired Head generation.
            combined.processedBaseline = 0;
            combined.processedBaselineKnown = false;
          }
          else if (preparedHeadBase.processedBaselineKnown)
          {
            combined.processedBaseline = preparedHeadBase.processedBaseline;
            combined.processedBaselineKnown = true;
          }
          else
          {
            combined.processedBaseline = 0;
            combined.processedBaselineKnown = false;
          }
        }
        else if (preparedHeadBase.processedBaselineKnown)
        {
          combined.processedBaseline = preparedHeadBase.processedBaseline;
          combined.processedBaselineKnown = true;
        }
        else if (childProgress.processedBaselineKnown)
        {
          combined.processedBaseline = childProgress.processedBaseline;
          combined.processedBaselineKnown = true;
        }
        else
        {
          combined.processedBaseline = 0;
          combined.processedBaselineKnown = false;
        }
        if (distinctPlanGenerations)
        {
          // A Prepared callback can cross a localized plan-generation
          // restart. Those snapshots overlap, so they are alternatives,
          // not disjoint Head/Prepared work that may be summed. The newer
          // generation owns every plan field; in particular, an open
          // replacement must not inherit an exact denominator from the
          // retired Head generation.
          combined.processed = qMax(preparedHeadBase.processed, childProgress.processed);
          combined.total = qMax(preparedHeadBase.total, childProgress.total);
        }
        if (sessionWidePlan)
        {
          if (distinctPlanGenerations)
          {
            if (childPlanIsNewer)
            {
              combined.discoveredCandidates = qMax<qint64>(
                0, childProgress.discoveredCandidates);
              combined.plannedTotal = qMax<qint64>(0, childProgress.plannedTotal);
              combined.plannedTotalFinal = childProgress.plannedTotalFinal;
              combined.candidatePlanCountSessionWide =
                childProgress.candidatePlanCountSessionWide;
            }
            else
            {
              combined.discoveredCandidates = qMax<qint64>(
                0, preparedHeadBase.discoveredCandidates);
              combined.plannedTotal = qMax<qint64>(0, preparedHeadBase.plannedTotal);
              combined.plannedTotalFinal = preparedHeadBase.plannedTotalFinal;
              combined.candidatePlanCountSessionWide =
                preparedHeadBase.candidatePlanCountSessionWide;
            }
          }
          else
          {
            combined.discoveredCandidates = qMax<qint64>(
              preparedHeadBase.discoveredCandidates, childProgress.discoveredCandidates);
            if (childProgress.plannedTotalFinal)
            {
              // A newly closed membership fence is authoritative even when
              // an earlier rolling packet carried a larger lower bound (for
              // example after journal removals).  Do not reintroduce that
              // historical lower bound while preserving the exact latch.
              combined.plannedTotal = childProgress.plannedTotal;
            }
            else if (preparedHeadBase.plannedTotalFinal)
            {
              combined.plannedTotal = preparedHeadBase.plannedTotal;
            }
            else
            {
              combined.plannedTotal = qMax<qint64>(
                preparedHeadBase.plannedTotal, childProgress.plannedTotal);
            }
            combined.plannedTotalFinal =
              preparedHeadBase.plannedTotalFinal || childProgress.plannedTotalFinal;
          }
        }
        else
        {
          combined.discoveredCandidates = add64(
            preparedHeadBase.discoveredCandidates, childProgress.discoveredCandidates);
          combined.plannedTotal = add64(
            preparedHeadBase.plannedTotal, childProgress.plannedTotal);
          combined.plannedTotalFinal =
            preparedHeadBase.plannedTotalFinal && childProgress.plannedTotalFinal;
        }
          // An open plan is a lower bound, so it must cover every candidate
          // discovered so far.  Once the membership fence is closed,
          // plannedTotal is the authoritative snapshot count; it may be
          // smaller than the historical discovered lower bound after
          // journal reconciliation removes candidates.  Do not re-inflate
          // that exact total from discoveredCandidates.
          if (!combined.plannedTotalFinal)
          {
            combined.plannedTotal = qMax<qint64>(
              combined.plannedTotal, combined.discoveredCandidates);
          }
        if (forwardedDiscovery)
        {
          std::lock_guard lock(forwardedDiscovery->mutex);
          if ((forwardedDiscovery->authorizationEpoch == 0
               || forwardedDiscovery->authorizationEpoch
                    == childProgressInput.dataEpoch)
              && (combined.candidatePlanGeneration <= 0
                  || forwardedDiscovery->candidatePlanGeneration
                       == combined.candidatePlanGeneration))
          {
            combined.discoveredCandidates = qMax(
              combined.discoveredCandidates, forwardedDiscovery->discoveredCandidates);
            if (!combined.plannedTotalFinal)
            {
              combined.plannedTotal = qMax(
                combined.plannedTotal, combined.discoveredCandidates);
            }
            combined.candidatePlanCountSessionWide =
              combined.candidatePlanCountSessionWide
              || forwardedDiscovery->discoveredCandidates > 0;
            if (!forwardedDiscovery->currentDirectory.isEmpty())
            {
              combined.currentDirectory = forwardedDiscovery->currentDirectory;
              combined.currentDirectoryEntriesProcessed =
                forwardedDiscovery->currentDirectoryEntries;
              combined.currentDirectoryFilesDiscovered =
                forwardedDiscovery->currentDirectoryFiles;
            }
          }
        }
        normalizeScanPlanTelemetry(
          planProcessedWithBaseline(
            combined.processed,
            combined.processedBaseline,
            combined.processedBaselineKnown),
          combined.discoveredCandidates,
          combined.plannedTotal,
          combined.remainingKnown,
          combined.plannedTotalFinal,
          combined.candidatePlanCountSessionWide, combined.uniqueChecked);
        combined.elapsedMs = qMax(preparedHeadBase.elapsedMs, childProgress.elapsedMs);
        if (distinctPlanGenerations && !childPlanIsNewer)
        {
          combined.estimatedRemainingMs = preparedHeadBase.estimatedRemainingMs;
          combined.etaStable = preparedHeadBase.etaStable;
        }
        else
        {
          combined.estimatedRemainingMs = childProgress.estimatedRemainingMs;
          combined.etaStable = childProgress.etaStable;
        }
        combined.skippedCloudFiles =
          addInt(preparedHeadBase.skippedCloudFiles, childProgress.skippedCloudFiles);
        combined.skippedUnreadableFiles =
          addInt(preparedHeadBase.skippedUnreadableFiles, childProgress.skippedUnreadableFiles);
        combined.skippedDirectories =
          addInt(preparedHeadBase.skippedDirectories, childProgress.skippedDirectories);
        combined.skippedInvalidEntries =
          addInt(preparedHeadBase.skippedInvalidEntries, childProgress.skippedInvalidEntries);
         combined.validatedCandidates =
           add64(preparedHeadBase.validatedCandidates, childProgress.validatedCandidates);
         combined.reusedHashes = add64(preparedHeadBase.reusedHashes, childProgress.reusedHashes);
        combined.contentHashedFiles =
          add64(preparedHeadBase.contentHashedFiles, childProgress.contentHashedFiles);
        combined.contentHashedBytes =
          add64(preparedHeadBase.contentHashedBytes, childProgress.contentHashedBytes);
         combined.databaseWaitMs =
           add64(preparedHeadBase.databaseWaitMs, childProgress.databaseWaitMs);
         combined.stageRowsCommitted =
           add64(preparedHeadBase.stageRowsCommitted, childProgress.stageRowsCommitted);
         // The Prepared slot's durable snapshot can predate the Head commit
         // that is currently being published.  Keep its aggregate out of the
         // live issue-count stream; the outer callback will retain the last
         // committed Head value instead of allowing a newer telemetry packet
         // to regress the badge.
         combined.activeDirectoryIssues = -1;
         combined.activeDirectoryIssuesAuthoritative = false;
        // Prepared telemetry describes the successor slot, so its local
         // zero/default commit fields must never replace the last completed
         // Head sample in the controller.  Once this Prepared slot has
         // itself published, however, its valid newer sample is a real
         // completed Head boundary and may be forwarded with its own
         // identity.  The sequence check prevents a copied predecessor
         // sample from being relabelled as the child.
         const bool childCompletedHeadSample =
           childProgress.rollingCommitMetricsValid
           && childProgress.rollingLastCompletedHeadSlotSequence > preparedHeadSequence
           && childProgress.rollingLastCompletedHeadSlotSequence
                == childProgress.rollingHeadSlotSequence;
         if (childCompletedHeadSample)
         {
           combined.rollingCommitMetricsAuthoritative = true;
           combined.rollingCommitMetricsValid = true;
           combined.rollingLastCompletedHeadSlotSequence =
             childProgress.rollingLastCompletedHeadSlotSequence;
           combined.rollingCommitDurationMs = childProgress.rollingCommitDurationMs;
           combined.rollingCommitOverlapMs = childProgress.rollingCommitOverlapMs;
         }
         else
         {
           combined.rollingCommitMetricsAuthoritative = false;
           combined.rollingCommitMetricsValid = false;
           combined.rollingLastCompletedHeadSlotSequence = 0;
           // The child packet still starts as a copy of its local progress,
           // which may carry that slot's own commit duration/overlap while
           // retaining the predecessor Head sequence in the combined packet.
           // Those values are not a completed Head sample.  Forwarding them
           // under the predecessor sequence lets consumers mistake Prepared
           // work for the first Head transaction (and can produce a false
           // 100% overlap).  Keep the non-authoritative packet explicitly
           // empty; the operation/controller retains the last authoritative
           // Head sample until the next Head packet arrives.
           combined.rollingCommitDurationMs = 0;
           combined.rollingCommitOverlapMs = 0;
         }
         combined.committedResultsAvailable =
           preparedHeadBase.committedResultsAvailable || childProgress.committedResultsAvailable;
        if (childCompletedHeadSample)
        {
          combined.rollingHeadSlotSequence = childProgress.rollingHeadSlotSequence;
          combined.rollingHeadSlotState = childProgress.rollingHeadSlotState;
          combined.rollingPreparedSlotSequence = childProgress.rollingPreparedSlotSequence;
          combined.rollingPreparedSlotState = childProgress.rollingPreparedSlotState;
          combined.rollingHeadSlotStateCode = childProgress.rollingHeadSlotStateCode;
          combined.rollingPreparedSlotStateCode =
            childProgress.rollingPreparedSlotStateCode;
        }
        else
        {
          combined.rollingHeadSlotSequence = preparedHeadSequence;
          combined.rollingHeadSlotState = QStringLiteral("committing");
          combined.rollingPreparedSlotSequence = preparedSequence;
          combined.rollingPreparedSlotState = childProgress.rollingHeadSlotState.isEmpty()
                                                ? QStringLiteral("validating")
                                                : childProgress.rollingHeadSlotState;
          combined.rollingHeadSlotStateCode = dedup::RollingSlotState::Committing;
          combined.rollingPreparedSlotStateCode =
            rollingSlotStateCode(combined.rollingPreparedSlotState);
        }
        if (childCompletedHeadSample)
        {
          // Once the child has crossed its own durable boundary, keep the
          // rest of the rolling labels in that same slot's coordinate
          // system.  Mixing these with the predecessor snapshot makes a
          // valid seq2 sample look like a still-committing seq1 packet.
          combined.waitReason = childProgress.waitReason;
          combined.waitDetail = childProgress.waitDetail;
          combined.rollingActiveCandidates = childProgress.rollingActiveCandidates;
          combined.rollingPreparedCandidates = childProgress.rollingPreparedCandidates;
          combined.rollingSealedCandidates = childProgress.rollingSealedCandidates;
          combined.rollingValidatedUncommitted = childProgress.rollingValidatedUncommitted;
          combined.rollingHeadReservedCandidates =
            childProgress.rollingHeadReservedCandidates;
          combined.rollingPreparedReservedCandidates =
            childProgress.rollingPreparedReservedCandidates;
        }
        else
        {
          combined.waitReason = dedup::ScanWaitReason::DatabaseCommit;
          combined.waitDetail = QStringLiteral(
            "Saving the sealed Head slot while Prepared validation continues.");
          combined.rollingPreparedCandidates = childProgress.rollingActiveCandidates;
          combined.rollingActiveCandidates = preparedHeadBase.rollingActiveCandidates;
          combined.rollingSealedCandidates = preparedHeadBase.rollingSealedCandidates;
          combined.rollingHeadReservedCandidates =
            preparedHeadBase.rollingHeadReservedCandidates;
          combined.rollingPreparedReservedCandidates =
            childProgress.rollingHeadReservedCandidates;
        }
        combined.rollingCommittedFilesPerSecond =
          childProgress.rollingCommittedFilesPerSecond;
        combined.rollingPredictedWalBytes = qMax(
          preparedHeadBase.rollingPredictedWalBytes,
          childProgress.rollingPredictedWalBytes);
        combined.rollingPredictedCandidateMemoryBytes = qMax(
          preparedHeadBase.rollingPredictedCandidateMemoryBytes,
          childProgress.rollingPredictedCandidateMemoryBytes);
        combined.rollingAdaptiveDecisionReason =
          childProgress.rollingAdaptiveDecisionReason.isEmpty()
            ? preparedHeadBase.rollingAdaptiveDecisionReason
            : childProgress.rollingAdaptiveDecisionReason;
        if (!childCompletedHeadSample)
        {
          combined.rollingValidatedUncommitted =
            add64(preparedHeadBase.rollingValidatedUncommitted,
                  childProgress.rollingValidatedUncommitted);
        }
        if (rollingCoordinator)
        {
          std::lock_guard lock(rollingCoordinator->mutex);
          combined.committedResultsGeneration = qMax(
            combined.committedResultsGeneration,
            rollingCoordinator->committedResultsGeneration);
          combined.committedResultsAvailable =
            combined.committedResultsAvailable
            || rollingCoordinator->committedResultsAvailable;
          if (!rollingCoordinator->committedHeadState.isEmpty())
          {
            combined.rollingHeadSlotState = rollingCoordinator->committedHeadState;
            combined.rollingHeadSlotStateCode =
              rollingSlotStateCode(combined.rollingHeadSlotState);
          }
        }
        if (
          !preparedProgressPublicationFence
          || !preparedProgressPublicationFence->tryBegin(
            preparedProgressPublicationState,
            scanControl != nullptr
              && scanControl->pauseRequested.load(std::memory_order_acquire)))
        {
          return;
        }
        const auto publicationGuard = qScopeGuard([
          preparedProgressPublicationFence]() { preparedProgressPublicationFence->finish(); });
        // Recheck immediately before forwarding. A local Prepared return is
        // linearized by closing its per-slot state; a shared pause is
        // linearized by acknowledgePause() and waits for this admitted
        // callback before emitting its acknowledgement.
        if (
          (preparedGate
              && preparedGate->abortPrepared.load(std::memory_order_acquire))
          || (scanControl != nullptr
              && scanControl->pauseRequested.load(std::memory_order_acquire)))
        {
          return;
        }
        if (rollingProgressSink)
        {
          std::function<void(const ScanProgress&)> sinkCallback;
          {
            std::lock_guard lock(rollingProgressSink->mutex);
            sinkCallback = rollingProgressSink->callback;
          }
          if (sinkCallback)
          {
            sinkCallback(combined);
          }
        }
      };
    if (preparedRollingPass && operationResources->rollingPreparedHandoff)
    {
      // Install the already-allocated wrapper before launching either
      // asynchronous task.  The outer coordinator cannot consume it until
      // this Prepared future settles, while this guard removes the
      // reservation even if std::async fails before a worker exists.  The
      // terminal owner must still delete that reserved empty run.
      const auto handoff = operationResources->rollingPreparedHandoff;
      std::lock_guard lock(handoff->mutex);
      if (handoff->queued || !preallocatedQueuedPreparedSlot)
      {
        result.errorMessage = QStringLiteral(
          "The rolling Prepared successor handoff changed before launch.");
        return false;
      }
      preallocatedQueuedPreparedSlot->resources = preparedResources;
      preallocatedQueuedPreparedSlot->runId = preparedResources->preparedRunId;
      preallocatedQueuedPreparedSlot->sequence =
        preparedResources->rollingPreparedSlotSequence;
      preallocatedQueuedPreparedSlot->reservedCandidates =
        preparedResources->rollingPreparedReservedCandidates;
      preallocatedQueuedPreparedSlot->targetCandidates =
        preparedResources->rollingReservedTargetCandidates;
      handoff->queued = preallocatedQueuedPreparedSlot;
    }
    try
    {
      operationResources->rollingPreparedFuture = std::async(
        std::launch::async,
        [request = this->request,
         scanControl = this->scanControl,
         preparedResources,
         preparedProgressCallback,
         preparedOperationId]() {
          const dedup::diagnostics::OperationScope operation(preparedOperationId);
          [[maybe_unused]] const auto preparedWorkGuard = qScopeGuard([preparedResources]() {
            if (!preparedResources->rollingCommitGate)
            {
              return;
            }
            preparedResources->rollingCommitGate->notePreparedSlotFinished();
          });
          return ScanWorker::runPipelineSlot(
            request,
            preparedProgressCallback,
            scanControl,
            preparedResources.get(),
            ScanPassRole::PreparedSlot);
        }).share();
    }
    catch (const std::exception& error)
    {
      result.errorMessage = QString::fromUtf8(error.what());
      return false;
    }
    catch (...)
    {
      result.errorMessage = QStringLiteral("The Prepared rolling successor could not start.");
      return false;
    }
    if (preparedRollingPass && preallocatedQueuedPreparedSlot)
    {
      preallocatedQueuedPreparedSlot->future = operationResources->rollingPreparedFuture;
      // From this point the wrapper owns the future even if the watchdog
      // launch below fails; terminal retirement can still abort and reap it.
    }
    // Monitor Prepared's bounded readiness deadline.  Head waits for this
    // same short admission window below, so its writer request cannot jump
    // ahead of the Prepared lease and first validation admission.  The
    // watchdog still owns timeout cancellation and never touches Head's
    // shared ScanControl.
    const qint64 preparedReadinessTimeoutMs =
      request.rollingPreparedReadinessTimeoutMsOverrideForTesting > 0
        ? request.rollingPreparedReadinessTimeoutMsOverrideForTesting
        : 2'000;
    operationResources->rollingPreparedReadinessWatchdog = std::async(
      std::launch::async,
      [gate = preparedResources->rollingCommitGate,
       scanControl = this->scanControl,
       // When ScanControl is supplied it is the sole writable cancellation
       // authority.  The operation context token serves callers that do
       // not provide a control object, but a pre-cancelled
       // context must not abort a fresh, control-owned scan's Prepared slot.
       cancellationToken = scanControl == nullptr ? request.context.cancellationToken : nullptr,
       preparedReadinessTimeoutMs]() {
        std::unique_lock lock(gate->mutex);
        const bool signalled = gate->waitForPreparedReadiness(
          lock,
          preparedReadinessTimeoutMs,
          [&]() {
            return gate->preparedValidationStarted
                   || gate->preparedNoWorkReady
                   || gate->preparedWorkFinished
                   || gate->abortPrepared.load(std::memory_order_acquire)
                   || (scanControl != nullptr && scanControl->cancellationRequested())
                   || (cancellationToken
                       && cancellationToken->load(std::memory_order_acquire));
          });
        const bool cancelled =
          (scanControl != nullptr && scanControl->cancellationRequested())
          || (cancellationToken && cancellationToken->load(std::memory_order_acquire));
        const bool shouldAbort =
          (!signalled || cancelled)
          && !gate->preparedValidationStarted
          && (!gate->preparedNoWorkReady || cancelled);
        if (shouldAbort)
        {
          // Record the actual deadline while holding the gate. Head's
          // wait can wake on abortPrepared after this watchdog wins the
          // race; that remains a timeout, not an unrelated local return.
          if (!signalled && !cancelled)
          {
            gate->preparedReadinessTimedOut = true;
          }
          // Do not invoke the slot stop callbacks while holding the gate
          // mutex.  Cancellation walks scheduler callbacks synchronously;
          // those callbacks may need to publish a completion that takes
          // this same gate on its way out.
          lock.unlock();
          gate->requestPreparedAbort();
          lock.lock();
        }
      }).share();
    operationResources->rollingPreparedReadinessDeadlineMs =
      QDateTime::currentMSecsSinceEpoch() + preparedReadinessTimeoutMs;

    if (preparedRollingPass && operationResources->rollingPreparedHandoff)
    {
      // A Prepared slot is allowed to publish exactly one successor into
      // the operation-owned handoff.  The outer coordinator consumes this
      // value only after the current Prepared future has settled and its
      // sequence has been promoted, so no child can recursively create a
      // third unpublished slot.
      const auto handoff = operationResources->rollingPreparedHandoff;
      std::lock_guard lock(handoff->mutex);
      if (handoff->queued != preallocatedQueuedPreparedSlot || !preallocatedQueuedPreparedSlot)
      {
        // The occupancy/allocation proof is performed before the async
        // future is launched.  Reaching this branch would mean that the
        // operation handoff changed concurrently or the bounded preflight
        // was bypassed; never overwrite the existing owner.  Request local
        // abort and let the operation's already-owned future/retirement
        // path settle this slot rather than returning with an orphan.
        qCWarning(dedup::diagnostics::scan).noquote()
          << QStringLiteral(
               "Rolling Prepared successor handoff changed after preflight; aborting local successor.");
        preparedResources->rollingCommitGate->requestPreparedAbort();
      }
      else
      {
        preallocatedQueuedPreparedSlot->resources = preparedResources;
        preallocatedQueuedPreparedSlot->future = operationResources->rollingPreparedFuture;
        preallocatedQueuedPreparedSlot->readinessWatchdog =
          operationResources->rollingPreparedReadinessWatchdog;
        preallocatedQueuedPreparedSlot->readinessDeadlineMs =
          operationResources->rollingPreparedReadinessDeadlineMs;
        qCInfo(dedup::diagnostics::scan).noquote()
          << QStringLiteral("Queued rolling Prepared successor after durable Head boundary.");
      }
    }
  }

  // Admit the Prepared successor's durable lease and scheduler work before
  // Head queues atomic publication, so Prepared does not wait behind Head
  // on the sole SQLite writer. Bound the readiness wait; on timeout, retire
  // the successor asynchronously and let Head create its normal successor
  // in the commit transaction.
  if (reserveRollingSuccessor && operationResources != nullptr
      && operationResources->rollingPreparedResources
      && operationResources->rollingPreparedResources->rollingCommitGate)
  {
    const std::shared_ptr<RollingSlotCommitGate> gate =
      operationResources->rollingPreparedResources->rollingCommitGate;
    const qint64 readinessTimeoutMs =
      request.rollingPreparedReadinessTimeoutMsOverrideForTesting > 0
        ? request.rollingPreparedReadinessTimeoutMsOverrideForTesting
        : 2'000;
    std::unique_lock lock(gate->mutex);
    static_cast<void>(gate->waitForPreparedReadiness(
      lock,
      readinessTimeoutMs,
      [&]() {
        return gate->preparedValidationStarted
               || gate->preparedNoWorkReady
               || gate->preparedWorkFinished
               || gate->abortPrepared.load(std::memory_order_acquire)
               || (scanControl != nullptr && scanControl->pauseRequested.load(
                     std::memory_order_acquire))
               || (scanControl != nullptr && scanControl->cancellationRequested())
               || (scanControl == nullptr && request.context.cancellationToken
                   && request.context.cancellationToken->load(std::memory_order_acquire));
      }));
    const bool validationStarted = gate->preparedValidationStarted;
    const bool noWorkReady = gate->preparedNoWorkReady;
    // The wait predicate also wakes when the Prepared worker has finished
    // its bounded replay before admitting a validation task.  For an empty
    // successor this is a normal local boundary rather than a timeout; a
    // worker error is still carried by its future and remains authoritative
    // at promotion.  Only a slot that is neither admitted nor finished is
    // eligible for the retirement path below.
    const bool workFinished = gate->preparedWorkFinished;
    const bool readinessSatisfied = validationStarted || noWorkReady || workFinished;
    const bool paused =
      scanControl != nullptr && scanControl->pauseRequested.load(std::memory_order_acquire);
    const bool cancelled =
      (scanControl != nullptr && scanControl->cancellationRequested())
      || (scanControl == nullptr && request.context.cancellationToken
          && request.context.cancellationToken->load(std::memory_order_acquire));
    const bool locallyAborted = gate->abortPrepared.load(std::memory_order_acquire);
    if (!readinessSatisfied && !paused && !cancelled && !locallyAborted)
    {
      gate->preparedReadinessTimedOut = true;
    }
    const bool readinessTimedOut = gate->preparedReadinessTimedOut;
    lock.unlock();

    if (readinessSatisfied && (workFinished || noWorkReady) && !validationStarted
        && !paused && !cancelled && !locallyAborted
        && request.observeRollingSlotForTesting && operationResources != nullptr)
    {
      // A Prepared worker can either finish before admitting validation or
      // prove that an empty replay has no work before it reaches the FIFO
      // predecessor gate.  Keep those boundaries distinct: the latter is
      // readiness only, and the future still owns normal FIFO settlement.
      request.observeRollingSlotForTesting(
        operationResources->rollingPreparedSlotSequence,
        noWorkReady ? QStringLiteral("prepared-no-work-ready")
                    : QStringLiteral("prepared-finished-before-validation"));
    }

    if (!readinessSatisfied || paused || cancelled || locallyAborted)
    {
      if (readinessTimedOut && !paused && !cancelled
          && request.observeRollingSlotForTesting && operationResources != nullptr)
      {
        request.observeRollingSlotForTesting(
          operationResources->rollingPreparedSlotSequence,
          QStringLiteral("prepared-readiness-timeout"));
      }
      gate->requestPreparedAbort();
      if (cancelled)
      {
        result.cancelled = true;
        // Preserve the non-blocking cancellation boundary even when the
        // shared operation is stopping.  The outer retirement guard owns
        // the returned future and any empty-run cleanup.
        static_cast<void>(retirePreparedAfterReadinessDeadline());
        rollingSuccessorReservedForLastCommit = false;
        return false;
      }
      qCInfo(dedup::diagnostics::scan).noquote()
        << (paused
              ? QStringLiteral("Pause requested; returning Prepared before Head commit.")
              : QStringLiteral(
                  "Prepared rolling slot did not reach validation admission within %1 ms; retiring before Head commit.")
                  .arg(readinessTimeoutMs));
      if (!retirePreparedAfterReadinessDeadline())
      {
        result.errorMessage = QStringLiteral(
          "The Prepared rolling successor could not be retired before Head publication.");
        return false;
      }
      // The retired slot remains represented by rollingRetiredPrepared and
      // is reaped at a later boundary.  It is no longer an active successor
      // for this commit, so let Head create the ordinary next run.
      reserveRollingSuccessor = false;
      rollingSuccessorReservedForLastCommit = false;
    }
  }
  rollingSuccessorReservedForLastCommit = reserveRollingSuccessor;
  const bool createNextRunInHeadTransaction =
    !preparedRollingPass && createNextRun && hasPublicationWork && !reserveRollingSuccessor;
  const auto abortPreparedRollingSlot = [&]() {
    if (!reserveRollingSuccessor || operationResources == nullptr
        || !operationResources->rollingPreparedResources)
    {
      return;
    }
    const auto gate = operationResources->rollingPreparedResources->rollingCommitGate;
    if (gate)
    {
      gate->requestPreparedAbort();
    }
    if (operationResources->rollingPreparedFuture.valid())
    {
      try
      {
        static_cast<void>(operationResources->rollingPreparedFuture.get());
        operationResources->rollingPreparedFuture = {};
      }
      catch (const std::exception& error)
      {
        qCWarning(dedup::diagnostics::scan).noquote()
          << QStringLiteral("Prepared rolling slot failed while being returned: %1")
               .arg(QString::fromUtf8(error.what()));
      }
      operationResources->rollingPreparedFuture = {};
    }
    operationResources->rollingPreparedResources.reset();
    operationResources->rollingPreparedReservedCandidates = 0;
    // The helper has returned its leases, but the foreground operation
    // still owns this reserved run ID.  Preserve it so `run()` can delete
    // the empty unfinished reservation after the helper's queued stage
    // cleanup; otherwise cancellation/failure would leave a recoverable
    // but unnecessary unfinished scan run behind.
    operationResources->rollingPreparedSlotState = QStringLiteral("returning");
  };
  struct ProgressiveCommitResult
  {
    dedup::DirectoryCompletionDrainResult directoryCompletions;
    dedup::CandidateMembershipCheckDelta membershipCheck;
    bool membershipCheckAvailable = false;
    bool walReaderPinned = false;
    qint64 walCheckpointTarget = 0;
    qint64 walCheckpointP95BytesPerRow = 0;
    qint64 nextRunId = 0;
    qint64 committedRows = 0;
    qint64 walBytesBefore = 0;
    qint64 walBytesAfter = 0;
    qint64 storageAdmissionNs = 0;
    qint64 mergeNs = 0;
    qint64 frontierNs = 0;
    qint64 nextRunNs = 0;
    qint64 commitNs = 0;
    qint64 transactionNs = 0;
    qint64 totalNs = 0;
    qint64 transactionStartUtcMs = 0;
    qint64 transactionEndUtcMs = 0;
    qint64 transactionAttempt = 0;
    qint64 preparedOverlapNs = 0;
    qint64 preparedIdleNs = 0;
    qint64 preparedFeederEmptyIdleNs = 0;
    qint64 preparedSchedulerQueuedIdleNs = 0;
    qint64 preparedSchedulerBlockedIdleNs = 0;
    qint64 preparedUnknownIdleNs = 0;
    qint64 preparedIdleTransitions = 0;
    std::array<qint64, kRollingPreparedFeederPhaseCount> preparedFeederPhaseIdleNs{};
    qint64 preparedLeaseCount = 0;
    bool preparedLeaseCountKnown = false;
    qint64 preparedWorkStartedBegin = 0;
    qint64 preparedWorkStartedEnd = 0;
    qint64 preparedWorkFinishedBegin = 0;
    qint64 preparedWorkFinishedEnd = 0;
    qint64 preparedActiveWorkersBegin = 0;
    qint64 preparedActiveWorkersEnd = 0;
    qint64 preparedNativeStartedBegin = 0;
    qint64 preparedNativeStartedEnd = 0;
    qint64 preparedNativeRetiredBegin = 0;
    qint64 preparedNativeRetiredEnd = 0;
    qint64 preparedNativeStartFirstElapsedNs = 0;
    qint64 preparedNativeStartLastElapsedNs = 0;
    qint64 preparedNativeRetireFirstElapsedNs = 0;
    qint64 preparedNativeRetireLastElapsedNs = 0;
    bool preparedNativeCohortKnown = false;
    bool preparedCohortExhaustionWitness = false;
    bool preparedReadyAtStart = false;
    bool preparedActiveAtStart = false;
    bool preparedFinishedBeforeCommitEnd = false;
    bool transactionStarted = false;
    bool transactionSucceeded = false;
    QString errorMessage;
  };
  try
  {
    if (rollingSlotBoundary && operationResources != nullptr)
    {
      operationResources->rollingHeadSlotState = QStringLiteral("sealed");
      operationResources->rollingSealedCandidates =
        static_cast<qint64>(acceptedIds.size()) + static_cast<qint64>(rejectedIds.size());
      operationResources->rollingValidatedUncommitted =
        operationResources->rollingSealedCandidates;
      if (request.observeRollingSlotForTesting)
      {
        request.observeRollingSlotForTesting(
          operationResources->rollingHeadSlotSequence, QStringLiteral("sealed"));
      }
      operationResources->rollingHeadSlotState = QStringLiteral("committing");
      if (request.observeRollingSlotForTesting)
      {
        request.observeRollingSlotForTesting(
          operationResources->rollingHeadSlotSequence, QStringLiteral("commit-start"));
      }
      // Empty rolling boundaries only advance the durable frontier; there
      // is no publication work (and therefore no Head/Prepared overlap) to
      // hold in the test hook.  Keep the hook tied to an actual bounded
      // publication so synthetic writer-delay tests do not charge an
      // artificial delay for bootstrap/terminal no-op boundaries.
      if (request.beforeRollingSlotCommitForTesting && hasPublicationWork)
      {
        request.beforeRollingSlotCommitForTesting(operationResources->rollingHeadSlotSequence);
      }
    }
    // Keep immutable identities with this Head transaction.  The operation
    // resources advance to the next slot immediately after publication, so
    // reading them later would bind the timing record to the successor.
    const qint64 timingRunId = runId;
    const qint64 timingHeadSlot =
      operationResources != nullptr ? operationResources->rollingHeadSlotSequence : 0;
    const qint64 timingPreparedSlot =
      reserveRollingSuccessor && operationResources != nullptr
        ? operationResources->rollingPreparedSlotSequence
        : 0;
    qint64 nextTransactionAttempt = 0;
    const auto submitProgressiveCommit = [&]() {
      const qint64 transactionAttempt =
        nextTransactionAttempt < std::numeric_limits<qint64>::max()
          ? ++nextTransactionAttempt
          : nextTransactionAttempt;
      const std::shared_ptr<RollingSlotCommitGate> commitMeasurementGate =
        rollingSlotBoundary
            && reserveRollingSuccessor
            && operationResources != nullptr
            && operationResources->rollingPreparedResources != nullptr
          ? operationResources->rollingPreparedResources->rollingCommitGate
          : nullptr;
      auto progressiveCommitFuture = writeCoordinator
        ->submitCancellable(
          [currentRunId = runId,
           sessionId = durableSession.sessionId,
           preparedStageOwner = this->preparedStageOwner,
           acceptedIds,
           rejectedIds,
           returnedPreparedIds,
           afterCommitted = makeDurableCompletionPublisher(acceptedIds, rejectedIds),
           acceptedCacheRequeueKeys,
           rejectedCacheRequeueKeys,
           createNextRun = createNextRunInHeadTransaction,
           mediaMode = static_cast<int>(request.mediaMode),
            databasePath = request.databasePath,
            rollingSlotBoundary,
            journalPageBoundary,
            observeJournalPageWalBoundaryForTesting =
              request.observeJournalPageWalBoundaryForTesting,
            rollingCommitTarget =
              operationResources != nullptr
                ? qMax<qint64>(
                    2'048,
                    operationResources->rollingReservedTargetCandidates)
                : qint64{4'096},
            observedP95WalBytesPerRow =
               operationResources != nullptr
                 && operationResources->rollingWalSampleCount >= 3
                 ? operationResources->rollingObservedP95WalBytesPerRow
                 : qint64{0},
            transactionAttempt,
            commitMeasurementGate,
            workScheduler = this->workScheduler,
            preparedQueueDeviceSlots = this->preparedQueueDeviceSlots,
            afterAppliedBeforeCommit =
             request.afterProgressiveBatchAppliedBeforeCommitForTesting](
            QSqlDatabase& writeDatabase) {
            ProgressiveCommitResult value;
            value.transactionAttempt = transactionAttempt;
            QElapsedTimer totalWriterTimer;
            totalWriterTimer.start();
            QElapsedTimer writerPhaseTimer;
            writerPhaseTimer.start();
            const qint64 changedFrontierRows =
              static_cast<qint64>(acceptedIds.size())
              + static_cast<qint64>(rejectedIds.size());
            const qint64 journalPageTarget = journalPageBoundary
                                               ? qBound<qint64>(
                                                   qint64{1},
                                                   qMax<qint64>(
                                                     qint64{1},
                                                     changedFrontierRows),
                                                   static_cast<qint64>(
                                                     dedup::kMaximumJournalPageRecords))
                                               : qint64{0};
            QString storageError;
            if (!journalPageBoundary
                && !dedup::DurableScanState::maintainStorageReserve(
                  databasePath,
                  qMax<qint64>(
                    2LL * 1024LL * 1024LL,
                    changedFrontierRows > std::numeric_limits<qint64>::max() / 1024LL
                      ? std::numeric_limits<qint64>::max()
                      : changedFrontierRows * 1024LL),
                  nullptr,
                  &storageError))
            {
              value.errorMessage = storageError;
              return value;
            }
            if (journalPageBoundary)
            {
              const dedup::RollingWalPreparationResult preparation =
                dedup::DurableScanState::prepareWalForRollingCommitDetailed(
                  writeDatabase, databasePath, journalPageTarget, 0);
              if (!preparation.ready())
              {
                value.walReaderPinned = preparation.status
                  == dedup::RollingWalPreparationStatus::PinnedReader;
                value.walCheckpointTarget = journalPageTarget;
                value.errorMessage = preparation.errorMessage;
                return value;
              }
              value.walBytesBefore = preparation.admission.currentWalBytes;
              if (!dedup::DurableScanState::maintainRollingSlotStorageReserve(
                    databasePath,
                    journalPageTarget,
                    0,
                    0,
                    preparation.admission.currentWalBytes,
                    nullptr,
                    &value.errorMessage))
              {
                return value;
              }
              if (observeJournalPageWalBoundaryForTesting)
              {
                observeJournalPageWalBoundaryForTesting(true, value.walBytesBefore);
              }
            }
            else if (rollingSlotBoundary)
            {
              const dedup::RollingWalPreparationResult preparation =
                dedup::DurableScanState::prepareWalForRollingCommitDetailed(
                  writeDatabase, databasePath, rollingCommitTarget, observedP95WalBytesPerRow);
              if (!preparation.ready())
              {
                value.walReaderPinned = preparation.status
                  == dedup::RollingWalPreparationStatus::PinnedReader;
                value.walCheckpointTarget = rollingCommitTarget;
                value.walCheckpointP95BytesPerRow = observedP95WalBytesPerRow;
                value.errorMessage = preparation.errorMessage;
                return value;
              }
              value.walBytesBefore = preparation.admission.currentWalBytes;
            }
            value.storageAdmissionNs = writerPhaseTimer.nsecsElapsed();
            writerPhaseTimer.restart();
            if (!writeDatabase.transaction())
            {
              value.errorMessage = writeDatabase.lastError().text();
              return value;
            }
            value.transactionStarted = true;
            QElapsedTimer transactionTimer;
            transactionTimer.start();
            value.transactionStartUtcMs = QDateTime::currentDateTimeUtc().toMSecsSinceEpoch();
            bool commitMeasurementFinished = false;
            if (commitMeasurementGate)
            {
              // The successor can already be waiting at its FIFO boundary,
              // so a worker callback is not guaranteed during this commit.
              // Seed every covered device before opening the measurement.
              // Never acquire the scheduler mutex while holding the gate.
              QVector<RollingSlotCommitGate::PreparedQueueDeviceObservation> queueObservations;
              queueObservations.reserve(preparedQueueDeviceSlots.size());
              for (const qsizetype deviceSlot : preparedQueueDeviceSlots)
              {
                const auto snapshot = workScheduler->metadataAdmissionSnapshot(deviceSlot);
                queueObservations.push_back({
                  .deviceSlot = deviceSlot,
                  .valid = snapshot.valid,
                  .queuedMetadataValidations = snapshot.queuedMetadataValidations,
                  .metadataDispatchBlocked = snapshot.metadataDispatchBlocker
                    != dedup::WorkScheduler::MetadataDispatchBlocker::None,
                });
              }
              const auto measurement =
                commitMeasurementGate->beginHeadCommitMeasurement(queueObservations);
              value.preparedReadyAtStart = measurement.preparedReadyAtStart;
              value.preparedActiveAtStart = measurement.preparedActiveAtStart;
              value.preparedLeaseCount = measurement.preparedLeaseCount;
              value.preparedLeaseCountKnown = measurement.preparedLeaseCountKnown;
              value.preparedWorkStartedBegin = measurement.preparedWorkStartedBegin;
              value.preparedWorkFinishedBegin = measurement.preparedWorkFinishedBegin;
              value.preparedActiveWorkersBegin = measurement.preparedActiveWorkersBegin;
              value.preparedNativeStartedBegin = measurement.preparedNativeStartedBegin;
              value.preparedNativeRetiredBegin = measurement.preparedNativeRetiredBegin;
              value.preparedNativeCohortKnown = measurement.preparedNativeCohortKnown;
            }
            const auto finishCommitMeasurement = [&]() noexcept {
              if (commitMeasurementFinished)
              {
                return;
              }
              if (commitMeasurementGate)
              {
                const auto measurement = commitMeasurementGate->finishHeadCommitMeasurement();
                value.preparedOverlapNs = measurement.preparedOverlapNs;
                value.preparedIdleNs = measurement.preparedIdleNs;
                value.preparedFeederEmptyIdleNs = measurement.preparedFeederEmptyIdleNs;
                value.preparedSchedulerQueuedIdleNs =
                  measurement.preparedSchedulerQueuedIdleNs;
                value.preparedSchedulerBlockedIdleNs =
                  measurement.preparedSchedulerBlockedIdleNs;
                value.preparedUnknownIdleNs = measurement.preparedUnknownIdleNs;
                value.preparedIdleTransitions = measurement.preparedIdleTransitions;
                value.preparedFeederPhaseIdleNs = measurement.preparedFeederPhaseIdleNs;
                value.preparedFinishedBeforeCommitEnd =
                  measurement.preparedFinishedBeforeCommitEnd;
                value.preparedLeaseCount = measurement.preparedLeaseCount;
                value.preparedLeaseCountKnown = measurement.preparedLeaseCountKnown;
                value.preparedWorkStartedEnd = measurement.preparedWorkStartedEnd;
                value.preparedWorkFinishedEnd = measurement.preparedWorkFinishedEnd;
                value.preparedActiveWorkersEnd = measurement.preparedActiveWorkersEnd;
                value.preparedNativeStartedEnd = measurement.preparedNativeStartedEnd;
                value.preparedNativeRetiredEnd = measurement.preparedNativeRetiredEnd;
                value.preparedNativeStartFirstElapsedNs =
                  measurement.preparedNativeStartFirstElapsedNs;
                value.preparedNativeStartLastElapsedNs =
                  measurement.preparedNativeStartLastElapsedNs;
                value.preparedNativeRetireFirstElapsedNs =
                  measurement.preparedNativeRetireFirstElapsedNs;
                value.preparedNativeRetireLastElapsedNs =
                  measurement.preparedNativeRetireLastElapsedNs;
                value.preparedNativeCohortKnown = measurement.preparedNativeCohortKnown;
                value.preparedCohortExhaustionWitness =
                  measurement.preparedCohortExhaustionWitness;
              }
              commitMeasurementFinished = true;
            };
            auto commitMeasurementGuard = qScopeGuard(finishCommitMeasurement);
            const auto rollback = [&](const QString& error) {
              writeDatabase.rollback();
              value.errorMessage = error;
              value.nextRunId = 0;
              value.membershipCheck = {};
              value.membershipCheckAvailable = false;
              value.transactionEndUtcMs = QDateTime::currentDateTimeUtc().toMSecsSinceEpoch();
              value.transactionNs = transactionTimer.nsecsElapsed();
              finishCommitMeasurement();
              return value;
            };
            const QString markerError =
              markStagedRunPartial(writeDatabase, currentRunId, false);
            if (!markerError.isEmpty())
            {
              return rollback(markerError);
            }
            while (true)
            {
              const PartialMergeBatchResult merged =
                mergePartialStagedRunAtomically(writeDatabase, currentRunId, 256, {}, false);
              if (!merged.errorMessage.isEmpty())
              {
                return rollback(merged.errorMessage);
              }
              value.committedRows =
                merged.persistedRows > std::numeric_limits<qint64>::max() - value.committedRows
                  ? std::numeric_limits<qint64>::max()
                  : value.committedRows + merged.persistedRows;
              if (merged.state == StagedRunCleanupBatchState::Done)
              {
                break;
              }
            }
            value.mergeNs = writerPhaseTimer.nsecsElapsed();
            writerPhaseTimer.restart();
            QString frontierError;
            if (!dedup::DurableScanState::finishFileCandidates(
                  writeDatabase,
                  sessionId,
                  acceptedIds,
                  rejectedIds,
                  QStringLiteral("Candidate could not be validated."),
                  &frontierError,
                  false,
                  &value.directoryCompletions,
                  &value.membershipCheck))
            {
              return rollback(frontierError);
            }
            value.membershipCheckAvailable =
              !acceptedIds.isEmpty() || !rejectedIds.isEmpty();
            if (!dedup::DurableScanState::finishCacheValidationRequeue(
                  writeDatabase,
                  acceptedCacheRequeueKeys,
                  rejectedCacheRequeueKeys,
                  QStringLiteral("The changed path could not be validated safely."),
                  &frontierError,
                  false))
            {
              return rollback(frontierError);
            }
            // Clearing the role belongs to the same transaction as the
            // canonical merge and exact frontier settlement. A crash before
            // COMMIT therefore retains the discard-only Prepared role.
            if (!returnedPreparedIds.isEmpty() && !preparedStageOwner)
            {
              return rollback(QStringLiteral(
                "Deferred-volume lease return requires a Prepared stage-run owner."));
            }
            if (preparedStageOwner)
            {
              const auto& owner = *preparedStageOwner;
              if (owner.scanRunId != currentRunId)
              {
                return rollback(QStringLiteral("Prepared publication changed its reserved-run identity."));
              }
              // Leases on a runtime-deferred volume were neither accepted
              // nor rejected. Return exactly those IDs here so the marker
              // clear below observes no remaining Prepared lease.
              if (!dedup::DurableScanState::returnLeasedFileJobs(
                    writeDatabase, sessionId, returnedPreparedIds, &frontierError, false))
              {
                return rollback(frontierError);
              }
              if (!dedup::DurableScanState::clearPreparedStageRunMarker(
                    writeDatabase, owner.scanRunId, owner.sessionId, owner.generation,
                    owner.leaseRunId, owner.leaseToken, &frontierError, false))
              {
                return rollback(frontierError);
              }
            }
            value.frontierNs = writerPhaseTimer.nsecsElapsed();
            writerPhaseTimer.restart();
            if (createNextRun)
            {
              QSqlQuery nextRun(writeDatabase);
              nextRun.prepare(QStringLiteral(
                "INSERT INTO scan_runs(started_ms, media_mode, is_partial) VALUES(?, ?, 1)"));
              nextRun.bindValue(0, QDateTime::currentMSecsSinceEpoch());
              nextRun.bindValue(1, mediaMode);
              if (!nextRun.exec())
              {
                return rollback(nextRun.lastError().text());
              }
              value.nextRunId = nextRun.lastInsertId().toLongLong();
              if (value.nextRunId <= 0)
              {
                return rollback(QStringLiteral("The next progressive scan run is invalid."));
              }
            }
            value.nextRunNs = writerPhaseTimer.nsecsElapsed();
            writerPhaseTimer.restart();
            try
            {
              if (afterAppliedBeforeCommit)
              {
                afterAppliedBeforeCommit();
              }
            }
            catch (...)
            {
              writeDatabase.rollback();
              throw;
            }
            if (!writeDatabase.commit())
            {
              const QString error = writeDatabase.lastError().text();
              writeDatabase.rollback();
              value.errorMessage = error;
              value.nextRunId = 0;
            }
            else
            {
              value.transactionSucceeded = true;
              afterCommitted(value.directoryCompletions,
                value.membershipCheckAvailable ? &value.membershipCheck : nullptr);
            }
            value.transactionNs = transactionTimer.nsecsElapsed();
            value.transactionEndUtcMs = QDateTime::currentDateTimeUtc().toMSecsSinceEpoch();
            finishCommitMeasurement();
            commitMeasurementGuard.dismiss();
            value.commitNs = writerPhaseTimer.nsecsElapsed();
            if (value.errorMessage.isEmpty() && (rollingSlotBoundary || journalPageBoundary))
            {
              const dedup::WalFileSizeResult wal =
                dedup::DurableScanState::inspectWalFileSize(databasePath);
              if (!wal.known)
              {
                value.errorMessage = wal.errorMessage;
                return value;
              }
              value.walBytesAfter = wal.bytes;
              if (journalPageBoundary && observeJournalPageWalBoundaryForTesting)
              {
                observeJournalPageWalBoundaryForTesting(false, value.walBytesAfter);
              }
            }
            value.totalNs = totalWriterTimer.nsecsElapsed();
            qCInfo(dedup::diagnostics::scan).noquote()
              << QStringLiteral(
                   "{\"event\":\"progressive_commit_sql\",\"run_id\":%1,"
                   "\"candidate_rows\":%2,\"committed_rows\":%3,"
                   "\"storage_admission_ns\":%4,\"merge_ns\":%5,"
                   "\"frontier_ns\":%6,\"next_run_ns\":%7,"
                   "\"commit_ns\":%8,\"transaction_ns\":%9,\"total_ns\":%10}")
                   .arg(currentRunId)
                   .arg(changedFrontierRows)
                   .arg(value.committedRows)
                   .arg(value.storageAdmissionNs)
                   .arg(value.mergeNs)
                   .arg(value.frontierNs)
                   .arg(value.nextRunNs)
                   .arg(value.commitNs)
                   .arg(value.transactionNs)
                   .arg(value.totalNs);
            return value;
          },
          rollingSlotBoundary ? std::stop_token{} : scanStopToken,
          DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion);
      waitForWriterFuture(progressiveCommitFuture);
      return progressiveCommitFuture.get();
    };
    const auto submitWithReaderRetry = [&]() -> std::optional<ProgressiveCommitResult> {
      QElapsedTimer retryTimer;
      retryTimer.start();
      std::optional<RollingReaderBarrierRequest> retainedBarrier;
      const auto releaseBarrier = [&]() {
        if (retainedBarrier.has_value() && request.rollingReaderBarrierReleased)
        {
          try
          {
            request.rollingReaderBarrierReleased(*retainedBarrier);
          }
          catch (...)
          {
            qCWarning(dedup::diagnostics::scan)
              << "Head commit reader barrier release callback failed.";
          }
        }
        retainedBarrier.reset();
        rollingReaderBarrierWaitReason = dedup::ScanWaitReason::None;
        rollingReaderBarrierWaitDetail.clear();
      };
      const auto releaseGuard = qScopeGuard(releaseBarrier);
      while (true)
      {
        ProgressiveCommitResult attempt = submitProgressiveCommit();
        if (!attempt.walReaderPinned)
        {
          return attempt;
        }
        // The writer returned before transaction(), so no rows, cursors or
        // counters were published. Retry the same immutable payload only
        // after the registered readers have drained, outside the writer.
        qCInfo(dedup::diagnostics::scan)
          << "Head WAL admission found a reader pin; draining before retry."
          << attempt.walCheckpointTarget << retryTimer.elapsed();
        releaseBarrier();
        const qint64 remainingMs = qMax<qint64>(0, 10'000 - retryTimer.elapsed());
        bool exhausted = remainingMs == 0;
        if (remainingMs > 0
            && prepareSuccessorWalWithReaderBarrier(
              attempt.walCheckpointTarget,
              attempt.walCheckpointP95BytesPerRow,
              nullptr,
              &exhausted,
              &retainedBarrier,
              remainingMs))
        {
          continue;
        }
        if (exhausted)
        {
          result.errorMessage.clear();
          result.baselineCoverageComplete = false;
          result.terminationReason = dedup::ScanTerminationReason::PartialCoverageBlocked;
          result.waitReason = dedup::ScanWaitReason::ExternalDatabaseReaderRetry;
          result.waitDetail = QStringLiteral(
            "An external database reader prevented saving after the ten-second retry window. "
            "Previous committed progress is safe; close the reader and retry the scan.");
          if (scanControl != nullptr)
          {
            scanControl->markPartialCoverageBlocked();
          }
        }
        return std::nullopt;
      }
    };
    auto committedAttempt = submitWithReaderRetry();
    if (!committedAttempt.has_value())
    {
      abortPreparedRollingSlot();
      return false;
    }
    ProgressiveCommitResult committed = std::move(*committedAttempt);
    const auto emitRollingCommitTiming = [&](const ProgressiveCommitResult& value) {
      // Admission/WAL failures occur before SQLite transaction() and are
      // already represented by the ordinary progressive-commit diagnostics.
      // Keep this event a timing record for an actual begun transaction;
      // failed transactions after that boundary remain explicit via success.
      if (!rollingSlotBoundary || !value.transactionStarted)
      {
        return;
      }
      RollingCommitTimingTelemetry telemetry;
      telemetry.operationId = request.context.operationId;
      telemetry.runId = timingRunId;
      telemetry.headSlot = timingHeadSlot;
      telemetry.transactionAttempt = value.transactionAttempt;
      telemetry.preparedSlot = timingPreparedSlot;
      telemetry.transactionStartUtcMs = value.transactionStartUtcMs;
      telemetry.transactionEndUtcMs = value.transactionEndUtcMs;
      telemetry.transactionNs = qMax<qint64>(0, value.transactionNs);
      telemetry.preparedIdleNs = qBound<qint64>(0, value.preparedIdleNs, telemetry.transactionNs);
      // The gate is stopped just after the transaction clock is sampled.
      // Conservatively remove any cross-clock/lock tail from native work,
      // never inflate overlap or report more measured work than the commit.
      telemetry.preparedOverlapNs = qBound<qint64>(
        0,
        value.preparedOverlapNs,
        telemetry.transactionNs - telemetry.preparedIdleNs);
      telemetry.preparedFeederEmptyIdleNs = qBound<qint64>(
        0,
        value.preparedFeederEmptyIdleNs,
        telemetry.preparedIdleNs);
      telemetry.preparedSchedulerQueuedIdleNs = qBound<qint64>(
        0,
        value.preparedSchedulerQueuedIdleNs,
        telemetry.preparedIdleNs - telemetry.preparedFeederEmptyIdleNs);
      telemetry.preparedSchedulerBlockedIdleNs = qBound<qint64>(
        0,
        value.preparedSchedulerBlockedIdleNs,
        telemetry.preparedSchedulerQueuedIdleNs);
      telemetry.preparedUnknownIdleNs = qBound<qint64>(
        0,
        value.preparedUnknownIdleNs,
        telemetry.preparedIdleNs - telemetry.preparedFeederEmptyIdleNs
          - telemetry.preparedSchedulerQueuedIdleNs);
      qint64 remainingFeederEmptyNs = telemetry.preparedFeederEmptyIdleNs;
      for (std::size_t index = 0; index < kRollingPreparedFeederPhaseCount; ++index)
      {
        const qint64 phaseNs = qBound<qint64>(
          0, value.preparedFeederPhaseIdleNs.at(index), remainingFeederEmptyNs);
        telemetry.preparedFeederPhaseIdleNs[index] = phaseNs;
        remainingFeederEmptyNs -= phaseNs;
      }
      // Duration conversion can truncate each independently accumulated
      // phase by a fraction of the steady-clock tick.  Keep the serialized
      // diagnostic a true partition even in that case; the remainder is
      // unattributed work and therefore belongs to the conservative
      // `other` bucket rather than disappearing from the total.
      if (remainingFeederEmptyNs > 0)
      {
        const std::size_t otherIndex = static_cast<std::size_t>(
          RollingPreparedFeederPhase::Other);
        const qint64 currentOther = telemetry.preparedFeederPhaseIdleNs.at(otherIndex);
        telemetry.preparedFeederPhaseIdleNs[otherIndex] =
          remainingFeederEmptyNs > std::numeric_limits<qint64>::max() - currentOther
            ? std::numeric_limits<qint64>::max()
            : currentOther + remainingFeederEmptyNs;
      }
      telemetry.preparedIdleTransitions = qMax<qint64>(0, value.preparedIdleTransitions);
      telemetry.preparedReadyAtStart = value.preparedReadyAtStart;
      telemetry.preparedActiveAtStart = value.preparedActiveAtStart;
      telemetry.preparedFinishedBeforeCommitEnd = value.preparedFinishedBeforeCommitEnd;
      telemetry.preparedLeaseCount = qMax<qint64>(0, value.preparedLeaseCount);
      telemetry.preparedLeaseCountKnown = value.preparedLeaseCountKnown;
      telemetry.preparedWorkStartedBegin = qMax<qint64>(0, value.preparedWorkStartedBegin);
      telemetry.preparedWorkStartedEnd = qMax<qint64>(0, value.preparedWorkStartedEnd);
      telemetry.preparedWorkFinishedBegin = qMax<qint64>(0, value.preparedWorkFinishedBegin);
      telemetry.preparedWorkFinishedEnd = qMax<qint64>(0, value.preparedWorkFinishedEnd);
      telemetry.preparedActiveWorkersBegin = qMax<qint64>(0, value.preparedActiveWorkersBegin);
      telemetry.preparedActiveWorkersEnd = qMax<qint64>(0, value.preparedActiveWorkersEnd);
      telemetry.preparedNativeStartedBegin = qMax<qint64>(0, value.preparedNativeStartedBegin);
      telemetry.preparedNativeStartedEnd = qMax<qint64>(0, value.preparedNativeStartedEnd);
      telemetry.preparedNativeRetiredBegin = qMax<qint64>(0, value.preparedNativeRetiredBegin);
      telemetry.preparedNativeRetiredEnd = qMax<qint64>(0, value.preparedNativeRetiredEnd);
      telemetry.preparedNativeStartFirstElapsedNs =
        qMax<qint64>(0, value.preparedNativeStartFirstElapsedNs);
      telemetry.preparedNativeStartLastElapsedNs =
        qMax<qint64>(0, value.preparedNativeStartLastElapsedNs);
      telemetry.preparedNativeRetireFirstElapsedNs =
        qMax<qint64>(0, value.preparedNativeRetireFirstElapsedNs);
      telemetry.preparedNativeRetireLastElapsedNs =
        qMax<qint64>(0, value.preparedNativeRetireLastElapsedNs);
      telemetry.preparedNativeCohortKnown = value.preparedNativeCohortKnown;
      telemetry.preparedCohortExhaustionWitness =
        value.preparedCohortExhaustionWitness ? QStringLiteral("sealed_native_cohort")
                                              : QStringLiteral("none");
      telemetry.success = value.transactionSucceeded;

      if (request.observeRollingCommitTimingForTesting)
      {
        request.observeRollingCommitTimingForTesting(telemetry);
      }

      QJsonObject payload;
      payload.insert(QStringLiteral("event"), QStringLiteral("rolling_commit_timing"));
      payload.insert(QStringLiteral("operation_id"), telemetry.operationId);
      payload.insert(QStringLiteral("run_id"), telemetry.runId);
      payload.insert(QStringLiteral("head_slot"), telemetry.headSlot);
      payload.insert(QStringLiteral("transaction_attempt"), telemetry.transactionAttempt);
      payload.insert(QStringLiteral("prepared_slot"), telemetry.preparedSlot);
      payload.insert(
        QStringLiteral("transaction_start_utc_ms"), telemetry.transactionStartUtcMs);
      payload.insert(QStringLiteral("transaction_end_utc_ms"), telemetry.transactionEndUtcMs);
      payload.insert(QStringLiteral("transaction_ns"), telemetry.transactionNs);
      payload.insert(QStringLiteral("prepared_overlap_ns"), telemetry.preparedOverlapNs);
      payload.insert(QStringLiteral("prepared_idle_ns"), telemetry.preparedIdleNs);
      payload.insert(
        QStringLiteral("prepared_feeder_empty_idle_ns"),
        telemetry.preparedFeederEmptyIdleNs);
      payload.insert(
        QStringLiteral("prepared_scheduler_queued_idle_ns"),
        telemetry.preparedSchedulerQueuedIdleNs);
      payload.insert(
        QStringLiteral("prepared_scheduler_blocked_idle_ns"),
        telemetry.preparedSchedulerBlockedIdleNs);
      payload.insert(QStringLiteral("prepared_unknown_idle_ns"), telemetry.preparedUnknownIdleNs);
      QJsonObject feederPhasePayload;
      feederPhasePayload.insert(
        QStringLiteral("hydrate_schedule_read"),
        telemetry.preparedFeederPhaseIdleNs.at(
          static_cast<std::size_t>(RollingPreparedFeederPhase::HydrateScheduleRead)));
      feederPhasePayload.insert(
        QStringLiteral("admit"),
        telemetry.preparedFeederPhaseIdleNs.at(
          static_cast<std::size_t>(RollingPreparedFeederPhase::Admit)));
      feederPhasePayload.insert(
        QStringLiteral("retire_result"),
        telemetry.preparedFeederPhaseIdleNs.at(
          static_cast<std::size_t>(RollingPreparedFeederPhase::RetireResult)));
      feederPhasePayload.insert(
        QStringLiteral("stage_writer_wait"),
        telemetry.preparedFeederPhaseIdleNs.at(
          static_cast<std::size_t>(RollingPreparedFeederPhase::StageWriterWait)));
      feederPhasePayload.insert(
        QStringLiteral("discovery_control"),
        telemetry.preparedFeederPhaseIdleNs.at(
          static_cast<std::size_t>(RollingPreparedFeederPhase::DiscoveryControl)));
      feederPhasePayload.insert(
        QStringLiteral("other"),
        telemetry.preparedFeederPhaseIdleNs.at(
          static_cast<std::size_t>(RollingPreparedFeederPhase::Other)));
      payload.insert(QStringLiteral("prepared_feeder_phase_idle_ns"), feederPhasePayload);
      payload.insert(
        QStringLiteral("prepared_idle_transitions"),
        telemetry.preparedIdleTransitions);
      payload.insert(QStringLiteral("prepared_ready_at_start"), telemetry.preparedReadyAtStart);
      payload.insert(QStringLiteral("prepared_active_at_start"), telemetry.preparedActiveAtStart);
      payload.insert(
        QStringLiteral("prepared_finished_before_commit_end"),
        telemetry.preparedFinishedBeforeCommitEnd);
      QJsonObject preparedNativeWorkPayload;
      preparedNativeWorkPayload.insert(QStringLiteral("schema_version"), 1);
      preparedNativeWorkPayload.insert(
        QStringLiteral("lease_count"), telemetry.preparedLeaseCount);
      preparedNativeWorkPayload.insert(
        QStringLiteral("lease_count_known"), telemetry.preparedLeaseCountKnown);
      preparedNativeWorkPayload.insert(
        QStringLiteral("work_started_begin"), telemetry.preparedWorkStartedBegin);
      preparedNativeWorkPayload.insert(
        QStringLiteral("work_started_end"), telemetry.preparedWorkStartedEnd);
      preparedNativeWorkPayload.insert(
        QStringLiteral("work_finished_begin"), telemetry.preparedWorkFinishedBegin);
      preparedNativeWorkPayload.insert(
        QStringLiteral("work_finished_end"), telemetry.preparedWorkFinishedEnd);
      preparedNativeWorkPayload.insert(
        QStringLiteral("active_workers_begin"), telemetry.preparedActiveWorkersBegin);
      preparedNativeWorkPayload.insert(
        QStringLiteral("active_workers_end"), telemetry.preparedActiveWorkersEnd);
      preparedNativeWorkPayload.insert(
        QStringLiteral("native_started_begin"), telemetry.preparedNativeStartedBegin);
      preparedNativeWorkPayload.insert(
        QStringLiteral("native_started_end"), telemetry.preparedNativeStartedEnd);
      preparedNativeWorkPayload.insert(
        QStringLiteral("native_retired_begin"), telemetry.preparedNativeRetiredBegin);
      preparedNativeWorkPayload.insert(
        QStringLiteral("native_retired_end"), telemetry.preparedNativeRetiredEnd);
      preparedNativeWorkPayload.insert(
        QStringLiteral("native_start_first_elapsed_ns"),
        telemetry.preparedNativeStartFirstElapsedNs);
      preparedNativeWorkPayload.insert(
        QStringLiteral("native_start_last_elapsed_ns"),
        telemetry.preparedNativeStartLastElapsedNs);
      preparedNativeWorkPayload.insert(
        QStringLiteral("native_retire_first_elapsed_ns"),
        telemetry.preparedNativeRetireFirstElapsedNs);
      preparedNativeWorkPayload.insert(
        QStringLiteral("native_retire_last_elapsed_ns"),
        telemetry.preparedNativeRetireLastElapsedNs);
      preparedNativeWorkPayload.insert(
        QStringLiteral("native_cohort_known"), telemetry.preparedNativeCohortKnown);
      preparedNativeWorkPayload.insert(
        QStringLiteral("cohort_exhaustion_witness"),
        telemetry.preparedCohortExhaustionWitness);
      payload.insert(QStringLiteral("prepared_native_work"), preparedNativeWorkPayload);
      payload.insert(QStringLiteral("success"), telemetry.success);
      // ScanCoordinator installs the operation scope on the scan thread;
      // keep an explicit scope here as well so direct worker callers and
      // future writer-thread moves retain the same binding.
      const dedup::diagnostics::OperationScope operation(telemetry.operationId);
      qCInfo(dedup::diagnostics::scan).noquote()
        << QString::fromUtf8(QJsonDocument(payload).toJson(QJsonDocument::Compact));
    };
    emitRollingCommitTiming(committed);
    if (committed.errorMessage.contains(
          QStringLiteral("pending-file counter is inconsistent"), Qt::CaseInsensitive))
    {
      emitProgress(
        QStringLiteral("Repairing durable directory counters before saving verified progress..."),
        result.processed,
        result.total);
      while (true)
      {
        const auto repairResponse =
          writeCoordinator
            ->submitCancellable(
              [sessionId = durableSession.sessionId, successfulFilePruner = this->successfulFilePruner](QSqlDatabase& writeDatabase) {
                QString error;
                auto repaired = dedup::DurableScanState::repairDirectoryCompletionState(
                  writeDatabase,
                  sessionId,
                  dedup::kDirectoryCompletionBatchSize,
                  &error);
                if (repaired)
                  successfulFilePruner->completed(sessionId, repaired->completedDirectoryIds);
                return std::pair{std::move(repaired), error};
              },
              std::stop_token{},
              DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
            .get();
        if (!repairResponse.first)
        {
          abortPreparedRollingSlot();
          result.errorMessage = repairResponse.second.isEmpty()
                                  ? QStringLiteral("The bounded directory-counter repair failed.")
                                  : repairResponse.second;
          return false;
        }
        cachedDurableProgress.reset();
        if (operationResources != nullptr)
        {
          operationResources->durableProgressCache.reset();
          operationResources->durableProgressSessionId = 0;
        }
        if (!repairResponse.first->moreRemaining)
        {
          break;
        }
      }
      committedAttempt = submitWithReaderRetry();
      if (!committedAttempt.has_value())
      {
        abortPreparedRollingSlot();
        return false;
      }
      committed = std::move(*committedAttempt);
      emitRollingCommitTiming(committed);
    }
    if (
      !committed.errorMessage.isEmpty()
      || (createNextRunInHeadTransaction && committed.nextRunId <= 0))
    {
      abortPreparedRollingSlot();
      result.errorMessage =
        committed.errorMessage.isEmpty()
          ? QStringLiteral("The next progressive scan batch could not be created.")
          : committed.errorMessage;
      return false;
    }
    if (rollingSlotBoundary)
    {
      if (operationResources != nullptr)
      {
        const qint64 measuredRows =
          request.rollingAdaptiveTreatPhysicalLeaseAsFullSlotForTesting
              && operationResources->rollingReservedTargetCandidates > 0
            ? operationResources->rollingReservedTargetCandidates
            : committed.committedRows;
        const bool representative = ScanWorker::isRepresentativeRollingWalSample(
          committed.committedRows,
          measuredRows,
          request.rollingAdaptiveTreatPhysicalLeaseAsFullSlotForTesting);
        operationResources->rollingLastCommittedWalSampleRepresentative = false;
        operationResources->rollingLastCommittedWalBytesPerRow = 0;
        if (representative && committed.walBytesAfter > committed.walBytesBefore)
        {
          const qint64 walDelta = committed.walBytesAfter - committed.walBytesBefore;
          const qint64 bytesPerRow = qMax<qint64>(
            1,
            (walDelta + measuredRows - 1) / measuredRows);
          operationResources->rollingLastCommittedWalSampleRepresentative = true;
          operationResources->rollingLastCommittedWalBytesPerRow = bytesPerRow;
          operationResources->rollingWalBytesPerRowSamples.push_back(bytesPerRow);
          if (operationResources->rollingWalBytesPerRowSamples.size() > 32)
          {
            operationResources->rollingWalBytesPerRowSamples.removeFirst();
          }
          operationResources->rollingWalSampleCount =
            operationResources->rollingWalBytesPerRowSamples.size();
          QVector<qint64> sortedSamples = operationResources->rollingWalBytesPerRowSamples;
          std::ranges::sort(sortedSamples);
          const qsizetype p95Index = qBound<qsizetype>(
            qsizetype{0},
            (sortedSamples.size() * 95 + 99) / 100 - 1,
            sortedSamples.size() - 1);
          operationResources->rollingObservedP95WalBytesPerRow =
            sortedSamples.at(p95Index);
        }
      }
      if (committed.walBytesAfter >= dedup::kMaximumWalBytesBeforePassiveCheckpoint)
      {
        abortPreparedRollingSlot();
        result.errorMessage = QStringLiteral(
          "The database WAL reached %1 bytes after saving verified progress, above the %2-byte hard "
          "ceiling. The committed Head slot was preserved; scanning stopped before "
          "admitting more work.")
                                .arg(committed.walBytesAfter)
                                .arg(dedup::kMaximumWalBytesBeforePassiveCheckpoint);
        return false;
      }
    }
    else if (journalPageBoundary
             && committed.walBytesAfter >= dedup::kMaximumWalBytesBeforePassiveCheckpoint)
    {
      result.errorMessage = QStringLiteral(
        "The journal page reached %1 bytes of WAL after commit, at or above the %2-byte hard "
        "ceiling. Changes are durable; scanning stopped before applying another page.")
                              .arg(committed.walBytesAfter)
                              .arg(dedup::kMaximumWalBytesBeforePassiveCheckpoint);
      return false;
    }
    // Capture the immutable reservation before the successor branch below
    // updates OperationResources for the *next* slot.
    const qint64 evaluatedHeadReservedCandidates =
      operationResources != nullptr
        ? operationResources->rollingReservedTargetCandidates
        : qint64{0};
    if (createNextRunInHeadTransaction)
    {
      if (operationResources != nullptr && rollingSlotBoundary)
      {
        operationResources->preparedRunId = committed.nextRunId;
        operationResources->rollingPreparedSlotSequence =
          operationResources->rollingCoordinator
            ? operationResources->rollingCoordinator->reserveSequence()
            : operationResources->rollingHeadSlotSequence + 1;
        operationResources->rollingPreparedSlotState = QStringLiteral("reserved");
        operationResources->rollingReservedTargetCandidates =
          ScanWorker::boundedRollingSlotTarget(
            operationResources->rollingSlotResourceAdmissionAllowed
              ? operationResources->rollingAdaptiveTargetCandidates
              : qint64{2'048},
            0);
        if (request.observeRollingSlotForTesting)
        {
          request.observeRollingSlotForTesting(
            operationResources->rollingPreparedSlotSequence, QStringLiteral("reserved"));
        }
        if (request.observeRollingSlotTargetForTesting)
        {
          request.observeRollingSlotTargetForTesting(
            operationResources->rollingPreparedSlotSequence,
            operationResources->rollingReservedTargetCandidates);
        }
      }
      else
      {
        runId = committed.nextRunId;
      }
    }
    // Publish the durable-result edge before any continuation progress is
    // emitted.  Previously the rolling boundary emitted "continuing" while
    // this flag still described the pre-commit state, then updated it only
    // after waiting for Prepared.  AppController could therefore miss the
    // only live notification for a committed prefix and refresh results only
    // at terminal completion.
    if (committed.committedRows > 0)
    {
      result.committedResultsAvailable = true;
      if (result.committedResultsGeneration < std::numeric_limits<quint64>::max())
      {
        ++result.committedResultsGeneration;
      }
      result.committedFileResults =
        committed.committedRows
            > std::numeric_limits<qint64>::max() - result.committedFileResults
          ? std::numeric_limits<qint64>::max()
          : result.committedFileResults + committed.committedRows;
    }
    if (rollingSlotBoundary && operationResources != nullptr)
    {
      qCInfo(dedup::diagnostics::scan).noquote()
        << QStringLiteral("Rolling slot %1 committed %2 rows from run %3 (accepted=%4 rejected=%5).")
             .arg(operationResources->rollingHeadSlotSequence)
             .arg(committed.committedRows)
             .arg(runId)
             .arg(acceptedIds.size())
             .arg(rejectedIds.size());
      operationResources->rollingCommitDurationMs = qMax<qint64>(
        0,
        committed.transactionNs / 1'000'000);
      operationResources->rollingCommitOverlapMs = 0;
      if (reserveRollingSuccessor && operationResources->rollingPreparedResources
          && operationResources->rollingPreparedResources->rollingCommitGate)
      {
        const auto gate = operationResources->rollingPreparedResources->rollingCommitGate;
        operationResources->rollingCommitOverlapMs = qBound<qint64>(
          0,
          gate->preparedWorkOverlap(),
          operationResources->rollingCommitDurationMs);
      }
      operationResources->rollingCommitMetricsValid = true;
      operationResources->rollingLastCompletedHeadSlotSequence =
        operationResources->rollingHeadSlotSequence;
      applyRollingAdaptiveTarget(
        operationResources->rollingCommitDurationMs,
        operationResources->rollingSlotStartedMs,
        static_cast<qint64>(acceptedIds.size())
          + static_cast<qint64>(rejectedIds.size()),
        result.validatedCandidates,
        result.reusedHashes,
        operationResources,
        evaluatedHeadReservedCandidates,
        operationResources->rollingQueueReadyKnown
          ? operationResources->rollingQueueReadyCandidates
          : 0);
      // The Prepared successor may already be validating while this Head
      // commits.  Publish the completed policy only after the Head result
      // has been evaluated, and before the successor's admission gate is
      // released below.  The snapshot is one-shot and immutable; the
      // Prepared worker consumes it at its own commit boundary, so no
      // active child resource is retargeted in place.
      if (reserveRollingSuccessor
          && operationResources->rollingPreparedResources
          && operationResources->rollingPreparedResources->rollingCommitGate)
      {
        operationResources->rollingPreparedResources->rollingCommitGate
          ->publishAdaptivePolicy(
            operationResources->rollingAdaptivePolicy,
            operationResources->rollingAdaptiveTargetCandidates,
            operationResources->rollingHeadSlotSequence,
            operationResources->rollingMetadataThroughputReference,
            operationResources->rollingObservedP95WalBytesPerRow,
            operationResources->rollingObservedP95CandidateBytes,
            operationResources->rollingWalSampleCount,
            operationResources->rollingConsecutiveWriterBacklogSamples,
            operationResources->rollingWalBytesPerRowSamples,
            operationResources->rollingCandidateBytesSamples);
      }
      operationResources->rollingHeadSlotState = QStringLiteral("committed");
      if (!createNextRunInHeadTransaction)
      {
        operationResources->rollingReservedTargetCandidates = 0;
        if (!reserveRollingSuccessor)
        {
          operationResources->rollingPreparedReservedCandidates = 0;
        }
      }
      operationResources->rollingSealedCandidates = 0;
      operationResources->rollingValidatedUncommitted = 0;
      if (request.observeRollingSlotForTesting)
      {
        request.observeRollingSlotForTesting(
          operationResources->rollingHeadSlotSequence, QStringLiteral("committed"));
      }
      if (committed.committedRows > 0 && operationResources->rollingCoordinator)
      {
        std::lock_guard lock(operationResources->rollingCoordinator->mutex);
        operationResources->rollingCoordinator->committedHeadState =
          operationResources->rollingHeadSlotState;
        operationResources->rollingCoordinator->committedResultsAvailable = true;
        if (operationResources->rollingCoordinator->committedResultsGeneration
            < std::numeric_limits<quint64>::max())
        {
          ++operationResources->rollingCoordinator->committedResultsGeneration;
        }
      }
      if (reserveRollingSuccessor)
      {
        emitProgress(
          QStringLiteral("Validated batch committed. Continuing durable scan..."),
          result.processed,
          result.total);
      }
    }
    if (reserveRollingSuccessor && operationResources != nullptr
        && operationResources->rollingPreparedResources
        && operationResources->rollingPreparedResources->rollingCommitGate)
    {
      const auto gate = operationResources->rollingPreparedResources->rollingCommitGate;
      {
        std::lock_guard lock(gate->mutex);
        gate->headCommitFinished = true;
        gate->condition.notify_all();
      }
      if (request.afterRollingSlotCommitForTesting)
      {
        request.afterRollingSlotCommitForTesting(
          operationResources->rollingHeadSlotSequence);
      }
      const std::function<void()> requestPreparedAbort =
        [gate]() { gate->requestPreparedAbort(); };
      if (request.forcePreparedLocalReturnAfterHeadCommitForTesting
          && request.forcePreparedLocalReturnAfterHeadCommitForTesting(
            operationResources->rollingHeadSlotSequence, requestPreparedAbort))
      {
        // This is deliberately test-only: production never waits for a
        // Prepared future on Head's commit path.  The bounded wait gives
        // the collector a deterministic completed timeout result while
        // still failing closed if a fixture violates the future contract.
        requestPreparedAbort();
        if (operationResources->rollingPreparedFuture.valid()
            && operationResources->rollingPreparedFuture.wait_for(
                 std::chrono::seconds{10}) != std::future_status::ready)
        {
          result.errorMessage = QStringLiteral(
            "The test Prepared local-return future did not settle within its bounded wait.");
          return false;
        }
      }
      // Do not wait on the normal Prepared result from the Head's commit
      // path.  The child crossed its lease/admission boundary before Head
      // publication and is gated only for the durable commit edge, so
      // returning this prefix and reaping at the next pass boundary
      // preserves FIFO while allowing validation to continue through the
      // event loop.
      const bool preparedReady =
        operationResources->rollingPreparedFuture.valid()
        && operationResources->rollingPreparedFuture.wait_for(std::chrono::milliseconds{0})
             == std::future_status::ready;
      if (!preparedReady)
      {
        preparedSuccessorPending = true;
        durableFrontierDrained = false;
        durableFrontierHandedToContinuation = true;
        result.durableFrontierMorePending = true;
        // Head slot sequences and Prepared run ids are separate counters.
        // Keep their continuation namespaces distinct so a resumed session,
        // where run ids are offset from slot numbers, cannot mistake real
        // committed progress for a repeated frontier token.
        result.durableFrontierContinuationToken =
          QByteArrayLiteral("rolling-head-prepared:")
          + QByteArray::number(operationResources->rollingHeadSlotSequence);
        operationResources->rollingPreparedSlotState = QStringLiteral("validating");
        qCInfo(dedup::diagnostics::scan).noquote()
          << QStringLiteral(
               "Head slot %1 committed while Prepared validation remained active; deferring result reap to the next boundary.")
               .arg(operationResources->rollingHeadSlotSequence);
      }
      else if (!preparedRollingPass)
      {
        const auto preparedResources = operationResources->rollingPreparedResources;
        bool preparedReturning = false;
        try
        {
          operationResources->completedPreparedResult =
            operationResources->rollingPreparedFuture.get();
          operationResources->completedPreparedRunId = operationResources->preparedRunId;
          operationResources->completedPreparedSlotSequence =
            operationResources->rollingPreparedSlotSequence;
          operationResources->completedPreparedReservedCandidates =
            operationResources->rollingPreparedReservedCandidates;
          ScanResult& completed = *operationResources->completedPreparedResult;
          completed.cancelled = completed.cancelled || sharedCancellationRequested();
          // A completed Prepared successor may contain the newest durable
          // Head sample even though its progress packets are deliberately
          // non-authoritative.  Copy it at the reap boundary, before the
          // slot is promoted/reset, using the monotonic operation helper.
          operationResources->mergeCompletedCommitMetrics(*preparedResources);
          operationResources->rollingPreparedFuture = {};
          preparedReturning = completed.cancelled || !completed.errorMessage.isEmpty()
            || completed.terminationReason == dedup::ScanTerminationReason::PreparedSlotTimeout;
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
          operationResources->rollingValidatorIdleMs =
            preparedResources->rollingValidatorIdleMs
                > std::numeric_limits<qint64>::max()
                    - operationResources->rollingValidatorIdleMs
              ? std::numeric_limits<qint64>::max()
              : operationResources->rollingValidatorIdleMs
                  + preparedResources->rollingValidatorIdleMs;
          if (!preparedReturning)
          {
            // The Prepared worker evaluated its own committed slot before
            // returning.  Re-evaluating the same metrics here consumes the
            // adaptive sample twice and can leave the next reserved slot at
            // the predecessor's target.  Adopt the completed immutable
            // result instead; the worker-side gate has already propagated
            // the predecessor policy before it sized its successor.
            operationResources->adoptRollingAdaptivePolicy(*preparedResources);
          }
        }
        catch (const std::exception& error)
        {
          result.errorMessage = QString::fromUtf8(error.what());
          return false;
        }
        if (!preparedReturning)
        {
          operationResources->rollingPreparedResources.reset();
          std::shared_ptr<OperationResources::RollingPreparedHandoff::QueuedSlot>
            queuedPreparedSlot;
          if (operationResources->rollingPreparedHandoff)
          {
            std::lock_guard lock(operationResources->rollingPreparedHandoff->mutex);
            queuedPreparedSlot = std::exchange(
              operationResources->rollingPreparedHandoff->queued, nullptr);
          }
          if (queuedPreparedSlot && queuedPreparedSlot->retired)
          {
            if (operationResources->rollingRetiredPrepared
                && operationResources->rollingRetiredPrepared != queuedPreparedSlot->retired)
            {
              std::lock_guard lock(operationResources->rollingPreparedHandoff->mutex);
              operationResources->rollingPreparedHandoff->queued = queuedPreparedSlot;
              result.errorMessage = QStringLiteral(
                "A previous Prepared rolling slot is still awaiting its return boundary.");
              return false;
            }
            operationResources->rollingRetiredPrepared = queuedPreparedSlot->retired;
            queuedPreparedSlot.reset();
          }
          if (queuedPreparedSlot && queuedPreparedSlot->resources)
          {
            const std::shared_ptr<OperationResources> queuedPreparedResources =
              queuedPreparedSlot->resources;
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
            if (queuedPreparedResources->rollingTelemetryBase
                && operationResources->completedPreparedResult.has_value())
            {
              std::lock_guard lock(queuedPreparedResources->rollingTelemetryBase->mutex);
              queuedPreparedResources->rollingTelemetryBase->value =
                ScanResult{};
            }
            // The outer operation releases this queued successor after it
            // installs the next bounded-take callback.  Do not expose a
            // child packet through the previous take's cumulative wrapper.
            queuedPreparedResources->releaseSuccessorAdmission();
          }
        }
        else
        {
          settleQueuedPrepared();
        }
      }
    }
    currentRunAlreadyFinalized = rollingSlotBoundary || !createNextRunInHeadTransaction;
    durableAcceptedIds.clear();
    durableRejectedIds.clear();
    preparedDeferredReturnIds.clear();
    if (preparedRollingPass)
    {
      // This publication boundary durably settled the exact Prepared
      // prefix; no outer recovery proof should return it a second time.
      preparedLeaseRecoveryIds.clear();
    }
    for (const QByteArray& key : acceptedCacheRequeueKeys)
    {
      cacheValidationRequeueLeasedKeys.remove(key);
    }
    for (const QByteArray& key : rejectedCacheRequeueKeys)
    {
      cacheValidationRequeueLeasedKeys.remove(key);
    }
    cacheValidationRequeueAcceptedKeys.clear();
    cacheValidationRequeueRejectedKeys.clear();
    durableAcceptedIds.reserve(dedup::kDiscoveryFileCommitBatchSize);
    durableRejectedIds.reserve(dedup::kDiscoveryFileCommitBatchSize);
    applyCommittedDurableFileDelta(acceptedIds, rejectedIds, committed.directoryCompletions);
    if (
      reserveRollingSuccessor && operationResources != nullptr
      && operationResources->completedPreparedResult.has_value())
    {
      // The Prepared helper advanced the same durable frontier after this
      // Head snapshot was copied.  Drop both cached views so terminal and
      // continuation decisions observe the authoritative combined state
      // instead of repeatedly redispatching the already-committed tail.
      cachedDurableProgress.reset();
      operationResources->durableProgressCache.reset();
      operationResources->durableProgressSessionId = 0;
    }
    if (rollingSlotBoundary && operationResources != nullptr
        && operationResources->rollingCoordinator)
    {
      std::lock_guard lock(operationResources->rollingCoordinator->mutex);
      operationResources->rollingCoordinator->committedHeadState =
        operationResources->rollingHeadSlotState;
      operationResources->rollingCoordinator->committedResultsAvailable =
        operationResources->rollingCoordinator->committedResultsAvailable
        || result.committedResultsAvailable;
      operationResources->rollingCoordinator->committedResultsGeneration = qMax(
        operationResources->rollingCoordinator->committedResultsGeneration,
        result.committedResultsGeneration);
    }
    if (announceCommittedResults)
    {
      rowsSinceProgressiveCommit = 0;
      progressiveCommitTimer.restart();
      // The durable generation is the refresh signal. Loading duplicate
      // groups here would run the large query on the scan thread and stop
      // candidate dispatch for tens of seconds on a multi-million-row
      // index. AppController coalesces and reloads committed generations on
      // its independent query path.
      emitProgress(
        QStringLiteral("Committed verified scan progress."),
        result.processed,
        result.total);
    }
    // An already-finished Prepared result was reaped above without setting
    // preparedSuccessorPending. It still needs the same foreground producer
    // opportunity as a successor that finishes after the ready probe. Head's
    // transaction and local publication bookkeeping are complete here; the
    // bounded producer must never be run while that transaction is held.
    if (reserveRollingSuccessor && operationResources != nullptr
        && operationResources->completedPreparedResult.has_value()
        && !completedPreparedDiscoveryServiced
        && servicePreparedDiscoveryWhileWaiting)
    {
      completedPreparedDiscoveryServiced = true;
      if (!servicePreparedDiscoveryWhileWaiting())
      {
        return false;
      }
    }
    return true;
  }
  catch (const DbWriteCoordinator::Cancelled&)
  {
    abortPreparedRollingSlot();
    result.cancelled = true;
    return false;
  }
  catch (const std::exception& error)
  {
    abortPreparedRollingSlot();
    result.errorMessage = QString::fromUtf8(error.what());
    return false;
  }
}

QVector<qint64> PipelineSlotRunner::ownedLeasesOnVolume(const QByteArray& volumeKey)
{
  const std::vector<dedup::AuthorizedScope>& authorizedScopes =
    authorizationSnapshot->authorizedScopes();
  QSet<qint64> owned;
  for (const qint64 id : std::as_const(durableLeasedJobIds))
  {
    const auto scope = durableJobScopeIndexById.constFind(id);
    if (scope != durableJobScopeIndexById.cend() && *scope >= 0
        && *scope < scanScopes.size()
        && dedup::volumeSerialBytes(authorizedScopes.at(*scope).identity().volumeSerial)
             == volumeKey)
    {
      owned.insert(id);
    }
  }
  for (const qint64 id : runtimeDeferredJobIds.value(volumeKey))
  {
    if (durableLeasedJobIds.contains(id))
    {
      owned.insert(id);
    }
  }
  QVector<qint64> ordered(owned.cbegin(), owned.cend());
  std::ranges::sort(ordered);
  return ordered;
}

void PipelineSlotRunner::settleAsSlowVolumeDeferred()
{
  result.phase = result.kind == dedup::ScanKind::FallbackTraversal
                   ? dedup::ScanPhase::FallbackTraversal
                   : dedup::ScanPhase::BaselineHashing;
  result.waitReason = dedup::ScanWaitReason::SlowVolumeDeferred;
  result.waitDetail = QStringLiteral("A slow volume was deferred; healthy committed work is available.");
  result.baselineCoverageComplete = false;
  // Table-swap publication hooks intentionally keep validated rows in the
  // staging table until the final atomic publication boundary.  They are
  // not yet visible in the canonical cache, so do not report them as
  // committed merely because this bounded take advanced the durable
  // discovery frontier.  Production progressive commits keep
  // the existing visible-results signal.
  if (!journalLeaseIds.isEmpty())
  {
    // An incomplete journal page cannot publish only its healthy prefix:
    // the applied cursor belongs to every event in that page. The exact
    // lease guard discards current staging and returns all page owners.
    // Earlier committed pages remain available, but this page is not one.
    clearAllBufferedStageRecords();
    result.committedResultsAvailable = result.committedFileResults > 0;
  }
  else
  {
    result.committedResultsAvailable = !tableSwapPublicationRequiredForTesting;
  }
  if (const auto deferredProgress = durableProgress(true))
  {
    result.directoriesCompleted = deferredProgress->directoriesCompleted;
    result.directoriesPending = deferredProgress->directoriesPending;
    result.directoriesSnapshotAuthoritative = true;
    applyDetailedDurableProgress(*deferredProgress);
  }
  emitProgress(
    !journalLeaseIds.isEmpty()
      ? QStringLiteral("Slow scope deferred; the uncommitted journal page will be retried.")
      : QStringLiteral("Slow scope deferred; healthy scope results were committed."),
    result.processed,
    result.total);
  durableFrontierHandedToContinuation = false;
}

std::optional<ScanResult> PipelineSlotRunner::admitRollingSlotResources()
{
durableFrontierTakeFileLimit =
  request.rollingPipelinePhysicalLeaseLimitOverrideForTesting > 0
    ? qBound<qint64>(
        1,
        request.rollingPipelinePhysicalLeaseLimitOverrideForTesting,
        dedup::kMaximumPendingDiscoveryFiles)
    : request.durableFrontierTakeFileLimitOverrideForTesting > 0
    ? qBound<qint64>(
        1,
        request.durableFrontierTakeFileLimitOverrideForTesting,
        dedup::kMaximumPendingDiscoveryFiles)
    : request.rollingPipelineSlotLimitOverrideForTesting > 0
        ? qBound<qint64>(
            1,
            request.rollingPipelineSlotLimitOverrideForTesting,
            dedup::kMaximumPendingDiscoveryFiles)
    : qBound<qint64>(
        2'048,
        operationResources != nullptr
          ? qMax<qint64>(
              2'048,
              operationResources->rollingReservedTargetCandidates > 0
                ? operationResources->rollingReservedTargetCandidates
                : operationResources->rollingAdaptiveTargetCandidates)
          : qint64{4'096},
        qMin<qint64>(8'192, dedup::kMaximumPendingDiscoveryFiles));
rollingResourceAdmissionRequired =
  !journalDeltaMode && operationResources != nullptr && !preparedRollingPass;
if (request.observeRollingSlotResourceAdmissionForTesting
    && operationResources != nullptr && !journalDeltaMode)
{
  request.observeRollingSlotResourceAdmissionForTesting(
    operationResources->rollingHeadSlotSequence,
    rollingResourceAdmissionRequired);
}
if (rollingResourceAdmissionRequired)
{
  const qint64 requestedTarget = qMax<qint64>(
    2'048,
    operationResources->rollingReservedTargetCandidates > 0
      ? operationResources->rollingReservedTargetCandidates
      : operationResources->rollingAdaptiveTargetCandidates);
  const qint64 observedWalBytesPerRow =
    operationResources->rollingWalSampleCount >= 3
      ? operationResources->rollingObservedP95WalBytesPerRow
      : qint64{0};
  bool admissionCancelled = false;
  QString fatalAdmissionError;
  // A WAL checkpoint can be blocked by an app-owned progressive result
  // reader. Give the controller a chance to cancel/drain that reader before
  // treating the condition as resource pressure. The retry window is
  // bounded so a foreign SQLite connection cannot hold the scan forever.
  const auto prepareWalWithReaderBarrier =
    [&](const qint64 target,
        const qint64 p95BytesPerRow,
        dedup::RollingSlotResourceAdmission* admitted,
        QString* rejection,
        bool* externalPinExhausted,
        const bool forceInitialReaderBarrier = false) -> bool {
    if (externalPinExhausted != nullptr)
    {
      *externalPinExhausted = false;
    }
    rollingReaderBarrierWaitReason = dedup::ScanWaitReason::None;
    rollingReaderBarrierWaitDetail.clear();
    QElapsedTimer barrierTimer;
    barrierTimer.start();
    int attempt = 0;
    std::optional<RollingReaderBarrierRequest> activeBarrierRequest;
    const auto releaseReaderBarrier = [&]() {
      if (!activeBarrierRequest.has_value() || !request.rollingReaderBarrierReleased)
      {
        activeBarrierRequest.reset();
        rollingReaderBarrierWaitReason = dedup::ScanWaitReason::None;
        rollingReaderBarrierWaitDetail.clear();
        return;
      }
      try
      {
        request.rollingReaderBarrierReleased(*activeBarrierRequest);
      }
      catch (...)
      {
        qCWarning(dedup::diagnostics::scan).noquote()
          << QStringLiteral("Rolling reader barrier release callback failed.");
      }
      activeBarrierRequest.reset();
      rollingReaderBarrierWaitReason = dedup::ScanWaitReason::None;
      rollingReaderBarrierWaitDetail.clear();
    };
    const auto barrierReleaseGuard = qScopeGuard(releaseReaderBarrier);
    bool forceReaderBarrier = forceInitialReaderBarrier;
    while (true)
    {
      dedup::RollingWalPreparationResult preparation;
      if (forceReaderBarrier)
      {
        // Storage-pressure relief performs an unconditional checkpoint,
        // including when ordinary WAL admission would otherwise decide that
        // no checkpoint is needed.  Reuse the same bounded reader-barrier
        // contract in that case instead of turning the relief's PinnedReader
        // result into an immediate partial-coverage stop.
        forceReaderBarrier = false;
        preparation.status = dedup::RollingWalPreparationStatus::PinnedReader;
        preparation.errorMessage = QStringLiteral(
          "The database WAL checkpoint is pinned by an active reader during storage-pressure "
          "relief.");
      }
      else
      {
        try
        {
          preparation =
            writeCoordinator
              ->submitCancellable(
                [databasePath = request.databasePath, target, p95BytesPerRow](
                  QSqlDatabase& writeDatabase) {
                  return dedup::DurableScanState::prepareWalForRollingCommitDetailed(
                    writeDatabase, databasePath, target, p95BytesPerRow);
                },
                scanStopToken,
                DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
              .get();
        }
        catch (const DbWriteCoordinator::Cancelled&)
        {
          admissionCancelled = true;
          if (rejection != nullptr)
          {
            *rejection = QStringLiteral("Rolling WAL admission was cancelled.");
          }
          releaseReaderBarrier();
          return false;
        }
        catch (const std::exception& error)
        {
          fatalAdmissionError = QString::fromUtf8(error.what());
          if (rejection != nullptr)
          {
            *rejection = fatalAdmissionError;
          }
          releaseReaderBarrier();
          return false;
        }
      }

      if (preparation.ready())
      {
        if (admitted != nullptr)
        {
          *admitted = preparation.admission;
        }
        releaseReaderBarrier();
        return true;
      }
      if (preparation.status != dedup::RollingWalPreparationStatus::PinnedReader)
      {
        if (rejection != nullptr)
        {
          *rejection = preparation.errorMessage;
        }
        releaseReaderBarrier();
        return false;
      }

      const qint64 elapsedMs = barrierTimer.elapsed();
      if (elapsedMs >= 10'000)
      {
        if (externalPinExhausted != nullptr)
        {
          *externalPinExhausted = true;
        }
        if (rejection != nullptr)
        {
          *rejection = QStringLiteral(
            "Partial coverage: an external database reader prevented a safe checkpoint "
            "after the ten-second retry window.");
        }
        releaseReaderBarrier();
        return false;
      }

      rollingReaderBarrierWaitReason = dedup::ScanWaitReason::AppDatabaseReaderDrain;
      rollingReaderBarrierWaitDetail =
        QStringLiteral("Waiting for duplicate-results reader to close before saving (attempt %1).")
          .arg(attempt + 1);
      emitProgress(
        QStringLiteral("Waiting for duplicate-results reader to close before saving"),
        result.processed,
        result.total);
      RollingReaderBarrierResult barrier;
      if (request.rollingReaderBarrier)
      {
        try
        {
          barrier = request.rollingReaderBarrier(RollingReaderBarrierRequest{
            .databasePath = request.databasePath,
            .targetCandidates = target,
            .attempt = attempt,
            .elapsedMs = elapsedMs,
          });
        }
        catch (const std::exception& error)
        {
          if (rejection != nullptr)
          {
            *rejection = QString::fromUtf8(error.what());
          }
          releaseReaderBarrier();
          return false;
        }
        catch (...)
        {
          if (rejection != nullptr)
          {
            *rejection = QStringLiteral("Reader barrier callback failed.");
          }
          releaseReaderBarrier();
          return false;
        }
        if (barrier.outcome == RollingReaderBarrierOutcome::Failed)
        {
          if (rejection != nullptr)
          {
            *rejection = barrier.detail.isEmpty()
                           ? preparation.errorMessage
                           : barrier.detail;
          }
          releaseReaderBarrier();
          return false;
        }
        if (barrier.outcome != RollingReaderBarrierOutcome::NotNeeded)
        {
          activeBarrierRequest = RollingReaderBarrierRequest{
            .databasePath = request.databasePath,
            .targetCandidates = target,
            .attempt = attempt,
            .elapsedMs = elapsedMs,
          };
        }
        if (barrier.outcome == RollingReaderBarrierOutcome::ExternalPinned)
        {
          rollingReaderBarrierWaitReason = dedup::ScanWaitReason::ExternalDatabaseReaderRetry;
          rollingReaderBarrierWaitDetail = barrier.detail.isEmpty()
            ? QStringLiteral("Waiting for an external database reader to release the WAL checkpoint (attempt %1).")
                .arg(attempt + 1)
            : QStringLiteral("%1 (attempt %2).")
                .arg(barrier.detail)
                .arg(attempt + 1);
          if (barrier.walFrames > 0 || barrier.walBusyFrames > 0)
          {
            rollingReaderBarrierWaitDetail +=
              QStringLiteral(" WAL frames %1, checkpointed %2, busy %3.")
                .arg(barrier.walFrames)
                .arg(barrier.walCheckpointedFrames)
                .arg(barrier.walBusyFrames);
          }
        }
        else if (barrier.outcome == RollingReaderBarrierOutcome::Drained)
        {
          rollingReaderBarrierWaitReason = dedup::ScanWaitReason::AppDatabaseReaderDrain;
          rollingReaderBarrierWaitDetail =
            QStringLiteral("Application database readers drained; retrying the safe checkpoint (attempt %1).")
              .arg(attempt + 1);
        }
        else
        {
          rollingReaderBarrierWaitReason = dedup::ScanWaitReason::ExternalDatabaseReaderRetry;
          rollingReaderBarrierWaitDetail =
            QStringLiteral("Retrying the WAL checkpoint while a database reader remains pinned (attempt %1).")
              .arg(attempt + 1);
        }
        emitProgress(
          rollingReaderBarrierWaitReason == dedup::ScanWaitReason::AppDatabaseReaderDrain
            ? QStringLiteral("Waiting for duplicate-results reader to close before saving")
            : QStringLiteral("Waiting for external database reader to release the WAL checkpoint"),
          result.processed,
          result.total);
      }
      else
      {
        rollingReaderBarrierWaitReason = dedup::ScanWaitReason::ExternalDatabaseReaderRetry;
        rollingReaderBarrierWaitDetail =
          QStringLiteral("Retrying the WAL checkpoint while a database reader remains pinned (attempt %1).")
            .arg(attempt + 1);
        emitProgress(
          QStringLiteral("Waiting for external database reader to release the WAL checkpoint"),
          result.processed,
          result.total);
      }
      if (scanStopToken.stop_requested()
          || (scanControl != nullptr && scanControl->cancellationRequested()))
      {
        admissionCancelled = true;
        if (rejection != nullptr)
        {
          *rejection = QStringLiteral("Rolling WAL admission was cancelled.");
        }
        releaseReaderBarrier();
        return false;
      }

      ++attempt;
      // Drained readers are normally ready on the next writer turn. A
      // still-pinned/unknown barrier gets a fixed 500 ms retry cadence.
      const qint64 waitMs = barrier.outcome == RollingReaderBarrierOutcome::Drained
                              ? qint64{1}
                              : qMin<qint64>(500, 10'000 - elapsedMs);
      if (waitMs > 0)
      {
        QThread::msleep(static_cast<unsigned long>(waitMs));
      }
    }
  };
  const auto tryAdmitTarget =
    [&](const qint64 target,
        dedup::RollingSlotResourceAdmission* admitted,
        QString* rejection,
        QString* failureReason,
        bool* externalPinExhausted = nullptr) -> bool {
    const dedup::WalFileSizeResult wal =
      dedup::DurableScanState::inspectWalFileSize(request.databasePath);
    if (!wal.known)
    {
      if (rejection != nullptr)
      {
        *rejection = wal.errorMessage;
      }
      if (failureReason != nullptr)
      {
        *failureReason = QStringLiteral("WAL size verification");
      }
      return false;
    }
    dedup::RollingSlotResourceAdmission admission =
      dedup::DurableScanState::evaluateRollingSlotAdmission(
        wal.bytes,
        target,
        observedWalBytesPerRow,
        operationResources->rollingObservedP95CandidateBytes);
    if (request.rollingSlotAdmissionFailureForTesting)
    {
      const QString simulatedFailure =
        request.rollingSlotAdmissionFailureForTesting(target).trimmed();
      if (!simulatedFailure.isEmpty())
      {
        if (rejection != nullptr)
        {
          *rejection = simulatedFailure;
        }
        if (failureReason != nullptr)
        {
          *failureReason = simulatedFailure;
        }
        logRollingSlotAdmissionDiagnostic(
          target,
          operationResources->rollingWalSampleCount,
          observedWalBytesPerRow,
          operationResources->rollingObservedP95CandidateBytes,
          admission,
          QStringLiteral("rejected"),
          QStringLiteral("test-override"));
        return false;
      }
    }
    if (admission.fitsWalAfterCheckpoint && !admission.fitsWalWithoutCheckpoint)
    {
      if (!prepareWalWithReaderBarrier(
            target, observedWalBytesPerRow, &admission, rejection, externalPinExhausted))
      {
        if (failureReason != nullptr)
        {
          *failureReason = externalPinExhausted != nullptr && *externalPinExhausted
                             ? QStringLiteral("external database reader pin")
                             : QStringLiteral("WAL checkpoint or reader-barrier admission");
        }
        logRollingSlotAdmissionDiagnostic(
          target,
          operationResources->rollingWalSampleCount,
          observedWalBytesPerRow,
          operationResources->rollingObservedP95CandidateBytes,
          admission,
          QStringLiteral("rejected"),
          externalPinExhausted != nullptr && *externalPinExhausted
            ? QStringLiteral("external-reader-pin")
            : QStringLiteral("wal-checkpoint"));
        return false;
      }
    }
    if (!admission.fitsMemoryBudget || !admission.fitsWalAfterCheckpoint)
    {
      if (rejection != nullptr)
      {
        *rejection = QStringLiteral(
          "A %1-file rolling slot cannot fit within the WAL or memory budget.")
                       .arg(target);
      }
      if (failureReason != nullptr)
      {
        *failureReason = !admission.fitsMemoryBudget
                           ? QStringLiteral("candidate-memory admission")
                           : QStringLiteral("WAL admission");
      }
      logRollingSlotAdmissionDiagnostic(
        target,
        operationResources->rollingWalSampleCount,
        observedWalBytesPerRow,
        operationResources->rollingObservedP95CandidateBytes,
        admission,
        QStringLiteral("rejected"),
        !admission.fitsMemoryBudget
          ? QStringLiteral("candidate-memory")
          : QStringLiteral("wal"));
      return false;
    }

    QString reserveError;
    if (!dedup::DurableScanState::maintainRollingSlotStorageReserve(
          request.databasePath,
          target,
          observedWalBytesPerRow,
          operationResources->rollingObservedP95CandidateBytes,
          admission.currentWalBytes,
          nullptr,
          &reserveError))
    {
      if (rejection != nullptr)
      {
        *rejection = reserveError;
      }
      if (failureReason != nullptr)
      {
        *failureReason = QStringLiteral("disk-reserve admission");
      }
      logRollingSlotAdmissionDiagnostic(
        target,
        operationResources->rollingWalSampleCount,
        observedWalBytesPerRow,
        operationResources->rollingObservedP95CandidateBytes,
        admission,
        QStringLiteral("rejected"),
        QStringLiteral("disk-reserve"));
      return false;
    }
    if (admitted != nullptr)
    {
      *admitted = admission;
    }
    if (failureReason != nullptr)
    {
      failureReason->clear();
    }
    logRollingSlotAdmissionDiagnostic(
      target,
      operationResources->rollingWalSampleCount,
      observedWalBytesPerRow,
      operationResources->rollingObservedP95CandidateBytes,
      admission,
      QStringLiteral("accepted"),
      QStringLiteral("ready"));
    return true;
  };

  qint64 admittedTarget = requestedTarget;
  dedup::RollingSlotResourceAdmission admission;
  QString admissionError;
  QString admissionFailureReason;
  QString largerTargetFailureReason;
  bool externalPinExhausted = false;
  bool admitted = tryAdmitTarget(
    admittedTarget,
    &admission,
    &admissionError,
    &admissionFailureReason,
    &externalPinExhausted);
  if (!admitted)
  {
    largerTargetFailureReason = admissionFailureReason;
  }
  if (!admitted && !admissionCancelled && fatalAdmissionError.isEmpty()
      && admittedTarget > 4'096)
  {
    admittedTarget = 4'096;
    admissionError.clear();
    admissionFailureReason.clear();
    externalPinExhausted = false;
    admitted = tryAdmitTarget(
      admittedTarget,
      &admission,
      &admissionError,
      &admissionFailureReason,
      &externalPinExhausted);
    if (!admitted && largerTargetFailureReason.isEmpty())
    {
      largerTargetFailureReason = admissionFailureReason;
    }
  }
  if (!admitted && !externalPinExhausted && !admissionCancelled && fatalAdmissionError.isEmpty()
      && admittedTarget > 2'048)
  {
    admittedTarget = 2'048;
    admissionError.clear();
    admissionFailureReason.clear();
    externalPinExhausted = false;
    admitted = tryAdmitTarget(
      admittedTarget,
      &admission,
      &admissionError,
      &admissionFailureReason,
      &externalPinExhausted);
    if (!admitted && largerTargetFailureReason.isEmpty())
    {
      largerTargetFailureReason = admissionFailureReason;
    }
  }
  // The smallest supported slot is the durable pause boundary.  If its
  // failure is specifically the 5 GiB disk reserve, make exactly one safe
  // maintenance attempt before deciding that the reserve remains unsafe:
  // checkpoint the WAL, retire at most one 4,096-row superseded-frontier
  // page, then re-evaluate the same immutable 2,048-row reservation.
  if (!admitted && !externalPinExhausted && !admissionCancelled
      && fatalAdmissionError.isEmpty() && admittedTarget == 2'048
      && admissionFailureReason == QStringLiteral("disk-reserve admission"))
  {
    dedup::RollingStoragePressureReliefResult relief;
    try
    {
      relief =
        writeCoordinator
          ->submitCancellable(
            [databasePath = request.databasePath,
             sessionId = durableSession.sessionId](QSqlDatabase& writeDatabase) {
              return dedup::DurableScanState::relieveRollingSlotStoragePressure(
                writeDatabase,
                databasePath,
                sessionId,
                dedup::kMaximumSupersededSessionGcRows);
            },
            scanStopToken,
            DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
          .get();
    }
    catch (const DbWriteCoordinator::Cancelled&)
    {
      admissionCancelled = true;
      admissionError = QStringLiteral("Bounded storage-pressure cleanup was cancelled.");
    }
    catch (const std::exception& error)
    {
      fatalAdmissionError = QString::fromUtf8(error.what());
    }

    if (!admissionCancelled && fatalAdmissionError.isEmpty())
    {
      if (relief.status == dedup::RollingWalPreparationStatus::PinnedReader)
      {
        // Relief checkpoints unconditionally, so they can encounter a
        // pinned reader even when normal WAL admission did not need a
        // checkpoint and therefore never ran its barrier callback.  Force
        // one pass through that existing bounded callback, then retry the
        // complete relief operation once the callback has drained readers.
        dedup::RollingSlotResourceAdmission barrierAdmission;
        QString barrierError;
        bool barrierPinExhausted = false;
        const bool barrierReady = prepareWalWithReaderBarrier(
          admittedTarget,
          observedWalBytesPerRow,
          &barrierAdmission,
          &barrierError,
          &barrierPinExhausted,
          true);
        if (!admissionCancelled && fatalAdmissionError.isEmpty() && barrierReady)
        {
          try
          {
            relief =
              writeCoordinator
                ->submitCancellable(
                  [databasePath = request.databasePath,
                   sessionId = durableSession.sessionId](QSqlDatabase& writeDatabase) {
                    return dedup::DurableScanState::relieveRollingSlotStoragePressure(
                      writeDatabase,
                      databasePath,
                      sessionId,
                      dedup::kMaximumSupersededSessionGcRows);
                  },
                  scanStopToken,
                  DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
                .get();
          }
          catch (const DbWriteCoordinator::Cancelled&)
          {
            admissionCancelled = true;
            admissionError = QStringLiteral("Bounded storage-pressure cleanup was cancelled.");
          }
          catch (const std::exception& error)
          {
            fatalAdmissionError = QString::fromUtf8(error.what());
          }
        }
        if (admissionCancelled || !fatalAdmissionError.isEmpty())
        {
          // The normal cancellation/fatal handling below owns the terminal
          // result and keeps the already-durable frontier intact.
        }
        else if (barrierReady && relief.status != dedup::RollingWalPreparationStatus::PinnedReader)
        {
          externalPinExhausted = false;
          admissionError.clear();
          admissionFailureReason.clear();
          admitted = tryAdmitTarget(
            admittedTarget,
            &admission,
            &admissionError,
            &admissionFailureReason,
            &externalPinExhausted);
        }
        else
        {
          externalPinExhausted = barrierPinExhausted ||
                                 relief.status == dedup::RollingWalPreparationStatus::PinnedReader;
          admissionError = barrierError.isEmpty() ? relief.errorMessage : barrierError;
          admissionFailureReason = externalPinExhausted
                                     ? QStringLiteral("external database reader pin")
                                     : QStringLiteral("WAL checkpoint or reader-barrier admission");
        }
      }
      else if (!relief.ready())
      {
        // The current run has not leased this slot and all earlier Head
        // commits are durable.  A failed checkpoint/vacuum is therefore a
        // storage-pressure pause, not a reason to discard the resumable
        // frontier or present a generic scan error.
        admissionError = relief.errorMessage.isEmpty()
                           ? QStringLiteral(
                               "Bounded storage-pressure cleanup could not complete safely.")
                           : relief.errorMessage;
        admissionFailureReason = QStringLiteral("bounded storage-pressure cleanup");
      }
      else
      {
        qCInfo(dedup::diagnostics::scan).noquote()
          << QStringLiteral(
               "Bounded storage-pressure cleanup checkpointed the WAL and removed %1 "
               "superseded-frontier rows, reclaiming %2 bytes, before retrying the "
               "2,048-file slot.")
               .arg(relief.sessionGc.rowsRemoved)
               .arg(relief.incrementalVacuumBytesReclaimed);
        admissionError.clear();
        admissionFailureReason.clear();
        externalPinExhausted = false;
        admitted = tryAdmitTarget(
          admittedTarget,
          &admission,
          &admissionError,
          &admissionFailureReason,
          &externalPinExhausted);
      }
    }
  }
  if (admissionCancelled)
  {
    result.cancelled = true;
    return rollbackAndClose(
      admissionError.isEmpty()
        ? QStringLiteral("Rolling resource admission was cancelled.")
        : admissionError);
  }
  if (!fatalAdmissionError.isEmpty())
  {
    return rollbackAndClose(fatalAdmissionError);
  }
  if (!admitted)
  {
    operationResources->rollingLastResourceAdmissionAllowed = false;
    operationResources->rollingSlotResourceAdmissionAllowed = false;
    cleanupStagedRun();
    result.errorMessage.clear();
    result.terminationReason = externalPinExhausted
                                 ? dedup::ScanTerminationReason::PartialCoverageBlocked
                                 : dedup::ScanTerminationReason::PartialCoverage;
    result.baselineCoverageComplete = false;
    result.durableFrontierMorePending = true;
    result.waitDetail = externalPinExhausted
                          ? QStringLiteral(
                              "Partial coverage: an external database reader prevented a "
                              "safe checkpoint.")
                          : admissionError.isEmpty()
                          ? QStringLiteral(
                              "Scanning stopped to protect available memory and database space. "
                              "Free resources, then resume.")
                          : admissionError;
    result.waitReason = externalPinExhausted
                          ? dedup::ScanWaitReason::ExternalDatabaseReaderRetry
                          : dedup::ScanWaitReason::None;
    if (scanControl != nullptr)
    {
      if (externalPinExhausted)
      {
        scanControl->markPartialCoverageBlocked();
      }
      else
      {
        scanControl->markPartialCoverage();
      }
    }
    qCWarning(dedup::diagnostics::scan).noquote()
      << "Scanning stopped with Partial coverage because even a 2,048-file slot "
         "could not be admitted:" << result.waitDetail;
    return result;
  }

  operationResources->rollingLastResourceAdmissionAllowed = true;
  operationResources->rollingSlotResourceAdmissionAllowed = true;
  operationResources->rollingHeadReservedCandidates = admittedTarget;
  operationResources->rollingPredictedWalBytes = admission.predictedWalBytes;
  operationResources->rollingPredictedCandidateMemoryBytes = admission.twoSlotMemoryBytes;
  operationResources->rollingAdaptiveDecisionReason =
    admittedTarget == requestedTarget
      ? QStringLiteral("admission accepted")
      : QStringLiteral("%1; reserved %2")
          .arg(
            largerTargetFailureReason.isEmpty()
              ? QStringLiteral("hard resource admission")
              : largerTargetFailureReason)
          .arg(admittedTarget);
  if (admittedTarget != requestedTarget)
  {
    durableFrontierTakeFileLimit = qMin(durableFrontierTakeFileLimit, admittedTarget);
    operationResources->rollingReservedTargetCandidates = admittedTarget;
    operationResources->rollingAdaptivePolicy.consecutiveHealthy2048Commits = 0;
    operationResources->rollingAdaptivePolicy.consecutiveHealthy4096Commits = 0;
    operationResources->rollingAdaptivePolicy.stable4096ThroughputSampleCount = 0;
    operationResources->rollingAdaptivePolicy.trialBaselineRowsPerSecond = 0.0;
    if (admittedTarget == 2'048)
    {
      // The smaller reservation is immutable for this slot only. Keep the
      // normal floor as the next proposal so a transient hard-pressure
      // boundary cannot make 2,048 sticky across later unreserved slots.
      operationResources->rollingAdaptiveTargetCandidates = 4'096;
      operationResources->rollingAdaptivePolicy.nextSlotCandidates = 4'096;
      operationResources->rollingAdaptivePolicy.adaptiveState =
        RollingAdaptiveState::HardPressure2048;
      operationResources->rollingAdaptivePolicy.emergencyCooldownCommitsRemaining = 0;
      operationResources->rollingAdaptiveDecisionReason +=
        QStringLiteral("; retrying 4096 at next unreserved boundary");
    }
    else
    {
      operationResources->rollingAdaptiveTargetCandidates = 4'096;
      operationResources->rollingAdaptivePolicy.nextSlotCandidates = 4'096;
      operationResources->rollingAdaptivePolicy.adaptiveState =
        RollingAdaptiveState::Normal4096;
      operationResources->rollingAdaptivePolicy.emergencyCooldownCommitsRemaining = 6;
    }
    result.rollingAdaptiveTargetCandidates =
      operationResources->rollingAdaptiveTargetCandidates;
    if (request.observeRollingSlotTargetForTesting)
    {
      request.observeRollingSlotTargetForTesting(
        operationResources->rollingHeadSlotSequence, admittedTarget);
    }
    qCWarning(dedup::diagnostics::scan).noquote()
      << QStringLiteral(
           "Rolling slot %1 reduced from %2 to %3 before leasing because the larger "
           "reservation did not pass WAL, memory, or disk admission.")
           .arg(operationResources->rollingHeadSlotSequence)
           .arg(requestedTarget)
           .arg(admittedTarget);
  }
}
else if (preparedRollingPass && operationResources != nullptr && !journalDeltaMode)
{
  qCInfo(dedup::diagnostics::scan).noquote()
    << QStringLiteral(
         "rolling_prepared_resource_admission_skipped slot=%1 target=%2 "
         "predicted_wal=%3 predicted_memory=%4 reason=inherited_head_decision")
         .arg(operationResources->rollingHeadSlotSequence)
         .arg(operationResources->rollingReservedTargetCandidates)
         .arg(operationResources->rollingPredictedWalBytes)
         .arg(operationResources->rollingPredictedCandidateMemoryBytes);
}
  return std::nullopt;
}

std::optional<ScanResult> PipelineSlotRunner::settlePostReplayCommitsAndDeferrals()
{
  const std::vector<dedup::AuthorizedScope>& authorizedScopes =
    authorizationSnapshot->authorizedScopes();
returnDeferredLeasesAtPreparedPublication =
  preparedRollingPass && preparedStageOwner.has_value() && !journalDeltaMode
  && !tableSwapPublicationRequiredForTesting && !currentRunAlreadyFinalized;
if (
  !runtimeDeferredVolumeKeys.isEmpty() && !journalDeltaMode
  && !tableSwapPublicationRequiredForTesting && !currentRunAlreadyFinalized
  && !returnDeferredLeasesAtPreparedPublication)
{
  // Publish healthy results without admitting a successor before the
  // deferred-volume marker and returned leases below are durable. An
  // asynchronous Prepared handoff here would otherwise skip that boundary.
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
for (const QByteArray& deferredVolumeKey : std::as_const(runtimeDeferredVolumeKeys))
{
  const dedup::WorkScheduler::TelemetrySnapshot telemetry =
    workScheduler->telemetrySnapshot();
  std::uint64_t metadataP95Nanoseconds = 0;
  std::uint64_t metadataThroughput = 0;
  for (int scopeIndex = 0; scopeIndex < scanScopes.size(); ++scopeIndex)
  {
    if (dedup::volumeSerialBytes(authorizedScopes.at(scopeIndex).identity().volumeSerial)
        != deferredVolumeKey)
    {
      continue;
    }
    const qsizetype slot = scanVolumePlan.deviceSlotForScope(scopeIndex);
    const auto device = std::find_if(
      telemetry.devices.cbegin(),
      telemetry.devices.cend(),
      [slot](const dedup::WorkScheduler::DeviceTelemetry& candidate) {
        return candidate.slot == slot;
      });
    if (device != telemetry.devices.cend())
    {
      metadataP95Nanoseconds = device->metadataValidationP95Nanoseconds;
      metadataThroughput = device->metadataValidationThroughputPerSecond;
    }
    break;
  }
  const QVector<qint64> ownedDeferredIds = ownedLeasesOnVolume(deferredVolumeKey);
  try
  {
    const QString deferError =
      writeCoordinator
        ->submitCancellable(
          [sessionId = durableSession.sessionId,
           deferredVolumeKey,
           metadataP95Ms = static_cast<qint64>(metadataP95Nanoseconds / 1'000'000ULL),
           metadataThroughput,
           returnedNow = returnDeferredLeasesAtPreparedPublication
             ? QVector<qint64>{}
             : ownedDeferredIds](QSqlDatabase& writeDatabase) {
            QString error;
            // Persist the deferral before any lease is returned so no slot
            // can lease this volume's files again in between.
            if (!dedup::DurableScanState::deferVolume(
                  writeDatabase,
                  sessionId,
                  deferredVolumeKey,
                  QStringLiteral("Metadata validation remained below 2 files/s with p95 above 5 seconds."),
                  metadataP95Ms,
                  static_cast<double>(metadataThroughput),
                  &error)
                || !dedup::DurableScanState::returnLeasedFileJobs(
                  writeDatabase, sessionId, returnedNow, &error))
            {
              return error;
            }
            return QString{};
          },
          scanStopToken,
          DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
        .get();
    if (!deferError.isEmpty())
    {
      return rollbackAndClose(deferError);
    }
    for (const qint64 jobId : ownedDeferredIds)
    {
      durableLeasedJobIds.remove(jobId);
    }
    if (returnDeferredLeasesAtPreparedPublication)
    {
      preparedDeferredReturnIds += ownedDeferredIds;
    }
  }
  catch (const DbWriteCoordinator::Cancelled&)
  {
    result.cancelled = true;
    beginCancellationMode();
    return commitCancelledRun();
  }
  catch (const std::exception& error)
  {
    return rollbackAndClose(QString::fromUtf8(error.what()));
  }
}
if (!result.cancelled && !cancellationRequested())
{
  for (const qint64 unprocessedJobId : std::as_const(durableLeasedJobIds))
  {
    durableRejectedIds.push_back(unprocessedJobId);
  }
  durableLeasedJobIds.clear();
}
else
{
  result.cancelled = true;
  return commitCancelledRun();
}
// A baseline tail is a progressive batch even when it did not reach the
// 50,000-row/30-second refresh cadence. Publish it and advance its durable
// file/directory frontier in the same transaction. Journal deltas retain
// their tail for the journal-page transaction below, where row publication,
// frontier advancement, and cursor movement share one commit.
if (tableSwapPublicationRequiredForTesting
    && (!flushStageWriteBatch() || !flushDurableFileStates()))
{
  return commitCancelledOrRollback();
}
if (!tableSwapPublicationRequiredForTesting && !journalDeltaMode && !currentRunAlreadyFinalized)
{
  if (!commitProgressiveBatch(
        false,
        operationResources == nullptr
          || (operationResources->rollingSuccessorReservationEnabled.load(
                std::memory_order_acquire)
              && !rollingTerminalFinalizationPass)))
  {
    return commitCancelledOrRollback();
  }
  if (!preparedRollingPass && operationResources != nullptr
      && operationResources->rollingPreparedResources
      && operationResources->rollingPreparedFuture.valid())
  {
    operationResources->rollingPreparedResources->releaseSuccessorAdmission();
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
if (!tableSwapPublicationRequiredForTesting && journalDeltaMode && !flushStageWriteBatch())
{
  return commitCancelledOrRollback();
}
// The successor was reserved and marked partial before Head's commit, but
// remains empty until the Head gate opens;
// a terminal/cancelled operation therefore deletes it synchronously from
// ScanWorker::run rather than leaving an ambiguous empty run for recovery.
if (!tableSwapPublicationRequiredForTesting && !journalDeltaMode && operationResources != nullptr
    && operationResources->rollingSuccessorReservationEnabled.load(
      std::memory_order_acquire)
    && !rollingTerminalFinalizationPass
    && rollingSuccessorReservedForLastCommit)
{
  if (operationResources->preparedRunId <= 0)
  {
    result.errorMessage = QStringLiteral("The rolling scan successor was not reserved.");
    return rollbackAndClose(result.errorMessage);
  }
  operationResources->rollingPreparedSlotState = QStringLiteral("reserved");
  operationResources->rollingPreparedCandidates = 0;
}
if (operationResources != nullptr && operationResources->deferRollingTailCommit)
{
  // Head has just released the ordered commit gate. This helper pass has
  // made only its own bounded prefix durable; do not run a session-wide
  // outstanding-work aggregate here. That query scans discovery state and
  // was the last hidden barrier after Prepared validation, forcing Head to
  // wait for a filesystem-sized probe before it could promote the slot.
  // Foreground continuation owns the single authoritative terminal probe.
  result.durableFrontierMorePending = true;
  result.durableFrontierContinuationToken =
    QByteArrayLiteral("rolling-prepared-run:") + QByteArray::number(runId);
  if (!runtimeDeferredVolumeKeys.isEmpty())
  {
    // The deferral and this slot's healthy prefix are durable. Report the
    // typed outcome so the foreground reaper ends the operation exactly as
    // it does for a Head deferral instead of continuing with slots that
    // can never lease the deferred volume.
    result.waitReason = dedup::ScanWaitReason::SlowVolumeDeferred;
    result.waitDetail =
      QStringLiteral("A slow volume was deferred; healthy committed work is available.");
    result.baselineCoverageComplete = false;
  }
  // Prepared returns before the foreground content_complete stage. Publish
  // its own bounded metrics so cache/feeder work can be correlated with
  // the same successor that contributed the measured commit overlap.
  logScanStage("prepared_complete");
  qCInfo(dedup::diagnostics::scan).noquote()
    << QStringLiteral("Prepared rolling slot %1 returned its durable replay prefix.")
         .arg(operationResources->rollingHeadSlotSequence);
  return result;
}
if (operationResources != nullptr && operationResources->completedPreparedResult.has_value())
{
  ScanResult prepared = std::move(*operationResources->completedPreparedResult);
  operationResources->completedPreparedResult.reset();
  const qint64 completedPreparedSequence =
    std::exchange(operationResources->completedPreparedSlotSequence, qint64{0});
  const qint64 completedPreparedReservedCandidates =
    std::exchange(operationResources->completedPreparedReservedCandidates, qint64{0});
  operationResources->completedPreparedRunId = 0;
  const auto promoteCompletedPrepared = [&]() {
    operationResources->rollingHeadSlotSequence = completedPreparedSequence;
    operationResources->rollingHeadSlotState = QStringLiteral("committed");
    operationResources->rollingHeadReservedCandidates = completedPreparedReservedCandidates;
    // The fast reap may already have installed a different admitted
    // successor. Folding the old result must not erase its run/cursor/lease
    // identity, even if cancellation arrives before the next outer pass.
    if (!operationResources->rollingPreparedFuture.valid())
    {
      operationResources->rollingPreparedReservedCandidates = 0;
      operationResources->rollingReservedTargetCandidates = 0;
      operationResources->preparedRunId = 0;
      operationResources->rollingPreparedSlotSequence = 0;
      operationResources->rollingPreparedSlotState.clear();
    }
  };
  const auto addInt = [](const int left, const int right) {
    return right > std::numeric_limits<int>::max() - left
             ? std::numeric_limits<int>::max()
             : left + right;
  };
  const auto add64 = [](const qint64 left, const qint64 right) {
    return right > std::numeric_limits<qint64>::max() - left
             ? std::numeric_limits<qint64>::max()
             : left + right;
  };
  prepared.processed = addInt(result.processed, prepared.processed);
  prepared.total = addInt(result.total, prepared.total);
  prepared.skippedCloudFiles = addInt(result.skippedCloudFiles, prepared.skippedCloudFiles);
  prepared.skippedUnreadableFiles =
    addInt(result.skippedUnreadableFiles, prepared.skippedUnreadableFiles);
  prepared.skippedDirectories = addInt(result.skippedDirectories, prepared.skippedDirectories);
  prepared.skippedInvalidEntries = addInt(result.skippedInvalidEntries, prepared.skippedInvalidEntries);
  prepared.validatedCandidates = add64(result.validatedCandidates, prepared.validatedCandidates);
  prepared.reusedHashes = add64(result.reusedHashes, prepared.reusedHashes);
  prepared.contentHashedFiles = add64(result.contentHashedFiles, prepared.contentHashedFiles);
  prepared.contentHashedBytes = add64(result.contentHashedBytes, prepared.contentHashedBytes);
  prepared.databaseWaitMs = add64(result.databaseWaitMs, prepared.databaseWaitMs);
  prepared.stageRowsCommitted = add64(result.stageRowsCommitted, prepared.stageRowsCommitted);
  prepared.committedFileResults = add64(result.committedFileResults, prepared.committedFileResults);
  prepared.committedResultsAvailable =
    result.committedResultsAvailable || prepared.committedResultsAvailable;
  prepared.committedResultsGeneration =
    result.committedResultsGeneration + prepared.committedResultsGeneration;
  const bool preparedReturning =
    prepared.cancelled
    || !prepared.errorMessage.isEmpty()
    || prepared.terminationReason == dedup::ScanTerminationReason::PreparedSlotTimeout;
  if (!preparedReturning && endOperationForPreparedSlowVolumeDeferral(prepared))
  {
    promoteCompletedPrepared();
    alternateReturnResult = std::move(prepared);
    return result;
  }
  if (prepared.durableFrontierMorePending || preparedReturning)
  {
    if (preparedReturning)
    {
      // A failed/cancelled helper may still own an unfinished, now-empty
      // reservation.  Keep its ID until `run()` serializes stage cleanup
      // and deletes that reservation.  Successful continuations clear it
      // below before the next foreground slot starts.
      operationResources->rollingPreparedSlotState = QStringLiteral("returning");
    }
    else
    {
      // Prepared was allocated by the operation-wide coordinator and has now
      // published in FIFO order. Promote its sequence before the wrapper
      // dispatches another Head; otherwise the old foreground sequence can
      // be incremented into a duplicate of the just-committed slot.
      promoteCompletedPrepared();
      durableFrontierHandedToContinuation = true;
    }
    alternateReturnResult = std::move(prepared);
    return result;
  }
  promoteCompletedPrepared();
  // No successor frontier was reported by Prepared. Continue on the
  // foreground slot so only one thread owns reconciliation and final
  // coverage publication. A second indexed terminal probe below guards
  // against any future stale/malformed helper result.
  result = std::move(prepared);
  durableFrontierDrained = true;
}

// Verified results above have crossed their atomic frontier boundary. A
// replacement discovered by either rolling slot needs a fresh Head after
// all native/Prepared ownership drains; it is never terminal coverage.
if (!preparedRollingPass && !tableSwapPublicationRequiredForTesting && !journalDeltaMode
    && !result.cancelled && operationResources != nullptr
    && operationResources->cloudRediscoveryRequested->load(std::memory_order_acquire))
{
  result.baselineCoverageComplete = false;
  result.durableFrontierMorePending = true;
  result.durableFrontierContinuationToken = QByteArrayLiteral("cloud-rediscovery:")
    + QByteArray::number(durableSession.sessionId);
  durableFrontierHandedToContinuation = true;
  return result;
}

if (!journalDeltaMode && durableFrontierDrained && !result.cancelled)
{
  try
  {
    const auto outstandingResponse =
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
    if (!outstandingResponse.second.isEmpty() || !outstandingResponse.first.has_value())
    {
      result.errorMessage =
        outstandingResponse.second.isEmpty()
          ? QStringLiteral("The terminal durable frontier could not be verified.")
          : outstandingResponse.second;
      return result;
    }
    durableFrontierDrained = !outstandingResponse.first->any();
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
observePhysicalIdentitySetUsage();
logScanStage("content_complete");

// A directory may fill the bounded active queue and retain a tail in the
// private durable spool.  The pre-validation progress snapshot can still
// look terminal because the active prefix exactly matches this take.  Check
// only after its final atomic commit, when the spool state is authoritative:
// returning a continuation here lets the next take promote that tail rather
// than calling completeSession with durable work still pending.
if (!journalDeltaMode && durableFrontierDrained && !result.cancelled)
{
  try
  {
    const bool privateSpoolRemains =
      writeCoordinator
        ->submitCancellable(
          [sessionId = durableSession.sessionId](QSqlDatabase& writeDatabase) {
            QSqlQuery query(writeDatabase);
            query.prepare(QStringLiteral(
              "SELECT EXISTS(SELECT 1 FROM scan_discovery_file_spool "
              "WHERE session_id = ? LIMIT 1)"));
            query.bindValue(0, sessionId);
            if (!query.exec() || !query.next())
            {
              throw std::runtime_error(
                QStringLiteral("The durable private-spool boundary could not be read: %1")
                  .arg(query.lastError().text())
                  .toStdString());
            }
            return query.value(0).toBool();
          },
          scanStopToken,
          DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
        .get();
    durableFrontierDrained = !privateSpoolRemains;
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

// This is the first point at which the foreground slot has an authoritative
// terminal boundary: the indexed durable frontier and the private replay
// spool have both been checked after the last atomic publication.  Keep the
// observer here instead of deriving terminality from a Prepared prefix;
// Prepared may have exhausted its current lease while discovery or a later
// spool row still remains.  The callback is deliberately before the
// coverage/reconciliation work below, so a late requeue is left for the next
// generation rather than being consumed by this pass.
if (
  !preparedRollingPass && !rollingTerminalFinalizationPass && !journalDeltaMode
  && durableFrontierDrained && !result.cancelled && operationResources != nullptr
  && operationResources->rollingSuccessorReservationEnabled.load(
    std::memory_order_acquire)
  && operationResources->rollingHeadSlotSequence > 0)
{
  if (request.observeRollingSlotForTesting)
  {
    request.observeRollingSlotForTesting(
      operationResources->rollingHeadSlotSequence, QStringLiteral("terminal-finalization"));
  }
  qCInfo(dedup::diagnostics::scan).noquote()
    << QStringLiteral("rolling_terminal_finalize_ready role=foreground sequence=%1")
         .arg(operationResources->rollingHeadSlotSequence);
}

// A terminal directory rejection is durable partial coverage, never a
// successful empty frontier. A later continuation can legitimately drain
// only already-enumerated files and therefore has no per-take directory
// activity; consult the retained durable progress before journal
// finalization so it returns partial results instead of attempting to mark
// a session with rejected directories complete.
if (!journalDeltaMode && durableFrontierDrained)
{
  // File-batch commits update the cached file counters locally.  Directory
  // completion is derived by the same transaction, however, so the cached
  // directory counter may still describe the pre-commit parent state.  At
  // this rare terminal boundary use one authoritative aggregate before
  // deciding that a no-file frontier is partial/cancelled.
  // A continuing take can still own committed-but-unreaped discovery
  // envelopes. Refreshing the cache here would include those rows before
  // their acknowledgements apply the same deltas, inflating the discovered
  // high-water mark. It would also put a session-wide aggregate back on
  // every bounded take's hot path. The indexed drained-frontier proof must
  // therefore gate the query itself, not only its result below.
  const auto terminalProgress = durableProgress(true);
  if (!terminalProgress)
  {
    if (!result.cancelled)
    {
      result.errorMessage = QStringLiteral("Final discovery progress could not be loaded.");
    }
    return result;
  }
  // Completion may also finish ancestor directories in the same writer
  // transaction. Publish the authoritative counts on clean completion,
  // not only when a rejected directory makes coverage partial.
  applyDetailedDurableProgress(*terminalProgress);
  if (terminalProgress->directoriesPending == 0 && terminalProgress->filesPending == 0
      && terminalProgress->directoriesRejected > 0)
  {
    // A rejected terminal directory is a durable coverage outcome, not a
    // user cancellation.  The current run has already committed its
    // candidate rows and there are no remaining file leases here, so keep
    // those results actionable while reporting incomplete coverage.  Do
    // not touch the shared ScanControl: doing so used to make a genuine
    // partial scan look like an unsolicited Cancel and discarded the
    // foreground operation's cancellation provenance.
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
}
if (!runtimeDeferredVolumeKeys.isEmpty())
{
  settleAsSlowVolumeDeferred();
  return result;
}
  return std::nullopt;
}

}  // namespace scan_internal
