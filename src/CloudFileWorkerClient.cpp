#include "CloudFileWorkerClient.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QThread>
#include <QtCore/QScopeGuard>
#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>
#include <vector>
#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace dedup {
namespace {
#ifdef Q_OS_WIN
HANDLE native(const NativeFileHandle& value) { return reinterpret_cast<HANDLE>(value.get()); }
NativeFileHandle own(HANDLE value) { return NativeFileHandle(reinterpret_cast<std::uintptr_t>(value)); }
struct QuarantinedWorker { NativeFileHandle process; NativeFileHandle job; };
struct WorkerRegistry
{
  std::mutex mutex;
  unsigned active = 0;
  std::vector<QuarantinedWorker> quarantined;
  void reap()
  {
    std::erase_if(quarantined, [](const auto& worker) {
      return WaitForSingleObject(native(worker.process), 0) == WAIT_OBJECT_0;
    });
  }
};
WorkerRegistry& registry()
{
  // Destruction must never wait for provider-owned kernel I/O at application shutdown.
  static auto* value = new WorkerRegistry;
  return *value;
}
constexpr unsigned kMaximumCloudProcesses = 2;
bool tryAdmit()
{
  auto& state = registry(); const std::scoped_lock lock(state.mutex); state.reap();
  if (state.active + state.quarantined.size() >= kMaximumCloudProcesses) return false;
  ++state.active; return true;
}
QString number(HANDLE value) { return QString::number(reinterpret_cast<quintptr>(value)); }
#endif
}

bool CloudFileWorkerClient::available()
{
#ifdef Q_OS_WIN
  auto& state = registry(); const std::scoped_lock lock(state.mutex); state.reap();
  return state.active + state.quarantined.size() < kMaximumCloudProcesses;
#else
  return false;
#endif
}

CloudFileWorkerResult CloudFileWorkerClient::run(
  const InspectedFile& authorizedRoot, const CloudFileWorkerRequest& request,
  const std::atomic_bool* cancellationToken, const ProgressCallback& onProgress,
  const DirectoryBatchCallback& onDirectoryBatch,
  const std::function<bool()>& cancellationObserver) const
{
  CloudFileWorkerResult result;
  if (!validateCloudFileRequest(request, &result.error) || !authorizedRoot.handle.valid())
  { result.status = CloudFileStatus::InvalidRequest; return result; }
  const auto cancelled = [&] {
    return (cancellationToken && cancellationToken->load(std::memory_order_acquire))
      || (cancellationObserver && cancellationObserver());
  };
  if (cancelled()) { result.status = CloudFileStatus::Cancelled; return result; }
#ifndef Q_OS_WIN
  result.error = QStringLiteral("Cloud files require Windows."); return result;
#else
  if (!tryAdmit())
  { result.error = QStringLiteral("Cloud worker capacity is occupied; work remains pending."); return result; }
  const auto releaseAdmission = qScopeGuard([] {
    auto& state = registry(); const std::scoped_lock lock(state.mutex); --state.active;
  });
  const QString helper = m_options.helperPath.isEmpty()
    ? QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("fsdc_cloud_file_worker.exe"))
    : QFileInfo(m_options.helperPath).absoluteFilePath();
  if (!QFileInfo(helper).isFile()) { result.error = QStringLiteral("Cloud file worker is unavailable."); return result; }

  HANDLE rootRaw = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), native(authorizedRoot.handle), GetCurrentProcess(),
                       &rootRaw, 0, TRUE, DUPLICATE_SAME_ACCESS))
  { result.error = QStringLiteral("Cannot duplicate the authorized cloud anchor."); return result; }
  NativeFileHandle root = own(rootRaw);
  QJsonObject envelope = cloudRequestToJson(request);
  envelope.insert("root", cloudIdentityToJson(authorizedRoot.identity));
  QJsonArray ancestors;
  for (const auto& identity : authorizedRoot.ancestorIdentities) ancestors.append(cloudIdentityToJson(identity));
  envelope.insert("ancestors", ancestors);
  const QByteArray bytes = QJsonDocument(envelope).toJson(QJsonDocument::Compact);
  if (bytes.size() > CloudFileMaxRequestBytes)
  { result.status = CloudFileStatus::InvalidRequest; result.error = QStringLiteral("Cloud policy request is too large."); return result; }
  SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
  NativeFileHandle mapping = own(CreateFileMappingW(INVALID_HANDLE_VALUE, &security, PAGE_READWRITE,
                                                    0, static_cast<DWORD>(bytes.size()), nullptr));
  if (!mapping.valid()) return result;
  void* mapped = MapViewOfFile(native(mapping), FILE_MAP_WRITE, 0, 0, static_cast<SIZE_T>(bytes.size()));
  if (!mapped) return result;
  std::memcpy(mapped, bytes.constData(), static_cast<std::size_t>(bytes.size()));
  UnmapViewOfFile(mapped);
  HANDLE outputReadRaw = nullptr, outputWriteRaw = nullptr;
  if (!CreatePipe(&outputReadRaw, &outputWriteRaw, &security, 64 * 1024)) return result;
  NativeFileHandle outputRead = own(outputReadRaw), outputWrite = own(outputWriteRaw);
  if (!SetHandleInformation(native(outputRead), HANDLE_FLAG_INHERIT, 0)) return result;
  NativeFileHandle cancelEvent = own(CreateEventW(&security, TRUE, FALSE, nullptr));
  NativeFileHandle job = own(CreateJobObjectW(nullptr, nullptr));
  if (!cancelEvent.valid() || !job.valid()) return result;
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
  limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
    | JOB_OBJECT_LIMIT_ACTIVE_PROCESS | JOB_OBJECT_LIMIT_PROCESS_MEMORY;
  limits.BasicLimitInformation.ActiveProcessLimit = 1;
  limits.ProcessMemoryLimit = 256ULL * 1024ULL * 1024ULL;
  if (!SetInformationJobObject(native(job), JobObjectExtendedLimitInformation, &limits, sizeof(limits))) return result;
  // Born inside the job (PROC_THREAD_ATTRIBUTE_JOB_LIST below): a parent that dies mid-launch
  // cannot leave a suspended worker pinning the scan-root handle.
  HANDLE jobRaw = native(job);

  SIZE_T attributeBytes = 0;
  InitializeProcThreadAttributeList(nullptr, 2, 0, &attributeBytes);
  std::vector<std::byte> storage(attributeBytes);
  auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
  if (!InitializeProcThreadAttributeList(attributes, 2, 0, &attributeBytes)) return result;
  const auto deleteAttributes = qScopeGuard([&] { DeleteProcThreadAttributeList(attributes); });
  const std::array<HANDLE, 4> inherited{native(root), native(mapping), native(outputWrite), native(cancelEvent)};
  if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
      const_cast<HANDLE*>(inherited.data()), sizeof(inherited), nullptr, nullptr)
      || !UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST,
      &jobRaw, sizeof(jobRaw), nullptr, nullptr)) return result;
  STARTUPINFOEXW startup{};
  startup.StartupInfo.cb = sizeof(startup);
  startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  startup.StartupInfo.hStdInput = native(root);
  startup.StartupInfo.hStdOutput = native(outputWrite);
  startup.StartupInfo.hStdError = native(outputWrite);
  startup.lpAttributeList = attributes;
  const std::wstring program = QDir::toNativeSeparators(helper).toStdWString();
  std::wstring command = (QLatin1Char('"') + helper + QStringLiteral("\" --request-handle ")
    + number(native(mapping)) + QStringLiteral(" --request-bytes ") + QString::number(bytes.size())
    + QStringLiteral(" --root-handle ") + number(native(root))
    + QStringLiteral(" --cancel-handle ") + number(native(cancelEvent))).toStdWString();
  PROCESS_INFORMATION info{};
  if (!CreateProcessW(program.c_str(), command.data(), nullptr, nullptr, TRUE,
        CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr,
        QCoreApplication::applicationDirPath().toStdWString().c_str(), &startup.StartupInfo, &info))
  { result.error = QStringLiteral("Cannot launch cloud file worker."); return result; }
  NativeFileHandle process = own(info.hProcess), thread = own(info.hThread);
  const auto retire = [&] {
    SetEvent(native(cancelEvent));
    const DWORD grace = static_cast<DWORD>(std::clamp<qint64>(m_options.cancellationGraceMs, 0, 250));
    if (WaitForSingleObject(native(process), grace) == WAIT_OBJECT_0) return;
    TerminateJobObject(native(job), 0xC10D);
    TerminateProcess(native(process), 0xC10D);
    if (WaitForSingleObject(native(process), 250) != WAIT_OBJECT_0)
    {
      auto& state = registry(); const std::scoped_lock lock(state.mutex);
      state.quarantined.push_back({std::move(process), std::move(job)});
      result.helperQuarantined = true;
    }
  };
  root.reset(); mapping.reset(); outputWrite.reset(); thread.reset();
  QElapsedTimer timer; timer.start();
  qint64 lastProgress = 0;
  const qint64 timeout = std::clamp<qint64>(m_options.noProgressTimeoutMs, 25, 30'000);
  QByteArray buffer;
  CloudFileProgress highest;
  bool terminal = false;
  bool invalid = false;
  try
  {
    while (!terminal && !invalid)
    {
      if (cancelled()) { result.status = CloudFileStatus::Cancelled; break; }
      if (timer.elapsed() - lastProgress >= timeout)
      { result.status = CloudFileStatus::DeferredNoProgress; result.error = QStringLiteral("No cloud progress; work postponed."); break; }
      DWORD availableBytes = 0;
      if (!PeekNamedPipe(native(outputRead), nullptr, 0, nullptr, &availableBytes, nullptr)
          && GetLastError() != ERROR_BROKEN_PIPE) { invalid = true; break; }
      if (availableBytes > 0)
      {
        std::array<char, 16384> chunk;
        DWORD read = 0;
        if (!ReadFile(native(outputRead), chunk.data(),
              std::min<DWORD>(availableBytes, static_cast<DWORD>(chunk.size())), &read, nullptr))
        { invalid = true; break; }
        buffer.append(chunk.data(), static_cast<qsizetype>(read));
        if (buffer.size() > CloudFileMaxFrameBytes) { invalid = true; break; }
        qsizetype newline;
        while ((newline = buffer.indexOf('\n')) >= 0)
        {
          QJsonParseError parseError;
          const auto document = QJsonDocument::fromJson(buffer.left(newline), &parseError);
          buffer.remove(0, newline + 1);
          const auto frame = document.object();
          if (parseError.error != QJsonParseError::NoError || frame.value("attempt").toString() != request.attemptToken)
          { invalid = true; break; }
          const QString type = frame.value("type").toString();
          if (type == QLatin1String("progress"))
          {
            CloudFileProgress progress{frame.value("disk").toString().toULongLong(),
              frame.value("validated").toString().toULongLong(), frame.value("hashed").toString().toULongLong(),
              frame.value("entries").toString().toULongLong()};
            if (progress.onDiskBytes > highest.onDiskBytes || progress.validatedBytes > highest.validatedBytes
                || progress.hashedBytes > highest.hashedBytes || progress.directoryEntries > highest.directoryEntries)
              lastProgress = timer.elapsed();
            highest.onDiskBytes = std::max(highest.onDiskBytes, progress.onDiskBytes);
            highest.validatedBytes = std::max(highest.validatedBytes, progress.validatedBytes);
            highest.hashedBytes = std::max(highest.hashedBytes, progress.hashedBytes);
            highest.directoryEntries = std::max(highest.directoryEntries, progress.directoryEntries);
            if (onProgress) onProgress(progress);
          }
          else if (type == QLatin1String("entries"))
          {
            const auto entries = frame.value("values").toArray();
            if (request.operation != CloudFileOperation::EnumerateDirectory || entries.size() > CloudFileDirectoryBatchSize)
            { invalid = true; break; }
            QVector<NativeDirectoryEntry> batch; batch.reserve(entries.size());
            for (const auto& value : entries)
            { auto entry = cloudEntryFromJson(value.toObject()); if (!entry) { invalid = true; break; } batch.push_back(std::move(*entry)); }
            if (invalid) break;
            const qint64 beforeDelivery = timer.elapsed();
            if (onDirectoryBatch && !onDirectoryBatch(batch)) { result.status = CloudFileStatus::Cancelled; terminal = true; break; }
            // Consumer backpressure is not time spent waiting for cloud progress.
            lastProgress += timer.elapsed() - beforeDelivery;
          }
          else if (type == QLatin1String("result"))
          {
            auto decoded = cloudResultFromJson(frame.value("value").toObject());
            if (!decoded) { invalid = true; break; }
            if (decoded->completed()
                && (!samePhysicalFile(decoded->identity, request.expectedIdentity)
                    || decoded->identity.deletePending
                    || rejectedReparsePoint(decoded->identity.attributes, decoded->identity.reparseTag,
                         ReparseAccessPolicy::AllowCloudReadTraversal)
                    || (request.operation == CloudFileOperation::HydrateAndHashMedia
                        && (decoded->sha256.size() != 32
                            || (!request.expectedDigest.isEmpty() && decoded->sha256 != request.expectedDigest)))
                    || (request.operation == CloudFileOperation::VerifyIdentity
                        && !sameContentSnapshot(decoded->identity, request.expectedIdentity))))
            { invalid = true; break; }
            result = std::move(*decoded); terminal = true; break;
          }
          else { invalid = true; break; }
        }
      }
      else if (WaitForSingleObject(native(process), 0) == WAIT_OBJECT_0) { invalid = true; break; }
      else QThread::msleep(10);
    }
  }
  catch (...) { invalid = true; }
  if (invalid) { result.status = CloudFileStatus::DeferredProvider; result.error = QStringLiteral("Cloud worker failed; work remains pending."); }
  retire();
  return result;
#endif
}
} // namespace dedup
