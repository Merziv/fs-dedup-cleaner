#include "ScanSlotRunner.h"

#include "CloudFileWorkerClient.h"
#include "DatabaseManager.h"
#include "Diagnostics.h"
#include "DurableScanState.h"
#include "FileIdentity.h"
#include "FileIdentityQt.h"
#include "IntrinsicPathPolicy.h"
#include "PathUtils.h"
#include "ResourceGovernor.h"
#include "ScanCandidate.h"
#include "ScanDiscoveryProducer.h"
#include "ScanFileHashing.h"
#include "ScanJournalReplay.h"
#include "ScanSpools.h"
#include "ScanStagedMerge.h"
#include "WindowsLocator.h"
#include "WorkScheduler.h"

#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFuture>
#include <QtCore/QHash>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QPromise>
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
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <thread>
#include <utility>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace scan_internal {

using namespace std::chrono_literals;

namespace {

[[nodiscard]] std::uint64_t byteStorageBytes(const QByteArray& value) noexcept
{
  return static_cast<std::uint64_t>(qMax<qsizetype>(0, value.capacity()));
}

[[nodiscard]] std::uint64_t pathStorageBytes(const std::filesystem::path& value) noexcept
{
  return static_cast<std::uint64_t>(value.native().capacity())
         * sizeof(std::filesystem::path::value_type);
}

[[nodiscard]] std::uint64_t hashTaskOwnerDescriptorBytes(
  const std::uint64_t pathBytes,
  const std::uint64_t pathKeyBytes,
  const std::uint64_t volumeKeyBytes,
  const std::uint64_t relativePathBytes,
  const std::uint64_t lifecycleHeaderBytes)
{
  constexpr std::uint64_t kMaximumDescriptorBytes = 4ULL * 1024ULL * 1024ULL;
  constexpr std::uint64_t kIndependentPathOwnerCount = 5;
  std::uint64_t bytes = qMin(kMaximumDescriptorBytes, lifecycleHeaderBytes);
  const auto addBounded = [&](const std::uint64_t additional) {
    bytes =
      std::min(kMaximumDescriptorBytes, bytes + std::min(additional, kMaximumDescriptorBytes));
  };
  addBounded(pathBytes);
  addBounded(pathKeyBytes);
  addBounded(volumeKeyBytes);
  addBounded(
    relativePathBytes > kMaximumDescriptorBytes / kIndependentPathOwnerCount
      ? kMaximumDescriptorBytes
      : relativePathBytes * kIndependentPathOwnerCount);
  return qMax<std::uint64_t>(1, bytes);
}

QString workerExceptionMessage()
{
  return QStringLiteral("An unexpected error stopped a file check.");
}

// WorkScheduler answers an exception with the cancel callback, which would end the scan as
// cancelled. `body` is gone before `onException` runs, so its handle leases are free by then.
template<typename Body, typename OnException>
[[nodiscard]] dedup::WorkScheduler::Task reportWorkerException(Body body, OnException onException)
{
  return [body = std::move(body), onException = std::move(onException)](
           dedup::ResourceGovernor::Permit permit) mutable {
    try
    {
      Body running = std::move(body);
      running(std::move(permit));
    }
    catch (const std::exception& exception)
    {
      onException();
      qCWarning(dedup::diagnostics::scan) << "Scan worker exception:" << exception.what();
    }
    catch (...)
    {
      onException();
    }
  };
}

}  // namespace

[[nodiscard]] std::uint64_t stringStorageBytes(const QString& value) noexcept
{
  return static_cast<std::uint64_t>(qMax<qsizetype>(0, value.capacity())) * sizeof(QChar);
}

[[nodiscard]] std::uint64_t
  discoveredCandidateDescriptorBytes(const DiscoveredCandidate& candidate) noexcept
{
  std::uint64_t bytes = sizeof(DiscoveredCandidate);
  const auto add = [&](const std::uint64_t additional) {
    bytes = additional > std::numeric_limits<std::uint64_t>::max() - bytes
              ? std::numeric_limits<std::uint64_t>::max()
              : bytes + additional;
  };
  add(stringStorageBytes(candidate.path));
  add(byteStorageBytes(candidate.pathKey));
  add(byteStorageBytes(candidate.cacheValidationRequeuePathKey));
  add(pathStorageBytes(candidate.relativePath));
  add(stringStorageBytes(candidate.volumeKey));
  return qMax<std::uint64_t>(1, bytes);
}

[[nodiscard]] std::uint64_t replayCandidateDescriptorBytes(
  const DiscoveredCandidate& candidate, const std::size_t scheduleEntryBytes) noexcept
{
  // Replay briefly holds the numeric row, the hydrated candidate, Qt vectors for the
  // device/sibling-scope reshuffle, one cache-map key and one cached SHA-256 value. This charge
  // covers that scratch memory and ignores the candidate's file size.
  constexpr std::uint64_t kSha256StorageBytes = 32ULL;
  constexpr std::uint64_t kContainerNodeHeadroomBytes = 256;
  std::uint64_t bytes = discoveredCandidateDescriptorBytes(candidate);
  const auto add = [&](const std::uint64_t additional) {
    bytes = additional > std::numeric_limits<std::uint64_t>::max() - bytes
              ? std::numeric_limits<std::uint64_t>::max()
              : bytes + additional;
  };
  add(scheduleEntryBytes);
  add(2ULL * sizeof(DiscoveredCandidate));
  add(sizeof(CachedFileEntry));
  add(byteStorageBytes(candidate.pathKey));
  // Hashes stay 32-byte digests throughout the pipeline. The 64-character hex form exists only in
  // the public group key, so it isn't charged here.
  add(kSha256StorageBytes);
  add(kContainerNodeHeadroomBytes);
  return qMax<std::uint64_t>(1, bytes);
}

std::uint64_t hashTaskDescriptorBytes(const HashTask& task)
{
  constexpr std::uint64_t kLifecycleHeaderBytes =
    5ULL * sizeof(HashTask) + sizeof(HashPromiseCompletion) + sizeof(HashResult)
    + sizeof(ValidatedCandidate) + 1024;
  return hashTaskOwnerDescriptorBytes(
    stringStorageBytes(task.path),
    byteStorageBytes(task.pathKey),
    stringStorageBytes(task.volumeKey),
    pathStorageBytes(task.relativePath),
    kLifecycleHeaderBytes);
}

std::uint64_t futureHashTaskDescriptorBytes(const DiscoveredCandidate& candidate)
{
  constexpr std::uint64_t kLifecycleHeaderBytes =
    5ULL * sizeof(HashTask) + sizeof(HashPromiseCompletion) + sizeof(HashResult)
    + sizeof(ValidatedCandidate) + 1024;
  return hashTaskOwnerDescriptorBytes(
    stringStorageBytes(candidate.path),
    byteStorageBytes(candidate.pathKey),
    stringStorageBytes(candidate.volumeKey),
    pathStorageBytes(candidate.relativePath),
    kLifecycleHeaderBytes);
}

std::uint64_t futureCandidateValidationDescriptorBytes(const DiscoveredCandidate& candidate)
{
  constexpr std::uint64_t kSha256StorageBytes = 32ULL;
  constexpr std::uint64_t kLifecycleHeaderBytes =
    5ULL * sizeof(HashTask) + sizeof(CandidateValidationTask)
    + sizeof(CandidateValidationPromiseCompletion) + sizeof(CandidateValidationResult)
    + sizeof(ValidatedCandidate) + 1024 + kSha256StorageBytes;
  return hashTaskOwnerDescriptorBytes(
    stringStorageBytes(candidate.path),
    byteStorageBytes(candidate.pathKey),
    stringStorageBytes(candidate.volumeKey),
    pathStorageBytes(candidate.relativePath),
    kLifecycleHeaderBytes);
}

std::uint64_t candidateValidationDescriptorBytes(const CandidateValidationTask& task)
{
  const std::uint64_t lifecycleHeaderBytes =
    5ULL * sizeof(HashTask) + sizeof(CandidateValidationTask)
    + sizeof(CandidateValidationPromiseCompletion) + sizeof(CandidateValidationResult)
    + sizeof(ValidatedCandidate) + 1024 + byteStorageBytes(task.cached.hash);
  return hashTaskOwnerDescriptorBytes(
    stringStorageBytes(task.task.path),
    byteStorageBytes(task.task.pathKey),
    stringStorageBytes(task.task.volumeKey),
    pathStorageBytes(task.task.relativePath),
    lifecycleHeaderBytes);
}

[[nodiscard]] qsizetype coherentHashHandleReservation(
  const dedup::ScopeAuthorizationSnapshot& snapshot,
  const qsizetype scopeIndex,
  const std::filesystem::path& relativePath) noexcept
{
  if (scopeIndex < 0 || scopeIndex >= static_cast<qsizetype>(snapshot.authorizedScopes().size()))
  {
    return 0;
  }
  const qsizetype heldRelative = dedup::authorizedPathHandleReservation(relativePath);
  const qsizetype scopeRevalidationHeadroom =
    dedup::maximumScopeRevalidationHandleReservation(snapshot);
  if (heldRelative <= 0 || scopeRevalidationHeadroom <= 0)
  {
    return 0;
  }
  const qsizetype revalidationPeak = qMax(heldRelative, scopeRevalidationHeadroom);
  if (heldRelative > dedup::OperationHandleBudget::MaximumHandles - revalidationPeak)
  {
    return 0;
  }
  return heldRelative + revalidationPeak;
}

std::function<void(const dedup::DirectoryCompletionDrainResult&, const dedup::CandidateMembershipCheckDelta*)> PipelineSlotRunner::makeDurableCompletionPublisher(const QVector<qint64>& accepted, const QVector<qint64>& rejected, const bool includeJournal)
{
    QHash<int, qint64> counts;
    QVector<QByteArray> committedKeys;
    const auto collect = [&](const QVector<qint64>& ids) {
      for (const qint64 id : ids)
      {
        const QByteArray key = uniqueFileKeysById.value(id);
        if (!key.isEmpty())
        {
          committedKeys.push_back(key);
        }
        const auto scope = durableJobScopeIndexById.constFind(id);
        if (scope != durableJobScopeIndexById.cend())
        {
          ++counts[*scope];
        }
      }
    };
    collect(accepted);
    collect(rejected);
    if (includeJournal)
    {
      const auto collectJournal = [&](const QVector<qint64>& ids) {
        for (const qint64 id : ids)
        {
          const QByteArray key = uniqueJournalKeysById.value(id);
          if (!key.isEmpty())
          {
            committedKeys.push_back(key);
          }
        }
      };
      collectJournal(journalAcceptedIds);
      collectJournal(journalRejectedIds);
    }
    return [summary = operationResources ? operationResources->durableBreakdown : nullptr,
            successfulFilePruner = this->successfulFilePruner,
            session = durableSession.sessionId, epoch = request.context.dataEpoch,
            generation = durableSession.generation, uniqueSlot = this->uniqueSlot,
            committedKeys = std::move(committedKeys),
            counts = std::move(counts)](const dedup::DirectoryCompletionDrainResult& directories,
              const dedup::CandidateMembershipCheckDelta* receipt) {
      if (summary)
      {
        // Publish on the writer thread right after COMMIT, before another progress query can see
        // the new rows. If we waited for the future to be delivered, a query could overtake it and
        // the receipt would be counted twice.
        if (receipt)
        {
          summary->applyUniqueCheckedReceipt(
            *receipt, session, epoch, generation, uniqueSlot, committedKeys);
        }
        summary->completeFiles(session, epoch, generation, counts, directories);
      }
      successfulFilePruner->completed(session, directories.completedDirectoryIds);
    };
}

bool PipelineSlotRunner::flushDurableFileStates()
{
  [[maybe_unused]] auto feederPhase = preparedFeederPhaseScope(
    RollingPreparedFeederPhase::StageWriterWait);
  if (durableAcceptedIds.isEmpty() && durableRejectedIds.isEmpty())
  {
    return true;
  }
  const QVector<qint64> accepted = std::exchange(durableAcceptedIds, {});
  const QVector<qint64> rejected = std::exchange(durableRejectedIds, {});
  try
  {
    struct FileStateCommitResult
    {
      QString error;
      dedup::DirectoryCompletionDrainResult directories;
      dedup::CandidateMembershipCheckDelta membershipCheck;
      bool membershipCheckAvailable = false;
    };
    const FileStateCommitResult committed =
      writeCoordinator
        ->submitCancellable(
          [sessionId = durableSession.sessionId,
           accepted,
           rejected,
           afterCommitted = makeDurableCompletionPublisher(accepted, rejected),
           databasePath = request.databasePath](
            QSqlDatabase& writeDatabase) {
            FileStateCommitResult response;
            QString& commitError = response.error;
            const qint64 changedRows =
              static_cast<qint64>(accepted.size()) + static_cast<qint64>(rejected.size());
            if (!dedup::DurableScanState::maintainStorageReserve(
                  databasePath,
                  qMax<qint64>(64LL * 1024LL, changedRows * 1024LL),
                  nullptr,
                  &commitError))
            {
              return response;
            }
            if (!dedup::DurableScanState::finishFileCandidates(
                  writeDatabase,
                  sessionId,
                  accepted,
                  rejected,
                  QStringLiteral("Candidate could not be validated."),
                  &commitError, true, &response.directories,
                  &response.membershipCheck))
            {
              return response;
            }
            response.membershipCheckAvailable = true;
            afterCommitted(response.directories, &response.membershipCheck);
            return response;
          },
          scanStopToken,
          DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
        .get();
    if (!committed.error.isEmpty())
    {
      result.errorMessage = committed.error;
      return false;
    }
    applyCommittedDurableFileDelta(accepted, rejected, committed.directories);
    durableAcceptedIds.reserve(dedup::kDiscoveryFileCommitBatchSize);
    durableRejectedIds.reserve(dedup::kDiscoveryFileCommitBatchSize);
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

void PipelineSlotRunner::applyCommittedDurableFileDelta(const QVector<qint64>& acceptedIds, const QVector<qint64>& rejectedIds, const dedup::DirectoryCompletionDrainResult& directoryCompletions)
{
    const auto addCounter = OperationResources::DurableBreakdown::add;
    QHash<int, qint64> completedByScope;
    const auto countIds = [&](const QVector<qint64>& ids) {
      for (const qint64 id : ids)
      {
        const auto scope = durableJobScopeIndexById.constFind(id);
        if (scope == durableJobScopeIndexById.cend())
        {
          continue;
        }
        completedByScope[*scope] = qMin<qint64>(
          std::numeric_limits<qint64>::max(), completedByScope.value(*scope) + 1);
      }
    };
    countIds(acceptedIds);
    countIds(rejectedIds);
    // WAL/reader admission can retry the same publication, so keep the key mapping until it
    // succeeds.
    for (const qint64 id : acceptedIds)
    {
      uniqueFileKeysById.remove(id);
    }
    for (const qint64 id : rejectedIds)
    {
      uniqueFileKeysById.remove(id);
    }
    if (!cachedDurableProgress.has_value())
    {
      return;
    }
    qint64 completed = 0;
    for (auto it = completedByScope.cbegin(); it != completedByScope.cend(); ++it)
    {
      completed = it.value() > std::numeric_limits<qint64>::max() - completed
                    ? std::numeric_limits<qint64>::max()
                    : completed + it.value();
    }
    auto& progress = *cachedDurableProgress;
    progress.filesProcessed =
      completed > std::numeric_limits<qint64>::max() - progress.filesProcessed
        ? std::numeric_limits<qint64>::max()
        : progress.filesProcessed + completed;
    progress.filesPending = qMax<qint64>(0, progress.filesPending - completed);
    for (dedup::DiscoveryProgress::Scope& scope : progress.scopes)
    {
      const qint64 scopeCompleted = completedByScope.value(scope.ordinal);
      const qint64 directoriesCompleted = directoryCompletions.directoriesCompletedByScope.value(scope.ordinal);
      const qint64 directoriesRejected = directoryCompletions.directoriesRejectedByScope.value(scope.ordinal);
      const qint64 directoriesPending = -(directoriesCompleted + directoriesRejected);
      if (scopeCompleted <= 0 && directoriesPending == 0)
      {
        continue;
      }
      progress.directoriesCompleted = addCounter(progress.directoriesCompleted, directoriesCompleted);
      progress.directoriesRejected = addCounter(progress.directoriesRejected, directoriesRejected);
      progress.directoriesPending = qMax<qint64>(0, progress.directoriesPending + directoriesPending);
      scope.directoriesCompleted = addCounter(scope.directoriesCompleted, directoriesCompleted);
      scope.directoriesRejected = addCounter(scope.directoriesRejected, directoriesRejected);
      scope.directoriesPending = qMax<qint64>(0, scope.directoriesPending + directoriesPending);
      scope.filesPending = qMax<qint64>(0, scope.filesPending - scopeCompleted);
      for (dedup::DiscoveryProgress::Volume& volume : progress.volumes)
      {
        if (volume.volumeKey != scope.volumeKey)
        {
          continue;
        }
        volume.directoriesCompleted = addCounter(volume.directoriesCompleted, directoriesCompleted);
        volume.directoriesRejected = addCounter(volume.directoriesRejected, directoriesRejected);
        volume.directoriesPending = qMax<qint64>(0, volume.directoriesPending + directoriesPending);
        volume.filesProcessed =
          scopeCompleted > std::numeric_limits<qint64>::max() - volume.filesProcessed
            ? std::numeric_limits<qint64>::max()
            : volume.filesProcessed + scopeCompleted;
        volume.filesPending = qMax<qint64>(0, volume.filesPending - scopeCompleted);
        break;
      }
    }
    durableDirectoriesCompleted = progress.directoriesCompleted;
    durableDirectoriesPending = progress.directoriesPending;
    retainDurableProgressCache();
}

bool PipelineSlotRunner::finishCandidate(const qint64 durableJobId, const bool rejected, const QByteArray& cacheRequeuePathKey, const QByteArray& candidatePathKey, const bool membershipPresentAtLease, const bool checkedGenerationAtLeaseKnown, const int checkedGenerationAtLease)
{
  auto uniqueRecorded = dedup::ScanUniqueCheckedRecordResult::Rejected;
  if (uniqueSlot && operationResources)
  {
    uniqueRecorded = operationResources->durableBreakdown->recordUniqueCompletion(*uniqueSlot, candidatePathKey,
      {uniqueSlot->context, membershipPresentAtLease,
       checkedGenerationAtLeaseKnown, checkedGenerationAtLease});
  }
  const bool uniqueEligible = uniqueRecorded == dedup::ScanUniqueCheckedRecordResult::Recorded
    || uniqueRecorded == dedup::ScanUniqueCheckedRecordResult::Duplicate;
  if (const auto journalId = journalCandidateIdsByPathKey.constFind(candidatePathKey);
      journalId != journalCandidateIdsByPathKey.cend())
  {
    if (uniqueEligible)
    {
      uniqueJournalKeysById.insert(journalId.value(), candidatePathKey);
    }
    (rejected ? journalRejectedIds : journalAcceptedIds).push_back(journalId.value());
    journalCandidateIdsByPathKey.remove(candidatePathKey);
  }
  if (durableJobId > 0)
  {
    if (uniqueEligible && !candidatePathKey.isEmpty())
    {
      uniqueFileKeysById.insert(durableJobId, candidatePathKey);
    }
    durableLeasedJobIds.remove(durableJobId);
    (rejected ? durableRejectedIds : durableAcceptedIds).push_back(durableJobId);
  }
  if (!cacheRequeuePathKey.isEmpty()
      && cacheValidationRequeueLeasedKeys.contains(cacheRequeuePathKey))
  {
    (rejected ? cacheValidationRequeueRejectedKeys
              : cacheValidationRequeueAcceptedKeys)
      .push_back(cacheRequeuePathKey);
  }
  result.processed += 1;
  if (operationResources != nullptr)
  {
    operationResources->rollingActiveCandidates = durableLeasedJobIds.size();
    operationResources->rollingValidatedUncommitted =
      static_cast<qint64>(durableAcceptedIds.size())
      + static_cast<qint64>(durableRejectedIds.size())
      + static_cast<qint64>(pendingStageRecords.size());
  }
  if (request.observeFinishedCandidateForTesting)
  {
    request.observeFinishedCandidateForTesting(preparedRollingPass, result.processed);
  }
  if (rowsSinceProgressiveCommit < std::numeric_limits<qint64>::max())
  {
    ++rowsSinceProgressiveCommit;
  }
  // A Prepared slot has one reserved scan_runs row and commits once, when its turn in the FIFO
  // ends. It can't switch to another run after an intermediate commit the way Head can: finishing
  // the reserved run at the usual row/time threshold and then staging more rows makes the next
  // publication fail as "no longer unfinished". So only Head commits progressively.
  if (
    !preparedRollingPass && journalLeaseIds.isEmpty()
    && (rowsSinceProgressiveCommit >= progressiveCommitRowThreshold
        || (rowsSinceProgressiveCommit > 0
            && progressiveCommitTimer.elapsed() >= progressiveCommitIntervalMs)))
  {
    if (!commitProgressiveBatch())
    {
      return false;
    }
    if (!preparedRollingPass && operationResources != nullptr
        && operationResources->rollingPreparedResources
        && operationResources->rollingPreparedFuture.valid())
    {
      // The commit lambda has returned and no longer holds the Head vectors, the writer callable or
      // the temporary budget. Now the active Prepared worker may admit its one queued successor.
      operationResources->rollingPreparedResources->releaseSuccessorAdmission();
    }
    if (preparedSuccessorPending)
    {
      // The Head prefix is saved but the next slot is still validating. Keep discovery moving here,
      // otherwise the operation wrapper waits on Prepared with no discovery running.
      if (servicePreparedDiscoveryWhileWaiting
          && !servicePreparedDiscoveryWhileWaiting())
      {
        return false;
      }
      return false;
    }
  }
  const bool shouldEmitStatus = statusTimer.elapsed() >= 900;
  if (shouldEmitStatus)
  {
    emitProgress(QStringLiteral("Incremental parallel scan"), result.processed, result.total);
    statusTimer.restart();
  }
  return true;
}

bool PipelineSlotRunner::upsertFileRecord(const QString& path, const QByteArray& pathKey, const QByteArray& hash, qint64 sizeBytes, dedup::MediaType mediaType, int width, int height, qint64 createdMs, qint64 modifiedMs, qint64 accessedMs, qint64 oldestMs, qint64 newestMs, const dedup::PhysicalFileIdentity& identity, const bool cloudVerified)
{
  if (pathKey.isEmpty())
  {
    if (operationResources != nullptr && operationResources->deferRollingTailCommit)
    {
      qCWarning(dedup::diagnostics::scan).noquote()
        << QStringLiteral("Prepared rolling slot %1 dropped an empty path key for %2.")
             .arg(operationResources->rollingHeadSlotSequence)
             .arg(path);
    }
    result.errorMessage = QStringLiteral("Cannot cache file with empty path identity.");
    return false;
  }

  StageRecord record;
  record.path = path;
  record.pathKey = pathKey;
  record.hash = hash;
  record.sizeBytes = sizeBytes;
  record.mediaType = static_cast<int>(mediaType);
  record.width = width;
  record.height = height;
  record.createdMs = createdMs;
  record.modifiedMs = modifiedMs;
  record.accessedMs = accessedMs;
  record.oldestMs = oldestMs;
  record.newestMs = newestMs;
  record.identity = identity;
  record.identityValid = true;
  record.cloudVerified = cloudVerified;
  record.skipReason = 0;
  record.discoverySessionId = durableSession.sessionId;
  return queueStageRecord(std::move(record));
}

bool PipelineSlotRunner::stageSkippedFileRecord(const QString& path, const QByteArray& pathKey, dedup::MediaType mediaType, CandidateSkipReason skipReason)
{
  if (pathKey.isEmpty())
  {
    return true;
  }

  StageRecord record;
  record.path = path;
  record.pathKey = pathKey;
  // Bind an empty BLOB. Qt turns a null QByteArray into SQL NULL, which breaks the NOT NULL hash
  // column for skipped rows that have no digest.
  record.hash = QByteArrayLiteral("");
  record.sizeBytes = 0;
  record.mediaType = static_cast<int>(mediaType);
  record.width = -1;
  record.height = -1;
  record.createdMs = 0;
  record.modifiedMs = 0;
  record.accessedMs = 0;
  record.oldestMs = 0;
  record.newestMs = 0;
  record.skipReason = static_cast<int>(skipReason);
  record.discoverySessionId = durableSession.sessionId;
  return queueStageRecord(std::move(record));
}

bool PipelineSlotRunner::processHashedResult(const HashResult& hashResult)
{
  // A hash worker can see the stop token and return cancelled before the coordinator has copied
  // that state into `result`. Don't mark such a candidate accepted: it has no staged row and must
  // stay resumable from the last committed frontier.
  if (result.cancelled || hashResult.cancelled || cancellationRequested())
  {
    result.cancelled = true;
    beginCancellationMode();
    closeTraversalQueues();
    return true;
  }

  if (!hashResult.errorMessage.isEmpty())
  {
    result.errorMessage = hashResult.errorMessage;
    return false;
  }

  if (hashResult.authorizationInvalidated)
  {
    result.errorMessage =
      QStringLiteral("Scope authorization changed while hashing; scan publication was denied.");
    return false;
  }

  if (hashResult.contentSnapshotChanged)
  {
    result.skippedUnreadableFiles += 1;
    if (!stageSkippedFileRecord(
          hashResult.task.path,
          hashResult.task.pathKey,
          hashResult.task.mediaType,
          CandidateSkipReason::Unreadable))
    {
      return false;
    }
    return finishLeasedCandidate(hashResult.task, true);
  }

  if (!hashResult.valid)
  {
    if (!hashResult.cancelled)
    {
      result.skippedUnreadableFiles += 1;
      if (!stageSkippedFileRecord(
            hashResult.task.path,
            hashResult.task.pathKey,
            hashResult.task.mediaType,
            CandidateSkipReason::Unreadable))
      {
        return false;
      }
    }
    return finishLeasedCandidate(hashResult.task, !hashResult.cancelled);
  }

  const HashTask& task = hashResult.task;
  if (result.contentHashedFiles < std::numeric_limits<qint64>::max())
  {
    ++result.contentHashedFiles;
  }
  const qint64 hashedBytes = qMax<qint64>(0, task.sizeBytes);
  result.contentHashedBytes =
    hashedBytes > std::numeric_limits<qint64>::max() - result.contentHashedBytes
      ? std::numeric_limits<qint64>::max()
      : result.contentHashedBytes + hashedBytes;
  if (!upsertFileRecord(
        task.path,
        task.pathKey,
        hashResult.hash,
        task.sizeBytes,
        task.mediaType,
        hashResult.width,
        hashResult.height,
        task.createdMs,
        task.modifiedMs,
        task.accessedMs,
        task.oldestMs,
        task.newestMs,
        task.identity,
        task.cloudBacked))
  {
    return false;
  }

  return finishLeasedCandidate(task, false);
}

bool PipelineSlotRunner::pauseBeforeCompletionDrain()
{
  if (result.cancelled || scanControl == nullptr
      || !scanControl->pauseRequested.load(std::memory_order_acquire))
  {
    return true;
  }
  // A replay-only or drained producer has no pause point for these loops, so hold the results here.
  // Waiting for the last native call or starting another discovery pump would be wrong. Tasks
  // already admitted keep their buffers and handles and may finish. None are interrupted.
  if (waitIfPaused(result.processed, result.total))
  {
    return true;
  }
  if (!result.errorMessage.isEmpty())
  {
    return false;
  }
  // Resume and cancel both go through the normal drain. A local Prepared return must also finish
  // only its own task group.
  result.cancelled = true;
  beginCancellationMode();
  return true;
}

bool PipelineSlotRunner::drainCompletedHashTasksBounded(const bool waitForAtLeastOne, const qsizetype maximumCompletions)
{
  if (maximumCompletions <= 0)
  {
    return true;
  }
  auto feederPhase = preparedFeederPhaseScope(
    RollingPreparedFeederPhase::RetireResult);
  while (true)
  {
    if (!pauseBeforeCompletionDrain())
    {
      return false;
    }
    const std::uint64_t completionGeneration = completionPulse->generation();
    bool drainedAny = false;
    // Optimization: Collect finished futures and remove in reverse order to avoid O(N^2) removeAt().
    QVector<int> finishedIndices;
    finishedIndices.reserve(inFlightHashTasks.size());

    for (int index = 0; index < inFlightHashTasks.size(); ++index)
    {
      if (inFlightHashTasks.at(index).isFinished())
      {
        finishedIndices.push_back(index);
      }
    }

    if (finishedIndices.size() > maximumCompletions)
    {
      finishedIndices.resize(maximumCompletions);
    }

    // The order of the futures doesn't matter. When cancelling, skip their results so we stop
    // sooner.
    if (!result.cancelled)
    {
      for (int index : finishedIndices)
      {
        const HashResult hashResult = inFlightHashTasks.at(index).result();
        drainedAny = true;
        if (!processHashedResult(hashResult))
        {
          return false;
        }
      }
    }
    else
    {
      drainedAny = !finishedIndices.isEmpty();
    }

    // Remove finished futures in reverse order (so indices remain valid)
    for (qsizetype i = finishedIndices.size(); i > 0; --i)
    {
      inFlightHashTasks.removeAt(finishedIndices.at(i - 1));
    }

    if (drainedAny)
    {
      // Finished hashes release handles the native admission actor may be waiting for.
      durableDiscoveryProducerOwner->notifyNativeAdmissionWake();
    }
    if (drainedAny || !waitForAtLeastOne || inFlightHashTasks.isEmpty())
    {
      return true;
    }
    if (cancellationRequested())
    {
      result.cancelled = true;
      beginCancellationMode();
      if (!waitForAtLeastOne)
      {
        return true;
      }
      completionPulse->waitForChange(completionGeneration);
      continue;
    }

    // Wake for any finished future so a slow first one doesn't block the rest.
    if (advanceDiscoveryWhileWaiting && !advanceDiscoveryWhileWaiting())
    {
      durableLeaseRecoveryRequested = true;
      return false;
    }
    completionPulse->waitForChange(completionGeneration);
  }
}

bool PipelineSlotRunner::drainCompletedHashTasks(const bool waitForAtLeastOne)
{
  return drainCompletedHashTasksBounded(
    waitForAtLeastOne, std::numeric_limits<qsizetype>::max());
}

std::function<void(qsizetype)> PipelineSlotRunner::makePreparedSchedulerStateObserver() const noexcept
{
  return [preparedWorkGate = this->preparedWorkGate,
          workScheduler = this->workScheduler](const qsizetype deviceSlot) noexcept {
    if (!preparedWorkGate || !preparedWorkGate->headCommitDiagnosticsEnabled()
        || !workScheduler || deviceSlot < 0)
    {
      return;
    }
    const dedup::WorkScheduler::MetadataAdmissionSnapshot snapshot =
      workScheduler->metadataAdmissionSnapshot(deviceSlot);
    preparedWorkGate->observePreparedQueueState(
      deviceSlot,
      snapshot.valid,
      snapshot.queuedMetadataValidations,
      snapshot.metadataDispatchBlocker != dedup::WorkScheduler::MetadataDispatchBlocker::None);
  };
}

void PipelineSlotRunner::observePreparedSchedulerState(const qsizetype deviceSlot) noexcept
{
    if (
      !preparedWorkGate || !preparedWorkGate->headCommitDiagnosticsEnabled()
      || !workScheduler)
    {
      return;
    }
    const dedup::WorkScheduler::MetadataAdmissionSnapshot snapshot =
      workScheduler->metadataAdmissionSnapshot(deviceSlot);
    preparedWorkGate->observePreparedQueueState(
      deviceSlot,
      snapshot.valid,
      snapshot.queuedMetadataValidations,
      snapshot.metadataDispatchBlocker != dedup::WorkScheduler::MetadataDispatchBlocker::None);
}

bool PipelineSlotRunner::enqueueHashTask(const std::shared_ptr<ValidatedCandidate>& validated)
{
  const auto observePreparedSchedulerState = makePreparedSchedulerStateObserver();
  if (
    !validated || !validated->authorizedPath.has_value() || !validated->revalidationHeadroom
    || !validated->hashHeadroom)
  {
    result.errorMessage = QStringLiteral("Validated candidate lost its handle ownership.");
    return false;
  }
  if (preparedWorkGate)
  {
    // Hashing shares the overlap gate but isn't metadata-native work. Once a slot has hash work we
    // can't tell when its native work has run out, so mark the cohort unknown.
    preparedWorkGate->notePreparedNativeCohortUnknown();
  }
  const HashTask task = validated->task;
  const qsizetype preparedDeviceSlot =
    scanVolumePlan.deviceSlotForScope(task.sourceScopeIndex);
  const std::atomic_bool* cancelPtr = operationCancelPtr;
  const std::function<void(const QString&)> afterFirstHashChunk = request.afterFirstHashChunk;
  const std::function<void(const QString&)> beforeHashHandleAdmission =
    request.beforeHashHandleAdmission;
  const std::function<void()> observeHashPeakHandles = request.observeHashPeakHandles;
  auto completion = std::make_shared<HashPromiseCompletion>(task, completionPulse);
  const QFuture<HashResult> future = completion->future();
  const dedup::WorkScheduler::SubmitOutcome submitOutcome =
    workScheduler->submitReplacingDescriptors(
      dedup::WorkScheduler::TaskRequest{
        .scopeIndex = task.sourceScopeIndex,
        .taskGroupId = schedulerTaskGroupId,
        .workload = dedup::ResourceGovernor::WorkloadClass::HashRead,
        .queuedDescriptorBytes = hashTaskDescriptorBytes(task),
        .outstandingReadBufferBytes = hashQueuedMemoryBytes,
        .stopToken = schedulerStopSource.get_token(),
      },
      validated->hashHeadroom,
      reportWorkerException([task,
       validatedOwner = std::shared_ptr<ValidatedCandidate>(validated),
       cancelPtr,
       completion,
       workScheduler = this->workScheduler,
       authorizationSnapshot = this->authorizationSnapshot,
       afterFirstHashChunk,
       beforeHashHandleAdmission,
       observeHashPeakHandles,
       preparedWorkGate = this->preparedWorkGate,
       beforePreparedWorkStart = this->beforePreparedWorkStart,
       observePreparedSchedulerState,
       preparedDeviceSlot,
       preparedSlotSequence = this->preparedSlotSequence](dedup::ResourceGovernor::Permit readPermit) mutable {
        HashResult hashResult;
        hashResult.task = task;
        const auto complete = [&]() {
          // A finished future also wakes the producer's handle admission, so release the
          // AuthorizedPath and its headroom before publishing the completion. Otherwise the replay
          // thread can drain the last future while this closure still counts its handles, and
          // mistake that for a reservation that can never fit.
          validatedOwner.reset();
          completion->complete(std::move(hashResult));
        };

        if (beforeHashHandleAdmission)
        {
          beforeHashHandleAdmission(task.path);
        }
        if (
          (cancelPtr != nullptr && cancelPtr->load(std::memory_order_acquire))
          || !validatedOwner->authorizedPath.has_value() || !validatedOwner->revalidationHeadroom)
        {
          hashResult.cancelled =
            cancelPtr != nullptr && cancelPtr->load(std::memory_order_acquire);
          hashResult.authorizationInvalidated = !hashResult.cancelled;
          complete();
          return;
        }

        bool publishesPreparedReadiness = false;
        if (preparedWorkGate)
        {
          publishesPreparedReadiness = preparedWorkGate->claimPreparedReadinessHook();
          if (publishesPreparedReadiness && beforePreparedWorkStart)
          {
            beforePreparedWorkStart();
          }
          if (!preparedWorkGate->notePreparedWorkStarted(publishesPreparedReadiness))
          {
            hashResult.cancelled = true;
            complete();
            return;
          }
          observePreparedSchedulerState(preparedDeviceSlot);
          if (publishesPreparedReadiness)
          {
            qCInfo(dedup::diagnostics::scan).noquote()
              << QStringLiteral(
                   "rolling_prepared_validation_admitted slot=%1 basis=execution")
                   .arg(preparedSlotSequence);
          }
        }
        const auto preparedWorkGuard = qScopeGuard([
          preparedWorkGate,
          observePreparedSchedulerState,
          preparedDeviceSlot]() {
          if (preparedWorkGate)
          {
            preparedWorkGate->notePreparedWorkFinished();
            observePreparedSchedulerState(preparedDeviceSlot);
          }
        });

        CoherentHashOutcome hashOutcome = hashAuthorizedFile(
          task,
          authorizationSnapshot,
          *validatedOwner->authorizedPath,
          validatedOwner->revalidationHeadroom,
          workScheduler,
          readPermit.volumeKey(),
          cancelPtr,
          afterFirstHashChunk,
          observeHashPeakHandles);
        hashResult.cancelled = hashOutcome.cancelled;
        hashResult.contentSnapshotChanged = hashOutcome.contentSnapshotChanged;
        hashResult.authorizationInvalidated = hashOutcome.authorizationInvalidated;
        hashResult.errorMessage = hashOutcome.errorMessage;
        if (!hashResult.errorMessage.isEmpty())
        {
          complete();
          return;
        }
        if (hashOutcome.digest.isEmpty())
        {
          complete();
          return;
        }

        if (cancelPtr != nullptr && cancelPtr->load())
        {
          hashResult.cancelled = true;
          complete();
          return;
        }

        hashResult.hash = hashOutcome.digest;
        if (task.mediaType == dedup::MediaType::Photo)
        {
          if (cancelPtr != nullptr && cancelPtr->load())
          {
            hashResult.cancelled = true;
            complete();
            return;
          }
          if (cancelPtr != nullptr && cancelPtr->load())
          {
            hashResult.cancelled = true;
            complete();
            return;
          }
          hashResult.width = hashOutcome.imageSize.width();
          hashResult.height = hashOutcome.imageSize.height();
        }
        hashResult.valid = true;
        complete();
      },
      [task, completion]() mutable {
        HashResult failed;
        failed.task = std::move(task);
        failed.errorMessage = workerExceptionMessage();
        completion->complete(std::move(failed));
      }),
      [task, completion]() mutable {
        HashResult cancelled;
        cancelled.task = task;
        cancelled.cancelled = true;
        completion->complete(std::move(cancelled));
      });
  if (submitOutcome != dedup::WorkScheduler::SubmitOutcome::Accepted)
  {
    HashResult rejected;
    rejected.task = task;
    rejected.cancelled =
      submitOutcome == dedup::WorkScheduler::SubmitOutcome::Cancelled || cancellationRequested();
    completion->complete(std::move(rejected));
    if (
      submitOutcome == dedup::WorkScheduler::SubmitOutcome::Cancelled || cancellationRequested())
    {
      result.cancelled = true;
      beginCancellationMode();
      return false;
    }
    result.errorMessage = QStringLiteral("Hash scheduler admission failed (%1).")
                            .arg(static_cast<int>(submitOutcome));
    return false;
  }

  inFlightHashTasks.push_back(future);
  if (request.afterHashTaskQueued)
  {
    request.afterHashTaskQueued(static_cast<int>(inFlightHashTasks.size()));
  }
  return true;
}

bool PipelineSlotRunner::drainPendingHashCandidates(const bool waitForCapacity)
{
  auto feederPhase = preparedFeederPhaseScope(RollingPreparedFeederPhase::Admit);
  while (!pendingHashCandidates.empty())
  {
    if (result.cancelled || cancellationRequested())
    {
      if (!result.cancelled)
      {
        result.cancelled = true;
        beginCancellationMode();
        closeTraversalQueues();
      }
      // The slot owns this FIFO and releases its leases when it unwinds. No candidate is marked
      // complete without a committed hash result.
      return true;
    }
    if (inFlightHashTasks.size() >= maxInFlightHashTasks)
    {
      if (!waitForCapacity)
      {
        return true;
      }
      if (!drainCompletedHashTasks(true))
      {
        return false;
      }
      continue;
    }

    std::shared_ptr<ValidatedCandidate> validated =
      std::move(pendingHashCandidates.front());
    pendingHashCandidates.pop_front();
    if (!enqueueHashTask(validated))
    {
      return result.cancelled;
    }
  }
  return true;
}

ScanResult PipelineSlotRunner::handleSpoolOpenFailure(const QString& error)
{
  if (!cancellationRequested())
  {
    return rollbackAndClose(error);
  }
  result.cancelled = true;
  beginCancellationMode();
  closeTraversalQueues();
  return commitCancelledRun();
}

void PipelineSlotRunner::observePhysicalIdentitySetUsage()
{
  if (request.observePhysicalIdentitySetUsageForTesting)
  {
    request.observePhysicalIdentitySetUsageForTesting(
      physicalIdentitySet.rowCount(), physicalIdentitySet.databaseBytes());
  }
}

bool PipelineSlotRunner::loadCachedEntriesForCandidates(const QVector<DiscoveredCandidate>& candidates, QHash<QByteArray, CachedFileEntry>* cachedEntriesByPathKey, const qint64 maximumElapsedMs, bool* deadlineExpired)
{
  if (cachedEntriesByPathKey == nullptr)
  {
    result.errorMessage = QStringLiteral("Internal scan cache lookup target is missing.");
    return false;
  }
  cachedEntriesByPathKey->clear();
  QElapsedTimer cacheDatabaseTimer;
  cacheDatabaseTimer.start();
  if (deadlineExpired != nullptr)
  {
    *deadlineExpired = false;
  }
  const auto lookupDeadlineReached = [&]() {
    if (maximumElapsedMs <= 0 || cacheDatabaseTimer.elapsed() < maximumElapsedMs)
    {
      return false;
    }
    if (deadlineExpired != nullptr)
    {
      *deadlineExpired = true;
    }
    return true;
  };
  const auto cacheDatabaseTimerGuard = qScopeGuard([&]() {
    const qint64 elapsedMs = cacheDatabaseTimer.elapsed();
    accumulateDatabaseWait(elapsedMs);
    // Runs on the feeder before native validation admission. Time whole batches, including prepare
    // and row materialization, so slow feeder SQL doesn't show up as free cache lookups or look
    // like scheduler starvation.
    CandidateValidationStageMetrics::record(validationStageMetrics->cacheLookup, elapsedMs);
    if (elapsedMs >= 100)
    {
      qCInfo(dedup::diagnostics::scan).noquote()
        << QStringLiteral(
             "{\"event\":\"scan_cache_lookup_slow\",\"duration_ms\":%1,"
             "\"candidates\":%2,\"cache_hits\":%3,\"prepared\":%4}")
             .arg(elapsedMs)
             .arg(candidates.size())
             .arg(cachedEntriesByPathKey->size())
             .arg(preparedRollingPass ? QStringLiteral("true") : QStringLiteral("false"));
    }
  });

  QVector<QByteArray> pathKeys;
  QSet<QByteArray> seenPathKeys;
  pathKeys.reserve(candidates.size());
  for (const DiscoveredCandidate& candidate : candidates)
  {
    if (candidate.skipReason != CandidateSkipReason::None)
    {
      continue;
    }
    if (candidate.pathKey.isEmpty())
    {
      result.errorMessage = QStringLiteral("Cannot scan file with empty path identity.");
      return false;
    }
    if (!seenPathKeys.contains(candidate.pathKey))
    {
      seenPathKeys.insert(candidate.pathKey);
      pathKeys.push_back(candidate.pathKey);
    }
  }
  if (pathKeys.isEmpty())
  {
    return true;
  }

  const auto placeholderListForCount = [](const qsizetype count) {
    QStringList placeholders;
    placeholders.reserve(count);
    for (qsizetype index = 0; index < count; ++index)
    {
      placeholders.push_back(QStringLiteral("?"));
    }
    return placeholders.join(QStringLiteral(", "));
  };
  const auto pairValuesListForCount = [](const qsizetype count) {
    QStringList placeholders;
    placeholders.reserve(count);
    for (qsizetype index = 0; index < count; ++index)
    {
      placeholders.push_back(QStringLiteral("(?, ?)"));
    }
    return placeholders.join(QStringLiteral(", "));
  };
  const QString cacheSelectColumns = QStringLiteral(
    "files.dir_id, files.leaf_name, files.hash, files.size_bytes, files.media_type, "
    "files.width, files.height, files.created_ms, files.modified_ms, files.volume_serial, "
    "files.physical_file_id, files.change_time_100ns, files.link_count, files.reparse_tag");
  QHash<QByteArray, qint64> dirIdByKey;
  QHash<qint64, QByteArray> dirKeyById;
  QSet<QByteArray> checkedDirKeys;
  const auto consumeCacheRows = [&](QSqlQuery& query) {
    while (query.next())
    {
      const qint64 dirId = query.value(0).toLongLong();
      const QString leafName = query.value(1).toString();
      const QByteArray dirKey = dirKeyById.value(dirId);
      const QByteArray pathKey =
        dirKey.isEmpty() || leafName.isEmpty()
          ? QByteArray()
          : dedup::composeBinaryPathKey(dirKey, leafName);
      if (pathKey.isEmpty() || !seenPathKeys.contains(pathKey))
      {
        continue;
      }
      CachedFileEntry cached;
      cached.exists = true;
      cached.hash = query.value(2).toByteArray();
      if (!dedup::isSha256Digest(QByteArrayView(cached.hash)))
      {
        cached.hash.clear();
      }
      cached.sizeBytes = query.value(3).toLongLong();
      cached.mediaType = static_cast<dedup::MediaType>(query.value(4).toInt());
      cached.width = query.value(5).toInt();
      cached.height = query.value(6).toInt();
      cached.createdMs = query.value(7).toLongLong();
      cached.modifiedMs = query.value(8).toLongLong();
      cached.identity.volumeSerial =
        dedup::unsignedIdentityValueFromSqlInteger(query.value(9).toLongLong());
      cached.identityValid =
        dedup::fileIdFromBytes(query.value(10).toByteArray(), &cached.identity.fileId);
      cached.identity.changeTime = query.value(11).toLongLong();
      cached.identity.linkCount = query.value(12).toULongLong();
      cached.identity.reparseTag = query.value(13).toUInt();
      cachedEntriesByPathKey->insert(pathKey, std::move(cached));
    }
    if (query.lastError().isValid())
    {
      result.errorMessage = query.lastError().text();
      return false;
    }
    query.finish();
    return true;
  };

  struct PageTarget
  {
    QByteArray dirKey;
    QString leafName;
  };
  struct ResolvedPair
  {
    qint64 dirId = 0;
    QString leafName;
  };
  // Every cached row has a canonical directory+leaf key, so a miss stays a miss. A leaf-only lookup
  // has no leading index and scans all files, even for a one-file page. Normal validation and
  // hashing rebuild missing or malformed rows.
  for (qsizetype offset = 0; offset < pathKeys.size(); offset += kCacheLookupBatchSize)
  {
    if (cancellationRequested())
    {
      result.cancelled = true;
      return false;
    }
    if (lookupDeadlineReached())
    {
      return true;
    }
    const qsizetype pageSize =
      qMin<qsizetype>(kCacheLookupBatchSize, pathKeys.size() - offset);
    if (request.observeCacheLookupPageForTesting)
    {
      request.observeCacheLookupPageForTesting(pageSize);
    }
    if (request.observeRollingSlotCacheLookupPageForTesting)
    {
      request.observeRollingSlotCacheLookupPageForTesting(
        operationResources != nullptr ? operationResources->rollingHeadSlotSequence : 0,
        preparedRollingPass,
        false,
        pageSize);
    }

    QVector<PageTarget> pageTargets;
    pageTargets.reserve(pageSize);
    QVector<QByteArray> missingDirKeys;
    for (qsizetype index = 0; index < pageSize; ++index)
    {
      const auto split = dedup::splitBinaryPathKey(QByteArrayView(pathKeys.at(offset + index)));
      if (!split.has_value())
      {
        continue;
      }
      if (!checkedDirKeys.contains(split->dirKey))
      {
        checkedDirKeys.insert(split->dirKey);
        missingDirKeys.push_back(split->dirKey);
      }
      pageTargets.push_back(PageTarget{split->dirKey, split->leafName});
    }

    if (!missingDirKeys.isEmpty())
    {
      QSqlQuery dirQuery(db);
      const QString dirSql =
        QStringLiteral("SELECT dir_id, dir_key FROM file_directories WHERE dir_key IN (")
        + placeholderListForCount(missingDirKeys.size()) + QLatin1Char(')');
      if (!dirQuery.prepare(dirSql))
      {
        result.errorMessage = dirQuery.lastError().text();
        return false;
      }
      for (qsizetype index = 0; index < missingDirKeys.size(); ++index)
      {
        dirQuery.bindValue(static_cast<int>(index), missingDirKeys.at(index));
      }
      if (!dirQuery.exec())
      {
        result.errorMessage = dirQuery.lastError().text();
        dirQuery.finish();
        return false;
      }
      while (dirQuery.next())
      {
        const qint64 dirId = dirQuery.value(0).toLongLong();
        const QByteArray dirKey = dirQuery.value(1).toByteArray();
        if (dirId > 0 && !dirKey.isEmpty())
        {
          dirIdByKey.insert(dirKey, dirId);
          dirKeyById.insert(dirId, dirKey);
        }
      }
      if (dirQuery.lastError().isValid())
      {
        result.errorMessage = dirQuery.lastError().text();
        dirQuery.finish();
        return false;
      }
      dirQuery.finish();
    }

    QVector<ResolvedPair> resolvedPairs;
    resolvedPairs.reserve(pageTargets.size());
    for (const PageTarget& target : std::as_const(pageTargets))
    {
      const qint64 dirId = dirIdByKey.value(target.dirKey, 0);
      if (dirId > 0)
      {
        resolvedPairs.push_back(ResolvedPair{dirId, target.leafName});
      }
    }

    if (!resolvedPairs.isEmpty())
    {
      const QString activeDirLeafIndex = dedup::activePublicationIndexName(
        db, QStringLiteral("idx_files_dir_leaf_unique"), &result.errorMessage);
      if (activeDirLeafIndex.isEmpty())
      {
        return false;
      }
      QSqlQuery keyQuery(db);
      const QString keySql =
        QStringLiteral("WITH targets(dir_id, leaf_name) AS (VALUES ")
        + pairValuesListForCount(resolvedPairs.size())
        + QStringLiteral(") SELECT ") + cacheSelectColumns
        + QStringLiteral(
            " FROM targets "
            "CROSS JOIN files INDEXED BY %1 "
            "ON files.dir_id = targets.dir_id AND files.leaf_name = targets.leaf_name "
            "WHERE ")
            .arg(activeDirLeafIndex)
        + completedRunWhereClause();
      if (!keyQuery.prepare(keySql))
      {
        result.errorMessage = keyQuery.lastError().text();
        return false;
      }
      for (qsizetype index = 0; index < resolvedPairs.size(); ++index)
      {
        keyQuery.bindValue(static_cast<int>(index * 2), resolvedPairs.at(index).dirId);
        keyQuery.bindValue(static_cast<int>(index * 2 + 1), resolvedPairs.at(index).leafName);
      }
      if (!keyQuery.exec() || !consumeCacheRows(keyQuery))
      {
        if (result.errorMessage.isEmpty())
        {
          result.errorMessage = keyQuery.lastError().text();
        }
        keyQuery.finish();
        return false;
      }
    }
    if (cancellationRequested())
    {
      result.cancelled = true;
      return false;
    }
  }

  Q_UNUSED(cacheDatabaseTimerGuard);
  return true;
}

HashTask PipelineSlotRunner::buildHashTask(DiscoveredCandidate& candidate)
{
  HashTask task;
  task.cloudBacked = candidate.cloudBacked;
  task.durableJobId = candidate.durableJobId;
  task.checkedGenerationAtLease = candidate.checkedGenerationAtLease;
  task.checkedGenerationAtLeaseKnown = candidate.checkedGenerationAtLeaseKnown;
  task.membershipPresentAtLease = candidate.membershipPresentAtLease;
  task.cacheValidationRequeuePathKey =
    std::move(candidate.cacheValidationRequeuePathKey);
  task.path = std::move(candidate.path);
  task.pathKey = std::move(candidate.pathKey);
  task.volumeKey = std::move(candidate.volumeKey);
  task.mediaType = candidate.mediaType;
  task.sizeBytes = candidate.sizeBytes;
  task.createdMs = candidate.createdMs;
  task.modifiedMs = candidate.modifiedMs;
  task.accessedMs = candidate.accessedMs;
  task.oldestMs = candidate.oldestMs;
  task.newestMs = candidate.newestMs;
  task.identity = candidate.identity;
  task.parentIdentity = candidate.parentIdentity;
  task.relativePath = std::move(candidate.relativePath);
  task.sourceScopeIndex = candidate.sourceScopeIndex;
  return task;
}

bool PipelineSlotRunner::processValidatedCandidate(CandidateValidationResult&& validation)
{
  if (validation.cloudResult.has_value())
  {
    const auto& cloud = *validation.cloudResult;
    HashTask& task = validation.task;
    if (cancellationRequested() || cloud.status == dedup::CloudFileStatus::Cancelled)
    {
      result.cancelled = true;
      beginCancellationMode();
      closeTraversalQueues();
      return true;
    }
    if (task.durableJobId <= 0)
    {
      result.errorMessage = QStringLiteral("Cloud work requires a durable discovery lease.");
      return false;
    }
    const auto settled = writeCoordinator->submit(
      [sessionId = durableSession.sessionId, jobId = task.durableJobId,
       token = task.cloudAttemptToken.toUtf8(), path = task.path,
       pathKey = task.pathKey, expectedIdentity = task.identity, cloud](QSqlDatabase& database) {
        QString error;
        const auto current = dedup::DurableScanState::cloudAttemptIsCurrent(
          database, dedup::CloudWorkKind::File, sessionId, jobId, token, &error);
        if (!current.has_value() || !*current)
          return std::pair{false, error};
        if (cloud.invalidatesExpectedIdentity())
        {
          if (!database.transaction())
            return std::pair{false, database.lastError().text()};
          const auto fail = [&](const QString& detail) {
            database.rollback();
            return std::pair{false, detail};
          };
          // Drop only the cached physical object this attempt proved obsolete. A newer identity at
          // the same path must be left alone.
          const auto split = dedup::splitBinaryPathKey(QByteArrayView(pathKey));
          bool obsoleteCachedIdentity = false;
          if (split.has_value())
          {
            QSqlQuery cached(database);
            cached.prepare(QStringLiteral(
              "SELECT 1 FROM files "
              "JOIN file_directories AS dir ON dir.dir_id = files.dir_id "
              "WHERE dir.dir_key = ? AND files.leaf_name = ? "
              "AND files.volume_serial = ? AND files.physical_file_id = ?"));
            cached.addBindValue(split->dirKey);
            cached.addBindValue(split->leafName);
            cached.addBindValue(dedup::unsignedIdentityValueToSqlInteger(expectedIdentity.volumeSerial));
            cached.addBindValue(dedup::fileIdBytes(expectedIdentity.fileId));
            if (!cached.exec()) return fail(cached.lastError().text());
            obsoleteCachedIdentity = cached.next();
            if (cached.lastError().isValid()) return fail(cached.lastError().text());
            cached.finish();
          }
          if (obsoleteCachedIdentity)
          {
            DatabaseManager::CacheCleanupResult obsolete;
            obsolete.stalePathKeys.push_back(path);
            if (!DatabaseManager::applyCacheValidationResultToDatabase(
                  database, obsolete, &error, nullptr, nullptr, false))
              return fail(error);
          }
          if (cloud.status == dedup::CloudFileStatus::ConfirmedIdentityChange)
          {
            QSqlQuery requeue(database);
            requeue.prepare(QStringLiteral(
              "INSERT INTO cache_validation_requeue(path_key,path,reason,queued_ms,state) "
              "VALUES(?,?,?,?,0) ON CONFLICT(path_key) DO UPDATE SET path=excluded.path,"
              "reason=excluded.reason,queued_ms=excluded.queued_ms,state=0,last_error=''"));
            requeue.addBindValue(pathKey);
            requeue.addBindValue(path);
            requeue.addBindValue(static_cast<int>(DatabaseManager::CacheCleanupResult::FindingReason::Changed));
            requeue.addBindValue(QDateTime::currentMSecsSinceEpoch());
            if (!requeue.exec()) return fail(requeue.lastError().text());
          }
          QSqlQuery clear(database);
          clear.prepare(QStringLiteral(
            "DELETE FROM scan_discovery_cloud_work WHERE session_id=? AND work_kind=? "
            "AND work_id=? AND attempt_token=?"));
          clear.addBindValue(sessionId);
          clear.addBindValue(static_cast<int>(dedup::CloudWorkKind::File));
          clear.addBindValue(jobId);
          clear.addBindValue(token);
          if (!clear.exec() || clear.numRowsAffected() != 1)
            return fail(clear.lastError().isValid() ? clear.lastError().text()
              : QStringLiteral("The cloud identity-change attempt is no longer current."));
          if (!database.commit()) return fail(database.lastError().text());
          return std::pair{true, QString{}};
        }
        const bool ok = cloud.completed()
          ? dedup::DurableScanState::finishCloudAttempt(
              database, dedup::CloudWorkKind::File, sessionId, jobId, token, &error)
          : dedup::DurableScanState::postponeCloudAttempt(
              database, dedup::CloudWorkKind::File, sessionId, jobId, token,
              cloud.error.isEmpty() ? QStringLiteral("Cloud provider is not ready.") : cloud.error,
              &error);
        return std::pair{ok, error};
      }).get();
    if (!settled.second.isEmpty())
    {
      result.errorMessage = settled.second;
      return false;
    }
    // An invalidated attempt cannot publish a late helper result.
    if (!settled.first)
    {
      durableLeasedJobIds.remove(task.durableJobId);
      preparedLeaseRecoveryIds.removeAll(task.durableJobId);
      return true;
    }
    if (cloud.invalidatesExpectedIdentity())
    {
      if (cloud.status == dedup::CloudFileStatus::ConfirmedIdentityChange
          && operationResources != nullptr)
        operationResources->cloudRediscoveryRequested->store(true, std::memory_order_release);
      // The old identity is done and won't be retried. Its replacements are already saved as
      // revalidation work and get picked up at the safe Head tail.
      return stageSkippedFileRecord(task.path, task.pathKey, task.mediaType,
                                    CandidateSkipReason::MissingOrNotRegularFile)
        && finishLeasedCandidate(task, true);
    }
    if (!cloud.completed())
    {
      durableLeasedJobIds.remove(task.durableJobId);
      preparedLeaseRecoveryIds.removeAll(task.durableJobId);
      if (operationResources != nullptr)
        operationResources->rollingActiveCandidates = durableLeasedJobIds.size();
      // Keeps the old record without completing the job or counting a skipped file. The job stays
      // pending for a later retry.
      return stageSkippedFileRecord(task.path, task.pathKey, task.mediaType,
                                    CandidateSkipReason::CloudPlaceholder);
    }
    if (!dedup::samePhysicalFile(task.identity, cloud.identity) || cloud.sha256.size() != 32)
    {
      result.errorMessage = QStringLiteral("Cloud helper returned an invalid content identity.");
      return false;
    }
    task.identity = cloud.identity;
    task.sizeBytes = static_cast<qint64>(qMin<std::uint64_t>(
      cloud.identity.sizeBytes, static_cast<std::uint64_t>(std::numeric_limits<qint64>::max())));
    if (cloud.hasTimestamps)
    {
      task.createdMs = cloud.createdMs;
      task.modifiedMs = cloud.modifiedMs;
      task.accessedMs = cloud.accessedMs;
      task.oldestMs = dedup::minPositive3(task.createdMs, task.modifiedMs, task.accessedMs);
      task.newestMs = dedup::max3(task.createdMs, task.modifiedMs, task.accessedMs);
    }
    ++result.validatedCandidates;
    const auto inserted = physicalIdentitySet.insert(task.identity, &physicalIdentitySetError);
    if (inserted == PhysicalIdentityInsertResult::Error)
    {
      result.errorMessage = physicalIdentitySetError;
      return false;
    }
    if (inserted == PhysicalIdentityInsertResult::AlreadyPresent)
      return finishLeasedCandidate(task, false);
    HashResult hashed;
    hashed.valid = true;
    hashed.task = task;
    hashed.hash = cloud.sha256;
    hashed.width = cloud.width;
    hashed.height = cloud.height;
    return processHashedResult(hashed);
  }
  if (validation.status == CandidateValidationStatus::Cancelled)
  {
    result.cancelled = true;
    beginCancellationMode();
    closeTraversalQueues();
    return true;
  }
  if (!validation.errorMessage.isEmpty())
  {
    result.errorMessage = validation.errorMessage;
    return false;
  }
  if (validation.status == CandidateValidationStatus::AuthorizationInvalidated)
  {
    result.errorMessage =
      QStringLiteral("Scope authorization changed during candidate validation.");
    return false;
  }
  if (validation.status == CandidateValidationStatus::Unreadable)
  {
    result.skippedUnreadableFiles += 1;
    if (!stageSkippedFileRecord(
          validation.task.path,
          validation.task.pathKey,
          validation.task.mediaType,
          CandidateSkipReason::Unreadable))
    {
      return false;
    }
    return finishLeasedCandidate(validation.task, true);
  }
  if (
    validation.status != CandidateValidationStatus::Valid || !validation.validated
    || !validation.validated->authorizedPath.has_value())
  {
    result.errorMessage = QStringLiteral("Candidate validation returned an invalid result.");
    return false;
  }

  const std::shared_ptr<ValidatedCandidate> validated = std::move(validation.validated);
  const HashTask& task = validated->task;
  if (result.validatedCandidates < std::numeric_limits<qint64>::max())
  {
    ++result.validatedCandidates;
  }
  // Same-identity results are handled in admission order below, whatever order the native calls
  // finish in. Only an alias that validated may claim the identity: the path preferred at discovery
  // can disappear before validation, and it must not hide a later alias that is still accessible.
  const PhysicalIdentityInsertResult identityInsert =
    physicalIdentitySet.insert(task.identity, &physicalIdentitySetError);
  if (identityInsert == PhysicalIdentityInsertResult::Error)
  {
    result.errorMessage = physicalIdentitySetError;
    observePhysicalIdentitySetUsage();
    return false;
  }
  const bool suppressPhysicalAlias =
    identityInsert == PhysicalIdentityInsertResult::AlreadyPresent;
  if (suppressPhysicalAlias)
  {
    if (operationResources != nullptr && operationResources->deferRollingTailCommit)
    {
      qCWarning(dedup::diagnostics::scan).noquote()
        << QStringLiteral("Prepared rolling slot %1 suppressed duplicate physical identity for %2.")
             .arg(operationResources->rollingHeadSlotSequence)
             .arg(task.path);
    }
    return finishLeasedCandidate(task, false);
  }

  if (validated->unchangedAndReusable)
  {
    if (result.reusedHashes < std::numeric_limits<qint64>::max())
    {
      ++result.reusedHashes;
    }
    const CachedFileEntry& cached = validated->cached;
    if (!upsertFileRecord(
          task.path,
          task.pathKey,
          cached.hash,
          task.sizeBytes,
          task.mediaType,
          cached.width,
          cached.height,
          task.createdMs,
          task.modifiedMs,
          task.accessedMs,
          task.oldestMs,
          task.newestMs,
          task.identity))
    {
      return false;
    }
    if (!finishLeasedCandidate(task, false))
    {
      return false;
    }
    // Take one completed hash here so a burst of them doesn't delay the producer's next validation
    // admission. Finalization and pressure boundaries still drain everything.
    if (!drainCompletedHashTasksBounded(false, 1))
    {
      return false;
    }
    return drainPendingHashCandidates(false);
  }

  if (!drainPendingHashCandidates(false))
  {
    return false;
  }
  if (result.cancelled)
  {
    return true;
  }
  if (inFlightHashTasks.size() >= maxInFlightHashTasks)
  {
    if (pendingHashCapacity > 0
        && pendingHashCandidates.size() >= static_cast<std::size_t>(pendingHashCapacity)
        && !drainPendingHashCandidates(true))
    {
      return false;
    }
    if (result.cancelled)
    {
      return true;
    }
    if (inFlightHashTasks.size() >= maxInFlightHashTasks)
    {
      pendingHashCandidates.push_back(std::move(validated));
      return true;
    }
  }
  if (!enqueueHashTask(validated))
  {
    return result.cancelled;
  }
  return drainCompletedHashTasksBounded(false, 1);
}

QByteArray PipelineSlotRunner::observePathologicalVolume(const int scopeIndex, const dedup::WorkScheduler::MetadataAdmissionSnapshot* admissionSnapshot)
{
  const std::vector<dedup::AuthorizedScope>& authorizedScopes =
    authorizationSnapshot->authorizedScopes();
  if (scopeIndex < 0 || scopeIndex >= scanScopes.size())
  {
    return QByteArray{};
  }
  const qsizetype deviceSlot = scanVolumePlan.deviceSlotForScope(scopeIndex);
  // Reuse the snapshot the feeder may have just taken for this candidate's credit decision, but
  // only for the same device. Callers without one query the scheduler here.
  const dedup::WorkScheduler::MetadataAdmissionSnapshot device =
    admissionSnapshot != nullptr
      ? *admissionSnapshot
      : workScheduler->metadataAdmissionSnapshot(deviceSlot);
  if (!device.valid || !device.metadataValidationPathological)
  {
    return QByteArray{};
  }
  const QByteArray volumeKey = dedup::volumeSerialBytes(
    authorizedScopes.at(scopeIndex).identity().volumeSerial);
  runtimeDeferredVolumeKeys.insert(volumeKey);
  if (operationResources != nullptr)
  {
    operationResources->rollingSlowVolumePressure = true;
  }
  return volumeKey;
}

bool PipelineSlotRunner::drainIdentityAdmissionQueue(const QByteArray& identityKey)
{
  const std::vector<dedup::AuthorizedScope>& authorizedScopes =
    authorizationSnapshot->authorizedScopes();
  auto queueIt = pendingIdentityAdmissions.find(identityKey);
  if (queueIt == pendingIdentityAdmissions.end())
  {
    return true;
  }
  while (!queueIt.value().empty())
  {
    const qint64 sequence = queueIt.value().front();
    auto completionIt = completedIdentityValidations.find(sequence);
    if (completionIt == completedIdentityValidations.end())
    {
      break;
    }
    CandidateValidationResult ready = std::move(completionIt.value());
    completedIdentityValidations.erase(completionIt);
    queueIt.value().pop_front();
    // An earlier candidate can mark the volume as pathological while this alias is already buffered
    // behind the same identity. The normal path checks for deferred volumes before queueing, but
    // discardIdentityAdmission() drains the successor straight to here, so check the scope's volume
    // again. Without that, a hard-link alias could be accepted after its volume went back to the
    // saved frontier.
    // Don't call discardIdentityAdmission() again while queueIt is live: the front entry is already
    // removed.
    if (!runtimeDeferredVolumeKeys.isEmpty()
        && ready.task.sourceScopeIndex >= 0
        && ready.task.sourceScopeIndex < scanScopes.size())
    {
      const QByteArray readyVolumeKey = dedup::volumeSerialBytes(
        authorizedScopes.at(ready.task.sourceScopeIndex).identity().volumeSerial);
      if (!readyVolumeKey.isEmpty() && runtimeDeferredVolumeKeys.contains(readyVolumeKey))
      {
        if (preparedWorkGate)
        {
          preparedWorkGate->notePreparedNativeCohortUnknown();
        }
        if (ready.task.durableJobId > 0)
        {
          runtimeDeferredJobIds[readyVolumeKey].insert(ready.task.durableJobId);
        }
        continue;
      }
    }
    if (!processValidatedCandidate(std::move(ready)))
    {
      return false;
    }
    if (result.cancelled)
    {
      break;
    }
  }
  if (queueIt.value().empty())
  {
    pendingIdentityAdmissions.erase(queueIt);
  }
  return true;
}

bool PipelineSlotRunner::processValidationInIdentityAdmissionOrder(CandidateValidationResult&& validation)
{
    const qint64 sequence = validation.task.identityAdmissionSequence;
    const QByteArray identityKey = binaryPhysicalIdentityKey(validation.task.identity);
    if (sequence < 0 || identityKey.isEmpty())
    {
      return processValidatedCandidate(std::move(validation));
    }
    auto queueIt = pendingIdentityAdmissions.find(identityKey);
    if (queueIt == pendingIdentityAdmissions.end())
    {
      // A canonical sibling finished before this alias was admitted. The identity set on disk still
      // decides the outcome.
      return processValidatedCandidate(std::move(validation));
    }
    if (completedIdentityValidations.contains(sequence))
    {
      result.errorMessage =
        QStringLiteral("Candidate validation completed twice for one admission sequence.");
      return false;
    }
    if (request.observeBufferedIdentityValidationForTesting
        && !queueIt.value().empty() && queueIt.value().front() != sequence)
    {
      request.observeBufferedIdentityValidationForTesting(validation.task.path);
    }
    completedIdentityValidations.insert(sequence, std::move(validation));
    return drainIdentityAdmissionQueue(identityKey);
}

bool PipelineSlotRunner::discardIdentityAdmission(const HashTask& task)
{
  const qint64 sequence = task.identityAdmissionSequence;
  const QByteArray identityKey = binaryPhysicalIdentityKey(task.identity);
  if (sequence < 0 || identityKey.isEmpty())
  {
    return true;
  }
  auto queueIt = pendingIdentityAdmissions.find(identityKey);
  if (queueIt == pendingIdentityAdmissions.end())
  {
    return true;
  }
  auto& queue = queueIt.value();
  const auto sequenceIt = std::find(queue.begin(), queue.end(), sequence);
  if (sequenceIt != queue.end())
  {
    queue.erase(sequenceIt);
  }
  completedIdentityValidations.remove(sequence);
  if (queue.empty())
  {
    pendingIdentityAdmissions.erase(queueIt);
    return true;
  }
  return drainIdentityAdmissionQueue(identityKey);
}

void PipelineSlotRunner::cancelAllNativeValidations() noexcept
{
  parentProofCache->clear();
  for (const InFlightCandidateValidation& validation : inFlightCandidateValidations)
  {
    if (validation.nativeCancellation)
    {
      validation.nativeCancellation->requestCancellation();
    }
  }
}

void PipelineSlotRunner::deferOverdueNativeValidations()
{
  constexpr auto kNativeValidationDeadline = 60s;
  constexpr std::uint64_t kMinimumCompletedSamples = 16U;
  QHash<qsizetype, std::uint64_t> completedSamplesByDevice;
  for (const InFlightCandidateValidation& validation : inFlightCandidateValidations)
  {
    if (completedSamplesByDevice.contains(validation.deviceSlot))
    {
      continue;
    }
    const dedup::WorkScheduler::MetadataAdmissionSnapshot device =
      workScheduler->metadataAdmissionSnapshot(validation.deviceSlot);
    completedSamplesByDevice.insert(
      validation.deviceSlot, device.valid ? device.completedMetadataValidations : 0U);
  }

  QSet<QByteArray> newlyDeferred;
  for (const InFlightCandidateValidation& validation : inFlightCandidateValidations)
  {
    if (
      validation.cloudBacked || validation.future.isFinished() || validation.volumeKey.isEmpty()
      || runtimeDeferredVolumeKeys.contains(validation.volumeKey)
      || !validation.nativeCancellation
      || validation.nativeCancellation->runningFor() < kNativeValidationDeadline
      || completedSamplesByDevice.value(validation.deviceSlot, 0U)
           < kMinimumCompletedSamples)
    {
      continue;
    }
    newlyDeferred.insert(validation.volumeKey);
  }

  for (const QByteArray& volumeKey : std::as_const(newlyDeferred))
  {
    runtimeDeferredVolumeKeys.insert(volumeKey);
    if (operationResources != nullptr)
    {
      operationResources->rollingSlowVolumePressure = true;
    }
    qCWarning(
      dedup::diagnostics::scan,
      "Deferring volume after a native metadata validation exceeded 60 seconds; healthy "
      "volumes will continue");
    for (const InFlightCandidateValidation& validation : inFlightCandidateValidations)
    {
      if (validation.volumeKey != volumeKey)
      {
        continue;
      }
      if (validation.durableJobId > 0)
      {
        runtimeDeferredJobIds[volumeKey].insert(validation.durableJobId);
      }
      if (validation.nativeCancellation)
      {
        validation.nativeCancellation->requestCancellation();
      }
    }
  }
}

bool PipelineSlotRunner::drainCompletedCandidateValidationsBounded(const bool waitForAtLeastOne, const qsizetype maximumCompletions)
{
  if (maximumCompletions <= 0)
  {
    return true;
  }
  [[maybe_unused]] auto feederPhase = preparedFeederPhaseScope(
    RollingPreparedFeederPhase::RetireResult);
  qsizetype completed = 0;
  // Retired validations return the descriptors and handles the native
  // admission actor may be waiting for.
  const auto wakeAdmission = qScopeGuard([&]() {
    if (completed > 0)
    {
      durableDiscoveryProducerOwner->notifyNativeAdmissionWake();
    }
  });
  while (true)
  {
    if (!pauseBeforeCompletionDrain())
    {
      return false;
    }
    deferOverdueNativeValidations();
    const std::uint64_t completionGeneration = completionPulse->generation();
    int finishedIndex = -1;
    for (int index = 0; index < inFlightCandidateValidations.size(); ++index)
    {
      // Take the oldest finished validation even if an earlier native call on the same device is
      // still running. Publication is FIFO at the slot boundary anyway. Forcing per-device order
      // here would hold every finished result behind one slow filesystem call and could leave the
      // scheduler and writer idle with one blocked entry per volume.
      if (inFlightCandidateValidations.at(index).future.isFinished())
      {
        finishedIndex = index;
        break;
      }
    }

    if (finishedIndex >= 0)
    {
      // Use the volume identity captured at admission. The scheduler's snapshot may turn clean
      // while this validation is in flight, but a volume deferred by an earlier candidate stays
      // deferred until the next scan.
      const QByteArray validationVolumeKey =
        inFlightCandidateValidations.at(finishedIndex).volumeKey;
      CandidateValidationResult validation =
        inFlightCandidateValidations.at(finishedIndex).future.result();
      inFlightCandidateValidations.removeAt(finishedIndex);
      ++completed;
      const bool reachedCompletionLimit =
        waitForAtLeastOne || completed >= maximumCompletions;
      // Decide on volume deferral before reporting this candidate's native work as retired. A fresh
      // scheduler snapshot can cross the pathological threshold and defer a reusable result, and
      // Head could otherwise finish its commit before the later check in processCandidate.
      const QByteArray pathologicalVolumeKey =
        observePathologicalVolume(validation.task.sourceScopeIndex);
      const QByteArray deferredVolumeKey =
        !validationVolumeKey.isEmpty() ? validationVolumeKey : pathologicalVolumeKey;
      const bool deferredVolume =
        !deferredVolumeKey.isEmpty()
        && runtimeDeferredVolumeKeys.contains(deferredVolumeKey);
      if (request.observeRollingSlotValidationRetiredForTesting
          && operationResources != nullptr
          && operationResources->rollingHeadSlotSequence > 0)
      {
        request.observeRollingSlotValidationRetiredForTesting(
          operationResources->rollingHeadSlotSequence, validation.task.path);
      }
      if (preparedWorkGate)
      {
        // Only a valid, reusable result that isn't cancelled or deferred can prove the native work
        // ran out. Anything else may still leave cleanup, retry or hash work, so mark the cohort
        // unknown before publishing the native-retired count. The mark on the enqueue side covers
        // paths that defer the hash decision further.
        const bool nativeOnlyResultEligible =
          validation.status == CandidateValidationStatus::Valid
          && validation.errorMessage.isEmpty() && validation.validated
          && validation.validated->authorizedPath.has_value()
          && validation.validated->unchangedAndReusable && !result.cancelled
          && !cancellationRequested() && !deferredVolume;
        if (!nativeOnlyResultEligible)
        {
          preparedWorkGate->notePreparedNativeCohortUnknown();
        }
        // Count only candidates that started native validation. Queued cancellations and hash-only
        // work don't belong here.
        if (validation.nativeValidationStarted)
        {
          preparedWorkGate->notePreparedNativeRetired();
        }
      }
      if (deferredVolume)
      {
        if (preparedWorkGate)
        {
          preparedWorkGate->notePreparedNativeCohortUnknown();
        }
        // The call that exposed the slow volume finished, but work admitted behind it has to stay
        // saved and retryable. Dropping the result releases its handles without accepting or
        // rejecting the frontier job.
        if (validation.task.durableJobId > 0)
        {
          runtimeDeferredJobIds[deferredVolumeKey].insert(
            validation.task.durableJobId);
        }
        if (!discardIdentityAdmission(validation.task))
        {
          return false;
        }
        // A dropped deferred-volume result doesn't satisfy callers waiting for one usable
        // completion. Stop only at the explicit limit, otherwise keep looking for healthy sibling
        // work.
        if (completed >= maximumCompletions)
        {
          return true;
        }
        continue;
      }
      if (
        !result.cancelled
        && !processValidationInIdentityAdmissionOrder(std::move(validation)))
      {
        return false;
      }
      if (reachedCompletionLimit)
      {
        return true;
      }
      continue;
    }
    if (!waitForAtLeastOne || inFlightCandidateValidations.isEmpty())
    {
      return true;
    }
    if (cancellationRequested())
    {
      result.cancelled = true;
      beginCancellationMode();
      cancelAllNativeValidations();
    }
    if (!drainCompletedHashTasks(false))
    {
      return false;
    }
    if (!drainPendingHashCandidates(false))
    {
      return false;
    }
    if (advanceDiscoveryWhileWaiting && !advanceDiscoveryWhileWaiting())
    {
      return false;
    }
    completionPulse->waitForChange(completionGeneration);
  }
}

bool PipelineSlotRunner::drainCompletedCandidateValidations(const bool waitForAtLeastOne)
{
  return drainCompletedCandidateValidationsBounded(
    waitForAtLeastOne, std::numeric_limits<qsizetype>::max());
}

bool PipelineSlotRunner::drainInFlightCandidateWork()
{
  while (!inFlightCandidateValidations.isEmpty() || !pendingHashCandidates.empty())
  {
    if (!drainCompletedCandidateValidations(true))
    {
      return false;
    }
    if (!drainPendingHashCandidates(true))
    {
      return false;
    }
    if (result.cancelled)
    {
      break;
    }
  }
  while (!inFlightHashTasks.isEmpty())
  {
    if (!drainCompletedHashTasks(true))
    {
      return false;
    }
  }
  if (
    !result.cancelled
    && (!pendingIdentityAdmissions.isEmpty() || !completedIdentityValidations.isEmpty()))
  {
    result.errorMessage =
      QStringLiteral("Candidate identity admission order did not settle at the slot boundary.");
    return false;
  }
  return true;
}

bool PipelineSlotRunner::retireCleanupLookaheadSlot()
{
  while (
    !inFlightCandidateValidations.isEmpty() || !inFlightHashTasks.isEmpty()
    || !pendingHashCandidates.empty())
  {
    const qsizetype before =
      inFlightCandidateValidations.size() + inFlightHashTasks.size()
      + static_cast<qsizetype>(pendingHashCandidates.size());
    const std::uint64_t completionGeneration = completionPulse->generation();
    if (!drainCompletedCandidateValidations(false) || !drainCompletedHashTasks(false))
    {
      return false;
    }
    if (!drainPendingHashCandidates(false))
    {
      return false;
    }
    if (result.cancelled)
    {
      return true;
    }
    const qsizetype after =
      inFlightCandidateValidations.size() + inFlightHashTasks.size()
      + static_cast<qsizetype>(pendingHashCandidates.size());
    if (after < before)
    {
      return true;
    }
    if (cancellationRequested())
    {
      result.cancelled = true;
      beginCancellationMode();
      return true;
    }
    completionPulse->waitForChange(completionGeneration);
  }
  return true;
}

std::uint64_t PipelineSlotRunner::metadataQueueAvailableCredits(const qsizetype deviceSlot, dedup::WorkScheduler::MetadataAdmissionSnapshot* snapshotOut)
{
  if (deviceSlot < 0)
  {
    result.errorMessage = QStringLiteral(
      "Candidate validation has no scheduler device binding.");
    return 0;
  }
  if (maxInFlightCandidateValidations <= 0)
  {
    result.errorMessage = QStringLiteral(
      "Candidate validation has no available scheduler capacity.");
    return 0;
  }
  const dedup::WorkScheduler::MetadataAdmissionSnapshot device =
    workScheduler->metadataAdmissionSnapshot(deviceSlot);
  if (!device.valid)
  {
    result.errorMessage = QStringLiteral(
      "Candidate validation scheduler device binding is unavailable.");
    return 0;
  }
  if (snapshotOut != nullptr)
  {
    *snapshotOut = device;
  }
  // Keep about two seconds of measured work ready, within the slot's future/descriptor window.
  // Until there is a usable rate, queue four candidates per active validator. That absorbs uneven
  // native open times without overproducing.
  const std::uint64_t minimumQueue =
    std::max<std::uint64_t>(4U, 4ULL * device.metadataValidationLimit);
  const std::uint64_t measuredQueue =
    device.metadataValidationThroughputPerSecond > std::numeric_limits<std::uint64_t>::max() / 2U
      ? std::numeric_limits<std::uint64_t>::max()
      : 2ULL * device.metadataValidationThroughputPerSecond;
  const std::uint64_t queueLimit = std::min<std::uint64_t>(
    static_cast<std::uint64_t>(maxInFlightCandidateValidations),
    std::max(minimumQueue, measuredQueue));
  return device.queuedMetadataValidations < queueLimit
           ? queueLimit - device.queuedMetadataValidations
           : 0;
}

bool PipelineSlotRunner::metadataQueueHasCredit(const qsizetype deviceSlot, dedup::WorkScheduler::MetadataAdmissionSnapshot* snapshotOut)
{
  return metadataQueueAvailableCredits(deviceSlot, snapshotOut) != 0;
}

bool PipelineSlotRunner::waitForMetadataCredit(const QVector<DiscoveredCandidate>& blockedCandidates)
{
  unsigned backoffMs = 2U;
  constexpr unsigned kMaximumBackoffMs = 100U;
  while (!blockedCandidates.isEmpty())
  {
    if (cancellationRequested())
    {
      result.cancelled = true;
      beginCancellationMode();
      return false;
    }

    for (const DiscoveredCandidate& blockedCandidate : blockedCandidates)
    {
      const qsizetype deviceSlot =
        cleanupDeviceSlotsByScope.value(blockedCandidate.sourceScopeIndex, -1);
      if (metadataQueueHasCredit(deviceSlot))
      {
        metadataCreditWaitReason = dedup::ScanWaitReason::None;
        metadataCreditWaitDetail.clear();
        return true;
      }
      if (!result.errorMessage.isEmpty())
      {
        return false;
      }
    }

    metadataCreditWaitReason = dedup::ScanWaitReason::CandidateBackpressure;
    metadataCreditWaitDetail = QStringLiteral(
      "Waiting for metadata validation capacity on a shared device queue.");

    // Finish our own work before sleeping. A completion can free a shared scheduler credit right
    // away.
    if (!inFlightCandidateValidations.isEmpty())
    {
      if (!drainCompletedCandidateValidations(true))
      {
        return false;
      }
      continue;
    }
    if (!inFlightHashTasks.isEmpty())
    {
      if (!drainCompletedHashTasks(true))
      {
        return false;
      }
      continue;
    }

    if (!waitIfPaused(result.processed, result.total))
    {
      if (cancellationRequested())
      {
        result.cancelled = true;
        beginCancellationMode();
      }
      return false;
    }
    QThread::msleep(static_cast<unsigned long>(backoffMs));
    backoffMs = std::min(kMaximumBackoffMs, backoffMs * 2U);
  }
  metadataCreditWaitReason = dedup::ScanWaitReason::None;
  metadataCreditWaitDetail.clear();
  return true;
}

bool PipelineSlotRunner::enqueueCandidateValidation(CandidateValidationTask validationTask, dedup::WorkScheduler::DescriptorLease* replayDescriptorLease)
{
  const std::vector<dedup::AuthorizedScope>& authorizedScopes =
    authorizationSnapshot->authorizedScopes();
  const auto observePreparedSchedulerState = makePreparedSchedulerStateObserver();
  if (validationTask.task.cloudBacked)
  {
    validationTask.task.cloudAttemptToken = QUuid::createUuid().toString(QUuid::Id128);
    const auto started = writeCoordinator->submit(
      [sessionId = durableSession.sessionId, jobId = validationTask.task.durableJobId,
       token = validationTask.task.cloudAttemptToken.toUtf8()](QSqlDatabase& database) {
        QString error;
        const bool ok = dedup::DurableScanState::beginCloudAttempt(
          database, dedup::CloudWorkKind::File, sessionId, jobId, token, &error);
        return std::pair{ok, error};
      }).get();
    if (!started.first)
    {
      result.errorMessage = started.second.isEmpty()
        ? QStringLiteral("The cloud candidate lease is no longer current.") : started.second;
      return false;
    }
  }
  const HashTask task = validationTask.task;
  const qsizetype deviceSlot = cleanupDeviceSlotsByScope.value(task.sourceScopeIndex, -1);
  if (deviceSlot < 0)
  {
    result.errorMessage = QStringLiteral("Candidate validation has no scheduler device binding.");
    return false;
  }
  const qsizetype handleReservation = coherentHashHandleReservation(
    *authorizationSnapshot, task.sourceScopeIndex, task.relativePath);
  if (!handleReservationCanFit(handleReservation, 0))
  {
    handleAdmissionFailed.store(true, std::memory_order_release);
    result.errorMessage = QStringLiteral(
      "Candidate native-handle reservation exceeds the operation budget; publication was "
      "denied.");
    return false;
  }
  while (!validationTask.handleReservation)
  {
    const std::uint64_t completionGeneration = completionPulse->generation();
    dedup::OperationHandleBudget::AcquireResult admission =
      discoveryHandleGate->tryAcquireCandidate(
        operationHandleBudget,
        handleReservation,
        &validationTask.candidateAdmissionToken);
    if (admission)
    {
      validationTask.handleReservation = std::move(admission.lease);
      break;
    }
    if (admission.outcome != dedup::OperationHandleBudget::AcquireOutcome::WouldBlock)
    {
      if (
        admission.outcome == dedup::OperationHandleBudget::AcquireOutcome::Cancelled
        || cancellationRequested())
      {
        result.cancelled = true;
        beginCancellationMode();
        return false;
      }
      handleAdmissionFailed.store(true, std::memory_order_release);
      result.errorMessage = QStringLiteral("Candidate native-handle admission failed (%1).")
                              .arg(static_cast<int>(admission.outcome));
      return false;
    }
    if (cancellationRequested())
    {
      result.cancelled = true;
      beginCancellationMode();
      return false;
    }

    // A failed handle reservation may be temporary and caused by parent proofs this slot still
    // holds. Drain the ready validations first: each can release its proof alias, and the next
    // candidate can then reuse the cached proof. Evict the cache only if admission is still blocked
    // after that. Evicting first turns serial content-complete validation into a cache miss on
    // every candidate.
    if (!drainCompletedCandidateValidations(false)
        || !drainCompletedHashTasks(false)
        || !drainPendingHashCandidates(false))
    {
      return false;
    }
    if (result.cancelled)
    {
      return false;
    }
    // The drain may have released the lease that kept this reservation from fitting. Check right
    // away, while the parent-proof cache is still there.
    DurableDiscoveryHandleAdmissionGate::CandidateBlockReason postDrainBlockReason =
      DurableDiscoveryHandleAdmissionGate::CandidateBlockReason::None;
    dedup::OperationHandleBudget::AcquireResult postDrainAdmission =
      discoveryHandleGate->tryAcquireCandidate(
        operationHandleBudget,
        handleReservation,
        &validationTask.candidateAdmissionToken,
        &postDrainBlockReason);
    if (postDrainAdmission)
    {
      validationTask.handleReservation = std::move(postDrainAdmission.lease);
      break;
    }
    if (postDrainAdmission.outcome != dedup::OperationHandleBudget::AcquireOutcome::WouldBlock)
    {
      if (
        postDrainAdmission.outcome == dedup::OperationHandleBudget::AcquireOutcome::Cancelled
        || cancellationRequested())
      {
        result.cancelled = true;
        beginCancellationMode();
        return false;
      }
      handleAdmissionFailed.store(true, std::memory_order_release);
      result.errorMessage = QStringLiteral("Candidate native-handle admission failed (%1).")
                              .arg(static_cast<int>(postDrainAdmission.outcome));
      return false;
    }
    const ParentDirectoryProofCache::Snapshot proofsAfterDrain =
      parentProofCache->snapshot();
    const dedup::OperationHandleBudget::Telemetry telemetry =
      operationHandleBudget->telemetry();
    const qsizetype availableHandles =
      qMax<qsizetype>(0, telemetry.limit - telemetry.liveHandles);
    const bool physicalCapacityBlocked = handleReservation > availableHandles;
    const qsizetype handlesNeeded =
      physicalCapacityBlocked ? handleReservation - availableHandles : 0;
    const bool producerWorkPending =
      durableDiscoveryProducerOwner != nullptr
      && durableDiscoveryProducerOwner->hasPendingWork();
    const bool activeValidationWork =
      !inFlightCandidateValidations.isEmpty()
      || !inFlightHashTasks.isEmpty()
      || !pendingHashCandidates.empty();
    bool parentProofCacheCleared = false;
    if (
      physicalCapacityBlocked
      && proofsAfterDrain.entries > 0
      && proofsAfterDrain.retainedHandles >= handlesNeeded
      && (!activeValidationWork || producerWorkPending))
    {
      parentProofCache->clear();
      parentProofCacheCleared = true;
    }
    if (producerWorkPending)
    {
      // Producer retries belong to this coordinator, including a lease still queued on the writer.
      // Headroom can block a candidate before that lease reports how many native handles it needs.
      // Advance the pump here, because the validator we would wait for may itself be blocked until
      // discovery moves.
      if (advanceDiscoveryWhileWaiting && !advanceDiscoveryWhileWaiting())
      {
        return false;
      }
      if (result.cancelled || cancellationRequested())
      {
        result.cancelled = true;
        beginCancellationMode();
        return false;
      }
      QThread::msleep(2);
      continue;
    }
    if (parentProofCacheCleared)
    {
      continue;
    }
    if (
      (postDrainBlockReason
        == DurableDiscoveryHandleAdmissionGate::CandidateBlockReason::ProducerDemand
      || postDrainBlockReason
        == DurableDiscoveryHandleAdmissionGate::CandidateBlockReason::ProducerHeadroom
      || (!physicalCapacityBlocked
          && postDrainBlockReason
            == DurableDiscoveryHandleAdmissionGate::CandidateBlockReason::PhysicalBudget))
      && activeValidationWork)
    {
      if (!waitIfPaused(result.processed, result.total))
      {
        if (cancellationRequested())
        {
          result.cancelled = true;
          beginCancellationMode();
        }
        return false;
      }
      if (cancellationRequested())
      {
        result.cancelled = true;
        beginCancellationMode();
        return false;
      }
      completionPulse->waitForChange(completionGeneration);
      continue;
    }
    if (inFlightCandidateValidations.isEmpty()
        && inFlightHashTasks.isEmpty()
        && pendingHashCandidates.empty())
    {
      if (
        durableDiscoveryProducerOwner != nullptr
        && !durableDiscoveryProducerOwner->hasPendingWork())
      {
        // A dormant continuation may have been the only owner of the producer reservation. Retry
        // once if clearing it changed the gate. If it was already clear, retrying the same
        // impossible admission would spin forever.
        if (discoveryHandleGate->clear())
        {
          continue;
        }
      }
      if (
        durableDiscoveryProducerOwner != nullptr
        && durableDiscoveryProducerOwner->hasPendingWork())
      {
        if (advanceDiscoveryWhileWaiting && !advanceDiscoveryWhileWaiting())
        {
          return false;
        }
        if (result.cancelled || cancellationRequested())
        {
          result.cancelled = true;
          beginCancellationMode();
          return false;
        }
        QThread::msleep(2);
        continue;
      }
      // The operation may still hold a finished discovery walk while its completion transaction
      // drains. Give that producer one chance to release its native handles before deciding this
      // candidate can never be admitted.
      if (
        durableDiscoveryProducerOwner != nullptr
        && durableDiscoveryProducerOwner->releaseDormantNativeHandles())
      {
        continue;
      }
      const dedup::OperationHandleBudget::Telemetry terminalTelemetry =
        operationHandleBudget->telemetry();
      handleAdmissionFailed.store(true, std::memory_order_release);
      result.errorMessage = QStringLiteral(
                              "Candidate native-handle admission cannot make progress: "
                               "reservation %1, live %2, limit %3.")
                               .arg(handleReservation)
                               .arg(terminalTelemetry.liveHandles)
                               .arg(terminalTelemetry.limit);
      return false;
    }
    if (!waitIfPaused(result.processed, result.total))
    {
      if (cancellationRequested())
      {
        result.cancelled = true;
        beginCancellationMode();
      }
      return false;
    }
    if (cancellationRequested())
    {
      result.cancelled = true;
      beginCancellationMode();
      return false;
    }
    completionPulse->waitForChange(completionGeneration);
  }
  const std::atomic_bool* cancelPtr = operationCancelPtr;
  const auto beforeCandidateContentOpen = request.beforeCandidateContentOpen;
  const auto beforeRollingSlotCandidateContentOpen =
    request.beforeRollingSlotCandidateContentOpenForTesting;
  const auto observeRollingSlotNativeValidation =
    request.observeRollingSlotNativeValidationForTesting;
  const auto observeRollingSlotValidationExecution =
    request.observeRollingSlotValidationExecutionForTesting;
  const qint64 rollingSlotSequence =
    operationResources != nullptr ? operationResources->rollingHeadSlotSequence : 0;
  const auto queuedAt = SteadyClock::now();
  auto completion = std::make_shared<CandidateValidationPromiseCompletion>(task, completionPulse);
  auto nativeCancellation = std::make_shared<CandidateNativeCancellation>();
  const QFuture<CandidateValidationResult> future = completion->future();
  const std::uint64_t queuedDescriptorBytes = candidateValidationDescriptorBytes(validationTask);
  dedup::WorkScheduler::TaskRequest schedulerRequest{
    .scopeIndex = task.sourceScopeIndex,
    .taskGroupId = schedulerTaskGroupId,
    .workload = dedup::ResourceGovernor::WorkloadClass::HashRead,
    .queuedDescriptorBytes = queuedDescriptorBytes,
    .outstandingReadBufferBytes = task.cloudBacked ? 2U * 1024U * 1024U : 0U,
    .stopToken = schedulerStopSource.get_token(),
    .needsContentReader = false,
  };
  dedup::WorkScheduler::Task scheduledTask =
    [validationTask = std::move(validationTask),
     task,
     cloudWorkerOverride = request.cloudWorkerOverrideForTesting,
     cloudExclusions = normalizedExcludedScopePrefixes,
     cloudScope = scanScopes.value(task.sourceScopeIndex),
     cancelPtr,
     completion,
     nativeCancellation,
     authorizationSnapshot = this->authorizationSnapshot,
     beforeCandidateContentOpen,
     beforeRollingSlotCandidateContentOpen,
     observeRollingSlotNativeValidation,
     observeRollingSlotValidationExecution,
     rollingSlotSequence,
     queuedAt,
     operationHandleBudget = this->operationHandleBudget,
     parentProofCache = this->parentProofCache,
     validationStageMetrics = this->validationStageMetrics,
     preparedWorkGate = this->preparedWorkGate,
     beforePreparedWorkStart = this->beforePreparedWorkStart,
     observePreparedSchedulerState,
     deviceSlot,
     &activeValidationWorkerCount = this->activeValidationWorkerCount](dedup::ResourceGovernor::Permit) mutable {
      activeValidationWorkerCount.fetch_add(1, std::memory_order_relaxed);
      const auto activeWorkerGuard = qScopeGuard([&activeValidationWorkerCount]() {
        activeValidationWorkerCount.fetch_sub(1, std::memory_order_relaxed);
      });
      CandidateValidationStageMetrics::record(
        validationStageMetrics->schedulerQueueWait,
        qMax<qint64>(
          0,
          std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now() - queuedAt)
            .count()));
      nativeCancellation->attachCurrentWorker();
      CandidateValidationResult validation;
      validation.task = task;
      const auto complete = [&]() {
        nativeCancellation->detachCurrentWorker();
        completion->complete(std::move(validation));
      };
      if (
        nativeCancellation->cancellationRequested()
        || (cancelPtr != nullptr && cancelPtr->load(std::memory_order_acquire)))
      {
        validation.status = CandidateValidationStatus::Cancelled;
        complete();
        return;
      }
      // This notification must not hold up validation. The native fault/hold hook below runs after
      // readiness, so its delay can't keep Head from reaching its writer boundary.
      if (observeRollingSlotValidationExecution && rollingSlotSequence > 0)
      {
        observeRollingSlotValidationExecution(rollingSlotSequence);
      }
      bool publishesPreparedReadiness = false;
      if (preparedWorkGate)
      {
        publishesPreparedReadiness = preparedWorkGate->claimPreparedReadinessHook();
        if (publishesPreparedReadiness && beforePreparedWorkStart)
        {
          beforePreparedWorkStart();
        }
        if (!preparedWorkGate->notePreparedWorkStarted(publishesPreparedReadiness))
        {
          validation.status = CandidateValidationStatus::Cancelled;
          complete();
          return;
        }
        observePreparedSchedulerState(deviceSlot);
        if (publishesPreparedReadiness)
        {
          qCInfo(dedup::diagnostics::scan).noquote()
            << QStringLiteral(
                 "rolling_prepared_validation_admitted slot=%1 basis=execution")
                 .arg(rollingSlotSequence);
        }
      }
      const auto preparedWorkGuard = qScopeGuard([
        preparedWorkGate,
        observePreparedSchedulerState,
        deviceSlot]() {
        if (preparedWorkGate)
        {
          preparedWorkGate->notePreparedWorkFinished();
          observePreparedSchedulerState(deviceSlot);
        }
      });
      if (preparedWorkGate)
      {
        validation.nativeValidationStarted = true;
        // Counts only native metadata work. Content hashing is tracked by the broader counters
        // below.
        preparedWorkGate->notePreparedNativeStarted();
      }
      if (observeRollingSlotNativeValidation && rollingSlotSequence > 0)
      {
        observeRollingSlotNativeValidation(rollingSlotSequence, task.path);
      }
      if (beforeRollingSlotCandidateContentOpen && rollingSlotSequence > 0)
      {
        beforeRollingSlotCandidateContentOpen(rollingSlotSequence, task.path);
      }
      if (beforeCandidateContentOpen)
      {
        beforeCandidateContentOpen(task.path);
      }
      if (cancelPtr != nullptr && cancelPtr->load(std::memory_order_acquire))
      {
        validation.status = CandidateValidationStatus::Cancelled;
        complete();
        return;
      }
      if (task.cloudBacked)
      {
        const auto cloudRequest = cloudRequestForPath(
          dedup::CloudFileOperation::HydrateAndHashMedia, task.path, task.relativePath,
          task.identity, validationTask.parentIdentityValid
            ? std::optional{task.parentIdentity} : std::nullopt,
          cloudScope, cloudExclusions, task.cloudAttemptToken);
        const auto& root = authorizationSnapshot->authorizedScopes()
                             .at(task.sourceScopeIndex).openedScope();
        validation.cloudResult = cloudWorkerOverride
          ? cloudWorkerOverride(root, cloudRequest, cancelPtr)
          : dedup::CloudFileWorkerClient{}.run(root, cloudRequest, cancelPtr);
        validation.status = CandidateValidationStatus::Valid;
        complete();
        return;
      }
      const qsizetype exactHandleReservation =
        dedup::authorizedPathHandleReservation(task.relativePath);
      dedup::OperationHandleBudget::Lease pathLease =
        validationTask.handleReservation.splitOff(exactHandleReservation);
      if (!pathLease)
      {
        validation.status = CandidateValidationStatus::Error;
        validation.errorMessage = QStringLiteral(
          "Candidate handle reservation could not be split into ownership and headroom.");
        complete();
        return;
      }
      const std::filesystem::path parentRelativePath = task.relativePath.parent_path();
      const bool canUseParentProof = !parentRelativePath.empty();
      std::shared_ptr<dedup::AuthorizedDirectoryProof> directoryProof;
      const auto rootProofStartedAt = SteadyClock::now();
      if (canUseParentProof)
      {
        directoryProof = parentProofCache->find(task.sourceScopeIndex, parentRelativePath);
        if (!directoryProof)
        {
          const qsizetype proofReservation =
            dedup::authorizedPathHandleReservation(parentRelativePath);
          if (proofReservation > 0)
          {
            dedup::OperationHandleBudget::AcquireResult proofAdmission =
              operationHandleBudget->tryAcquire(proofReservation);
            if (proofAdmission)
            {
              auto proof = dedup::openAuthorizedDirectoryProof(
                *authorizationSnapshot,
                task.sourceScopeIndex,
                parentRelativePath,
                std::move(proofAdmission.lease));
              if (proof)
              {
                directoryProof = std::make_shared<dedup::AuthorizedDirectoryProof>(
                  std::move(*proof));
                parentProofCache->insert(
                  task.sourceScopeIndex, parentRelativePath, directoryProof);
              }
              else
              {
                parentProofCache->noteFallback();
              }
            }
            else
            {
              parentProofCache->noteFallback();
            }
          }
          else
          {
            parentProofCache->noteFallback();
          }
        }
      }
      CandidateValidationStageMetrics::record(
        validationStageMetrics->rootProof,
        qMax<qint64>(
          0,
          std::chrono::duration_cast<std::chrono::milliseconds>(
            SteadyClock::now() - rootProofStartedAt)
            .count()));
      const auto authorizedOpenStartedAt = SteadyClock::now();
      std::optional<dedup::AuthorizedPath> openedPath;
      auto openedResult = directoryProof
                            ? dedup::openAuthorizedPathForRead(
                                *authorizationSnapshot,
                                *directoryProof,
                                task.relativePath,
                                std::move(pathLease))
                            : dedup::openAuthorizedPathForRead(
                                *authorizationSnapshot,
                                task.sourceScopeIndex,
                                task.relativePath,
                                std::move(pathLease));
      if (openedResult)
      {
        openedPath.emplace(std::move(*openedResult));
      }
      CandidateValidationStageMetrics::record(
        validationStageMetrics->authorizedOpen,
        qMax<qint64>(
          0,
          std::chrono::duration_cast<std::chrono::milliseconds>(
            SteadyClock::now() - authorizedOpenStartedAt)
            .count()));
      if (!openedPath && directoryProof)
      {
        // A cached proof is only a hint for speed. Evict the one that failed, release the local
        // reference and retry once through the full anchored path with a fresh lease.
        parentProofCache->evict(task.sourceScopeIndex, parentRelativePath, directoryProof);
        directoryProof.reset();
        dedup::OperationHandleBudget::AcquireResult fallbackAdmission =
          operationHandleBudget->tryAcquire(exactHandleReservation);
        if (fallbackAdmission)
        {
          const auto fallbackStartedAt = SteadyClock::now();
          auto fallbackResult = dedup::openAuthorizedPathForRead(
            *authorizationSnapshot,
            task.sourceScopeIndex,
            task.relativePath,
            std::move(fallbackAdmission.lease));
          if (fallbackResult)
          {
            openedPath.emplace(std::move(*fallbackResult));
          }
          CandidateValidationStageMetrics::record(
            validationStageMetrics->authorizedOpen,
            qMax<qint64>(
              0,
              std::chrono::duration_cast<std::chrono::milliseconds>(
                SteadyClock::now() - fallbackStartedAt)
                .count()));
        }
        parentProofCache->noteFallback();
      }
      if (nativeCancellation->cancellationRequested())
      {
        validation.status = CandidateValidationStatus::Cancelled;
        complete();
        return;
      }
      if (!openedPath)
      {
        validation.status = CandidateValidationStatus::Unreadable;
        complete();
        return;
      }
      dedup::AuthorizedPath authorizedPath = std::move(*openedPath);
      const auto identityRevalidationStartedAt = SteadyClock::now();
      const auto identityRevalidationGuard = qScopeGuard([&]() {
        CandidateValidationStageMetrics::record(
          validationStageMetrics->identityRevalidation,
          qMax<qint64>(
            0,
            std::chrono::duration_cast<std::chrono::milliseconds>(
              SteadyClock::now() - identityRevalidationStartedAt)
              .count()));
      });
      const auto discoveredLocator = dedup::parseWindowsAbsoluteLocator(QStringView(task.path));
      if (
        !discoveredLocator
        || discoveredLocator->binaryKey() != authorizedPath.normalizedLocator().binaryKey())
      {
        validation.status = CandidateValidationStatus::Error;
        validation.errorMessage =
          QStringLiteral("Discovered locator did not match its handle-bound authorized path.");
        complete();
        return;
      }
      if (!dedup::authorizedPathMatchesSnapshot(authorizedPath, *authorizationSnapshot))
      {
        validation.status = CandidateValidationStatus::AuthorizationInvalidated;
        complete();
        return;
      }
      if (
        !validationTask.identityValid || !validationTask.parentIdentityValid
        || authorizedPath.openedAncestorIdentities().empty()
        || !dedup::samePhysicalFile(task.identity, authorizedPath.openedIdentity())
        || !dedup::samePhysicalFile(
          task.parentIdentity, authorizedPath.openedAncestorIdentities().back()))
      {
        validation.status = CandidateValidationStatus::Unreadable;
        complete();
        return;
      }
      const dedup::PhysicalIdentityResult currentHandleIdentity =
        dedup::revalidateAuthorizedPathLocator(
          authorizedPath, *authorizationSnapshot, validationTask.handleReservation);
      if (nativeCancellation->cancellationRequested())
      {
        validation.status = CandidateValidationStatus::Cancelled;
        complete();
        return;
      }
      if (
        !currentHandleIdentity
        || !dedup::authorizedPathMatchesSnapshot(authorizedPath, *authorizationSnapshot)
        || !dedup::sameContentSnapshot(authorizedPath.openedIdentity(), *currentHandleIdentity))
      {
        validation.status =
          dedup::authorizedPathMatchesSnapshot(authorizedPath, *authorizationSnapshot)
            ? CandidateValidationStatus::Unreadable
            : CandidateValidationStatus::AuthorizationInvalidated;
        complete();
        return;
      }

      auto validated = std::make_shared<ValidatedCandidate>();
      validated->task = task;
      validated->task.identity = authorizedPath.openedIdentity();
      validated->task.sizeBytes = static_cast<qint64>(qMin<std::uint64_t>(
        validated->task.identity.sizeBytes,
        static_cast<std::uint64_t>(std::numeric_limits<qint64>::max())));
      validated->cached = validationTask.cached;
      const bool cachedSignatureReusable =
        dedup::isSha256Digest(QByteArrayView(validated->cached.hash))
        && isValidMediaTypeValue(static_cast<int>(validated->cached.mediaType));
      validated->unchangedAndReusable =
        validated->cached.exists && cachedSignatureReusable
        && validated->cached.sizeBytes == validated->task.sizeBytes
        && validated->cached.mediaType == validated->task.mediaType
        && validated->cached.createdMs == validated->task.createdMs
        && validated->cached.modifiedMs == validated->task.modifiedMs
        && validated->cached.identityValid
        && dedup::samePhysicalFile(validated->cached.identity, validated->task.identity)
        && validated->cached.identity.changeTime == validated->task.identity.changeTime;
      validated->authorizedPath.emplace(std::move(authorizedPath));
      validated->revalidationHeadroom = std::move(validationTask.handleReservation);
      validated->candidateAdmissionToken = std::move(validationTask.candidateAdmissionToken);
      validated->hashHeadroom = std::move(validationTask.hashHeadroom);
      validation.status = CandidateValidationStatus::Valid;
      validation.task = validated->task;
      validation.validated = std::move(validated);
      complete();
    };
  scheduledTask = reportWorkerException(
    std::move(scheduledTask), [task, completion, nativeCancellation]() mutable {
      nativeCancellation->detachCurrentWorker();
      CandidateValidationResult failed;
      failed.status = CandidateValidationStatus::Error;
      failed.task = std::move(task);
      failed.errorMessage = workerExceptionMessage();
      completion->complete(std::move(failed));
    });
  dedup::WorkScheduler::CancelTask cancelTask = [task, completion]() mutable {
    CandidateValidationResult cancelled;
    cancelled.task = task;
    cancelled.status = CandidateValidationStatus::Cancelled;
    completion->complete(std::move(cancelled));
  };
  if (cancellationRequested())
  {
    result.cancelled = true;
    beginCancellationMode();
    completion->complete(CandidateValidationResult{
      .status = CandidateValidationStatus::Cancelled, .task = task});
    return false;
  }
  const dedup::WorkScheduler::SubmitOutcome submitOutcome =
    replayDescriptorLease != nullptr && *replayDescriptorLease
      ? workScheduler->submitReplacingDescriptors(
          std::move(schedulerRequest),
          *replayDescriptorLease,
          std::move(scheduledTask),
          std::move(cancelTask))
      : workScheduler->submit(
          std::move(schedulerRequest), std::move(scheduledTask), std::move(cancelTask));
  if (submitOutcome != dedup::WorkScheduler::SubmitOutcome::Accepted)
  {
    CandidateValidationResult rejected;
    rejected.task = task;
    rejected.status =
      submitOutcome == dedup::WorkScheduler::SubmitOutcome::Cancelled || cancellationRequested()
        ? CandidateValidationStatus::Cancelled
        : CandidateValidationStatus::Error;
    completion->complete(std::move(rejected));
    if (
      submitOutcome == dedup::WorkScheduler::SubmitOutcome::Cancelled || cancellationRequested())
    {
      result.cancelled = true;
      beginCancellationMode();
      return false;
    }
    result.errorMessage = QStringLiteral("Candidate scheduler admission failed (%1).")
                            .arg(static_cast<int>(submitOutcome));
    return false;
  }
  inFlightCandidateValidations.push_back(InFlightCandidateValidation{
    .cloudBacked = task.cloudBacked,
    .deviceSlot = deviceSlot,
    .scopeIndex = task.sourceScopeIndex,
    .durableJobId = task.durableJobId,
    .volumeKey = dedup::volumeSerialBytes(
      authorizedScopes.at(task.sourceScopeIndex).identity().volumeSerial),
    .nativeCancellation = std::move(nativeCancellation),
    .future = future,
  });
  // Admission can make an idle device runnable before its next worker starts, so include its
  // sampled queue state in the aggregate.
  observePreparedSchedulerState(deviceSlot);
  if (request.afterCandidateValidationAdmissionForTesting)
  {
    request.afterCandidateValidationAdmissionForTesting();
  }
  return true;
}

bool PipelineSlotRunner::processCandidate(DiscoveredCandidate& candidate, QHash<QByteArray, CachedFileEntry>& cachedEntriesByPathKey, const dedup::WorkScheduler::MetadataAdmissionSnapshot* admissionSnapshot)
{
  const std::vector<dedup::AuthorizedScope>& authorizedScopes =
    authorizationSnapshot->authorizedScopes();
    dedup::WorkScheduler::DescriptorLease* replayDescriptorLease =
      candidate.replayDescriptorLease ? candidate.replayDescriptorLease.get() : nullptr;
    dedup::WorkScheduler::DescriptorLease* replayHashHeadroomLease =
      candidate.replayHashHeadroomLease ? candidate.replayHashHeadroomLease.get() : nullptr;
    if (
      replayDescriptorLease == nullptr || !*replayDescriptorLease
      || replayHashHeadroomLease == nullptr || !*replayHashHeadroomLease)
    {
      result.errorMessage = QStringLiteral("Replay candidate lost descriptor ownership.");
      return false;
    }
    QByteArray durableVolumeKey =
      observePathologicalVolume(candidate.sourceScopeIndex, admissionSnapshot);
    if (durableVolumeKey.isEmpty() && candidate.sourceScopeIndex >= 0
        && candidate.sourceScopeIndex < scanScopes.size())
    {
      durableVolumeKey = dedup::volumeSerialBytes(
        authorizedScopes.at(candidate.sourceScopeIndex).identity().volumeSerial);
    }
    if (!durableVolumeKey.isEmpty() && runtimeDeferredVolumeKeys.contains(durableVolumeKey))
    {
      if (preparedWorkGate)
      {
        preparedWorkGate->notePreparedNativeCohortUnknown();
      }
      // Deferred work is not a rejection. Release the descriptors now. Once the running validations
      // join, one update per volume returns the jobs to pending.
      if (candidate.durableJobId > 0)
      {
        runtimeDeferredJobIds[durableVolumeKey].insert(candidate.durableJobId);
      }
      candidate.path = {};
      candidate.pathKey = {};
      candidate.volumeKey = {};
      candidate.relativePath = std::filesystem::path{};
      replayDescriptorLease->release();
      replayHashHeadroomLease->release();
      return true;
    }
    if (candidate.skipReason != CandidateSkipReason::None)
    {
      if (preparedWorkGate)
      {
        preparedWorkGate->notePreparedNativeCohortUnknown();
      }
      if (candidate.skipReason == CandidateSkipReason::CloudPlaceholder)
      {
        result.skippedCloudFiles += 1;
      }
      else
      {
        result.skippedUnreadableFiles += 1;
      }
      if (!stageSkippedFileRecord(
            candidate.path, candidate.pathKey, candidate.mediaType, candidate.skipReason))
      {
        return false;
      }
      if (!finishLeasedCandidate(
            candidate, candidate.skipReason != CandidateSkipReason::CloudPlaceholder))
      {
        return false;
      }
      cachedEntriesByPathKey.remove(candidate.pathKey);
      candidate.path = {};
      candidate.pathKey = {};
      candidate.volumeKey = {};
      candidate.relativePath = std::filesystem::path{};
      replayDescriptorLease->release();
      replayHashHeadroomLease->release();
      return true;
    }
    if (candidate.pathKey.isEmpty())
    {
      result.errorMessage = QStringLiteral("Cannot scan file with empty path identity.");
      return false;
    }
    while (inFlightCandidateValidations.size() >= maxInFlightCandidateValidations)
    {
      if (!drainCompletedCandidateValidations(true))
      {
        return false;
      }
      if (result.cancelled)
      {
        return true;
      }
    }
    CandidateValidationTask validationTask;
    validationTask.identityValid = candidate.identityValid;
    validationTask.parentIdentityValid = candidate.parentIdentityValid;
    validationTask.hashHeadroom = std::move(*replayHashHeadroomLease);
    if (!validationTask.hashHeadroom)
    {
      result.errorMessage = QStringLiteral("Replay candidate lost hash headroom ownership.");
      return false;
    }
    // The Prepared snapshot is immutable and shared by all replay pages in this slot, so read it
    // directly instead of building a hash table per page.
    validationTask.cached = preparedCacheSnapshotAvailable
      ? preparedCacheSnapshot.value(candidate.pathKey)
      : cachedEntriesByPathKey.take(candidate.pathKey);
    validationTask.task = buildHashTask(candidate);
    QByteArray identityAdmissionKey;
    qint64 identityAdmissionSequence = -1;
    if (validationTask.identityValid)
    {
      identityAdmissionKey = binaryPhysicalIdentityKey(validationTask.task.identity);
      if (identityAdmissionKey.isEmpty()
          || nextIdentityAdmissionSequence == std::numeric_limits<qint64>::max())
      {
        result.errorMessage =
          QStringLiteral("Candidate physical-identity admission sequence is invalid.");
        return false;
      }
      identityAdmissionSequence = nextIdentityAdmissionSequence++;
      validationTask.task.identityAdmissionSequence = identityAdmissionSequence;
    }
    {
      [[maybe_unused]] auto feederPhase = preparedFeederPhaseScope(
        RollingPreparedFeederPhase::Admit);
      if (!enqueueCandidateValidation(std::move(validationTask), replayDescriptorLease))
      {
        return result.cancelled;
      }
    }
    if (!identityAdmissionKey.isEmpty())
    {
      pendingIdentityAdmissions[identityAdmissionKey].push_back(identityAdmissionSequence);
    }
    // Refill the validation window before taking more finished results. Draining all of them after
    // each admission lets fast metadata workers run dry while this thread applies results, and the
    // pipeline alternates between filling and draining. The high-watermark loop above takes one
    // result when it needs space, and credit waits and the final boundary still drain.
    return true;
}

bool PipelineSlotRunner::serviceIdleControl()
{
  [[maybe_unused]] auto feederPhase = preparedFeederPhaseScope(
    RollingPreparedFeederPhase::DiscoveryControl);
  if (cancellationRequested())
  {
    result.cancelled = true;
    beginCancellationMode();
    closeTraversalQueues();
    return false;
  }
  if (scanControl != nullptr && scanControl->pauseRequested.load())
  {
    if (!waitIfPaused(result.processed, result.total))
    {
      if (!result.errorMessage.isEmpty())
      {
        return false;
      }
      result.cancelled = true;
      beginCancellationMode();
      closeTraversalQueues();
      return false;
    }
    return true;
  }
  return true;
}

bool PipelineSlotRunner::processCandidateBatch(QVector<DiscoveredCandidate>& batch)
{
  if (batch.isEmpty())
  {
    return true;
  }
  if (request.observeReplayCandidateBatchForTesting)
  {
    request.observeReplayCandidateBatchForTesting(rollingPreparedReplayOnly, batch.size());
  }
  if (cancellationRequested())
  {
    result.cancelled = true;
    beginCancellationMode();
    closeTraversalQueues();
    batch.clear();
    return true;
  }
  if (!waitIfPaused(result.processed, result.total))
  {
    if (!result.errorMessage.isEmpty())
    {
      return false;
    }
    result.cancelled = true;
    beginCancellationMode();
    closeTraversalQueues();
    batch.clear();
    return true;
  }
  // With one valid scope the input is already in device/sibling order, so skip rebuilding the
  // vectors on every small refill. That work can empty a small validation window. Malformed
  // bindings still take the checked path below.
  const bool alreadySingleScopeOrder =
    scanScopes.size() == 1 && scanScopesByDeviceSlot.size() == 1
    && scanScopesByDeviceSlot.constFirst().size() == 1
    && scanScopesByDeviceSlot.constFirst().constFirst() == 0
    && cleanupDeviceSlotsByScope.value(0, -1) == 0
    && std::all_of(batch.cbegin(), batch.cend(), [](const DiscoveredCandidate& candidate) {
         return candidate.sourceScopeIndex == 0;
       });
  if (!alreadySingleScopeOrder && batch.size() > 1 && !scanScopesByDeviceSlot.isEmpty())
  {
    QVector<DiscoveredCandidate> interleaved;
    interleaved.reserve(batch.size());
    qsizetype cohortBegin = 0;
    while (cohortBegin < batch.size())
    {
      qsizetype cohortEnd = batch.size();
      if (cleanupScheduling)
      {
        cohortEnd = cohortBegin + 1;
        while (cohortEnd < batch.size()
               && batch.at(cohortEnd).mediaType == batch.at(cohortBegin).mediaType
               && batch.at(cohortEnd).sizeBytes == batch.at(cohortBegin).sizeBytes)
        {
          ++cohortEnd;
        }
      }

      QVector<QVector<DiscoveredCandidate>> candidatesByScope(scanScopes.size());
      QVector<int> desiredDeviceSlots;
      desiredDeviceSlots.reserve(cohortEnd - cohortBegin);
      for (qsizetype index = cohortBegin; index < cohortEnd; ++index)
      {
        DiscoveredCandidate& queued = batch[index];
        const int deviceSlot = cleanupDeviceSlotsByScope.value(queued.sourceScopeIndex, -1);
        if (
          queued.sourceScopeIndex < 0 || queued.sourceScopeIndex >= candidatesByScope.size()
          || deviceSlot < 0 || deviceSlot >= scanScopesByDeviceSlot.size())
        {
          result.errorMessage =
            QStringLiteral("Scan device feeder received an invalid candidate binding.");
          return false;
        }
        desiredDeviceSlots.push_back(deviceSlot);
        candidatesByScope[queued.sourceScopeIndex].push_back(std::move(queued));
      }
      QVector<qsizetype> nextByScope(candidatesByScope.size(), 0);
      const qsizetype expectedCohortSize = cohortEnd - cohortBegin;
      qsizetype emittedCohortSize = 0;
      if (cleanupScheduling)
      {
        // CleanupScheduleIndex already decides global cohort rank, 31:1 aging and device rotation.
        // Keep every device position and change only which sibling scope supplies its row. The
        // cursor survives replay batches, so the 31-row boundary can't restart one sibling ahead of
        // another.
        for (const int deviceSlot : std::as_const(desiredDeviceSlots))
        {
          const QVector<int>& siblingScopes = scanScopesByDeviceSlot.at(deviceSlot);
          bool emitted = false;
          for (qsizetype attempt = 0; attempt < siblingScopes.size(); ++attempt)
          {
            const qsizetype siblingPosition =
              (nextScopeByDevice[deviceSlot] + attempt) % siblingScopes.size();
            const int scopeIndex = siblingScopes.at(siblingPosition);
            if (nextByScope[scopeIndex] >= candidatesByScope.at(scopeIndex).size())
            {
              continue;
            }
            interleaved.push_back(
              std::move(candidatesByScope[scopeIndex][nextByScope[scopeIndex]++]));
            ++emittedCohortSize;
            nextScopeByDevice[deviceSlot] = (siblingPosition + 1) % siblingScopes.size();
            emitted = true;
            break;
          }
          if (!emitted)
          {
            result.errorMessage =
              QStringLiteral("Cleanup sibling feeder lost a materialized device position.");
            return false;
          }
        }
      }
      else
      {
        bool madeProgress = true;
        while (emittedCohortSize < expectedCohortSize && madeProgress)
        {
          madeProgress = false;
          for (int deviceSlot = 0; deviceSlot < scanScopesByDeviceSlot.size(); ++deviceSlot)
          {
            const QVector<int>& siblingScopes = scanScopesByDeviceSlot.at(deviceSlot);
            if (siblingScopes.isEmpty())
            {
              continue;
            }
            for (qsizetype attempt = 0; attempt < siblingScopes.size(); ++attempt)
            {
              const qsizetype siblingPosition =
                (nextScopeByDevice[deviceSlot] + attempt) % siblingScopes.size();
              const int scopeIndex = siblingScopes.at(siblingPosition);
              if (nextByScope[scopeIndex] >= candidatesByScope.at(scopeIndex).size())
              {
                continue;
              }
              interleaved.push_back(
                std::move(candidatesByScope[scopeIndex][nextByScope[scopeIndex]++]));
              ++emittedCohortSize;
              nextScopeByDevice[deviceSlot] = (siblingPosition + 1) % siblingScopes.size();
              madeProgress = true;
              break;
            }
          }
        }
      }
      if (emittedCohortSize != expectedCohortSize)
      {
        result.errorMessage = QStringLiteral("Scan device feeder lost a candidate descriptor.");
        return false;
      }
      cohortBegin = cohortEnd;
    }
    batch = std::move(interleaved);
  }
  QHash<QByteArray, CachedFileEntry> cachedEntriesByPathKey;
  if (!preparedCacheSnapshotAvailable)
  {
    cachedEntriesByPathKey.reserve(batch.size());
    {
      [[maybe_unused]] auto feederPhase = preparedFeederPhaseScope(
        RollingPreparedFeederPhase::HydrateScheduleRead);
      if (!loadCachedEntriesForCandidates(batch, &cachedEntriesByPathKey))
      {
        return false;
      }
    }
  }

  QVector<DiscoveredCandidate> pendingCandidates = std::move(batch);
  while (!pendingCandidates.isEmpty())
  {
    QVector<DiscoveredCandidate> creditBlockedCandidates;
    creditBlockedCandidates.reserve(pendingCandidates.size());
    // Once a device's metadata window blocks a candidate, later candidates for that device wait
    // behind it for this pass. The scheduler may start the queued head while we are still walking
    // the vector, and a later sibling could grab the freed queue slot and overtake the blocked one.
    // Other devices can still proceed.
    QSet<qsizetype> creditBlockedDeviceSlots;
    for (DiscoveredCandidate& queuedSlot : pendingCandidates)
    {
      const qsizetype deviceSlot =
        cleanupDeviceSlotsByScope.value(queuedSlot.sourceScopeIndex, -1);
      // CleanupScheduleIndex already set the global cohort order. When our own validation window is
      // full, finish one local validation before deciding that the next candidate is blocked by its
      // device credit. Checking credit first can park the head candidate in creditBlockedCandidates
      // while a lower-priority device runs through the same batch. That is only right when another
      // operation holds the credit.
      const bool skipCandidate = queuedSlot.skipReason != CandidateSkipReason::None;
      // Check pause and cancellation before taking the admission snapshot. A resumed candidate must
      // not carry one from before the pause into pathological-volume handling.
      if (cancellationRequested())
      {
        result.cancelled = true;
        beginCancellationMode();
        closeTraversalQueues();
        break;
      }
      if (!waitIfPaused(result.processed, result.total))
      {
        if (!result.errorMessage.isEmpty())
        {
          return false;
        }
        result.cancelled = true;
        beginCancellationMode();
        closeTraversalQueues();
        break;
      }
      if (cleanupScheduling && !skipCandidate)
      {
        while (
          inFlightCandidateValidations.size() + inFlightHashTasks.size()
            + static_cast<qsizetype>(pendingHashCandidates.size())
          >= static_cast<qsizetype>(maxInFlightPipelineTasks))
        {
          if (!retireCleanupLookaheadSlot())
          {
            return false;
          }
          if (result.cancelled)
          {
            break;
          }
        }
        if (result.cancelled)
        {
          break;
        }
      }
      // Skipped candidates are saved without a validation task, so they must not wait behind
      // another operation's device queue.
      dedup::WorkScheduler::MetadataAdmissionSnapshot admissionSnapshot;
      const dedup::WorkScheduler::MetadataAdmissionSnapshot* admissionSnapshotForCandidate =
        nullptr;
      if (!skipCandidate && creditBlockedDeviceSlots.contains(deviceSlot))
      {
        creditBlockedCandidates.push_back(std::move(queuedSlot));
        continue;
      }
      if (!skipCandidate)
      {
        if (!metadataQueueHasCredit(deviceSlot, &admissionSnapshot))
        {
          if (!result.errorMessage.isEmpty())
          {
            return false;
          }
          creditBlockedDeviceSlots.insert(deviceSlot);
          creditBlockedCandidates.push_back(std::move(queuedSlot));
          continue;
        }
        // Valid until processCandidate returns below. Nothing blocks before it uses the snapshot.
        admissionSnapshotForCandidate = &admissionSnapshot;
      }
      DiscoveredCandidate queuedCandidate = std::move(queuedSlot);
      {
        [[maybe_unused]] auto feederPhase = preparedFeederPhaseScope(
          RollingPreparedFeederPhase::Admit);
        if (!processCandidate(
              queuedCandidate, cachedEntriesByPathKey, admissionSnapshotForCandidate))
        {
          return false;
        }
      }
      if (result.cancelled)
      {
        break;
      }
    }
    if (result.cancelled || creditBlockedCandidates.isEmpty())
    {
      break;
    }
    {
      [[maybe_unused]] auto feederPhase = preparedFeederPhaseScope(
        RollingPreparedFeederPhase::Admit);
      if (!waitForMetadataCredit(creditBlockedCandidates))
      {
        return false;
      }
    }
    pendingCandidates = std::move(creditBlockedCandidates);
  }

  batch.clear();
  return true;
}

bool PipelineSlotRunner::scheduleControlRequested()
{
  if (cancellationRequested())
  {
    return true;
  }
  if (
    scanControl != nullptr && scanControl->pauseRequested.load()
    && !waitIfPaused(result.processed, result.total))
  {
    return true;
  }
  return cancellationRequested();
}

bool PipelineSlotRunner::hydrateSpooledCandidate(DiscoveredCandidate* candidate)
{
  const std::vector<dedup::AuthorizedScope>& authorizedScopes =
    authorizationSnapshot->authorizedScopes();
  [[maybe_unused]] auto feederPhase = preparedFeederPhaseScope(
    RollingPreparedFeederPhase::HydrateScheduleRead);
  if (
    candidate == nullptr || candidate->sourceScopeIndex < 0
    || candidate->sourceScopeIndex >= static_cast<int>(authorizedScopes.size())
    || candidate->relativePath.empty() || candidate->relativePath.has_root_name()
    || candidate->relativePath.has_root_directory() || candidate->relativePath.is_absolute())
  {
    result.errorMessage = QStringLiteral("Scan eligibility spool has an invalid scope binding.");
    return false;
  }

  QString locator = authorizedScopes.at(candidate->sourceScopeIndex).locator();
  for (const std::filesystem::path& componentPath : candidate->relativePath)
  {
#ifdef Q_OS_WIN
    const QString component = QString::fromStdWString(componentPath.native());
#else
    const QString component = QString::fromStdString(componentPath.string());
#endif
    if (!dedup::validateWindowsPathComponent(QStringView(component)))
    {
      result.errorMessage =
        QStringLiteral("Scan eligibility spool has an invalid relative locator.");
      return false;
    }
    if (!locator.endsWith(QLatin1Char('/')))
    {
      locator += QLatin1Char('/');
    }
    locator += component;
  }
  const auto normalized = dedup::parseWindowsAbsoluteLocator(QStringView(locator));
  if (!normalized)
  {
    result.errorMessage =
      QStringLiteral("Scan eligibility spool could not reconstruct an authorized locator.");
    return false;
  }
  candidate->path = normalized->lexical();
  // The successful parse already produced this key. Don't parse every replay locator twice.
  candidate->pathKey = normalized->binaryKey();
  candidate->volumeKey = scanScopeVolumeKeys.value(candidate->sourceScopeIndex);
  if (candidate->pathKey.isEmpty() || candidate->volumeKey.isEmpty())
  {
    result.errorMessage =
      QStringLiteral("Scan eligibility spool reconstructed an invalid path identity.");
    return false;
  }
  return true;
}

bool PipelineSlotRunner::flushReplayCandidateBatch()
{
  // Keep the admitted window busy while the next spool/cache page loads. Retiring every ready
  // result here empties the workers just as the producer switches to loading. Descriptor pressure
  // below retires work before retrying admission, and the final boundary drains the remaining
  // results and hash-headroom leases.
  return processCandidateBatch(candidateBatch);
}

bool PipelineSlotRunner::admitReplayCandidate(DiscoveredCandidate& candidate, const std::size_t scheduleEntryBytes)
{
    [[maybe_unused]] auto feederPhase = preparedFeederPhaseScope(
      RollingPreparedFeederPhase::Admit);
    if (cancellationRequested())
    {
      result.cancelled = true;
      beginCancellationMode();
      return false;
    }
    const std::uint64_t candidateBytes = qMax(
      replayCandidateDescriptorBytes(candidate, scheduleEntryBytes),
      futureCandidateValidationDescriptorBytes(candidate));
    const std::uint64_t hashTaskBytes = futureHashTaskDescriptorBytes(candidate);
    const std::uint64_t hashHeadroomBytes =
      hashQueuedMemoryBytes > std::numeric_limits<std::uint64_t>::max() - hashTaskBytes
        ? std::numeric_limits<std::uint64_t>::max()
        : hashTaskBytes + hashQueuedMemoryBytes;
    const std::uint64_t combinedDescriptorBytes =
      hashHeadroomBytes > std::numeric_limits<std::uint64_t>::max() - candidateBytes
        ? std::numeric_limits<std::uint64_t>::max()
        : candidateBytes + hashHeadroomBytes;
    const dedup::WorkScheduler::DescriptorRequest descriptorRequest{
      .scopeIndex = candidate.sourceScopeIndex,
      // One atomic acquisition covers separate descriptors for the candidate's validation and its
      // later hash. The hash descriptor holds the task storage and native read-buffer headroom
      // until the hash is submitted.
      .descriptorCount = kReplayCandidateDescriptorCount + kReplayHashHeadroomDescriptorCount,
      .queuedDescriptorBytes = combinedDescriptorBytes,
    };
    const auto adoptAdmission =
      [&](dedup::WorkScheduler::DescriptorAcquireResult& admission) -> bool {
      dedup::WorkScheduler::DescriptorLease hashHeadroom =
        admission.lease.splitOff(kReplayHashHeadroomDescriptorCount, hashHeadroomBytes);
      if (!hashHeadroom || !admission.lease)
      {
        result.errorMessage =
          QStringLiteral("Replay descriptor admission could not split hash headroom.");
        return false;
      }
      candidate.replayDescriptorLease =
        std::make_shared<dedup::WorkScheduler::DescriptorLease>(std::move(admission.lease));
      candidate.replayHashHeadroomLease =
        std::make_shared<dedup::WorkScheduler::DescriptorLease>(std::move(hashHeadroom));
      return true;
    };
    while (true)
    {
      if (cancellationRequested())
      {
        result.cancelled = true;
        beginCancellationMode();
        return false;
      }
      dedup::WorkScheduler::DescriptorAcquireResult admission =
        workScheduler->tryReserveDescriptors(descriptorRequest);
      if (admission)
      {
        return adoptAdmission(admission);
      }
      if (admission.outcome == dedup::WorkScheduler::DescriptorAcquireOutcome::WouldBlock
          && !replayDescriptorBlockLogged && rollingReplayPipeline)
      {
        const dedup::WorkScheduler::TelemetrySnapshot telemetry =
          workScheduler->telemetrySnapshot();
        qCInfo(dedup::diagnostics::scan).noquote()
          << QStringLiteral(
               "rolling_replay_candidate_wait slot=%1 requested=2 "
               "global_limit=%2 admitted=%3 external=%4 active=%5 queued=%6")
               .arg(operationResources != nullptr
                      ? operationResources->rollingHeadSlotSequence
                      : 0)
               .arg(static_cast<qulonglong>(telemetry.descriptorLimit))
               .arg(static_cast<qulonglong>(telemetry.admittedDescriptorCount))
               .arg(static_cast<qulonglong>(telemetry.externalDescriptorCount))
               .arg(static_cast<qulonglong>(telemetry.activeTasks))
               .arg(static_cast<qulonglong>(telemetry.queuedTasks));
        replayDescriptorBlockLogged = true;
      }
      if (
        admission.outcome == dedup::WorkScheduler::DescriptorAcquireOutcome::WouldBlock
        && !candidateBatch.isEmpty())
      {
        if (!flushReplayCandidateBatch())
        {
          return false;
        }
        if (result.cancelled)
        {
          return false;
        }
        continue;
      }
      if (admission.outcome == dedup::WorkScheduler::DescriptorAcquireOutcome::WouldBlock)
      {
        // Don't block on descriptors while finished validations on this thread still hold their
        // hash-headroom leases. Retire one first, which also lets other devices use the global
        // window. Take at most one per retry, because a full drain would empty the workers during a
        // page refill.
        const std::uint64_t completionGeneration = completionPulse->generation();
        const qsizetype before =
          inFlightCandidateValidations.size() + inFlightHashTasks.size()
          + static_cast<qsizetype>(pendingHashCandidates.size());
        if (!drainCompletedCandidateValidationsBounded(false, 1)
            || !drainCompletedHashTasksBounded(false, 1))
        {
          return false;
        }
        if (!drainPendingHashCandidates(false))
        {
          return false;
        }
        if (result.cancelled)
        {
          return false;
        }
        const qsizetype after =
          inFlightCandidateValidations.size() + inFlightHashTasks.size()
          + static_cast<qsizetype>(pendingHashCandidates.size());
        if (after >= before)
        {
          completionPulse->waitForChange(completionGeneration);
        }
        continue;
      }
      if (
        admission.outcome == dedup::WorkScheduler::DescriptorAcquireOutcome::Cancelled
        || cancellationRequested())
      {
        result.cancelled = true;
        beginCancellationMode();
        return false;
      }
      result.errorMessage = QStringLiteral("Replay descriptor admission failed (%1).")
                              .arg(static_cast<int>(admission.outcome));
      return false;
    }
}

std::optional<ScanResult> PipelineSlotRunner::openSpoolsAndIndexes()
{
if (result.cancelled || cancellationRequested())
{
  // Discovery may have committed a useful prefix before the user cancelled. Don't create the
  // eligibility spool with an already cancelled token. Return the leased jobs and finalize through
  // the same crash-safe path that hashing uses.
  result.cancelled = true;
  beginCancellationMode();
  closeTraversalQueues();
  return commitCancelledRun();
}
  QElapsedTimer preparedReplaySpoolTimer;
if (preparingRollingSuccessor)
{
  preparedReplaySpoolTimer.start();
  qCInfo(dedup::diagnostics::scan).noquote()
    << QStringLiteral(
         "rolling_prepared_replay_spool_begin slot=%1 candidates=%2")
         .arg(operationResources != nullptr ? operationResources->rollingHeadSlotSequence : 0)
         .arg(durableBatchCandidates.size());
}
if (request.beforeEligibilitySpoolOpenForTesting)
{
  request.beforeEligibilitySpoolOpenForTesting();
}
if (!eligibilitySpool.open(
      operationHandleBudget,
      operationCancelPtr,
      &eligibilitySpoolError,
      request.afterPrivateSpoolNamespaceLeaseForTesting,
      request.observePrivateSpoolNamespaceHandlesForTesting))
{
  return handleSpoolOpenFailure(eligibilitySpoolError);
}
if (request.observeEligibilitySpoolPathForTesting)
{
  request.observeEligibilitySpoolPathForTesting(eligibilitySpool.fileName());
}
if (!journalDeltaMode && !durableBatchCandidates.isEmpty())
{
  // Discovery and validation/hashing are separate phases for the user. Keep fallback traversal as
  // the ScanKind but report the content phase while this batch is validated and hashed. A later
  // take switches back to BaselineDiscovery/FallbackTraversal before leasing its next directory.
  result.phase = dedup::ScanPhase::BaselineHashing;
  currentDirectoryProgress.clear();
  currentDirectoryEntriesProcessed = 0;
  currentDirectoryFilesDiscovered = 0;
  emitProgress(
    QStringLiteral("Validating and hashing discovered files..."),
    result.processed,
    result.total);
}
const qsizetype preparedReplaySpoolCandidateCount = durableBatchCandidates.size();
{
  [[maybe_unused]] auto feederPhase = preparedFeederPhaseScope(
    RollingPreparedFeederPhase::StageWriterWait);
  for (DiscoveredCandidate& durableCandidate : durableBatchCandidates)
  {
    qint64 spoolOffset = -1;
    if (!eligibilitySpool.append(durableCandidate, &eligibilitySpoolError, &spoolOffset))
    {
      return rollbackAndClose(eligibilitySpoolError);
    }
    if (request.observeEligibilityAppendForTesting)
    {
      request.observeEligibilityAppendForTesting(durableCandidate.path);
    }
  }
}
if (preparedRollingPass && !durableBatchCandidates.isEmpty())
{
  std::uint64_t snapshotBytes = 0;
  for (const DiscoveredCandidate& candidate : std::as_const(durableBatchCandidates))
  {
    const std::uint64_t bytes = replayCandidateDescriptorBytes(candidate, 0);
    // Also covers the lookup's temporary key/path vectors, membership set and map buckets while the
    // original prefix is still held.
    const std::uint64_t scratchBytes = bytes > std::numeric_limits<std::uint64_t>::max() / 2
      ? std::numeric_limits<std::uint64_t>::max() : bytes * 2;
    snapshotBytes = scratchBytes > std::numeric_limits<std::uint64_t>::max() - snapshotBytes
      ? std::numeric_limits<std::uint64_t>::max() : snapshotBytes + scratchBytes;
  }
  dedup::ResourceGovernor::WorkRequest snapshotRequest;
  snapshotRequest.workload = dedup::ResourceGovernor::WorkloadClass::ScopeEnumeration;
  snapshotRequest.queuedMemoryBytes = snapshotBytes;
  snapshotRequest.needsReader = false;
  auto admission = resourceGovernor->tryReserveWork(snapshotRequest);
  if (admission.acquired())
  {
    preparedCacheSnapshotPermit = std::move(admission.permit);
  }
}
if (!preparedCacheSnapshotPermit)
{
  durableBatchCandidates.clear();
}
if (preparingRollingSuccessor)
{
  qCInfo(dedup::diagnostics::scan).noquote()
    << QStringLiteral(
         "rolling_prepared_replay_spool_end slot=%1 candidates=%2 elapsed_ms=%3")
         .arg(operationResources != nullptr ? operationResources->rollingHeadSlotSequence : 0)
         .arg(preparedReplaySpoolCandidateCount)
         .arg(preparedReplaySpoolTimer.isValid() ? preparedReplaySpoolTimer.elapsed() : 0);
}
cleanupDeviceSlotsByScope.reserve(scanScopeVolumeKeys.size());
for (const QString& volumeKey : std::as_const(scanScopeVolumeKeys))
{
  auto iterator = cleanupDeviceSlotByKey.constFind(volumeKey);
  if (iterator == cleanupDeviceSlotByKey.cend())
  {
    const int slot = static_cast<int>(cleanupDeviceSlotByKey.size());
    cleanupDeviceSlotByKey.insert(volumeKey, slot);
    cleanupDeviceSlotsByScope.push_back(slot);
  }
  else
  {
    cleanupDeviceSlotsByScope.push_back(iterator.value());
  }
}
  scanScopesByDeviceSlot.assign(cleanupDeviceSlotByKey.size(), QVector<int>{});
for (int scopeIndex = 0; scopeIndex < cleanupDeviceSlotsByScope.size(); ++scopeIndex)
{
  const int deviceSlot = cleanupDeviceSlotsByScope.at(scopeIndex);
  if (deviceSlot >= 0 && deviceSlot < scanScopesByDeviceSlot.size())
  {
    scanScopesByDeviceSlot[deviceSlot].push_back(scopeIndex);
  }
}

if (cleanupScheduling)
{
  cleanupScheduleIndex = std::make_unique<CleanupScheduleIndex>(
    request.afterPrivateSpoolNamespaceLeaseForTesting, request.beforePrivateSqliteOpenForTesting);
  if (!cleanupScheduleIndex->open(
        operationHandleBudget,
        operationCancelPtr,
        &cleanupScheduleError,
        request.observePrivateSpoolNamespaceHandlesForTesting))
  {
    return handleSpoolOpenFailure(cleanupScheduleError);
  }
  if (request.observeCleanupSchedulePathForTesting)
  {
    request.observeCleanupSchedulePathForTesting(cleanupScheduleIndex->databasePath());
  }
}
if (cleanupScheduling)
{
  cleanupCanonicalIdentitySet = std::make_unique<PhysicalIdentitySpoolSet>(
    request.maxPhysicalIdentityEntriesOverrideForTesting > 0
      ? request.maxPhysicalIdentityEntriesOverrideForTesting
      : std::numeric_limits<qint64>::max(),
    request.afterPrivateSpoolNamespaceLeaseForTesting,
    request.beforePrivateSqliteOpenForTesting);
}
  enumerationCancelPtr = operationCancelPtr;
static_assert(
  kAuthorizedTraversalHandleReservation
  == static_cast<qsizetype>(dedup::NativeDirectoryWalker::AuthorizedTraversalHandleLeaseCount));
const std::size_t traversalDescriptorBudget = qMax<std::size_t>(2, schedulerDescriptorLimit / 2);
const std::uint64_t traversalGlobalMemoryBudget =
  qMax<std::uint64_t>(1, governorLimits.globalQueuedMemoryBytes / 4);
const std::uint64_t traversalPerDeviceMemoryBudget =
  qMax<std::uint64_t>(1, governorLimits.perVolumeOutstandingBytes / 4);
boundedTraversalMemoryBytes = qMax<std::uint64_t>(
  1,
  std::min({traversalMemoryBytes, traversalGlobalMemoryBudget, traversalPerDeviceMemoryBudget}));
globalTraversalSessionLimit = qMax(
  1,
  std::min(
    {scopeCount,
     static_cast<int>(qMax(1U, schedulerTelemetry.workerCount)),
     static_cast<int>(qMax<std::size_t>(1, traversalDescriptorBudget / 3)),
     static_cast<int>(qMin<std::uint64_t>(
       static_cast<std::uint64_t>(std::numeric_limits<int>::max()),
       qMax<std::uint64_t>(1, traversalGlobalMemoryBudget / boundedTraversalMemoryBytes)))}));
perDeviceTraversalSessionLimit = qMax(
  1,
  qMin(
    globalTraversalSessionLimit,
    static_cast<int>(qMin<std::uint64_t>(
      static_cast<std::uint64_t>(std::numeric_limits<int>::max()),
      qMax<std::uint64_t>(1, traversalPerDeviceMemoryBudget / boundedTraversalMemoryBytes)))));
const std::size_t traversalPendingDirectoryLimit = qMax<std::size_t>(
  1,
  qMin<std::size_t>(
    static_cast<std::size_t>(kAuthorizedTraversalPendingDirectories),
    traversalDescriptorBudget / static_cast<std::size_t>(globalTraversalSessionLimit) - 2));
  traversalTaskDescriptorCount = traversalPendingDirectoryLimit + 1;
traversalOptions.maxPendingDirectories = traversalPendingDirectoryLimit;
traversalOptions.maxPendingDirectoryBytes = static_cast<std::size_t>(boundedTraversalMemoryBytes);
// Resumable advances run inline on the application's scheduler. No nested walker threads are
// allowed.
traversalOptions.workerCount = 1U;
traversalOptions.rejectCaseSensitiveDirectories = true;
traversalQuantum = dedup::NativeDirectoryWalker::AuthorizedWalkQuantum{
  .maxEntries = 512U, .maxDirectories = 8U};
  completedScopeIndices =
    operationResources != nullptr ? operationResources->completedEnumerationScopeIndices : QSet<int>{};
  completedScopeIndices.unite(durableTouchedScopeIndices);
  completedCandidateCounts = durableCandidateCounts;
  completedCandidateCount = static_cast<int>(qMin<qint64>(
    eligibilitySpool.recordCount(), std::numeric_limits<int>::max()));
  everyAuthorizedScopeCompleted = durableFrontierDrained;
  traversalAdmissions = std::make_shared<TraversalAdmissionCounters>(scanScopesByDeviceSlot.size());
  nextTraversalScopeByDevice.assign(scanScopesByDeviceSlot.size(), 0);
if (!rollingPreparedReplayOnly && !tryAdmitPendingTraversalScopes())
{
  cancelScheduledWork();
  closeTraversalQueues();
}
  scopeEnumerationJoined = rollingPreparedReplayOnly;
  return std::nullopt;
}

std::optional<ScanResult> PipelineSlotRunner::runReplayAndValidationLoop()
{
  const std::vector<dedup::AuthorizedScope>& authorizedScopes =
    authorizationSnapshot->authorizedScopes();
  qsizetype metadataQuotaRotationStart = 0;
  const auto scheduleControlCallback = [this]() { return scheduleControlRequested(); };
if (!result.cancelled && cleanupScheduleIndex)
{
  QVector<qint64> completedCountsByScope;
  if (!countCompletedSpoolRecordsByScope(&completedCountsByScope))
  {
    return rollbackAndClose(eligibilitySpoolError);
  }
  DeduplicateScheduleIndex canonicalReplayIndex(
    completedCountsByScope, cleanupDeviceSlotsByScope, true);
  if (!canonicalReplayIndex.open(
        operationHandleBudget,
        operationCancelPtr,
        &eligibilitySpoolError,
        request.afterPrivateSpoolNamespaceLeaseForTesting,
        request.observePrivateSpoolNamespaceHandlesForTesting))
  {
    return handleSpoolOpenFailure(eligibilitySpoolError);
  }
  if (!eligibilitySpool.rewind(&eligibilitySpoolError))
  {
    return rollbackAndClose(eligibilitySpoolError);
  }
  // The spool can still hold rows for a scope that failed the root proof after traversal. They stay
  // there for recovery but must not take a sequence slot in the replay index, so the spool position
  // and the number of scheduled rows are counted separately.
  qint64 spoolRecords = 0;
  qint64 sequence = 0;
  while (true)
  {
    if (scheduleControlRequested())
    {
      if (!cancellationRequested())
      {
        return rollbackAndClose(
          result.errorMessage.isEmpty()
            ? QStringLiteral("Cleanup canonical replay control failed.")
            : result.errorMessage);
      }
      result.cancelled = true;
      beginCancellationMode();
      return commitCancelledRun();
    }
    DiscoveredCandidate indexedCandidate;
    qint64 spoolOffset = -1;
    const EligibilitySpoolReadResult readResult =
      eligibilitySpool.readNext(&indexedCandidate, &eligibilitySpoolError, &spoolOffset);
    if (readResult == EligibilitySpoolReadResult::Error)
    {
      return rollbackAndClose(eligibilitySpoolError);
    }
    if (readResult == EligibilitySpoolReadResult::End)
    {
      break;
    }
    ++spoolRecords;
    if (
      completedScopeIndices.contains(indexedCandidate.sourceScopeIndex)
      && !canonicalReplayIndex.append(
          indexedCandidate.sourceScopeIndex, spoolOffset, sequence, &eligibilitySpoolError))
    {
      return rollbackAndClose(eligibilitySpoolError);
    }
    if (completedScopeIndices.contains(indexedCandidate.sourceScopeIndex))
    {
      ++sequence;
    }
  }
  if (
    spoolRecords != eligibilitySpool.recordCount()
    || !canonicalReplayIndex.seal(scheduleControlCallback, &eligibilitySpoolError))
  {
    if (cancellationRequested())
    {
      result.cancelled = true;
      beginCancellationMode();
      return commitCancelledRun();
    }
    if (!result.errorMessage.isEmpty())
    {
      return rollbackAndClose(result.errorMessage);
    }
    return rollbackAndClose(
      eligibilitySpoolError.isEmpty()
        ? QStringLiteral("Cleanup canonical replay did not cover every eligibility record.")
        : eligibilitySpoolError);
  }
  if (
    !cleanupCanonicalIdentitySet
    || !cleanupCanonicalIdentitySet->open(
      operationHandleBudget,
      operationCancelPtr,
      &physicalIdentitySetError,
      request.observePrivateSpoolNamespaceHandlesForTesting))
  {
    return handleSpoolOpenFailure(physicalIdentitySetError);
  }

  bool fallbackToDeduplicateSchedule = false;
  qint64 canonicalizedRows = 0;
  while (canonicalizedRows < completedCandidateCount && !fallbackToDeduplicateSchedule)
  {
    if (request.beforeCleanupCanonicalizationBatchForTesting)
    {
      request.beforeCleanupCanonicalizationBatchForTesting(canonicalizedRows);
    }
    if (scheduleControlRequested())
    {
      if (!cancellationRequested())
      {
        return rollbackAndClose(
          result.errorMessage.isEmpty()
            ? QStringLiteral("Cleanup canonicalization control failed.")
            : result.errorMessage);
      }
      result.cancelled = true;
      beginCancellationMode();
      return commitCancelledRun();
    }
    QVector<DeduplicateScheduleEntry> canonicalEntries;
    if (!canonicalReplayIndex.takeNextBatch(256, &canonicalEntries, &eligibilitySpoolError))
    {
      return rollbackAndClose(eligibilitySpoolError);
    }
    if (canonicalEntries.isEmpty())
    {
      return rollbackAndClose(
        QStringLiteral("Cleanup canonical replay lost completed candidate rows."));
    }
    for (const DeduplicateScheduleEntry& entry : std::as_const(canonicalEntries))
    {
      DiscoveredCandidate canonicalCandidate;
      const EligibilitySpoolReadResult readResult = eligibilitySpool.readAtOffset(
        entry.spoolOffset, &canonicalCandidate, &eligibilitySpoolError);
      if (
        readResult != EligibilitySpoolReadResult::Candidate || entry.sequence < 0
        || canonicalCandidate.sourceScopeIndex != entry.sourceScopeIndex
        || entry.deviceSlot
             != cleanupDeviceSlotsByScope.value(canonicalCandidate.sourceScopeIndex, -1))
      {
        return rollbackAndClose(
          eligibilitySpoolError.isEmpty()
            ? QStringLiteral("Cleanup canonical replay has an invalid scope binding.")
            : eligibilitySpoolError);
      }
      if (!hydrateSpooledCandidate(&canonicalCandidate))
      {
        return rollbackAndClose(result.errorMessage);
      }
      const bool rankable = canonicalCandidate.skipReason == CandidateSkipReason::None
                            && canonicalCandidate.identityValid;
      bool canonicalRankable = false;
      if (rankable)
      {
        qint64 canonicalSequence = -1;
        if (!cleanupCanonicalIdentitySet->canonicalSequence(
              canonicalCandidate.identity,
              canonicalizedRows,
              &canonicalSequence,
              &physicalIdentitySetError))
        {
          return rollbackAndClose(physicalIdentitySetError);
        }
        canonicalRankable = canonicalSequence == canonicalizedRows;
      }
      if (canonicalCandidate.pathKey.isEmpty())
      {
        return rollbackAndClose(
          QStringLiteral("Cleanup canonical replay has an empty path identity."));
      }
      if (!cleanupScheduleIndex->appendCompleted(
            canonicalizedRows,
            entry.spoolOffset,
            entry.deviceSlot,
            canonicalCandidate.mediaType,
            qMax<qint64>(0, canonicalCandidate.sizeBytes),
            canonicalRankable,
            &cleanupScheduleError))
      {
        if (cleanupScheduleIndex->capacityLimitExceeded())
        {
          fallbackToDeduplicateSchedule = true;
          break;
        }
        return rollbackAndClose(cleanupScheduleError);
      }
      ++canonicalizedRows;
    }
    if (fallbackToDeduplicateSchedule)
    {
      break;
    }
    if (!cleanupScheduleIndex->checkpoint(&cleanupScheduleError))
    {
      if (cleanupScheduleIndex->capacityLimitExceeded())
      {
        fallbackToDeduplicateSchedule = true;
        break;
      }
      return rollbackAndClose(cleanupScheduleError);
    }
  }
  if (!fallbackToDeduplicateSchedule)
  {
    if (canonicalizedRows != completedCandidateCount)
    {
      return rollbackAndClose(
        QStringLiteral("Cleanup canonicalization did not cover completed candidates."));
    }
    if (!cleanupScheduleIndex->appendSyntheticRowsForTesting(
          request.cleanupSyntheticUniqueCohortRowsForTesting,
          request.cleanupSyntheticSameCohortRowsByDeviceForTesting,
          &cleanupScheduleError))
    {
      if (cleanupScheduleIndex->capacityLimitExceeded())
      {
        fallbackToDeduplicateSchedule = true;
      }
      else
      {
        return rollbackAndClose(cleanupScheduleError);
      }
    }
  }
  if (
    !fallbackToDeduplicateSchedule
    && !cleanupScheduleIndex->seal(
      scheduleControlCallback,
      request.beforeCleanupCohortRebuildBatchForTesting,
      request.beforeCleanupScheduleMaterializationBatchForTesting,
      &cleanupScheduleError))
  {
    if (cancellationRequested())
    {
      result.cancelled = true;
      beginCancellationMode();
      return commitCancelledRun();
    }
    if (!result.errorMessage.isEmpty())
    {
      return rollbackAndClose(result.errorMessage);
    }
    if (cleanupScheduleIndex->capacityLimitExceeded())
    {
      fallbackToDeduplicateSchedule = true;
    }
    else
    {
      return rollbackAndClose(cleanupScheduleError);
    }
  }
  if (fallbackToDeduplicateSchedule)
  {
    qCWarning(dedup::diagnostics::scan).noquote()
      << QStringLiteral(
           "Cleanup schedule exceeded its capacity limit (%1); falling back to Deduplicate "
           "schedule.")
           .arg(cleanupScheduleError);
    cleanupScheduleError.clear();
    cleanupScheduleIndex.reset();
    cleanupCanonicalIdentitySet.reset();
    cleanupScheduling = false;
    if (!eligibilitySpool.rewind(&eligibilitySpoolError))
    {
      return rollbackAndClose(eligibilitySpoolError);
    }
  }
  else
  {
    cleanupCanonicalIdentitySet.reset();
  }
}
if (!result.cancelled && !cleanupScheduleIndex)
{
  QVector<qint64> completedCountsByScope;
  if (!countCompletedSpoolRecordsByScope(&completedCountsByScope))
  {
    return rollbackAndClose(eligibilitySpoolError);
  }
  deduplicateScheduleIndex =
    std::make_unique<DeduplicateScheduleIndex>(completedCountsByScope, cleanupDeviceSlotsByScope);
  if (!deduplicateScheduleIndex->open(
        operationHandleBudget,
        operationCancelPtr,
        &eligibilitySpoolError,
        request.afterPrivateSpoolNamespaceLeaseForTesting,
        request.observePrivateSpoolNamespaceHandlesForTesting))
  {
    return handleSpoolOpenFailure(eligibilitySpoolError);
  }
  if (request.observeDeduplicateSchedulePathForTesting)
  {
    request.observeDeduplicateSchedulePathForTesting(deduplicateScheduleIndex->fileName());
  }
  if (!eligibilitySpool.rewind(&eligibilitySpoolError))
  {
    return rollbackAndClose(eligibilitySpoolError);
  }
  // `observedRecords` counts every spool row to check that the pass is complete. `scheduledRecords`
  // counts only rows whose scope passed the final authorization proof and so have an index entry.
  // Rows of a quarantined scope stay in the spool but can't be replayed in this take.
  qint64 observedRecords = 0;
  qint64 scheduledRecords = 0;
  while (true)
  {
    if (scheduledRecords % 256 == 0 && request.beforeDeduplicateScheduleBatchForTesting)
    {
      request.beforeDeduplicateScheduleBatchForTesting(scheduledRecords);
    }
    if (scheduleControlRequested())
    {
      if (!cancellationRequested())
      {
        return rollbackAndClose(
          result.errorMessage.isEmpty() ? QStringLiteral("Deduplicate schedule control failed.")
                                        : result.errorMessage);
      }
      result.cancelled = true;
      beginCancellationMode();
      return commitCancelledRun();
    }
    DiscoveredCandidate indexedCandidate;
    qint64 spoolOffset = -1;
    const EligibilitySpoolReadResult readResult =
      eligibilitySpool.readNext(&indexedCandidate, &eligibilitySpoolError, &spoolOffset);
    if (readResult == EligibilitySpoolReadResult::Error)
    {
      return rollbackAndClose(eligibilitySpoolError);
    }
    if (readResult == EligibilitySpoolReadResult::End)
    {
      break;
    }
    if (
      completedScopeIndices.contains(indexedCandidate.sourceScopeIndex)
      && !deduplicateScheduleIndex->append(
        indexedCandidate.sourceScopeIndex,
        spoolOffset,
        scheduledRecords,
        &eligibilitySpoolError,
        indexedCandidate.skipReason == CandidateSkipReason::None))
    {
      return rollbackAndClose(eligibilitySpoolError);
    }
    if (completedScopeIndices.contains(indexedCandidate.sourceScopeIndex))
    {
      ++scheduledRecords;
    }
    ++observedRecords;
  }
  if (
    observedRecords != eligibilitySpool.recordCount()
    || !deduplicateScheduleIndex->seal(scheduleControlCallback, &eligibilitySpoolError))
  {
    if (cancellationRequested())
    {
      result.cancelled = true;
      beginCancellationMode();
      return commitCancelledRun();
    }
    if (!result.errorMessage.isEmpty())
    {
      return rollbackAndClose(result.errorMessage);
    }
    return rollbackAndClose(
      eligibilitySpoolError.isEmpty()
        ? QStringLiteral("Deduplicate schedule did not cover the eligibility spool.")
        : eligibilitySpoolError);
  }
}

if (
  !result.cancelled
  && !physicalIdentitySet.open(
    operationHandleBudget,
    operationCancelPtr,
    &physicalIdentitySetError,
    request.observePrivateSpoolNamespaceHandlesForTesting))
{
  return handleSpoolOpenFailure(physicalIdentitySetError);
}
if (!result.cancelled && request.observePhysicalIdentitySpoolPathForTesting)
{
  request.observePhysicalIdentitySpoolPathForTesting(physicalIdentitySet.databasePath());
}
if (!result.cancelled && request.observePhysicalIdentitySpoolLimitsForTesting)
{
  request.observePhysicalIdentitySpoolLimitsForTesting(
    physicalIdentitySet.effectivePageSize(), physicalIdentitySet.effectiveMaxPageCount());
}

dedup::WorkScheduler::DescriptorLease replayScratchLease;
if (!result.cancelled)
{
  const auto saturatingMultiply = [](const std::uint64_t left, const std::uint64_t right) {
    return left != 0 && right > std::numeric_limits<std::uint64_t>::max() / left
             ? std::numeric_limits<std::uint64_t>::max()
             : left * right;
  };
  const auto saturatingAdd = [](const std::uint64_t left, const std::uint64_t right) {
    return right > std::numeric_limits<std::uint64_t>::max() - left
             ? std::numeric_limits<std::uint64_t>::max()
             : left + right;
  };
  const std::uint64_t scheduleScratchCount = static_cast<std::uint64_t>(
    cleanupScheduling ? kCleanupScheduleReplayDescriptorCount : replayBatchLimit);
  const std::uint64_t scheduleScratchBytes = saturatingMultiply(
    scheduleScratchCount,
    qMax<std::uint64_t>(sizeof(CleanupScheduleEntry), sizeof(DeduplicateScheduleEntry)));
  const std::uint64_t candidateScratchBytes = saturatingMultiply(
    static_cast<std::uint64_t>(replayBatchLimit),
    sizeof(DiscoveredCandidate) + 4ULL * sizeof(void*));
  // The multi-device feeder also owns a limited quota vector and the index's working copy. Neither
  // holds file locators.
  const std::uint64_t scopeCursorBytes = saturatingMultiply(
    static_cast<std::uint64_t>(scanScopesByDeviceSlot.size()),
    sizeof(qsizetype) * (creditAwareDeduplicateReplay ? 3ULL : 1ULL));
  const std::uint64_t siblingScopeScratchBytes = saturatingMultiply(
    static_cast<std::uint64_t>(scanScopes.size()),
    sizeof(QVector<DiscoveredCandidate>) + sizeof(qsizetype));
  const std::uint64_t replayScratchBytes = qMax<std::uint64_t>(
    1,
    saturatingAdd(
      saturatingAdd(
        saturatingAdd(
          saturatingAdd(
            sizeof(QVector<DiscoveredCandidate>) + sizeof(QVector<qsizetype>),
            candidateScratchBytes),
          scheduleScratchBytes),
        scopeCursorBytes),
        saturatingAdd(siblingScopeScratchBytes, 4096)));
  QElapsedTimer scratchAdmissionTimer;
  scratchAdmissionTimer.start();
  dedup::WorkScheduler::DescriptorAcquireResult scratchAdmission =
    [&]() {
      if (rollingPreparedReplayOnly && request.beforeRollingPreparedScratchAdmissionForTesting)
      {
        request.beforeRollingPreparedScratchAdmissionForTesting();
      }
      return workScheduler->reserveDescriptors(
      dedup::WorkScheduler::DescriptorRequest{
        .scopeIndex = 0,
        .descriptorCount =
          static_cast<std::size_t>(scheduleScratchCount) + kReplayScratchControlDescriptorCount,
        .queuedDescriptorBytes = replayScratchBytes,
      },
      schedulerStopSource.get_token());
    }();
  if (rollingReplayPipeline)
  {
    const dedup::WorkScheduler::TelemetrySnapshot telemetry =
      workScheduler->telemetrySnapshot();
    qCInfo(dedup::diagnostics::scan).noquote()
      << QStringLiteral(
           "rolling_replay_scratch_admission slot=%1 descriptors=%2 capacity=%3 "
           "task_headroom=%4 rolling_slots=2 elapsed_ms=%5 outcome=%6 "
           "global_limit=%7 admitted=%8 external=%9")
           .arg(operationResources != nullptr ? operationResources->rollingHeadSlotSequence : 0)
           .arg(static_cast<qulonglong>(scheduleScratchCount)
                + static_cast<qulonglong>(kReplayScratchControlDescriptorCount))
           .arg(static_cast<qulonglong>(replayDescriptorCapacity))
           .arg(static_cast<qulonglong>(
             maxInFlightReplayTasks
             * 2
             * (kReplayCandidateDescriptorCount + kReplayHashHeadroomDescriptorCount)))
           .arg(scratchAdmissionTimer.elapsed())
           .arg(static_cast<int>(scratchAdmission.outcome))
           .arg(static_cast<qulonglong>(telemetry.descriptorLimit))
           .arg(static_cast<qulonglong>(telemetry.admittedDescriptorCount))
           .arg(static_cast<qulonglong>(telemetry.externalDescriptorCount));
  }
  if (!scratchAdmission)
  {
    if (
      scratchAdmission.outcome == dedup::WorkScheduler::DescriptorAcquireOutcome::Cancelled
      || cancellationRequested())
    {
      result.cancelled = true;
      beginCancellationMode();
      return commitCancelledRun();
    }
    return rollbackAndClose(QStringLiteral("Replay scratch admission failed (%1).")
                              .arg(static_cast<int>(scratchAdmission.outcome)));
  }
  replayScratchLease = std::move(scratchAdmission.lease);
  candidateBatch.reserve(replayBatchLimit);
  nextScopeByDevice.fill(0, scanScopesByDeviceSlot.size());
}
if (
  !result.cancelled && !cleanupScheduleIndex && !eligibilitySpool.rewind(&eligibilitySpoolError))
{
  return rollbackAndClose(eligibilitySpoolError);
}
if (!result.cancelled && cleanupScheduleIndex && request.beforeCleanupScheduleReplayForTesting)
{
  request.beforeCleanupScheduleReplayForTesting();
}
if (
  !result.cancelled && cleanupScheduleIndex
  && !cleanupScheduleIndex->validateForReplay(scheduleControlCallback, &cleanupScheduleError))
{
  if (cancellationRequested())
  {
    result.cancelled = true;
    beginCancellationMode();
    return commitCancelledRun();
  }
  if (!result.errorMessage.isEmpty())
  {
    return rollbackAndClose(result.errorMessage);
  }
  return rollbackAndClose(cleanupScheduleError);
}
if (!result.cancelled)
{
  logScanStage("schedule_ready");
  if (request.observeRollingSlotScheduleReadyForTesting && operationResources != nullptr
      && operationResources->rollingHeadSlotSequence > 0)
  {
    request.observeRollingSlotScheduleReadyForTesting(operationResources->rollingHeadSlotSequence);
  }
}
  bool eligibilityDrained = result.cancelled;
  qint64 cleanupReplayBatchOrdinal = 0;
while (!eligibilityDrained)
{
  candidateBatch.clear();
  if (!serviceIdleControl())
  {
    return commitCancelledOrRollback();
  }
  if (cleanupScheduleIndex)
  {
    QVector<CleanupScheduleEntry> scheduleEntries;
    if (!cleanupScheduleIndex->takeNextBatch(
          &scheduleEntries,
          scheduleControlCallback,
          request.observeCleanupAgingRowsInspectedForTesting,
          &cleanupScheduleError))
    {
      if (cancellationRequested())
      {
        result.cancelled = true;
        beginCancellationMode();
        return commitCancelledRun();
      }
      if (!result.errorMessage.isEmpty())
      {
        return rollbackAndClose(result.errorMessage);
      }
      return rollbackAndClose(cleanupScheduleError);
    }
    if (scheduleEntries.isEmpty())
    {
      eligibilityDrained = true;
    }
    const bool hasAgedTail =
      scheduleEntries.size() == static_cast<qsizetype>(kCleanupScheduleReplayDescriptorCount);
    for (qsizetype scheduleIndex = 0; scheduleIndex < scheduleEntries.size(); ++scheduleIndex)
    {
      // With one scheduler worker there is no other lane to keep busy, so running the 31:1 aged
      // tail early gains nothing. Finish the priority prefix first so native opens follow the
      // materialized Cleanup order. With more workers the aged candidate stays admitted, and
      // another physical device can progress while the priority ones are blocked.
      if (
        schedulerTelemetry.workerCount <= 1 && hasAgedTail
        && scheduleIndex + 1 == scheduleEntries.size())
      {
        if (!flushReplayCandidateBatch() || !drainInFlightCandidateWork())
        {
          return commitCancelledOrRollback();
        }
      }
      const CleanupScheduleEntry& scheduleEntry = scheduleEntries.at(scheduleIndex);
      if (request.observeCleanupDispatchForTesting)
      {
        request.observeCleanupDispatchForTesting(scheduleEntry.sequence, scheduleEntry.sizeBytes);
      }
      if (request.observeCleanupDeviceDispatchForTesting)
      {
        request.observeCleanupDeviceDispatchForTesting(
          scheduleEntry.sequence,
          scheduleEntry.deviceSlot,
          scheduleEntry.sizeBytes,
          cleanupReplayBatchOrdinal);
      }
      DiscoveredCandidate spooledCandidate;
      const EligibilitySpoolReadResult readResult = eligibilitySpool.readAtOffset(
        scheduleEntry.spoolOffset, &spooledCandidate, &eligibilitySpoolError);
      if (readResult != EligibilitySpoolReadResult::Candidate)
      {
        return rollbackAndClose(
          eligibilitySpoolError.isEmpty()
            ? QStringLiteral("Cleanup schedule did not resolve to a candidate.")
            : eligibilitySpoolError);
      }
      if (
        spooledCandidate.sourceScopeIndex < 0
        || spooledCandidate.sourceScopeIndex >= static_cast<int>(authorizedScopes.size())
        || scheduleEntry.deviceSlot
             != cleanupDeviceSlotsByScope.value(spooledCandidate.sourceScopeIndex, -1))
      {
        return rollbackAndClose(QStringLiteral("Cleanup schedule has an invalid scope binding."));
      }
      if (!completedScopeIndices.contains(spooledCandidate.sourceScopeIndex))
      {
        continue;
      }
      if (!hydrateSpooledCandidate(&spooledCandidate))
      {
        return rollbackAndClose(result.errorMessage);
      }
      if (!admitReplayCandidate(spooledCandidate, sizeof(CleanupScheduleEntry)))
      {
        return commitCancelledOrRollback();
      }
      candidateBatch.push_back(std::move(spooledCandidate));
      if (candidateBatch.size() >= replayBatchLimit && !flushReplayCandidateBatch())
      {
        return commitCancelledOrRollback();
      }
    }
  }
  else
  {
    if (!deduplicateScheduleIndex)
    {
      return rollbackAndClose(QStringLiteral("Deduplicate schedule index is unavailable."));
    }
    QVector<DeduplicateScheduleEntry> scheduleEntries;
    QVector<qsizetype> deviceEntryLimits;
    if (creditAwareDeduplicateReplay)
    {
      // Queue credit alone isn't enough: finished futures hold their local slot until we retire
      // them, and one slow device must not fill the whole window ahead of another device's next
      // page. Start with a fair share, then let the quota allocator lend unused shares from blocked
      // or empty devices to healthy ones.
      deviceEntryLimits.fill(0, scanScopesByDeviceSlot.size());
      for (const InFlightCandidateValidation& validation :
           std::as_const(inFlightCandidateValidations))
      {
        if (validation.deviceSlot < 0 || validation.deviceSlot >= deviceEntryLimits.size())
        {
          return rollbackAndClose(
            QStringLiteral("Candidate validation has an invalid device binding."));
        }
        ++deviceEntryLimits[validation.deviceSlot];
      }
      QVector<ScanWorker::MetadataReplayQuotaInput> quotaInputs;
      quotaInputs.reserve(scanScopesByDeviceSlot.size());
      for (qsizetype deviceSlot = 0; deviceSlot < deviceEntryLimits.size(); ++deviceSlot)
      {
        const std::uint64_t credits = metadataQueueAvailableCredits(deviceSlot);
        if (!result.errorMessage.isEmpty())
        {
          return rollbackAndClose(result.errorMessage);
        }
        quotaInputs.push_back(ScanWorker::MetadataReplayQuotaInput{
          .inFlight = deviceEntryLimits.at(deviceSlot),
          .schedulerCredits = credits,
          .hasRemainingEntries =
            deduplicateScheduleIndex->hasRemainingEntriesForDevice(deviceSlot),
        });
      }
      deviceEntryLimits = ScanWorker::allocateMetadataReplayQuotas(
        quotaInputs,
        maxInFlightCandidateValidations,
        replayBatchLimit,
        metadataQuotaRotationStart);
      if (!deviceEntryLimits.isEmpty())
      {
        metadataQuotaRotationStart =
          (metadataQuotaRotationStart + 1) % deviceEntryLimits.size();
      }
    }
    DeduplicateScheduleIndex::BatchState batchState =
      DeduplicateScheduleIndex::BatchState::Ready;
    if (!deduplicateScheduleIndex->takeNextBatch(
          replayBatchLimit,
          &scheduleEntries,
          &eligibilitySpoolError,
          creditAwareDeduplicateReplay ? &deviceEntryLimits : nullptr,
          &batchState))
    {
      return rollbackAndClose(eligibilitySpoolError);
    }
    if (batchState == DeduplicateScheduleIndex::BatchState::WaitingForCredit)
    {
      // No cursor or descriptor was used. This is not an empty Prepared successor: the slot keeps
      // its reserved prefix until credit returns, the scan is cancelled or the return of the prefix
      // is saved.
      metadataCreditWaitReason = dedup::ScanWaitReason::CandidateBackpressure;
      metadataCreditWaitDetail = QStringLiteral(
        "Waiting for metadata validation capacity on the remaining devices.");
      const std::uint64_t completionGeneration = completionPulse->generation();
      const qsizetype before =
        inFlightCandidateValidations.size() + inFlightHashTasks.size()
        + static_cast<qsizetype>(pendingHashCandidates.size());
      const qint64 processedBeforeWait = result.processed;
      if (!drainCompletedCandidateValidationsBounded(false, 1)
          || !drainCompletedHashTasksBounded(false, 1)
          || !drainPendingHashCandidates(false) || !serviceIdleControl())
      {
        return commitCancelledOrRollback();
      }
      if (result.cancelled)
      {
        return commitCancelledRun();
      }
      const qsizetype after =
        inFlightCandidateValidations.size() + inFlightHashTasks.size()
        + static_cast<qsizetype>(pendingHashCandidates.size());
      if (after >= before && result.processed == processedBeforeWait)
      {
        // Refill freed validation capacity first. Discovery already gets its share at admission
        // time, and pumping it after every retired future would put producer work back on the fast
        // refill path.
        if (advanceDiscoveryWhileWaiting && !advanceDiscoveryWhileWaiting())
        {
          return commitCancelledOrRollback();
        }
        // Another rolling slot may hold the shared credit and can't wake our local pulse, so wait
        // with a timeout.
        completionPulse->waitForChange(completionGeneration, 50);
      }
      continue;
    }
    metadataCreditWaitReason = dedup::ScanWaitReason::None;
    metadataCreditWaitDetail.clear();
    if (batchState == DeduplicateScheduleIndex::BatchState::Exhausted)
    {
      eligibilityDrained = true;
    }
    for (const DeduplicateScheduleEntry& scheduleEntry : std::as_const(scheduleEntries))
    {
      DiscoveredCandidate spooledCandidate;
      const EligibilitySpoolReadResult readResult = eligibilitySpool.readAtOffset(
        scheduleEntry.spoolOffset, &spooledCandidate, &eligibilitySpoolError);
      if (readResult == EligibilitySpoolReadResult::Error)
      {
        return rollbackAndClose(eligibilitySpoolError);
      }
      if (
        spooledCandidate.sourceScopeIndex < 0
        || spooledCandidate.sourceScopeIndex >= static_cast<int>(authorizedScopes.size())
        || spooledCandidate.sourceScopeIndex != scheduleEntry.sourceScopeIndex
        || scheduleEntry.deviceSlot
             != cleanupDeviceSlotsByScope.value(spooledCandidate.sourceScopeIndex, -1))
      {
        return rollbackAndClose(
          QStringLiteral("Scan eligibility spool has an invalid scope binding."));
      }
      if (!completedScopeIndices.contains(spooledCandidate.sourceScopeIndex))
      {
        continue;
      }
      if (!hydrateSpooledCandidate(&spooledCandidate))
      {
        return rollbackAndClose(result.errorMessage);
      }
      if (!admitReplayCandidate(spooledCandidate, sizeof(DeduplicateScheduleEntry)))
      {
        return commitCancelledOrRollback();
      }
      candidateBatch.push_back(std::move(spooledCandidate));
      if (candidateBatch.size() >= replayValidationRefillLimit && !flushReplayCandidateBatch())
      {
        return commitCancelledOrRollback();
      }
    }
  }
  if (!flushReplayCandidateBatch())
  {
    return commitCancelledOrRollback();
  }
  if (result.cancelled)
  {
    eligibilityDrained = true;
  }
  if (cleanupScheduleIndex)
  {
    ++cleanupReplayBatchOrdinal;
  }
}

while (!inFlightCandidateValidations.isEmpty() || !pendingHashCandidates.empty())
{
  if (result.cancelled)
  {
    beginCancellationMode();
  }
  if (!drainCompletedCandidateValidations(true))
  {
    return commitCancelledOrRollback();
  }
  if (!drainPendingHashCandidates(true))
  {
    return commitCancelledOrRollback();
  }
  if (result.cancelled)
  {
    break;
  }
}

while (!inFlightHashTasks.isEmpty())
{
  if (result.cancelled)
  {
    beginCancellationMode();
  }
  if (!result.cancelled)
  {
    if (!waitIfPaused(result.processed, result.total))
    {
      if (!result.errorMessage.isEmpty())
      {
        return rollbackAndClose(result.errorMessage);
      }
      result.cancelled = true;
      beginCancellationMode();
    }
  }
  if (!drainCompletedHashTasks(true))
  {
    return commitCancelledOrRollback();
  }
}
workScheduler->waitForIdle(schedulerTaskGroupId);
  return std::nullopt;
}

}  // namespace scan_internal
