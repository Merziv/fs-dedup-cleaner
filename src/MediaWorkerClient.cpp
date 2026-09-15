#include "MediaWorkerClient.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFileInfo>
#include <QtCore/QThread>
#include <QtCore/qscopeguard.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <limits>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace dedup {
namespace {

#ifdef Q_OS_WIN

// Image decoding remains within the established 512 MiB process ceiling. Qt
// 6.11's FFmpeg backend can map substantially more codec and full-resolution
// frame state before it scales MOV and high-resolution MP4 input: a real MOV
// fixture peaks near 696 MiB. Video workers are serialized by ThumbnailProvider,
// so a 1 GiB per-process ceiling stays a bounded 1 GiB aggregate allowance.
// The deadline, CPU cap, one-process limit, and kill-on-close policy remain
// active for both worker kinds.
constexpr SIZE_T kImageWorkerProcessMemoryLimitBytes = 512ULL * 1024ULL * 1024ULL;
constexpr SIZE_T kVideoWorkerProcessMemoryLimitBytes = 1024ULL * 1024ULL * 1024ULL;

class UniqueHandle final
{
public:
  UniqueHandle() = default;
  explicit UniqueHandle(HANDLE handle) : m_handle(handle)
  {}
  ~UniqueHandle()
  {
    reset();
  }
  UniqueHandle(const UniqueHandle&) = delete;
  UniqueHandle& operator=(const UniqueHandle&) = delete;
  UniqueHandle(UniqueHandle&& other) noexcept : m_handle(other.release())
  {}
  UniqueHandle& operator=(UniqueHandle&& other) noexcept
  {
    if (this != &other)
    {
      reset(other.release());
    }
    return *this;
  }
  [[nodiscard]] bool valid() const
  {
    return m_handle != nullptr && m_handle != INVALID_HANDLE_VALUE;
  }
  [[nodiscard]] HANDLE get() const
  {
    return m_handle;
  }
  [[nodiscard]] HANDLE release()
  {
    return std::exchange(m_handle, INVALID_HANDLE_VALUE);
  }
  void reset(HANDLE replacement = INVALID_HANDLE_VALUE)
  {
    if (valid())
    {
      CloseHandle(m_handle);
    }
    m_handle = replacement;
  }

private:
  HANDLE m_handle = INVALID_HANDLE_VALUE;
};

bool writeAll(const HANDLE handle, const QByteArray& bytes)
{
  qsizetype offset = 0;
  while (offset < bytes.size())
  {
    const DWORD remaining =
      static_cast<DWORD>(qMin<qsizetype>(bytes.size() - offset, std::numeric_limits<DWORD>::max()));
    DWORD written = 0;
    if (
      !WriteFile(handle, bytes.constData() + offset, remaining, &written, nullptr) || written == 0)
    {
      return false;
    }
    offset += static_cast<qsizetype>(written);
  }
  return true;
}

bool drainPipe(const HANDLE pipe, QByteArray* output)
{
  if (output == nullptr)
  {
    return false;
  }
  DWORD available = 0;
  if (!PeekNamedPipe(pipe, nullptr, 0U, nullptr, &available, nullptr))
  {
    return GetLastError() == ERROR_BROKEN_PIPE;
  }
  QByteArray buffer(64 * 1024, Qt::Uninitialized);
  while (available > 0)
  {
    const DWORD requested = qMin<DWORD>(available, static_cast<DWORD>(buffer.size()));
    DWORD read = 0;
    if (!ReadFile(pipe, buffer.data(), requested, &read, nullptr))
    {
      return GetLastError() == ERROR_BROKEN_PIPE;
    }
    if (read == 0)
    {
      break;
    }
    if (output->size() + static_cast<qsizetype>(read) > MediaWorkerMaxFrameBytes + 12U)
    {
      return false;
    }
    output->append(buffer.data(), static_cast<qsizetype>(read));
    available -= qMin(available, read);
    if (!PeekNamedPipe(pipe, nullptr, 0U, nullptr, &available, nullptr))
    {
      return GetLastError() == ERROR_BROKEN_PIPE;
    }
  }
  return true;
}

bool drainPipeToEnd(const HANDLE pipe, QByteArray* output)
{
  if (output == nullptr)
  {
    return false;
  }
  QByteArray buffer(64 * 1024, Qt::Uninitialized);
  for (;;)
  {
    DWORD read = 0;
    if (!ReadFile(pipe, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr))
    {
      return GetLastError() == ERROR_BROKEN_PIPE;
    }
    if (read == 0)
    {
      return true;
    }
    if (output->size() + static_cast<qsizetype>(read) > MediaWorkerMaxFrameBytes + 12U)
    {
      return false;
    }
    output->append(buffer.data(), static_cast<qsizetype>(read));
  }
}

#endif

}  // namespace

MediaWorkerClient::Result MediaWorkerClient::decodeThumbnail(
  const QString& path,
  const QSize& targetSize,
  const MediaWorkerKind kind,
  const std::atomic_bool* cancellationToken) const
{
  Result result;
  QElapsedTimer overallTimer;
  overallTimer.start();
  const auto recordElapsed = qScopeGuard([&]() { result.elapsedMs = overallTimer.elapsed(); });
  if (cancellationToken != nullptr && cancellationToken->load(std::memory_order_acquire))
  {
    result.cancelled = true;
    return result;
  }
  auto requestFrame = encodeMediaWorkerRequest(MediaWorkerRequest{kind, path, targetSize});
  if (!requestFrame)
  {
    result.workerFailed = true;
    result.errorCode = ErrorCode::InvalidRequest;
    return result;
  }

#ifdef Q_OS_WIN
  const QString helperPath = m_options.helperPath.isEmpty()
                               ? QDir(QCoreApplication::applicationDirPath())
                                   .filePath(QStringLiteral("fs_dedup_media_worker.exe"))
                               : QFileInfo(m_options.helperPath).absoluteFilePath();
  if (!QFileInfo::exists(helperPath))
  {
    result.workerFailed = true;
    result.errorCode = ErrorCode::HelperMissing;
    return result;
  }

  SECURITY_ATTRIBUTES security{};
  security.nLength = sizeof(security);
  security.bInheritHandle = TRUE;
  HANDLE childInputRaw = INVALID_HANDLE_VALUE;
  HANDLE parentInputRaw = INVALID_HANDLE_VALUE;
  HANDLE parentOutputRaw = INVALID_HANDLE_VALUE;
  HANDLE childOutputRaw = INVALID_HANDLE_VALUE;
  if (
    !CreatePipe(&childInputRaw, &parentInputRaw, &security, 0U)
    || !CreatePipe(&parentOutputRaw, &childOutputRaw, &security, 0U))
  {
    if (childInputRaw != INVALID_HANDLE_VALUE) CloseHandle(childInputRaw);
    if (parentInputRaw != INVALID_HANDLE_VALUE) CloseHandle(parentInputRaw);
    if (parentOutputRaw != INVALID_HANDLE_VALUE) CloseHandle(parentOutputRaw);
    if (childOutputRaw != INVALID_HANDLE_VALUE) CloseHandle(childOutputRaw);
    result.workerFailed = true;
    result.errorCode = ErrorCode::PipeCreation;
    return result;
  }
  UniqueHandle childInput(childInputRaw);
  UniqueHandle parentInput(parentInputRaw);
  UniqueHandle parentOutput(parentOutputRaw);
  UniqueHandle childOutput(childOutputRaw);
  if (
    !SetHandleInformation(parentInput.get(), HANDLE_FLAG_INHERIT, 0U)
    || !SetHandleInformation(parentOutput.get(), HANDLE_FLAG_INHERIT, 0U))
  {
    result.workerFailed = true;
    result.errorCode = ErrorCode::HandlePolicy;
    return result;
  }

  UniqueHandle nullError(CreateFileW(
    L"NUL",
    GENERIC_WRITE,
    FILE_SHARE_READ | FILE_SHARE_WRITE,
    &security,
    OPEN_EXISTING,
    0U,
    nullptr));
  if (!nullError.valid())
  {
    result.workerFailed = true;
    result.errorCode = ErrorCode::HandlePolicy;
    return result;
  }
  STARTUPINFOEXW startup{};
  startup.StartupInfo.cb = sizeof(startup);
  startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  startup.StartupInfo.hStdInput = childInput.get();
  startup.StartupInfo.hStdOutput = childOutput.get();
  startup.StartupInfo.hStdError = nullError.get();

  // Born inside the job (PROC_THREAD_ATTRIBUTE_JOB_LIST below): if this process dies at any
  // point, even inside CreateProcessW, kill-on-close ends the helper instead of orphaning it.
  UniqueHandle job(CreateJobObjectW(nullptr, nullptr));
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
  limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
                                            | JOB_OBJECT_LIMIT_ACTIVE_PROCESS
                                            | JOB_OBJECT_LIMIT_PROCESS_MEMORY;
  limits.BasicLimitInformation.ActiveProcessLimit = 1;
  limits.ProcessMemoryLimit = kind == MediaWorkerKind::Video
                                ? kVideoWorkerProcessMemoryLimitBytes
                                : kImageWorkerProcessMemoryLimitBytes;
  JOBOBJECT_CPU_RATE_CONTROL_INFORMATION cpu{};
  cpu.ControlFlags = JOB_OBJECT_CPU_RATE_CONTROL_ENABLE | JOB_OBJECT_CPU_RATE_CONTROL_HARD_CAP;
  cpu.CpuRate = 5000U;
  if (
    !job.valid()
    || !SetInformationJobObject(
      job.get(), JobObjectExtendedLimitInformation, &limits, static_cast<DWORD>(sizeof(limits)))
    || !SetInformationJobObject(
      job.get(), JobObjectCpuRateControlInformation, &cpu, static_cast<DWORD>(sizeof(cpu))))
  {
    result.workerFailed = true;
    result.errorCode = ErrorCode::JobPolicy;
    return result;
  }
  HANDLE jobHandle = job.get();

  SIZE_T attributeBytes = 0;
  static_cast<void>(InitializeProcThreadAttributeList(nullptr, 2U, 0U, &attributeBytes));
  if (attributeBytes == 0)
  {
    result.workerFailed = true;
    result.errorCode = ErrorCode::AttributePolicy;
    return result;
  }
  std::vector<std::byte> attributeStorage(attributeBytes);
  startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributeStorage.data());
  if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 2U, 0U, &attributeBytes))
  {
    result.workerFailed = true;
    result.errorCode = ErrorCode::AttributePolicy;
    return result;
  }
  const auto deleteAttributes =
    qScopeGuard([&startup]() { DeleteProcThreadAttributeList(startup.lpAttributeList); });
  std::array<HANDLE, 3> inheritedHandles = {
    startup.StartupInfo.hStdInput,
    startup.StartupInfo.hStdOutput,
    startup.StartupInfo.hStdError,
  };
  if (!UpdateProcThreadAttribute(
        startup.lpAttributeList,
        0U,
        PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
        inheritedHandles.data(),
        inheritedHandles.size() * sizeof(HANDLE),
        nullptr,
        nullptr)
      || !UpdateProcThreadAttribute(
        startup.lpAttributeList,
        0U,
        PROC_THREAD_ATTRIBUTE_JOB_LIST,
        &jobHandle,
        sizeof(jobHandle),
        nullptr,
        nullptr))
  {
    result.workerFailed = true;
    result.errorCode = ErrorCode::AttributePolicy;
    return result;
  }

  PROCESS_INFORMATION processInfo{};
  std::wstring executable = QDir::toNativeSeparators(helperPath).toStdWString();
  std::wstring commandLine = L"\"" + executable + L"\" --stdio";
  if (m_options.backgroundPriority
      && m_options.backgroundPriority->load(std::memory_order_acquire))
  {
    commandLine += L" --background";
  }
  const std::wstring workingDirectory = QCoreApplication::applicationDirPath().toStdWString();
  if (!CreateProcessW(
        executable.c_str(),
        commandLine.data(),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
        nullptr,
        workingDirectory.c_str(),
        &startup.StartupInfo,
        &processInfo))
  {
    result.workerFailed = true;
    result.errorCode = ErrorCode::ProcessLaunch;
    return result;
  }
  UniqueHandle process(processInfo.hProcess);
  UniqueHandle processThread(processInfo.hThread);
  childInput.reset();
  childOutput.reset();

  const auto terminateAndReap = [&](const UINT exitCode) {
    static_cast<void>(TerminateJobObject(job.get(), exitCode));
    if (WaitForSingleObject(process.get(), 250U) != WAIT_OBJECT_0)
    {
      // Terminate the known process handle directly as well and keep the
      // client-side reap bounded so retries never race a still-live helper.
      static_cast<void>(TerminateProcess(process.get(), exitCode));
      static_cast<void>(WaitForSingleObject(process.get(), 750U));
    }
  };

  QElapsedTimer timer;
  timer.start();
  const qint64 timeoutMs = qBound<qint64>(
    50LL,
    kind == MediaWorkerKind::Video ? m_options.videoTimeoutMs : m_options.imageTimeoutMs,
    30000LL);
  std::atomic_bool writeFinished = false;
  std::atomic_bool writeSucceeded = false;
  std::thread writer;
  try
  {
    writer = std::thread([&]() {
      writeSucceeded.store(writeAll(parentInput.get(), *requestFrame), std::memory_order_release);
      writeFinished.store(true, std::memory_order_release);
    });
  }
  catch (const std::system_error&)
  {
    terminateAndReap(1U);
    result.workerFailed = true;
    result.errorCode = ErrorCode::ThreadCreation;
    return result;
  }
  while (!writeFinished.load(std::memory_order_acquire))
  {
    const bool cancelled =
      cancellationToken != nullptr && cancellationToken->load(std::memory_order_acquire);
    const bool timedOut = timer.elapsed() >= timeoutMs;
    if (cancelled || timedOut)
    {
      terminateAndReap(cancelled ? 2U : 3U);
      static_cast<void>(CancelSynchronousIo(writer.native_handle()));
      writer.join();
      result.cancelled = cancelled;
      result.timedOut = timedOut;
      return result;
    }
    QThread::msleep(10U);
  }
  writer.join();
  if (!writeSucceeded.load(std::memory_order_acquire))
  {
    terminateAndReap(1U);
    result.workerFailed = true;
    result.errorCode = ErrorCode::InputWrite;
    return result;
  }
  parentInput.reset();

  QByteArray responseBytes;
  bool finished = false;
  while (!finished)
  {
    if (cancellationToken != nullptr && cancellationToken->load(std::memory_order_acquire))
    {
      terminateAndReap(2U);
      result.cancelled = true;
      return result;
    }
    if (timer.elapsed() >= timeoutMs)
    {
      terminateAndReap(3U);
      result.timedOut = true;
      return result;
    }
    if (!drainPipe(parentOutput.get(), &responseBytes))
    {
      terminateAndReap(4U);
      result.workerFailed = true;
      result.errorCode = ErrorCode::OutputRead;
      return result;
    }
    const DWORD waitResult = WaitForSingleObject(process.get(), 20U);
    if (waitResult == WAIT_OBJECT_0)
    {
      finished = true;
    }
    else if (waitResult != WAIT_TIMEOUT)
    {
      terminateAndReap(5U);
      result.workerFailed = true;
      result.errorCode = ErrorCode::ProcessWait;
      return result;
    }
  }
  if (!drainPipeToEnd(parentOutput.get(), &responseBytes))
  {
    result.workerFailed = true;
    result.errorCode = ErrorCode::OutputRead;
    return result;
  }
  DWORD exitCode = 1U;
  if (!GetExitCodeProcess(process.get(), &exitCode) || exitCode != 0U)
  {
    result.workerFailed = true;
    result.errorCode = ErrorCode::ProcessExit;
    return result;
  }

  auto response = decodeMediaWorkerResponse(responseBytes);
  result.responseByteCount = responseBytes.size();
  if (responseBytes.size() >= 12)
  {
    result.declaredPayloadBytes =
      static_cast<quint32>(static_cast<quint8>(responseBytes.at(8)))
      | (static_cast<quint32>(static_cast<quint8>(responseBytes.at(9))) << 8U)
      | (static_cast<quint32>(static_cast<quint8>(responseBytes.at(10))) << 16U)
      | (static_cast<quint32>(static_cast<quint8>(responseBytes.at(11))) << 24U);
  }
  if (!response || response->status != MediaWorkerStatus::Ok)
  {
    if (response.has_value())
    {
      result.workerStatus = response->status;
      result.decodeRoute = response->decodeRoute;
      result.fallbackAttempted = response->fallbackAttempted;
    }
    result.workerFailed = !response.has_value();
    result.errorCode = response.has_value() ? ErrorCode::None : ErrorCode::Protocol;
    if (!response.has_value())
    {
      result.protocolError = response.error();
    }
    return result;
  }
  result.workerStatus = response->status;
  result.decodeRoute = response->decodeRoute;
  result.fallbackAttempted = response->fallbackAttempted;
  QImage decoded = QImage::fromData(response->pngBytes, "PNG");
  if (
    decoded.isNull() || decoded.size() != response->imageSize
    || decoded.width() > MediaWorkerMaxDimension || decoded.height() > MediaWorkerMaxDimension)
  {
    result.workerFailed = true;
    result.errorCode = ErrorCode::DecodedPayload;
    return result;
  }
  result.image = std::move(decoded);
  return result;
#else
  static_cast<void>(path);
  static_cast<void>(targetSize);
  static_cast<void>(kind);
  result.workerFailed = true;
  result.errorCode = ErrorCode::ProcessLaunch;
  return result;
#endif
}

}  // namespace dedup
