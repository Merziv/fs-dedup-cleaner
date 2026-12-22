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

  // Each writer task below is one small step (a 256-row marker batch, one owner, the Head
  // promotion, or one merge page). Other writers can run in between, and a stop takes effect
  // between steps.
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
      // The writer sets `next` before the future releases this thread. A step that doesn't set it
      // ends the recovery.
      next = Phase::Finished;
      auto stepFuture = writeCoordinator->submitCancellable(
        [phase, &next, stopToken, stageOwnersOnly](QSqlDatabase& database) {
          PartialScanPersistenceResult recovered;
          // Journal page rows have their own saved owner. After a crash before the page
          // transaction, that owner must be replayed. Never publish its staged rows through the
          // normal partial Head recovery. Keep the marker until every discard and lease return is
          // done.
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
          // Ordinary Prepared rows are not a partial Head publication. Their role and prefix
          // survive if draining a live cancellation fails. The first admission of an operation also
          // clears markers left by a failed cancellation in this process. Active continuations and
          // Prepared slots skip this recovery through stagedRunsResumed.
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
          // Unmarked Head rows go through the normal partial recovery. Keep the role exclusion in
          // each query even though the marker drain above normally leaves none behind.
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
          // Stays below SQLite's bound-variable limit and avoids thousands of tiny stage
          // fetch/delete rounds for very large cancelled scans.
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
