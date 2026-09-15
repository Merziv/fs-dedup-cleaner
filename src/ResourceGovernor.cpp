#include "ResourceGovernor.h"

#include <QtCore/QByteArray>
#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QHash>
#include <QtCore/QStorageInfo>
#include <QtCore/QStringList>
#include <QtCore/QtGlobal>
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <limits>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#include <winioctl.h>
#endif

namespace dedup {
namespace {

using namespace std::chrono_literals;

constexpr auto CancellationPollInterval = 20ms;

[[nodiscard]] bool isValidWorkload(ResourceGovernor::WorkloadClass workload) noexcept
{
  return static_cast<std::size_t>(workload) < ResourceGovernor::WorkloadClassCount;
}

[[nodiscard]] std::size_t workloadIndex(ResourceGovernor::WorkloadClass workload) noexcept
{
  return static_cast<std::size_t>(workload);
}

void saturatingIncrement(std::uint64_t& value) noexcept
{
  if (value != std::numeric_limits<std::uint64_t>::max())
  {
    ++value;
  }
}

[[nodiscard]] std::uint64_t
  saturatingAdd(const std::uint64_t left, const std::uint64_t right) noexcept
{
  return right > std::numeric_limits<std::uint64_t>::max() - left
           ? std::numeric_limits<std::uint64_t>::max()
           : left + right;
}

[[nodiscard]] std::uint64_t
  bytesPerSecond(const std::uint64_t bytes, const std::uint64_t wallClockNanoseconds) noexcept
{
  if (wallClockNanoseconds == 0)
  {
    return 0;
  }
  const long double rate = (static_cast<long double>(bytes) * 1'000'000'000.0L)
                           / static_cast<long double>(wallClockNanoseconds);
  return rate >= static_cast<long double>(std::numeric_limits<std::uint64_t>::max())
           ? std::numeric_limits<std::uint64_t>::max()
           : static_cast<std::uint64_t>(rate);
}

[[nodiscard]] std::uint64_t
  nanosecondsPerMiB(const std::uint64_t elapsedNanoseconds, const std::uint64_t bytesRead) noexcept
{
  constexpr std::uint64_t BytesPerMiB = 1024ULL * 1024ULL;
  if (bytesRead == 0)
  {
    return 0;
  }

  // Compute floor(elapsed * 2^20 / bytes) without overflowing elapsed *
  // 2^20. The integer part is shifted directly; the remainder is converted
  // one binary digit at a time, keeping every intermediate below bytesRead.
  const std::uint64_t wholeNanosecondsPerByte = elapsedNanoseconds / bytesRead;
  if (wholeNanosecondsPerByte > std::numeric_limits<std::uint64_t>::max() / BytesPerMiB)
  {
    return std::numeric_limits<std::uint64_t>::max();
  }
  const std::uint64_t whole = wholeNanosecondsPerByte * BytesPerMiB;
  std::uint64_t remainder = elapsedNanoseconds % bytesRead;
  std::uint64_t fraction = 0;
  for (unsigned bit = 0; bit < 20; ++bit)
  {
    fraction <<= 1U;
    if (remainder >= bytesRead - remainder)
    {
      remainder -= bytesRead - remainder;
      fraction |= 1U;
    }
    else
    {
      remainder *= 2U;
    }
  }
  return saturatingAdd(whole, fraction);
}

void checkedSubtract(std::uint64_t& value, std::uint64_t amount) noexcept
{
  Q_ASSERT(value >= amount);
  value = amount <= value ? value - amount : 0;
}

void checkedSubtract(std::uint32_t& value, std::uint32_t amount) noexcept
{
  Q_ASSERT(value >= amount);
  value = amount <= value ? value - amount : 0;
}

[[nodiscard]] ResourceGovernor::Limits sanitizeLimits(ResourceGovernor::Limits limits) noexcept
{
  limits.globalQueuedMemoryBytes =
    std::min(limits.globalQueuedMemoryBytes, ResourceGovernor::GlobalQueuedMemoryCapBytes);
  limits.perVolumeOutstandingBytes =
    std::min(limits.perVolumeOutstandingBytes, ResourceGovernor::PerVolumeOutstandingBudgetBytes);
  limits.nvmeReaders = std::max<std::uint32_t>(1, limits.nvmeReaders);
  limits.fixedSsdReaders = std::max<std::uint32_t>(1, limits.fixedSsdReaders);
  limits.usbSsdReaders = std::max<std::uint32_t>(1, limits.usbSsdReaders);
  limits.rotationalReaders = std::max<std::uint32_t>(1, limits.rotationalReaders);
  limits.networkReaders = std::max<std::uint32_t>(1, limits.networkReaders);
  limits.unknownReaders = std::max<std::uint32_t>(1, limits.unknownReaders);
  limits.nvmeReaders = std::min<std::uint32_t>(8, limits.nvmeReaders);
  limits.fixedSsdReaders = std::min<std::uint32_t>(8, limits.fixedSsdReaders);
  limits.usbSsdReaders = std::min<std::uint32_t>(8, limits.usbSsdReaders);
  limits.rotationalReaders = std::min<std::uint32_t>(2, limits.rotationalReaders);
  limits.networkReaders = 1;
  // Unknown may be a mis-classed HDD, so it gets the Rotational cap and trial/rollback.
  limits.unknownReaders = std::min<std::uint32_t>(2, limits.unknownReaders);
  return limits;
}

[[nodiscard]] QString canonicalVolumeKey(QString key)
{
  key = key.trimmed();
#ifdef Q_OS_WIN
  key = key.toCaseFolded();
#endif
  return key;
}

[[nodiscard]] QString normalizedUncKey(const QString& path)
{
  QString normalized = QDir::fromNativeSeparators(path.trimmed());
  if (normalized.startsWith(QStringLiteral("//?/UNC/"), Qt::CaseInsensitive))
  {
    normalized = QStringLiteral("//") + normalized.mid(8);
  }

  if (!normalized.startsWith(QStringLiteral("//")))
  {
    return {};
  }

  const QStringList parts = normalized.mid(2).split(u'/', Qt::SkipEmptyParts);
  if (parts.size() < 2)
  {
    return {};
  }

  return QStringLiteral("win:unc:%1/%2")
    .arg(parts.at(0).toCaseFolded(), parts.at(1).toCaseFolded());
}

[[nodiscard]] QString normalizedDeviceKey(const QString& device)
{
  QString normalized = QDir::fromNativeSeparators(device.trimmed());
  while (normalized.size() > 1 && normalized.endsWith(u'/'))
  {
    normalized.chop(1);
  }

  QString uncKey = normalizedUncKey(normalized);
  if (!uncKey.isEmpty())
  {
    return uncKey;
  }

  if (normalized.startsWith(QStringLiteral("//?/volume{"), Qt::CaseInsensitive))
  {
    return QStringLiteral("win:") + normalized.mid(4).toCaseFolded();
  }

  return normalized.isEmpty() ? QString{}
                              : QStringLiteral("win:device:") + normalized.toCaseFolded();
}

#ifdef Q_OS_WIN

struct WindowsVolumePath
{
  QString absolutePath;
  QString rootPath;
};

[[nodiscard]] bool hasDrivePrefix(const QString& path) noexcept
{
  return path.size() >= 2 && path.at(0).isLetter() && path.at(1) == u':';
}

[[nodiscard]] QString absoluteWindowsPath(const QString& path)
{
  const QString trimmed = path.trimmed();
  if (trimmed.isEmpty())
  {
    return {};
  }

  QString native = QDir::toNativeSeparators(trimmed);
  if (
    native.startsWith(QStringLiteral("\\\\?\\")) || native.startsWith(QStringLiteral("\\\\.\\"))
    || native.startsWith(QStringLiteral("\\\\")))
  {
    return native;
  }

  if (hasDrivePrefix(native) && native.size() == 2)
  {
    native += u'\\';
    return native;
  }

  return QDir::toNativeSeparators(QFileInfo(trimmed).absoluteFilePath());
}

[[nodiscard]] QString uncRootPath(const QString& path)
{
  QString normalized = QDir::fromNativeSeparators(path.trimmed());
  if (normalized.startsWith(QStringLiteral("//?/UNC/"), Qt::CaseInsensitive))
  {
    normalized = QStringLiteral("//") + normalized.mid(8);
  }
  if (!normalized.startsWith(QStringLiteral("//")))
  {
    return {};
  }

  const QStringList parts = normalized.mid(2).split(u'/', Qt::SkipEmptyParts);
  if (parts.size() < 2)
  {
    return {};
  }
  return QDir::toNativeSeparators(QStringLiteral("//%1/%2/").arg(parts.at(0), parts.at(1)));
}

[[nodiscard]] WindowsVolumePath windowsVolumePath(const QString& path)
{
  WindowsVolumePath result;
  result.absolutePath = absoluteWindowsPath(path);
  if (result.absolutePath.isEmpty())
  {
    return result;
  }

  const QString uncRoot = uncRootPath(result.absolutePath);
  if (!uncRoot.isEmpty())
  {
    result.rootPath = uncRoot;
    return result;
  }

  std::vector<wchar_t> rootBuffer(32768);
  if (
    ::GetVolumePathNameW(
      reinterpret_cast<LPCWSTR>(result.absolutePath.utf16()),
      rootBuffer.data(),
      static_cast<DWORD>(rootBuffer.size()))
    != FALSE)
  {
    result.rootPath = QString::fromWCharArray(rootBuffer.data());
    return result;
  }

  if (hasDrivePrefix(result.absolutePath))
  {
    result.rootPath = result.absolutePath.left(2) + u'\\';
    return result;
  }

  const QStorageInfo storage(path);
  if (storage.isValid() && !storage.rootPath().isEmpty())
  {
    result.rootPath = QDir::toNativeSeparators(storage.rootPath());
  }
  return result;
}

[[nodiscard]] QString volumeGuidForRoot(QString rootPath)
{
  if (rootPath.isEmpty())
  {
    return {};
  }
  if (!rootPath.endsWith(u'\\') && !rootPath.endsWith(u'/'))
  {
    rootPath += u'\\';
  }

  std::array<wchar_t, 128> volumeName{};
  if (
    ::GetVolumeNameForVolumeMountPointW(
      reinterpret_cast<LPCWSTR>(rootPath.utf16()),
      volumeName.data(),
      static_cast<DWORD>(volumeName.size()))
    == FALSE)
  {
    return {};
  }
  return QString::fromWCharArray(volumeName.data());
}

[[nodiscard]] QString volumeHandlePath(const WindowsVolumePath& volumePath, const QString& device)
{
  QString handlePath = device.trimmed();
  if (!handlePath.startsWith(QStringLiteral("\\\\?\\Volume{"), Qt::CaseInsensitive))
  {
    handlePath = volumeGuidForRoot(volumePath.rootPath);
  }
  if (handlePath.startsWith(QStringLiteral("\\\\?\\Volume{"), Qt::CaseInsensitive))
  {
    while (handlePath.endsWith(u'\\') || handlePath.endsWith(u'/'))
    {
      handlePath.chop(1);
    }
    return handlePath;
  }

  if (hasDrivePrefix(volumePath.rootPath))
  {
    return QStringLiteral("\\\\.\\") + volumePath.rootPath.left(2);
  }
  return {};
}

[[nodiscard]] ResourceGovernor::VolumeClass
  classifyWindowsVolume(const WindowsVolumePath& volumePath, const QString& device)
{
  if (volumePath.rootPath.isEmpty())
  {
    return ResourceGovernor::VolumeClass::Unknown;
  }

  QString rootPath = volumePath.rootPath;
  if (!rootPath.endsWith(u'\\') && !rootPath.endsWith(u'/'))
  {
    rootPath += u'\\';
  }
  const UINT driveType = ::GetDriveTypeW(reinterpret_cast<LPCWSTR>(rootPath.utf16()));
  if (driveType == DRIVE_REMOTE || !normalizedUncKey(rootPath).isEmpty())
  {
    return ResourceGovernor::VolumeClass::Network;
  }
  if (driveType == DRIVE_RAMDISK)
  {
    return ResourceGovernor::VolumeClass::FixedSsd;
  }
  if (driveType == DRIVE_CDROM || driveType == DRIVE_NO_ROOT_DIR)
  {
    return ResourceGovernor::VolumeClass::Unknown;
  }

  const QString handlePath = volumeHandlePath(volumePath, device);
  if (handlePath.isEmpty())
  {
    return ResourceGovernor::VolumeClass::Unknown;
  }

  const HANDLE handle = ::CreateFileW(
    reinterpret_cast<LPCWSTR>(handlePath.utf16()),
    0,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    nullptr,
    OPEN_EXISTING,
    0,
    nullptr);
  if (handle == INVALID_HANDLE_VALUE)
  {
    return ResourceGovernor::VolumeClass::Unknown;
  }

  STORAGE_BUS_TYPE busType = BusTypeUnknown;
  bool busTypeKnown = false;
  STORAGE_PROPERTY_QUERY query{};
  query.PropertyId = StorageDeviceProperty;
  query.QueryType = PropertyStandardQuery;
  alignas(STORAGE_DEVICE_DESCRIPTOR) std::array<std::byte, 1024> descriptorBuffer{};
  DWORD bytesReturned = 0;
  if (
    ::DeviceIoControl(
      handle,
      IOCTL_STORAGE_QUERY_PROPERTY,
      &query,
      static_cast<DWORD>(sizeof(query)),
      descriptorBuffer.data(),
      static_cast<DWORD>(descriptorBuffer.size()),
      &bytesReturned,
      nullptr)
      != FALSE
    && bytesReturned >= offsetof(STORAGE_DEVICE_DESCRIPTOR, RawDeviceProperties))
  {
    const auto* descriptor =
      reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR*>(descriptorBuffer.data());
    busType = descriptor->BusType;
    busTypeKnown = true;
  }

  bool seekPenaltyKnown = false;
  bool incursSeekPenalty = true;
  query = {};
  query.PropertyId = StorageDeviceSeekPenaltyProperty;
  query.QueryType = PropertyStandardQuery;
  DEVICE_SEEK_PENALTY_DESCRIPTOR seekPenalty{};
  bytesReturned = 0;
  if (
    ::DeviceIoControl(
      handle,
      IOCTL_STORAGE_QUERY_PROPERTY,
      &query,
      static_cast<DWORD>(sizeof(query)),
      &seekPenalty,
      static_cast<DWORD>(sizeof(seekPenalty)),
      &bytesReturned,
      nullptr)
      != FALSE
    && bytesReturned >= sizeof(seekPenalty))
  {
    seekPenaltyKnown = true;
    incursSeekPenalty = seekPenalty.IncursSeekPenalty != FALSE;
  }

  bool trimKnown = false;
  bool trimEnabled = false;
  query = {};
  query.PropertyId = StorageDeviceTrimProperty;
  query.QueryType = PropertyStandardQuery;
  DEVICE_TRIM_DESCRIPTOR trim{};
  bytesReturned = 0;
  if (
    ::DeviceIoControl(
      handle,
      IOCTL_STORAGE_QUERY_PROPERTY,
      &query,
      static_cast<DWORD>(sizeof(query)),
      &trim,
      static_cast<DWORD>(sizeof(trim)),
      &bytesReturned,
      nullptr)
      != FALSE
    && bytesReturned >= sizeof(trim))
  {
    trimKnown = true;
    trimEnabled = trim.TrimEnabled != FALSE;
  }

  ::CloseHandle(handle);

  if (busTypeKnown && busType == BusTypeNvme)
  {
    return ResourceGovernor::VolumeClass::Nvme;
  }
  if (seekPenaltyKnown && incursSeekPenalty)
  {
    return ResourceGovernor::VolumeClass::Rotational;
  }
  if ((seekPenaltyKnown && !incursSeekPenalty) || (trimKnown && trimEnabled))
  {
    return busTypeKnown && busType == BusTypeUsb ? ResourceGovernor::VolumeClass::UsbSsd
                                                 : ResourceGovernor::VolumeClass::FixedSsd;
  }
  return ResourceGovernor::VolumeClass::Unknown;
}

#endif

template<typename Container>
void eraseWaiter(Container& waiters, std::uint64_t waiterId)
{
  const auto iterator = std::find(waiters.begin(), waiters.end(), waiterId);
  if (iterator != waiters.end())
  {
    waiters.erase(iterator);
  }
}

}  // namespace

struct ResourceGovernor::State : std::enable_shared_from_this<ResourceGovernor::State>
{
  struct WorkloadCounters
  {
    std::uint64_t activePermits = 0;
    std::uint64_t activeReaders = 0;
    std::uint64_t waitingReservations = 0;
    std::uint64_t waitingReaders = 0;
    std::uint64_t queuedMemoryBytes = 0;
    std::uint64_t outstandingBytes = 0;
    std::uint64_t totalReservations = 0;
    std::uint64_t totalReaderAcquisitions = 0;
    std::uint64_t cancelledAcquisitions = 0;
  };

  struct VolumeState
  {
    struct ReadSample final
    {
      std::uint64_t bytes = 0;
      std::uint64_t elapsedNanoseconds = 0;
      std::uint64_t nanosecondsPerMiB = 0;
      std::chrono::steady_clock::time_point startedAt;
      std::chrono::steady_clock::time_point completedAt;
    };

    QString rootPath;
    VolumeClass volumeClass = VolumeClass::Unknown;
    std::uint32_t readerLimit = 1;
    std::optional<std::uint32_t> readerLimitOverride;
    std::uint32_t activeReaders = 0;
    std::uint64_t waitingReservations = 0;
    std::uint64_t waitingReaders = 0;
    std::uint64_t outstandingBytes = 0;
    std::uint64_t peakOutstandingBytes = 0;
    std::uint64_t totalReservations = 0;
    std::uint64_t totalReaderAcquisitions = 0;
    std::uint64_t cancelledAcquisitions = 0;
    std::uint64_t readSampleCount = 0;
    std::uint64_t sampledReadBytes = 0;
    std::uint64_t sampledReadNanoseconds = 0;
    std::chrono::steady_clock::time_point lastReadSampleCompletedAt;
    std::uint64_t recentReadBytesPerSecond = 0;
    std::uint64_t p95NanosecondsPerMiB = 0;
    std::uint64_t samplesAtLastAdaptation = 0;
    std::uint64_t ioFailures = 0;
    std::uint64_t trialBaselineBytesPerSecond = 0;
    std::uint64_t trialBaselineP95NanosecondsPerMiB = 0;
    std::uint64_t acceptedBytesPerSecond = 0;
    std::uint64_t acceptedP95NanosecondsPerMiB = 0;
    std::uint64_t previousSaturatedBytesPerSecond = 0;
    std::uint64_t previousSaturatedP95NanosecondsPerMiB = 0;
    std::uint32_t consecutiveSaturatedWindows = 0;
    // A single noisy read window must not make the governor bounce back to a
    // higher concurrency immediately after it reduced load.  Keep both a
    // sample and a wall-clock floor: the former makes the policy deterministic
    // in tests and the latter protects fast devices whose samples arrive very
    // quickly in production.
    std::uint64_t increaseBlockedUntilSample = 0;
    std::chrono::steady_clock::time_point increaseBlockedUntil;
    std::uint32_t consecutiveRegressedWindows = 0;
    std::uint32_t trialPreviousReaderLimit = 0;
    bool readerIncreaseTrial = false;
    bool profileConfigured = false;
    std::deque<ReadSample> readSamples;
    std::deque<std::uint64_t> outstandingWaiters;
    std::deque<std::uint64_t> readerWaiters;
  };

  struct PreparedWork
  {
    WorkRequest request;
    VolumeInfo volume;
    bool usesVolume = false;
  };

  static void resetAdaptiveBaselines(VolumeState& volume) noexcept
  {
    volume.trialBaselineBytesPerSecond = 0;
    volume.trialBaselineP95NanosecondsPerMiB = 0;
    volume.acceptedBytesPerSecond = 0;
    volume.acceptedP95NanosecondsPerMiB = 0;
    volume.previousSaturatedBytesPerSecond = 0;
    volume.previousSaturatedP95NanosecondsPerMiB = 0;
    volume.consecutiveSaturatedWindows = 0;
    volume.consecutiveRegressedWindows = 0;
    volume.trialPreviousReaderLimit = 0;
    volume.readerIncreaseTrial = false;
  }

  static void armReaderIncreaseCooldown(
    VolumeState& volume,
    const std::chrono::steady_clock::time_point observedAt,
    const std::uint64_t observedSampleCount) noexcept
  {
    // Four adaptation intervals and eight seconds provide enough fresh I/O
    // evidence for a transient latency spike to leave the window.  Reader
    // failures still downshift immediately; this only delays a speculative
    // increase back into a failing state.
    constexpr std::uint64_t kCooldownSamples = 4U * 16U;
    constexpr auto kCooldown = std::chrono::seconds(8);
    volume.increaseBlockedUntilSample = saturatingAdd(observedSampleCount, kCooldownSamples);
    volume.increaseBlockedUntil = observedAt + kCooldown;
  }

  [[nodiscard]] static bool readerIncreaseCooldownExpired(
    const VolumeState& volume,
    const std::chrono::steady_clock::time_point observedAt) noexcept
  {
    return volume.readSampleCount >= volume.increaseBlockedUntilSample
           && observedAt >= volume.increaseBlockedUntil;
  }

  explicit State(Limits initialLimits) : limits(sanitizeLimits(initialLimits))
  {}

  [[nodiscard]] bool cancellationRequested(
    const std::stop_token& stopToken, const std::atomic_bool* cancelToken) const noexcept
  {
    return stopToken.stop_requested()
           || (cancelToken != nullptr && cancelToken->load(std::memory_order_acquire));
  }

  template<typename Predicate>
  void waitForChange(
    std::unique_lock<std::mutex>& lock,
    const std::stop_token& stopToken,
    const std::atomic_bool* cancelToken,
    Predicate predicate)
  {
    if (cancelToken != nullptr)
    {
      condition.wait_for(lock, CancellationPollInterval, std::move(predicate));
    }
    else if (stopToken.stop_possible())
    {
      condition.wait(lock, stopToken, std::move(predicate));
    }
    else
    {
      condition.wait(lock, std::move(predicate));
    }
  }

  [[nodiscard]] std::uint64_t nextWaiterIdLocked() noexcept
  {
    if (nextWaiterId == 0)
    {
      nextWaiterId = 1;
    }
    return nextWaiterId++;
  }

  [[nodiscard]] VolumeState& ensureVolumeLocked(const VolumeInfo& info)
  {
    auto iterator = volumes.find(info.key);
    if (iterator == volumes.end())
    {
      VolumeState volume;
      volume.rootPath = info.rootPath;
      volume.volumeClass = info.volumeClass;
      volume.readerLimit = ResourceGovernor::defaultReaderLimit(info.volumeClass, limits);
      iterator = volumes.insert(info.key, std::move(volume));
    }
    else if (!iterator->profileConfigured)
    {
      if (iterator->rootPath.isEmpty() && !info.rootPath.isEmpty())
      {
        iterator->rootPath = info.rootPath;
      }
      if (info.volumeClass != VolumeClass::Unknown)
      {
        iterator->volumeClass = info.volumeClass;
        if (!iterator->readerLimitOverride.has_value())
        {
          iterator->readerLimit = ResourceGovernor::defaultReaderLimit(info.volumeClass, limits);
        }
      }
    }
    return iterator.value();
  }

  [[nodiscard]] bool
    canReserveLocked(const PreparedWork& work, std::uint64_t waiterId) const noexcept
  {
    const std::uint64_t currentGlobalAdmissionBytes =
      saturatingAdd(queuedMemoryBytes, outstandingBytes);
    const std::uint64_t requestedGlobalAdmissionBytes =
      saturatingAdd(work.request.queuedMemoryBytes, work.request.volumeOutstandingBytes);
    if (requestedGlobalAdmissionBytes > 0)
    {
      if (!memoryWaiters.empty() && (waiterId == 0 || memoryWaiters.front() != waiterId))
      {
        return false;
      }
      if (
        currentGlobalAdmissionBytes > limits.globalQueuedMemoryBytes
        || requestedGlobalAdmissionBytes
             > limits.globalQueuedMemoryBytes - currentGlobalAdmissionBytes)
      {
        return false;
      }
    }

    if (work.request.volumeOutstandingBytes > 0)
    {
      const auto iterator = volumes.constFind(work.volume.key);
      if (iterator == volumes.cend())
      {
        return false;
      }
      if (
        !iterator->outstandingWaiters.empty()
        && (waiterId == 0 || iterator->outstandingWaiters.front() != waiterId))
      {
        return false;
      }
      if (
        iterator->outstandingBytes > limits.perVolumeOutstandingBytes
        || work.request.volumeOutstandingBytes
             > limits.perVolumeOutstandingBytes - iterator->outstandingBytes)
      {
        return false;
      }
      if (
        work.request.volumeOutstandingBytes
        > std::numeric_limits<std::uint64_t>::max() - outstandingBytes)
      {
        return false;
      }
    }

    const WorkloadCounters& workload = workloads.at(workloadIndex(work.request.workload));
    if (workload.activePermits == std::numeric_limits<std::uint64_t>::max())
    {
      return false;
    }
    if (
      work.request.volumeOutstandingBytes
      > std::numeric_limits<std::uint64_t>::max() - workload.outstandingBytes)
    {
      return false;
    }
    return activePermits != std::numeric_limits<std::uint64_t>::max();
  }

  [[nodiscard]] ResourceGovernor::ReadSampleResult recordReadSampleLocked(
    const QString& volumeKey, const ResourceGovernor::NativeReadSample& sample)
  {
    constexpr std::uint64_t kMiB = 1024ULL * 1024ULL;
    constexpr std::size_t kWindowSize = 32U;
    constexpr std::uint64_t kAdaptationInterval = 16U;
    ResourceGovernor::ReadSampleResult result;
    auto iterator = volumes.find(volumeKey);
    if (
      closed || iterator == volumes.end() || sample.bytesRead == 0
      || sample.completedAt <= sample.startedAt)
    {
      return result;
    }

    const auto elapsed =
      std::chrono::duration_cast<std::chrono::nanoseconds>(sample.completedAt - sample.startedAt)
        .count();
    if (elapsed <= 0)
    {
      return result;
    }
    const std::uint64_t elapsedNanoseconds = static_cast<std::uint64_t>(elapsed);
    VolumeState& volume = iterator.value();
    if (
      volume.lastReadSampleCompletedAt == std::chrono::steady_clock::time_point{}
      || sample.completedAt > volume.lastReadSampleCompletedAt)
    {
      volume.lastReadSampleCompletedAt = sample.completedAt;
    }
    const std::uint64_t normalizedLatency = nanosecondsPerMiB(elapsedNanoseconds, sample.bytesRead);
    volume.readSamples.push_back(
      VolumeState::ReadSample{
        sample.bytesRead,
        elapsedNanoseconds,
        normalizedLatency,
        sample.startedAt,
        sample.completedAt});
    volume.sampledReadBytes = saturatingAdd(volume.sampledReadBytes, sample.bytesRead);
    volume.sampledReadNanoseconds =
      saturatingAdd(volume.sampledReadNanoseconds, elapsedNanoseconds);
    saturatingIncrement(volume.readSampleCount);
    while (volume.readSamples.size() > kWindowSize)
    {
      volume.readSamples.pop_front();
    }

    std::vector<std::uint64_t> normalizedLatencies;
    normalizedLatencies.reserve(volume.readSamples.size());
    for (const VolumeState::ReadSample& recordedSample : volume.readSamples)
    {
      normalizedLatencies.push_back(recordedSample.nanosecondsPerMiB);
    }
    std::sort(normalizedLatencies.begin(), normalizedLatencies.end());
    // Use the empirical nearest-rank percentile.  With the 32-sample window,
    // p95 is the 31st ordered sample (zero-based index 30); interpolating via
    // floor(0.95 * (n - 1)) would select only the 30th sample and could hide a
    // latency regression from the reader-adaptation gates.
    const std::size_t p95Rank =
      normalizedLatencies.empty() ? 0U : (95U * normalizedLatencies.size() + 99U) / 100U;
    const std::size_t p95Index = p95Rank == 0U ? 0U : p95Rank - 1U;
    volume.p95NanosecondsPerMiB =
      normalizedLatencies.empty() ? 0U : normalizedLatencies.at(p95Index);

    const std::size_t recentFirst = volume.readSamples.size() > kAdaptationInterval
                                      ? volume.readSamples.size() - kAdaptationInterval
                                      : 0U;
    std::uint64_t recentBytes = 0;
    std::vector<const VolumeState::ReadSample*> recentSamples;
    recentSamples.reserve(volume.readSamples.size() - recentFirst);
    for (std::size_t index = recentFirst; index < volume.readSamples.size(); ++index)
    {
      const VolumeState::ReadSample& recent = volume.readSamples[index];
      recentBytes = saturatingAdd(recentBytes, recent.bytes);
      recentSamples.push_back(&recent);
    }
    std::sort(
      recentSamples.begin(),
      recentSamples.end(),
      [](const VolumeState::ReadSample* left, const VolumeState::ReadSample* right) {
        return left->startedAt != right->startedAt ? left->startedAt < right->startedAt
                                                   : left->completedAt < right->completedAt;
      });
    std::uint64_t activeReadNanoseconds = 0;
    if (!recentSamples.empty())
    {
      auto intervalStart = recentSamples.front()->startedAt;
      auto intervalEnd = recentSamples.front()->completedAt;
      for (std::size_t index = 1; index < recentSamples.size(); ++index)
      {
        const VolumeState::ReadSample& recent = *recentSamples[index];
        if (recent.startedAt <= intervalEnd)
        {
          intervalEnd = std::max(intervalEnd, recent.completedAt);
          continue;
        }
        const auto intervalNanoseconds =
          std::chrono::duration_cast<std::chrono::nanoseconds>(intervalEnd - intervalStart).count();
        if (intervalNanoseconds > 0)
        {
          activeReadNanoseconds =
            saturatingAdd(activeReadNanoseconds, static_cast<std::uint64_t>(intervalNanoseconds));
        }
        intervalStart = recent.startedAt;
        intervalEnd = recent.completedAt;
      }
      const auto intervalNanoseconds =
        std::chrono::duration_cast<std::chrono::nanoseconds>(intervalEnd - intervalStart).count();
      if (intervalNanoseconds > 0)
      {
        activeReadNanoseconds =
          saturatingAdd(activeReadNanoseconds, static_cast<std::uint64_t>(intervalNanoseconds));
      }
    }
    volume.recentReadBytesPerSecond = bytesPerSecond(recentBytes, activeReadNanoseconds);
    const auto currentResult = [&]() {
      result.accepted = true;
      result.readerLimit = volume.readerLimit;
      result.activeReaders = volume.activeReaders;
      result.readSampleCount = volume.readSampleCount;
      result.sampledReadBytes = volume.sampledReadBytes;
      result.recentReadBytesPerSecond = volume.recentReadBytesPerSecond;
      result.p95NanosecondsPerMiB = volume.p95NanosecondsPerMiB;
      return result;
    };

    if (
      volume.readerLimitOverride.has_value() || volume.readSampleCount < 32U
      || volume.sampledReadBytes < 64ULL * kMiB
      || volume.readSampleCount - volume.samplesAtLastAdaptation < kAdaptationInterval)
    {
      return currentResult();
    }
    volume.samplesAtLastAdaptation = volume.readSampleCount;

    const bool adaptiveStorage =
      volume.volumeClass == VolumeClass::Nvme || volume.volumeClass == VolumeClass::FixedSsd
      || volume.volumeClass == VolumeClass::UsbSsd || volume.volumeClass == VolumeClass::Rotational
      || volume.volumeClass == VolumeClass::Unknown;
    if (!adaptiveStorage)
    {
      volume.consecutiveSaturatedWindows = 0;
      return currentResult();
    }

    // Exact native-read intervals can overlap with sibling readers and have
    // CPU hashing gaps between them. Their union counts overlap once while
    // excluding non-I/O gaps, yielding aggregate device read throughput.
    const std::uint64_t windowBytesPerSecond = volume.recentReadBytesPerSecond;

    const bool saturated = volume.activeReaders >= volume.readerLimit || volume.waitingReaders > 0;
    const auto observeSaturatedWindow = [&](const bool allowReaderIncrease) {
      const std::uint32_t maximumReaders = (volume.volumeClass == VolumeClass::Rotational
                                            || volume.volumeClass == VolumeClass::Unknown)
                                             ? 2U
                                             : 8U;
      if (!saturated)
      {
        volume.consecutiveSaturatedWindows = 0;
        volume.previousSaturatedBytesPerSecond = 0;
        volume.previousSaturatedP95NanosecondsPerMiB = 0;
        return;
      }
      if (!allowReaderIncrease)
      {
        // Do not accumulate evidence while a post-change cooldown is active.
        // Once it expires, the next two complete windows must be fresh and
        // mutually stable before another trial is admitted.
        volume.consecutiveSaturatedWindows = 0;
        volume.previousSaturatedBytesPerSecond = 0;
        volume.previousSaturatedP95NanosecondsPerMiB = 0;
        return;
      }
      const bool firstSaturatedWindow = volume.previousSaturatedBytesPerSecond == 0
                                        || volume.previousSaturatedP95NanosecondsPerMiB == 0;
      const bool throughputStable =
        firstSaturatedWindow
        || (static_cast<long double>(windowBytesPerSecond)
              >= static_cast<long double>(volume.previousSaturatedBytesPerSecond) * 0.90L
            && static_cast<long double>(windowBytesPerSecond)
                 <= static_cast<long double>(volume.previousSaturatedBytesPerSecond) * 1.10L);
      const bool latencyStable =
        firstSaturatedWindow
        || (static_cast<long double>(volume.p95NanosecondsPerMiB)
              >= static_cast<long double>(volume.previousSaturatedP95NanosecondsPerMiB) * 0.90L
            && static_cast<long double>(volume.p95NanosecondsPerMiB)
                 <= static_cast<long double>(volume.previousSaturatedP95NanosecondsPerMiB) * 1.10L);
      volume.consecutiveSaturatedWindows =
        throughputStable && latencyStable
          ? std::min<std::uint32_t>(2U, volume.consecutiveSaturatedWindows + 1U)
          : 1U;
      volume.previousSaturatedBytesPerSecond = windowBytesPerSecond;
      volume.previousSaturatedP95NanosecondsPerMiB = volume.p95NanosecondsPerMiB;
      if (
        allowReaderIncrease && volume.consecutiveSaturatedWindows >= 2U
        && volume.readerLimit < maximumReaders)
      {
        volume.trialPreviousReaderLimit = volume.readerLimit;
        volume.trialBaselineBytesPerSecond = windowBytesPerSecond;
        volume.trialBaselineP95NanosecondsPerMiB = volume.p95NanosecondsPerMiB;
        ++volume.readerLimit;
        volume.readerIncreaseTrial = true;
        volume.consecutiveSaturatedWindows = 0;
      }
    };

    if (volume.readerIncreaseTrial)
    {
      const bool throughputImproved =
        static_cast<long double>(windowBytesPerSecond)
        >= static_cast<long double>(volume.trialBaselineBytesPerSecond) * 1.05L;
      const bool latencyWithinTenPercent =
        static_cast<long double>(volume.p95NanosecondsPerMiB)
        <= static_cast<long double>(volume.trialBaselineP95NanosecondsPerMiB) * 1.10L;
      // An increase is retained only when it proves a material gain. Neutral,
      // noisy, and regressed trials all return to the known-safe reader count.
      if (!throughputImproved || !latencyWithinTenPercent)
      {
        volume.readerLimit = volume.trialPreviousReaderLimit;
        armReaderIncreaseCooldown(volume, sample.completedAt, volume.readSampleCount);
      }
      else
      {
        volume.acceptedBytesPerSecond = windowBytesPerSecond;
        volume.acceptedP95NanosecondsPerMiB = volume.p95NanosecondsPerMiB;
        armReaderIncreaseCooldown(volume, sample.completedAt, volume.readSampleCount);
      }
      volume.readerIncreaseTrial = false;
      volume.trialPreviousReaderLimit = 0;
      volume.consecutiveSaturatedWindows = 0;
      volume.previousSaturatedBytesPerSecond = windowBytesPerSecond;
      volume.previousSaturatedP95NanosecondsPerMiB = volume.p95NanosecondsPerMiB;
      return currentResult();
    }

    if (
      saturated && volume.acceptedBytesPerSecond != 0 && volume.acceptedP95NanosecondsPerMiB != 0
      && volume.readerLimit > 1U)
    {
      const bool throughputRegressed =
        static_cast<long double>(windowBytesPerSecond)
        < static_cast<long double>(volume.acceptedBytesPerSecond) * 0.85L;
      const bool latencyRegressed =
        static_cast<long double>(volume.p95NanosecondsPerMiB)
        > static_cast<long double>(volume.acceptedP95NanosecondsPerMiB) * 1.25L;
      if (throughputRegressed || latencyRegressed)
      {
        ++volume.consecutiveRegressedWindows;
        const bool severeThroughputRegression =
          static_cast<long double>(windowBytesPerSecond)
          < static_cast<long double>(volume.acceptedBytesPerSecond) * 0.60L;
        const bool severeLatencyRegression =
          static_cast<long double>(volume.p95NanosecondsPerMiB)
          > static_cast<long double>(volume.acceptedP95NanosecondsPerMiB) * 2.0L;
        if (volume.consecutiveRegressedWindows >= 2U || severeThroughputRegression
            || severeLatencyRegression)
        {
          --volume.readerLimit;
          armReaderIncreaseCooldown(volume, sample.completedAt, volume.readSampleCount);
          resetAdaptiveBaselines(volume);
          return currentResult();
        }
      }
      else
      {
        volume.consecutiveRegressedWindows = 0;
      }
    }
    else if (
      saturated && volume.acceptedBytesPerSecond == 0 && volume.acceptedP95NanosecondsPerMiB == 0
      && windowBytesPerSecond != 0 && volume.p95NanosecondsPerMiB != 0)
    {
      volume.acceptedBytesPerSecond = windowBytesPerSecond;
      volume.acceptedP95NanosecondsPerMiB = volume.p95NanosecondsPerMiB;
    }

    observeSaturatedWindow(readerIncreaseCooldownExpired(volume, sample.completedAt));
    return currentResult();
  }

  void recordReadFailureLocked(const QString& volumeKey)
  {
    auto iterator = volumes.find(volumeKey);
    if (iterator == volumes.end() || iterator->readerLimitOverride.has_value())
    {
      return;
    }
    VolumeState& volume = iterator.value();
    saturatingIncrement(volume.ioFailures);
    if (volume.volumeClass == VolumeClass::Network)
    {
      return;
    }
    // A failure is a new observation, so the wall-clock cooldown must begin
    // when the failure is recorded.  Reusing the last successful sample's
    // timestamp can make a long-idle volume's cooldown expire immediately and
    // allow a speculative reader increase straight back into the failing I/O.
    const std::chrono::steady_clock::time_point cooldownOrigin =
      std::chrono::steady_clock::now();
    if (volume.readerIncreaseTrial)
    {
      volume.readerLimit = volume.trialPreviousReaderLimit;
      armReaderIncreaseCooldown(volume, cooldownOrigin, volume.readSampleCount);
    }
    else if (volume.readerLimit > 1U)
    {
      --volume.readerLimit;
      armReaderIncreaseCooldown(volume, cooldownOrigin, volume.readSampleCount);
    }
    else
    {
      // Even at the floor, keep speculative increases out of the next few
      // windows after an I/O failure.
      armReaderIncreaseCooldown(volume, cooldownOrigin, volume.readSampleCount);
    }
    resetAdaptiveBaselines(volume);
    volume.samplesAtLastAdaptation = volume.readSampleCount;
  }

  [[nodiscard]] Permit reserveLocked(const PreparedWork& work)
  {
    queuedMemoryBytes += work.request.queuedMemoryBytes;
    peakQueuedMemoryBytes = std::max(peakQueuedMemoryBytes, queuedMemoryBytes);
    outstandingBytes += work.request.volumeOutstandingBytes;
    peakOutstandingBytes = std::max(peakOutstandingBytes, outstandingBytes);
    ++activePermits;
    saturatingIncrement(totalReservations);

    WorkloadCounters& workload = workloads.at(workloadIndex(work.request.workload));
    ++workload.activePermits;
    workload.queuedMemoryBytes += work.request.queuedMemoryBytes;
    workload.outstandingBytes += work.request.volumeOutstandingBytes;
    saturatingIncrement(workload.totalReservations);

    if (work.usesVolume)
    {
      VolumeState& volume = volumes[work.volume.key];
      volume.outstandingBytes += work.request.volumeOutstandingBytes;
      volume.peakOutstandingBytes = std::max(volume.peakOutstandingBytes, volume.outstandingBytes);
      saturatingIncrement(volume.totalReservations);
    }

    return Permit(
      shared_from_this(),
      work.request.workload,
      work.volume.key,
      work.request.queuedMemoryBytes,
      work.request.volumeOutstandingBytes,
      work.request.needsReader);
  }

  void removeReservationWaiterLocked(const PreparedWork& work, std::uint64_t waiterId)
  {
    if (work.request.queuedMemoryBytes > 0 || work.request.volumeOutstandingBytes > 0)
    {
      eraseWaiter(memoryWaiters, waiterId);
    }
    if (work.request.volumeOutstandingBytes > 0)
    {
      auto iterator = volumes.find(work.volume.key);
      if (iterator != volumes.end())
      {
        eraseWaiter(iterator->outstandingWaiters, waiterId);
      }
    }

    checkedSubtract(waitingReservations, 1);
    WorkloadCounters& workload = workloads.at(workloadIndex(work.request.workload));
    checkedSubtract(workload.waitingReservations, 1);
    if (work.usesVolume)
    {
      auto iterator = volumes.find(work.volume.key);
      if (iterator != volumes.end())
      {
        checkedSubtract(iterator->waitingReservations, 1);
      }
    }
  }

  void recordCancelledLocked(const PreparedWork& work)
  {
    saturatingIncrement(cancelledAcquisitions);
    WorkloadCounters& workload = workloads.at(workloadIndex(work.request.workload));
    saturatingIncrement(workload.cancelledAcquisitions);
    if (work.usesVolume)
    {
      auto iterator = volumes.find(work.volume.key);
      if (iterator != volumes.end())
      {
        saturatingIncrement(iterator->cancelledAcquisitions);
      }
    }
  }

  [[nodiscard]] AcquireResult reserve(
    const PreparedWork& work,
    std::stop_token stopToken,
    const std::atomic_bool* cancelToken,
    bool tryOnly)
  {
    AcquireResult result;
    std::unique_lock lock(mutex);

    if (
      !isValidWorkload(work.request.workload)
      || (!work.request.needsReader && work.request.queuedMemoryBytes == 0 && work.request.volumeOutstandingBytes == 0)
      || (work.usesVolume && work.volume.key.isEmpty()))
    {
      saturatingIncrement(invalidRequests);
      result.outcome = AcquireOutcome::InvalidRequest;
      return result;
    }

    const std::uint64_t requestedGlobalAdmissionBytes =
      saturatingAdd(work.request.queuedMemoryBytes, work.request.volumeOutstandingBytes);
    if (
      requestedGlobalAdmissionBytes > limits.globalQueuedMemoryBytes
      || work.request.volumeOutstandingBytes > limits.perVolumeOutstandingBytes)
    {
      saturatingIncrement(oversizedRequests);
      result.outcome = AcquireOutcome::RequestTooLarge;
      return result;
    }

    if (work.usesVolume)
    {
      (void)ensureVolumeLocked(work.volume);
    }

    if (cancellationRequested(stopToken, cancelToken))
    {
      recordCancelledLocked(work);
      result.outcome = AcquireOutcome::Cancelled;
      return result;
    }
    if (closed)
    {
      saturatingIncrement(closedAcquisitions);
      result.outcome = AcquireOutcome::Closed;
      return result;
    }

    if (canReserveLocked(work, 0))
    {
      result.permit = reserveLocked(work);
      result.outcome = AcquireOutcome::Acquired;
      return result;
    }
    if (tryOnly)
    {
      saturatingIncrement(wouldBlockRequests);
      result.outcome = AcquireOutcome::WouldBlock;
      return result;
    }

    const std::uint64_t waiterId = nextWaiterIdLocked();
    if (work.request.queuedMemoryBytes > 0 || work.request.volumeOutstandingBytes > 0)
    {
      memoryWaiters.push_back(waiterId);
    }
    if (work.request.volumeOutstandingBytes > 0)
    {
      volumes[work.volume.key].outstandingWaiters.push_back(waiterId);
    }
    ++waitingReservations;
    ++workloads.at(workloadIndex(work.request.workload)).waitingReservations;
    if (work.usesVolume)
    {
      ++volumes[work.volume.key].waitingReservations;
    }

    while (!closed && !cancellationRequested(stopToken, cancelToken)
           && !canReserveLocked(work, waiterId))
    {
      waitForChange(lock, stopToken, cancelToken, [&]() {
        return closed || cancellationRequested(stopToken, cancelToken)
               || canReserveLocked(work, waiterId);
      });
    }

    removeReservationWaiterLocked(work, waiterId);
    if (cancellationRequested(stopToken, cancelToken))
    {
      recordCancelledLocked(work);
      result.outcome = AcquireOutcome::Cancelled;
      lock.unlock();
      condition.notify_all();
      return result;
    }
    if (closed)
    {
      saturatingIncrement(closedAcquisitions);
      result.outcome = AcquireOutcome::Closed;
      lock.unlock();
      condition.notify_all();
      return result;
    }

    result.permit = reserveLocked(work);
    result.outcome = AcquireOutcome::Acquired;
    lock.unlock();
    condition.notify_all();
    return result;
  }

  [[nodiscard]] bool
    canAcquireReaderLocked(const QString& volumeKey, std::uint64_t waiterId) const noexcept
  {
    const auto iterator = volumes.constFind(volumeKey);
    if (iterator == volumes.cend())
    {
      return false;
    }
    if (
      !iterator->readerWaiters.empty()
      && (waiterId == 0 || iterator->readerWaiters.front() != waiterId))
    {
      return false;
    }
    return iterator->activeReaders < iterator->readerLimit;
  }

  void releaseQueuedMemoryLocked(Permit& permit) noexcept
  {
    if (permit.m_queuedMemoryBytes == 0)
    {
      return;
    }
    checkedSubtract(queuedMemoryBytes, permit.m_queuedMemoryBytes);
    WorkloadCounters& workload = workloads.at(workloadIndex(permit.m_workload));
    checkedSubtract(workload.queuedMemoryBytes, permit.m_queuedMemoryBytes);
    permit.m_queuedMemoryBytes = 0;
  }

  void releasePermitLocked(Permit& permit) noexcept
  {
    if (!permit.m_active)
    {
      return;
    }

    releaseQueuedMemoryLocked(permit);
    WorkloadCounters& workload = workloads.at(workloadIndex(permit.m_workload));
    if (permit.m_hasReader)
    {
      checkedSubtract(activeReaders, 1);
      checkedSubtract(workload.activeReaders, 1);
    }

    if (!permit.m_volumeKey.isEmpty())
    {
      auto iterator = volumes.find(permit.m_volumeKey);
      if (iterator != volumes.end())
      {
        if (permit.m_hasReader)
        {
          checkedSubtract(iterator->activeReaders, 1);
        }
        checkedSubtract(iterator->outstandingBytes, permit.m_outstandingBytes);
      }
    }

    checkedSubtract(outstandingBytes, permit.m_outstandingBytes);
    checkedSubtract(workload.outstandingBytes, permit.m_outstandingBytes);
    checkedSubtract(activePermits, 1);
    checkedSubtract(workload.activePermits, 1);
    saturatingIncrement(totalReleases);

    permit.m_active = false;
    permit.m_started = false;
    permit.m_hasReader = false;
    permit.m_needsReader = false;
    permit.m_outstandingBytes = 0;
    permit.m_volumeKey.clear();
    permit.m_state.reset();
  }

  [[nodiscard]] AcquireOutcome beginRead(
    Permit& permit,
    std::stop_token stopToken,
    const std::atomic_bool* cancelToken,
    const bool tryOnly)
  {
    std::unique_lock lock(mutex);
    if (
      !permit.m_active || permit.m_started || !permit.m_needsReader || permit.m_volumeKey.isEmpty())
    {
      return AcquireOutcome::InvalidRequest;
    }

    auto volumeIterator = volumes.find(permit.m_volumeKey);
    if (volumeIterator == volumes.end())
    {
      return AcquireOutcome::InvalidRequest;
    }

    auto cancelAndRelease = [&]() {
      saturatingIncrement(cancelledAcquisitions);
      WorkloadCounters& workload = workloads.at(workloadIndex(permit.m_workload));
      saturatingIncrement(workload.cancelledAcquisitions);
      auto iterator = volumes.find(permit.m_volumeKey);
      if (iterator != volumes.end())
      {
        saturatingIncrement(iterator->cancelledAcquisitions);
      }
      releasePermitLocked(permit);
    };

    if (cancellationRequested(stopToken, cancelToken))
    {
      cancelAndRelease();
      lock.unlock();
      condition.notify_all();
      return AcquireOutcome::Cancelled;
    }
    if (closed)
    {
      saturatingIncrement(closedAcquisitions);
      releasePermitLocked(permit);
      lock.unlock();
      condition.notify_all();
      return AcquireOutcome::Closed;
    }

    std::uint64_t waiterId = 0;
    if (!canAcquireReaderLocked(permit.m_volumeKey, 0))
    {
      if (tryOnly)
      {
        saturatingIncrement(wouldBlockRequests);
        return AcquireOutcome::WouldBlock;
      }
      waiterId = nextWaiterIdLocked();
      volumeIterator->readerWaiters.push_back(waiterId);
      ++waitingReaders;
      ++workloads.at(workloadIndex(permit.m_workload)).waitingReaders;
      ++volumeIterator->waitingReaders;

      while (!closed && !cancellationRequested(stopToken, cancelToken)
             && !canAcquireReaderLocked(permit.m_volumeKey, waiterId))
      {
        waitForChange(lock, stopToken, cancelToken, [&]() {
          return closed || cancellationRequested(stopToken, cancelToken)
                 || canAcquireReaderLocked(permit.m_volumeKey, waiterId);
        });
      }

      volumeIterator = volumes.find(permit.m_volumeKey);
      if (volumeIterator != volumes.end())
      {
        eraseWaiter(volumeIterator->readerWaiters, waiterId);
        checkedSubtract(volumeIterator->waitingReaders, 1);
      }
      checkedSubtract(waitingReaders, 1);
      checkedSubtract(workloads.at(workloadIndex(permit.m_workload)).waitingReaders, 1);
    }

    if (cancellationRequested(stopToken, cancelToken))
    {
      cancelAndRelease();
      lock.unlock();
      condition.notify_all();
      return AcquireOutcome::Cancelled;
    }
    if (closed)
    {
      saturatingIncrement(closedAcquisitions);
      releasePermitLocked(permit);
      lock.unlock();
      condition.notify_all();
      return AcquireOutcome::Closed;
    }

    volumeIterator = volumes.find(permit.m_volumeKey);
    if (volumeIterator == volumes.end())
    {
      return AcquireOutcome::InvalidRequest;
    }

    releaseQueuedMemoryLocked(permit);
    ++volumeIterator->activeReaders;
    ++activeReaders;
    WorkloadCounters& workload = workloads.at(workloadIndex(permit.m_workload));
    ++workload.activeReaders;
    saturatingIncrement(volumeIterator->totalReaderAcquisitions);
    saturatingIncrement(totalReaderAcquisitions);
    saturatingIncrement(workload.totalReaderAcquisitions);
    permit.m_started = true;
    permit.m_hasReader = true;

    lock.unlock();
    condition.notify_all();
    return AcquireOutcome::Acquired;
  }

  [[nodiscard]] AcquireOutcome beginWithoutReader(Permit& permit)
  {
    std::unique_lock lock(mutex);
    if (!permit.m_active || permit.m_started || permit.m_needsReader)
    {
      return AcquireOutcome::InvalidRequest;
    }
    if (closed)
    {
      saturatingIncrement(closedAcquisitions);
      releasePermitLocked(permit);
      lock.unlock();
      condition.notify_all();
      return AcquireOutcome::Closed;
    }

    releaseQueuedMemoryLocked(permit);
    permit.m_started = true;
    lock.unlock();
    condition.notify_all();
    return AcquireOutcome::Acquired;
  }

  void release(Permit& permit) noexcept
  {
    {
      std::lock_guard lock(mutex);
      releasePermitLocked(permit);
    }
    condition.notify_all();
  }

  Limits limits;
  mutable std::mutex mutex;
  std::condition_variable_any condition;
  bool closed = false;
  QHash<QString, VolumeState> volumes;
  std::array<WorkloadCounters, WorkloadClassCount> workloads{};
  std::deque<std::uint64_t> memoryWaiters;
  std::uint64_t nextWaiterId = 1;
  std::uint64_t queuedMemoryBytes = 0;
  std::uint64_t peakQueuedMemoryBytes = 0;
  std::uint64_t outstandingBytes = 0;
  std::uint64_t peakOutstandingBytes = 0;
  std::uint64_t activePermits = 0;
  std::uint64_t activeReaders = 0;
  std::uint64_t waitingReservations = 0;
  std::uint64_t waitingReaders = 0;
  std::uint64_t totalReservations = 0;
  std::uint64_t totalReleases = 0;
  std::uint64_t totalReaderAcquisitions = 0;
  std::uint64_t cancelledAcquisitions = 0;
  std::uint64_t closedAcquisitions = 0;
  std::uint64_t invalidRequests = 0;
  std::uint64_t oversizedRequests = 0;
  std::uint64_t wouldBlockRequests = 0;
};

ResourceGovernor::Permit::Permit(
  std::shared_ptr<State> state,
  WorkloadClass workload,
  QString volumeKey,
  std::uint64_t queuedMemoryBytes,
  std::uint64_t outstandingBytes,
  bool needsReader)
  : m_state(std::move(state))
  , m_volumeKey(std::move(volumeKey))
  , m_workload(workload)
  , m_queuedMemoryBytes(queuedMemoryBytes)
  , m_outstandingBytes(outstandingBytes)
  , m_needsReader(needsReader)
  , m_active(true)
{}

ResourceGovernor::Permit::Permit(Permit&& other) noexcept
  : m_state(std::move(other.m_state))
  , m_volumeKey(std::move(other.m_volumeKey))
  , m_workload(other.m_workload)
  , m_queuedMemoryBytes(std::exchange(other.m_queuedMemoryBytes, 0))
  , m_outstandingBytes(std::exchange(other.m_outstandingBytes, 0))
  , m_needsReader(std::exchange(other.m_needsReader, false))
  , m_started(std::exchange(other.m_started, false))
  , m_hasReader(std::exchange(other.m_hasReader, false))
  , m_active(std::exchange(other.m_active, false))
{}

ResourceGovernor::Permit& ResourceGovernor::Permit::operator=(Permit&& other) noexcept
{
  if (this == &other)
  {
    return *this;
  }

  release();
  m_state = std::move(other.m_state);
  m_volumeKey = std::move(other.m_volumeKey);
  m_workload = other.m_workload;
  m_queuedMemoryBytes = std::exchange(other.m_queuedMemoryBytes, 0);
  m_outstandingBytes = std::exchange(other.m_outstandingBytes, 0);
  m_needsReader = std::exchange(other.m_needsReader, false);
  m_started = std::exchange(other.m_started, false);
  m_hasReader = std::exchange(other.m_hasReader, false);
  m_active = std::exchange(other.m_active, false);
  return *this;
}

ResourceGovernor::Permit::~Permit() noexcept
{
  release();
}

bool ResourceGovernor::Permit::isValid() const noexcept
{
  return m_active && m_state != nullptr;
}

bool ResourceGovernor::Permit::isQueued() const noexcept
{
  return isValid() && !m_started;
}

bool ResourceGovernor::Permit::hasReader() const noexcept
{
  return isValid() && m_hasReader;
}

ResourceGovernor::WorkloadClass ResourceGovernor::Permit::workload() const noexcept
{
  return m_workload;
}

const QString& ResourceGovernor::Permit::volumeKey() const noexcept
{
  return m_volumeKey;
}

std::uint64_t ResourceGovernor::Permit::queuedMemoryBytes() const noexcept
{
  return m_queuedMemoryBytes;
}

std::uint64_t ResourceGovernor::Permit::outstandingBytes() const noexcept
{
  return m_outstandingBytes;
}

ResourceGovernor::AcquireOutcome ResourceGovernor::Permit::beginRead(std::stop_token stopToken)
{
  const std::shared_ptr<State> state = m_state;
  return state != nullptr ? state->beginRead(*this, std::move(stopToken), nullptr, false)
                          : AcquireOutcome::InvalidRequest;
}

ResourceGovernor::AcquireOutcome
  ResourceGovernor::Permit::beginRead(const std::atomic_bool* cancelToken)
{
  const std::shared_ptr<State> state = m_state;
  return state != nullptr ? state->beginRead(*this, {}, cancelToken, false)
                          : AcquireOutcome::InvalidRequest;
}

ResourceGovernor::AcquireOutcome ResourceGovernor::Permit::tryBeginRead()
{
  const std::shared_ptr<State> state = m_state;
  return state != nullptr ? state->beginRead(*this, {}, nullptr, true)
                          : AcquireOutcome::InvalidRequest;
}

ResourceGovernor::AcquireOutcome ResourceGovernor::Permit::beginWithoutReader()
{
  const std::shared_ptr<State> state = m_state;
  return state != nullptr ? state->beginWithoutReader(*this) : AcquireOutcome::InvalidRequest;
}

void ResourceGovernor::Permit::release() noexcept
{
  const std::shared_ptr<State> state = m_state;
  if (state != nullptr)
  {
    state->release(*this);
  }
}

ResourceGovernor::ResourceGovernor() : ResourceGovernor(Limits{})
{}

ResourceGovernor::ResourceGovernor(Limits limits)
  : m_state(std::make_shared<State>(sanitizeLimits(limits)))
{}

ResourceGovernor::~ResourceGovernor()
{
  close();
}

ResourceGovernor::AcquireResult
  ResourceGovernor::reserveWork(const WorkRequest& request, std::stop_token stopToken)
{
  return reserveWorkImpl(request, std::move(stopToken), nullptr, false);
}

ResourceGovernor::AcquireResult
  ResourceGovernor::reserveWork(const WorkRequest& request, const std::atomic_bool* cancelToken)
{
  return reserveWorkImpl(request, {}, cancelToken, false);
}

ResourceGovernor::AcquireResult ResourceGovernor::tryReserveWork(const WorkRequest& request)
{
  return reserveWorkImpl(request, {}, nullptr, true);
}

ResourceGovernor::AcquireResult ResourceGovernor::reserveWorkImpl(
  const WorkRequest& request,
  std::stop_token stopToken,
  const std::atomic_bool* cancelToken,
  bool tryOnly)
{
  const std::shared_ptr<State> state = m_state;
  if (state == nullptr)
  {
    AcquireResult result;
    result.outcome = AcquireOutcome::Closed;
    return result;
  }

  State::PreparedWork work;
  work.request = request;
  work.usesVolume = request.needsReader || request.volumeOutstandingBytes > 0;
  if (!request.volumeKey.trimmed().isEmpty())
  {
    work.volume.key = canonicalVolumeKey(request.volumeKey);
  }
  else if (work.usesVolume)
  {
    work.volume = defaultVolumeInfoForPath(request.path);
  }
  return state->reserve(work, std::move(stopToken), cancelToken, tryOnly);
}

void ResourceGovernor::setLimits(Limits limits)
{
  const std::shared_ptr<State> state = m_state;
  if (state == nullptr)
  {
    return;
  }

  {
    std::lock_guard lock(state->mutex);
    state->limits = sanitizeLimits(limits);
    for (auto iterator = state->volumes.begin(); iterator != state->volumes.end(); ++iterator)
    {
      if (!iterator->readerLimitOverride.has_value())
      {
        iterator->readerLimit = defaultReaderLimit(iterator->volumeClass, state->limits);
      }
    }
  }
  state->condition.notify_all();
}

ResourceGovernor::Limits ResourceGovernor::limits() const
{
  const std::shared_ptr<State> state = m_state;
  if (state == nullptr)
  {
    return {};
  }
  std::lock_guard lock(state->mutex);
  return state->limits;
}

bool ResourceGovernor::registerVolume(const VolumeInfo& volume)
{
  VolumeInfo normalized = volume;
  normalized.key = canonicalVolumeKey(normalized.key);
  if (normalized.key.isEmpty())
  {
    return false;
  }
  normalized.rootPath = QDir::fromNativeSeparators(normalized.rootPath.trimmed());

  const std::shared_ptr<State> state = m_state;
  if (state == nullptr)
  {
    return false;
  }
  {
    std::lock_guard lock(state->mutex);
    State::VolumeState& stored = state->ensureVolumeLocked(normalized);
    stored.rootPath = normalized.rootPath;
    stored.volumeClass = normalized.volumeClass;
    stored.profileConfigured = true;
    if (!stored.readerLimitOverride.has_value())
    {
      stored.readerLimit = defaultReaderLimit(normalized.volumeClass, state->limits);
    }
  }
  state->condition.notify_all();
  return true;
}

bool ResourceGovernor::setVolumeReaderLimit(
  const QString& normalizedVolumeKey, std::uint32_t readerLimit)
{
  const QString key = canonicalVolumeKey(normalizedVolumeKey);
  if (key.isEmpty() || readerLimit == 0)
  {
    return false;
  }

  const std::shared_ptr<State> state = m_state;
  if (state == nullptr)
  {
    return false;
  }
  {
    std::lock_guard lock(state->mutex);
    VolumeInfo info;
    info.key = key;
    State::VolumeState& volume = state->ensureVolumeLocked(info);
    volume.readerLimitOverride = readerLimit;
    volume.readerLimit = readerLimit;
  }
  state->condition.notify_all();
  return true;
}

bool ResourceGovernor::setReaderLimitForPath(const QString& path, std::uint32_t readerLimit)
{
  if (readerLimit == 0)
  {
    return false;
  }
  const VolumeInfo info = defaultVolumeInfoForPath(path);
  if (!info.isValid() || !registerVolume(info))
  {
    return false;
  }
  return setVolumeReaderLimit(info.key, readerLimit);
}

bool ResourceGovernor::clearVolumeReaderLimit(const QString& normalizedVolumeKey)
{
  const QString key = canonicalVolumeKey(normalizedVolumeKey);
  const std::shared_ptr<State> state = m_state;
  if (state == nullptr || key.isEmpty())
  {
    return false;
  }

  bool changed = false;
  {
    std::lock_guard lock(state->mutex);
    auto iterator = state->volumes.find(key);
    if (iterator != state->volumes.end() && iterator->readerLimitOverride.has_value())
    {
      iterator->readerLimitOverride.reset();
      iterator->readerLimit = defaultReaderLimit(iterator->volumeClass, state->limits);
      changed = true;
    }
  }
  if (changed)
  {
    state->condition.notify_all();
  }
  return changed;
}

std::uint32_t ResourceGovernor::readerLimitForPath(const QString& path) const
{
  const VolumeInfo info = defaultVolumeInfoForPath(path);
  const std::shared_ptr<State> state = m_state;
  if (state == nullptr)
  {
    return defaultReaderLimit(info.volumeClass, Limits{});
  }

  std::lock_guard lock(state->mutex);
  const auto iterator = state->volumes.constFind(info.key);
  return iterator != state->volumes.cend() ? iterator->readerLimit
                                           : defaultReaderLimit(info.volumeClass, state->limits);
}

ResourceGovernor::ReadSampleResult ResourceGovernor::recordReadSample(
  const QString& normalizedVolumeKey, const NativeReadSample& sample) noexcept
{
  const QString key = canonicalVolumeKey(normalizedVolumeKey);
  const std::shared_ptr<State> state = m_state;
  if (
    state == nullptr || key.isEmpty() || sample.bytesRead == 0
    || sample.completedAt <= sample.startedAt)
  {
    return {};
  }
  ReadSampleResult result;
  {
    std::lock_guard lock(state->mutex);
    result = state->recordReadSampleLocked(key, sample);
  }
  state->condition.notify_all();
  return result;
}

void ResourceGovernor::recordReadFailure(const QString& normalizedVolumeKey) noexcept
{
  const QString key = canonicalVolumeKey(normalizedVolumeKey);
  const std::shared_ptr<State> state = m_state;
  if (state == nullptr || key.isEmpty())
  {
    return;
  }
  {
    std::lock_guard lock(state->mutex);
    state->recordReadFailureLocked(key);
  }
  state->condition.notify_all();
}

ResourceGovernor::TelemetrySnapshot ResourceGovernor::telemetrySnapshot() const
{
  TelemetrySnapshot snapshot;
  const std::shared_ptr<State> state = m_state;
  if (state == nullptr)
  {
    snapshot.closed = true;
    return snapshot;
  }

  std::lock_guard lock(state->mutex);
  snapshot.limits = state->limits;
  snapshot.closed = state->closed;
  snapshot.queuedMemoryBytes = state->queuedMemoryBytes;
  snapshot.peakQueuedMemoryBytes = state->peakQueuedMemoryBytes;
  snapshot.outstandingBytes = state->outstandingBytes;
  snapshot.peakOutstandingBytes = state->peakOutstandingBytes;
  snapshot.activePermits = state->activePermits;
  snapshot.activeReaders = state->activeReaders;
  snapshot.waitingReservations = state->waitingReservations;
  snapshot.waitingReaders = state->waitingReaders;
  snapshot.totalReservations = state->totalReservations;
  snapshot.totalReleases = state->totalReleases;
  snapshot.totalReaderAcquisitions = state->totalReaderAcquisitions;
  snapshot.cancelledAcquisitions = state->cancelledAcquisitions;
  snapshot.closedAcquisitions = state->closedAcquisitions;
  snapshot.invalidRequests = state->invalidRequests;
  snapshot.oversizedRequests = state->oversizedRequests;
  snapshot.wouldBlockRequests = state->wouldBlockRequests;

  for (std::size_t index = 0; index < WorkloadClassCount; ++index)
  {
    const State::WorkloadCounters& counters = state->workloads.at(index);
    WorkloadTelemetry& telemetry = snapshot.workloads.at(index);
    telemetry.workload = static_cast<WorkloadClass>(index);
    telemetry.activePermits = counters.activePermits;
    telemetry.activeReaders = counters.activeReaders;
    telemetry.waitingReservations = counters.waitingReservations;
    telemetry.waitingReaders = counters.waitingReaders;
    telemetry.queuedMemoryBytes = counters.queuedMemoryBytes;
    telemetry.outstandingBytes = counters.outstandingBytes;
    telemetry.totalReservations = counters.totalReservations;
    telemetry.totalReaderAcquisitions = counters.totalReaderAcquisitions;
    telemetry.cancelledAcquisitions = counters.cancelledAcquisitions;
  }

  snapshot.volumes.reserve(state->volumes.size());
  for (auto iterator = state->volumes.cbegin(); iterator != state->volumes.cend(); ++iterator)
  {
    VolumeTelemetry telemetry;
    telemetry.key = iterator.key();
    telemetry.rootPath = iterator->rootPath;
    telemetry.volumeClass = iterator->volumeClass;
    telemetry.readerLimit = iterator->readerLimit;
    telemetry.activeReaders = iterator->activeReaders;
    telemetry.waitingReservations = iterator->waitingReservations;
    telemetry.waitingReaders = iterator->waitingReaders;
    telemetry.outstandingBytes = iterator->outstandingBytes;
    telemetry.peakOutstandingBytes = iterator->peakOutstandingBytes;
    telemetry.totalReservations = iterator->totalReservations;
    telemetry.totalReaderAcquisitions = iterator->totalReaderAcquisitions;
    telemetry.cancelledAcquisitions = iterator->cancelledAcquisitions;
    telemetry.readSampleCount = iterator->readSampleCount;
    telemetry.sampledReadBytes = iterator->sampledReadBytes;
    telemetry.sampledReadNanoseconds = iterator->sampledReadNanoseconds;
    telemetry.recentReadBytesPerSecond = iterator->recentReadBytesPerSecond;
    telemetry.p95NanosecondsPerMiB = iterator->p95NanosecondsPerMiB;
    telemetry.ioFailures = iterator->ioFailures;
    telemetry.hasReaderLimitOverride = iterator->readerLimitOverride.has_value();
    snapshot.volumes.push_back(std::move(telemetry));
  }
  std::sort(
    snapshot.volumes.begin(),
    snapshot.volumes.end(),
    [](const VolumeTelemetry& left, const VolumeTelemetry& right) {
      return left.key.compare(right.key, Qt::CaseSensitive) < 0;
    });
  return snapshot;
}

void ResourceGovernor::close() noexcept
{
  const std::shared_ptr<State> state = m_state;
  if (state == nullptr)
  {
    return;
  }
  {
    std::lock_guard lock(state->mutex);
    state->closed = true;
  }
  state->condition.notify_all();
}

bool ResourceGovernor::isClosed() const noexcept
{
  const std::shared_ptr<State> state = m_state;
  if (state == nullptr)
  {
    return true;
  }
  std::lock_guard lock(state->mutex);
  return state->closed;
}

void ResourceGovernor::notifyWaiters() noexcept
{
  const std::shared_ptr<State> state = m_state;
  if (state != nullptr)
  {
    state->condition.notify_all();
  }
}

ResourceGovernor::VolumeInfo ResourceGovernor::defaultVolumeInfoForPath(const QString& path)
{
  VolumeInfo info;
  if (path.trimmed().isEmpty())
  {
    return info;
  }

#ifdef Q_OS_WIN
  const QString directUncKey = normalizedUncKey(path);
  if (!directUncKey.isEmpty())
  {
    info.key = directUncKey;
    info.rootPath = QDir::fromNativeSeparators(uncRootPath(path));
    info.volumeClass = VolumeClass::Network;
    return info;
  }
  const WindowsVolumePath volumePath = windowsVolumePath(path);
  const QStorageInfo storage(path);
  const QString device = storage.isValid() ? QString::fromUtf8(storage.device()) : QString{};

  info.rootPath = QDir::fromNativeSeparators(volumePath.rootPath);
  const QString deviceKey = normalizedDeviceKey(device);
  if (!deviceKey.isEmpty())
  {
    info.key = deviceKey;
  }
  if (info.key.isEmpty())
  {
    info.key = normalizedDeviceKey(volumeGuidForRoot(volumePath.rootPath));
  }
  if (info.key.isEmpty() && hasDrivePrefix(volumePath.rootPath))
  {
    info.key = QStringLiteral("win:drive:") + volumePath.rootPath.left(2).toCaseFolded();
  }
  if (info.key.isEmpty() && !volumePath.rootPath.isEmpty())
  {
    QString root = QDir::fromNativeSeparators(volumePath.rootPath);
    while (root.size() > 1 && root.endsWith(u'/'))
    {
      root.chop(1);
    }
    info.key = QStringLiteral("win:root:") + root.toCaseFolded();
  }
  info.key = canonicalVolumeKey(info.key);
  info.volumeClass = classifyWindowsVolume(volumePath, device);
#else
  const QString absolutePath = QFileInfo(path).absoluteFilePath();
  const QStorageInfo storage(absolutePath);
  info.rootPath = storage.isValid() && !storage.rootPath().isEmpty()
                    ? QDir::cleanPath(storage.rootPath())
                    : QDir::rootPath();
  if (storage.isValid() && !storage.device().isEmpty())
  {
    info.key = QStringLiteral("qt:device:") + QString::fromLatin1(storage.device().toHex());
  }
  else
  {
    info.key = QStringLiteral("qt:root:") + info.rootPath;
  }
  info.volumeClass =
    path.startsWith(QStringLiteral("//")) ? VolumeClass::Network : VolumeClass::Unknown;
#endif
  return info;
}

QString ResourceGovernor::normalizedVolumeKey(const QString& path)
{
  return defaultVolumeInfoForPath(path).key;
}

std::uint32_t
  ResourceGovernor::defaultReaderLimit(VolumeClass volumeClass, const Limits& limits) noexcept
{
  switch (volumeClass)
  {
    case VolumeClass::Nvme:
      return limits.nvmeReaders;
    case VolumeClass::FixedSsd:
      return limits.fixedSsdReaders;
    case VolumeClass::UsbSsd:
      return limits.usbSsdReaders;
    case VolumeClass::Rotational:
      return limits.rotationalReaders;
    case VolumeClass::Network:
      return limits.networkReaders;
    case VolumeClass::Unknown:
      return limits.unknownReaders;
  }
  return limits.unknownReaders;
}

}  // namespace dedup
