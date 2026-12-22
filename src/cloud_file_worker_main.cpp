#include "CloudFileWorkerProtocol.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QCryptographicHash>
#include <QtCore/QElapsedTimer>
#include <QtCore/QIODevice>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtGui/QImageReader>
#include <algorithm>
#include <array>
#include <cstring>
#include <vector>
#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cfapi.h>
#endif

using namespace dedup;
namespace {
#ifdef Q_OS_WIN
HANDLE native(const NativeFileHandle& value) { return reinterpret_cast<HANDLE>(value.get()); }
FileInspectionPolicy cloudPolicy() { return {.reparseAccess = ReparseAccessPolicy::AllowCloudReadTraversal}; }
bool sameChain(const std::vector<PhysicalFileIdentity>& a, const std::vector<PhysicalFileIdentity>& b)
{
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i)
    if (!samePhysicalFile(a[i], b[i]) || a[i].deletePending || b[i].deletePending
        || rejectedReparsePoint(b[i].attributes, b[i].reparseTag, ReparseAccessPolicy::AllowCloudReadTraversal)) return false;
  return true;
}
class HandleImageDevice final : public QIODevice
{
public:
  explicit HandleImageDevice(InspectedFile& file) : m_file(file) { open(QIODevice::ReadOnly); }
  bool isSequential() const override { return false; }
  qint64 size() const override { return static_cast<qint64>(m_file.identity.sizeBytes); }
  bool seek(qint64 position) override
  {
    LARGE_INTEGER offset{}; offset.QuadPart = position;
    return position >= 0 && SetFilePointerEx(native(m_file.handle), offset, nullptr, FILE_BEGIN)
      && QIODevice::seek(position);
  }
protected:
  qint64 readData(char* data, qint64 maximum) override
  {
    const auto bytes = readPhysicalFileHandle(m_file,
      std::span<std::byte>(reinterpret_cast<std::byte*>(data), static_cast<std::size_t>(maximum)));
    return bytes ? static_cast<qint64>(*bytes) : -1;
  }
  qint64 writeData(const char*, qint64) override { return -1; }
private:
  InspectedFile& m_file;
};
class Worker final
{
public:
  CloudFileWorkerRequest request;
  InspectedFile root;
  HANDLE cancelled = nullptr;
  CloudFileProgress progress;
  bool outputFailed = false;
  [[nodiscard]] bool stop() const { return outputFailed || WaitForSingleObject(cancelled, 0) == WAIT_OBJECT_0; }
  bool send(QJsonObject frame)
  {
    frame.insert("attempt", request.attemptToken);
    QByteArray bytes = QJsonDocument(frame).toJson(QJsonDocument::Compact); bytes.append('\n');
    if (bytes.size() > CloudFileMaxFrameBytes) { outputFailed = true; return false; }
    DWORD written = 0;
    if (!WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), bytes.constData(), static_cast<DWORD>(bytes.size()), &written, nullptr)
        || written != static_cast<DWORD>(bytes.size())) { outputFailed = true; return false; }
    return true;
  }
  void report()
  {
    send({{"type", "progress"}, {"disk", QString::number(progress.onDiskBytes)},
      {"validated", QString::number(progress.validatedBytes)}, {"hashed", QString::number(progress.hashedBytes)},
      {"entries", QString::number(progress.directoryEntries)}});
  }
  CloudFileWorkerResult failure(CloudFileStatus status, const QString& error)
  { CloudFileWorkerResult result; result.status = status; result.error = error; return result; }
  bool rootStillBound()
  {
    const auto held = queryPhysicalFileHandle(root);
    auto reopened = inspectPhysicalDirectoryForTraversal(root.identity.finalNormalizedPath, cloudPolicy());
    return held && reopened && !held->deletePending && !reopened->identity.deletePending
      && samePhysicalFile(*held, root.identity) && samePhysicalFile(reopened->identity, root.identity)
      && held->finalNormalizedPath == root.identity.finalNormalizedPath
      && reopened->identity.finalNormalizedPath == root.identity.finalNormalizedPath
      && sameChain(root.ancestorIdentities, reopened->ancestorIdentities);
  }
  bool expected(const InspectedFile& file)
  {
    return samePhysicalFile(file.identity, request.expectedIdentity) && !file.identity.deletePending
      && (!request.expectedParentIdentity || (!file.ancestorIdentities.empty()
        && samePhysicalFile(file.ancestorIdentities.back(), *request.expectedParentIdentity)));
  }
  CloudFileWorkerResult inspectionFailure(const FileInspectionResult& observed)
  {
    if (rootStillBound())
    {
      if (!observed && isAuthoritativeMissingComponent(observed.error()))
        return failure(CloudFileStatus::ConfirmedMissing, QStringLiteral("The cloud item was removed from its authorized path."));
      if (observed && !expected(*observed))
      {
        auto result = failure(CloudFileStatus::ConfirmedIdentityChange,
          QStringLiteral("The cloud item identity changed; rediscovery is required."));
        result.identity = observed->identity;
        return result;
      }
    }
    return failure(CloudFileStatus::AuthorizationFailed, QStringLiteral("Cloud item identity could not be confirmed."));
  }
  CloudFileWorkerResult enumerate()
  {
    const auto relative = std::filesystem::path(request.relativePath.toStdWString());
    auto directory = relative.empty()
      ? inspectPhysicalDirectoryForTraversal(root.identity.finalNormalizedPath, cloudPolicy())
      : inspectPhysicalDirectoryChildForTraversal(root, relative, cloudPolicy());
    if (!directory || !expected(*directory)) return inspectionFailure(directory);
    NativeDirectoryWalkOptions options;
    options.reparseAccess = ReparseAccessPolicy::AllowCloudReadTraversal;
    options.metadataOnlyChildren = true;
    options.rejectCaseSensitiveDirectories = true;
    options.workerCount = 1;
    options.directoryAdmissionCallback = [&](const NativeDirectoryEntry& entry) {
      const QString child = QString::fromStdWString((relative / entry.relativePath).wstring()).replace('\\', '/');
      for (const auto& excluded : request.excludedRelativePaths)
      {
        const QString normalized = QString(excluded).replace('\\', '/');
        if (child.compare(normalized, Qt::CaseInsensitive) == 0
            || child.startsWith(normalized + QLatin1Char('/'), Qt::CaseInsensitive)) return false;
      }
      return true;
    };
    constexpr quint64 ProgressEntryStride = static_cast<quint64>(CloudFileDirectoryBatchSize);
    constexpr qint64 ProgressIntervalMs = 100;
    QElapsedTimer progressTimer;
    progressTimer.start();
    quint64 lastReportedEntries = 0;
    bool progressEmitted = false;
    const auto reportProgressIfDue = [&](const bool force) {
      if (force)
      {
        if (!progressEmitted || progress.directoryEntries != lastReportedEntries)
        {
          report();
          lastReportedEntries = progress.directoryEntries;
          progressEmitted = true;
          progressTimer.restart();
        }
        return;
      }
      if (progress.directoryEntries - lastReportedEntries >= ProgressEntryStride
          || progressTimer.elapsed() >= ProgressIntervalMs)
      {
        report();
        lastReportedEntries = progress.directoryEntries;
        progressEmitted = true;
        progressTimer.restart();
      }
    };
    QJsonArray batch;
    const auto flush = [&] { if (!batch.isEmpty()) { send({{"type", "entries"}, {"values", batch}}); batch = {}; } };
    auto walk = NativeDirectoryWalker::walkAuthorizedRoot(directory->handle.get(),
      directory->identity.finalNormalizedPath,
      [&](const NativeDirectoryEntry& entry) {
        ++progress.directoryEntries;
        // Entry paths remain relative to this directory, matching DirectoryDiscoveryStream.
        batch.append(cloudEntryToJson(entry));
        if (batch.size() >= CloudFileDirectoryBatchSize)
        {
          reportProgressIfDue(true);
          flush();
        }
        else
        {
          reportProgressIfDue(false);
        }
      }, [&] { return stop(); }, options, [](const NativeDirectoryEntry&) { return false; });
    reportProgressIfDue(true); flush();
    if (stop()) return failure(CloudFileStatus::Cancelled, QStringLiteral("Cloud directory enumeration cancelled."));
    const auto heldDirectory = queryPhysicalFileHandle(*directory);
    auto reboundDirectory = relative.empty()
      ? inspectPhysicalDirectoryForTraversal(root.identity.finalNormalizedPath, cloudPolicy())
      : inspectPhysicalDirectoryChildForTraversal(root, relative, cloudPolicy());
    if (!reboundDirectory || !expected(*reboundDirectory)) return inspectionFailure(reboundDirectory);
    if (!walk.completed()) return failure(CloudFileStatus::DeferredProvider, QStringLiteral("Cloud directory enumeration is pending."));
    if (!heldDirectory
        || !samePhysicalFile(*heldDirectory, directory->identity) || heldDirectory->deletePending
        || !sameChain(directory->ancestorIdentities, reboundDirectory->ancestorIdentities)
        || !rootStillBound())
      return failure(CloudFileStatus::AuthorizationFailed, QStringLiteral("Cloud scope changed during enumeration."));
    CloudFileWorkerResult result; result.status = CloudFileStatus::Completed; result.identity = directory->identity; return result;
  }
  bool hydrate(InspectedFile& metadata)
  {
    // ReOpenFile works on the proven object and never looks at path text. This handle is
    // asynchronous and metadata-only. CfHydratePlaceholder checks the caller's rights.
    HANDLE raw = ReOpenFile(native(metadata.handle), FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      FILE_FLAG_OVERLAPPED | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS);
    if (raw == INVALID_HANDLE_VALUE) return false;
    NativeFileHandle file(reinterpret_cast<std::uintptr_t>(raw));
    NativeFileHandle event(reinterpret_cast<std::uintptr_t>(CreateEventW(nullptr, TRUE, FALSE, nullptr)));
    if (!event.valid()) return false;
    OVERLAPPED operation{}; operation.hEvent = native(event);
    LARGE_INTEGER start{}, length{}; length.QuadPart = CF_EOF;
    HRESULT status = CfHydratePlaceholder(native(file), start, length, CF_HYDRATE_FLAG_NONE, &operation);
    if (status != S_OK && status != HRESULT_FROM_WIN32(ERROR_IO_PENDING)) return false;
    bool cancelSent = false;
    while (status == HRESULT_FROM_WIN32(ERROR_IO_PENDING))
    {
      if (stop() && !cancelSent) { CancelIoEx(native(file), &operation); cancelSent = true; }
      const DWORD waited = WaitForSingleObject(native(event), 100);
      if (waited == WAIT_OBJECT_0)
      {
        DWORD transferred = 0;
        status = GetOverlappedResult(native(file), &operation, &transferred, FALSE)
          ? S_OK : HRESULT_FROM_WIN32(GetLastError());
        break;
      }
      if (waited == WAIT_FAILED) return false;
      alignas(CF_PLACEHOLDER_STANDARD_INFO)
        std::array<std::byte, sizeof(CF_PLACEHOLDER_STANDARD_INFO) + 4096> info{};
      DWORD returned = 0;
      const HRESULT queried = CfGetPlaceholderInfo(native(file), CF_PLACEHOLDER_INFO_STANDARD,
        info.data(), static_cast<DWORD>(info.size()), &returned);
      if ((SUCCEEDED(queried) || queried == HRESULT_FROM_WIN32(ERROR_MORE_DATA))
          && returned >= offsetof(CF_PLACEHOLDER_STANDARD_INFO, FileIdentity))
      {
        const auto* value = reinterpret_cast<const CF_PLACEHOLDER_STANDARD_INFO*>(info.data());
        progress.onDiskBytes = static_cast<quint64>(std::max<LONGLONG>(0, value->OnDiskDataSize.QuadPart));
        progress.validatedBytes = static_cast<quint64>(std::max<LONGLONG>(0, value->ValidatedDataSize.QuadPart));
        report();
      }
    }
    return status == S_OK && !stop();
  }
  CloudFileWorkerResult media()
  {
    const auto relative = std::filesystem::path(request.relativePath.toStdWString());
    auto metadata = inspectPhysicalChildForMetadata(root, relative, cloudPolicy());
    if (!metadata || !expected(*metadata)) return inspectionFailure(metadata);
    if (request.operation == CloudFileOperation::VerifyIdentity)
    {
      if (!rootStillBound())
        return failure(CloudFileStatus::AuthorizationFailed, QStringLiteral("Cloud scope changed before publication."));
      if (!sameContentSnapshot(metadata->identity, request.expectedIdentity))
        return failure(CloudFileStatus::ConfirmedIdentityChange, QStringLiteral("Cloud content snapshot changed before publication."));
      CloudFileWorkerResult result; result.status = CloudFileStatus::Completed; result.identity = metadata->identity; return result;
    }
    if (isCloudFile(metadata->identity.attributes, metadata->identity.reparseTag) && !hydrate(*metadata))
      return failure(stop() ? CloudFileStatus::Cancelled : CloudFileStatus::DeferredProvider,
        QStringLiteral("OneDrive content is not available yet; work remains pending."));
    // Reopen the proven object, never the path: a file swapped in between hydration and the content
    // open must not be hydrated too.
    InspectedFile file;
    file.identity = metadata->identity;
    file.ancestorIdentities = metadata->ancestorIdentities;
    file.reparseAccess = ReparseAccessPolicy::AllowCloudReadTraversal;
    file.handle = NativeFileHandle(reinterpret_cast<std::uintptr_t>(ReOpenFile(native(metadata->handle),
      FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN)));
    if (!file.handle.valid()) return failure(CloudFileStatus::DeferredProvider, QStringLiteral("Cloud media cannot be opened yet."));
    const auto before = queryPhysicalFileHandle(file);
    if (!before || !samePhysicalFile(*before, metadata->identity)
        || before->deletePending
        || rejectedReparsePoint(before->attributes, before->reparseTag, ReparseAccessPolicy::AllowCloudReadTraversal))
      return failure(CloudFileStatus::DeferredProvider, QStringLiteral("Cloud media is changing; retry is pending."));
    file.identity = *before;
    QSize imageSize;
    const QString extension = request.relativePath.section(QLatin1Char('.'), -1).toLower();
    const QStringList photos = QStringLiteral("jpg jpeg png bmp gif tif tiff webp heic heif avif").split(QLatin1Char(' '));
    if (photos.contains(extension))
    {
      HandleImageDevice device(file);
      QImageReader reader(&device, extension.toLatin1());
      imageSize = reader.size();
    }
    if (!rewindPhysicalFileHandle(file))
      return failure(CloudFileStatus::DeferredProvider, QStringLiteral("Cannot rewind cloud media."));
    QCryptographicHash hash(QCryptographicHash::Sha256);
    std::vector<std::byte> buffer(1024 * 1024);
    while (!stop())
    {
      const auto read = readPhysicalFileHandle(file, buffer);
      if (!read) return failure(CloudFileStatus::DeferredProvider, QStringLiteral("Cloud media read failed; retry is pending."));
      if (*read == 0) break;
      hash.addData(QByteArrayView(reinterpret_cast<const char*>(buffer.data()), static_cast<qsizetype>(*read)));
      progress.hashedBytes += *read; report();
    }
    if (stop()) return failure(CloudFileStatus::Cancelled, QStringLiteral("Cloud media read cancelled."));
    const auto after = queryPhysicalFileHandle(file);
    FILE_BASIC_INFO basic{};
    const bool haveTimestamps = GetFileInformationByHandleEx(native(file.handle), FileBasicInfo,
      &basic, sizeof(basic)) != FALSE;
    const auto afterTimestamps = queryPhysicalFileHandle(file);
    auto rebound = inspectPhysicalChildForMetadata(root, relative, cloudPolicy());
    if (!rebound || !expected(*rebound)) return inspectionFailure(rebound);
    if (!after || !afterTimestamps || !haveTimestamps || !rebound
        || !sameContentSnapshot(*before, *after) || !sameContentSnapshot(*after, *afterTimestamps)
        || basic.ChangeTime.QuadPart != after->changeTime || basic.FileAttributes != after->attributes
        || !sameContentSnapshot(*after, rebound->identity) || progress.hashedBytes != before->sizeBytes
        || !expected(*rebound) || !sameChain(file.ancestorIdentities, rebound->ancestorIdentities)
        || !rootStillBound())
      return failure(CloudFileStatus::DeferredProvider, QStringLiteral("Cloud media changed during hashing; retry is pending."));
    CloudFileWorkerResult result; result.status = CloudFileStatus::Completed;
    result.identity = *after; result.sha256 = hash.result();
    const auto milliseconds = [](LARGE_INTEGER stamp) -> qint64 {
      return stamp.QuadPart == 0 ? 0 : stamp.QuadPart / 10'000 - 11'644'473'600'000LL;
    };
    result.hasTimestamps = true;
    result.createdMs = milliseconds(basic.CreationTime);
    result.modifiedMs = milliseconds(basic.LastWriteTime);
    result.accessedMs = milliseconds(basic.LastAccessTime);
    if (imageSize.isValid()) { result.width = imageSize.width(); result.height = imageSize.height(); }
    if (!request.expectedDigest.isEmpty() && result.sha256 != request.expectedDigest)
      return failure(CloudFileStatus::ConfirmedIdentityChange, QStringLiteral("Cloud content no longer matches its expected digest."));
    return result;
  }
};
#endif
}

int main(int argc, char** argv)
{
  QCoreApplication application(argc, argv);
#ifndef Q_OS_WIN
  return 2;
#else
  const auto args = application.arguments();
  const auto argument = [&](const QString& key) -> quint64 {
    const qsizetype index = args.indexOf(key); bool ok = false;
    const quint64 value = index >= 0 && index + 1 < args.size() ? args.at(index + 1).toULongLong(&ok) : 0;
    return ok ? value : 0;
  };
  const quint64 size = argument(QStringLiteral("--request-bytes"));
  NativeFileHandle mapping(argument(QStringLiteral("--request-handle")));
  NativeFileHandle rootHandle(argument(QStringLiteral("--root-handle")));
  NativeFileHandle cancel(argument(QStringLiteral("--cancel-handle")));
  if (!size || size > CloudFileMaxRequestBytes || !mapping.valid() || !rootHandle.valid() || !cancel.valid()) return 2;
  const void* view = MapViewOfFile(native(mapping), FILE_MAP_READ, 0, 0, static_cast<SIZE_T>(size));
  if (!view) return 2;
  const auto document = QJsonDocument::fromJson(QByteArray(static_cast<const char*>(view), static_cast<qsizetype>(size)));
  UnmapViewOfFile(view); mapping.reset();
  const auto obj = document.object();
  auto request = cloudRequestFromJson(obj);
  auto rootIdentity = cloudIdentityFromJson(obj.value("root").toObject());
  if (!request || !rootIdentity) return 2;
  Worker worker; worker.request = std::move(*request);
  worker.root.handle = std::move(rootHandle); worker.root.identity = *rootIdentity;
  worker.root.reparseAccess = ReparseAccessPolicy::AllowCloudReadTraversal;
  worker.cancelled = native(cancel);
  for (const auto& value : obj.value("ancestors").toArray())
  {
    auto identity = cloudIdentityFromJson(value.toObject()); if (!identity) return 2;
    worker.root.ancestorIdentities.push_back(std::move(*identity));
  }
  CloudFileWorkerResult result;
  if (!worker.rootStillBound()) result = worker.failure(CloudFileStatus::AuthorizationFailed, QStringLiteral("Cloud scope anchor changed."));
  else if (worker.request.operation == CloudFileOperation::EnumerateDirectory) result = worker.enumerate();
  else result = worker.media();
  worker.send({{"type", "result"}, {"value", cloudResultToJson(result)}});
  return worker.outputFailed ? 3 : 0;
#endif
}
