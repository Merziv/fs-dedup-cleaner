#include "ScanWorker.h"

#include "DbWriteCoordinator.h"
#include "DurableScanState.h"
#include "ScanStagedMerge.h"

#include <QtSql/QSqlDatabase>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <cstdint>
#include <exception>
#include <limits>
#include <optional>

using namespace scan_internal;

PartialScanPersistenceResult ScanWorker::recoverInterruptedPartialResults(
  const std::shared_ptr<DbWriteCoordinator>& writeCoordinator, const std::stop_token& stopToken)
{
  return recoverInterruptedStageResults(writeCoordinator, stopToken, false);
}

PartialScanPersistenceResult ScanWorker::recoverInterruptedStageResults(
  const std::shared_ptr<DbWriteCoordinator>& writeCoordinator, const std::stop_token& stopToken,
  const bool stageOwnersOnly)
{
  if (!writeCoordinator || !writeCoordinator->ready())
  {
    return PartialScanPersistenceResult{
      0, QStringLiteral("Database writer is unavailable for partial scan recovery.")};
  }

  // Each writer task below is one bounded step (a 256-row marker batch, one
  // owner settlement, the Head promotion, or one merge page) so other writers
  // interleave and a stop between steps is honoured instead of holding the
  // single writer for the whole recovery.
  enum class Phase : std::uint8_t
  {
    JournalMarkers,
    PreparedMarkers,
    PromoteHeads,
    Merge,
    Finished,
  };
  PartialScanPersistenceResult recovery;
  Phase phase = Phase::JournalMarkers;
  Phase next = Phase::Finished;
  try
  {
    while (phase != Phase::Finished)
    {
      // `next` is written on the writer before the future releases this
      // thread; a step that does not set it ends the recovery.
      next = Phase::Finished;
      auto stepFuture = writeCoordinator->submitCancellable(
        [phase, &next, stopToken, stageOwnersOnly](QSqlDatabase& database) {
          PartialScanPersistenceResult recovered;
          // Journal page rows have a separate durable owner. A crash before
          // the atomic page transaction must replay that owner, never publish
          // its stage prefix through normal Head partial recovery. Retain the
          // marker until every bounded discard and exact lease return settles.
          if (phase == Phase::JournalMarkers)
          {
            QSqlQuery nextJournalRun(database);
            if (!nextJournalRun.exec(QStringLiteral(
                  "SELECT scan_run_id FROM scan_journal_stage_run_markers "
                  "ORDER BY scan_run_id LIMIT 1")))
            {
              recovered.errorMessage = nextJournalRun.lastError().text();
              return recovered;
            }
            if (!nextJournalRun.next())
            {
              if (nextJournalRun.lastError().isValid())
              {
                recovered.errorMessage = nextJournalRun.lastError().text();
                return recovered;
              }
              next = Phase::PreparedMarkers;
              return recovered;
            }
            const qint64 journalRunId = nextJournalRun.value(0).toLongLong();
            nextJournalRun.finish();
            const auto marker = dedup::DurableScanState::loadJournalStageRunMarker(
              database, journalRunId, &recovered.errorMessage);
            if (!marker)
            {
              if (recovered.errorMessage.isEmpty())
              {
                recovered.errorMessage = QStringLiteral("Journal stage recovery lost its owner marker.");
              }
              return recovered;
            }
            const StagedRunCleanupBatchState discarded =
              deleteStagedRunBatch(database, journalRunId, 256);
            if (discarded == StagedRunCleanupBatchState::More)
            {
              next = Phase::JournalMarkers;
              return recovered;
            }
            if (discarded == StagedRunCleanupBatchState::Error)
            {
              recovered.errorMessage = QStringLiteral("Interrupted journal stage rows could not be discarded.");
              return recovered;
            }
            std::optional<dedup::JournalCandidateReturnResult> returned;
            do
            {
              returned = dedup::DurableScanState::returnJournalCandidates(
                database, marker->sessionId, marker->generation, marker->leaseRunId,
                marker->leaseToken, {}, &recovered.errorMessage);
            } while (returned && returned->moreLeased && !stopToken.stop_requested());
            if (!returned || stopToken.stop_requested())
            {
              return recovered;
            }
            if (!dedup::DurableScanState::clearJournalStageRunMarker(
                  database, journalRunId, marker->sessionId, marker->generation,
                  marker->leaseRunId, marker->leaseToken, &recovered.errorMessage))
            {
              return recovered;
            }
            next = Phase::JournalMarkers;
            return recovered;
          }
          // Ordinary Prepared rows are not partial Head publication. Their
          // role and exact prefix survive a failed live cancellation drain.
          // Initial operation admission also settles markers left by a
          // failed cancellation in this process. Active continuations and
          // Prepared slots skip admission recovery through stagedRunsResumed.
          if (phase == Phase::PreparedMarkers)
          {
            QSqlQuery nextPreparedRun(database);
            if (!nextPreparedRun.exec(QStringLiteral(
                  "SELECT scan_run_id FROM scan_prepared_stage_run_markers "
                  "ORDER BY scan_run_id LIMIT 1")))
            {
              recovered.errorMessage = nextPreparedRun.lastError().text();
              return recovered;
            }
            if (!nextPreparedRun.next())
            {
              if (nextPreparedRun.lastError().isValid())
              {
                recovered.errorMessage = nextPreparedRun.lastError().text();
                return recovered;
              }
              next = stageOwnersOnly ? Phase::Finished : Phase::PromoteHeads;
              return recovered;
            }
            const qint64 preparedRunId = nextPreparedRun.value(0).toLongLong();
            nextPreparedRun.finish();
            const auto marker = dedup::DurableScanState::loadPreparedStageRunMarker(
              database, preparedRunId, &recovered.errorMessage);
            if (!marker)
            {
              if (recovered.errorMessage.isEmpty())
              {
                recovered.errorMessage = QStringLiteral("Prepared stage recovery lost its owner marker.");
              }
              return recovered;
            }
            const StagedRunCleanupBatchState discarded =
              deleteStagedRunBatch(database, preparedRunId, 256, false);
            if (discarded == StagedRunCleanupBatchState::More)
            {
              next = Phase::PreparedMarkers;
              return recovered;
            }
            if (discarded == StagedRunCleanupBatchState::Error)
            {
              recovered.errorMessage = QStringLiteral("Interrupted Prepared stage rows could not be discarded.");
              return recovered;
            }
            const std::optional<PreparedLeaseRecoverySnapshot> proof =
              PreparedLeaseRecoverySnapshot{marker->sessionId, marker->scanRunId,
                                            marker->leasedFileIds};
            recovered.errorMessage = cleanupPreparedLeaseAndRun(database, preparedRunId, proof);
            if (!recovered.errorMessage.isEmpty())
            {
              return recovered;
            }
            next = Phase::PreparedMarkers;
            return recovered;
          }
          // Unmarked Head rows retain the existing partial-recovery contract.
          // Keep the role exclusion in each query even though the bounded
          // marker drain above normally leaves no outstanding markers.
          if (phase == Phase::PromoteHeads)
          {
            if (!database.transaction())
            {
              recovered.errorMessage = database.lastError().text();
              return recovered;
            }
            QSqlQuery promoteStagedHeads(database);
            if (!promoteStagedHeads.exec(QStringLiteral(
                  "UPDATE scan_runs SET is_partial = 1 "
                  "WHERE finished_ms = 0 AND is_partial = 0 AND NOT EXISTS("
                  "SELECT 1 FROM scan_prepared_stage_run_markers AS prepared "
                  "WHERE prepared.scan_run_id = scan_runs.id) AND EXISTS("
                  "SELECT 1 FROM scan_stage_files "
                  "WHERE scan_stage_files.last_seen_run = scan_runs.id)")))
            {
              recovered.errorMessage = promoteStagedHeads.lastError().text();
              database.rollback();
              return recovered;
            }
            QSqlQuery deleteEmptyHeads(database);
            if (!deleteEmptyHeads.exec(QStringLiteral(
                  "DELETE FROM scan_runs "
                  "WHERE finished_ms = 0 AND is_partial = 0 AND NOT EXISTS("
                  "SELECT 1 FROM scan_prepared_stage_run_markers AS prepared "
                  "WHERE prepared.scan_run_id = scan_runs.id) AND NOT EXISTS("
                  "SELECT 1 FROM scan_stage_files "
                  "WHERE scan_stage_files.last_seen_run = scan_runs.id)")))
            {
              recovered.errorMessage = deleteEmptyHeads.lastError().text();
              database.rollback();
              return recovered;
            }
            if (!database.commit())
            {
              recovered.errorMessage = database.lastError().text();
              database.rollback();
              return recovered;
            }
            next = Phase::Merge;
            return recovered;
          }
          // Stay below SQLite's bound-variable ceiling while avoiding thousands
          // of tiny stage fetch/delete cycles for very large cancelled scans.
          constexpr int kRecoveryBatchSize = 8192;
          if (phase == Phase::Merge)
          {
            QSqlQuery nextRun(database);
            if (
              !nextRun.prepare(QStringLiteral(
                "SELECT id FROM scan_runs "
                "WHERE is_partial = 1 AND finished_ms = 0 AND NOT EXISTS("
                "SELECT 1 FROM scan_prepared_stage_run_markers AS prepared "
                "WHERE prepared.scan_run_id = scan_runs.id) ORDER BY id LIMIT 1"))
              || !nextRun.exec())
            {
              recovered.errorMessage = nextRun.lastError().text();
              return recovered;
            }
            if (!nextRun.next())
            {
              return recovered;
            }
            const qint64 runId = nextRun.value(0).toLongLong();
            nextRun.finish();

            const PartialMergeBatchResult merge =
              mergePartialStagedRunAtomically(database, runId, kRecoveryBatchSize, stopToken);
            if (merge.state == StagedRunCleanupBatchState::Error)
            {
              recovered.errorMessage = merge.errorMessage;
              return recovered;
            }
            recovered.persistedRows = merge.persistedRows;
            next = Phase::Merge;
            return recovered;
          }
          return recovered;
        },
        stopToken,
        DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion);
      const PartialScanPersistenceResult step = stepFuture.get();
      if (
        step.persistedRows > 0
        && recovery.persistedRows > std::numeric_limits<qint64>::max() - step.persistedRows)
      {
        recovery.persistedRows = std::numeric_limits<qint64>::max();
      }
      else
      {
        recovery.persistedRows += step.persistedRows;
      }
      if (!step.errorMessage.isEmpty())
      {
        recovery.errorMessage = step.errorMessage;
        return recovery;
      }
      phase = next;
    }
    return recovery;
  }
  catch (const DbWriteCoordinator::Cancelled&)
  {
    if (phase == Phase::Merge)
    {
      recovery.errorMessage =
        QStringLiteral("Partial scan recovery was interrupted before publication.");
      return recovery;
    }
    recovery.cancelled = true;
    recovery.errorMessage =
      QStringLiteral("Partial scan recovery was cancelled before it started.");
    return recovery;
  }
  catch (const std::exception& error)
  {
    // A writer stopped between two steps rejects the next submit as unavailable.
    recovery.cancelled = writeCoordinator->stopToken().stop_requested();
    recovery.errorMessage = QString::fromUtf8(error.what());
    return recovery;
  }
}
