#pragma once

#include <QtCore/QString>
#include <QtCore/QVector>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stop_token>

namespace dedup {

class ResourceGovernor final
{
  struct State;

public:
  static constexpr std::uint64_t GlobalQueuedMemoryCapBytes = 512ULL * 1024ULL * 1024ULL;
  static constexpr std::uint64_t PerVolumeOutstandingBudgetBytes = 256ULL * 1024ULL * 1024ULL;

  enum class WorkloadClass : std::uint8_t
  {
    ScopeEnumeration,
    HashRead,
    ImageMetadataRead,
    ThumbnailRead,
    StrictVerificationRead,
    MaintenanceRead,
    Count,
  };

  static constexpr std::size_t WorkloadClassCount = static_cast<std::size_t>(WorkloadClass::Count);

  enum class VolumeClass : std::uint8_t
  {
    Nvme,
    FixedSsd,
    UsbSsd,
    Rotational,
    Network,
    Unknown,
  };

  enum class AcquireOutcome : std::uint8_t
  {
    Acquired,
    Cancelled,
    Closed,
    WouldBlock,
    InvalidRequest,
    RequestTooLarge,
  };

  struct Limits
  {
    std::uint64_t globalQueuedMemoryBytes = GlobalQueuedMemoryCapBytes;
    std::uint64_t perVolumeOutstandingBytes = PerVolumeOutstandingBudgetBytes;
    std::uint32_t nvmeReaders = 4;
    std::uint32_t fixedSsdReaders = 2;
    std::uint32_t usbSsdReaders = 2;
    std::uint32_t rotationalReaders = 1;
    std::uint32_t networkReaders = 1;
    std::uint32_t unknownReaders = 1;
  };

  struct VolumeInfo
  {
    QString key;
    QString rootPath;
    VolumeClass volumeClass = VolumeClass::Unknown;

    [[nodiscard]] bool isValid() const noexcept
    {
      return !key.isEmpty();
    }
  };

  struct WorkRequest
  {
    WorkloadClass workload = WorkloadClass::HashRead;
    QString path;
    QString volumeKey;
    std::uint64_t queuedMemoryBytes = 0;
    std::uint64_t volumeOutstandingBytes = 0;
    bool needsReader = true;
  };

  struct WorkloadTelemetry
  {
    WorkloadClass workload = WorkloadClass::ScopeEnumeration;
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

  struct VolumeTelemetry
  {
    QString key;
    QString rootPath;
    VolumeClass volumeClass = VolumeClass::Unknown;
    std::uint32_t readerLimit = 1;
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
    std::uint64_t recentReadBytesPerSecond = 0;
    std::uint64_t p95NanosecondsPerMiB = 0;
    std::uint64_t ioFailures = 0;
    bool hasReaderLimitOverride = false;
  };

  struct NativeReadSample final
  {
    std::uint64_t bytesRead = 0;
    std::chrono::steady_clock::time_point startedAt;
    std::chrono::steady_clock::time_point completedAt;
  };

  struct ReadSampleResult final
  {
    bool accepted = false;
    std::uint32_t readerLimit = 1;
    std::uint32_t activeReaders = 0;
    std::uint64_t readSampleCount = 0;
    std::uint64_t sampledReadBytes = 0;
    std::uint64_t recentReadBytesPerSecond = 0;
    std::uint64_t p95NanosecondsPerMiB = 0;
  };

  struct TelemetrySnapshot
  {
    Limits limits;
    bool closed = false;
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
    std::array<WorkloadTelemetry, WorkloadClassCount> workloads{};
    QVector<VolumeTelemetry> volumes;
  };

  class Permit final
  {
  public:
    Permit() = default;
    Permit(Permit&& other) noexcept;
    Permit& operator=(Permit&& other) noexcept;
    ~Permit() noexcept;

    Permit(const Permit&) = delete;
    Permit& operator=(const Permit&) = delete;

    [[nodiscard]] bool isValid() const noexcept;
    [[nodiscard]] explicit operator bool() const noexcept
    {
      return isValid();
    }
    [[nodiscard]] bool isQueued() const noexcept;
    [[nodiscard]] bool hasReader() const noexcept;
    [[nodiscard]] WorkloadClass workload() const noexcept;
    [[nodiscard]] const QString& volumeKey() const noexcept;
    [[nodiscard]] std::uint64_t queuedMemoryBytes() const noexcept;
    [[nodiscard]] std::uint64_t outstandingBytes() const noexcept;

    [[nodiscard]] AcquireOutcome beginRead(std::stop_token stopToken = {});
    [[nodiscard]] AcquireOutcome beginRead(const std::atomic_bool* cancelToken);
    [[nodiscard]] AcquireOutcome tryBeginRead();
    [[nodiscard]] AcquireOutcome beginWithoutReader();
    void release() noexcept;

  private:
    friend class ResourceGovernor;
    friend struct State;

    Permit(
      std::shared_ptr<State> state,
      WorkloadClass workload,
      QString volumeKey,
      std::uint64_t queuedMemoryBytes,
      std::uint64_t outstandingBytes,
      bool needsReader);

    std::shared_ptr<State> m_state;
    QString m_volumeKey;
    WorkloadClass m_workload = WorkloadClass::HashRead;
    std::uint64_t m_queuedMemoryBytes = 0;
    std::uint64_t m_outstandingBytes = 0;
    bool m_needsReader = false;
    bool m_started = false;
    bool m_hasReader = false;
    bool m_active = false;
  };

  struct AcquireResult
  {
    AcquireOutcome outcome = AcquireOutcome::InvalidRequest;
    Permit permit;

    [[nodiscard]] bool acquired() const noexcept
    {
      return outcome == AcquireOutcome::Acquired && permit.isValid();
    }

    [[nodiscard]] explicit operator bool() const noexcept
    {
      return acquired();
    }
  };

  ResourceGovernor();
  explicit ResourceGovernor(Limits limits);
  ~ResourceGovernor();

  ResourceGovernor(const ResourceGovernor&) = delete;
  ResourceGovernor& operator=(const ResourceGovernor&) = delete;
  ResourceGovernor(ResourceGovernor&&) = delete;
  ResourceGovernor& operator=(ResourceGovernor&&) = delete;

  [[nodiscard]] AcquireResult
    reserveWork(const WorkRequest& request, std::stop_token stopToken = {});
  [[nodiscard]] AcquireResult
    reserveWork(const WorkRequest& request, const std::atomic_bool* cancelToken);
  [[nodiscard]] AcquireResult tryReserveWork(const WorkRequest& request);

  void setLimits(Limits limits);
  [[nodiscard]] Limits limits() const;

  [[nodiscard]] bool registerVolume(const VolumeInfo& volume);
  [[nodiscard]] bool
    setVolumeReaderLimit(const QString& normalizedVolumeKey, std::uint32_t readerLimit);
  [[nodiscard]] bool setReaderLimitForPath(const QString& path, std::uint32_t readerLimit);
  [[nodiscard]] bool clearVolumeReaderLimit(const QString& normalizedVolumeKey);
  [[nodiscard]] std::uint32_t readerLimitForPath(const QString& path) const;
  [[nodiscard]] ReadSampleResult
    recordReadSample(const QString& normalizedVolumeKey, const NativeReadSample& sample) noexcept;
  void recordReadFailure(const QString& normalizedVolumeKey) noexcept;

  [[nodiscard]] TelemetrySnapshot telemetrySnapshot() const;

  void close() noexcept;
  [[nodiscard]] bool isClosed() const noexcept;
  void notifyWaiters() noexcept;

  [[nodiscard]] static VolumeInfo defaultVolumeInfoForPath(const QString& path);
  [[nodiscard]] static QString normalizedVolumeKey(const QString& path);
  [[nodiscard]] static std::uint32_t
    defaultReaderLimit(VolumeClass volumeClass, const Limits& limits) noexcept;

private:
  [[nodiscard]] AcquireResult reserveWorkImpl(
    const WorkRequest& request,
    std::stop_token stopToken,
    const std::atomic_bool* cancelToken,
    bool tryOnly);

  std::shared_ptr<State> m_state;
};

}  // namespace dedup
