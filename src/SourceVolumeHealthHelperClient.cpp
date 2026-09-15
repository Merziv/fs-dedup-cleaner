#include "SourceVolumeHealthHelperClient.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFileInfo>
#include <QtCore/QProcess>
#include <QtCore/QScopeGuard>

#include <algorithm>
#include <utility>

#ifdef Q_OS_WIN
#include <QtCore/qt_windows.h>
#endif

namespace dedup {
namespace {

bool isCancelled(const std::atomic_bool* token)
{
  return token != nullptr && token->load(std::memory_order_acquire);
}

QString helperPath(const SourceVolumeHealthHelperClient::Options& options)
{
  return options.helperPath.isEmpty()
           ? QDir(QCoreApplication::applicationDirPath())
               .filePath(QStringLiteral("fs_dedup_source_volume_health_helper.exe"))
           : QFileInfo(options.helperPath).absoluteFilePath();
}

#ifdef Q_OS_WIN
class JobHandle final
{
public:
  JobHandle() = default;
  explicit JobHandle(HANDLE handle) : m_handle(handle) {}
  ~JobHandle()
  {
    if (m_handle != nullptr)
    {
      CloseHandle(m_handle);
    }
  }
  JobHandle(const JobHandle&) = delete;
  JobHandle& operator=(const JobHandle&) = delete;
  JobHandle(JobHandle&& other) noexcept : m_handle(std::exchange(other.m_handle, nullptr)) {}
  JobHandle& operator=(JobHandle&& other) noexcept
  {
    if (this != &other)
    {
      if (m_handle != nullptr)
      {
        CloseHandle(m_handle);
      }
      m_handle = std::exchange(other.m_handle, nullptr);
    }
    return *this;
  }
  [[nodiscard]] HANDLE get() const noexcept { return m_handle; }
  [[nodiscard]] bool valid() const noexcept
  {
    return m_handle != nullptr && m_handle != INVALID_HANDLE_VALUE;
  }

private:
  HANDLE m_handle = nullptr;
};

std::expected<JobHandle, QString> confineToJob(
  const qint64 processId, const SourceVolumeHealthHelperClient::Options& options)
{
  JobHandle process(OpenProcess(
    PROCESS_SET_QUOTA | PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION,
    FALSE,
    static_cast<DWORD>(processId)));
  JobHandle job(CreateJobObjectW(nullptr, nullptr));
  if (!process.valid() || !job.valid())
  {
    return std::unexpected(
      QStringLiteral("The source-volume health helper process could not be opened (%1).")
        .arg(GetLastError()));
  }

  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
  limits.BasicLimitInformation.LimitFlags =
    JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_ACTIVE_PROCESS
    | JOB_OBJECT_LIMIT_PROCESS_MEMORY | JOB_OBJECT_LIMIT_JOB_TIME;
  limits.BasicLimitInformation.ActiveProcessLimit = 1;
  limits.BasicLimitInformation.PerJobUserTimeLimit.QuadPart = 5LL * 10'000'000LL;
  limits.ProcessMemoryLimit = static_cast<SIZE_T>(kSourceVolumeHealthHelperMemoryBytes);
  if (!SetInformationJobObject(
        job.get(),
        JobObjectExtendedLimitInformation,
        &limits,
        static_cast<DWORD>(sizeof(limits))))
  {
    return std::unexpected(
      QStringLiteral("The source-volume health helper job could not be configured (%1).")
        .arg(GetLastError()));
  }
  JOBOBJECT_CPU_RATE_CONTROL_INFORMATION cpu{};
  cpu.ControlFlags = JOB_OBJECT_CPU_RATE_CONTROL_ENABLE | JOB_OBJECT_CPU_RATE_CONTROL_HARD_CAP;
  cpu.CpuRate = 10000;
  if (!SetInformationJobObject(
        job.get(),
        JobObjectCpuRateControlInformation,
        &cpu,
        static_cast<DWORD>(sizeof(cpu)))
      || !AssignProcessToJobObject(job.get(), process.get()))
  {
    return std::unexpected(
      QStringLiteral("The source-volume health helper could not be confined (%1).")
        .arg(GetLastError()));
  }
  static_cast<void>(options);
  return job;
}
#endif

bool stopProcess(
  QProcess* process,
  const qint64 graceMs
#ifdef Q_OS_WIN
  , const HANDLE job
#endif
)
{
  if (process == nullptr || process->state() == QProcess::NotRunning)
  {
    return true;
  }

  // Always let QProcess observe the native exit before its destructor runs.
  // A single waitForFinished() is not sufficient here: Windows can deliver
  // the process signal just after the wait interval expires, which used to
  // leave a short-lived child behind and produce "QProcess: Destroyed while
  // process is still running" during shutdown.  Poll in small increments so
  // the caller remains bounded while the event dispatcher can reap the child.
  const auto waitForExit = [process](const qint64 timeoutMs) {
    QElapsedTimer timer;
    timer.start();
    while (process->state() != QProcess::NotRunning)
    {
      const qint64 remaining = timeoutMs - timer.elapsed();
      if (remaining <= 0)
      {
        break;
      }
      static_cast<void>(process->waitForFinished(static_cast<int>(qMin<qint64>(remaining, 50))));
    }
    return process->state() == QProcess::NotRunning;
  };

  // Helpers run no event loop, so terminate() (WM_CLOSE) is never seen; graceMs bounds the reap wait.
  process->kill();
  const qint64 boundedGrace = qBound<qint64>(qint64{0}, graceMs, qint64{250});
  if (boundedGrace > 0 && waitForExit(boundedGrace))
  {
    return true;
  }
#ifdef Q_OS_WIN
  if (job != nullptr)
  {
    static_cast<void>(TerminateJobObject(job, 0xE002U));
  }
#endif
  process->kill();
  // QProcess must observe the native child exit before it is destroyed.  The
  // job has already made the child kill-on-close, so this wait is bounded and
  // cannot turn a WMI hang into an unbounded AppController destructor wait.
  if (waitForExit(5'000))
  {
    return true;
  }

#ifdef Q_OS_WIN
  // TerminateJobObject/process->kill() should be decisive, but retain a
  // final bounded reap attempt for a helper that is exiting through a broken
  // console/COM teardown path.  Returning while QProcess still owns a live
  // child is worse than spending this explicit, finite safety budget.
  if (job != nullptr)
  {
    static_cast<void>(TerminateJobObject(job, 0xE003U));
  }
  static_cast<void>(process->kill());
  return waitForExit(1'000);
#else
  return false;
#endif
}

}  // namespace

SourceVolumeHealthHelperClient::Result SourceVolumeHealthHelperClient::run(
  const QStringList& locators, const std::atomic_bool* cancellationToken) const
{
  Result result;
  if (isCancelled(cancellationToken))
  {
    result.cancelled = true;
    result.errorMessage = QStringLiteral("Source-volume health probing was cancelled.");
    return result;
  }

  SourceVolumeHealthHelperRequest request;
  request.locators = locators;
  request.timeoutMs = qMin<qint64>(m_options.wallTimeoutMs, kSourceVolumeHealthHelperTimeoutMs);
  const auto encoded = encodeSourceVolumeHealthHelperRequest(request);
  if (!encoded)
  {
    result.errorMessage = encoded.error();
    return result;
  }
  const QFileInfo helper(QFileInfo(helperPath(m_options)).absoluteFilePath());
  if (!helper.exists() || !helper.isFile() || helper.isSymLink())
  {
    result.helperFailed = true;
    result.errorMessage =
      QStringLiteral("The source-volume health helper is unavailable at '%1'.")
        .arg(helper.absoluteFilePath());
    return result;
  }

  QProcess process;
  process.setProgram(helper.absoluteFilePath());
  process.setArguments({QStringLiteral("--stdio-single-operation")});
  process.setWorkingDirectory(QCoreApplication::applicationDirPath());
  process.setProcessChannelMode(QProcess::SeparateChannels);
  process.start(QIODevice::ReadWrite);
  const qint64 startTimeout =
    qBound<qint64>(qint64{100}, m_options.startTimeoutMs, qint64{2'000});
  if (!process.waitForStarted(static_cast<int>(startTimeout)))
  {
    result.helperFailed = true;
    result.errorMessage = process.errorString();
    return result;
  }
  result.helperProcessId = process.processId();

#ifdef Q_OS_WIN
  auto job = confineToJob(process.processId(), m_options);
  if (!job)
  {
    result.helperFailed = true;
    result.errorMessage = job.error();
    stopProcess(&process, m_options.cancellationGraceMs, nullptr);
    return result;
  }
  const HANDLE jobHandle = job->get();
#else
  const auto stopWithoutJob = [&process](const qint64 graceMs) {
    return stopProcess(&process, graceMs);
  };
#endif
  const auto stopOnReturn = qScopeGuard([&]() {
#ifdef Q_OS_WIN
    stopProcess(&process, m_options.cancellationGraceMs, jobHandle);
#else
    stopWithoutJob(m_options.cancellationGraceMs);
#endif
  });

  QByteArray line = *encoded;
  line.append('\n');
  if (process.write(line) != line.size() || !process.waitForBytesWritten(500))
  {
    result.helperFailed = true;
    result.errorMessage = process.errorString();
    return result;
  }
  process.closeWriteChannel();

  QElapsedTimer timer;
  timer.start();
  const qint64 deadline =
    qBound<qint64>(qint64{100}, m_options.wallTimeoutMs, qint64{5'000});
  QByteArray responseLine;
  while (responseLine.isEmpty())
  {
    if (isCancelled(cancellationToken))
    {
      result.cancelled = true;
      result.errorMessage = QStringLiteral("Source-volume health probing was cancelled.");
      return result;
    }
    const qint64 remaining = deadline - timer.elapsed();
    if (remaining <= 0)
    {
      result.timedOut = true;
      result.errorMessage = QStringLiteral("Source-volume health probing timed out.");
      return result;
    }
    if (process.canReadLine())
    {
      responseLine = process.readLine(kSourceVolumeHealthHelperMaxResultBytes + 1);
      break;
    }
    if (!process.waitForReadyRead(static_cast<int>(qMin<qint64>(remaining, 50)))
        && process.state() == QProcess::NotRunning)
    {
      break;
    }
  }

  if (responseLine.isEmpty())
  {
    result.helperFailed = true;
    result.errorMessage = process.errorString().isEmpty()
                            ? QStringLiteral("The source-volume health helper exited without a result.")
                            : process.errorString();
    return result;
  }
  const auto decoded = decodeSourceVolumeHealthHelperResponse(responseLine.trimmed());
  if (!decoded)
  {
    result.helperFailed = true;
    result.errorMessage = decoded.error();
    return result;
  }
  result.success = decoded->success;
  result.cancelled = decoded->cancelled;
  result.timedOut = decoded->timedOut;
  result.errorMessage = decoded->errorMessage;
  result.probe = decoded->probe;
  static_cast<void>(process.waitForFinished(500));
  return result;
}

}  // namespace dedup
