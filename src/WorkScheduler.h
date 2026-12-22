#pragma once

#include "ResourceGovernor.h"
#include "ScopeAuthorization.h"

#include <QtCore/QHash>
#include <QtCore/QString>
#include <QtCore/QVector>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <thread>

namespace dedup {

// Immutable scheduling topology for one scan, without paths. Production plans come only from the
// held handles of authorized Included scopes. With already resolved scopes, tests can check
// coalescing without probing the host's other drives.
class ScanVolumePlan final
{
public:
  // Trace of every native topology call made while resolving an authorized scope, without paths.
  // The resolver only looks at a held Included-scope handle, the active volume GUID derived from
  // it, and the disk extents that volume returns. It never enumerates drives, guesses physical
  // disks or follows reparse targets. Extent-device handles are opened with zero access and used
  // only for storage-property queries, never to read content.
  enum class TopologyAccessKind : std::uint8_t
  {
    AuthorizedScopeHandle,
    HandleFinalDosName,
    HandleFinalNtName,
    HandleRemoteProtocol,
    HandleFinalVolumeGuidName,
    ActiveVolumeDiskExtents,
    ActiveVolumeClassification,
  };

  struct TopologyAccess final
  {
    TopologyAccessKind kind = TopologyAccessKind::AuthorizedScopeHandle;
    qsizetype scopeIndex = -1;
    // Opaque per-plan number. A nonzero value ties the volume GUID lookup to its extent and
    // classification calls without showing the GUID or a locator to diagnostics or tests.
    quint64 activeVolumeToken = 0;
  };

  using TopologyAccessObserver = std::function<void(const TopologyAccess&)>;

  // For tests of topology cancellation and the handle budget, without paths. Production leaves
  // probeOverrideForTesting empty, and the native volume IOCTLs and the scope-metadata worker then
  // share the same stop token and plan-wide deadline.
  struct TopologyProbeRequest final
  {
    TopologyAccessKind kind = TopologyAccessKind::ActiveVolumeDiskExtents;
    qsizetype scopeIndex = -1;
    quint64 activeVolumeToken = 0;
    // For tests: when set, the classification request stands for the PhysicalDriveN fallback found
    // through disk extents. Production gets this number only from the authorized volume's
    // disk-extents query, never from a free-form locator.
    std::optional<quint32> physicalDiskNumber;
    std::stop_token stopToken;
    std::chrono::steady_clock::time_point deadline;
  };

  struct TopologyProbeResult final
  {
    QVector<quint32> physicalDiskNumbers;
    ResourceGovernor::VolumeClass volumeClass = ResourceGovernor::VolumeClass::Unknown;
    bool completed = false;
  };

  using TopologyProbeOverride = std::function<TopologyProbeResult(const TopologyProbeRequest&)>;
  using SynchronousTopologyHook = std::function<void(const TopologyProbeRequest&)>;

  struct TopologyProbeOptions final
  {
    std::stop_token stopToken;
    // Shared by all active-volume queries in one plan. When it runs out, the remaining scopes use
    // the conservative fallback, so cancelling a scan doesn't wait for one timeout per volume.
    std::chrono::milliseconds totalTimeout{250};
    TopologyProbeOverride probeOverrideForTesting;
    // Runs on the metadata worker right before any synchronous final-name, remote-protocol or
    // active-volume open. Tests may block here until request.stopToken is set. Production leaves it
    // empty.
    SynchronousTopologyHook beforeSynchronousTopologyForTesting;
    bool simulatePendingIoTimeoutForTesting = false;
    // Makes the scope-metadata worker launch fail after it has taken over the duplicated handles.
    // The failed task has to go to the single quarantine slot, and no CloseHandle or join may run
    // on the scan caller. Production leaves this false.
    bool simulateWorkerStartFailureForTesting = false;
  };

  struct TopologyProbeQuarantineTelemetry final
  {
    std::uint32_t inFlightOperations = 0;
    std::uint32_t quarantinedOperations = 0;
    qsizetype retainedEventHandles = 0;
    std::uint32_t quarantinedSynchronousWorkers = 0;
    qsizetype retainedScopeHandles = 0;
  };

  struct ResolvedScope final
  {
    qsizetype scopeIndex = -1;
    QString deviceKey;
    QString rootPath;
    ResourceGovernor::VolumeClass volumeClass = ResourceGovernor::VolumeClass::Unknown;
    bool network = false;
    // Production sets these only after querying the disk extents of the handle's active volume
    // GUID. They are a performance hint: a failed local query falls into the one conservative local
    // bucket, and overlapping extent sets count as one device.
    QVector<quint32> physicalDiskNumbers;
    bool physicalIdentityAttempted = false;
    bool physicalIdentityResolved = false;
  };

  struct Device final
  {
    qsizetype slot = -1;
    ResourceGovernor::VolumeInfo volume;
    QVector<qsizetype> scopeIndexes;
  };

  [[nodiscard]] static ScanVolumePlan
    fromAuthorization(const ScopeAuthorizationSnapshot& authorization);
  [[nodiscard]] static ScanVolumePlan fromAuthorization(
    const ScopeAuthorizationSnapshot& authorization,
    const TopologyAccessObserver& topologyAccessObserver);
  [[nodiscard]] static ScanVolumePlan fromAuthorization(
    const ScopeAuthorizationSnapshot& authorization,
    const TopologyAccessObserver& topologyAccessObserver,
    const TopologyProbeOptions& topologyProbeOptions);
  [[nodiscard]] static ScanVolumePlan fromResolvedScopes(const QVector<ResolvedScope>& scopes);
  [[nodiscard]] static TopologyProbeQuarantineTelemetry
    topologyProbeQuarantineTelemetryForTesting() noexcept;
  [[nodiscard]] static bool releaseSyntheticTopologyProbeQuarantineForTesting() noexcept;
  [[nodiscard]] static bool releaseFailedTopologyWorkerQuarantineForTesting() noexcept;
  // Normalizes only the UNC forms that handle-based final-name queries return. Empty means the name
  // cannot identify a share.
  [[nodiscard]] static QString networkDeviceKeyForFinalName(const QString& finalName);

  [[nodiscard]] const QVector<Device>& devices() const noexcept
  {
    return m_devices;
  }
  [[nodiscard]] QString deviceKeyForScope(qsizetype scopeIndex) const;
  [[nodiscard]] qsizetype deviceSlotForScope(qsizetype scopeIndex) const noexcept;
  [[nodiscard]] bool empty() const noexcept
  {
    return m_devices.empty();
  }

private:
  QVector<Device> m_devices;
  QHash<qsizetype, qsizetype> m_scopeToDevice;
};

// Limited worker pool with per-device and per-scope queues. A worker gets memory and reader
// admission through a nonblocking governor permit before it takes a task.
class WorkScheduler final
{
  struct State;

public:
  // Nonzero values name a unit of work that can be cancelled on its own, such as one rolling scan
  // slot. Zero is the default for callers that don't use groups.
  using TaskGroupId = std::uint64_t;

  // Why a device with queued metadata work could not dispatch its next candidate. For diagnostics
  // only: it never probes or reserves anything and does not affect admission.
  enum class MetadataDispatchBlocker : std::uint8_t
  {
    None,
    MetadataValidationLimit,
    GlobalAdmissionBudget,
    DeviceAdmissionBudget,
    ReaderPermit,
    VolumeAdmission,
    // The queue head could not move and no more specific reason was known. Only a diagnostic
    // fallback. There is no second FIFO.
    FifoHeadTask,
  };

  static constexpr std::uint64_t GlobalQueuedDescriptorBytes =
    ResourceGovernor::GlobalQueuedMemoryCapBytes;
  static constexpr std::uint64_t PerDeviceOutstandingBytes =
    ResourceGovernor::PerVolumeOutstandingBudgetBytes;
  // When the oldest runnable head of a ready device has waited this many successful dispatches, it
  // overrides the weighted order once. The WDRR deficit is still charged, so the device weights
  // apply again right after.
  static constexpr std::uint64_t MaximumDispatchAge = 64;

  struct Config final
  {
    struct MetadataValidationMetrics final
    {
      std::uint64_t throughputPerSecond = 0;
      std::uint64_t p95Nanoseconds = 0;
      // In production, the time from the oldest start to the newest completion in the 20-second
      // window. Tests may set it to try the pathological-volume policy without waiting. Zero means
      // one complete synthetic window.
      std::uint64_t windowNanoseconds = 0;
      // Replaces the measured occupancy in tests. Production never sets the metrics callback, so it
      // cannot override saturation.
      std::optional<bool> saturatedWindow;
      // For tests: 1000 means metadata admission was saturated for the whole synthetic window.
      // Takes precedence over saturatedWindow.
      std::optional<std::uint16_t> saturationPermille;
    };

    unsigned hardwareConcurrency = std::thread::hardware_concurrency();
    unsigned workerCount = 0;
    std::size_t descriptorLimit = 0;
    std::uint64_t queuedDescriptorBytesLimit = GlobalQueuedDescriptorBytes;
    ResourceGovernor::Limits governorLimits;
    // For lifecycle tests. Production leaves these empty. The counter covers the whole lifetime of
    // each worker, including constructor rollback.
    std::function<void(unsigned)> beforeWorkerLaunchForTesting;
    std::function<void()> beforeWorkerWaitForTesting;
    std::function<void()> afterRollbackStopRequestForTesting;
    std::function<void()> beforeDescriptorWaitForTesting;
    std::shared_ptr<std::atomic_int> liveWorkerCountForTesting;
    // For adaptive-policy tests. Runs with the scheduler mutex held, so it must not call back into
    // this scheduler.
    std::function<MetadataValidationMetrics(std::uint64_t)> metadataMetricsForTesting;
    // Monotonic clock for telemetry tests. Production leaves it empty and uses steady_clock. It is
    // read only at scheduler state changes and telemetry snapshots and never drives worker
    // scheduling.
    std::function<std::chrono::steady_clock::time_point()> nowForTesting;
  };

  struct TaskRequest final
  {
    qsizetype scopeIndex = -1;
    TaskGroupId taskGroupId = 0;
    ResourceGovernor::WorkloadClass workload = ResourceGovernor::WorkloadClass::HashRead;
    std::size_t descriptorCount = 1;
    std::uint64_t queuedDescriptorBytes = 0;
    std::uint64_t outstandingReadBufferBytes = 0;
    std::stop_token stopToken;
    // Metadata-only validation must not take a content-reader permit. The worker, descriptor,
    // memory, handle and per-device metadata limits still apply to it.
    bool needsContentReader = true;
  };

  struct DescriptorRequest final
  {
    qsizetype scopeIndex = -1;
    std::size_t descriptorCount = 1;
    std::uint64_t queuedDescriptorBytes = 0;
  };

  enum class DescriptorAcquireOutcome : std::uint8_t
  {
    Acquired,
    Closed,
    NotConfigured,
    UnknownScope,
    WouldBlock,
    InvalidRequest,
    Cancelled,
  };

  class DescriptorLease final
  {
  public:
    DescriptorLease() = default;
    DescriptorLease(DescriptorLease&& other) noexcept;
    DescriptorLease& operator=(DescriptorLease&& other) noexcept;
    ~DescriptorLease() noexcept;

    DescriptorLease(const DescriptorLease&) = delete;
    DescriptorLease& operator=(const DescriptorLease&) = delete;

    [[nodiscard]] bool isValid() const noexcept;
    [[nodiscard]] explicit operator bool() const noexcept
    {
      return isValid();
    }
    [[nodiscard]] std::size_t descriptorCount() const noexcept;
    [[nodiscard]] std::uint64_t queuedDescriptorBytes() const noexcept;
    // Splits ownership without changing any counter. The returned and the remaining lease stay
    // bound to the same device, and the scheduler's total reservation is the same.
    [[nodiscard]] DescriptorLease
      splitOff(std::size_t descriptorCount, std::uint64_t queuedDescriptorBytes) noexcept;
    void release() noexcept;

  private:
    friend class WorkScheduler;

    DescriptorLease(
      std::shared_ptr<State> state,
      std::size_t deviceIndex,
      std::size_t descriptorCount,
      std::uint64_t queuedDescriptorBytes) noexcept;

    std::shared_ptr<State> m_state;
    std::size_t m_deviceIndex = 0;
    std::size_t m_descriptorCount = 0;
    std::uint64_t m_queuedDescriptorBytes = 0;
  };

  struct DescriptorAcquireResult final
  {
    DescriptorAcquireOutcome outcome = DescriptorAcquireOutcome::InvalidRequest;
    DescriptorLease lease;

    [[nodiscard]] bool acquired() const noexcept
    {
      return outcome == DescriptorAcquireOutcome::Acquired && lease.isValid();
    }

    [[nodiscard]] explicit operator bool() const noexcept
    {
      return acquired();
    }
  };

  using Task = std::move_only_function<void(ResourceGovernor::Permit)>;
  enum class TaskDisposition : std::uint8_t
  {
    Complete,
    Yield,
  };
  using ResumableTask = std::move_only_function<TaskDisposition(ResourceGovernor::Permit)>;
  using CancelTask = std::move_only_function<void()>;

  enum class SubmitOutcome : std::uint8_t
  {
    Accepted,
    Closed,
    NotConfigured,
    UnknownScope,
    QueueFull,
    InvalidRequest,
    Cancelled,
  };

  struct DeviceTelemetry final
  {
    qsizetype slot = -1;
    ResourceGovernor::VolumeClass volumeClass = ResourceGovernor::VolumeClass::Unknown;
    std::uint32_t readerLimit = 1;
    std::uint32_t activeReaders = 0;
    std::uint32_t metadataValidationLimit = 1;
    // Best limit proven for this volume in the current scheduler configuration. A trial never
    // forgets it, so a noisy window cannot leave the device overloaded.
    std::uint32_t metadataValidationBestLimit = 1;
    std::uint32_t activeMetadataValidations = 0;
    std::uint64_t queuedMetadataValidations = 0;
    std::uint64_t completedMetadataValidations = 0;
    std::uint64_t metadataValidationRetryAfterCompletion = 0;
    std::uint64_t metadataValidationThroughputPerSecond = 0;
    std::uint64_t metadataValidationP95Nanoseconds = 0;
    std::uint32_t metadataValidationSaturationPermille = 0;
    // Total raw occupancy for the current scheduler configuration. Busy time counts validators that
    // own a task. Capacity time counts configured validator slots while metadata work is queued or
    // active. Admission saturation does not count as work.
    std::uint64_t metadataValidatorBusyNanoseconds = 0;
    std::uint64_t metadataValidatorCapacityNanoseconds = 0;
    std::uint64_t metadataWorkAvailableNanoseconds = 0;
    // Totals for intervals with at least one metadata-validation task queued. Separate from
    // metadataWorkAvailableNanoseconds, because active work alone is no sign of demand for a
    // utilization denominator.
    std::uint64_t metadataQueuedDemandNanoseconds = 0;
    std::uint64_t metadataQueuedDemandBusyNanoseconds = 0;
    std::uint64_t metadataQueuedDemandCapacityNanoseconds = 0;
    std::uint32_t metadataValidationWindowSamples = 0;
    // Latency samples kept for percentiles. The window sample count above is the full (saturating)
    // number of completions. This one shows that a very fast device cannot grow the sample set
    // without limit during a 20-second window.
    std::uint32_t metadataValidationStoredSamples = 0;
    std::uint32_t metadataValidationSaturatedWindows = 0;
    std::uint32_t metadataValidationRegressionWindows = 0;
    std::uint32_t metadataValidationTrialWindows = 0;
    bool metadataValidationTrialActive = false;
    bool metadataValidationPathological = false;
    // Reason for the last adaptation decision, one of a limited set of strings for diagnostics and
    // UI details. Never a path or a native error string.
    QString metadataValidationDecisionReason;
    MetadataDispatchBlocker metadataDispatchBlocker = MetadataDispatchBlocker::None;
    MetadataDispatchBlocker metadataLastDispatchBlocker = MetadataDispatchBlocker::None;
    // Block count and time are totals for the configured scheduler. Age covers the current interval
    // only. The blocker is the last admission failure seen for queued metadata work. A successful
    // metadata dispatch or an empty queue clears it, but an active count below the limit does not.
    std::uint64_t metadataDispatchBlockCount = 0;
    std::uint64_t metadataDispatchBlockedNanoseconds = 0;
    std::uint64_t metadataDispatchBlockerAgeNanoseconds = 0;
    std::uint64_t queuedTasks = 0;
    std::uint64_t activeTasks = 0;
    std::uint64_t admittedDescriptorCount = 0;
    std::uint64_t externalDescriptorCount = 0;
    std::uint64_t queuedDescriptorBytes = 0;
    std::uint64_t activeDescriptorBytes = 0;
    std::uint64_t externalDescriptorBytes = 0;
    std::uint64_t activeOutstandingReadBufferBytes = 0;
    std::uint64_t admittedMemoryBytes = 0;
    std::uint64_t scopeCount = 0;
    std::uint64_t sampledReadBytes = 0;
    std::uint64_t sampledReadNanoseconds = 0;
    std::uint64_t recentReadBytesPerSecond = 0;
    std::uint64_t p95NanosecondsPerMiB = 0;
    std::uint64_t ioFailures = 0;
  };

  // Small view for producers that only need to know whether one device can take another
  // metadata-validation task. Unlike telemetrySnapshot(), it reads one device under the scheduler
  // mutex, allocates nothing, and never copies the device vector or queries the governor.
  struct MetadataAdmissionSnapshot final
  {
    bool valid = false;
    std::uint64_t queuedMetadataValidations = 0;
    std::uint32_t metadataValidationLimit = 0;
    std::uint32_t activeMetadataValidations = 0;
    std::uint64_t completedMetadataValidations = 0;
    std::uint64_t metadataValidationThroughputPerSecond = 0;
    bool metadataValidationPathological = false;
    MetadataDispatchBlocker metadataDispatchBlocker = MetadataDispatchBlocker::None;
    MetadataDispatchBlocker metadataLastDispatchBlocker = MetadataDispatchBlocker::None;
    std::uint64_t metadataDispatchBlockCount = 0;
    std::uint64_t metadataDispatchBlockedNanoseconds = 0;
    std::uint64_t metadataDispatchBlockerAgeNanoseconds = 0;
  };

  struct MetadataUtilizationDeviceSnapshot final
  {
    qsizetype slot = -1;
    std::uint32_t metadataValidationLimit = 0;
    std::uint32_t activeMetadataValidations = 0;
    std::uint64_t queuedMetadataValidations = 0;
    std::uint64_t metadataValidatorBusyNanoseconds = 0;
    std::uint64_t metadataValidatorCapacityNanoseconds = 0;
    std::uint64_t metadataWorkAvailableNanoseconds = 0;
    // Totals for this device while metadata work is queued. Busy and capacity are in
    // validator-worker-nanoseconds. They don't claim that the queue could have passed other
    // resource gates.
    std::uint64_t metadataQueuedDemandNanoseconds = 0;
    std::uint64_t metadataQueuedDemandBusyNanoseconds = 0;
    std::uint64_t metadataQueuedDemandCapacityNanoseconds = 0;
    MetadataDispatchBlocker metadataDispatchBlocker = MetadataDispatchBlocker::None;
    MetadataDispatchBlocker metadataLastDispatchBlocker = MetadataDispatchBlocker::None;
    std::uint64_t metadataDispatchBlockCount = 0;
    std::uint64_t metadataDispatchBlockedNanoseconds = 0;
    std::uint64_t metadataDispatchBlockerAgeNanoseconds = 0;
  };

  // Raw occupancy for progress and diagnostics, with little allocation. Global capacity is capped
  // by the configured worker count. Consumers must still pair it with the saved and scheduler
  // backlog before showing a utilization percentage.
  struct MetadataUtilizationSnapshot final
  {
    unsigned workerCount = 0;
    std::uint64_t activeMetadataValidations = 0;
    std::uint64_t queuedMetadataValidations = 0;
    // Total bytes from accepted native-read samples in this scheduler configuration. Kept lock-free
    // so the hot read path doesn't take the scheduler mutex a second time just for progress.
    std::uint64_t sampledReadBytes = 0;
    std::uint64_t metadataValidatorBusyNanoseconds = 0;
    std::uint64_t metadataValidatorCapacityNanoseconds = 0;
    std::uint64_t metadataWorkAvailableNanoseconds = 0;
    bool configured = false;
    bool closed = false;
    QVector<MetadataUtilizationDeviceSnapshot> devices;
  };

  struct TelemetrySnapshot final
  {
    unsigned workerCount = 0;
    std::size_t descriptorLimit = 0;
    std::uint64_t queuedTasks = 0;
    std::uint64_t activeTasks = 0;
    std::uint64_t admittedDescriptorCount = 0;
    std::uint64_t externalDescriptorCount = 0;
    std::uint64_t queuedDescriptorBytes = 0;
    std::uint64_t activeDescriptorBytes = 0;
    std::uint64_t externalDescriptorBytes = 0;
    std::uint64_t activeOutstandingReadBufferBytes = 0;
    std::uint64_t admittedMemoryBytes = 0;
    std::uint64_t workerWakeups = 0;
    std::uint64_t rejectedTasks = 0;
    std::uint64_t completedTasks = 0;
    std::uint64_t failedTasks = 0;
    std::uint64_t activeMetadataValidations = 0;
    std::uint64_t queuedMetadataValidations = 0;
    std::uint64_t metadataValidatorBusyNanoseconds = 0;
    std::uint64_t metadataValidatorCapacityNanoseconds = 0;
    std::uint64_t metadataWorkAvailableNanoseconds = 0;
    bool configured = false;
    bool closed = false;
    QVector<DeviceTelemetry> devices;
  };

  WorkScheduler();
  explicit WorkScheduler(Config config);
  ~WorkScheduler();

  WorkScheduler(const WorkScheduler&) = delete;
  WorkScheduler& operator=(const WorkScheduler&) = delete;
  WorkScheduler(WorkScheduler&&) = delete;
  WorkScheduler& operator=(WorkScheduler&&) = delete;

  [[nodiscard]] static unsigned
    workerCountForHardwareConcurrency(unsigned logicalCpuCount) noexcept;
  [[nodiscard]] static std::size_t descriptorLimitForWorkers(unsigned workerCount) noexcept;

  // Accepted only while idle. Starts a new governor, which resets all passive speed telemetry for
  // the new scan.
  [[nodiscard]] bool configure(ScanVolumePlan plan);
  [[nodiscard]] DescriptorAcquireResult
    reserveDescriptors(const DescriptorRequest& request, const std::stop_token& stopToken = {});
  [[nodiscard]] DescriptorAcquireResult tryReserveDescriptors(const DescriptorRequest& request);
  [[nodiscard]] SubmitOutcome submit(TaskRequest request, Task task, CancelTask onCancelled = {});
  // Atomically turns one caller-owned external descriptor lease into a queued task reservation. On
  // failure the caller still owns a valid lease, so scratch memory is always accounted for.
  [[nodiscard]] SubmitOutcome submitReplacingDescriptors(
    TaskRequest request,
    DescriptorLease& replacedDescriptor,
    Task task,
    CancelTask onCancelled = {});
  // Atomically moves a yielded task from active to the tail of its scope queue, after its reader
  // permit is released. No second descriptor is created, so all task and byte limits still hold
  // while sibling scopes get their turn.
  [[nodiscard]] SubmitOutcome
    submitResumable(TaskRequest request, ResumableTask task, CancelTask onCancelled = {});
  void cancelPending() noexcept;
  // Cancels the group's queued work and, on Windows, interrupts synchronous native I/O running for
  // it. Other groups stay queued and runnable.
  void cancelPending(TaskGroupId taskGroupId) noexcept;
  [[nodiscard]] bool waitForIdle(std::chrono::milliseconds timeout) const;
  [[nodiscard]] bool waitForIdle(
    TaskGroupId taskGroupId, std::chrono::milliseconds timeout) const;
  // For callers whose tasks capture stack references. No timeout on purpose: returning early would
  // be a use-after-free.
  void waitForIdle() const noexcept;
  void waitForIdle(TaskGroupId taskGroupId) const noexcept;

  void recordReadSample(
    const QString& deviceKey, const ResourceGovernor::NativeReadSample& sample) noexcept;
  void recordReadFailure(const QString& deviceKey) noexcept;
  [[nodiscard]] TelemetrySnapshot telemetrySnapshot() const;
  [[nodiscard]] MetadataUtilizationSnapshot metadataUtilizationSnapshot() const;
  // O(1) metadata admission and telemetry for one device. The snapshot is marked invalid when the
  // scheduler is not configured or closed, or the slot is invalid, so callers can stop producing
  // without a full telemetry snapshot.
  [[nodiscard]] MetadataAdmissionSnapshot metadataAdmissionSnapshot(qsizetype deviceSlot) const;
  [[nodiscard]] std::shared_ptr<ResourceGovernor> resourceGovernor() const;

  // Joins all workers. Safe to call more than once. Queued work is dropped, running tasks finish
  // cooperatively, and every worker is joined before an external caller returns. A worker cannot
  // join itself, so a call from one hands the join to a single closer thread.
  void close() noexcept;
  [[nodiscard]] bool isClosed() const noexcept;

private:
  [[nodiscard]] DescriptorAcquireResult reserveDescriptorsImpl(
    const DescriptorRequest& request, const std::stop_token& stopToken, bool tryOnly);
  [[nodiscard]] SubmitOutcome submitResumableImpl(
    TaskRequest request,
    ResumableTask task,
    CancelTask onCancelled,
    DescriptorLease* replacedDescriptor);

  std::shared_ptr<State> m_state;
};

}  // namespace dedup
