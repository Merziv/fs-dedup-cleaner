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

// Immutable, path-redacted scheduling topology for one scan. Production plans
// are derived only from retained authorized Included-scope handles. The
// resolved-scope seam keeps coalescing tests deterministic without probing the
// host's unrelated drives.
class ScanVolumePlan final
{
public:
  // Closed, path-redacted trace of every native topology capability used while
  // resolving an authorized scope. The resolver deliberately has no system-
  // drive enumeration, unbound physical-device access, or reparse-target discovery:
  // it can inspect only a retained Included-scope handle, the active volume
  // GUID derived from that handle, and any physical disk extent explicitly
  // returned by that volume. Extent-device handles have zero requested access
  // and are used only for storage-property queries, never raw content I/O.
  // It never enumerates or guesses physical disks.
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
    // Per-plan opaque ordinal. A nonzero value binds the handle-derived volume
    // GUID observation to its extent/classification operations without
    // exposing the GUID or any locator to diagnostics or tests.
    quint64 activeVolumeToken = 0;
  };

  using TopologyAccessObserver = std::function<void(const TopologyAccess&)>;

  // A closed, path-redacted seam for deterministic topology cancellation and
  // handle-budget tests. Production callers leave probeOverrideForTesting
  // empty; native active-volume IOCTLs and the cancellable scope-metadata
  // worker then use the same stop token and plan-wide deadline.
  struct TopologyProbeRequest final
  {
    TopologyAccessKind kind = TopologyAccessKind::ActiveVolumeDiskExtents;
    qsizetype scopeIndex = -1;
    quint64 activeVolumeToken = 0;
    // Testing-only discriminator for a classification request. When set, the
    // request represents the extent-resolved PhysicalDriveN fallback. Native
    // production code obtains this value only from the authorized volume's
    // disk-extents query; it is never a free-form locator.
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
    // The budget is shared by every active-volume query in one plan. Once it
    // expires, remaining scopes fall back conservatively instead of extending
    // scan cancellation with one timeout per volume.
    std::chrono::milliseconds totalTimeout{250};
    TopologyProbeOverride probeOverrideForTesting;
    // Runs on the isolated metadata worker immediately before any synchronous
    // final-name, remote-protocol, or active-volume open. Tests may hold this
    // boundary until request.stopToken is set; production leaves it empty.
    SynchronousTopologyHook beforeSynchronousTopologyForTesting;
    bool simulatePendingIoTimeoutForTesting = false;
    // Forces the isolated scope-metadata worker launch to fail after exact
    // duplicated-handle ownership has transferred. The failed task must enter
    // the single capped quarantine; no CloseHandle or join may run on the scan
    // caller. Production leaves this false.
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
    // Production sets these only after querying disk extents from the active
    // handle-derived volume GUID. They are a performance hint: a failed local
    // query is deliberately collapsed into the single conservative local
    // bucket, while intersecting extent sets are treated as one device.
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
  // Canonicalizes only the UNC forms returned by handle-based final-name
  // queries. An empty result means the name cannot establish a share identity.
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

// Application-owned bounded worker pool. Descriptors wait in per-device and
// per-scope queues; a worker receives both memory and reader admission through
// a nonblocking governor permit before it removes a task for execution.
class WorkScheduler final
{
  struct State;

public:
  // Nonzero values identify an independently cancellable unit of work (for
  // example, one rolling scan slot).  Zero is retained as the default for
  // callers that use the scheduler as one ungrouped operation.
  using TaskGroupId = std::uint64_t;

  // Why a device with queued metadata work could not dispatch its next
  // candidate.  This is diagnostic state only: it never probes or reserves a
  // resource, and it does not change admission policy.
  enum class MetadataDispatchBlocker : std::uint8_t
  {
    None,
    MetadataValidationLimit,
    GlobalAdmissionBudget,
    DeviceAdmissionBudget,
    ReaderPermit,
    VolumeAdmission,
    // The queue head could not be advanced and no narrower admission result
    // was available. This is a diagnostic fallback, not a second FIFO.
    FifoHeadTask,
  };

  static constexpr std::uint64_t GlobalQueuedDescriptorBytes =
    ResourceGovernor::GlobalQueuedMemoryCapBytes;
  static constexpr std::uint64_t PerDeviceOutstandingBytes =
    ResourceGovernor::PerVolumeOutstandingBudgetBytes;
  // A continuously ready device whose oldest runnable head has waited this
  // many successful dispatches overrides weighted ordering once. The normal
  // WDRR deficit is still charged, so the configured device weights resume
  // immediately after the bounded-age dispatch.
  static constexpr std::uint64_t MaximumDispatchAge = 64;

  struct Config final
  {
    struct MetadataValidationMetrics final
    {
      std::uint64_t throughputPerSecond = 0;
      std::uint64_t p95Nanoseconds = 0;
      // Production derives this from the oldest start and newest completion
      // in the 20-second window. Tests may inject it to exercise the
      // pathological-volume policy without sleeping for a full window. A zero
      // value explicitly represents one complete synthetic window.
      std::uint64_t windowNanoseconds = 0;
      // Deterministic replacement for the production occupancy measurement.
      // Production callers never set the metrics callback and therefore can
      // never override saturation.
      std::optional<bool> saturatedWindow;
      // Optional deterministic occupancy seam. 1000 means metadata admission
      // was saturated for the complete synthetic window. When present this
      // takes precedence over saturatedWindow.
      std::optional<std::uint16_t> saturationPermille;
    };

    unsigned hardwareConcurrency = std::thread::hardware_concurrency();
    unsigned workerCount = 0;
    std::size_t descriptorLimit = 0;
    std::uint64_t queuedDescriptorBytesLimit = GlobalQueuedDescriptorBytes;
    ResourceGovernor::Limits governorLimits;
    // Closed deterministic seams for lifecycle regression tests. Production
    // callers leave these empty. The counter is incremented for the complete
    // lifetime of each worker, including constructor rollback.
    std::function<void(unsigned)> beforeWorkerLaunchForTesting;
    std::function<void()> beforeWorkerWaitForTesting;
    std::function<void()> afterRollbackStopRequestForTesting;
    std::function<void()> beforeDescriptorWaitForTesting;
    std::shared_ptr<std::atomic_int> liveWorkerCountForTesting;
    // Deterministic adaptive-policy seam. The callback runs while the
    // scheduler mutex is held and must not call back into this scheduler.
    std::function<MetadataValidationMetrics(std::uint64_t)> metadataMetricsForTesting;
    // Deterministic monotonic-clock seam for scheduler telemetry tests. The
    // production scheduler leaves this empty and uses steady_clock directly.
    // It is intentionally sampled only at scheduler state transitions and
    // telemetry snapshots; it never drives worker scheduling.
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
    // Metadata-only validation is still bounded by the scheduler worker,
    // descriptor, memory, handle, and per-device metadata limits, but it must
    // not occupy a native content-reader permit.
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
    // Counter-neutral ownership split. Both returned and retained leases stay
    // bound to the same configured device, and the aggregate scheduler
    // reservation is unchanged.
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
    // The best limit that has been proven for this volume during the current
    // scheduler configuration.  A trial is never allowed to forget the last
    // known-good value, so a noisy window cannot leave the device overdriven.
    std::uint32_t metadataValidationBestLimit = 1;
    std::uint32_t activeMetadataValidations = 0;
    std::uint64_t queuedMetadataValidations = 0;
    std::uint64_t completedMetadataValidations = 0;
    std::uint64_t metadataValidationRetryAfterCompletion = 0;
    std::uint64_t metadataValidationThroughputPerSecond = 0;
    std::uint64_t metadataValidationP95Nanoseconds = 0;
    std::uint32_t metadataValidationSaturationPermille = 0;
    // Cumulative raw occupancy evidence for the current scheduler
    // configuration. Busy time counts validators that actually own a task;
    // capacity time counts configured validator slots while metadata work is
    // queued or active. Neither value treats admission saturation as work.
    std::uint64_t metadataValidatorBusyNanoseconds = 0;
    std::uint64_t metadataValidatorCapacityNanoseconds = 0;
    std::uint64_t metadataWorkAvailableNanoseconds = 0;
    // Cumulative demand evidence for intervals in which at least one
    // metadata-validation task was queued.  These are deliberately distinct
    // from metadataWorkAvailableNanoseconds: active-only validation work is
    // not demand evidence for a conditional utilization denominator.
    std::uint64_t metadataQueuedDemandNanoseconds = 0;
    std::uint64_t metadataQueuedDemandBusyNanoseconds = 0;
    std::uint64_t metadataQueuedDemandCapacityNanoseconds = 0;
    std::uint32_t metadataValidationWindowSamples = 0;
    // Bounded latency reservoir retained for percentile calculation.  The
    // window sample count above remains the exact (saturating) completion
    // count, while this value proves that a very fast device cannot grow the
    // scheduler's in-memory sample set without bound during a 20-second
    // production window.
    std::uint32_t metadataValidationStoredSamples = 0;
    std::uint32_t metadataValidationSaturatedWindows = 0;
    std::uint32_t metadataValidationRegressionWindows = 0;
    std::uint32_t metadataValidationTrialWindows = 0;
    bool metadataValidationTrialActive = false;
    bool metadataValidationPathological = false;
    // Path-redacted explanation of the last adaptation decision.  This is
    // intentionally a bounded enum-like string for diagnostics/UI details,
    // never a path or a native error string.
    QString metadataValidationDecisionReason;
    MetadataDispatchBlocker metadataDispatchBlocker = MetadataDispatchBlocker::None;
    MetadataDispatchBlocker metadataLastDispatchBlocker = MetadataDispatchBlocker::None;
    // Block count/time are bounded cumulative evidence for the configured
    // scheduler. Age is the current interval only. A non-empty blocker is the
    // last observed admission failure for queued metadata work and is cleared
    // by a successful metadata dispatch or when that queue drains; an active
    // validator count dropping below its limit alone is not proof of
    // runnability.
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

  // Small, allocation-free view used by producers that only need to decide
  // whether another metadata-validation task can be queued for one device.
  // Unlike telemetrySnapshot(), this reads one device under the scheduler
  // mutex and never copies the whole device vector or queries the governor.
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
    // Queue-nonempty demand integrals for this device.  Busy and capacity are
    // measured in validator-worker-nanoseconds and only accrue while queued
    // metadata work exists; they do not claim that the queue was eligible
    // past unrelated resource gates.
    std::uint64_t metadataQueuedDemandNanoseconds = 0;
    std::uint64_t metadataQueuedDemandBusyNanoseconds = 0;
    std::uint64_t metadataQueuedDemandCapacityNanoseconds = 0;
    MetadataDispatchBlocker metadataDispatchBlocker = MetadataDispatchBlocker::None;
    MetadataDispatchBlocker metadataLastDispatchBlocker = MetadataDispatchBlocker::None;
    std::uint64_t metadataDispatchBlockCount = 0;
    std::uint64_t metadataDispatchBlockedNanoseconds = 0;
    std::uint64_t metadataDispatchBlockerAgeNanoseconds = 0;
  };

  // Bounded, allocation-light raw occupancy view for progress/diagnostics.
  // The global capacity accumulator is capped by the configured worker count;
  // consumers must still pair it with durable and scheduler backlog before
  // presenting a utilization percentage.
  struct MetadataUtilizationSnapshot final
  {
    unsigned workerCount = 0;
    std::uint64_t activeMetadataValidations = 0;
    std::uint64_t queuedMetadataValidations = 0;
    // Cumulative bytes from accepted native-read samples for this scheduler
    // configuration.  This scalar is maintained lock-free so the hot read
    // path does not need a second scheduler-mutex acquisition merely for
    // lightweight progress telemetry.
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

  // Reconfiguration is accepted only while idle. It starts a fresh governor,
  // which intentionally resets all passive speed telemetry for the new scan.
  [[nodiscard]] bool configure(ScanVolumePlan plan);
  [[nodiscard]] DescriptorAcquireResult
    reserveDescriptors(const DescriptorRequest& request, const std::stop_token& stopToken = {});
  [[nodiscard]] DescriptorAcquireResult tryReserveDescriptors(const DescriptorRequest& request);
  [[nodiscard]] SubmitOutcome submit(TaskRequest request, Task task, CancelTask onCancelled = {});
  // Atomically converts one caller-owned external descriptor lease into a
  // queued task reservation. On failure the lease remains valid and owned by
  // the caller, so scratch memory never becomes unaccounted.
  [[nodiscard]] SubmitOutcome submitReplacingDescriptors(
    TaskRequest request,
    DescriptorLease& replacedDescriptor,
    Task task,
    CancelTask onCancelled = {});
  // A yielded task is atomically transferred from active back to the tail of
  // its scope queue after its reader permit has been released. The transfer
  // never creates a second descriptor, so all configured task and byte bounds
  // remain valid while sibling scopes get their next dispatch opportunity.
  [[nodiscard]] SubmitOutcome
    submitResumable(TaskRequest request, ResumableTask task, CancelTask onCancelled = {});
  void cancelPending() noexcept;
  // Cancels queued work belonging only to the requested group and interrupts
  // synchronous native I/O currently executing for that group on Windows.
  // Other groups remain queued and runnable.
  void cancelPending(TaskGroupId taskGroupId) noexcept;
  [[nodiscard]] bool waitForIdle(std::chrono::milliseconds timeout) const;
  [[nodiscard]] bool waitForIdle(
    TaskGroupId taskGroupId, std::chrono::milliseconds timeout) const;
  // Lifetime barrier for callers whose tasks capture stack references. This
  // deliberately has no timeout: returning early would permit use-after-free.
  void waitForIdle() const noexcept;
  void waitForIdle(TaskGroupId taskGroupId) const noexcept;

  void recordReadSample(
    const QString& deviceKey, const ResourceGovernor::NativeReadSample& sample) noexcept;
  void recordReadFailure(const QString& deviceKey) noexcept;
  [[nodiscard]] TelemetrySnapshot telemetrySnapshot() const;
  [[nodiscard]] MetadataUtilizationSnapshot metadataUtilizationSnapshot() const;
  // O(1) per-device metadata admission/telemetry query. The returned snapshot
  // is marked invalid when the scheduler is not configured, closed, or the
  // slot is invalid, allowing callers to stop producing without taking a full
  // telemetry snapshot.
  [[nodiscard]] MetadataAdmissionSnapshot metadataAdmissionSnapshot(qsizetype deviceSlot) const;
  [[nodiscard]] std::shared_ptr<ResourceGovernor> resourceGovernor() const;

  // Idempotent join-only shutdown. Queued work is discarded; running tasks
  // finish cooperatively and every owned worker is joined before an external
  // caller returns. A call made by an owned worker cannot join itself, so it
  // transfers that join to one scheduler-owned closer thread.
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
