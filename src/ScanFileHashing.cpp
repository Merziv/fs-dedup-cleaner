#include "ScanFileHashing.h"

#include "ResourceGovernor.h"

#include <QtCore/QByteArrayView>
#include <QtCore/QCryptographicHash>
#include <QtCore/QFile>
#include <QtGui/QImageReader>
#include <bit>
#include <chrono>
#include <cstddef>
#include <limits>
#include <optional>
#include <span>

#ifdef Q_OS_WIN
#include <qt_windows.h>

#include <bcrypt.h>
#include <fcntl.h>
#include <io.h>
#endif

namespace scan_internal {
namespace {

class FileSha256Accumulator final
{
public:
#ifdef Q_OS_WIN
  FileSha256Accumulator()
  {
    ReusableHashState& reusable = reusableHashState();
    if (reusable.acquire())
    {
      m_hash.value = reusable.value;
      m_hash.owned = false;
      m_reusableState = &reusable;
      return;
    }
    if (BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &m_hash.value, nullptr, 0, nullptr, 0, 0) < 0)
    {
      m_errorMessage = QStringLiteral("Windows SHA-256 state could not be created.");
    }
  }

  ~FileSha256Accumulator()
  {
    if (m_reusableState == nullptr)
    {
      return;
    }
    if (!m_finalized && m_hash.value != nullptr)
    {
      std::array<unsigned char, Sha256Bytes> discardedDigest{};
      if (
        BCryptFinishHash(
          m_hash.value,
          discardedDigest.data(),
          static_cast<ULONG>(discardedDigest.size()),
          0)
        < 0)
      {
        m_reusableState->discard();
        m_hash.value = nullptr;
      }
    }
    m_reusableState->release();
  }
#else
  FileSha256Accumulator() = default;
#endif

  FileSha256Accumulator(const FileSha256Accumulator&) = delete;
  FileSha256Accumulator& operator=(const FileSha256Accumulator&) = delete;
  FileSha256Accumulator(FileSha256Accumulator&&) = delete;
  FileSha256Accumulator& operator=(FileSha256Accumulator&&) = delete;

  [[nodiscard]] bool addData(const QByteArrayView data)
  {
#ifdef Q_OS_WIN
    if (
      !m_errorMessage.isEmpty() || m_hash.value == nullptr || data.size() < 0
      || static_cast<std::uint64_t>(data.size()) > std::numeric_limits<ULONG>::max()
      || BCryptHashData(
           m_hash.value,
           reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())),
           static_cast<ULONG>(data.size()),
           0)
           < 0)
    {
      if (m_errorMessage.isEmpty())
      {
        m_errorMessage = QStringLiteral("Windows SHA-256 update failed.");
      }
      return false;
    }
    return true;
#else
    m_hash.addData(data);
    return true;
#endif
  }

  [[nodiscard]] std::optional<QByteArray> result()
  {
#ifdef Q_OS_WIN
    if (!m_errorMessage.isEmpty() || m_hash.value == nullptr || m_finalized)
    {
      return std::nullopt;
    }
    QByteArray digest(Sha256Bytes, Qt::Uninitialized);
    if (
      BCryptFinishHash(
        m_hash.value, reinterpret_cast<PUCHAR>(digest.data()), static_cast<ULONG>(digest.size()), 0)
      < 0)
    {
      m_errorMessage = QStringLiteral("Windows SHA-256 finalization failed.");
      return std::nullopt;
    }
    m_finalized = true;
    return digest;
#else
    return m_hash.result();
#endif
  }

  [[nodiscard]] QString errorMessage() const
  {
    return m_errorMessage;
  }

private:
  static constexpr int Sha256Bytes = 32;
#ifdef Q_OS_WIN
  struct ReusableHashState final
  {
    ~ReusableHashState()
    {
      discard();
    }

    [[nodiscard]] bool acquire()
    {
      if (inUse)
      {
        return false;
      }
      if (
        value == nullptr
        && BCryptCreateHash(
             BCRYPT_SHA256_ALG_HANDLE,
             &value,
             nullptr,
             0,
             nullptr,
             0,
             BCRYPT_HASH_REUSABLE_FLAG)
             < 0)
      {
        value = nullptr;
        return false;
      }
      inUse = value != nullptr;
      return inUse;
    }

    void release() noexcept
    {
      inUse = false;
    }

    void discard() noexcept
    {
      if (value != nullptr)
      {
        static_cast<void>(BCryptDestroyHash(value));
        value = nullptr;
      }
    }

    BCRYPT_HASH_HANDLE value = nullptr;
    bool inUse = false;
  };

  [[nodiscard]] static ReusableHashState& reusableHashState()
  {
    thread_local ReusableHashState reusable;
    return reusable;
  }

  struct HashHandle final
  {
    ~HashHandle()
    {
      if (owned && value != nullptr)
      {
        static_cast<void>(BCryptDestroyHash(value));
      }
    }

    BCRYPT_HASH_HANDLE value = nullptr;
    bool owned = true;
  };

  HashHandle m_hash;
  ReusableHashState* m_reusableState = nullptr;
  bool m_finalized = false;
#else
  QCryptographicHash m_hash{QCryptographicHash::Sha256};
#endif
  QString m_errorMessage;
};

QSize readImageSizeFromHandle(const dedup::InspectedFile& openedFile)
{
#ifdef Q_OS_WIN
  const HANDLE source = std::bit_cast<HANDLE>(openedFile.handle.get());
  HANDLE duplicate = INVALID_HANDLE_VALUE;
  if (
    source == nullptr || source == INVALID_HANDLE_VALUE
    || !DuplicateHandle(
      GetCurrentProcess(),
      source,
      GetCurrentProcess(),
      &duplicate,
      0U,
      FALSE,
      DUPLICATE_SAME_ACCESS))
  {
    return {};
  }
  LARGE_INTEGER beginning{};
  if (!SetFilePointerEx(duplicate, beginning, nullptr, FILE_BEGIN))
  {
    static_cast<void>(CloseHandle(duplicate));
    return {};
  }
  const intptr_t descriptorValue =
    _open_osfhandle(reinterpret_cast<intptr_t>(duplicate), _O_BINARY | _O_RDONLY);
  if (descriptorValue == -1)
  {
    static_cast<void>(CloseHandle(duplicate));
    return {};
  }
  const int descriptor = static_cast<int>(descriptorValue);
  QFile file;
  if (!file.open(descriptor, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle))
  {
    static_cast<void>(_close(descriptor));
    return {};
  }
  QImageReader reader(&file);
  // Qt detects the format from the content. An SVG without a size makes Qt walk all of its nested
  // elements, which can take hours and can't be cancelled.
  if (reader.format().startsWith("svg"))
  {
    return {};
  }
  return reader.size();
#else
  static_cast<void>(openedFile);
  return {};
#endif
}

}  // namespace

[[nodiscard]] bool nativeReadErrorIndicatesDeviceFailure(const std::uint32_t nativeError) noexcept
{
#ifdef Q_OS_WIN
  // List only errors that come from the media, the device or a transport timeout. Missing paths,
  // access policy, placeholders, sharing and validation races don't affect telemetry.
  switch (nativeError)
  {
    case ERROR_NOT_READY:
    case ERROR_CRC:
    case ERROR_SECTOR_NOT_FOUND:
    case ERROR_READ_FAULT:
    case ERROR_GEN_FAILURE:
    case ERROR_DEV_NOT_EXIST:
    case ERROR_NETNAME_DELETED:
    case ERROR_SEM_TIMEOUT:
    case ERROR_MEDIA_CHANGED:
    case ERROR_NO_MEDIA_IN_DRIVE:
    case ERROR_IO_DEVICE:
    case ERROR_DISK_OPERATION_FAILED:
    case ERROR_DEVICE_NOT_CONNECTED:
    case ERROR_NETWORK_UNREACHABLE:
    case ERROR_HOST_UNREACHABLE:
    case ERROR_PROTOCOL_UNREACHABLE:
    case ERROR_CONNECTION_ABORTED:
    case ERROR_TIMEOUT:
    case ERROR_UNRECOGNIZED_MEDIA:
    case ERROR_DISK_CORRUPT:
      return true;
    default:
      return false;
  }
#else
  static_cast<void>(nativeError);
  return false;
#endif
}

CoherentHashOutcome hashAuthorizedFile(
  const HashTask& task,
  const std::shared_ptr<const dedup::ScopeAuthorizationSnapshot>& authorizationSnapshot,
  dedup::AuthorizedPath& authorizedPath,
  const dedup::OperationHandleBudget::Lease& revalidationHeadroom,
  const std::shared_ptr<dedup::WorkScheduler>& workScheduler,
  const QString& deviceKey,
  const std::atomic_bool* cancelRequested,
  const std::function<void(const QString&)>& afterFirstHashChunk,
  const std::function<void()>& peakHandleObserver)
{
  CoherentHashOutcome outcome;
  if (cancelRequested != nullptr && cancelRequested->load())
  {
    outcome.cancelled = true;
    return outcome;
  }
  if (!authorizationSnapshot)
  {
    outcome.authorizationInvalidated = true;
    return outcome;
  }
  const auto discoveredLocator = dedup::parseWindowsAbsoluteLocator(QStringView(task.path));
  if (
    !discoveredLocator
    || discoveredLocator->binaryKey() != authorizedPath.normalizedLocator().binaryKey()
    || !dedup::authorizedPathMatchesSnapshot(authorizedPath, *authorizationSnapshot)
    || authorizedPath.openedAncestorIdentities().empty()
    || !dedup::sameContentSnapshot(task.identity, authorizedPath.openedIdentity())
    || !dedup::samePhysicalFile(
      task.parentIdentity, authorizedPath.openedAncestorIdentities().back()))
  {
    outcome.contentSnapshotChanged = true;
    return outcome;
  }
  const auto before = authorizedPath.queryOpenedFileIdentity();
  if (!before || !dedup::sameContentSnapshot(*before, authorizedPath.openedIdentity()))
  {
    outcome.contentSnapshotChanged = true;
    return outcome;
  }

  if (task.mediaType == dedup::MediaType::Photo)
  {
    outcome.imageSize = readImageSizeFromHandle(authorizedPath.openedFile());
  }
  if (!authorizedPath.rewindOpenedFile())
  {
    return outcome;
  }

  FileSha256Accumulator hash;
  if (!hash.errorMessage().isEmpty())
  {
    outcome.errorMessage = hash.errorMessage();
    return outcome;
  }
  thread_local QByteArray reusableChunk;
  if (reusableChunk.size() != static_cast<qsizetype>(kHashReadChunkBytes))
  {
    reusableChunk.resize(static_cast<qsizetype>(kHashReadChunkBytes));
  }
  QByteArray& chunk = reusableChunk;
  std::uint64_t totalBytesRead = 0U;
  bool firstChunkObserved = false;
  while (true)
  {
    if (cancelRequested != nullptr && cancelRequested->load())
    {
      outcome.cancelled = true;
      return outcome;
    }
    const auto nativeReadStartedAt = std::chrono::steady_clock::now();
    const auto bytesRead = authorizedPath.readOpenedFile(
      std::span<std::byte>(
        reinterpret_cast<std::byte*>(chunk.data()), static_cast<std::size_t>(chunk.size())));
    const auto nativeReadCompletedAt = std::chrono::steady_clock::now();
    if (!bytesRead)
    {
      if (cancelRequested != nullptr && cancelRequested->load(std::memory_order_acquire))
      {
        outcome.cancelled = true;
      }
      else if (
        bytesRead.error().nativeErrorDomain == dedup::NativeErrorDomain::Win32
        && nativeReadErrorIndicatesDeviceFailure(bytesRead.error().nativeError))
      {
        workScheduler->recordReadFailure(deviceKey);
      }
      return outcome;
    }
    if (*bytesRead == 0U)
    {
      break;
    }
    totalBytesRead += *bytesRead;
    workScheduler->recordReadSample(
      deviceKey,
      dedup::ResourceGovernor::NativeReadSample{
        .bytesRead = static_cast<std::uint64_t>(*bytesRead),
        .startedAt = nativeReadStartedAt,
        .completedAt = nativeReadCompletedAt});
    if (!hash.addData(QByteArrayView(chunk.constData(), static_cast<qsizetype>(*bytesRead))))
    {
      outcome.errorMessage = hash.errorMessage();
      return outcome;
    }
    if (!firstChunkObserved)
    {
      firstChunkObserved = true;
      if (afterFirstHashChunk)
      {
        afterFirstHashChunk(authorizedPath.locator());
      }
    }
    if (*bytesRead != static_cast<std::size_t>(chunk.size()))
    {
      break;
    }
  }
  const auto after = authorizedPath.queryOpenedFileIdentity();
  if (!after || totalBytesRead != before->sizeBytes || !dedup::sameContentSnapshot(*before, *after))
  {
    outcome.contentSnapshotChanged = true;
    return outcome;
  }
  if (!dedup::authorizedPathMatchesSnapshot(authorizedPath, *authorizationSnapshot))
  {
    outcome.authorizationInvalidated = true;
    return outcome;
  }
  const dedup::PhysicalIdentityResult locatorBound = dedup::revalidateAuthorizedPathLocator(
    authorizedPath, *authorizationSnapshot, revalidationHeadroom, peakHandleObserver);
  if (!locatorBound || !dedup::sameContentSnapshot(*after, *locatorBound))
  {
    outcome.contentSnapshotChanged = true;
    return outcome;
  }
  const std::optional<QByteArray> digest = hash.result();
  if (!digest)
  {
    outcome.errorMessage = hash.errorMessage();
    return outcome;
  }
  outcome.digest = *digest;
  return outcome;
}

}  // namespace scan_internal
