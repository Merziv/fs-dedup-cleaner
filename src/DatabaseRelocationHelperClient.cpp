#include "DatabaseRelocationHelperClient.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFileInfo>
#include <QtCore/QProcess>
#include <QtCore/QScopeGuard>
#include <limits>

#ifdef Q_OS_WIN
#include <QtCore/qt_windows.h>
#endif

namespace dedup {
namespace {

using Client = DatabaseRelocationHelperClient;

bool isCancelled(const std::atomic_bool* token)
{
  return token != nullptr && token->load(std::memory_order_acquire);
}

QString resolvedHelperPath(const Client::Options& options)
{
  return options.helperPath.isEmpty()
           ? QDir(QCoreApplication::applicationDirPath())
               .filePath(QStringLiteral("fs_dedup_database_relocation_helper.exe"))
           : QFileInfo(options.helperPath).absoluteFilePath();
}

void stopProcess(QProcess* process, const qint64 graceMs)
{
  if (process == nullptr || process->state() == QProcess::NotRunning)
  {
    return;
  }
  // Helpers run no event loop, so terminate() (WM_CLOSE) is never seen; graceMs bounds the reap wait.
  process->kill();
  const qint64 boundedGrace = qBound<qint64>(0LL, graceMs, 250LL);
  if (
    boundedGrace > 0
    && process->waitForFinished(static_cast<int>(boundedGrace)))
  {
    return;
  }
  if (process->state() != QProcess::NotRunning)
  {
    // Do not wait for an uncooperative helper after the hard client deadline.
    // The Windows job handle is closed by the caller's scope and carries the
    // kill-on-close policy; QProcess::kill() is the immediate fallback for
    // platforms without that job object.
    process->kill();
    static_cast<void>(process->waitForFinished(0));
  }
}

qint64 boundedStartTimeout(const DatabaseRelocationHelperClient::Options& options)
{
  return qBound<qint64>(100, options.startTimeoutMs, kDatabaseRelocationHelperStartTimeoutMs);
}

qint64 boundedCancelGrace(const DatabaseRelocationHelperClient::Options& options)
{
  return qBound<qint64>(0, options.cancellationGraceMs, kDatabaseRelocationHelperCancellationGraceMs);
}

qint64 operationDeadlineMs(
  const DatabaseRelocationHelperClient::Options& options,
  const DatabaseRelocationHelperRequest& request)
{
  const qint64 validationDeadline =
    qBound<qint64>(1000, options.validationWallTimeoutMs,
                   kDatabaseRelocationHelperValidationWallTimeoutMs);
  const qint64 requestedValidationDeadline = qBound<qint64>(
    1000,
    request.resourceBudget.validationWallTimeMs,
    kDatabaseRelocationHelperValidationWallTimeoutMs);
  if (request.operation != DatabaseRelocationHelperOperation::Prepare)
  {
    return qMin(validationDeadline, requestedValidationDeadline);
  }

  qint64 bytes = request.estimatedSnapshotBytes;
  if (bytes < 0 && !request.sourceDatabasePath.isEmpty())
  {
    bytes = QFileInfo(request.sourceDatabasePath).size();
  }
  bytes = qMax<qint64>(0, bytes);
  constexpr qint64 kBaseCopyBudgetMs = 2LL * 60LL * 1000LL;
  constexpr qint64 kMinimumCopyBudgetMs = 5LL * 60LL * 1000LL;
  const qint64 throughput = kDatabaseRelocationHelperCopyMinimumBytesPerSecond;
  const qint64 seconds =
    bytes / throughput + static_cast<qint64>((bytes % throughput) != 0);
  const qint64 derived =
    seconds > (std::numeric_limits<qint64>::max() - kBaseCopyBudgetMs) / 1000
      ? std::numeric_limits<qint64>::max()
      : kBaseCopyBudgetMs + seconds * 1000;
  const qint64 cap = qBound<qint64>(
    kMinimumCopyBudgetMs,
    qMin(options.copyDeadlineCapMs, request.resourceBudget.copyDeadlineCapMs),
    kDatabaseRelocationHelperCopyDeadlineCapMs);
  return qMin(cap, qMax(kMinimumCopyBudgetMs, derived));
}

#ifdef Q_OS_WIN
class UniqueHandle final
{
public:
  UniqueHandle() = default;
  explicit UniqueHandle(HANDLE handle) : m_handle(handle)
  {}
  ~UniqueHandle()
  {
    if (valid())
    {
      CloseHandle(m_handle);
    }
  }
  UniqueHandle(const UniqueHandle&) = delete;
  UniqueHandle& operator=(const UniqueHandle&) = delete;
  UniqueHandle(UniqueHandle&& other) noexcept : m_handle(std::exchange(other.m_handle, nullptr))
  {}
  UniqueHandle& operator=(UniqueHandle&& other) noexcept
  {
    if (this != &other)
    {
      if (valid())
      {
        CloseHandle(m_handle);
      }
      m_handle = std::exchange(other.m_handle, nullptr);
    }
    return *this;
  }
  [[nodiscard]] bool valid() const noexcept
  {
    return m_handle != nullptr && m_handle != INVALID_HANDLE_VALUE;
  }
  [[nodiscard]] HANDLE get() const noexcept { return m_handle; }

private:
  HANDLE m_handle = nullptr;
};

std::expected<UniqueHandle, QString> confineProcessToJob(
  const qint64 processId, const DatabaseRelocationHelperResourceBudget& budget)
{
  UniqueHandle process(OpenProcess(
    PROCESS_SET_QUOTA | PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION,
    FALSE,
    static_cast<DWORD>(processId)));
  UniqueHandle job(CreateJobObjectW(nullptr, nullptr));
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
  limits.BasicLimitInformation.LimitFlags =
    JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_ACTIVE_PROCESS
    | JOB_OBJECT_LIMIT_PROCESS_MEMORY | JOB_OBJECT_LIMIT_JOB_TIME;
  limits.BasicLimitInformation.ActiveProcessLimit = static_cast<DWORD>(budget.processLimit);
  limits.BasicLimitInformation.PerJobUserTimeLimit.QuadPart =
    static_cast<LONGLONG>(budget.validationCpuTimeMs) * 10'000LL;
  limits.ProcessMemoryLimit = static_cast<SIZE_T>(budget.helperMemoryBytes);
  if (
    !process.valid() || !job.valid()
    || !SetInformationJobObject(
      job.get(), JobObjectExtendedLimitInformation, &limits, static_cast<DWORD>(sizeof(limits)))
    )
  {
    return std::unexpected(
      QStringLiteral("The relocation helper could not be confined to its resource job (%1).")
        .arg(GetLastError()));
  }
  JOBOBJECT_CPU_RATE_CONTROL_INFORMATION cpu{};
  cpu.ControlFlags = JOB_OBJECT_CPU_RATE_CONTROL_ENABLE | JOB_OBJECT_CPU_RATE_CONTROL_HARD_CAP;
  cpu.CpuRate = static_cast<DWORD>(budget.cpuHardCapPercent * 100);
  if (
    !SetInformationJobObject(
      job.get(), JobObjectCpuRateControlInformation, &cpu, static_cast<DWORD>(sizeof(cpu)))
    || !AssignProcessToJobObject(job.get(), process.get()))
  {
    return std::unexpected(
      QStringLiteral("The relocation helper could not be confined to its single-process job (%1).")
        .arg(GetLastError()));
  }
  return job;
}

std::optional<QString> exceededJobLimit(HANDLE job)
{
  JOBOBJECT_LIMIT_VIOLATION_INFORMATION violation{};
  if (
    job == nullptr
    || !QueryInformationJobObject(
      job,
      JobObjectLimitViolationInformation,
      &violation,
      static_cast<DWORD>(sizeof(violation)),
      nullptr)
    || violation.ViolationLimitFlags == 0)
  {
    return std::nullopt;
  }
  if ((violation.ViolationLimitFlags & JOB_OBJECT_LIMIT_PROCESS_MEMORY) != 0)
  {
    return QStringLiteral("helper memory");
  }
  if ((violation.ViolationLimitFlags & JOB_OBJECT_LIMIT_JOB_TIME) != 0)
  {
    return QStringLiteral("process CPU time");
  }
  if ((violation.ViolationLimitFlags & JOB_OBJECT_LIMIT_ACTIVE_PROCESS) != 0)
  {
    return QStringLiteral("process count");
  }
  return QStringLiteral("job resource policy");
}
#endif

}  // namespace

Client::Result Client::run(
  const DatabaseRelocationHelperRequest& request,
  const std::atomic_bool* cancellationToken,
  const std::function<void(const DatabaseRelocationHelperEvent&)>& progressCallback) const
{
  Result result;
  if (isCancelled(cancellationToken))
  {
    result.cancelled = true;
    result.errorCode = ErrorCode::Cancelled;
    result.errorMessage = QStringLiteral("Database relocation was cancelled.");
    return result;
  }
  auto requestBytes = encodeDatabaseRelocationHelperRequest(request);
  if (!requestBytes)
  {
    result.errorCode = ErrorCode::InvalidRequest;
    result.errorMessage = requestBytes.error();
    return result;
  }
  const QString helperPath = resolvedHelperPath(m_options);
  const QFileInfo helper(helperPath);
  if (!helper.exists() || !helper.isFile() || helper.isSymLink())
  {
    result.errorCode = ErrorCode::HelperMissing;
    result.errorMessage =
      QStringLiteral("The database relocation helper is unavailable at '%1'.").arg(helperPath);
    return result;
  }

  QProcess process;
  process.setProgram(helper.absoluteFilePath());
  process.setArguments({QStringLiteral("--stdio-single-operation")});
  process.setWorkingDirectory(QCoreApplication::applicationDirPath());
  process.setProcessChannelMode(QProcess::SeparateChannels);
  QElapsedTimer deadlineTimer;
  deadlineTimer.start();
  const qint64 deadlineMs = operationDeadlineMs(m_options, request);
  process.start(QIODevice::ReadWrite);
  if (
    !process.waitForStarted(static_cast<int>(qMin(
      boundedStartTimeout(m_options), request.resourceBudget.startTimeoutMs))))
  {
    result.helperFailed = true;
    result.errorCode = ErrorCode::ProcessLaunch;
    result.errorMessage = process.errorString();
    return result;
  }
  const auto stopOnReturn = qScopeGuard([&]() {
    stopProcess(
      &process,
      qMin(boundedCancelGrace(m_options), request.resourceBudget.cancellationGraceMs));
  });

#ifdef Q_OS_WIN
  auto job = confineProcessToJob(process.processId(), request.resourceBudget);
  if (!job)
  {
    result.helperFailed = true;
    result.errorCode = ErrorCode::JobPolicy;
    result.errorMessage = job.error();
    return result;
  }
#endif

  if (process.write(*requestBytes) != requestBytes->size())
  {
    result.helperFailed = true;
    result.errorCode = ErrorCode::InputWrite;
    result.errorMessage = process.errorString();
    return result;
  }
  while (process.bytesToWrite() > 0)
  {
    if (isCancelled(cancellationToken))
    {
      result.cancelled = true;
      result.errorCode = ErrorCode::Cancelled;
      result.errorMessage = QStringLiteral("Database relocation was cancelled.");
      return result;
    }
    if (deadlineTimer.elapsed() >= deadlineMs)
    {
      stopProcess(
        &process,
        qMin(boundedCancelGrace(m_options), request.resourceBudget.cancellationGraceMs));
      result.helperFailed = true;
      result.errorCode = ErrorCode::TimedOut;
      result.exceededLimit = QStringLiteral("wall time");
      result.errorMessage = QStringLiteral(
        "The database relocation helper exceeded its wall-time limit.");
      return result;
    }
    if (!process.waitForBytesWritten(100))
    {
      result.helperFailed = true;
      result.errorCode = ErrorCode::InputWrite;
      result.errorMessage = process.errorString();
      return result;
    }
  }
  process.closeWriteChannel();

  QByteArray outputBuffer;
  bool sawResult = false;
  bool protocolFailed = false;
  QString protocolError;
  const auto consumeOutput = [&]() {
    outputBuffer.append(process.readAllStandardOutput());
    while (true)
    {
      const qsizetype newline = outputBuffer.indexOf('\n');
      if (newline < 0)
      {
        break;
      }
      const QByteArray line = outputBuffer.first(newline).trimmed();
      outputBuffer.remove(0, newline + 1);
      if (line.isEmpty())
      {
        continue;
      }
      if (line.size() > kDatabaseRelocationHelperMaxEventBytes)
      {
        protocolFailed = true;
        protocolError = QStringLiteral("A relocation helper event is oversized.");
        return;
      }
      auto event = decodeDatabaseRelocationHelperEvent(line);
      if (!event)
      {
        protocolFailed = true;
        protocolError = event.error();
        return;
      }
      if (sawResult)
      {
        protocolFailed = true;
        protocolError = QStringLiteral("The relocation helper emitted data after its result.");
        return;
      }
      if (event->type == DatabaseRelocationHelperEventType::Result)
      {
        sawResult = true;
        result.finalEvent = *event;
      }
      else if (progressCallback)
      {
        progressCallback(*event);
      }
    }
    if (outputBuffer.size() > kDatabaseRelocationHelperMaxEventBytes)
    {
      protocolFailed = true;
      protocolError = QStringLiteral("A relocation helper event is oversized.");
    }
  };

  while (process.state() != QProcess::NotRunning)
  {
    if (isCancelled(cancellationToken))
    {
      stopProcess(
        &process,
        qMin(boundedCancelGrace(m_options), request.resourceBudget.cancellationGraceMs));
      result.cancelled = true;
      result.errorCode = ErrorCode::Cancelled;
      result.errorMessage = QStringLiteral("Database relocation was cancelled.");
      return result;
    }
    if (deadlineTimer.elapsed() >= deadlineMs)
    {
      stopProcess(
        &process,
        qMin(boundedCancelGrace(m_options), request.resourceBudget.cancellationGraceMs));
      result.helperFailed = true;
      result.errorCode = ErrorCode::TimedOut;
      result.exceededLimit = QStringLiteral("wall time");
      result.errorMessage = QStringLiteral(
        "The database relocation helper exceeded its wall-time limit.");
      return result;
    }
    static_cast<void>(process.waitForReadyRead(50));
    consumeOutput();
    result.standardError.append(process.readAllStandardError());
    if (result.standardError.size() > 64 * 1024)
    {
      result.standardError = result.standardError.first(64 * 1024);
    }
    if (protocolFailed)
    {
      result.helperFailed = true;
      result.errorCode = ErrorCode::Protocol;
      result.errorMessage = protocolError;
      return result;
    }
  }
  consumeOutput();
  result.standardError.append(process.readAllStandardError());
  result.exitCode = process.exitCode();
#ifdef Q_OS_WIN
  if (const auto limit = exceededJobLimit(job->get()); limit.has_value())
  {
    result.helperFailed = true;
    result.errorCode = ErrorCode::ResourceLimit;
    result.exceededLimit = *limit;
    result.errorMessage =
      QStringLiteral("The database relocation helper exceeded its %1 limit.").arg(*limit);
    return result;
  }
#endif
  if (!outputBuffer.trimmed().isEmpty())
  {
    protocolFailed = true;
    protocolError = QStringLiteral("The relocation helper emitted an incomplete event.");
  }
  if (protocolFailed || !sawResult)
  {
    result.helperFailed = true;
    result.errorCode = ErrorCode::Protocol;
    result.errorMessage =
      protocolFailed ? protocolError : QStringLiteral("The relocation helper returned no result.");
    return result;
  }
  if (process.exitStatus() != QProcess::NormalExit)
  {
    result.helperFailed = true;
    result.errorCode = ErrorCode::ProcessCrashed;
    result.errorMessage = QStringLiteral("The database relocation helper terminated unexpectedly.");
    return result;
  }

  const bool structuredSuccess = result.finalEvent->success;
  const bool structuredCancelled = result.finalEvent->cancelled;
  const bool structuredTimedOut = result.finalEvent->timedOut;
  const bool structuredResourceLimited = result.finalEvent->resourceLimited;
  if (
    (structuredSuccess && result.exitCode != 0)
    || (structuredCancelled && result.exitCode != 4)
    || (structuredTimedOut && result.exitCode != 6)
    || (structuredResourceLimited && result.exitCode != 7)
    || (!structuredSuccess && !structuredCancelled && !structuredTimedOut
        && !structuredResourceLimited && result.exitCode != 2 && result.exitCode != 3))
  {
    result.helperFailed = true;
    result.errorCode = ErrorCode::UnexpectedExit;
    result.errorMessage =
      QStringLiteral("The database relocation helper returned inconsistent status %1.")
        .arg(result.exitCode);
    return result;
  }
  if (structuredCancelled)
  {
    result.cancelled = true;
    result.errorCode = ErrorCode::Cancelled;
    result.errorMessage = result.finalEvent->errorMessage;
    return result;
  }
  if (structuredTimedOut)
  {
    result.helperFailed = true;
    result.errorCode = ErrorCode::TimedOut;
    result.exceededLimit = result.finalEvent->exceededLimit;
    result.errorMessage = result.finalEvent->errorMessage;
    return result;
  }
  if (structuredResourceLimited)
  {
    result.helperFailed = true;
    result.errorCode = ErrorCode::ResourceLimit;
    result.exceededLimit = result.finalEvent->exceededLimit;
    result.errorMessage = result.finalEvent->errorMessage;
    return result;
  }
  if (!structuredSuccess)
  {
    result.errorCode = ErrorCode::OperationFailed;
    result.errorMessage = result.finalEvent->errorMessage;
    return result;
  }
  result.success = true;
  result.errorCode = ErrorCode::None;
  return result;
}

}  // namespace dedup
