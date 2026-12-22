#include "DatabaseQueryHelperClient.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDebug>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFileInfo>
#include <QtCore/QProcess>
#include <QtCore/QSemaphore>
#include <QtCore/QScopeGuard>
#include <QtCore/QUuid>
#include <algorithm>
#include <limits>
#include <utility>

#ifdef Q_OS_WIN
#include <QtCore/qt_windows.h>
#endif

namespace dedup {
namespace {

using Client = DatabaseQueryHelperClient;

QSemaphore& helperProcessSlot()
{
  static QSemaphore slot(1);
  return slot;
}

bool cancelled(const std::atomic_bool* token)
{
  return token != nullptr && token->load(std::memory_order_acquire);
}

QString helperPath(const Client::Options& options)
{
  return options.helperPath.isEmpty()
           ? QDir(QCoreApplication::applicationDirPath())
               .filePath(QStringLiteral("fs_dedup_database_query_helper.exe"))
           : QFileInfo(options.helperPath).absoluteFilePath();
}

void mergeCacheCleanup(
  DatabaseManager::CacheCleanupResult& destination,
  const DatabaseManager::CacheCleanupResult& source)
{
  destination.checkedPaths += source.checkedPaths;
  destination.removedPaths += source.removedPaths;
  destination.changedPaths += source.changedPaths;
  destination.unresolvedPaths += source.unresolvedPaths;
  destination.groupVerification = destination.groupVerification || source.groupVerification;
  destination.preserveUncertainRows = destination.preserveUncertainRows || source.preserveUncertainRows;
  destination.contentRechecks += source.contentRechecks;
  destination.deferredPathKeys += source.deferredPathKeys;
  if (!source.deferredReason.isEmpty()) destination.deferredReason = source.deferredReason;
  if (source.validationRunId > 0)
    destination.validationRunId = source.validationRunId;
  if (source.targetGeneration > 0)
    destination.targetGeneration = source.targetGeneration;
  destination.stalePathKeys += source.stalePathKeys;
  destination.excludedPathKeys += source.excludedPathKeys;
  destination.changedPathKeys += source.changedPathKeys;
  destination.verifiedPathKeys += source.verifiedPathKeys;
  destination.affectedPathKeys += source.affectedPathKeys;
  destination.affectedDuplicateGroupKeys += source.affectedDuplicateGroupKeys;
  destination.malformedRowsRemoved += source.malformedRowsRemoved;
  destination.duplicateGroupCountDelta += source.duplicateGroupCountDelta;
  destination.affectedDuplicateGroups += source.affectedDuplicateGroups;
  destination.unresolvedFindings += source.unresolvedFindings;
  // Data frames for VerifyCachePage carry the seed so a helper terminated
  // between rows still leaves the parent with an authorized/unavailable
  // scope record.  Treat seeds as a keyed summary rather than appending one
  // copy per row; otherwise a streamed page would apply the same sweep
  // counters repeatedly when the result is persisted.
  for (const auto& incoming : source.sweepSeeds)
  {
    auto existing = std::find_if(
      destination.sweepSeeds.begin(), destination.sweepSeeds.end(),
      [&incoming](const auto& candidate) {
        return candidate.scopePathKey == incoming.scopePathKey;
      });
    if (existing == destination.sweepSeeds.end())
    {
      destination.sweepSeeds.push_back(incoming);
      continue;
    }
    if (!incoming.scopeLocator.isEmpty())
      existing->scopeLocator = incoming.scopeLocator;
    if (incoming.rootVolumeSerial != 0)
      existing->rootVolumeSerial = incoming.rootVolumeSerial;
    if (!incoming.rootFileId.isEmpty())
      existing->rootFileId = incoming.rootFileId;
    existing->authorized = incoming.authorized;
    if (!incoming.lastError.isEmpty())
      existing->lastError = incoming.lastError;
  }
  // A cancelled terminal frame often has the default false value because the
  // helper was stopped while opening the next row.  Never let that frame
  // overwrite a true value from an earlier streamed Data frame (or make an
  // empty cancelled page look exhausted).  A normal terminal frame remains
  // authoritative: an empty lane must still be allowed to transition.
  if (source.cancelled)
    destination.moreRemaining = true;
  else
    destination.moreRemaining = source.moreRemaining;
  destination.cancelled = destination.cancelled || source.cancelled;
  if (!source.resumeAfterPathKey.isEmpty())
    destination.resumeAfterPathKey = source.resumeAfterPathKey;
  if (!source.resumeAfterPathKeyBlob.isEmpty())
  {
    destination.resumeAfterPathKeyBlob = source.resumeAfterPathKeyBlob;
    // Timestamped oldest-first lanes use the full tuple as their durable
    // keyset cursor.  Copy it atomically with the path key, including valid
    // zero values, so a streamed page cannot resume from the beginning.
    destination.resumeAfterLastAttemptMs = source.resumeAfterLastAttemptMs;
    destination.resumeAfterLastSuccessfulMs = source.resumeAfterLastSuccessfulMs;
    destination.resumeAfterFirstIndexedMs = source.resumeAfterFirstIndexedMs;
  }
  if (source.resumeAfterRowId > 0)
    destination.resumeAfterRowId = source.resumeAfterRowId;
  if (!source.errorMessage.isEmpty())
    destination.errorMessage = source.errorMessage;

  for (const auto& incoming : source.sweepProgress)
  {
    auto existing = std::find_if(
      destination.sweepProgress.begin(), destination.sweepProgress.end(),
      [&incoming](const auto& candidate) {
        return candidate.scopePathKey == incoming.scopePathKey;
      });
    if (existing == destination.sweepProgress.end())
    {
      destination.sweepProgress.push_back(incoming);
      continue;
    }
    if (!incoming.cursorPathKey.isEmpty())
      existing->cursorPathKey = incoming.cursorPathKey;
    if (incoming.cursorRowId > 0)
      existing->cursorRowId = incoming.cursorRowId;
    existing->checkedPaths += incoming.checkedPaths;
    existing->removedPaths += incoming.removedPaths;
    existing->changedPaths += incoming.changedPaths;
    existing->unresolvedPaths += incoming.unresolvedPaths;
    existing->completed = incoming.completed;
    existing->moreRemaining = incoming.moreRemaining;
    existing->lastError = incoming.lastError;
  }
}

#ifdef Q_OS_WIN
class UniqueHandle final
{
public:
  UniqueHandle() = default;
  explicit UniqueHandle(HANDLE value) : m_value(value) {}
  ~UniqueHandle()
  {
    if (valid())
      CloseHandle(m_value);
  }
  UniqueHandle(const UniqueHandle&) = delete;
  UniqueHandle& operator=(const UniqueHandle&) = delete;
  UniqueHandle(UniqueHandle&& other) noexcept
    : m_value(std::exchange(other.m_value, nullptr))
  {
  }
  UniqueHandle& operator=(UniqueHandle&& other) noexcept
  {
    if (this != &other)
    {
      if (valid())
        CloseHandle(m_value);
      m_value = std::exchange(other.m_value, nullptr);
    }
    return *this;
  }
  [[nodiscard]] bool valid() const noexcept
  {
    return m_value != nullptr && m_value != INVALID_HANDLE_VALUE;
  }
  [[nodiscard]] HANDLE get() const noexcept { return m_value; }

private:
  HANDLE m_value = nullptr;
};
#endif

bool stopProcess(
  QProcess* process,
  const qint64 graceMs
#ifdef Q_OS_WIN
  , const HANDLE jobHandle = nullptr
#endif
)
{
  if (process == nullptr || process->state() == QProcess::NotRunning)
    return true;
  // Helpers run no event loop, so terminate() (WM_CLOSE) is never seen; graceMs bounds the reap wait.
  process->kill();
  const qint64 grace = qBound<qint64>(0, graceMs, kDatabaseQueryHelperCancellationGraceMs);
  if (grace > 0 && process->waitForFinished(static_cast<int>(grace)))
    return true;

  // QProcess::kill() only requests termination.  Returning immediately after
  // that request leaves the QProcess object alive while its native process is
  // still running and produces "QProcess: Destroyed while process ... is
  // still running" when the caller unwinds.  This is especially common when
  // the query helper is blocked in a native filesystem call.  Always reap the
  // process after the hard kill before allowing QProcess to be destroyed.
  if (process->state() != QProcess::NotRunning)
  {
    process->kill();
    constexpr int kHardTerminationWaitMs = 1000;
    if (process->waitForFinished(kHardTerminationWaitMs))
      return true;

#ifdef Q_OS_WIN
    // TerminateProcess is a defensive second request for a process which did
    // not acknowledge QProcess::kill() within the bounded wait.  The helper is
    // already confined to a one-process job, so this cannot affect unrelated
    // processes.  Give Qt one final bounded wait to observe the native exit.
    HANDLE nativeProcess = OpenProcess(
      PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE,
      FALSE,
      static_cast<DWORD>(process->processId()));
    if (nativeProcess != nullptr)
    {
      static_cast<void>(TerminateProcess(nativeProcess, 1));
      static_cast<void>(WaitForSingleObject(nativeProcess, kHardTerminationWaitMs));
      CloseHandle(nativeProcess);
      if (process->waitForFinished(kHardTerminationWaitMs))
        return true;
    }
#endif

#ifdef Q_OS_WIN
    if (jobHandle != nullptr)
    {
      // The helper is confined to this job.  A second job termination closes
      // the only child even when its stdio thread is wedged.  Keep this reap
      // bounded so shutdown cannot turn into an unbounded wait.
      static_cast<void>(TerminateJobObject(jobHandle, 0xE004U));
    }
    HANDLE finalProcess = OpenProcess(
      PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE,
      FALSE,
      static_cast<DWORD>(process->processId()));
    if (finalProcess != nullptr)
    {
      static_cast<void>(TerminateProcess(finalProcess, 0xE004U));
      static_cast<void>(WaitForSingleObject(finalProcess, 1'000));
      CloseHandle(finalProcess);
    }
    if (process->waitForFinished(1'000))
      return true;
#endif

    // TerminateProcess/TerminateJobObject is decisive for the confined
    // Windows helper in normal operation.  If the OS refuses to report that
    // exit, return the bounded failure to the caller; never wait forever in a
    // destructor or cancellation path.
  }
  return process->state() == QProcess::NotRunning;
}

qint64 boundedStart(const Client::Options& options)
{
  return qBound<qint64>(100, options.startTimeoutMs, kDatabaseQueryHelperStartTimeoutMs);
}

qint64 boundedGrace(const Client::Options& options)
{
  return qBound<qint64>(0, options.cancellationGraceMs, kDatabaseQueryHelperCancellationGraceMs);
}

qint64 boundedWall(
  const Client::Options& options, const DatabaseQueryHelperOperation operation)
{
  if (operation == DatabaseQueryHelperOperation::InspectStorage)
  {
    return qBound<qint64>(100, options.wallTimeoutMs,
                          kDatabaseQueryHelperStorageDiagnosticsTimeoutMs);
  }
  return qBound<qint64>(1000, options.wallTimeoutMs, kDatabaseQueryHelperGroupsLoadWallTimeoutMs);
}

std::expected<DatabaseQueryHelperRequest, QString> authorizeRequest(
  const DatabaseQueryHelperRequest& input)
{
  DatabaseQueryHelperRequest request = input;
  if (request.databasePath.isEmpty())
    return std::unexpected(QStringLiteral("The query helper database path is empty."));
  const QFileInfo info(request.databasePath);
  if (!info.isAbsolute() || !info.exists() || !info.isFile() || info.isSymLink())
    return std::unexpected(QStringLiteral("The query helper database is unavailable or aliased."));
  const QString parentPath = info.absolutePath();
  if (!request.sourceDatabaseIdentity.has_value())
  {
    auto identity = DatabaseStorageManifest::capturePhysicalIdentity(info.absoluteFilePath(), false);
    if (!identity)
      return std::unexpected(identity.error());
    request.sourceDatabaseIdentity = *identity;
  }
  if (!request.sourceParentIdentity.has_value())
  {
    auto identity = DatabaseStorageManifest::capturePhysicalIdentity(parentPath, true);
    if (!identity)
      return std::unexpected(identity.error());
    request.sourceParentIdentity = *identity;
  }
  if (!request.sourceDatabaseIdentity->valid() || request.sourceDatabaseIdentity->directory
      || !request.sourceParentIdentity->valid() || !request.sourceParentIdentity->directory)
    return std::unexpected(QStringLiteral("The query helper source authorization is invalid."));
  if (request.operationId.isEmpty())
    request.operationId = QUuid::createUuid().toString(QUuid::WithoutBraces);
  return request;
}

#ifdef Q_OS_WIN
std::expected<UniqueHandle, QString> confineToJob(const qint64 processId)
{
  UniqueHandle process(OpenProcess(
    PROCESS_SET_QUOTA | PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION,
    FALSE,
    static_cast<DWORD>(processId)));
  UniqueHandle job(CreateJobObjectW(nullptr, nullptr));
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
  limits.BasicLimitInformation.LimitFlags =
    JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_ACTIVE_PROCESS
    | JOB_OBJECT_LIMIT_PROCESS_MEMORY;
  limits.BasicLimitInformation.ActiveProcessLimit = 1;
  limits.ProcessMemoryLimit = static_cast<SIZE_T>(1ULL * 1024ULL * 1024ULL * 1024ULL);
  if (!process.valid() || !job.valid()
      || !SetInformationJobObject(
        job.get(), JobObjectExtendedLimitInformation, &limits,
        static_cast<DWORD>(sizeof(limits)))
      || !AssignProcessToJobObject(job.get(), process.get()))
    return std::unexpected(QStringLiteral("The database query helper could not be confined to a single process."));
  return job;
}
#endif

}  // namespace

Client::Result Client::run(
  const DatabaseQueryHelperRequest& input,
  const std::atomic_bool* cancellationToken,
  const std::function<void(const DatabaseQueryHelperEvent&)>& progressCallback,
  const std::function<void(qint64)>& processStartedCallback) const
{
  Result result;
  result.cacheCleanup.groupVerification =
    input.operation == DatabaseQueryHelperOperation::VerifyDuplicateGroupPage;
  result.cacheCleanup.preserveUncertainRows = input.preserveUncertainRows;
  const bool boundedAdmission =
    input.operation == DatabaseQueryHelperOperation::InspectStorage
    || input.operation == DatabaseQueryHelperOperation::VerifyDuplicateGroupPage;
  // A cancelled patch rolls back and a cancelled build removes its own partial
  // file; a leftover from a killed helper fails the summary-key check later.
  // Only a genuine failure after request dispatch may discard the file.
  // The helper blocks in readBoundedRequestFrames() until stdin closes, so it
  // cannot touch groupsSummaryPath on any earlier error.
  bool helperRequestSent = false;
  const auto removeIncompleteSummary = qScopeGuard([&]() {
    if (helperRequestSent && !result.success && result.errorCode != ErrorCode::Cancelled
        && !input.groupsSummaryPath.isEmpty())
      DuplicateQueryService::removeGroupsSummary(input.groupsSummaryPath);
  });
  QElapsedTimer operationTimer;
  operationTimer.start();
  if (cancelled(cancellationToken))
  {
    result.cancelled = true;
    result.cacheCleanup.cancelled = true;
    result.cacheCleanup.moreRemaining = true;
    result.errorCode = ErrorCode::Cancelled;
    result.errorMessage = QStringLiteral("The database query was cancelled.");
    return result;
  }
  while (true)
  {
    const int slotWaitMs = boundedAdmission
                             ? static_cast<int>(qMin<qint64>(
                                 50,
                                 qMax<qint64>(
                                   1,
                                   boundedWall(m_options, input.operation)
                                     - operationTimer.elapsed())))
                             : 50;
    if (helperProcessSlot().tryAcquire(1, slotWaitMs))
      break;
    if (cancelled(cancellationToken))
    {
      result.cancelled = true;
      result.cacheCleanup.cancelled = true;
      result.cacheCleanup.moreRemaining = true;
      result.errorCode = ErrorCode::Cancelled;
      result.errorMessage = QStringLiteral("The database query was cancelled before helper admission.");
      return result;
    }
    if (boundedAdmission
        && operationTimer.elapsed() >= boundedWall(m_options, input.operation))
    {
      result.helperFailed = true;
      result.errorCode = ErrorCode::TimedOut;
      result.errorMessage = QStringLiteral(
        "The database query helper exceeded its wall-time limit before admission.");
      return result;
    }
  }
  const auto releaseHelperSlot = qScopeGuard([]() { helperProcessSlot().release(); });
  auto authorized = authorizeRequest(input);
  if (!authorized)
  {
    result.errorCode = ErrorCode::InvalidRequest;
    result.errorMessage = authorized.error();
    return result;
  }
  auto requestFrames = encodeDatabaseQueryHelperRequestFrames(*authorized);
  if (!requestFrames)
  {
    result.errorCode = ErrorCode::InvalidRequest;
    result.errorMessage = requestFrames.error();
    return result;
  }
  const QFileInfo helperInfo(helperPath(m_options));
  if (!helperInfo.exists() || !helperInfo.isFile() || helperInfo.isSymLink())
  {
    result.errorCode = ErrorCode::HelperMissing;
    result.errorMessage = QStringLiteral("The database query helper is unavailable at '%1'.")
                            .arg(helperInfo.absoluteFilePath());
    return result;
  }

  QProcess process;
  process.setProgram(helperInfo.absoluteFilePath());
  process.setArguments({QStringLiteral("--stdio-single-operation")});
  process.setWorkingDirectory(QCoreApplication::applicationDirPath());
  process.setProcessChannelMode(QProcess::SeparateChannels);
  QElapsedTimer timer;
  timer.start();
  process.start(QIODevice::ReadWrite);
#ifdef Q_OS_WIN
  UniqueHandle job;
#endif
  // Install the cleanup guard immediately after start.  waitForStarted() may
  // time out while the native process is still in Starting, and QProcess must
  // be reaped on that path as well.
  const auto stopAtReturn = qScopeGuard([&]() {
#ifdef Q_OS_WIN
    static_cast<void>(stopProcess(&process, boundedGrace(m_options), job.get()));
#else
    static_cast<void>(stopProcess(&process, boundedGrace(m_options)));
#endif
  });
  qint64 startTimeout = boundedStart(m_options);
  if (boundedAdmission)
  {
    const qint64 remaining = boundedWall(m_options, input.operation) - operationTimer.elapsed();
    if (remaining <= 0)
    {
      result.helperFailed = true;
      result.errorCode = ErrorCode::TimedOut;
      result.errorMessage = QStringLiteral(
        "The database query helper exceeded its wall-time limit before startup.");
      return result;
    }
    startTimeout = qMin(startTimeout, remaining);
  }
  if (!process.waitForStarted(static_cast<int>(startTimeout)))
  {
    result.helperFailed = true;
    if (boundedAdmission
        && operationTimer.elapsed() >= boundedWall(m_options, input.operation))
    {
      result.errorCode = ErrorCode::TimedOut;
      result.errorMessage = QStringLiteral(
        "The database query helper exceeded its wall-time limit during startup.");
    }
    else
    {
      result.errorCode = ErrorCode::ProcessLaunch;
      result.errorMessage = process.errorString();
    }
    return result;
  }
  result.helperProcessId = static_cast<qint64>(process.processId());
#ifdef Q_OS_WIN
  auto confinedJob = confineToJob(process.processId());
  if (!confinedJob)
  {
    result.helperFailed = true;
    result.errorCode = ErrorCode::JobPolicy;
    result.errorMessage = confinedJob.error();
    return result;
  }
  job = std::move(*confinedJob);
#endif
  if (processStartedCallback)
    processStartedCallback(result.helperProcessId);
  QByteArray requestPayload;
  if (requestFrames->size() == 1)
  {
    requestPayload = requestFrames->constFirst();
  }
  else
  {
    qsizetype totalBytes = 0;
    for (const QByteArray& frame : std::as_const(*requestFrames))
      totalBytes += frame.size() + 1;
    requestPayload.reserve(totalBytes);
    for (const QByteArray& frame : std::as_const(*requestFrames))
    {
      requestPayload.append(frame);
      requestPayload.append('\n');
    }
  }
  if (process.write(requestPayload) != requestPayload.size())
  {
    result.helperFailed = true;
    result.errorCode = ErrorCode::InputWrite;
    result.errorMessage = process.errorString();
    return result;
  }
  helperRequestSent = true;
  process.closeWriteChannel();

  QByteArray output;
  bool protocolFailed = false;
  QString protocolError;
  bool sawResult = false;
  int expectedSequence = 0;
  QString currentCachePath;
  QByteArray currentCachePathKey;
  // A Data frame after the announce means the announced row is done: the helper
  // emits frames only after a row's probe returns. Rows under a skipped folder
  // are never announced, so the cursor alone can run past the announced row.
  bool currentCacheRowDelivered = false;
  QString currentCacheScope;
  qint64 currentCacheRowId = 0;
  qint64 currentCacheLastAttemptMs = 0;
  qint64 currentCacheLastSuccessfulMs = 0;
  qint64 currentCacheFirstIndexedMs = 0;
  const auto consume = [&]() {
    output.append(process.readAllStandardOutput());
    while (!protocolFailed)
    {
      const qsizetype newline = output.indexOf('\n');
      if (newline < 0)
        break;
      const QByteArray line = output.first(newline).trimmed();
      output.remove(0, newline + 1);
      if (line.isEmpty())
        continue;
      if (line.size() > kDatabaseQueryHelperMaxEventBytes)
      {
        protocolFailed = true;
        protocolError = QStringLiteral("A database query helper event is oversized.");
        break;
      }
      auto event = decodeDatabaseQueryHelperEvent(line);
      if (!event)
      {
        protocolFailed = true;
        protocolError = event.error();
        break;
      }
      if (event->sequence != expectedSequence++)
      {
        protocolFailed = true;
        protocolError = QStringLiteral("The database query helper event sequence is invalid.");
        break;
      }
      if (event->operation != input.operation)
      {
        protocolFailed = true;
        protocolError = QStringLiteral("The database query helper event operation is invalid.");
        break;
      }
      if (event->groupScopeDiscoveryComplete
          && (!input.discoverGroupScopes
              || std::any_of(event->groupMemberScopes.cbegin(), event->groupMemberScopes.cend(),
                   [&input](const QString& scope) { return !input.scopes.contains(scope); })))
      {
        protocolFailed = true;
        protocolError = QStringLiteral("The helper discovered an unrequested group scope.");
        break;
      }
      if (input.operation == DatabaseQueryHelperOperation::VerifyDuplicateGroupPage
          && event->type != DatabaseQueryHelperEventType::Progress)
      {
        const auto& cleanup = event->cacheCleanup;
        const bool invalidProof = std::any_of(cleanup.contentRechecks.cbegin(), cleanup.contentRechecks.cend(),
          [&input](const auto& proof) {
            return !input.recheckChangedContent || proof.group.key != input.group.key
              || proof.group.hashHex != input.group.hashHex || proof.group.sizeBytes != input.group.sizeBytes
              || proof.group.mediaType != input.group.mediaType || proof.group.width != input.group.width
              || proof.group.height != input.group.height;
          });
        if (invalidProof || result.cacheCleanup.checkedPaths + cleanup.checkedPaths > input.cacheMaxRows
            || result.cacheCleanup.contentRechecks.size() + cleanup.contentRechecks.size() > input.cacheMaxRows
            || result.cacheCleanup.deferredPathKeys.size() + cleanup.deferredPathKeys.size() > input.cacheMaxRows
            || !cleanup.unresolvedFindings.isEmpty())
        {
          protocolFailed = true;
          protocolError = QStringLiteral("The targeted group verification returned invalid or excessive proofs.");
          break;
        }
      }
      if (sawResult)
      {
        protocolFailed = true;
        protocolError = QStringLiteral("The database query helper emitted data after its result.");
        break;
      }
      if (event->type == DatabaseQueryHelperEventType::Data)
      {
        result.groups += event->groups;
        result.files += event->files;
        result.locations += event->locations;
        const bool fileLoadOperation =
          input.operation == DatabaseQueryHelperOperation::LoadFiles
          || input.operation == DatabaseQueryHelperOperation::LoadBulkFiles;
        const int aggregateFileLimit =
          input.operation == DatabaseQueryHelperOperation::LoadBulkFiles
            ? kDatabaseQueryHelperMaxBulkProbeFiles
            : kDatabaseQueryHelperMaxFiles;
        if (fileLoadOperation && result.files.size() > aggregateFileLimit)
        {
          // LoadBulkFiles deliberately requests one overflow sentinel row,
          // while ordinary file loads retain the actionable limit.  In both
          // cases the controller must never receive an unbounded aggregate
          // assembled from multiple individually valid frames.
          result.files.clear();
          protocolFailed = true;
          protocolError = QStringLiteral(
            "The database query helper returned more than its bounded file response limit.");
          break;
        }
        if (isCacheVerificationOperation(event->operation))
        {
          // Keep the frame boundary. MaintenanceService uses these immutable
          // chunks to commit streamed proofs in bounded batches; retaining
          // only the aggregate would make cancellation after a helper
          // timeout lose the already-proven prefix.
          result.cacheCleanupChunks.push_back(event->cacheCleanup);
          mergeCacheCleanup(result.cacheCleanup, event->cacheCleanup);
          currentCacheRowDelivered = true;
        }
      }
      else if (event->type == DatabaseQueryHelperEventType::Progress)
      {
        if (isCacheVerificationOperation(event->operation)
            && !event->cachePath.isEmpty())
        {
          currentCachePath = event->cachePath;
          currentCachePathKey = event->cachePathKey;
          currentCacheRowDelivered = false;
          currentCacheScope = event->cacheScope;
          currentCacheRowId = event->cacheRowId;
          currentCacheLastAttemptMs = event->cacheLastAttemptMs;
          currentCacheLastSuccessfulMs = event->cacheLastSuccessfulMs;
          currentCacheFirstIndexedMs = event->cacheFirstIndexedMs;
        }
        if (progressCallback)
          progressCallback(*event);
      }
      else
      {
        sawResult = true;
        result.totalGroupCount = event->totalGroupCount;
        result.matchingGroupCount = event->matchingGroupCount;
        result.totalGroupCountKnown = event->totalGroupCountKnown;
        result.overviewMetrics = event->overviewMetrics;
        result.groupKey = event->groupKey;
        result.manifestPath = event->manifestPath;
        result.groupsSummaryCacheHit = event->groupsSummaryCacheHit;
        result.groupsLoadPhaseTimings = event->groupsLoadPhaseTimings;
        result.totalFileCount = event->totalFileCount;
        result.recommendedKeepPath = event->recommendedKeepPath;
        result.directoryIssuePage = event->directoryIssuePage;
        result.directoryIssueCounts = event->directoryIssueCounts;
        result.directoryIssueFound = event->directoryIssueFound;
        result.directoryIssueRecord = event->directoryIssueRecord;
        result.directoryIssueDescendantCount = event->directoryIssueDescendantCount;
        result.storageDiagnostics = event->storageDiagnostics;
        result.groupScopeDiscoveryComplete = event->groupScopeDiscoveryComplete;
        result.groupMemberScopes = event->groupMemberScopes;
        if (isCacheVerificationOperation(event->operation))
          mergeCacheCleanup(result.cacheCleanup, event->cacheCleanup);
        if (event->cancelled)
        {
          result.cancelled = true;
          result.errorCode = ErrorCode::Cancelled;
          result.errorMessage = event->errorMessage;
        }
        else if (!event->success)
        {
          result.errorCode = ErrorCode::OperationFailed;
          result.errorMessage = event->errorMessage;
          // VerifyCachePage emits each completed, root-revalidated row in a
          // Data frame before its final summary.  A root revalidation failure
          // after such a frame is a safe partial result: keep those rows and
          // let the durable cursor retry the outstanding row on the next
          // quantum instead of making MaintenanceService discard them.
          if (event->operation == DatabaseQueryHelperOperation::VerifyCachePage
              && result.cacheCleanup.checkedPaths > 0
              && !result.cacheCleanup.cancelled)
          {
            result.cacheCleanup.moreRemaining = true;
            result.success = true;
            result.helperFailed = true;
          }
        }
        else
        {
          result.success = true;
        }
      }
    }
    if (output.size() > kDatabaseQueryHelperMaxEventBytes)
    {
      protocolFailed = true;
      protocolError = QStringLiteral("The database query helper emitted an incomplete oversized event.");
    }
  };

  // A VerifyCachePage helper may be killed while a native open is blocked.
  // Completed Data frames have already passed the helper's root revalidation,
  // so retain them and turn only the currently outstanding row into an
  // unavailable finding.  This makes the parent apply a cursor that never
  // jumps over completed-but-undelivered rows.
  const auto preserveInterruptedCachePage = [&](const ErrorCode errorCode,
                                                const QString& errorMessage) {
    // A foreground group action must terminate on an incomplete row. Never
    // synthesize an exclusion or a cursor past a timed-out content read.
    if (input.operation == DatabaseQueryHelperOperation::VerifyDuplicateGroupPage)
    {
      result.success = false;
      result.cacheCleanup.moreRemaining = true;
      return false;
    }
    if (input.operation != DatabaseQueryHelperOperation::VerifyCachePage)
      return false;
    if (currentCachePath.isEmpty() || currentCachePathKey.isEmpty())
    {
      if (result.cacheCleanup.checkedPaths <= 0)
        return false;
      result.cacheCleanup.moreRemaining = true;
      result.helperFailed = true;
      result.success = true;
      result.errorCode = errorCode;
      result.errorMessage = errorMessage;
      return true;
    }

    const bool currentAlreadyCompleted =
      currentCacheRowDelivered
      || (result.cacheCleanup.resumeAfterPathKeyBlob == currentCachePathKey
          && result.cacheCleanup.resumeAfterRowId == currentCacheRowId);
    DatabaseManager::CacheCleanupResult timedOut;
    timedOut.preserveUncertainRows = input.preserveUncertainRows;
    timedOut.validationRunId = input.cacheRunId;
    timedOut.targetGeneration = static_cast<qint64>(input.cacheTargetGeneration);
    timedOut.moreRemaining = true;
    timedOut.resumeAfterPathKey = currentCachePath;
    timedOut.resumeAfterPathKeyBlob = currentCachePathKey;
    timedOut.resumeAfterRowId = currentCacheRowId;
    timedOut.resumeAfterLastAttemptMs = currentCacheLastAttemptMs;
    timedOut.resumeAfterLastSuccessfulMs = currentCacheLastSuccessfulMs;
    timedOut.resumeAfterFirstIndexedMs = currentCacheFirstIndexedMs;
    if (!currentAlreadyCompleted)
    {
      timedOut.checkedPaths = 1;
      if (input.preserveUncertainRows)
      {
        timedOut.deferredPathKeys.push_back(currentCachePath);
        timedOut.deferredReason = QStringLiteral("A file could not be verified in time; its cached entry was retained.");
      }
      else
      {
        timedOut.unresolvedPaths = 1;
        timedOut.unresolvedFindings.push_back({
          currentCachePathKey,
          currentCachePath,
          input.cacheScopePathKey,
          currentCacheScope.isEmpty() ? input.cacheScope : currentCacheScope,
          DatabaseManager::CacheCleanupResult::FindingReason::Unavailable,
          QStringLiteral("%1 The cached row was retained.").arg(errorMessage)});
      }
    }
    if (!currentAlreadyCompleted)
    {
      timedOut.sweepProgress.push_back({
        input.cacheScopePathKey,
        currentCacheScope.isEmpty() ? input.cacheScope : currentCacheScope,
        currentCachePathKey,
        currentCacheRowId,
        1,
        0,
        0,
        input.preserveUncertainRows ? 0 : 1,
        false,
        true,
        QStringLiteral("%1 Verification will continue after this row.").arg(errorMessage)});
      // This parent-synthesized outcome is as durable as a helper Data frame.
      // Retain its boundary so MaintenanceService cannot attach the cursor
      // beyond this unresolved row to an earlier 256-row publication payload.
      result.cacheCleanupChunks.push_back(timedOut);
      // Only an undelivered row moves the cursor; a delivered row's cursor would
      // rewind it past later frames.
      mergeCacheCleanup(result.cacheCleanup, timedOut);
    }
    result.cacheCleanup.moreRemaining = true;
    result.helperFailed = true;
    result.success = true;
    result.errorCode = errorCode;
    result.errorMessage = errorMessage;
    return true;
  };

  while (process.state() != QProcess::NotRunning)
  {
    if (cancelled(cancellationToken))
    {
#ifdef Q_OS_WIN
      stopProcess(&process, boundedGrace(m_options), job.get());
#else
      stopProcess(&process, boundedGrace(m_options));
#endif
      // The helper streams every completed verification row as a Data frame.
      // Drain stdout after the kill so the caller can
      // commit that durable prefix before persisting the cancellation.  Do
      // not require a terminal result here: the helper may have been killed
      // while opening the next native path.
      consume();
      result.cancelled = true;
      result.cacheCleanup.cancelled = true;
      result.cacheCleanup.moreRemaining = true;
      result.errorCode = ErrorCode::Cancelled;
      result.errorMessage = QStringLiteral("The database query was cancelled.");
      return result;
    }
    const qint64 elapsed = boundedAdmission
                             ? operationTimer.elapsed()
                             : timer.elapsed();
    if (elapsed >= boundedWall(m_options, input.operation))
    {
#ifdef Q_OS_WIN
      stopProcess(&process, boundedGrace(m_options), job.get());
#else
      stopProcess(&process, boundedGrace(m_options));
#endif
      consume();
      if (sawResult && !protocolFailed)
        return result;
      result.helperFailed = true;
      result.errorCode = ErrorCode::TimedOut;
      result.errorMessage = QStringLiteral("The database query helper exceeded its wall-time limit.");
      static_cast<void>(preserveInterruptedCachePage(
        ErrorCode::TimedOut,
        QStringLiteral(
          "The database query helper timed out after returning completed cache-verification rows.")));
      return result;
    }
    static_cast<void>(process.waitForReadyRead(50));
    consume();
    result.standardError.append(process.readAllStandardError());
    if (result.standardError.size() > 64 * 1024)
      result.standardError = result.standardError.first(64 * 1024);
    if (protocolFailed)
    {
#ifdef Q_OS_WIN
      stopProcess(&process, boundedGrace(m_options), job.get());
#else
      stopProcess(&process, boundedGrace(m_options));
#endif
      result.helperFailed = true;
      result.errorCode = ErrorCode::Protocol;
      result.errorMessage = protocolError;
      static_cast<void>(preserveInterruptedCachePage(result.errorCode, result.errorMessage));
      return result;
    }
  }
  consume();
  result.standardError.append(process.readAllStandardError());
  if (result.standardError.size() > 64 * 1024)
    result.standardError = result.standardError.first(64 * 1024);
  result.exitCode = process.exitCode();
  // The only record of why a helper died: no caller reports exitCode or stderr.
  const auto logHelperFailure = [&result]() {
    qWarning().noquote() << result.errorMessage
                         << QStringLiteral("(exit code 0x%1) stderr:")
                              .arg(static_cast<quint32>(result.exitCode), 8, 16, QLatin1Char('0'))
                         << result.standardError.left(2048);
  };
  if (process.exitStatus() != QProcess::NormalExit)
  {
    result.helperFailed = true;
    result.errorCode = ErrorCode::ProcessCrashed;
    result.errorMessage = QStringLiteral("The database query helper terminated unexpectedly.");
    static_cast<void>(preserveInterruptedCachePage(result.errorCode, result.errorMessage));
    logHelperFailure();
    return result;
  }
  if (!output.trimmed().isEmpty() || protocolFailed || !sawResult)
  {
    result.helperFailed = true;
    result.errorCode = ErrorCode::Protocol;
    result.errorMessage = protocolFailed
                            ? protocolError
                            : (!output.trimmed().isEmpty()
                                 ? QStringLiteral("The database query helper emitted an incomplete event.")
                                 : QStringLiteral("The database query helper returned no result."));
    static_cast<void>(preserveInterruptedCachePage(result.errorCode, result.errorMessage));
    logHelperFailure();
    return result;
  }
  if (result.cancelled)
    return result;
  if (!result.success && result.errorCode == ErrorCode::None)
    result.errorCode = ErrorCode::OperationFailed;
  return result;
}

}  // namespace dedup
