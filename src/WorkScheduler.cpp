#include "WorkScheduler.h"

#include "Diagnostics.h"

#include <QtCore/QDir>
#include <QtCore/QStringList>
#include <algorithm>
#include <array>
#include <bit>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <iterator>
#include <limits>
#include <mutex>
#include <new>
#include <optional>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#include <winioctl.h>
#endif

namespace dedup {
namespace {

[[nodiscard]] QString canonicalDeviceKey(QString key)
{
  key = key.trimmed();
#ifdef Q_OS_WIN
  key = key.toCaseFolded();
#endif
  return key;
}

[[nodiscard]] QString fallbackDeviceKey(const bool network)
{
  return network ? QStringLiteral("scheduler:unknown-network")
                 : QStringLiteral("scheduler:unknown-local");
}

[[nodiscard]] std::uint64_t
  saturatingAdd(const std::uint64_t left, const std::uint64_t right) noexcept
{
  return right > std::numeric_limits<std::uint64_t>::max() - left
           ? std::numeric_limits<std::uint64_t>::max()
           : left + right;
}

void saturatingAtomicAdd(
  std::atomic<std::uint64_t>& target, const std::uint64_t value) noexcept
{
  std::uint64_t current = target.load(std::memory_order_relaxed);
  for (;;)
  {
    const std::uint64_t next = saturatingAdd(current, value);
    if (target.compare_exchange_weak(
          current, next, std::memory_order_relaxed, std::memory_order_relaxed))
    {
      return;
    }
  }
}

[[nodiscard]] std::uint64_t
  saturatingMultiply(const std::uint64_t left, const std::uint64_t right) noexcept
{
  if (left == 0 || right == 0)
  {
    return 0;
  }
  return right > std::numeric_limits<std::uint64_t>::max() / left
           ? std::numeric_limits<std::uint64_t>::max()
           : left * right;
}

[[nodiscard]] QString volumeClassName(const ResourceGovernor::VolumeClass volumeClass)
{
  switch (volumeClass)
  {
    case ResourceGovernor::VolumeClass::Nvme:
      return QStringLiteral("nvme");
    case ResourceGovernor::VolumeClass::FixedSsd:
      return QStringLiteral("fixed-ssd");
    case ResourceGovernor::VolumeClass::UsbSsd:
      return QStringLiteral("usb-ssd");
    case ResourceGovernor::VolumeClass::Rotational:
      return QStringLiteral("rotational");
    case ResourceGovernor::VolumeClass::Network:
      return QStringLiteral("network");
    case ResourceGovernor::VolumeClass::Unknown:
      return QStringLiteral("unknown");
  }
  return QStringLiteral("unknown");
}

[[nodiscard]] std::uint32_t metadataValidationSeed(
  const ResourceGovernor::VolumeClass volumeClass) noexcept
{
  switch (volumeClass)
  {
    case ResourceGovernor::VolumeClass::Nvme:
      return 8U;
    case ResourceGovernor::VolumeClass::FixedSsd:
      return 4U;
    case ResourceGovernor::VolumeClass::UsbSsd:
      return 2U;
    case ResourceGovernor::VolumeClass::Rotational:
    case ResourceGovernor::VolumeClass::Network:
    case ResourceGovernor::VolumeClass::Unknown:
      return 1U;
  }
  return 1U;
}

[[nodiscard]] std::uint32_t metadataValidationMaximum(
  const ResourceGovernor::VolumeClass volumeClass) noexcept
{
  switch (volumeClass)
  {
    case ResourceGovernor::VolumeClass::Nvme:
      return 16U;
    case ResourceGovernor::VolumeClass::FixedSsd:
      return 8U;
    case ResourceGovernor::VolumeClass::UsbSsd:
      return 4U;
    case ResourceGovernor::VolumeClass::Rotational:
      return 2U;
    case ResourceGovernor::VolumeClass::Network:
      // Network and unknown media have no reliable queue-depth signal. Keep
      // the remote lane single-file so an incorrect classification cannot
      // multiply latency or saturate a remote endpoint.
      return 1U;
    case ResourceGovernor::VolumeClass::Unknown:
      return 2U;
  }
  return 1U;
}

[[nodiscard]] bool isMetadataValidation(const WorkScheduler::TaskRequest& request) noexcept
{
  // Candidate metadata validation is the HashRead lane without a content
  // reader.  Keep other non-reader work (maintenance, strict verification,
  // bootstrap, and similar boundaries) out of the adaptation sample and
  // concurrency budget; their wait time is not a property of the metadata
  // validator.
  return request.workload == ResourceGovernor::WorkloadClass::HashRead
         && !request.needsContentReader;
}

constexpr std::uint64_t MetadataPathologicalP95Nanoseconds = 5'000'000'000ULL;
constexpr std::uint64_t MetadataPathologicalWindowNanoseconds = 60'000'000'000ULL;
constexpr std::uint64_t MetadataEvaluationWindowNanoseconds = 20'000'000'000ULL;
constexpr std::uint64_t MetadataPathologicalThroughputPerSecond = 2ULL;
constexpr std::size_t MetadataEvaluationWindowSamples = 16U;
// Fast metadata reuse can complete hundreds of thousands of candidates in a
// 20-second adaptive window. Keep exact streaming counters for throughput
// and saturation, but retain only a recent bounded latency reservoir for the
// p95 calculation.
constexpr std::size_t MetadataMaximumStoredLatencySamples = 4096U;
// Keep adaptation responsive enough to recover from a conservative initial
// lane without making a short burst of metadata work drive the limit. The
// production gate requires both this duration and the minimum sample count;
// deterministic tests may close the same gate through the metrics seam.
constexpr auto MetadataEvaluationWindowDuration = std::chrono::seconds(20);
constexpr std::uint32_t MetadataMinimumSaturationPermille = 850U;
constexpr std::uint32_t MetadataHysteresisWindows = 2U;
constexpr std::uint32_t MetadataMaximumTrialWindows = 4U;

[[nodiscard]] ResourceGovernor::VolumeClass conservativeMergedVolumeClass(
  const ResourceGovernor::VolumeClass current,
  const ResourceGovernor::VolumeClass incoming) noexcept
{
  if (
    current == ResourceGovernor::VolumeClass::Unknown
    || incoming == ResourceGovernor::VolumeClass::Unknown || current != incoming)
  {
    return ResourceGovernor::VolumeClass::Unknown;
  }
  return current;
}

struct TopologyTraceContext final
{
  explicit TopologyTraceContext(const ScanVolumePlan::TopologyAccessObserver& observerValue)
    : observer(observerValue)
  {}

  [[nodiscard]] quint64 activeVolumeToken(const QString& volumeGuidRoot)
  {
    if (volumeGuidRoot.isEmpty())
    {
      return 0;
    }
    const auto existing = activeVolumeTokens.constFind(volumeGuidRoot);
    if (existing != activeVolumeTokens.cend())
    {
      return existing.value();
    }
    const quint64 token = nextActiveVolumeToken++;
    activeVolumeTokens.insert(volumeGuidRoot, token);
    return token;
  }

  void observe(
    const ScanVolumePlan::TopologyAccessKind kind,
    const qsizetype scopeIndex,
    const quint64 activeVolumeToken = 0) const
  {
    if (observer)
    {
      observer(ScanVolumePlan::TopologyAccess{kind, scopeIndex, activeVolumeToken});
    }
  }

  const ScanVolumePlan::TopologyAccessObserver& observer;
  QHash<QString, quint64> activeVolumeTokens;
  quint64 nextActiveVolumeToken = 1;
};

struct TopologyProbeContext final
{
  [[nodiscard]] bool stoppedOrExpired() const noexcept
  {
    return options.stopToken.stop_requested() || std::chrono::steady_clock::now() >= deadline;
  }

  [[nodiscard]] ScanVolumePlan::TopologyProbeResult invokeOverride(
    const ScanVolumePlan::TopologyAccessKind kind,
    const qsizetype scopeIndex,
    const quint64 activeVolumeToken,
    const std::optional<quint32> physicalDiskNumber = std::nullopt) const noexcept
  {
    if (!options.probeOverrideForTesting || stoppedOrExpired())
    {
      return {};
    }
    try
    {
      return options.probeOverrideForTesting(
        ScanVolumePlan::TopologyProbeRequest{
          .kind = kind,
          .scopeIndex = scopeIndex,
          .activeVolumeToken = activeVolumeToken,
          .physicalDiskNumber = physicalDiskNumber,
          .stopToken = options.stopToken,
          .deadline = deadline,
        });
    }
    catch (...)
    {
      return {};
    }
  }

  const std::shared_ptr<OperationHandleBudget>& handleBudget;
  const ScanVolumePlan::TopologyProbeOptions& options;
  std::chrono::steady_clock::time_point deadline;
};

#ifdef Q_OS_WIN

class BudgetedVolumeHandle final
{
public:
  BudgetedVolumeHandle(HANDLE handle, OperationHandleBudget::Lease lease) noexcept
    : m_handle(handle), m_lease(std::move(lease))
  {}

  ~BudgetedVolumeHandle() noexcept
  {
    if (m_handle != nullptr && m_handle != INVALID_HANDLE_VALUE)
    {
      static_cast<void>(::CloseHandle(m_handle));
    }
    // m_lease is destroyed after the destructor body, so the reservation
    // remains live through CloseHandle itself.
  }

  BudgetedVolumeHandle(const BudgetedVolumeHandle&) = delete;
  BudgetedVolumeHandle& operator=(const BudgetedVolumeHandle&) = delete;
  BudgetedVolumeHandle(BudgetedVolumeHandle&&) = delete;
  BudgetedVolumeHandle& operator=(BudgetedVolumeHandle&&) = delete;

  [[nodiscard]] HANDLE get() const noexcept
  {
    return m_handle;
  }

private:
  HANDLE m_handle = INVALID_HANDLE_VALUE;
  OperationHandleBudget::Lease m_lease;
};

[[nodiscard]] std::optional<OperationHandleBudget::Lease>
  acquireTopologyHandleLease(const TopologyProbeContext& probe)
{
  if (!probe.handleBudget || probe.stoppedOrExpired())
  {
    return std::nullopt;
  }
  // One active-volume handle and one manual-reset event are the complete
  // native peak for a topology probe. Classification reuses the event across
  // its sequential property queries, so the reservation remains exact.
  OperationHandleBudget::AcquireResult admission = probe.handleBudget->tryAcquire(2);
  if (!admission)
  {
    return std::nullopt;
  }
  return std::move(admission.lease);
}

class PendingTopologyIo final
{
public:
  PendingTopologyIo(
    const HANDLE event,
    OperationHandleBudget::Lease eventLease,
    const bool synthetic = false) noexcept
    : m_event(event), m_eventLease(std::move(eventLease)), m_synthetic(synthetic)
  {
    m_overlapped.hEvent = event;
  }

  ~PendingTopologyIo() noexcept
  {
    if (m_event != nullptr && m_event != INVALID_HANDLE_VALUE)
    {
      static_cast<void>(::CloseHandle(m_event));
    }
    // m_eventLease is destroyed after the destructor body, retaining the
    // exact event reservation through CloseHandle itself.
  }

  PendingTopologyIo(const PendingTopologyIo&) = delete;
  PendingTopologyIo& operator=(const PendingTopologyIo&) = delete;
  PendingTopologyIo(PendingTopologyIo&&) = delete;
  PendingTopologyIo& operator=(PendingTopologyIo&&) = delete;

  [[nodiscard]] bool
    prepare(const void* input, const DWORD inputBytes, const DWORD outputBytes) noexcept
  {
    if (
      m_event == nullptr || m_event == INVALID_HANDLE_VALUE
      || (inputBytes != 0 && input == nullptr))
    {
      return false;
    }
    try
    {
      if (inputBytes == 0)
      {
        m_input.clear();
      }
      else
      {
        const auto* first = static_cast<const std::byte*>(input);
        m_input.assign(first, first + inputBytes);
      }
      m_output.assign(outputBytes, std::byte{});
    }
    catch (...)
    {
      return false;
    }
    static_cast<void>(::ResetEvent(m_event));
    m_overlapped = {};
    m_overlapped.hEvent = m_event;
    m_transferred = 0;
    return true;
  }

  [[nodiscard]] HANDLE event() const noexcept
  {
    return m_event;
  }

  [[nodiscard]] OVERLAPPED* overlapped() noexcept
  {
    return &m_overlapped;
  }

  [[nodiscard]] void* input() noexcept
  {
    return m_input.empty() ? nullptr : m_input.data();
  }

  [[nodiscard]] DWORD inputBytes() const noexcept
  {
    return static_cast<DWORD>(m_input.size());
  }

  [[nodiscard]] void* output() noexcept
  {
    return m_output.empty() ? nullptr : m_output.data();
  }

  [[nodiscard]] DWORD outputBytes() const noexcept
  {
    return static_cast<DWORD>(m_output.size());
  }

  [[nodiscard]] DWORD* transferred() noexcept
  {
    return &m_transferred;
  }

  [[nodiscard]] bool
    copyOutput(void* output, const DWORD outputBytes, DWORD* returned) const noexcept
  {
    if (
      returned == nullptr || m_transferred > outputBytes || m_transferred > m_output.size()
      || (m_transferred != 0 && output == nullptr))
    {
      return false;
    }
    if (m_transferred != 0)
    {
      std::memcpy(output, m_output.data(), m_transferred);
    }
    *returned = m_transferred;
    return true;
  }

  [[nodiscard]] bool synthetic() const noexcept
  {
    return m_synthetic;
  }

private:
  OVERLAPPED m_overlapped{};
  HANDLE m_event = nullptr;
  OperationHandleBudget::Lease m_eventLease;
  std::vector<std::byte> m_input;
  std::vector<std::byte> m_output;
  DWORD m_transferred = 0;
  bool m_synthetic = false;
};

[[nodiscard]] std::unique_ptr<PendingTopologyIo> makePendingTopologyIo(
  OperationHandleBudget::Lease eventLease, const bool synthetic = false) noexcept
{
  if (!eventLease || eventLease.count() != 1)
  {
    return {};
  }
  const HANDLE event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (event == nullptr)
  {
    return {};
  }
  try
  {
    return std::make_unique<PendingTopologyIo>(event, std::move(eventLease), synthetic);
  }
  catch (...)
  {
    static_cast<void>(::CloseHandle(event));
    return {};
  }
}

class TopologyIoQuarantine final
{
public:
  class Reservation final
  {
  public:
    Reservation() = default;
    explicit Reservation(TopologyIoQuarantine* owner) noexcept : m_owner(owner)
    {}
    ~Reservation() noexcept
    {
      if (m_owner != nullptr)
      {
        m_owner->finish();
      }
    }
    Reservation(const Reservation&) = delete;
    Reservation& operator=(const Reservation&) = delete;
    Reservation(Reservation&& other) noexcept : m_owner(std::exchange(other.m_owner, nullptr))
    {}
    Reservation& operator=(Reservation&&) = delete;

    [[nodiscard]] explicit operator bool() const noexcept
    {
      return m_owner != nullptr;
    }

    void quarantine(std::unique_ptr<PendingTopologyIo> operation) noexcept
    {
      if (m_owner == nullptr || !operation)
      {
        return;
      }
      TopologyIoQuarantine* const owner = std::exchange(m_owner, nullptr);
      owner->quarantineOperation(std::move(operation));
    }

  private:
    TopologyIoQuarantine* m_owner = nullptr;
  };

  [[nodiscard]] static TopologyIoQuarantine& instance() noexcept
  {
    // A genuinely non-completing kernel operation must never lose the storage
    // referenced by OVERLAPPED. Deliberately retain this one bounded registry
    // until process teardown; Windows then closes the process handles.
    static auto* registry = []() noexcept {
      TopologyIoQuarantine* const allocated = new (std::nothrow) TopologyIoQuarantine;
      if (allocated == nullptr)
      {
        std::terminate();
      }
      return allocated;
    }();
    return *registry;
  }

  [[nodiscard]] Reservation tryBegin() noexcept
  {
    std::scoped_lock lock(m_mutex);
    reapCompletedLocked();
    if (m_inFlight || m_quarantined)
    {
      return {};
    }
    m_inFlight = true;
    return Reservation(this);
  }

  [[nodiscard]] bool available() noexcept
  {
    std::scoped_lock lock(m_mutex);
    reapCompletedLocked();
    return !m_inFlight && !m_quarantined;
  }

  [[nodiscard]] ScanVolumePlan::TopologyProbeQuarantineTelemetry telemetry() noexcept
  {
    std::scoped_lock lock(m_mutex);
    reapCompletedLocked();
    return {
      .inFlightOperations = m_inFlight ? 1U : 0U,
      .quarantinedOperations = m_quarantined ? 1U : 0U,
      .retainedEventHandles =
        static_cast<qsizetype>((m_inFlight ? 1 : 0) + (m_quarantined ? 1 : 0)),
    };
  }

  [[nodiscard]] bool releaseSynthetic() noexcept
  {
    std::scoped_lock lock(m_mutex);
    reapCompletedLocked();
    if (!m_quarantined || !m_quarantined->synthetic())
    {
      return false;
    }
    static_cast<void>(::SetEvent(m_quarantined->event()));
    m_quarantined.reset();
    return true;
  }

private:
  void finish() noexcept
  {
    std::scoped_lock lock(m_mutex);
    m_inFlight = false;
  }

  void quarantineOperation(std::unique_ptr<PendingTopologyIo> operation) noexcept
  {
    std::scoped_lock lock(m_mutex);
    // Reservation serialization guarantees the single bounded slot is empty.
    m_quarantined = std::move(operation);
    m_inFlight = false;
  }

  void reapCompletedLocked() noexcept
  {
    if (m_quarantined && ::WaitForSingleObject(m_quarantined->event(), 0) == WAIT_OBJECT_0)
    {
      m_quarantined.reset();
    }
  }

  std::mutex m_mutex;
  bool m_inFlight = false;
  std::unique_ptr<PendingTopologyIo> m_quarantined;
};

[[nodiscard]] bool boundedDeviceIoControl(
  const HANDLE handle,
  const DWORD controlCode,
  void* input,
  const DWORD inputBytes,
  void* output,
  const DWORD outputBytes,
  DWORD* returned,
  const TopologyProbeContext& probe,
  std::unique_ptr<PendingTopologyIo>* operationState) noexcept
{
  if (
    returned == nullptr || operationState == nullptr || !*operationState || probe.stoppedOrExpired()
    || !(*operationState)->prepare(input, inputBytes, outputBytes))
  {
    return false;
  }
  *returned = 0;
  TopologyIoQuarantine::Reservation reservation = TopologyIoQuarantine::instance().tryBegin();
  if (!reservation)
  {
    return false;
  }
  PendingTopologyIo& operation = **operationState;
  if (
    ::DeviceIoControl(
      handle,
      controlCode,
      operation.input(),
      operation.inputBytes(),
      operation.output(),
      operation.outputBytes(),
      operation.transferred(),
      operation.overlapped())
    != FALSE)
  {
    return !probe.stoppedOrExpired() && operation.copyOutput(output, outputBytes, returned);
  }
  if (::GetLastError() != ERROR_IO_PENDING)
  {
    return false;
  }

  while (!probe.stoppedOrExpired())
  {
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
      probe.deadline - std::chrono::steady_clock::now());
    const DWORD waitMilliseconds = static_cast<DWORD>(std::clamp<qint64>(remaining.count(), 1, 10));
    if (
      ::GetOverlappedResultEx(
        handle, operation.overlapped(), operation.transferred(), waitMilliseconds, FALSE)
      != FALSE)
    {
      return !probe.stoppedOrExpired() && operation.copyOutput(output, outputBytes, returned);
    }
    const DWORD error = ::GetLastError();
    if (error != WAIT_TIMEOUT && error != ERROR_IO_INCOMPLETE)
    {
      return false;
    }
  }

  // CancelIoEx itself is nonblocking. Some third-party storage drivers can
  // indefinitely delay the cancellation completion, so retain the heap-stable
  // OVERLAPPED, input/output buffers, event, and exact event lease in the one-
  // operation quarantine. New topology probes fail conservative until the
  // event signals; there is no unbounded synchronous cancellation drain.
  static_cast<void>(::CancelIoEx(handle, operation.overlapped()));
  reservation.quarantine(std::move(*operationState));
  return false;
}

void interruptSynchronousIo(std::vector<std::jthread>& workers) noexcept
{
  for (std::jthread& worker : workers)
  {
    if (!worker.joinable())
    {
      continue;
    }
    if (!::CancelSynchronousIo(worker.native_handle()))
    {
      const DWORD error = ::GetLastError();
      if (error != ERROR_NOT_FOUND)
      {
        qCWarning(diagnostics::scheduler).noquote()
          << QStringLiteral("scheduler synchronous I/O cancellation failed native_error=%1")
               .arg(error);
      }
    }
  }
}

void interruptSynchronousIo(
  std::vector<std::jthread>& workers,
  const std::vector<std::optional<std::uint64_t>>& activeWorkerGroups,
  const std::uint64_t taskGroupId) noexcept
{
  for (std::size_t index = 0; index < workers.size(); ++index)
  {
    if (
      index >= activeWorkerGroups.size() || !activeWorkerGroups[index].has_value()
      || *activeWorkerGroups[index] != taskGroupId)
    {
      continue;
    }
    std::jthread& worker = workers[index];
    if (!worker.joinable())
    {
      continue;
    }
    if (!::CancelSynchronousIo(worker.native_handle()))
    {
      const DWORD error = ::GetLastError();
      if (error != ERROR_NOT_FOUND)
      {
        qCWarning(diagnostics::scheduler).noquote()
          << QStringLiteral(
               "scheduler grouped synchronous I/O cancellation failed group=%1 "
               "worker=%2 native_error=%3")
               .arg(taskGroupId)
               .arg(index)
               .arg(error);
      }
    }
  }
}

[[nodiscard]] QString finalNameForHandle(const HANDLE handle, const DWORD volumeNameFlag)
{
  std::vector<wchar_t> buffer(1024);
  for (int attempt = 0; attempt < 2; ++attempt)
  {
    const DWORD length = ::GetFinalPathNameByHandleW(
      handle, buffer.data(), static_cast<DWORD>(buffer.size()), FILE_NAME_OPENED | volumeNameFlag);
    if (length == 0)
    {
      return {};
    }
    if (length < buffer.size())
    {
      return QString::fromWCharArray(buffer.data(), static_cast<qsizetype>(length));
    }
    if (length > 32767U)
    {
      return {};
    }
    buffer.resize(static_cast<std::size_t>(length) + 1U);
  }
  return {};
}

class ActiveVolumeGuidRoot final
{
public:
  [[nodiscard]] static std::optional<ActiveVolumeGuidRoot> fromHandleFinalName(QString finalName)
  {
    finalName = QDir::toNativeSeparators(finalName.trimmed());
    if (!finalName.startsWith(QStringLiteral("\\\\?\\Volume{"), Qt::CaseInsensitive))
    {
      return std::nullopt;
    }
    const qsizetype close = finalName.indexOf(u'}', 11);
    if (close < 0)
    {
      return std::nullopt;
    }
    return ActiveVolumeGuidRoot(finalName.left(close + 1) + u'\\');
  }

  [[nodiscard]] const QString& nativeRoot() const noexcept
  {
    return m_nativeRoot;
  }

private:
  explicit ActiveVolumeGuidRoot(QString nativeRoot) : m_nativeRoot(std::move(nativeRoot))
  {}

  QString m_nativeRoot;
};

[[nodiscard]] QString uncShareRoot(const QString& finalName)
{
  QString normalized = QDir::fromNativeSeparators(finalName.trimmed());
  if (normalized.startsWith(QStringLiteral("//?/UNC/"), Qt::CaseInsensitive))
  {
    normalized = QStringLiteral("//") + normalized.mid(8);
  }
  if (normalized.startsWith(QStringLiteral("/Device/Mup/"), Qt::CaseInsensitive))
  {
    normalized = QStringLiteral("//") + normalized.mid(12);
  }
  else if (normalized.startsWith(QStringLiteral("/Device/LanmanRedirector/"), Qt::CaseInsensitive))
  {
    QString remainder = normalized.mid(25);
    if (remainder.startsWith(u';'))
    {
      const qsizetype slash = remainder.indexOf(u'/');
      remainder = slash >= 0 ? remainder.mid(slash + 1) : QString{};
    }
    normalized = QStringLiteral("//") + remainder;
  }
  if (!normalized.startsWith(QStringLiteral("//")))
  {
    return {};
  }
  const QStringList components = normalized.mid(2).split(u'/', Qt::SkipEmptyParts);
  if (components.size() < 2)
  {
    return {};
  }
  return QStringLiteral("//%1/%2/").arg(components.at(0), components.at(1));
}

[[nodiscard]] QVector<quint32> diskExtentNumbers(
  const ActiveVolumeGuidRoot& activeVolume,
  const qsizetype scopeIndex,
  const quint64 activeVolumeToken,
  const TopologyTraceContext& trace,
  const TopologyProbeContext& probe)
{
  trace.observe(
    ScanVolumePlan::TopologyAccessKind::ActiveVolumeDiskExtents, scopeIndex, activeVolumeToken);
  if (!TopologyIoQuarantine::instance().available())
  {
    return {};
  }
  std::optional<OperationHandleBudget::Lease> lease = acquireTopologyHandleLease(probe);
  if (!lease)
  {
    return {};
  }
  if (probe.options.simulatePendingIoTimeoutForTesting)
  {
    OperationHandleBudget::Lease simulatedVolumeLease = lease->splitOff(1);
    std::unique_ptr<PendingTopologyIo> operation = makePendingTopologyIo(std::move(*lease), true);
    TopologyIoQuarantine::Reservation reservation = TopologyIoQuarantine::instance().tryBegin();
    if (
      !simulatedVolumeLease || !operation || !reservation || !operation->prepare(nullptr, 0, 4096))
    {
      return {};
    }
    reservation.quarantine(std::move(operation));
    return {};
  }
  if (probe.options.probeOverrideForTesting)
  {
    const ScanVolumePlan::TopologyProbeResult result = probe.invokeOverride(
      ScanVolumePlan::TopologyAccessKind::ActiveVolumeDiskExtents, scopeIndex, activeVolumeToken);
    return result.completed ? result.physicalDiskNumbers : QVector<quint32>{};
  }
  QString volumeRoot = activeVolume.nativeRoot();
  while (volumeRoot.endsWith(u'\\') || volumeRoot.endsWith(u'/'))
  {
    volumeRoot.chop(1);
  }
  if (volumeRoot.isEmpty())
  {
    return {};
  }

  const HANDLE volume = ::CreateFileW(
    reinterpret_cast<LPCWSTR>(volumeRoot.utf16()),
    0,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    nullptr,
    OPEN_EXISTING,
    FILE_FLAG_OVERLAPPED,
    nullptr);
  if (volume == INVALID_HANDLE_VALUE)
  {
    return {};
  }
  OperationHandleBudget::Lease volumeLease = lease->splitOff(1);
  if (!volumeLease || !*lease)
  {
    static_cast<void>(::CloseHandle(volume));
    return {};
  }
  BudgetedVolumeHandle volumeGuard(volume, std::move(volumeLease));
  std::unique_ptr<PendingTopologyIo> operation = makePendingTopologyIo(std::move(*lease));
  if (!operation)
  {
    return {};
  }

  std::array<std::byte, 4096> buffer{};
  DWORD returned = 0;
  if (
    !boundedDeviceIoControl(
      volumeGuard.get(),
      IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS,
      nullptr,
      0,
      buffer.data(),
      static_cast<DWORD>(buffer.size()),
      &returned,
      probe,
      &operation)
    || returned < sizeof(VOLUME_DISK_EXTENTS))
  {
    return {};
  }

  const auto* extents = reinterpret_cast<const VOLUME_DISK_EXTENTS*>(buffer.data());
  const std::size_t available = 1U + (returned - sizeof(VOLUME_DISK_EXTENTS)) / sizeof(DISK_EXTENT);
  if (extents->NumberOfDiskExtents == 0 || extents->NumberOfDiskExtents > available)
  {
    return {};
  }
  std::vector<DWORD> disks;
  disks.reserve(extents->NumberOfDiskExtents);
  for (DWORD index = 0; index < extents->NumberOfDiskExtents; ++index)
  {
    disks.push_back(extents->Extents[index].DiskNumber);
  }
  std::sort(disks.begin(), disks.end());
  disks.erase(std::unique(disks.begin(), disks.end()), disks.end());
  QVector<quint32> result;
  result.reserve(static_cast<qsizetype>(disks.size()));
  for (const DWORD disk : disks)
  {
    result.push_back(static_cast<quint32>(disk));
  }
  return result;
}

[[nodiscard]] ResourceGovernor::VolumeClass classifyStorageDeviceHandle(
  const HANDLE device,
  const qsizetype scopeIndex,
  const quint64 activeVolumeToken,
  const std::optional<quint32> physicalDiskNumber,
  const TopologyProbeContext& probe,
  std::unique_ptr<PendingTopologyIo>* operation)
{
  if (probe.stoppedOrExpired())
  {
    return ResourceGovernor::VolumeClass::Unknown;
  }
  if (probe.options.probeOverrideForTesting)
  {
    const ScanVolumePlan::TopologyProbeResult result = probe.invokeOverride(
      ScanVolumePlan::TopologyAccessKind::ActiveVolumeClassification,
      scopeIndex,
      activeVolumeToken,
      physicalDiskNumber);
    return result.completed ? result.volumeClass : ResourceGovernor::VolumeClass::Unknown;
  }
  if (
    device == nullptr || device == INVALID_HANDLE_VALUE || operation == nullptr || !*operation
    || !TopologyIoQuarantine::instance().available())
  {
    return ResourceGovernor::VolumeClass::Unknown;
  }

  STORAGE_PROPERTY_QUERY query{};
  query.PropertyId = StorageDeviceProperty;
  query.QueryType = PropertyStandardQuery;
  alignas(STORAGE_DEVICE_DESCRIPTOR) std::array<std::byte, 1024> storageBuffer{};
  DWORD returned = 0;
  STORAGE_BUS_TYPE bus = BusTypeUnknown;
  bool busKnown = false;
  if (
    boundedDeviceIoControl(
      device,
      IOCTL_STORAGE_QUERY_PROPERTY,
      &query,
      sizeof(query),
      storageBuffer.data(),
      static_cast<DWORD>(storageBuffer.size()),
      &returned,
      probe,
      operation)
    && returned >= offsetof(STORAGE_DEVICE_DESCRIPTOR, RawDeviceProperties))
  {
    bus = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR*>(storageBuffer.data())->BusType;
    busKnown = true;
  }

  query = {};
  query.PropertyId = StorageDeviceSeekPenaltyProperty;
  query.QueryType = PropertyStandardQuery;
  DEVICE_SEEK_PENALTY_DESCRIPTOR seek{};
  returned = 0;
  const bool seekKnown = boundedDeviceIoControl(
                           device,
                           IOCTL_STORAGE_QUERY_PROPERTY,
                           &query,
                           sizeof(query),
                           &seek,
                           sizeof(seek),
                           &returned,
                           probe,
                           operation)
                         && returned >= sizeof(seek);

  query = {};
  query.PropertyId = StorageDeviceTrimProperty;
  query.QueryType = PropertyStandardQuery;
  DEVICE_TRIM_DESCRIPTOR trim{};
  returned = 0;
  const bool trimKnown = boundedDeviceIoControl(
                           device,
                           IOCTL_STORAGE_QUERY_PROPERTY,
                           &query,
                           sizeof(query),
                           &trim,
                           sizeof(trim),
                           &returned,
                           probe,
                           operation)
                         && returned >= sizeof(trim);

  if (busKnown && bus == BusTypeNvme)
  {
    return ResourceGovernor::VolumeClass::Nvme;
  }
  if (seekKnown && seek.IncursSeekPenalty != FALSE)
  {
    return ResourceGovernor::VolumeClass::Rotational;
  }
  if ((seekKnown && seek.IncursSeekPenalty == FALSE) || (trimKnown && trim.TrimEnabled != FALSE))
  {
    return busKnown && bus == BusTypeUsb ? ResourceGovernor::VolumeClass::UsbSsd
                                         : ResourceGovernor::VolumeClass::FixedSsd;
  }
  return ResourceGovernor::VolumeClass::Unknown;
}

[[nodiscard]] ResourceGovernor::VolumeClass classifyPhysicalDrive(
  const quint32 physicalDiskNumber,
  const qsizetype scopeIndex,
  const quint64 activeVolumeToken,
  const TopologyProbeContext& probe)
{
  if (probe.stoppedOrExpired())
  {
    return ResourceGovernor::VolumeClass::Unknown;
  }
  if (probe.options.probeOverrideForTesting)
  {
    return classifyStorageDeviceHandle(
      INVALID_HANDLE_VALUE,
      scopeIndex,
      activeVolumeToken,
      physicalDiskNumber,
      probe,
      nullptr);
  }
  std::optional<OperationHandleBudget::Lease> lease = acquireTopologyHandleLease(probe);
  if (!lease)
  {
    return ResourceGovernor::VolumeClass::Unknown;
  }
  const QString devicePath = QStringLiteral("\\\\.\\PhysicalDrive%1").arg(physicalDiskNumber);
  const HANDLE physicalDrive = ::CreateFileW(
    reinterpret_cast<LPCWSTR>(devicePath.utf16()),
    0,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    nullptr,
    OPEN_EXISTING,
    FILE_FLAG_OVERLAPPED,
    nullptr);
  if (physicalDrive == INVALID_HANDLE_VALUE)
  {
    return ResourceGovernor::VolumeClass::Unknown;
  }
  OperationHandleBudget::Lease driveLease = lease->splitOff(1);
  if (!driveLease || !*lease)
  {
    static_cast<void>(::CloseHandle(physicalDrive));
    return ResourceGovernor::VolumeClass::Unknown;
  }
  BudgetedVolumeHandle driveGuard(physicalDrive, std::move(driveLease));
  std::unique_ptr<PendingTopologyIo> operation = makePendingTopologyIo(std::move(*lease));
  if (!operation)
  {
    return ResourceGovernor::VolumeClass::Unknown;
  }
  return classifyStorageDeviceHandle(
    driveGuard.get(), scopeIndex, activeVolumeToken, physicalDiskNumber, probe, &operation);
}

[[nodiscard]] ResourceGovernor::VolumeClass classifyResolvedPhysicalDrives(
  const QVector<quint32>& physicalDiskNumbers,
  const qsizetype scopeIndex,
  const quint64 activeVolumeToken,
  const TopologyProbeContext& probe)
{
  std::optional<ResourceGovernor::VolumeClass> resolvedClass;
  for (const quint32 disk : physicalDiskNumbers)
  {
    const ResourceGovernor::VolumeClass diskClass =
      classifyPhysicalDrive(disk, scopeIndex, activeVolumeToken, probe);
    if (diskClass == ResourceGovernor::VolumeClass::Unknown)
    {
      // A multi-extent volume is useful for adaptive scheduling only when
      // every extent agrees. One failed or unknown extent must not turn a
      // partial observation into optimistic parallelism.
      return ResourceGovernor::VolumeClass::Unknown;
    }
    if (!resolvedClass.has_value())
    {
      resolvedClass = diskClass;
    }
    else if (*resolvedClass != diskClass)
    {
      return ResourceGovernor::VolumeClass::Unknown;
    }
  }
  return resolvedClass.value_or(ResourceGovernor::VolumeClass::Unknown);
}

[[nodiscard]] ResourceGovernor::VolumeClass classifyActiveVolume(
  const ActiveVolumeGuidRoot& activeVolume,
  const QVector<quint32>& physicalDiskNumbers,
  const qsizetype scopeIndex,
  const quint64 activeVolumeToken,
  const TopologyTraceContext& trace,
  const TopologyProbeContext& probe)
{
  trace.observe(
    ScanVolumePlan::TopologyAccessKind::ActiveVolumeClassification, scopeIndex, activeVolumeToken);
  if (!TopologyIoQuarantine::instance().available())
  {
    return ResourceGovernor::VolumeClass::Unknown;
  }
  std::optional<OperationHandleBudget::Lease> lease = acquireTopologyHandleLease(probe);
  if (!lease)
  {
    return ResourceGovernor::VolumeClass::Unknown;
  }
  if (probe.options.probeOverrideForTesting)
  {
    const ResourceGovernor::VolumeClass volumeClass = classifyStorageDeviceHandle(
      INVALID_HANDLE_VALUE,
      scopeIndex,
      activeVolumeToken,
      std::nullopt,
      probe,
      nullptr);
    if (volumeClass != ResourceGovernor::VolumeClass::Unknown)
    {
      return volumeClass;
    }
    // The override models the volume query only. Release its temporary
    // volume/event reservation before probing extent devices so the fallback
    // observes the same bounded ownership as production.
    lease.reset();
    return classifyResolvedPhysicalDrives(
      physicalDiskNumbers, scopeIndex, activeVolumeToken, probe);
  }

  ResourceGovernor::VolumeClass volumeClass = ResourceGovernor::VolumeClass::Unknown;
  {
    QString volumeRoot = activeVolume.nativeRoot();
    while (volumeRoot.endsWith(u'\\') || volumeRoot.endsWith(u'/'))
    {
      volumeRoot.chop(1);
    }
    const HANDLE volume = ::CreateFileW(
      reinterpret_cast<LPCWSTR>(volumeRoot.utf16()),
      0,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      nullptr,
      OPEN_EXISTING,
      FILE_FLAG_OVERLAPPED,
      nullptr);
    if (volume != INVALID_HANDLE_VALUE)
    {
      OperationHandleBudget::Lease volumeLease = lease->splitOff(1);
      if (volumeLease && *lease)
      {
        BudgetedVolumeHandle volumeGuard(volume, std::move(volumeLease));
        std::unique_ptr<PendingTopologyIo> operation = makePendingTopologyIo(std::move(*lease));
        if (operation)
        {
          volumeClass = classifyStorageDeviceHandle(
            volumeGuard.get(),
            scopeIndex,
            activeVolumeToken,
            std::nullopt,
            probe,
            &operation);
        }
      }
      else
      {
        static_cast<void>(::CloseHandle(volume));
      }
    }
  }
  if (volumeClass != ResourceGovernor::VolumeClass::Unknown)
  {
    return volumeClass;
  }
  lease.reset();
  return classifyResolvedPhysicalDrives(physicalDiskNumbers, scopeIndex, activeVolumeToken, probe);
}

[[nodiscard]] ScanVolumePlan::ResolvedScope resolveAuthorizedScope(
  const HANDLE handle,
  const bool locatorNetworkHint,
  const qsizetype scopeIndex,
  TopologyTraceContext& trace,
  const TopologyProbeContext& probe)
{
  ScanVolumePlan::ResolvedScope resolved;
  resolved.scopeIndex = scopeIndex;
  if (probe.stoppedOrExpired())
  {
    resolved.network = locatorNetworkHint;
    resolved.deviceKey = fallbackDeviceKey(resolved.network);
    resolved.volumeClass = resolved.network ? ResourceGovernor::VolumeClass::Network
                                            : ResourceGovernor::VolumeClass::Unknown;
    return resolved;
  }
  if (handle == nullptr || handle == INVALID_HANDLE_VALUE)
  {
    return resolved;
  }

  FILE_REMOTE_PROTOCOL_INFO remote{};
  QString share = uncShareRoot(finalNameForHandle(handle, VOLUME_NAME_DOS));
  trace.observe(ScanVolumePlan::TopologyAccessKind::HandleFinalDosName, scopeIndex);
  if (share.isEmpty())
  {
    share = uncShareRoot(finalNameForHandle(handle, VOLUME_NAME_NT));
    trace.observe(ScanVolumePlan::TopologyAccessKind::HandleFinalNtName, scopeIndex);
  }
  bool remoteProtocol = false;
  if (share.isEmpty())
  {
    trace.observe(ScanVolumePlan::TopologyAccessKind::HandleRemoteProtocol, scopeIndex);
    remoteProtocol =
      ::GetFileInformationByHandleEx(handle, FileRemoteProtocolInfo, &remote, sizeof(remote))
        != FALSE
      && remote.Protocol != 0;
  }
  // Handle metadata is authoritative when it identifies a share. If those
  // best-effort queries fail, an explicitly UNC authorized locator still must
  // fall back to the one-reader unknown-network bucket rather than being
  // misclassified as local. The locator hint is never used to coalesce share
  // identities; only a handle-derived final name can do that.
  resolved.network = !share.isEmpty() || remoteProtocol || locatorNetworkHint;
  if (resolved.network)
  {
    resolved.rootPath = share;
    resolved.deviceKey = share.isEmpty() ? fallbackDeviceKey(true)
                                         : ScanVolumePlan::networkDeviceKeyForFinalName(share);
    resolved.volumeClass = ResourceGovernor::VolumeClass::Network;
    return resolved;
  }

  const std::optional<ActiveVolumeGuidRoot> activeVolume =
    ActiveVolumeGuidRoot::fromHandleFinalName(finalNameForHandle(handle, VOLUME_NAME_GUID));
  const quint64 activeVolumeToken =
    trace.activeVolumeToken(activeVolume ? activeVolume->nativeRoot() : QString{});
  trace.observe(
    ScanVolumePlan::TopologyAccessKind::HandleFinalVolumeGuidName, scopeIndex, activeVolumeToken);
  if (!activeVolume)
  {
    resolved.deviceKey = fallbackDeviceKey(false);
    return resolved;
  }
  resolved.rootPath = activeVolume->nativeRoot();
  resolved.physicalIdentityAttempted = true;
  resolved.physicalDiskNumbers =
    diskExtentNumbers(*activeVolume, scopeIndex, activeVolumeToken, trace, probe);
  resolved.physicalIdentityResolved = !resolved.physicalDiskNumbers.isEmpty();
  if (!resolved.physicalIdentityResolved)
  {
    // Extent/identity failure is not evidence that two active local volumes
    // are independent. One conservative bucket prevents optimistic parallel
    // reads from accidentally targeting the same underlying device.
    resolved.deviceKey = fallbackDeviceKey(false);
    resolved.volumeClass = ResourceGovernor::VolumeClass::Unknown;
    return resolved;
  }
  resolved.deviceKey = QStringLiteral("win:active-volume:")
                       + QDir::fromNativeSeparators(activeVolume->nativeRoot()).toCaseFolded();
  resolved.volumeClass =
    classifyActiveVolume(
      *activeVolume,
      resolved.physicalDiskNumbers,
      scopeIndex,
      activeVolumeToken,
      trace,
      probe);
  return resolved;
}

struct ScopeTopologyTaskOutput final
{
  ScanVolumePlan::ResolvedScope resolved;
  QVector<ScanVolumePlan::TopologyAccess> accesses;
};

class ScopeTopologyTask final
{
public:
  ScopeTopologyTask(
    const bool locatorNetworkHint,
    const qsizetype scopeIndex,
    std::shared_ptr<OperationHandleBudget> handleBudget,
    ScanVolumePlan::TopologyProbeOptions options,
    const std::chrono::steady_clock::time_point deadline) noexcept
    : m_locatorNetworkHint(locatorNetworkHint)
    , m_scopeIndex(scopeIndex)
    , m_handleBudget(std::move(handleBudget))
    , m_options(std::move(options))
    , m_externalStopToken(m_options.stopToken)
    , m_deadline(deadline)
  {}

  ~ScopeTopologyTask() noexcept
  {
    if (m_worker.joinable())
    {
      m_worker.request_stop();
      static_cast<void>(::CancelSynchronousIo(m_worker.native_handle()));
      m_worker.join();
    }
    if (m_handle != nullptr && m_handle != INVALID_HANDLE_VALUE)
    {
      static_cast<void>(::CloseHandle(m_handle));
    }
    // m_handleLease is destroyed after the duplicated handle closes.
  }

  ScopeTopologyTask(const ScopeTopologyTask&) = delete;
  ScopeTopologyTask& operator=(const ScopeTopologyTask&) = delete;

  void adoptHandle(const HANDLE handle, OperationHandleBudget::Lease lease) noexcept
  {
    m_handle = handle;
    m_handleLease = std::move(lease);
  }

  void start()
  {
    if (m_options.simulateWorkerStartFailureForTesting)
    {
      throw std::bad_alloc();
    }
    m_worker = std::jthread([this](const std::stop_token workerStopToken) {
      ScanVolumePlan::ResolvedScope resolved;
      resolved.scopeIndex = m_scopeIndex;
      resolved.network = m_locatorNetworkHint;
      resolved.deviceKey = fallbackDeviceKey(m_locatorNetworkHint);
      resolved.volumeClass = m_locatorNetworkHint ? ResourceGovernor::VolumeClass::Network
                                                  : ResourceGovernor::VolumeClass::Unknown;
      QVector<ScanVolumePlan::TopologyAccess> accesses;
      try
      {
        ScanVolumePlan::TopologyProbeOptions workerOptions = m_options;
        workerOptions.stopToken = workerStopToken;
        const TopologyProbeContext probe{m_handleBudget, workerOptions, m_deadline};
        if (workerOptions.beforeSynchronousTopologyForTesting && !probe.stoppedOrExpired())
        {
          workerOptions.beforeSynchronousTopologyForTesting(
            ScanVolumePlan::TopologyProbeRequest{
              .kind = ScanVolumePlan::TopologyAccessKind::HandleFinalDosName,
              .scopeIndex = m_scopeIndex,
              .activeVolumeToken = 0,
              .stopToken = workerStopToken,
              .deadline = m_deadline,
            });
        }
        if (!probe.stoppedOrExpired())
        {
          const ScanVolumePlan::TopologyAccessObserver observer =
            [&accesses](const ScanVolumePlan::TopologyAccess& access) {
              accesses.push_back(access);
            };
          TopologyTraceContext trace(observer);
          resolved =
            resolveAuthorizedScope(m_handle, m_locatorNetworkHint, m_scopeIndex, trace, probe);
        }
      }
      catch (...)
      {
        // Topology is a performance hint. Any provider or testing-hook
        // exception degrades this scope to the conservative bucket.
      }

      // The duplicated authorized handle and its exact lease belong to this
      // isolated worker. Close the handle before releasing the lease and
      // before publishing completion. If a defective redirector stalls
      // CloseHandle, the caller will quarantine this entire task instead of
      // running provider cleanup on the scan thread.
      if (m_handle != nullptr && m_handle != INVALID_HANDLE_VALUE)
      {
        const HANDLE handle = std::exchange(m_handle, INVALID_HANDLE_VALUE);
        static_cast<void>(::CloseHandle(handle));
      }
      m_handleLease.release();
      {
        std::lock_guard lock(m_mutex);
        m_output = ScopeTopologyTaskOutput{std::move(resolved), std::move(accesses)};
        m_done.store(true, std::memory_order_release);
      }
      m_condition.notify_all();
    });
  }

  [[nodiscard]] bool waitUntil(const std::chrono::steady_clock::time_point deadline)
  {
    std::stop_callback stopCallback(m_externalStopToken, [this]() { m_condition.notify_all(); });
    std::unique_lock lock(m_mutex);
    m_condition.wait_until(lock, deadline, [this]() {
      return m_done.load(std::memory_order_acquire) || m_externalStopToken.stop_requested();
    });
    return m_done.load(std::memory_order_acquire);
  }

  [[nodiscard]] bool waitFor(const std::chrono::milliseconds duration)
  {
    std::unique_lock lock(m_mutex);
    m_condition.wait_for(
      lock, duration, [this]() { return m_done.load(std::memory_order_acquire); });
    return m_done.load(std::memory_order_acquire);
  }

  void cancel() noexcept
  {
    if (!m_worker.joinable())
    {
      return;
    }
    m_worker.request_stop();
    if (!::CancelSynchronousIo(m_worker.native_handle()))
    {
      const DWORD error = ::GetLastError();
      if (error != ERROR_NOT_FOUND)
      {
        qCWarning(diagnostics::scheduler).noquote()
          << QStringLiteral("topology metadata cancellation failed native_error=%1").arg(error);
      }
    }
    m_condition.notify_all();
  }

  [[nodiscard]] bool completed() const noexcept
  {
    return m_done.load(std::memory_order_acquire);
  }

  [[nodiscard]] bool failedStartForTesting() const noexcept
  {
    return m_startFailed.load(std::memory_order_acquire);
  }

  void markStartFailed() noexcept
  {
    m_startFailed.store(true, std::memory_order_release);
  }

  [[nodiscard]] bool retryFailedStartForCleanup() noexcept
  {
    if (
      !failedStartForTesting() || m_worker.joinable()
      || m_cleanupRetryAttempted.exchange(true, std::memory_order_acq_rel))
    {
      return false;
    }
    m_options.simulateWorkerStartFailureForTesting = false;
    m_startFailed.store(false, std::memory_order_release);
    try
    {
      start();
      return true;
    }
    catch (...)
    {
      m_startFailed.store(true, std::memory_order_release);
      return false;
    }
  }

  [[nodiscard]] ScopeTopologyTaskOutput takeOutput()
  {
    if (m_worker.joinable())
    {
      m_worker.join();
    }
    std::lock_guard lock(m_mutex);
    return std::move(*m_output);
  }

  void joinCompleted() noexcept
  {
    if (m_worker.joinable())
    {
      m_worker.join();
    }
  }

private:
  HANDLE m_handle = INVALID_HANDLE_VALUE;
  OperationHandleBudget::Lease m_handleLease;
  bool m_locatorNetworkHint = false;
  qsizetype m_scopeIndex = -1;
  std::shared_ptr<OperationHandleBudget> m_handleBudget;
  ScanVolumePlan::TopologyProbeOptions m_options;
  std::stop_token m_externalStopToken;
  std::chrono::steady_clock::time_point m_deadline;
  mutable std::mutex m_mutex;
  std::condition_variable m_condition;
  std::optional<ScopeTopologyTaskOutput> m_output;
  std::atomic_bool m_done{false};
  std::atomic_bool m_startFailed{false};
  std::atomic_bool m_cleanupRetryAttempted{false};
  std::jthread m_worker;
};

class ScopeTopologyTaskQuarantine final
{
public:
  class Reservation final
  {
  public:
    Reservation() = default;
    explicit Reservation(ScopeTopologyTaskQuarantine* owner) noexcept : m_owner(owner)
    {}
    ~Reservation() noexcept
    {
      if (m_owner != nullptr)
      {
        m_owner->finish();
      }
    }
    Reservation(const Reservation&) = delete;
    Reservation& operator=(const Reservation&) = delete;
    Reservation(Reservation&& other) noexcept : m_owner(std::exchange(other.m_owner, nullptr))
    {}
    Reservation& operator=(Reservation&&) = delete;

    [[nodiscard]] explicit operator bool() const noexcept
    {
      return m_owner != nullptr;
    }

    void quarantine(std::unique_ptr<ScopeTopologyTask> task) noexcept
    {
      if (m_owner == nullptr || !task)
      {
        return;
      }
      ScopeTopologyTaskQuarantine* const owner = std::exchange(m_owner, nullptr);
      owner->quarantineTask(std::move(task));
    }

  private:
    ScopeTopologyTaskQuarantine* m_owner = nullptr;
  };

  [[nodiscard]] static ScopeTopologyTaskQuarantine& instance() noexcept
  {
    // A provider that ignores CancelSynchronousIo must not extend scan
    // cancellation or leave a duplicated handle without its exact lease.
    // Retain at most one self-contained worker until it genuinely completes;
    // the process then owns the pathological final cleanup.
    static auto* registry = []() noexcept {
      ScopeTopologyTaskQuarantine* const allocated = new (std::nothrow) ScopeTopologyTaskQuarantine;
      if (allocated == nullptr)
      {
        std::terminate();
      }
      return allocated;
    }();
    return *registry;
  }

  [[nodiscard]] Reservation tryBegin() noexcept
  {
    std::scoped_lock lock(m_mutex);
    reapCompletedLocked(true);
    if (m_inFlight || m_quarantined)
    {
      return {};
    }
    m_inFlight = true;
    return Reservation(this);
  }

  [[nodiscard]] std::pair<std::uint32_t, qsizetype> telemetry() noexcept
  {
    std::scoped_lock lock(m_mutex);
    reapCompletedLocked();
    return {
      m_quarantined ? 1U : 0U,
      m_quarantined ? 1 : 0,
    };
  }

  [[nodiscard]] bool releaseFailedStartForTesting() noexcept
  {
    std::scoped_lock lock(m_mutex);
    reapCompletedLocked();
    return m_quarantined && m_quarantined->failedStartForTesting()
           && m_quarantined->retryFailedStartForCleanup();
  }

private:
  void finish() noexcept
  {
    std::scoped_lock lock(m_mutex);
    m_inFlight = false;
  }

  void quarantineTask(std::unique_ptr<ScopeTopologyTask> task) noexcept
  {
    std::scoped_lock lock(m_mutex);
    m_quarantined = std::move(task);
    m_inFlight = false;
  }

  void reapCompletedLocked(const bool retryFailedStart = false) noexcept
  {
    if (retryFailedStart && m_quarantined && m_quarantined->failedStartForTesting())
    {
      // A later topology-plan attempt owns the retry trigger. The task keeps
      // its duplicated scope handle and exact lease while a cleanup-only
      // worker closes them; the caller neither closes nor joins provider
      // state. A repeated native thread-start failure consumes the single
      // retry and leaves the one capped quarantine conservative.
      static_cast<void>(m_quarantined->retryFailedStartForCleanup());
    }
    if (m_quarantined && m_quarantined->completed())
    {
      m_quarantined->joinCompleted();
      m_quarantined.reset();
    }
  }

  std::mutex m_mutex;
  bool m_inFlight = false;
  std::unique_ptr<ScopeTopologyTask> m_quarantined;
};

[[nodiscard]] ScanVolumePlan::ResolvedScope resolveAuthorizedScopeBounded(
  const AuthorizedScope& scope,
  const qsizetype scopeIndex,
  TopologyTraceContext& trace,
  const TopologyProbeContext& probe)
{
  const bool locatorNetworkHint = scope.normalizedLocator().isNetwork();
  const auto conservative = [&]() {
    ScanVolumePlan::ResolvedScope resolved;
    resolved.scopeIndex = scopeIndex;
    resolved.network = locatorNetworkHint;
    resolved.deviceKey = fallbackDeviceKey(locatorNetworkHint);
    resolved.volumeClass = locatorNetworkHint ? ResourceGovernor::VolumeClass::Network
                                              : ResourceGovernor::VolumeClass::Unknown;
    return resolved;
  };
  trace.observe(ScanVolumePlan::TopologyAccessKind::AuthorizedScopeHandle, scopeIndex);
  if (
    !probe.handleBudget || probe.stoppedOrExpired()
    || !TopologyIoQuarantine::instance().available())
  {
    return conservative();
  }

  ScopeTopologyTaskQuarantine::Reservation reservation =
    ScopeTopologyTaskQuarantine::instance().tryBegin();
  if (!reservation)
  {
    return conservative();
  }
  OperationHandleBudget::AcquireResult admission = probe.handleBudget->tryAcquire(1);
  if (!admission)
  {
    return conservative();
  }

  std::unique_ptr<ScopeTopologyTask> task;
  try
  {
    task = std::make_unique<ScopeTopologyTask>(
      locatorNetworkHint, scopeIndex, probe.handleBudget, probe.options, probe.deadline);
  }
  catch (...)
  {
    return conservative();
  }

  static_assert(sizeof(HANDLE) == sizeof(NativeFileHandle::native_handle_type));
  const HANDLE sourceHandle = std::bit_cast<HANDLE>(scope.openedScope().handle.get());
  HANDLE duplicatedHandle = INVALID_HANDLE_VALUE;
  if (
    sourceHandle == nullptr || sourceHandle == INVALID_HANDLE_VALUE
    || !::DuplicateHandle(
      ::GetCurrentProcess(),
      sourceHandle,
      ::GetCurrentProcess(),
      &duplicatedHandle,
      0,
      FALSE,
      DUPLICATE_SAME_ACCESS))
  {
    return conservative();
  }
  task->adoptHandle(duplicatedHandle, std::move(admission.lease));
  try
  {
    task->start();
  }
  catch (...)
  {
    task->markStartFailed();
    // The task already owns both the duplicated provider handle and its exact
    // lease. Retain that ownership in the one bounded process-lifetime slot;
    // destroying it here would run CloseHandle on the scan caller.
    reservation.quarantine(std::move(task));
    return conservative();
  }

  if (!task->waitUntil(probe.deadline))
  {
    task->cancel();
    if (!task->waitFor(std::chrono::milliseconds{25}))
    {
      reservation.quarantine(std::move(task));
      return conservative();
    }
  }
  if (
    probe.options.stopToken.stop_requested() || std::chrono::steady_clock::now() >= probe.deadline)
  {
    return conservative();
  }

  ScopeTopologyTaskOutput output = task->takeOutput();
  const quint64 activeVolumeToken =
    trace.activeVolumeToken(output.resolved.network ? QString{} : output.resolved.rootPath);
  for (const ScanVolumePlan::TopologyAccess& access : std::as_const(output.accesses))
  {
    trace.observe(
      access.kind, access.scopeIndex, access.activeVolumeToken == 0 ? 0 : activeVolumeToken);
  }
  return std::move(output.resolved);
}

#else

[[nodiscard]] ScanVolumePlan::ResolvedScope resolveAuthorizedScopeBounded(
  const AuthorizedScope&,
  const qsizetype scopeIndex,
  TopologyTraceContext&,
  const TopologyProbeContext&)
{
  ScanVolumePlan::ResolvedScope resolved;
  resolved.scopeIndex = scopeIndex;
  resolved.deviceKey = fallbackDeviceKey(false);
  return resolved;
}

#endif

void invokeCancellation(WorkScheduler::CancelTask& callback) noexcept
{
  if (!callback)
  {
    return;
  }
  try
  {
    callback();
  }
  catch (...)
  {
    // Cancellation callbacks are best-effort at this noexcept boundary. A
    // throwing callback cannot be retried safely and must not stop shutdown.
    return;
  }
}

class LiveWorkerCounter final
{
public:
  explicit LiveWorkerCounter(std::shared_ptr<std::atomic_int> counter) noexcept
    : m_counter(std::move(counter))
  {
    if (m_counter)
    {
      m_counter->fetch_add(1, std::memory_order_acq_rel);
    }
  }

  ~LiveWorkerCounter() noexcept
  {
    if (m_counter)
    {
      m_counter->fetch_sub(1, std::memory_order_acq_rel);
    }
  }

  LiveWorkerCounter(const LiveWorkerCounter&) = delete;
  LiveWorkerCounter& operator=(const LiveWorkerCounter&) = delete;

private:
  std::shared_ptr<std::atomic_int> m_counter;
};

thread_local const void* activeWorkSchedulerState = nullptr;

class ActiveWorkSchedulerWorker final
{
public:
  explicit ActiveWorkSchedulerWorker(const void* state) noexcept
    : m_previous(std::exchange(activeWorkSchedulerState, state))
  {}

  ~ActiveWorkSchedulerWorker() noexcept
  {
    activeWorkSchedulerState = m_previous;
  }

  ActiveWorkSchedulerWorker(const ActiveWorkSchedulerWorker&) = delete;
  ActiveWorkSchedulerWorker& operator=(const ActiveWorkSchedulerWorker&) = delete;

private:
  const void* m_previous = nullptr;
};

struct DeferredWorkerJoin final
{
  std::vector<std::jthread> workers;
  std::shared_ptr<void> context;
  void (*publish)(const std::shared_ptr<void>&) noexcept = nullptr;
};

// A scheduler destroyed by one of its own workers cannot synchronously join
// that worker. This one process-lifetime, join-only owner accepts the complete
// worker-handle set and performs the same barrier without retaining an edge
// back from State. It is initialized before any scheduler worker is launched,
// so self-close never has to create a thread or allocate queue storage.
class WorkerJoinReaper final
{
public:
  WorkerJoinReaper() : m_worker([this](const std::stop_token&) { run(); })
  {}

  ~WorkerJoinReaper() noexcept
  {
    {
      std::lock_guard lock(m_mutex);
      m_stopping = true;
    }
    m_ready.notify_one();
    if (m_worker.joinable())
    {
      m_worker.join();
    }
  }

  WorkerJoinReaper(const WorkerJoinReaper&) = delete;
  WorkerJoinReaper& operator=(const WorkerJoinReaper&) = delete;

  void submit(DeferredWorkerJoin request) noexcept
  {
    std::unique_lock lock(m_mutex);
    m_space.wait(lock, [this]() { return m_count < Capacity; });
    m_requests[m_tail].emplace(std::move(request));
    m_tail = (m_tail + 1U) % Capacity;
    ++m_count;
    lock.unlock();
    m_ready.notify_one();
  }

private:
  static constexpr std::size_t Capacity = 16;

  void run() noexcept
  {
    while (true)
    {
      DeferredWorkerJoin request;
      {
        std::unique_lock lock(m_mutex);
        m_ready.wait(lock, [this]() { return m_stopping || m_count != 0; });
        if (m_count == 0 && m_stopping)
        {
          return;
        }
        request = std::move(*m_requests[m_head]);
        m_requests[m_head].reset();
        m_head = (m_head + 1U) % Capacity;
        --m_count;
      }
      m_space.notify_one();
      for (std::jthread& worker : request.workers)
      {
        if (worker.joinable())
        {
          worker.join();
        }
      }
      if (request.publish != nullptr)
      {
        request.publish(request.context);
      }
    }
  }

  std::mutex m_mutex;
  std::condition_variable m_ready;
  std::condition_variable m_space;
  std::array<std::optional<DeferredWorkerJoin>, Capacity> m_requests;
  std::size_t m_head = 0;
  std::size_t m_tail = 0;
  std::size_t m_count = 0;
  bool m_stopping = false;
  std::jthread m_worker;
};

[[nodiscard]] WorkerJoinReaper& workerJoinReaper()
{
  static WorkerJoinReaper reaper;
  return reaper;
}

}  // namespace

ScanVolumePlan::TopologyProbeQuarantineTelemetry
  ScanVolumePlan::topologyProbeQuarantineTelemetryForTesting() noexcept
{
#ifdef Q_OS_WIN
  TopologyProbeQuarantineTelemetry telemetry = TopologyIoQuarantine::instance().telemetry();
  const auto [workers, handles] = ScopeTopologyTaskQuarantine::instance().telemetry();
  telemetry.quarantinedSynchronousWorkers = workers;
  telemetry.retainedScopeHandles = handles;
  return telemetry;
#else
  return {};
#endif
}

bool ScanVolumePlan::releaseSyntheticTopologyProbeQuarantineForTesting() noexcept
{
#ifdef Q_OS_WIN
  return TopologyIoQuarantine::instance().releaseSynthetic();
#else
  return false;
#endif
}

bool ScanVolumePlan::releaseFailedTopologyWorkerQuarantineForTesting() noexcept
{
#ifdef Q_OS_WIN
  return ScopeTopologyTaskQuarantine::instance().releaseFailedStartForTesting();
#else
  return false;
#endif
}

QString ScanVolumePlan::networkDeviceKeyForFinalName(const QString& finalName)
{
#ifdef Q_OS_WIN
  const QString share = uncShareRoot(finalName);
  return share.isEmpty()
           ? QString{}
           : QStringLiteral("win:share:") + QDir::fromNativeSeparators(share).toCaseFolded();
#else
  static_cast<void>(finalName);
  return {};
#endif
}

ScanVolumePlan ScanVolumePlan::fromAuthorization(const ScopeAuthorizationSnapshot& authorization)
{
  return fromAuthorization(authorization, TopologyAccessObserver{}, TopologyProbeOptions{});
}

ScanVolumePlan ScanVolumePlan::fromAuthorization(
  const ScopeAuthorizationSnapshot& authorization,
  const TopologyAccessObserver& topologyAccessObserver)
{
  return fromAuthorization(authorization, topologyAccessObserver, TopologyProbeOptions{});
}

ScanVolumePlan ScanVolumePlan::fromAuthorization(
  const ScopeAuthorizationSnapshot& authorization,
  const TopologyAccessObserver& topologyAccessObserver,
  const TopologyProbeOptions& topologyProbeOptions)
{
  QVector<ResolvedScope> resolved;
  TopologyTraceContext topologyTrace(topologyAccessObserver);
  const std::chrono::milliseconds boundedTimeout = std::clamp(
    topologyProbeOptions.totalTimeout,
    std::chrono::milliseconds{0},
    std::chrono::milliseconds{2'000});
  const TopologyProbeContext topologyProbe{
    authorization.handleBudget(),
    topologyProbeOptions,
    std::chrono::steady_clock::now() + boundedTimeout,
  };
  const auto& scopes = authorization.authorizedScopes();
  resolved.reserve(static_cast<qsizetype>(scopes.size()));
  for (std::size_t index = 0; index < scopes.size(); ++index)
  {
    if (scopes[index].kind() == PersistedScopeKind::Included)
    {
      const auto scopeStarted = std::chrono::steady_clock::now();
      ResolvedScope scope = resolveAuthorizedScopeBounded(
        scopes[index], static_cast<qsizetype>(index), topologyTrace, topologyProbe);
      const qint64 elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - scopeStarted)
                                 .count();
      qCInfo(diagnostics::scheduler).noquote()
        << QStringLiteral(
             "topology_scope ordinal=%1 elapsed_ms=%2 class=%3 "
             "physical_identity_attempted=%4 physical_identity_resolved=%5 extent_count=%6")
             .arg(index)
             .arg(elapsedMs)
             .arg(volumeClassName(scope.volumeClass))
             .arg(scope.physicalIdentityAttempted ? 1 : 0)
             .arg(scope.physicalIdentityResolved ? 1 : 0)
             .arg(scope.physicalDiskNumbers.size());
      resolved.push_back(std::move(scope));
    }
  }
  return fromResolvedScopes(resolved);
}

ScanVolumePlan ScanVolumePlan::fromResolvedScopes(const QVector<ResolvedScope>& scopes)
{
  ScanVolumePlan plan;
  // Extent sets can overlap without being identical (for example a spanned
  // active volume and a partition on one of its disks). Build transitive
  // components so every overlap shares one conservative reader/memory budget.
  QVector<qsizetype> parents(scopes.size());
  for (qsizetype index = 0; index < parents.size(); ++index)
  {
    parents[index] = index;
  }
  const auto findRoot = [&](qsizetype index) {
    while (parents[index] != index)
    {
      parents[index] = parents[parents[index]];
      index = parents[index];
    }
    return index;
  };
  const auto mergeRoots = [&](const qsizetype left, const qsizetype right) {
    const qsizetype leftRoot = findRoot(left);
    const qsizetype rightRoot = findRoot(right);
    if (leftRoot != rightRoot)
    {
      parents[rightRoot] = leftRoot;
    }
  };
  QHash<quint32, qsizetype> ownerByPhysicalDisk;
  for (qsizetype index = 0; index < scopes.size(); ++index)
  {
    const ResolvedScope& scope = scopes.at(index);
    if (
      scope.network || !scope.physicalIdentityAttempted || !scope.physicalIdentityResolved
      || scope.physicalDiskNumbers.isEmpty())
    {
      continue;
    }
    for (const quint32 disk : scope.physicalDiskNumbers)
    {
      const auto owner = ownerByPhysicalDisk.constFind(disk);
      if (owner == ownerByPhysicalDisk.cend())
      {
        ownerByPhysicalDisk.insert(disk, index);
      }
      else
      {
        mergeRoots(index, owner.value());
      }
    }
  }

  QHash<qsizetype, QVector<quint32>> disksByComponent;
  std::set<qsizetype> unknownClassificationComponents;
  for (qsizetype index = 0; index < scopes.size(); ++index)
  {
    const ResolvedScope& scope = scopes.at(index);
    if (
      scope.network || !scope.physicalIdentityAttempted || !scope.physicalIdentityResolved
      || scope.physicalDiskNumbers.isEmpty())
    {
      continue;
    }
    const qsizetype component = findRoot(index);
    QVector<quint32>& disks = disksByComponent[component];
    disks += scope.physicalDiskNumbers;
    if (scope.volumeClass == ResourceGovernor::VolumeClass::Unknown)
    {
      unknownClassificationComponents.insert(component);
    }
  }
  QHash<qsizetype, QString> keyByComponent;
  for (auto iterator = disksByComponent.begin(); iterator != disksByComponent.end(); ++iterator)
  {
    QVector<quint32>& disks = iterator.value();
    std::sort(disks.begin(), disks.end());
    disks.erase(std::unique(disks.begin(), disks.end()), disks.end());
    QString key = QStringLiteral("win:active-disks:");
    for (const quint32 disk : std::as_const(disks))
    {
      if (!key.endsWith(u':'))
      {
        key += u',';
      }
      key += QString::number(disk);
    }
    keyByComponent.insert(iterator.key(), key);
  }

  QHash<QString, qsizetype> deviceIndexes;
  for (qsizetype scopePosition = 0; scopePosition < scopes.size(); ++scopePosition)
  {
    const ResolvedScope& scope = scopes.at(scopePosition);
    if (scope.scopeIndex < 0 || plan.m_scopeToDevice.contains(scope.scopeIndex))
    {
      continue;
    }
    const bool network =
      scope.network || scope.volumeClass == ResourceGovernor::VolumeClass::Network;
    QString key;
    const bool unknownClassification =
      !network && scope.physicalIdentityAttempted && scope.physicalIdentityResolved
      && !scope.physicalDiskNumbers.isEmpty()
      && unknownClassificationComponents.contains(findRoot(scopePosition));
    if (unknownClassification)
    {
      // A resolved physical identity does not make a failed storage
      // classification safe to parallelize. Collapse the whole connected
      // extent component, plus every other unclassified local component, into
      // the one-reader conservative local bucket.
      key = fallbackDeviceKey(false);
    }
    else if (!network && scope.physicalIdentityAttempted)
    {
      key = scope.physicalIdentityResolved && !scope.physicalDiskNumbers.isEmpty()
              ? keyByComponent.value(findRoot(scopePosition))
              : fallbackDeviceKey(false);
    }
    else
    {
      key = canonicalDeviceKey(scope.deviceKey);
    }
    if (key.isEmpty())
    {
      key = fallbackDeviceKey(network);
    }
    const ResourceGovernor::VolumeClass scopeVolumeClass =
      key == fallbackDeviceKey(false)
        ? ResourceGovernor::VolumeClass::Unknown
        : (network ? ResourceGovernor::VolumeClass::Network : scope.volumeClass);
    qsizetype deviceIndex = deviceIndexes.value(key, -1);
    if (deviceIndex < 0)
    {
      deviceIndex = plan.m_devices.size();
      Device device;
      device.slot = deviceIndex;
      device.volume.key = key;
      device.volume.rootPath =
        key.startsWith(QStringLiteral("scheduler:unknown")) ? QString{} : scope.rootPath;
      device.volume.volumeClass = scopeVolumeClass;
      plan.m_devices.push_back(std::move(device));
      deviceIndexes.insert(key, deviceIndex);
    }
    else
    {
      Device& device = plan.m_devices[deviceIndex];
      device.volume.volumeClass =
        conservativeMergedVolumeClass(device.volume.volumeClass, scopeVolumeClass);
    }
    plan.m_devices[deviceIndex].scopeIndexes.push_back(scope.scopeIndex);
    plan.m_scopeToDevice.insert(scope.scopeIndex, deviceIndex);
  }
  return plan;
}

QString ScanVolumePlan::deviceKeyForScope(const qsizetype scopeIndex) const
{
  const qsizetype slot = deviceSlotForScope(scopeIndex);
  return slot >= 0 && slot < m_devices.size() ? m_devices.at(slot).volume.key : QString{};
}

qsizetype ScanVolumePlan::deviceSlotForScope(const qsizetype scopeIndex) const noexcept
{
  return m_scopeToDevice.value(scopeIndex, -1);
}

struct WorkScheduler::State final : std::enable_shared_from_this<WorkScheduler::State>
{
  struct TaskNode final
  {
    using StopWakeCallback = std::stop_callback<std::function<void()>>;

    TaskRequest request;
    ResumableTask task;
    CancelTask onCancelled;
    std::unique_ptr<StopWakeCallback> wakeOnStop;
    std::uint64_t enqueueDispatch = 0;
    std::uint64_t cancellationGeneration = 0;
    std::uint64_t groupCancellationGeneration = 0;
  };

  struct ScopeQueue final
  {
    ScopeQueue() = default;
    explicit ScopeQueue(const qsizetype index) : scopeIndex(index)
    {}
    ScopeQueue(const ScopeQueue&) = delete;
    ScopeQueue& operator=(const ScopeQueue&) = delete;
    ScopeQueue(ScopeQueue&&) noexcept = default;
    ScopeQueue& operator=(ScopeQueue&&) noexcept = default;

    qsizetype scopeIndex = -1;
    std::deque<std::unique_ptr<TaskNode>> tasks;
  };

  struct DeviceQueue final
  {
    struct MetadataSample final
    {
      std::chrono::steady_clock::time_point startedAt;
      std::chrono::steady_clock::time_point completedAt;
    };

    DeviceQueue() = default;
    DeviceQueue(const DeviceQueue&) = delete;
    DeviceQueue& operator=(const DeviceQueue&) = delete;
    DeviceQueue(DeviceQueue&&) noexcept = default;
    DeviceQueue& operator=(DeviceQueue&&) noexcept = default;

    ScanVolumePlan::Device device;
    std::vector<ScopeQueue> scopes;
    std::size_t scopeCursor = 0;
    std::int64_t deficit = 0;
    std::uint64_t queuedTasks = 0;
    std::uint64_t activeTasks = 0;
    std::uint64_t queuedDescriptorCount = 0;
    std::uint64_t activeDescriptorCount = 0;
    std::uint64_t externalDescriptorCount = 0;
    std::uint64_t queuedDescriptorBytes = 0;
    std::uint64_t activeDescriptorBytes = 0;
    std::uint64_t externalDescriptorBytes = 0;
    std::uint64_t activeOutstandingReadBufferBytes = 0;
    std::multiset<std::uint64_t> readBufferReservations;
    std::uint64_t lastLoggedReadSampleCount = 0;
    std::uint64_t lastLoggedReadBytes = 0;
    std::chrono::steady_clock::time_point lastLoggedReadCompletedAt{};
    std::uint32_t lastLoggedReaderLimit = 0;
    std::uint32_t metadataValidationLimit = 1;
    std::uint32_t metadataValidationMaximum = 2;
    std::uint32_t metadataValidationBestLimit = 1;
    // Lower, previously proven limit used when an already-promoted setting
    // regresses later in the same operation.  It is distinct from the best
    // limit: the best value is retained for future re-trials, while the
    // fallback keeps current admission conservative.
    std::uint32_t metadataValidationFallbackLimit = 1;
    std::uint32_t activeMetadataValidations = 0;
    std::uint64_t queuedMetadataValidations = 0;
    std::uint64_t completedMetadataValidations = 0;
    std::uint64_t metadataEvaluationCount = 0;
    std::uint64_t metadataTrialRetryAfterCompletion = 0;
    std::uint64_t metadataWindowSaturatedSampleCount = 0;
    std::uint64_t metadataWindowSampleCount = 0;
    // Raw occupancy accounting is deliberately independent of the adaptive
    // saturation window.  The latter describes admission pressure; these
    // counters describe actual validator ownership and configured capacity
    // while metadata work was present.
    std::uint64_t metadataValidatorBusyNanoseconds = 0;
    std::uint64_t metadataValidatorCapacityNanoseconds = 0;
    std::uint64_t metadataWorkAvailableNanoseconds = 0;
    // Queue-nonempty demand evidence.  These counters intentionally exclude
    // active-only intervals so consumers can form a conditional utilization
    // denominator without inferring demand from worker occupancy.
    std::uint64_t metadataQueuedDemandNanoseconds = 0;
    std::uint64_t metadataQueuedDemandBusyNanoseconds = 0;
    std::uint64_t metadataQueuedDemandCapacityNanoseconds = 0;
    std::chrono::steady_clock::time_point metadataActivityUpdatedAt{};
    bool metadataActivityClockInitialized = false;
    // Failed/cancelled/yielded tasks invalidate the whole window. Ordinary
    // producer gaps are measured by the saturation ratio instead: a mostly
    // busy device remains useful evidence while a sparse tail cannot adapt.
    bool metadataWindowHardContaminated = false;
    std::optional<std::chrono::steady_clock::time_point> metadataWindowStartedAt;
    std::optional<std::chrono::steady_clock::time_point> metadataWindowCompletedAt;
    std::uint32_t metadataSaturatedWindowCount = 0;
    std::uint32_t metadataRegressionWindowCount = 0;
    bool metadataIncreaseTrial = false;
    std::uint32_t metadataTrialPreviousLimit = 0;
    std::uint64_t metadataTrialStartCompletion = 0;
    std::uint32_t metadataTrialWindowCount = 0;
    std::uint32_t metadataTrialGoodWindowCount = 0;
    std::uint32_t metadataTrialBadWindowCount = 0;
    std::uint64_t metadataTrialBaselineThroughput = 0;
    std::uint64_t metadataTrialBaselineP95Nanoseconds = 0;
    std::uint64_t metadataBestThroughput = 0;
    std::uint64_t metadataBestP95Nanoseconds = 0;
    std::uint64_t latestMetadataThroughputPerSecond = 0;
    std::uint64_t latestMetadataP95Nanoseconds = 0;
    std::uint32_t latestMetadataSaturationPermille = 0;
    bool metadataPathological = false;
    QString metadataDecisionReason = QStringLiteral("awaiting validation samples");
    WorkScheduler::MetadataDispatchBlocker metadataDispatchBlocker =
      WorkScheduler::MetadataDispatchBlocker::None;
    WorkScheduler::MetadataDispatchBlocker metadataLastDispatchBlocker =
      WorkScheduler::MetadataDispatchBlocker::None;
    std::uint64_t metadataDispatchBlockCount = 0;
    std::uint64_t metadataDispatchBlockedNanoseconds = 0;
    std::optional<std::chrono::steady_clock::time_point> metadataDispatchBlockedSince;
    std::optional<std::chrono::steady_clock::time_point> metadataSuspectSince;
    std::deque<MetadataSample> metadataSamples;
  };

  struct RunningTask final
  {
    std::unique_ptr<TaskNode> node;
    ResourceGovernor::Permit permit;
    std::size_t deviceIndex = 0;
    std::chrono::steady_clock::time_point startedAt;
  };

  explicit State(Config requested) : config(requested)
  {
    if (config.workerCount == 0)
    {
      config.workerCount =
        WorkScheduler::workerCountForHardwareConcurrency(config.hardwareConcurrency);
    }
    config.workerCount = std::clamp(config.workerCount, 1U, 16U);
    if (config.descriptorLimit == 0)
    {
      config.descriptorLimit = WorkScheduler::descriptorLimitForWorkers(config.workerCount);
    }
    config.descriptorLimit = std::clamp<std::size_t>(config.descriptorLimit, 1U, 8192U);
    config.queuedDescriptorBytesLimit =
      std::min(config.queuedDescriptorBytesLimit, WorkScheduler::GlobalQueuedDescriptorBytes);
    governor = std::make_shared<ResourceGovernor>(config.governorLimits);
    config.governorLimits = governor->limits();
  }

  [[nodiscard]] std::chrono::steady_clock::time_point nowLocked() const noexcept
  {
    return config.nowForTesting ? config.nowForTesting() : std::chrono::steady_clock::now();
  }

  [[nodiscard]] static bool metadataWorkAvailableLocked(const DeviceQueue& device) noexcept
  {
    return device.activeMetadataValidations != 0 || device.queuedMetadataValidations != 0;
  }

  [[nodiscard]] static std::uint64_t elapsedNanoseconds(
    const std::chrono::steady_clock::time_point now,
    const std::chrono::steady_clock::time_point previous) noexcept
  {
    if (now <= previous)
    {
      return 0;
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(now - previous);
    return elapsed.count() <= 0 ? 0 : static_cast<std::uint64_t>(elapsed.count());
  }

  void accountMetadataActivityLocked(
    DeviceQueue& device, const std::chrono::steady_clock::time_point now) noexcept
  {
    if (!device.metadataActivityClockInitialized)
    {
      device.metadataActivityUpdatedAt = now;
      device.metadataActivityClockInitialized = true;
      return;
    }
    // A testing clock may deliberately deliver an out-of-order sample, and
    // a real completion can be observed after a newer telemetry transition
    // has already advanced the timestamp.  Never rewind the accounting
    // boundary: doing so would charge the next interval twice.
    if (now <= device.metadataActivityUpdatedAt)
    {
      return;
    }
    const std::uint64_t elapsed = elapsedNanoseconds(now, device.metadataActivityUpdatedAt);
    if (elapsed != 0 && metadataWorkAvailableLocked(device))
    {
      device.metadataValidatorBusyNanoseconds = saturatingAdd(
        device.metadataValidatorBusyNanoseconds,
        saturatingMultiply(elapsed, device.activeMetadataValidations));
      device.metadataValidatorCapacityNanoseconds = saturatingAdd(
        device.metadataValidatorCapacityNanoseconds,
        saturatingMultiply(elapsed, device.metadataValidationLimit));
      device.metadataWorkAvailableNanoseconds = saturatingAdd(
        device.metadataWorkAvailableNanoseconds, elapsed);
    }
    if (elapsed != 0 && device.queuedMetadataValidations != 0)
    {
      device.metadataQueuedDemandNanoseconds = saturatingAdd(
        device.metadataQueuedDemandNanoseconds, elapsed);
      device.metadataQueuedDemandBusyNanoseconds = saturatingAdd(
        device.metadataQueuedDemandBusyNanoseconds,
        saturatingMultiply(elapsed, device.activeMetadataValidations));
      device.metadataQueuedDemandCapacityNanoseconds = saturatingAdd(
        device.metadataQueuedDemandCapacityNanoseconds,
        saturatingMultiply(elapsed, device.metadataValidationLimit));
    }
    device.metadataActivityUpdatedAt = now;
  }

  void accountMetadataActivityLocked(const std::chrono::steady_clock::time_point now) noexcept
  {
    if (!metadataActivityClockInitialized)
    {
      metadataActivityUpdatedAt = now;
      metadataActivityClockInitialized = true;
      return;
    }
    if (now <= metadataActivityUpdatedAt)
    {
      return;
    }
    const std::uint64_t elapsed = elapsedNanoseconds(now, metadataActivityUpdatedAt);
    if (elapsed != 0 && (activeMetadataValidations != 0 || queuedMetadataValidations != 0))
    {
      metadataValidatorBusyNanoseconds = saturatingAdd(
        metadataValidatorBusyNanoseconds,
        saturatingMultiply(elapsed, activeMetadataValidations));
      metadataValidatorCapacityNanoseconds = saturatingAdd(
        metadataValidatorCapacityNanoseconds,
        saturatingMultiply(
          elapsed,
          std::min<std::uint64_t>(metadataValidationCapacity, config.workerCount)));
      metadataWorkAvailableNanoseconds = saturatingAdd(
        metadataWorkAvailableNanoseconds, elapsed);
    }
    metadataActivityUpdatedAt = now;
  }

  void finishMetadataDispatchBlockerIntervalLocked(
    DeviceQueue& device, const std::chrono::steady_clock::time_point now) noexcept
  {
    if (device.metadataDispatchBlocker == WorkScheduler::MetadataDispatchBlocker::None)
    {
      device.metadataDispatchBlockedSince.reset();
      return;
    }
    if (device.metadataDispatchBlockedSince.has_value())
    {
      device.metadataDispatchBlockedNanoseconds = saturatingAdd(
        device.metadataDispatchBlockedNanoseconds,
        elapsedNanoseconds(now, *device.metadataDispatchBlockedSince));
    }
    device.metadataDispatchBlockedSince.reset();
  }

  void clearMetadataDispatchBlockerLocked(
    DeviceQueue& device, const std::chrono::steady_clock::time_point now) noexcept
  {
    if (device.metadataDispatchBlocker == WorkScheduler::MetadataDispatchBlocker::None)
    {
      return;
    }
    finishMetadataDispatchBlockerIntervalLocked(device, now);
    device.metadataDispatchBlocker = WorkScheduler::MetadataDispatchBlocker::None;
  }

  void recordMetadataDispatchBlockerLocked(
    DeviceQueue& device,
    const WorkScheduler::MetadataDispatchBlocker blocker,
    const std::chrono::steady_clock::time_point now) noexcept
  {
    if (blocker == WorkScheduler::MetadataDispatchBlocker::None)
    {
      clearMetadataDispatchBlockerLocked(device, now);
      return;
    }
    if (device.metadataDispatchBlocker == blocker)
    {
      if (!device.metadataDispatchBlockedSince.has_value())
      {
        device.metadataDispatchBlockedSince = now;
      }
      return;
    }
    finishMetadataDispatchBlockerIntervalLocked(device, now);
    device.metadataDispatchBlocker = blocker;
    device.metadataLastDispatchBlocker = blocker;
    device.metadataDispatchBlockCount = saturatingAdd(
      device.metadataDispatchBlockCount, std::uint64_t{1});
    device.metadataDispatchBlockedSince = now;
  }

  void refreshMetadataDispatchBlockerLocked(
    DeviceQueue& device, const std::chrono::steady_clock::time_point now) noexcept
  {
    if (device.queuedMetadataValidations == 0)
    {
      clearMetadataDispatchBlockerLocked(device, now);
      return;
    }
    if (device.activeMetadataValidations >= device.metadataValidationLimit)
    {
      recordMetadataDispatchBlockerLocked(
        device, WorkScheduler::MetadataDispatchBlocker::MetadataValidationLimit, now);
      return;
    }
    // A lower active count only proves that the per-device validator limit is
    // no longer the immediate gate.  It does not prove that a queued metadata
    // task can pass the last resource admission attempt: global/device bytes,
    // a reader permit, volume admission, and FIFO ordering can still be the
    // blocker.  Keep that evidence until a later metadata dispatch succeeds
    // (or the queue drains) instead of reporting a runnable lane prematurely.
    // The successful metadata-dispatch path clears the marker immediately
    // before refreshing the limit-derived state.
    if (device.metadataDispatchBlocker ==
        WorkScheduler::MetadataDispatchBlocker::MetadataValidationLimit)
    {
      clearMetadataDispatchBlockerLocked(device, now);
    }
  }

  void beginMetadataTransitionLocked(
    DeviceQueue& device, const std::chrono::steady_clock::time_point now) noexcept
  {
    accountMetadataActivityLocked(device, now);
    accountMetadataActivityLocked(now);
  }

  void setMetadataValidationLimitLocked(
    DeviceQueue& device,
    const std::uint32_t newLimit,
    const std::chrono::steady_clock::time_point now) noexcept
  {
    if (device.metadataValidationLimit == newLimit)
    {
      return;
    }
    beginMetadataTransitionLocked(device, now);
    if (metadataWorkAvailableLocked(device))
    {
      if (newLimit >= device.metadataValidationLimit)
      {
        metadataValidationCapacity = saturatingAdd(
          metadataValidationCapacity,
          static_cast<std::uint64_t>(newLimit - device.metadataValidationLimit));
      }
      else
      {
        const std::uint64_t difference = device.metadataValidationLimit - newLimit;
        metadataValidationCapacity = difference <= metadataValidationCapacity
                                       ? metadataValidationCapacity - difference
                                       : 0;
      }
    }
    device.metadataValidationLimit = newLimit;
  }

  void finishMetadataTransitionLocked(
    DeviceQueue& device,
    const bool workWasAvailable,
    const std::chrono::steady_clock::time_point now) noexcept
  {
    const bool workIsAvailable = metadataWorkAvailableLocked(device);
    if (workWasAvailable == workIsAvailable)
    {
      return;
    }
    if (workIsAvailable)
    {
      metadataValidationCapacity = saturatingAdd(
        metadataValidationCapacity, device.metadataValidationLimit);
    }
    else
    {
      metadataValidationCapacity = device.metadataValidationLimit <= metadataValidationCapacity
                                     ? metadataValidationCapacity - device.metadataValidationLimit
                                     : 0;
    }
    static_cast<void>(now);
  }

  void start()
  {
    const std::weak_ptr<State> weak = shared_from_this();
    activeWorkerGroups.resize(config.workerCount);
    workers.reserve(config.workerCount);
    try
    {
      for (unsigned index = 0; index < config.workerCount; ++index)
      {
        if (config.beforeWorkerLaunchForTesting)
        {
          config.beforeWorkerLaunchForTesting(index);
        }
        workers.emplace_back(
          [weak, liveWorkers = config.liveWorkerCountForTesting, index](
            const std::stop_token& stopToken) {
            LiveWorkerCounter liveCounter(std::move(liveWorkers));
            if (const std::shared_ptr<State> state = weak.lock())
            {
              const ActiveWorkSchedulerWorker activeWorker(state.get());
              state->workerMain(stopToken, index);
            }
          });
      }
    }
    catch (...)
    {
      for (std::jthread& worker : workers)
      {
        worker.request_stop();
      }
      if (config.afterRollbackStopRequestForTesting)
      {
        config.afterRollbackStopRequestForTesting();
      }
      // stop_requested() is not protected by mutex. Cross the same lock used
      // by the worker predicate before notifying so a worker cannot read a
      // stale false value and miss the rollback wake while entering wait().
      {
        const std::lock_guard lock(mutex);
      }
      workerCondition.notify_all();
      for (std::jthread& worker : workers)
      {
        if (worker.joinable())
        {
          worker.join();
        }
      }
      workers.clear();
      throw;
    }
  }

  [[nodiscard]] bool hasQueuedLocked() const noexcept
  {
    return queuedTasks != 0;
  }

  [[nodiscard]] std::uint64_t groupCancellationGenerationLocked(
    const std::uint64_t taskGroupId) const noexcept
  {
    const auto generation = groupCancellationGenerations.find(taskGroupId);
    return generation == groupCancellationGenerations.end() ? 0 : generation->second;
  }

  [[nodiscard]] bool groupIdleLocked(const std::uint64_t taskGroupId) const noexcept
  {
    for (const DeviceQueue& device : devices)
    {
      for (const ScopeQueue& scope : device.scopes)
      {
        for (const std::unique_ptr<TaskNode>& node : scope.tasks)
        {
          if (node != nullptr && node->request.taskGroupId == taskGroupId)
          {
            return false;
          }
        }
      }
    }
    return std::none_of(
      activeWorkerGroups.begin(),
      activeWorkerGroups.end(),
      [taskGroupId](const std::optional<std::uint64_t>& activeGroup) {
        return activeGroup.has_value() && *activeGroup == taskGroupId;
      });
  }

  [[nodiscard]] std::uint64_t globalAdmissionLimit() const noexcept
  {
    return std::min(
      config.queuedDescriptorBytesLimit, config.governorLimits.globalQueuedMemoryBytes);
  }

  [[nodiscard]] static std::uint64_t
    maximumReadBufferReservation(const std::multiset<std::uint64_t>& reservations) noexcept
  {
    return reservations.empty() ? 0 : *reservations.rbegin();
  }

  static void
    addReadBufferReservation(std::multiset<std::uint64_t>& reservations, const std::uint64_t bytes)
  {
    if (bytes != 0)
    {
      reservations.insert(bytes);
    }
  }

  static void removeReadBufferReservation(
    std::multiset<std::uint64_t>& reservations, const std::uint64_t bytes) noexcept
  {
    if (bytes == 0)
    {
      return;
    }
    const auto reservation = reservations.find(bytes);
    if (reservation != reservations.end())
    {
      reservations.erase(reservation);
    }
  }

  [[nodiscard]] std::uint64_t admittedMemoryBytesLocked() const noexcept
  {
    return saturatingAdd(
      saturatingAdd(
        saturatingAdd(queuedDescriptorBytes, activeDescriptorBytes), externalDescriptorBytes),
      activeOutstandingReadBufferBytes);
  }

  [[nodiscard]] static std::uint64_t admittedMemoryBytesLocked(const DeviceQueue& device) noexcept
  {
    return saturatingAdd(
      saturatingAdd(
        saturatingAdd(device.queuedDescriptorBytes, device.activeDescriptorBytes),
        device.externalDescriptorBytes),
      device.activeOutstandingReadBufferBytes);
  }

  [[nodiscard]] std::uint64_t acceptedDescriptorBytesLocked() const noexcept
  {
    return saturatingAdd(
      saturatingAdd(queuedDescriptorBytes, activeDescriptorBytes), externalDescriptorBytes);
  }

  [[nodiscard]] static std::uint64_t
    acceptedDescriptorBytesLocked(const DeviceQueue& device) noexcept
  {
    return saturatingAdd(
      saturatingAdd(device.queuedDescriptorBytes, device.activeDescriptorBytes),
      device.externalDescriptorBytes);
  }

  [[nodiscard]] std::uint64_t admittedDescriptorCountLocked() const noexcept
  {
    return saturatingAdd(
      saturatingAdd(queuedDescriptorCount, activeDescriptorCount), externalDescriptorCount);
  }

  [[nodiscard]] static std::uint64_t
    admittedDescriptorCountLocked(const DeviceQueue& device) noexcept
  {
    return saturatingAdd(
      saturatingAdd(device.queuedDescriptorCount, device.activeDescriptorCount),
      device.externalDescriptorCount);
  }

  [[nodiscard]] bool canAdmitExternalDescriptorLocked(
    const DeviceQueue& device,
    const std::size_t descriptorCount,
    const std::uint64_t descriptorBytes) const noexcept
  {
    const std::uint64_t acceptedDescriptorBytesAfterAdmission =
      saturatingAdd(acceptedDescriptorBytesLocked(), descriptorBytes);
    const std::uint64_t deviceAcceptedDescriptorBytesAfterAdmission =
      saturatingAdd(acceptedDescriptorBytesLocked(device), descriptorBytes);
    return saturatingAdd(admittedDescriptorCountLocked(), descriptorCount) <= config.descriptorLimit
           && saturatingAdd(admittedMemoryBytesLocked(), descriptorBytes) <= globalAdmissionLimit()
           && saturatingAdd(admittedMemoryBytesLocked(device), descriptorBytes)
                <= config.governorLimits.perVolumeOutstandingBytes
           && saturatingAdd(
                acceptedDescriptorBytesAfterAdmission,
                maximumReadBufferReservation(readBufferReservations))
                <= globalAdmissionLimit()
           && saturatingAdd(
                deviceAcceptedDescriptorBytesAfterAdmission,
                maximumReadBufferReservation(device.readBufferReservations))
                <= config.governorLimits.perVolumeOutstandingBytes;
  }

  void releaseExternalDescriptorLocked(
    const std::size_t deviceIndex,
    const std::size_t descriptorCount,
    const std::uint64_t descriptorBytes) noexcept
  {
    if (deviceIndex >= devices.size())
    {
      return;
    }
    DeviceQueue& device = devices[deviceIndex];
    externalDescriptorCount =
      descriptorCount <= externalDescriptorCount ? externalDescriptorCount - descriptorCount : 0;
    externalDescriptorBytes =
      descriptorBytes <= externalDescriptorBytes ? externalDescriptorBytes - descriptorBytes : 0;
    device.externalDescriptorCount = descriptorCount <= device.externalDescriptorCount
                                       ? device.externalDescriptorCount - descriptorCount
                                       : 0;
    device.externalDescriptorBytes = descriptorBytes <= device.externalDescriptorBytes
                                       ? device.externalDescriptorBytes - descriptorBytes
                                       : 0;
  }

  void addTaskReservationLocked(DeviceQueue& device, const TaskRequest& request)
  {
    addReadBufferReservation(readBufferReservations, request.outstandingReadBufferBytes);
    addReadBufferReservation(device.readBufferReservations, request.outstandingReadBufferBytes);
  }

  void removeTaskReservationLocked(
    DeviceQueue& device, const std::uint64_t outstandingReadBufferBytes) noexcept
  {
    removeReadBufferReservation(readBufferReservations, outstandingReadBufferBytes);
    removeReadBufferReservation(device.readBufferReservations, outstandingReadBufferBytes);
  }

  [[nodiscard]] std::unique_ptr<TaskNode>
    takeNodeLocked(DeviceQueue& device, ScopeQueue& scope, const std::size_t index)
  {
    std::unique_ptr<TaskNode> node = std::move(scope.tasks[index]);
    const TaskRequest& request = node->request;
    const std::uint64_t bytes = request.queuedDescriptorBytes;
    const std::uint64_t descriptorCount = request.descriptorCount;
    const bool metadataWorkWasAvailable = metadataWorkAvailableLocked(device);
    const auto metadataTransitionAt = nowLocked();
    if (isMetadataValidation(request))
    {
      beginMetadataTransitionLocked(device, metadataTransitionAt);
    }
    removeTaskReservationLocked(device, request.outstandingReadBufferBytes);
    scope.tasks.erase(scope.tasks.begin() + static_cast<std::ptrdiff_t>(index));
    --queuedTasks;
    --device.queuedTasks;
    if (isMetadataValidation(request) && device.queuedMetadataValidations != 0)
    {
      --device.queuedMetadataValidations;
      if (queuedMetadataValidations != 0)
      {
        --queuedMetadataValidations;
      }
      finishMetadataTransitionLocked(device, metadataWorkWasAvailable, metadataTransitionAt);
      refreshMetadataDispatchBlockerLocked(device, metadataTransitionAt);
    }
    queuedDescriptorCount =
      descriptorCount <= queuedDescriptorCount ? queuedDescriptorCount - descriptorCount : 0;
    device.queuedDescriptorCount = descriptorCount <= device.queuedDescriptorCount
                                     ? device.queuedDescriptorCount - descriptorCount
                                     : 0;
    queuedDescriptorBytes = bytes <= queuedDescriptorBytes ? queuedDescriptorBytes - bytes : 0;
    device.queuedDescriptorBytes =
      bytes <= device.queuedDescriptorBytes ? device.queuedDescriptorBytes - bytes : 0;
    return node;
  }

  void collectCancelledLocked(
    std::vector<CancelTask>& callbacks, std::vector<std::unique_ptr<TaskNode>>& retiredTasks)
  {
    for (DeviceQueue& device : devices)
    {
      for (ScopeQueue& scope : device.scopes)
      {
        for (std::size_t index = 0; index < scope.tasks.size();)
        {
          if (!scope.tasks[index]->request.stopToken.stop_requested())
          {
            ++index;
            continue;
          }
          std::unique_ptr<TaskNode> node = takeNodeLocked(device, scope, index);
          callbacks.push_back(std::move(node->onCancelled));
          retiredTasks.push_back(std::move(node));
        }
      }
    }
  }

  void collectAllLocked(
    std::vector<CancelTask>& callbacks, std::vector<std::unique_ptr<TaskNode>>& retiredTasks)
  {
    for (DeviceQueue& device : devices)
    {
      for (ScopeQueue& scope : device.scopes)
      {
        while (!scope.tasks.empty())
        {
          std::unique_ptr<TaskNode> node = takeNodeLocked(device, scope, 0);
          callbacks.push_back(std::move(node->onCancelled));
          retiredTasks.push_back(std::move(node));
        }
      }
    }
  }

  void collectGroupLocked(
    const std::uint64_t taskGroupId,
    std::vector<CancelTask>& callbacks,
    std::vector<std::unique_ptr<TaskNode>>& retiredTasks)
  {
    for (DeviceQueue& device : devices)
    {
      for (ScopeQueue& scope : device.scopes)
      {
        for (std::size_t index = 0; index < scope.tasks.size();)
        {
          if (scope.tasks[index]->request.taskGroupId != taskGroupId)
          {
            ++index;
            continue;
          }
          std::unique_ptr<TaskNode> node = takeNodeLocked(device, scope, index);
          callbacks.push_back(std::move(node->onCancelled));
          retiredTasks.push_back(std::move(node));
        }
      }
    }
  }

  [[nodiscard]] std::uint32_t readerLimitForDevice(const std::size_t deviceIndex) const noexcept
  {
    // The governor changes adaptive limits only at its 16-sample evaluation
    // boundary. recordReadSample() publishes that result into this scheduler-
    // owned cache before waking blocked workers. Avoid querying governor
    // telemetry while holding the scheduler mutex: besides allocating a full
    // snapshot for every dispatch, that would invert the governor->scheduler
    // lock order used by read-sample publication.
    return std::max(1U, devices[deviceIndex].lastLoggedReaderLimit);
  }

  [[nodiscard]] static std::uint64_t
    oldestRunnableEnqueueDispatch(const DeviceQueue& device) noexcept
  {
    std::uint64_t oldest = std::numeric_limits<std::uint64_t>::max();
    for (const ScopeQueue& scope : device.scopes)
    {
      if (!scope.tasks.empty())
      {
        oldest = std::min(oldest, scope.tasks.front()->enqueueDispatch);
      }
    }
    return oldest;
  }

  [[nodiscard]] std::optional<RunningTask>
    tryDeviceLocked(const std::size_t deviceIndex, const std::int64_t totalWeight)
  {
    DeviceQueue& device = devices[deviceIndex];
    if (device.scopes.empty())
    {
      clearMetadataDispatchBlockerLocked(device, nowLocked());
      return std::nullopt;
    }
    std::optional<WorkScheduler::MetadataDispatchBlocker> dispatchBlocker;
    const auto noteDispatchBlocker =
      [&](const WorkScheduler::MetadataDispatchBlocker blocker) { dispatchBlocker = blocker; };
    for (std::size_t offset = 0; offset < device.scopes.size(); ++offset)
    {
      const std::size_t scopeIndex = (device.scopeCursor + offset) % device.scopes.size();
      ScopeQueue& scope = device.scopes[scopeIndex];
      if (scope.tasks.empty())
      {
        continue;
      }
      // Keep the front task as the normal FIFO choice. A content read can,
      // however, be temporarily ineligible after it reaches the governor
      // (for example while another task owns the device's only reader). Do
      // not let that transient reader/memory boundary strand an eligible
      // metadata validation later in the same scope. The fallback is one
      // metadata task, in queue order, and is considered only after the front
      // content task fails admission. This preserves FIFO within each class
      // without bypassing scheduler or governor bounds.
      std::array<std::size_t, 2> candidateIndexes{0, 0};
      std::size_t candidateCount = 1;
      std::size_t taskIndex = 0;
      if (
        isMetadataValidation(scope.tasks.front()->request)
        && device.activeMetadataValidations >= device.metadataValidationLimit)
      {
        const auto contentTask = std::find_if(
          std::next(scope.tasks.begin()),
          scope.tasks.end(),
          [](const std::unique_ptr<TaskNode>& candidate) {
            return candidate->request.needsContentReader;
          });
        if (contentTask == scope.tasks.end())
        {
          noteDispatchBlocker(
            WorkScheduler::MetadataDispatchBlocker::MetadataValidationLimit);
          continue;
        }
        taskIndex = static_cast<std::size_t>(std::distance(scope.tasks.begin(), contentTask));
        candidateIndexes[0] = taskIndex;
      }
      const bool mayFallbackToMetadata =
        !isMetadataValidation(scope.tasks.front()->request)
        && (scope.tasks.front()->request.needsContentReader
            || scope.tasks.front()->request.outstandingReadBufferBytes != 0);
      ResourceGovernor::Permit permit;
      bool admitted = false;
      std::uint64_t descriptorBytes = 0;
      std::uint64_t descriptorCount = 0;
      std::uint64_t queuedDescriptorCountAfterDispatch = 0;
      std::uint64_t activeDescriptorCountAfterDispatch = 0;
      std::uint64_t queuedBytesAfterDispatch = 0;
      std::uint64_t activeDescriptorBytesAfterDispatch = 0;
      std::uint64_t activeBytesAfterDispatch = 0;
      std::uint64_t deviceQueuedBytesAfterDispatch = 0;
      std::uint64_t deviceQueuedDescriptorCountAfterDispatch = 0;
      std::uint64_t deviceActiveDescriptorCountAfterDispatch = 0;
      std::uint64_t deviceActiveDescriptorBytesAfterDispatch = 0;
      std::uint64_t deviceActiveBytesAfterDispatch = 0;
      const auto appendMetadataFallback = [&]() {
        if (!mayFallbackToMetadata || candidateCount != 1)
        {
          return;
        }
        const auto metadataTask = std::find_if(
          std::next(scope.tasks.begin()),
          scope.tasks.end(),
          [&](const std::unique_ptr<TaskNode>& queuedNode) {
            return isMetadataValidation(queuedNode->request)
                   && device.activeMetadataValidations < device.metadataValidationLimit;
          });
        if (metadataTask != scope.tasks.end())
        {
          candidateIndexes[candidateCount++] =
            static_cast<std::size_t>(std::distance(scope.tasks.begin(), metadataTask));
        }
      };
      for (std::size_t candidateOffset = 0; candidateOffset < candidateCount; ++candidateOffset)
      {
        taskIndex = candidateIndexes[candidateOffset];
        TaskNode& candidate = *scope.tasks[taskIndex];
        descriptorBytes = candidate.request.queuedDescriptorBytes;
        descriptorCount = candidate.request.descriptorCount;
        queuedDescriptorCountAfterDispatch =
          descriptorCount <= queuedDescriptorCount ? queuedDescriptorCount - descriptorCount : 0;
        activeDescriptorCountAfterDispatch =
          saturatingAdd(activeDescriptorCount, descriptorCount);
        queuedBytesAfterDispatch =
          descriptorBytes <= queuedDescriptorBytes ? queuedDescriptorBytes - descriptorBytes : 0;
        activeDescriptorBytesAfterDispatch =
          saturatingAdd(activeDescriptorBytes, descriptorBytes);
        activeBytesAfterDispatch = saturatingAdd(
          activeOutstandingReadBufferBytes, candidate.request.outstandingReadBufferBytes);
        deviceQueuedBytesAfterDispatch =
          descriptorBytes <= device.queuedDescriptorBytes
            ? device.queuedDescriptorBytes - descriptorBytes
            : 0;
        deviceQueuedDescriptorCountAfterDispatch =
          descriptorCount <= device.queuedDescriptorCount
            ? device.queuedDescriptorCount - descriptorCount
            : 0;
        deviceActiveDescriptorCountAfterDispatch =
          saturatingAdd(device.activeDescriptorCount, descriptorCount);
        deviceActiveDescriptorBytesAfterDispatch =
          saturatingAdd(device.activeDescriptorBytes, descriptorBytes);
        deviceActiveBytesAfterDispatch = saturatingAdd(
          device.activeOutstandingReadBufferBytes, candidate.request.outstandingReadBufferBytes);
        const std::uint64_t admittedBytesAfterDispatch = saturatingAdd(
          saturatingAdd(
            saturatingAdd(queuedBytesAfterDispatch, activeDescriptorBytesAfterDispatch),
            externalDescriptorBytes),
          activeBytesAfterDispatch);
        const std::uint64_t deviceAdmittedBytesAfterDispatch = saturatingAdd(
          saturatingAdd(
            saturatingAdd(deviceQueuedBytesAfterDispatch, deviceActiveDescriptorBytesAfterDispatch),
            device.externalDescriptorBytes),
          deviceActiveBytesAfterDispatch);
        if (
          admittedBytesAfterDispatch > globalAdmissionLimit()
          || deviceAdmittedBytesAfterDispatch > config.governorLimits.perVolumeOutstandingBytes)
        {
          noteDispatchBlocker(
            admittedBytesAfterDispatch > globalAdmissionLimit()
              ? WorkScheduler::MetadataDispatchBlocker::GlobalAdmissionBudget
              : WorkScheduler::MetadataDispatchBlocker::DeviceAdmissionBudget);
          if (candidateOffset == 0 && mayFallbackToMetadata)
          {
            appendMetadataFallback();
          }
          continue;
        }

        ResourceGovernor::Permit candidatePermit;
        if (candidate.request.needsContentReader || candidate.request.outstandingReadBufferBytes > 0)
        {
          ResourceGovernor::WorkRequest request;
          request.workload = candidate.request.workload;
          request.volumeKey = device.device.volume.key;
          // WorkScheduler owns descriptor admission across queued and active states.
          // The governor accounts only the active native-read buffer and reader;
          // charging the descriptor there would duplicate this scheduler-owned lease.
          request.queuedMemoryBytes = 0;
          request.volumeOutstandingBytes = candidate.request.outstandingReadBufferBytes;
          request.needsReader = candidate.request.needsContentReader;
          ResourceGovernor::AcquireResult admission = governor->tryReserveWork(request);
          if (!admission)
          {
            switch (admission.outcome)
            {
              case ResourceGovernor::AcquireOutcome::WouldBlock:
                noteDispatchBlocker(
                  candidate.request.needsContentReader
                    ? WorkScheduler::MetadataDispatchBlocker::ReaderPermit
                    : WorkScheduler::MetadataDispatchBlocker::DeviceAdmissionBudget);
                break;
              case ResourceGovernor::AcquireOutcome::InvalidRequest:
              case ResourceGovernor::AcquireOutcome::RequestTooLarge:
                noteDispatchBlocker(
                  WorkScheduler::MetadataDispatchBlocker::VolumeAdmission);
                break;
              case ResourceGovernor::AcquireOutcome::Acquired:
                break;
              case ResourceGovernor::AcquireOutcome::Cancelled:
              case ResourceGovernor::AcquireOutcome::Closed:
                // Cancellation and shutdown are terminal state transitions,
                // not an admission blocker. The task will be retired by the
                // normal cancellation path.
                break;
            }
            if (candidateOffset == 0 && mayFallbackToMetadata)
            {
              appendMetadataFallback();
            }
            continue;
          }
          const ResourceGovernor::AcquireOutcome beginOutcome =
            request.needsReader ? admission.permit.tryBeginRead()
                                : admission.permit.beginWithoutReader();
          if (beginOutcome != ResourceGovernor::AcquireOutcome::Acquired)
          {
            switch (beginOutcome)
            {
              case ResourceGovernor::AcquireOutcome::WouldBlock:
                noteDispatchBlocker(
                  request.needsReader
                    ? WorkScheduler::MetadataDispatchBlocker::ReaderPermit
                    : WorkScheduler::MetadataDispatchBlocker::DeviceAdmissionBudget);
                break;
              case ResourceGovernor::AcquireOutcome::InvalidRequest:
              case ResourceGovernor::AcquireOutcome::RequestTooLarge:
                noteDispatchBlocker(
                  WorkScheduler::MetadataDispatchBlocker::VolumeAdmission);
                break;
              case ResourceGovernor::AcquireOutcome::Acquired:
                break;
              case ResourceGovernor::AcquireOutcome::Cancelled:
              case ResourceGovernor::AcquireOutcome::Closed:
                break;
            }
            if (candidateOffset == 0 && mayFallbackToMetadata)
            {
              appendMetadataFallback();
            }
            continue;
          }
          candidatePermit = std::move(admission.permit);
        }
        permit = std::move(candidatePermit);
        admitted = true;
        break;
      }
      if (!admitted)
      {
        const auto blockedAt = nowLocked();
        if (device.queuedMetadataValidations == 0)
        {
          clearMetadataDispatchBlockerLocked(device, blockedAt);
        }
        else if (dispatchBlocker.has_value())
        {
          recordMetadataDispatchBlockerLocked(device, *dispatchBlocker, blockedAt);
        }
        else
        {
          // The queue still contains metadata work, but none of the bounded
          // candidate attempts exposed a resource outcome. This is the
          // conservative FIFO diagnostic; it does not alter dispatch order.
          recordMetadataDispatchBlockerLocked(
            device, WorkScheduler::MetadataDispatchBlocker::FifoHeadTask, blockedAt);
        }
        continue;
      }

      TaskNode& node = *scope.tasks[taskIndex];

      const bool metadataWorkWasAvailable = metadataWorkAvailableLocked(device);
      const auto metadataTransitionAt = nowLocked();
      if (isMetadataValidation(node.request))
      {
        beginMetadataTransitionLocked(device, metadataTransitionAt);
      }
      RunningTask running;
      running.node = std::move(scope.tasks[taskIndex]);
      scope.tasks.erase(scope.tasks.begin() + static_cast<std::ptrdiff_t>(taskIndex));
      running.permit = std::move(permit);
      running.deviceIndex = deviceIndex;
      running.startedAt = nowLocked();
      device.scopeCursor = (scopeIndex + 1U) % device.scopes.size();
      device.deficit -= totalWeight;
      --queuedTasks;
      --device.queuedTasks;
      queuedDescriptorCount = queuedDescriptorCountAfterDispatch;
      device.queuedDescriptorCount = deviceQueuedDescriptorCountAfterDispatch;
      activeDescriptorCount = activeDescriptorCountAfterDispatch;
      device.activeDescriptorCount = deviceActiveDescriptorCountAfterDispatch;
      queuedDescriptorBytes =
        running.node->request.queuedDescriptorBytes <= queuedDescriptorBytes
          ? queuedDescriptorBytes - running.node->request.queuedDescriptorBytes
          : 0;
      device.queuedDescriptorBytes = deviceQueuedBytesAfterDispatch;
      activeDescriptorBytes = activeDescriptorBytesAfterDispatch;
      device.activeDescriptorBytes = deviceActiveDescriptorBytesAfterDispatch;
      activeOutstandingReadBufferBytes = activeBytesAfterDispatch;
      device.activeOutstandingReadBufferBytes = deviceActiveBytesAfterDispatch;
      ++activeTasks;
      ++device.activeTasks;
      if (isMetadataValidation(running.node->request))
      {
        if (device.queuedMetadataValidations != 0)
        {
          --device.queuedMetadataValidations;
        }
        if (queuedMetadataValidations != 0)
        {
          --queuedMetadataValidations;
        }
        ++device.activeMetadataValidations;
        ++activeMetadataValidations;
        finishMetadataTransitionLocked(device, metadataWorkWasAvailable, metadataTransitionAt);
        // This is the only positive evidence that a queued metadata task
        // passed the resource/FIFO gates.  Clear a prior resource blocker at
        // that admission boundary; refresh below may immediately replace it
        // with MetadataValidationLimit if another queued task now hits the
        // validator cap.
        clearMetadataDispatchBlockerLocked(device, metadataTransitionAt);
      }
      refreshMetadataDispatchBlockerLocked(device, metadataTransitionAt);
      ++dispatchCount;
      return running;
    }
    // Some scope-level admission paths (notably a metadata FIFO head already
    // at its per-device limit with no content task to fall back to) continue
    // directly to the next scope after recording only a local candidate.  If
    // every scope takes that path, the local marker would otherwise be lost
    // when this device returns no task.  Settle the device-level diagnostic at
    // the same boundary used by the normal !admitted path, without probing or
    // changing admission policy.
    const auto blockedAt = nowLocked();
    if (device.queuedMetadataValidations == 0)
    {
      clearMetadataDispatchBlockerLocked(device, blockedAt);
    }
    else if (dispatchBlocker.has_value())
    {
      recordMetadataDispatchBlockerLocked(device, *dispatchBlocker, blockedAt);
    }
    else
    {
      recordMetadataDispatchBlockerLocked(
        device, WorkScheduler::MetadataDispatchBlocker::FifoHeadTask, blockedAt);
    }
    return std::nullopt;
  }

  [[nodiscard]] std::optional<RunningTask> takeRunnableLocked()
  {
    if (devices.empty() || queuedTasks == 0)
    {
      return std::nullopt;
    }
    struct DispatchCandidate final
    {
      std::size_t deviceIndex = 0;
      std::uint64_t oldestEnqueueDispatch = 0;
      bool ageOverride = false;
    };
    std::vector<DispatchCandidate> candidates;
    std::int64_t totalWeight = 0;
    candidates.reserve(devices.size());
    for (std::size_t index = 0; index < devices.size(); ++index)
    {
      if (devices[index].queuedTasks == 0)
      {
        continue;
      }
      const std::uint32_t weight = readerLimitForDevice(index);
      devices[index].deficit = std::min<std::int64_t>(
        devices[index].deficit + static_cast<std::int64_t>(weight), 1'000'000);
      totalWeight += weight;
      const std::uint64_t oldest = oldestRunnableEnqueueDispatch(devices[index]);
      const bool ageOverride = oldest != std::numeric_limits<std::uint64_t>::max()
                               && dispatchCount >= oldest
                               && dispatchCount - oldest >= WorkScheduler::MaximumDispatchAge;
      candidates.push_back(DispatchCandidate{index, oldest, ageOverride});
    }
    std::stable_sort(
      candidates.begin(),
      candidates.end(),
      [&](const DispatchCandidate& left, const DispatchCandidate& right) {
        if (left.ageOverride != right.ageOverride)
        {
          return left.ageOverride;
        }
        if (
          left.ageOverride && right.ageOverride
          && left.oldestEnqueueDispatch != right.oldestEnqueueDispatch)
        {
          return left.oldestEnqueueDispatch < right.oldestEnqueueDispatch;
        }
        return devices[left.deviceIndex].deficit > devices[right.deviceIndex].deficit;
      });
    for (const DispatchCandidate& candidate : candidates)
    {
      if (std::optional<RunningTask> running = tryDeviceLocked(candidate.deviceIndex, totalWeight))
      {
        return running;
      }
    }
    return std::nullopt;
  }

  [[nodiscard]] CancelTask finishTask(
    const std::size_t workerIndex,
    const std::size_t deviceIndex,
    const std::uint64_t outstandingReadBufferBytes,
    const std::chrono::steady_clock::time_point startedAt,
    const bool failed,
    const TaskDisposition disposition,
    std::unique_ptr<TaskNode> node)
  {
    CancelTask onCancelled;
    bool metadataLimitChanged = false;
    bool metadataDecisionChanged = false;
    std::uint32_t previousMetadataLimit = 0;
    std::uint32_t currentMetadataLimit = 0;
    std::uint64_t metadataThroughput = 0;
    std::uint64_t metadataP95Nanoseconds = 0;
    std::uint32_t metadataSaturationPermille = 0;
    QString metadataDecisionReason;
    qsizetype metadataDeviceSlot = -1;
    ResourceGovernor::VolumeClass metadataVolumeClass =
      ResourceGovernor::VolumeClass::Unknown;
    const auto completedAt = nowLocked();
    {
      std::lock_guard lock(mutex);
      // The worker sampled completedAt before taking the scheduler mutex so
      // the adaptive latency window remains tied to the native operation.
      // Occupancy accounting is a separate state transition, however: while
      // this worker waited for the mutex another worker or telemetry snapshot
      // may have advanced metadataActivityUpdatedAt.  Sample again after the
      // lock and never move that monotonic accounting clock backwards.
      const auto occupancyTransitionAt = nowLocked();
      if (workerIndex < activeWorkerGroups.size())
      {
        activeWorkerGroups[workerIndex].reset();
      }
      --activeTasks;
      --devices[deviceIndex].activeTasks;
      const std::uint64_t descriptorBytes = node->request.queuedDescriptorBytes;
      const std::uint64_t descriptorCount = node->request.descriptorCount;
      activeDescriptorCount =
        descriptorCount <= activeDescriptorCount ? activeDescriptorCount - descriptorCount : 0;
      activeDescriptorBytes =
        descriptorBytes <= activeDescriptorBytes ? activeDescriptorBytes - descriptorBytes : 0;
      activeOutstandingReadBufferBytes =
        outstandingReadBufferBytes <= activeOutstandingReadBufferBytes
          ? activeOutstandingReadBufferBytes - outstandingReadBufferBytes
          : 0;
      DeviceQueue& device = devices[deviceIndex];
      const bool metadataWorkWasAvailable =
        isMetadataValidation(node->request) && metadataWorkAvailableLocked(device);
      if (metadataWorkWasAvailable)
      {
        beginMetadataTransitionLocked(device, occupancyTransitionAt);
      }
      if (isMetadataValidation(node->request))
      {
        const bool validationLimitSaturatedAtCompletion =
          device.activeMetadataValidations >= device.metadataValidationLimit
          && device.queuedMetadataValidations != 0;
        if (device.activeMetadataValidations != 0)
        {
          --device.activeMetadataValidations;
        }
        if (activeMetadataValidations != 0)
        {
          --activeMetadataValidations;
        }
        ++device.completedMetadataValidations;
        if (!metadataWorkAvailableLocked(device))
        {
          metadataValidationCapacity = device.metadataValidationLimit <= metadataValidationCapacity
                                         ? metadataValidationCapacity
                                             - device.metadataValidationLimit
                                         : 0;
        }
        // A task which failed, yielded, or observed cancellation is not a
        // completed candidate.  Including its lifetime in the adaptation
        // window makes a commit/cancellation boundary look like slow storage
        // and can cause a needless downshift.  Keep the completion counter
        // visible, but only admit clean, terminal validations to the rolling
        // performance window.
        const bool sampleEligible =
          !failed && disposition == TaskDisposition::Complete
          && !node->request.stopToken.stop_requested()
          // A cancellation can arrive after the native operation returns but
          // before this worker reaches the scheduler mutex. Treat that
          // completion as part of the cancelled boundary as well; otherwise
          // the cancellation tail would bias the next volume trial.
          && node->cancellationGeneration == cancellationGeneration
          && node->groupCancellationGeneration
               == groupCancellationGenerationLocked(node->request.taskGroupId);
        // Cancellation, failure, and yielding are hard boundaries: their
        // timing is not device evidence. Ordinary producer gaps remain in the
        // eligible-sample denominator so a mostly saturated real workload can
        // adapt without letting a sparse queue drive concurrency.
        if (!sampleEligible)
        {
          device.metadataWindowHardContaminated = true;
        }
        if (sampleEligible)
        {
          if (!device.metadataWindowStartedAt.has_value())
          {
            device.metadataWindowStartedAt = startedAt;
          }
          device.metadataWindowCompletedAt = completedAt;
          device.metadataWindowSampleCount = saturatingAdd(
            device.metadataWindowSampleCount, std::uint64_t{1});
          if (device.metadataSamples.size() >= MetadataMaximumStoredLatencySamples)
          {
            device.metadataSamples.pop_front();
          }
          device.metadataSamples.push_back(DeviceQueue::MetadataSample{startedAt, completedAt});
          if (validationLimitSaturatedAtCompletion)
          {
            device.metadataWindowSaturatedSampleCount = saturatingAdd(
              device.metadataWindowSaturatedSampleCount, std::uint64_t{1});
          }
        }
        const bool hasMinimumWindowSamples =
          device.metadataWindowSampleCount >= MetadataEvaluationWindowSamples;
        const auto currentWindowDuration = hasMinimumWindowSamples
          ? device.metadataWindowCompletedAt.value_or(completedAt)
              - device.metadataWindowStartedAt.value_or(startedAt)
          : std::chrono::steady_clock::duration::zero();
        // Production requires a full 20-second window of clean metadata
        // evidence. The
        // injected metrics callback is an explicit deterministic test seam:
        // every 16 clean completions closes one synthetic window, while its
        // optional windowNanoseconds value can still mark that evidence as
        // shorter than a production window.
        const bool injectedWindowBoundary =
          hasMinimumWindowSamples && static_cast<bool>(config.metadataMetricsForTesting);
        const bool productionWindowBoundary =
          hasMinimumWindowSamples && !config.metadataMetricsForTesting
          && currentWindowDuration >= MetadataEvaluationWindowDuration;
        if (injectedWindowBoundary || productionWindowBoundary)
        {
          const auto earliest = device.metadataWindowStartedAt.value_or(
            device.metadataSamples.front().startedAt);
          const auto latest = device.metadataWindowCompletedAt.value_or(
            device.metadataSamples.back().completedAt);
          std::vector<std::uint64_t> latencies;
          latencies.reserve(device.metadataSamples.size());
          for (const DeviceQueue::MetadataSample& sample : device.metadataSamples)
          {
            const auto latency = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   sample.completedAt - sample.startedAt)
                                   .count();
            latencies.push_back(static_cast<std::uint64_t>(std::max<std::int64_t>(1, latency)));
          }
          std::sort(latencies.begin(), latencies.end());
          metadataP95Nanoseconds = latencies.at((95U * latencies.size() + 99U) / 100U - 1U);
          const auto elapsed =
            std::chrono::duration_cast<std::chrono::nanoseconds>(latest - earliest).count();
          std::uint64_t metadataWindowNanoseconds =
            static_cast<std::uint64_t>(std::max<std::int64_t>(0, elapsed));
          if (elapsed > 0)
          {
            metadataThroughput = static_cast<std::uint64_t>(
              static_cast<long double>(device.metadataWindowSampleCount) * 1'000'000'000.0L
              / static_cast<long double>(elapsed));
          }
          ++device.metadataEvaluationCount;
          bool fullDurationEvidence = productionWindowBoundary;
          std::optional<bool> injectedSaturatedWindow;
          std::optional<std::uint16_t> injectedSaturationPermille;
          if (config.metadataMetricsForTesting)
          {
            const WorkScheduler::Config::MetadataValidationMetrics injected =
              config.metadataMetricsForTesting(device.metadataEvaluationCount);
            metadataThroughput = injected.throughputPerSecond;
            metadataP95Nanoseconds = injected.p95Nanoseconds;
            if (injected.windowNanoseconds != 0)
            {
              metadataWindowNanoseconds = injected.windowNanoseconds;
              fullDurationEvidence =
                injected.windowNanoseconds >= MetadataEvaluationWindowNanoseconds;
            }
            else
            {
              // A zero injected duration is the deterministic test seam: the
              // test explicitly supplies the complete-window metrics.
              fullDurationEvidence = true;
            }
            injectedSaturatedWindow = injected.saturatedWindow;
            injectedSaturationPermille = injected.saturationPermille;
          }

          const std::uint64_t metadataWindowSampleCount =
            device.metadataWindowSampleCount;
          const std::uint32_t measuredSaturationPermille =
            metadataWindowSampleCount == 0
              ? 0U
              : static_cast<std::uint32_t>(std::min<long double>(
                  1000.0L,
                  static_cast<long double>(device.metadataWindowSaturatedSampleCount) * 1000.0L
                    / static_cast<long double>(metadataWindowSampleCount)));
          const std::uint32_t saturationPermille = injectedSaturationPermille.value_or(
            injectedSaturatedWindow.has_value()
              ? (*injectedSaturatedWindow ? 1000U : 0U)
              : measuredSaturationPermille);
          metadataSaturationPermille = saturationPermille;
          const bool saturatedWindow =
            fullDurationEvidence && !device.metadataWindowHardContaminated
            && saturationPermille >= MetadataMinimumSaturationPermille;

          const bool slowSignal =
            metadataP95Nanoseconds > MetadataPathologicalP95Nanoseconds
            && metadataThroughput < MetadataPathologicalThroughputPerSecond;
          if (slowSignal && !device.metadataSuspectSince.has_value())
          {
            device.metadataSuspectSince = completedAt;
          }
          else if (!slowSignal)
          {
            device.metadataSuspectSince.reset();
          }
          const bool pathological = fullDurationEvidence && slowSignal
                                    && (metadataWindowNanoseconds
                                          >= MetadataPathologicalWindowNanoseconds
                                        || (device.metadataSuspectSince.has_value()
                                            && completedAt - *device.metadataSuspectSince
                                                 >= std::chrono::seconds(60)));
          device.latestMetadataThroughputPerSecond = metadataThroughput;
          device.latestMetadataP95Nanoseconds = metadataP95Nanoseconds;
          device.latestMetadataSaturationPermille = saturationPermille;
          device.metadataPathological = pathological;

          const QString previousDecisionReason = device.metadataDecisionReason;
          previousMetadataLimit = device.metadataValidationLimit;
          const bool usableWindow = metadataThroughput != 0 && metadataP95Nanoseconds != 0;
          if (!fullDurationEvidence)
          {
            device.metadataSaturatedWindowCount = 0;
            device.metadataRegressionWindowCount = 0;
            device.metadataDecisionReason =
              QStringLiteral("collecting a 20-second validation window");
          }
          else if (!saturatedWindow)
          {
            // Do not feed sparse or producer-starved windows into a baseline,
            // trial comparison, or rollback decision.  Keep an active trial
            // at its current limit and wait for a fresh continuously-saturated
            // window instead of penalising it for work that was unavailable.
            device.metadataSaturatedWindowCount = 0;
            device.metadataRegressionWindowCount = 0;
            device.metadataDecisionReason = QStringLiteral(
              "discarding validation window: metadata admission saturation was below 85%");
          }
          else if (!usableWindow)
          {
            device.metadataDecisionReason =
              QStringLiteral("waiting for a usable validation window");
          }
          else if (pathological)
          {
            // Never add concurrency while the native metadata path is
            // already pathological.  If a trial was active, retain the last
            // known-good limit and put the retry behind a cooldown.
            device.metadataSaturatedWindowCount = 0;
            device.metadataRegressionWindowCount = 0;
            if (device.metadataIncreaseTrial)
            {
              setMetadataValidationLimitLocked(
                device, device.metadataTrialPreviousLimit, occupancyTransitionAt);
              device.metadataTrialRetryAfterCompletion =
                saturatingAdd(device.metadataTrialStartCompletion, 256U);
              device.metadataIncreaseTrial = false;
              device.metadataTrialPreviousLimit = 0;
              device.metadataTrialStartCompletion = 0;
              device.metadataTrialWindowCount = 0;
              device.metadataTrialGoodWindowCount = 0;
              device.metadataTrialBadWindowCount = 0;
              // A failed trial must not erase a stronger limit that was
              // already proven earlier in this operation.  Keep the current
              // setting as the safe fallback while retaining the historical
              // best for diagnostics and a later, properly gated retry.
              device.metadataValidationBestLimit = std::max(
                device.metadataValidationBestLimit, device.metadataValidationLimit);
              device.metadataValidationFallbackLimit = device.metadataValidationLimit;
            }
            device.metadataDecisionReason =
              QStringLiteral("holding limit: metadata latency is pathological");
          }
          else
          {
            if (saturatedWindow)
            {
              device.metadataSaturatedWindowCount = std::min<std::uint32_t>(
                MetadataHysteresisWindows,
                device.metadataSaturatedWindowCount + 1U);
            }
            else
            {
              device.metadataSaturatedWindowCount = 0;
            }

            if (device.metadataIncreaseTrial)
            {
              ++device.metadataTrialWindowCount;
              const bool throughputImproved =
                static_cast<long double>(metadataThroughput)
                >= static_cast<long double>(device.metadataTrialBaselineThroughput) * 1.10L;
              // Compare the integer samples using the exact inclusive 85/100
              // boundary.  This is the "at least 15%" loss required to end
              // an active trial, without floating-point boundary rounding.
              const std::uint64_t trialBaseline = device.metadataTrialBaselineThroughput;
              const std::uint64_t trialBaselineWhole = trialBaseline / 100U;
              const std::uint64_t trialBaselineRemainder = trialBaseline % 100U;
              const std::uint64_t significantRegressionThreshold =
                trialBaselineWhole * 85U
                + (trialBaselineRemainder * 85U) / 100U;
              const bool throughputRegressedSignificantly =
                trialBaseline != 0U && metadataThroughput <= significantRegressionThreshold;
              const bool latencyWithinTenPercent =
                static_cast<long double>(metadataP95Nanoseconds)
                <= static_cast<long double>(device.metadataTrialBaselineP95Nanoseconds) * 1.10L;
              const bool trialWindowGood = throughputImproved && latencyWithinTenPercent;
              if (trialWindowGood)
              {
                device.metadataTrialGoodWindowCount = std::min<std::uint32_t>(
                  MetadataHysteresisWindows, device.metadataTrialGoodWindowCount + 1U);
                device.metadataTrialBadWindowCount = 0;
              }
              else if (throughputRegressedSignificantly)
              {
                // A single uncontaminated window losing at least 15% is
                // sufficient evidence to end the +1 trial. Lesser or flat
                // results retain the two-window hysteresis below.
                device.metadataTrialBadWindowCount = MetadataHysteresisWindows;
                device.metadataTrialGoodWindowCount = 0;
              }
              else
              {
                device.metadataTrialBadWindowCount = std::min<std::uint32_t>(
                  MetadataHysteresisWindows, device.metadataTrialBadWindowCount + 1U);
                device.metadataTrialGoodWindowCount = 0;
              }

              if (device.metadataTrialGoodWindowCount >= MetadataHysteresisWindows)
              {
                device.metadataValidationBestLimit = device.metadataValidationLimit;
                device.metadataValidationFallbackLimit = device.metadataTrialPreviousLimit;
                device.metadataBestThroughput = metadataThroughput;
                device.metadataBestP95Nanoseconds = metadataP95Nanoseconds;
                device.metadataIncreaseTrial = false;
                device.metadataTrialPreviousLimit = 0;
                device.metadataTrialStartCompletion = 0;
                device.metadataTrialWindowCount = 0;
                device.metadataTrialGoodWindowCount = 0;
                device.metadataTrialBadWindowCount = 0;
                device.metadataRegressionWindowCount = 0;
                // The two windows used to prove the trial are not evidence
                // for another increase at the newly promoted limit. Require
                // two fresh saturated windows before starting the next trial.
                device.metadataSaturatedWindowCount = 0;
                device.metadataTrialRetryAfterCompletion = 0;
                device.metadataDecisionReason =
                  QStringLiteral("promoted after two improving windows");
              }
              else if (
                device.metadataTrialBadWindowCount >= MetadataHysteresisWindows
                || device.metadataTrialWindowCount >= MetadataMaximumTrialWindows)
              {
                setMetadataValidationLimitLocked(
                  device, device.metadataTrialPreviousLimit, occupancyTransitionAt);
                device.metadataValidationBestLimit = std::max(
                  device.metadataValidationBestLimit, device.metadataTrialPreviousLimit);
                device.metadataValidationFallbackLimit = device.metadataTrialPreviousLimit;
                device.metadataTrialRetryAfterCompletion =
                  saturatingAdd(device.metadataTrialStartCompletion, 256U);
                device.metadataIncreaseTrial = false;
                device.metadataTrialPreviousLimit = 0;
                device.metadataTrialStartCompletion = 0;
                device.metadataTrialWindowCount = 0;
                device.metadataTrialGoodWindowCount = 0;
                device.metadataTrialBadWindowCount = 0;
                device.metadataRegressionWindowCount = 0;
                device.metadataSaturatedWindowCount = 0;
                device.metadataDecisionReason = throughputRegressedSignificantly
                  ? QStringLiteral("rolled back after a significant throughput regression")
                  : QStringLiteral("rolled back after two non-improving windows");
              }
              else
              {
                device.metadataDecisionReason = trialWindowGood
                  ? QStringLiteral("trial: improving window %1 of 2")
                      .arg(device.metadataTrialGoodWindowCount)
                  : QStringLiteral("trial: regressing window %1 of 2")
                      .arg(device.metadataTrialBadWindowCount);
              }
            }
            else
            {
              const bool hasAcceptedBaseline =
                device.metadataBestThroughput != 0 && device.metadataBestP95Nanoseconds != 0;
              const bool throughputRegressed =
                hasAcceptedBaseline
                && static_cast<long double>(metadataThroughput)
                     < static_cast<long double>(device.metadataBestThroughput) * 0.85L;
              const bool latencyRegressed =
                hasAcceptedBaseline
                && static_cast<long double>(metadataP95Nanoseconds)
                     > static_cast<long double>(device.metadataBestP95Nanoseconds) * 1.25L;
              if (throughputRegressed || latencyRegressed)
              {
                device.metadataRegressionWindowCount = std::min<std::uint32_t>(
                  MetadataHysteresisWindows, device.metadataRegressionWindowCount + 1U);
              }
              else
              {
                device.metadataRegressionWindowCount = 0;
              }

              if (
                (throughputRegressed || latencyRegressed)
                && (throughputRegressed
                    || device.metadataRegressionWindowCount >= MetadataHysteresisWindows)
                && device.metadataValidationLimit > device.metadataValidationFallbackLimit)
              {
                setMetadataValidationLimitLocked(
                  device, device.metadataValidationFallbackLimit, occupancyTransitionAt);
                device.metadataRegressionWindowCount = 0;
                device.metadataSaturatedWindowCount = 0;
                // Rebase the rolling comparison at the reduced setting.  The
                // former best limit remains available for a future saturated
                // +1 trial, but the current window is no longer compared with
                // a setting that is not active.
                device.metadataBestThroughput = metadataThroughput;
                device.metadataBestP95Nanoseconds = metadataP95Nanoseconds;
                device.metadataDecisionReason = throughputRegressed
                  ? QStringLiteral("downshifted after a significant throughput regression")
                  : QStringLiteral("downshifted after two latency regressions");
              }
              else if (
                device.metadataValidationLimit >= device.metadataValidationMaximum)
              {
                device.metadataDecisionReason =
                  QStringLiteral("holding limit: conservative volume cap reached");
              }
              else if (
                device.metadataSaturatedWindowCount >= MetadataHysteresisWindows
                && device.completedMetadataValidations
                     >= device.metadataTrialRetryAfterCompletion
                // A pair of historically saturated windows is not enough to
                // admit more validators.  The completion that closes the
                // window must still have observed the device at its current
                // limit with queued metadata work.  This prevents a drained
                // queue tail from starting a trial after the producer has
                // already gone idle.
                && validationLimitSaturatedAtCompletion)
              {
                device.metadataTrialPreviousLimit = device.metadataValidationLimit;
                device.metadataTrialStartCompletion = device.completedMetadataValidations;
                device.metadataTrialBaselineThroughput = metadataThroughput;
                device.metadataTrialBaselineP95Nanoseconds = metadataP95Nanoseconds;
                setMetadataValidationLimitLocked(
                  device, device.metadataValidationLimit + 1U, occupancyTransitionAt);
                device.metadataIncreaseTrial = true;
                device.metadataTrialWindowCount = 0;
                device.metadataTrialGoodWindowCount = 0;
                device.metadataTrialBadWindowCount = 0;
                // This saturated baseline has been consumed to start the
                // trial; only fresh saturation at the new limit may trigger
                // another increase later.
                device.metadataSaturatedWindowCount = 0;
                device.metadataDecisionReason =
                  QStringLiteral("trial +1 after two saturated windows");
              }
              else if (saturatedWindow)
              {
                device.metadataDecisionReason =
                  validationLimitSaturatedAtCompletion
                    ? QStringLiteral("holding limit: waiting for a second saturated window")
                    : QStringLiteral(
                        "holding limit: waiting for current metadata saturation and queued work");
              }
              else if (!hasAcceptedBaseline)
              {
                device.metadataBestThroughput = metadataThroughput;
                device.metadataBestP95Nanoseconds = metadataP95Nanoseconds;
                device.metadataDecisionReason =
                  QStringLiteral("baseline validation window accepted");
              }
              else
              {
                device.metadataDecisionReason = QStringLiteral("steady");
              }
            }
          }
          device.metadataSamples.clear();
          device.metadataWindowSaturatedSampleCount = 0;
          device.metadataWindowSampleCount = 0;
          device.metadataWindowHardContaminated = false;
          device.metadataWindowStartedAt.reset();
          device.metadataWindowCompletedAt.reset();
          currentMetadataLimit = device.metadataValidationLimit;
          metadataLimitChanged = currentMetadataLimit != previousMetadataLimit;
          metadataDeviceSlot = device.device.slot;
          metadataVolumeClass = device.device.volume.volumeClass;
          metadataDecisionReason = device.metadataDecisionReason;
          metadataDecisionChanged = device.metadataDecisionReason != previousDecisionReason;
        }
        else if (
          sampleEligible && hasMinimumWindowSamples && !config.metadataMetricsForTesting)
        {
          device.metadataDecisionReason =
            QStringLiteral("collecting a 20-second validation window");
        }
        if (
          !device.metadataPathological && device.metadataSuspectSince.has_value()
          && completedAt - *device.metadataSuspectSince >= std::chrono::seconds(60))
        {
          // Do not wait for another complete evaluation window on a device
          // where each metadata operation itself takes many seconds.
          device.metadataPathological = true;
          metadataThroughput = device.latestMetadataThroughputPerSecond;
          metadataP95Nanoseconds = device.latestMetadataP95Nanoseconds;
          previousMetadataLimit = device.metadataValidationLimit;
          if (device.metadataIncreaseTrial)
          {
            setMetadataValidationLimitLocked(
              device, device.metadataTrialPreviousLimit, occupancyTransitionAt);
            device.metadataTrialRetryAfterCompletion =
              saturatingAdd(device.completedMetadataValidations, 256U);
            device.metadataIncreaseTrial = false;
            device.metadataTrialPreviousLimit = 0;
            device.metadataTrialStartCompletion = 0;
            device.metadataTrialWindowCount = 0;
            device.metadataTrialGoodWindowCount = 0;
            device.metadataTrialBadWindowCount = 0;
          }
          // Preserve the best proven limit across a pathological trial.  The
          // active limit is intentionally lowered, but it remains possible to
          // retry the old setting only after the normal cooldown and saturation
          // gates pass again.
          device.metadataValidationBestLimit = std::max(
            device.metadataValidationBestLimit, device.metadataValidationLimit);
          device.metadataValidationFallbackLimit = device.metadataValidationLimit;
          device.metadataDecisionReason =
            QStringLiteral("holding limit: metadata latency is pathological");
          currentMetadataLimit = device.metadataValidationLimit;
          metadataLimitChanged = currentMetadataLimit != previousMetadataLimit;
          metadataDeviceSlot = device.device.slot;
          metadataVolumeClass = device.device.volume.volumeClass;
          metadataDecisionReason = device.metadataDecisionReason;
          metadataDecisionChanged = true;
        }
      }
      device.activeDescriptorCount = descriptorCount <= device.activeDescriptorCount
                                       ? device.activeDescriptorCount - descriptorCount
                                       : 0;
      device.activeDescriptorBytes = descriptorBytes <= device.activeDescriptorBytes
                                       ? device.activeDescriptorBytes - descriptorBytes
                                       : 0;
      device.activeOutstandingReadBufferBytes =
        outstandingReadBufferBytes <= device.activeOutstandingReadBufferBytes
          ? device.activeOutstandingReadBufferBytes - outstandingReadBufferBytes
          : 0;
      if (failed)
      {
        ++failedTasks;
        onCancelled = std::move(node->onCancelled);
      }
      else if (
        disposition == TaskDisposition::Yield && !closed
        && node->cancellationGeneration == cancellationGeneration
        && node->groupCancellationGeneration
             == groupCancellationGenerationLocked(node->request.taskGroupId)
        && !node->request.stopToken.stop_requested())
      {
        const auto location = scopeLocations.find(node->request.scopeIndex);
        if (location != scopeLocations.end() && location->second.first == deviceIndex)
        {
          ScopeQueue& scope = device.scopes[location->second.second];
          queuedDescriptorBytes = saturatingAdd(queuedDescriptorBytes, descriptorBytes);
          queuedDescriptorCount = saturatingAdd(queuedDescriptorCount, descriptorCount);
          device.queuedDescriptorBytes =
            saturatingAdd(device.queuedDescriptorBytes, descriptorBytes);
          device.queuedDescriptorCount =
            saturatingAdd(device.queuedDescriptorCount, descriptorCount);
          ++queuedTasks;
          ++device.queuedTasks;
          if (isMetadataValidation(node->request))
          {
            const bool metadataWorkWasAvailableAfterActive =
              metadataWorkAvailableLocked(device);
            ++device.queuedMetadataValidations;
            ++queuedMetadataValidations;
            if (!metadataWorkWasAvailableAfterActive)
            {
              metadataValidationCapacity = saturatingAdd(
                metadataValidationCapacity, device.metadataValidationLimit);
            }
          }
          node->enqueueDispatch = dispatchCount;
          scope.tasks.push_back(std::move(node));
        }
        else
        {
          ++failedTasks;
          onCancelled = std::move(node->onCancelled);
        }
      }
      else if (disposition == TaskDisposition::Yield)
      {
        onCancelled = std::move(node->onCancelled);
      }
      else
      {
        ++completedTasks;
      }
      if (node)
      {
        removeTaskReservationLocked(device, outstandingReadBufferBytes);
      }
      // Completion, cancellation, or a yielded requeue can make the next
      // metadata task runnable. Update while the device and mutex are owned.
      refreshMetadataDispatchBlockerLocked(device, occupancyTransitionAt);
    }
    if (metadataLimitChanged || metadataDecisionChanged)
    {
      qCInfo(diagnostics::scheduler).noquote()
        << QStringLiteral(
             "device_slot=%1 class=%2 metadata_validation_limit=%3 "
             "metadata_validation_throughput_per_sec=%4 metadata_validation_p95_ns=%5 "
             "metadata_validation_saturation_permille=%6 decision=%7 reason=%8")
             .arg(metadataDeviceSlot)
             .arg(volumeClassName(metadataVolumeClass))
             .arg(currentMetadataLimit)
             .arg(metadataThroughput)
             .arg(metadataP95Nanoseconds)
             .arg(metadataSaturationPermille)
             .arg(
               metadataLimitChanged
                 ? (currentMetadataLimit > previousMetadataLimit ? QStringLiteral("increase")
                                                                  : QStringLiteral("rollback"))
                 : QStringLiteral("steady"))
             .arg(metadataDecisionReason);
      if (metadataLimitChanged)
      {
        workerCondition.notify_all();
      }
    }
    // One released device permit can make at most one additional queued task runnable. Keep state
    // waiters separate so an ordinary file completion does not wake the whole worker pool.
    workerCondition.notify_one();
    stateCondition.notify_all();
    return onCancelled;
  }

  void workerMain(const std::stop_token stopToken, const std::size_t workerIndex)
  {
#ifdef Q_OS_WIN
    // Keep CPU scheduling below normal so the UI and unrelated applications
    // retain headroom. Do not enter THREAD_MODE_BACKGROUND_BEGIN here: Windows
    // also lowers the thread's I/O priority in that mode, which serially
    // throttles the native reads that this scheduler is explicitly balancing
    // across the user's selected devices.
    if (::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL) == FALSE)
    {
      qCWarning(diagnostics::scheduler).noquote()
        << QStringLiteral("scheduler worker below-normal priority failed native_error=%1")
             .arg(::GetLastError());
    }
#endif
    while (!stopToken.stop_requested())
    {
      std::vector<CancelTask> callbacks;
      std::vector<std::unique_ptr<TaskNode>> retiredTasks;
      std::optional<RunningTask> running;
      bool shouldStop = false;
      {
        std::unique_lock lock(mutex);
        bool waitBoundaryExercised = false;
        workerCondition.wait(lock, [&]() {
          const bool ready = closed || stopToken.stop_requested() || hasQueuedLocked();
          if (!ready && !waitBoundaryExercised && config.beforeWorkerWaitForTesting)
          {
            waitBoundaryExercised = true;
            config.beforeWorkerWaitForTesting();
          }
          return ready;
        });
        ++workerWakeups;
        collectCancelledLocked(callbacks, retiredTasks);
        if (!closed && !stopToken.stop_requested())
        {
          running = takeRunnableLocked();
          if (running.has_value() && workerIndex < activeWorkerGroups.size())
          {
            activeWorkerGroups[workerIndex] = running->node->request.taskGroupId;
          }
          if (!running.has_value() && hasQueuedLocked())
          {
            // All queued descriptors are currently reader- or memory-blocked.
            // Permit release, submission, cancellation, reconfiguration, and
            // shutdown all notify this condition, so polling would only burn
            // CPU (up to thousands of wakeups per second on a 16-worker pool).
            workerCondition.wait(lock);
          }
        }
        shouldStop = closed || stopToken.stop_requested();
      }
      retiredTasks.clear();
      for (CancelTask& callback : callbacks)
      {
        invokeCancellation(callback);
      }
      if (!callbacks.empty())
      {
        stateCondition.notify_all();
      }
      if (shouldStop)
      {
        break;
      }
      if (!running.has_value())
      {
        continue;
      }

      bool failed = false;
      TaskDisposition disposition = TaskDisposition::Complete;
      try
      {
        disposition = running->node->task(std::move(running->permit));
      }
      catch (...)
      {
        failed = true;
      }
      const std::uint64_t outstandingReadBufferBytes =
        running->node->request.outstandingReadBufferBytes;
      CancelTask onCancelled = finishTask(
        workerIndex,
        running->deviceIndex,
        outstandingReadBufferBytes,
        running->startedAt,
        failed,
        disposition,
        std::move(running->node));
      if (failed || onCancelled)
      {
        invokeCancellation(onCancelled);
      }
    }
  }

  void publishJoined() noexcept
  {
    {
      std::lock_guard lock(mutex);
      closingThread = {};
      joined = true;
    }
    stateCondition.notify_all();
  }

  Config config;
  mutable std::mutex mutex;
  mutable std::condition_variable workerCondition;
  mutable std::condition_variable stateCondition;
  bool configured = false;
  bool closed = false;
  bool joined = false;
  std::thread::id closingThread;
  ScanVolumePlan plan;
  std::vector<DeviceQueue> devices;
  std::unordered_map<qsizetype, std::pair<std::size_t, std::size_t>> scopeLocations;
  std::unordered_map<std::uint64_t, std::uint64_t> groupCancellationGenerations;
  std::shared_ptr<ResourceGovernor> governor;
  std::vector<std::jthread> workers;
  std::vector<std::optional<std::uint64_t>> activeWorkerGroups;
  std::uint64_t queuedTasks = 0;
  std::uint64_t activeTasks = 0;
  std::uint64_t queuedDescriptorCount = 0;
  std::uint64_t activeDescriptorCount = 0;
  std::uint64_t externalDescriptorCount = 0;
  std::uint64_t queuedDescriptorBytes = 0;
  std::uint64_t activeDescriptorBytes = 0;
  std::uint64_t externalDescriptorBytes = 0;
  std::uint64_t activeOutstandingReadBufferBytes = 0;
  std::multiset<std::uint64_t> readBufferReservations;
  std::uint64_t workerWakeups = 0;
  std::uint64_t rejectedTasks = 0;
  std::uint64_t completedTasks = 0;
  std::uint64_t failedTasks = 0;
  std::uint64_t dispatchCount = 0;
  std::uint64_t cancellationGeneration = 0;
  // Global raw metadata occupancy evidence.  The capacity integral is based
  // on active devices' configured validator limits and capped by the global
  // worker count when accumulated; it is not an admission-saturation metric.
  std::uint64_t activeMetadataValidations = 0;
  std::uint64_t queuedMetadataValidations = 0;
  std::uint64_t metadataValidationCapacity = 0;
  std::uint64_t metadataValidatorBusyNanoseconds = 0;
  std::uint64_t metadataValidatorCapacityNanoseconds = 0;
  std::uint64_t metadataWorkAvailableNanoseconds = 0;
  std::atomic<std::uint64_t> sampledReadBytes{0};
  std::chrono::steady_clock::time_point metadataActivityUpdatedAt{};
  bool metadataActivityClockInitialized = false;
};

unsigned WorkScheduler::workerCountForHardwareConcurrency(const unsigned logicalCpuCount) noexcept
{
  if (logicalCpuCount <= 2U)
  {
    return 1U;
  }
  return std::min(16U, std::max(2U, logicalCpuCount - 2U));
}

std::size_t WorkScheduler::descriptorLimitForWorkers(const unsigned workerCount) noexcept
{
  return std::clamp<std::size_t>(64ULL * std::max(1U, workerCount), 512U, 8192U);
}

WorkScheduler::WorkScheduler() : WorkScheduler(Config{})
{}

WorkScheduler::WorkScheduler(Config config) : m_state(std::make_shared<State>(config))
{
  // Self-destruction from a worker must never need a fallible thread launch.
  // Construct the cycle-free join owner before the first worker exists.
  static_cast<void>(workerJoinReaper());
  m_state->start();
}

WorkScheduler::~WorkScheduler()
{
  close();
}

WorkScheduler::DescriptorLease::DescriptorLease(
  std::shared_ptr<State> state,
  const std::size_t deviceIndex,
  const std::size_t descriptorCount,
  const std::uint64_t queuedDescriptorBytes) noexcept
  : m_state(std::move(state))
  , m_deviceIndex(deviceIndex)
  , m_descriptorCount(descriptorCount)
  , m_queuedDescriptorBytes(queuedDescriptorBytes)
{}

WorkScheduler::DescriptorLease::DescriptorLease(DescriptorLease&& other) noexcept
  : m_state(std::move(other.m_state))
  , m_deviceIndex(std::exchange(other.m_deviceIndex, 0))
  , m_descriptorCount(std::exchange(other.m_descriptorCount, 0))
  , m_queuedDescriptorBytes(std::exchange(other.m_queuedDescriptorBytes, 0))
{}

WorkScheduler::DescriptorLease&
  WorkScheduler::DescriptorLease::operator=(DescriptorLease&& other) noexcept
{
  if (this != &other)
  {
    release();
    m_state = std::move(other.m_state);
    m_deviceIndex = std::exchange(other.m_deviceIndex, 0);
    m_descriptorCount = std::exchange(other.m_descriptorCount, 0);
    m_queuedDescriptorBytes = std::exchange(other.m_queuedDescriptorBytes, 0);
  }
  return *this;
}

WorkScheduler::DescriptorLease::~DescriptorLease() noexcept
{
  release();
}

bool WorkScheduler::DescriptorLease::isValid() const noexcept
{
  return m_state != nullptr && m_descriptorCount != 0 && m_queuedDescriptorBytes != 0;
}

std::size_t WorkScheduler::DescriptorLease::descriptorCount() const noexcept
{
  return m_descriptorCount;
}

std::uint64_t WorkScheduler::DescriptorLease::queuedDescriptorBytes() const noexcept
{
  return m_queuedDescriptorBytes;
}

WorkScheduler::DescriptorLease WorkScheduler::DescriptorLease::splitOff(
  const std::size_t descriptorCount, const std::uint64_t queuedDescriptorBytes) noexcept
{
  if (
    !isValid() || descriptorCount == 0 || queuedDescriptorBytes == 0
    || descriptorCount >= m_descriptorCount || queuedDescriptorBytes >= m_queuedDescriptorBytes)
  {
    return {};
  }
  m_descriptorCount -= descriptorCount;
  m_queuedDescriptorBytes -= queuedDescriptorBytes;
  return DescriptorLease(m_state, m_deviceIndex, descriptorCount, queuedDescriptorBytes);
}

void WorkScheduler::DescriptorLease::release() noexcept
{
  const std::shared_ptr<State> state = std::move(m_state);
  const std::size_t deviceIndex = std::exchange(m_deviceIndex, 0);
  const std::size_t descriptorCount = std::exchange(m_descriptorCount, 0);
  const std::uint64_t descriptorBytes = std::exchange(m_queuedDescriptorBytes, 0);
  if (state == nullptr || descriptorCount == 0 || descriptorBytes == 0)
  {
    return;
  }
  {
    std::lock_guard lock(state->mutex);
    state->releaseExternalDescriptorLocked(deviceIndex, descriptorCount, descriptorBytes);
  }
  // Releasing an external descriptor can unblock several queued read-buffer reservations at once.
  state->workerCondition.notify_all();
  state->stateCondition.notify_all();
}

bool WorkScheduler::configure(ScanVolumePlan plan)
{
  const std::shared_ptr<State> state = m_state;
  if (state == nullptr)
  {
    return false;
  }
  std::lock_guard lock(state->mutex);
  if (
    state->closed || state->queuedTasks != 0 || state->activeTasks != 0
    || state->externalDescriptorCount != 0)
  {
    return false;
  }

  auto governor = std::make_shared<ResourceGovernor>(state->config.governorLimits);
  std::vector<State::DeviceQueue> devices;
  std::unordered_map<qsizetype, std::pair<std::size_t, std::size_t>> locations;
  devices.reserve(static_cast<std::size_t>(plan.devices().size()));
  for (const ScanVolumePlan::Device& planned : plan.devices())
  {
    if (!governor->registerVolume(planned.volume))
    {
      return false;
    }
    State::DeviceQueue device;
    device.device = planned;
    device.lastLoggedReaderLimit = ResourceGovernor::defaultReaderLimit(
      planned.volume.volumeClass, state->config.governorLimits);
    device.metadataValidationLimit = metadataValidationSeed(planned.volume.volumeClass);
    device.metadataValidationMaximum = metadataValidationMaximum(planned.volume.volumeClass);
    device.metadataValidationBestLimit = device.metadataValidationLimit;
    device.metadataValidationFallbackLimit = device.metadataValidationLimit;
    device.metadataDecisionReason = QStringLiteral("awaiting validation samples");
    device.scopes.reserve(static_cast<std::size_t>(planned.scopeIndexes.size()));
    for (const qsizetype scopeIndex : planned.scopeIndexes)
    {
      const std::size_t scopeSlot = device.scopes.size();
      device.scopes.emplace_back(scopeIndex);
      locations.emplace(scopeIndex, std::pair{devices.size(), scopeSlot});
    }
    devices.push_back(std::move(device));
  }

  state->governor->close();
  state->governor = std::move(governor);
  state->plan = std::move(plan);
  state->devices = std::move(devices);
  state->scopeLocations = std::move(locations);
  state->configured = true;
  state->queuedTasks = 0;
  state->activeTasks = 0;
  state->queuedDescriptorCount = 0;
  state->activeDescriptorCount = 0;
  state->externalDescriptorCount = 0;
  state->queuedDescriptorBytes = 0;
  state->activeDescriptorBytes = 0;
  state->externalDescriptorBytes = 0;
  state->activeOutstandingReadBufferBytes = 0;
  state->readBufferReservations.clear();
  state->workerWakeups = 0;
  state->dispatchCount = 0;
  state->rejectedTasks = 0;
  state->completedTasks = 0;
  state->failedTasks = 0;
  state->activeMetadataValidations = 0;
  state->queuedMetadataValidations = 0;
  state->metadataValidationCapacity = 0;
  state->metadataValidatorBusyNanoseconds = 0;
  state->metadataValidatorCapacityNanoseconds = 0;
  state->metadataWorkAvailableNanoseconds = 0;
  state->sampledReadBytes.store(0, std::memory_order_relaxed);
  const auto metadataConfiguredAt = state->nowLocked();
  state->metadataActivityUpdatedAt = metadataConfiguredAt;
  state->metadataActivityClockInitialized = true;
  for (State::DeviceQueue& device : state->devices)
  {
    device.metadataValidatorBusyNanoseconds = 0;
    device.metadataValidatorCapacityNanoseconds = 0;
    device.metadataWorkAvailableNanoseconds = 0;
    device.metadataQueuedDemandNanoseconds = 0;
    device.metadataQueuedDemandBusyNanoseconds = 0;
    device.metadataQueuedDemandCapacityNanoseconds = 0;
    device.metadataActivityUpdatedAt = metadataConfiguredAt;
    device.metadataActivityClockInitialized = true;
  }
  QStringList slotSummaries;
  qsizetype scopeCount = 0;
  slotSummaries.reserve(static_cast<qsizetype>(state->devices.size()));
  for (const State::DeviceQueue& device : std::as_const(state->devices))
  {
    const qsizetype deviceScopeCount = static_cast<qsizetype>(device.scopes.size());
    scopeCount += deviceScopeCount;
    slotSummaries.push_back(QStringLiteral("%1:%2:scopes=%3:readers=%4:validations=%5")
                              .arg(device.device.slot)
                              .arg(volumeClassName(device.device.volume.volumeClass))
                              .arg(deviceScopeCount)
                              .arg(device.lastLoggedReaderLimit)
                              .arg(device.metadataValidationLimit));
  }
  qCInfo(diagnostics::scheduler).noquote()
    << QStringLiteral(
         "configured workers=%1 devices=%2 scopes=%3 descriptor_limit=%4 "
         "global_admission_bytes=%5 slots=[%6]")
         .arg(state->config.workerCount)
         .arg(state->devices.size())
         .arg(scopeCount)
         .arg(state->config.descriptorLimit)
         .arg(state->globalAdmissionLimit())
         .arg(slotSummaries.join(u','));
  state->workerCondition.notify_all();
  state->stateCondition.notify_all();
  return true;
}

WorkScheduler::DescriptorAcquireResult WorkScheduler::reserveDescriptors(
  const DescriptorRequest& request, const std::stop_token& stopToken)
{
  return reserveDescriptorsImpl(request, stopToken, false);
}

WorkScheduler::DescriptorAcquireResult
  WorkScheduler::tryReserveDescriptors(const DescriptorRequest& request)
{
  return reserveDescriptorsImpl(request, {}, true);
}

WorkScheduler::DescriptorAcquireResult WorkScheduler::reserveDescriptorsImpl(
  const DescriptorRequest& request, const std::stop_token& stopToken, const bool tryOnly)
{
  const std::shared_ptr<State> state = m_state;
  if (state == nullptr)
  {
    return {DescriptorAcquireOutcome::Closed, {}};
  }
  if (request.scopeIndex < 0 || request.descriptorCount == 0 || request.queuedDescriptorBytes == 0)
  {
    return {DescriptorAcquireOutcome::InvalidRequest, {}};
  }
  if (stopToken.stop_requested())
  {
    return {DescriptorAcquireOutcome::Cancelled, {}};
  }

  const std::weak_ptr<State> weakState = state;
  std::stop_callback wakeOnStop(stopToken, [weakState]() {
    if (const std::shared_ptr<State> lockedState = weakState.lock())
    {
      // Synchronize with the predicate-to-wait transition. A bare notify can
      // otherwise run after the predicate check but before wait registration,
      // leaving a cancelled reservation asleep indefinitely.
      {
        std::lock_guard barrier(lockedState->mutex);
      }
      lockedState->stateCondition.notify_all();
    }
  });
  std::unique_lock lock(state->mutex);
  while (true)
  {
    if (state->closed)
    {
      return {DescriptorAcquireOutcome::Closed, {}};
    }
    if (!state->configured)
    {
      return {DescriptorAcquireOutcome::NotConfigured, {}};
    }
    const auto location = state->scopeLocations.find(request.scopeIndex);
    if (location == state->scopeLocations.end())
    {
      return {DescriptorAcquireOutcome::UnknownScope, {}};
    }
    if (
      request.descriptorCount > state->config.descriptorLimit
      || request.queuedDescriptorBytes > state->globalAdmissionLimit()
      || request.queuedDescriptorBytes > state->config.governorLimits.perVolumeOutstandingBytes)
    {
      return {DescriptorAcquireOutcome::InvalidRequest, {}};
    }
    if (stopToken.stop_requested())
    {
      return {DescriptorAcquireOutcome::Cancelled, {}};
    }

    State::DeviceQueue& device = state->devices[location->second.first];
    if (
      state->canAdmitExternalDescriptorLocked(
        device, request.descriptorCount, request.queuedDescriptorBytes))
    {
      state->externalDescriptorCount =
        saturatingAdd(state->externalDescriptorCount, request.descriptorCount);
      state->externalDescriptorBytes =
        saturatingAdd(state->externalDescriptorBytes, request.queuedDescriptorBytes);
      device.externalDescriptorCount =
        saturatingAdd(device.externalDescriptorCount, request.descriptorCount);
      device.externalDescriptorBytes =
        saturatingAdd(device.externalDescriptorBytes, request.queuedDescriptorBytes);
      return {
        DescriptorAcquireOutcome::Acquired,
        DescriptorLease(
          state, location->second.first, request.descriptorCount, request.queuedDescriptorBytes)};
    }
    if (tryOnly)
    {
      return {DescriptorAcquireOutcome::WouldBlock, {}};
    }
    if (state->config.beforeDescriptorWaitForTesting)
    {
      state->config.beforeDescriptorWaitForTesting();
    }
    state->stateCondition.wait(lock);
  }
}

WorkScheduler::SubmitOutcome
  WorkScheduler::submit(TaskRequest request, Task task, CancelTask onCancelled)
{
  if (!task)
  {
    return SubmitOutcome::InvalidRequest;
  }
  return submitResumableImpl(
    std::move(request),
    [oneShot = std::move(task)](ResourceGovernor::Permit permit) mutable {
      oneShot(std::move(permit));
      return TaskDisposition::Complete;
    },
    std::move(onCancelled),
    nullptr);
}

WorkScheduler::SubmitOutcome WorkScheduler::submitReplacingDescriptors(
  TaskRequest request, DescriptorLease& replacedDescriptor, Task task, CancelTask onCancelled)
{
  if (!task || !replacedDescriptor)
  {
    return SubmitOutcome::InvalidRequest;
  }
  return submitResumableImpl(
    std::move(request),
    [oneShot = std::move(task)](ResourceGovernor::Permit permit) mutable {
      oneShot(std::move(permit));
      return TaskDisposition::Complete;
    },
    std::move(onCancelled),
    &replacedDescriptor);
}

WorkScheduler::SubmitOutcome
  WorkScheduler::submitResumable(TaskRequest request, ResumableTask task, CancelTask onCancelled)
{
  return submitResumableImpl(std::move(request), std::move(task), std::move(onCancelled), nullptr);
}

WorkScheduler::SubmitOutcome WorkScheduler::submitResumableImpl(
  TaskRequest request,
  ResumableTask task,
  CancelTask onCancelled,
  DescriptorLease* replacedDescriptor)
{
  const std::shared_ptr<State> state = m_state;
  if (state == nullptr)
  {
    return SubmitOutcome::Closed;
  }
  if (
    !task || request.scopeIndex < 0 || request.descriptorCount == 0
    || static_cast<std::size_t>(request.workload) >= ResourceGovernor::WorkloadClassCount)
  {
    return SubmitOutcome::InvalidRequest;
  }
  if (request.stopToken.stop_requested())
  {
    invokeCancellation(onCancelled);
    return SubmitOutcome::Cancelled;
  }
  const std::uint64_t requestAdmissionBytes =
    saturatingAdd(request.queuedDescriptorBytes, request.outstandingReadBufferBytes);
  if (
    request.queuedDescriptorBytes == 0 || request.descriptorCount > state->config.descriptorLimit
    || request.queuedDescriptorBytes > state->config.queuedDescriptorBytesLimit
    || request.outstandingReadBufferBytes > PerDeviceOutstandingBytes
    || requestAdmissionBytes > state->globalAdmissionLimit()
    || requestAdmissionBytes > state->config.governorLimits.perVolumeOutstandingBytes)
  {
    return SubmitOutcome::InvalidRequest;
  }
  auto node = std::make_unique<State::TaskNode>();
  std::unique_ptr<State::TaskNode::StopWakeCallback> wakeOnStop;
  if (request.stopToken.stop_possible())
  {
    wakeOnStop = std::make_unique<State::TaskNode::StopWakeCallback>(
      request.stopToken, std::function<void()>{[weakState = std::weak_ptr<State>(state)]() {
        if (const std::shared_ptr<State> locked = weakState.lock())
        {
          // Synchronize with the worker's collect-cancelled / blocked-wait
          // transition. Without this mutex barrier, a stop notification could
          // land immediately before the unpredicated permit-blocked wait and
          // be lost indefinitely.
          {
            const std::lock_guard synchronize(locked->mutex);
          }
          locked->workerCondition.notify_all();
        }
      }});
  }
  bool replacedDescriptorReservation = false;

  {
    std::lock_guard lock(state->mutex);
    if (state->closed)
    {
      return SubmitOutcome::Closed;
    }
    if (!state->configured)
    {
      return SubmitOutcome::NotConfigured;
    }
    const auto location = state->scopeLocations.find(request.scopeIndex);
    if (location == state->scopeLocations.end())
    {
      return SubmitOutcome::UnknownScope;
    }
    State::DeviceQueue& device = state->devices[location->second.first];
    const bool metadataRequest = isMetadataValidation(request);
    const bool metadataWorkWasAvailable =
      metadataRequest && State::metadataWorkAvailableLocked(device);
    const auto metadataTransitionAt = metadataRequest ? state->nowLocked()
                                                       : std::chrono::steady_clock::time_point{};
    if (metadataRequest)
    {
      state->beginMetadataTransitionLocked(device, metadataTransitionAt);
    }
    std::uint64_t replacedDescriptorCount = 0;
    std::uint64_t replacedDescriptorBytes = 0;
    if (replacedDescriptor != nullptr)
    {
      if (
        !replacedDescriptor->isValid() || replacedDescriptor->m_state.get() != state.get()
        || replacedDescriptor->m_deviceIndex != location->second.first)
      {
        return SubmitOutcome::InvalidRequest;
      }
      replacedDescriptorCount = replacedDescriptor->m_descriptorCount;
      replacedDescriptorBytes = replacedDescriptor->m_queuedDescriptorBytes;
    }
    const auto subtract = [](const std::uint64_t value, const std::uint64_t removed) {
      return removed <= value ? value - removed : 0;
    };
    const std::uint64_t admittedDescriptorCount =
      subtract(state->admittedDescriptorCountLocked(), replacedDescriptorCount);
    const std::uint64_t globalAdmissionBytes =
      subtract(state->admittedMemoryBytesLocked(), replacedDescriptorBytes);
    const std::uint64_t deviceAdmissionBytes =
      subtract(State::admittedMemoryBytesLocked(device), replacedDescriptorBytes);
    const std::uint64_t acceptedDescriptorBytes =
      subtract(state->acceptedDescriptorBytesLocked(), replacedDescriptorBytes);
    const std::uint64_t deviceAcceptedDescriptorBytes =
      subtract(State::acceptedDescriptorBytesLocked(device), replacedDescriptorBytes);
    const std::uint64_t acceptedDescriptorBytesAfterSubmit =
      saturatingAdd(acceptedDescriptorBytes, request.queuedDescriptorBytes);
    const std::uint64_t deviceAcceptedDescriptorBytesAfterSubmit =
      saturatingAdd(deviceAcceptedDescriptorBytes, request.queuedDescriptorBytes);
    const std::uint64_t reservedReadBufferBytesAfterSubmit = std::max(
      State::maximumReadBufferReservation(state->readBufferReservations),
      request.outstandingReadBufferBytes);
    const std::uint64_t deviceReservedReadBufferBytesAfterSubmit = std::max(
      State::maximumReadBufferReservation(device.readBufferReservations),
      request.outstandingReadBufferBytes);
    if (
      saturatingAdd(admittedDescriptorCount, request.descriptorCount)
        > state->config.descriptorLimit
      || saturatingAdd(globalAdmissionBytes, request.queuedDescriptorBytes)
           > state->globalAdmissionLimit()
      || saturatingAdd(deviceAdmissionBytes, request.queuedDescriptorBytes)
           > state->config.governorLimits.perVolumeOutstandingBytes
      || saturatingAdd(acceptedDescriptorBytesAfterSubmit, reservedReadBufferBytesAfterSubmit)
           > state->globalAdmissionLimit()
      || saturatingAdd(
           deviceAcceptedDescriptorBytesAfterSubmit, deviceReservedReadBufferBytesAfterSubmit)
           > state->config.governorLimits.perVolumeOutstandingBytes)
    {
      ++state->rejectedTasks;
      return SubmitOutcome::QueueFull;
    }
    node->request = std::move(request);
    node->task = std::move(task);
    node->onCancelled = std::move(onCancelled);
    node->wakeOnStop = std::move(wakeOnStop);
    // Construct every potentially allocating node-owned object before
    // consuming a caller-owned replacement lease. If allocation fails, the
    // atomic replacement contract still leaves that lease with its caller.
    if (replacedDescriptor != nullptr)
    {
      state->releaseExternalDescriptorLocked(
        location->second.first, replacedDescriptorCount, replacedDescriptorBytes);
      replacedDescriptor->m_state.reset();
      replacedDescriptor->m_deviceIndex = 0;
      replacedDescriptor->m_descriptorCount = 0;
      replacedDescriptor->m_queuedDescriptorBytes = 0;
    }
    node->enqueueDispatch = state->dispatchCount;
    node->cancellationGeneration = state->cancellationGeneration;
    node->groupCancellationGeneration =
      state->groupCancellationGenerationLocked(node->request.taskGroupId);
    device.scopes[location->second.second].tasks.push_back(std::move(node));
    state->addTaskReservationLocked(
      device, device.scopes[location->second.second].tasks.back()->request);
    const std::size_t acceptedDescriptorCount =
      device.scopes[location->second.second].tasks.back()->request.descriptorCount;
    ++state->queuedTasks;
    ++device.queuedTasks;
    state->queuedDescriptorCount =
      saturatingAdd(state->queuedDescriptorCount, acceptedDescriptorCount);
    device.queuedDescriptorCount =
      saturatingAdd(device.queuedDescriptorCount, acceptedDescriptorCount);
    state->queuedDescriptorBytes = saturatingAdd(
      state->queuedDescriptorBytes,
      device.scopes[location->second.second].tasks.back()->request.queuedDescriptorBytes);
    device.queuedDescriptorBytes = saturatingAdd(
      device.queuedDescriptorBytes,
      device.scopes[location->second.second].tasks.back()->request.queuedDescriptorBytes);
    if (metadataRequest)
    {
      ++device.queuedMetadataValidations;
      ++state->queuedMetadataValidations;
      state->finishMetadataTransitionLocked(
        device, metadataWorkWasAvailable, metadataTransitionAt);
    }
    replacedDescriptorReservation = replacedDescriptor != nullptr;
  }
  // A submission contributes one task; one sleeping worker is sufficient. Repeated submissions
  // naturally wake the additional workers needed for independent devices/readers.
  state->workerCondition.notify_one();
  if (replacedDescriptorReservation)
  {
    // A replacement may consume fewer descriptors or bytes than the external
    // lease it atomically retires. Descriptor waiters sleep on the state-only
    // condition and must observe that newly available admission immediately.
    state->stateCondition.notify_all();
  }
  return SubmitOutcome::Accepted;
}

void WorkScheduler::cancelPending() noexcept
{
  const std::shared_ptr<State> state = m_state;
  if (state == nullptr)
  {
    return;
  }
  std::vector<CancelTask> callbacks;
  std::vector<std::unique_ptr<State::TaskNode>> retiredTasks;
  {
    std::lock_guard lock(state->mutex);
    if (!state->closed)
    {
      ++state->cancellationGeneration;
      state->collectAllLocked(callbacks, retiredTasks);
#ifdef Q_OS_WIN
      // Serialize native_handle access with close(), which transitions to
      // closed under this same mutex before requesting stop and joining.
      interruptSynchronousIo(state->workers);
#endif
    }
  }
  retiredTasks.clear();
  for (CancelTask& callback : callbacks)
  {
    invokeCancellation(callback);
  }
  state->workerCondition.notify_all();
  state->stateCondition.notify_all();
}

void WorkScheduler::cancelPending(const TaskGroupId taskGroupId) noexcept
{
  const std::shared_ptr<State> state = m_state;
  if (state == nullptr)
  {
    return;
  }
  std::vector<CancelTask> callbacks;
  std::vector<std::unique_ptr<State::TaskNode>> retiredTasks;
  {
    std::lock_guard lock(state->mutex);
    if (!state->closed)
    {
      ++state->groupCancellationGenerations[taskGroupId];
      state->collectGroupLocked(taskGroupId, callbacks, retiredTasks);
#ifdef Q_OS_WIN
      // Serialize native_handle access with close(), which transitions to
      // closed under this same mutex before requesting stop and joining.
      interruptSynchronousIo(state->workers, state->activeWorkerGroups, taskGroupId);
#endif
    }
  }
  retiredTasks.clear();
  for (CancelTask& callback : callbacks)
  {
    invokeCancellation(callback);
  }
  state->workerCondition.notify_all();
  state->stateCondition.notify_all();
}

bool WorkScheduler::waitForIdle(const std::chrono::milliseconds timeout) const
{
  const std::shared_ptr<State> state = m_state;
  if (state == nullptr)
  {
    return true;
  }
  std::unique_lock lock(state->mutex);
  return state->stateCondition.wait_for(
    lock, timeout, [&]() { return state->queuedTasks == 0 && state->activeTasks == 0; });
}

bool WorkScheduler::waitForIdle(
  const TaskGroupId taskGroupId, const std::chrono::milliseconds timeout) const
{
  const std::shared_ptr<State> state = m_state;
  if (state == nullptr)
  {
    return true;
  }
  std::unique_lock lock(state->mutex);
  return state->stateCondition.wait_for(
    lock, timeout, [&]() { return state->groupIdleLocked(taskGroupId); });
}

void WorkScheduler::waitForIdle() const noexcept
{
  const std::shared_ptr<State> state = m_state;
  if (state == nullptr)
  {
    return;
  }
  std::unique_lock lock(state->mutex);
  state->stateCondition.wait(
    lock, [&]() { return state->queuedTasks == 0 && state->activeTasks == 0; });
}

void WorkScheduler::waitForIdle(const TaskGroupId taskGroupId) const noexcept
{
  const std::shared_ptr<State> state = m_state;
  if (state == nullptr)
  {
    return;
  }
  std::unique_lock lock(state->mutex);
  state->stateCondition.wait(lock, [&]() { return state->groupIdleLocked(taskGroupId); });
}

void WorkScheduler::recordReadSample(
  const QString& deviceKey, const ResourceGovernor::NativeReadSample& sample) noexcept
{
  const std::shared_ptr<State> state = m_state;
  const std::shared_ptr<ResourceGovernor> governor = resourceGovernor();
  if (state == nullptr || !governor)
  {
    return;
  }
  const ResourceGovernor::ReadSampleResult sampleResult =
    governor->recordReadSample(deviceKey, sample);
  if (!sampleResult.accepted)
  {
    return;
  }
  // The governor has accepted this native-read sample.  Keep a scheduler-
  // scoped cumulative byte counter before the diagnostic cadence early return;
  // normal reads must not acquire the scheduler mutex just to feed the
  // lightweight progress snapshot.
  saturatingAtomicAdd(state->sampledReadBytes, sample.bytesRead);
  // ResourceGovernor evaluates adaptive limits every 16 successful samples.
  // Intermediate samples cannot change a reader limit, so avoid serializing
  // active hash workers on the scheduler mutex for them.
  if ((sampleResult.readSampleCount % 16U) != 0U)
  {
    return;
  }
  const QString canonicalKey = canonicalDeviceKey(deviceKey);
  qsizetype slot = -1;
  ResourceGovernor::VolumeClass volumeClass = ResourceGovernor::VolumeClass::Unknown;
  std::uint64_t queueDepth = 0;
  QString decision;
  bool shouldLog = false;
  bool readerLimitChanged = false;
  {
    std::lock_guard lock(state->mutex);
    const auto device = std::find_if(
      state->devices.begin(), state->devices.end(), [&](const State::DeviceQueue& item) {
        return item.device.volume.key == canonicalKey;
      });
    if (device == state->devices.end())
    {
      return;
    }
    readerLimitChanged = device->lastLoggedReaderLimit != 0
                         && device->lastLoggedReaderLimit != sampleResult.readerLimit;
    constexpr std::uint64_t kSteadyDiagnosticByteInterval = 256ULL * 1024ULL * 1024ULL;
    constexpr auto kSteadyDiagnosticTimeInterval = std::chrono::seconds(1);
    const bool firstDiagnostic = device->lastLoggedReadSampleCount == 0;
    const bool byteIntervalReached =
      sampleResult.sampledReadBytes >= device->lastLoggedReadBytes
      && sampleResult.sampledReadBytes - device->lastLoggedReadBytes
           >= kSteadyDiagnosticByteInterval;
    const bool timeIntervalReached =
      device->lastLoggedReadCompletedAt != std::chrono::steady_clock::time_point{}
      && sample.completedAt >= device->lastLoggedReadCompletedAt + kSteadyDiagnosticTimeInterval;
    shouldLog =
      readerLimitChanged || firstDiagnostic || byteIntervalReached || timeIntervalReached;
    if (!shouldLog)
    {
      return;
    }
    if (readerLimitChanged)
    {
      decision = sampleResult.readerLimit > device->lastLoggedReaderLimit
                   ? QStringLiteral("increase")
                   : QStringLiteral("downshift");
    }
    else
    {
      decision = QStringLiteral("steady");
    }
    device->lastLoggedReadSampleCount = sampleResult.readSampleCount;
    device->lastLoggedReadBytes = sampleResult.sampledReadBytes;
    device->lastLoggedReadCompletedAt = sample.completedAt;
    device->lastLoggedReaderLimit = sampleResult.readerLimit;
    slot = device->device.slot;
    volumeClass = device->device.volume.volumeClass;
    queueDepth = device->queuedTasks;
  }

  if (readerLimitChanged)
  {
    // Workers that found only reader-blocked descriptors sleep on the
    // scheduler condition, not the governor's internal condition. Wake them
    // immediately so an adaptive increase is exercised during its trial
    // window instead of waiting for a whole file task to finish.
    state->workerCondition.notify_all();
  }

  qCInfo(diagnostics::scheduler).noquote()
    << QStringLiteral(
         "device_slot=%1 class=%2 readers=%3 active_readers=%4 throughput_bps=%5 "
         "p95_ns_per_mib=%6 queue_depth=%7 decision=%8")
         .arg(slot)
         .arg(volumeClassName(volumeClass))
         .arg(sampleResult.readerLimit)
         .arg(sampleResult.activeReaders)
         .arg(sampleResult.recentReadBytesPerSecond)
         .arg(sampleResult.p95NanosecondsPerMiB)
         .arg(queueDepth)
         .arg(decision);
}

void WorkScheduler::recordReadFailure(const QString& deviceKey) noexcept
{
  const std::shared_ptr<State> state = m_state;
  const std::shared_ptr<ResourceGovernor> governor = resourceGovernor();
  if (state == nullptr || !governor)
  {
    return;
  }
  governor->recordReadFailure(deviceKey);
  const ResourceGovernor::TelemetrySnapshot governorTelemetry = governor->telemetrySnapshot();
  const QString canonicalKey = canonicalDeviceKey(deviceKey);
  const auto volume = std::find_if(
    governorTelemetry.volumes.cbegin(),
    governorTelemetry.volumes.cend(),
    [&](const ResourceGovernor::VolumeTelemetry& item) { return item.key == canonicalKey; });
  if (volume == governorTelemetry.volumes.cend())
  {
    return;
  }

  qsizetype slot = -1;
  ResourceGovernor::VolumeClass volumeClass = ResourceGovernor::VolumeClass::Unknown;
  std::uint64_t queueDepth = 0;
  {
    std::lock_guard lock(state->mutex);
    const auto device = std::find_if(
      state->devices.begin(), state->devices.end(), [&](const State::DeviceQueue& item) {
        return item.device.volume.key == canonicalKey;
      });
    if (device == state->devices.end() || device->lastLoggedReaderLimit == volume->readerLimit)
    {
      return;
    }
    device->lastLoggedReaderLimit = volume->readerLimit;
    slot = device->device.slot;
    volumeClass = device->device.volume.volumeClass;
    queueDepth = device->queuedTasks;
  }
  qCInfo(diagnostics::scheduler).noquote()
    << QStringLiteral(
         "device_slot=%1 class=%2 readers=%3 active_readers=%4 throughput_bps=%5 "
         "p95_ns_per_mib=%6 queue_depth=%7 decision=downshift")
         .arg(slot)
         .arg(volumeClassName(volumeClass))
         .arg(volume->readerLimit)
         .arg(volume->activeReaders)
         .arg(volume->recentReadBytesPerSecond)
         .arg(volume->p95NanosecondsPerMiB)
         .arg(queueDepth);
}

WorkScheduler::TelemetrySnapshot WorkScheduler::telemetrySnapshot() const
{
  TelemetrySnapshot snapshot;
  const std::shared_ptr<State> state = m_state;
  if (state == nullptr)
  {
    snapshot.closed = true;
    return snapshot;
  }

  std::shared_ptr<ResourceGovernor> governor;
  QVector<QString> deviceKeys;
  {
    std::lock_guard lock(state->mutex);
    const auto metadataTelemetryAt = state->nowLocked();
    for (State::DeviceQueue& device : state->devices)
    {
      state->accountMetadataActivityLocked(device, metadataTelemetryAt);
    }
    state->accountMetadataActivityLocked(metadataTelemetryAt);
    snapshot.workerCount = state->config.workerCount;
    snapshot.descriptorLimit = state->config.descriptorLimit;
    snapshot.queuedTasks = state->queuedTasks;
    snapshot.activeTasks = state->activeTasks;
    snapshot.admittedDescriptorCount = state->admittedDescriptorCountLocked();
    snapshot.externalDescriptorCount = state->externalDescriptorCount;
    snapshot.queuedDescriptorBytes = state->queuedDescriptorBytes;
    snapshot.activeDescriptorBytes = state->activeDescriptorBytes;
    snapshot.externalDescriptorBytes = state->externalDescriptorBytes;
    snapshot.activeOutstandingReadBufferBytes = state->activeOutstandingReadBufferBytes;
    snapshot.admittedMemoryBytes = state->admittedMemoryBytesLocked();
    snapshot.workerWakeups = state->workerWakeups;
    snapshot.rejectedTasks = state->rejectedTasks;
    snapshot.completedTasks = state->completedTasks;
    snapshot.failedTasks = state->failedTasks;
    snapshot.activeMetadataValidations = state->activeMetadataValidations;
    snapshot.queuedMetadataValidations = state->queuedMetadataValidations;
    snapshot.metadataValidatorBusyNanoseconds = state->metadataValidatorBusyNanoseconds;
    snapshot.metadataValidatorCapacityNanoseconds =
      state->metadataValidatorCapacityNanoseconds;
    snapshot.metadataWorkAvailableNanoseconds = state->metadataWorkAvailableNanoseconds;
    snapshot.configured = state->configured;
    snapshot.closed = state->closed;
    snapshot.devices.reserve(static_cast<qsizetype>(state->devices.size()));
    deviceKeys.reserve(static_cast<qsizetype>(state->devices.size()));
    for (const State::DeviceQueue& device : state->devices)
    {
      DeviceTelemetry telemetry;
      telemetry.slot = device.device.slot;
      telemetry.volumeClass = device.device.volume.volumeClass;
      telemetry.queuedTasks = device.queuedTasks;
      telemetry.activeTasks = device.activeTasks;
      telemetry.metadataValidationLimit = device.metadataValidationLimit;
      telemetry.metadataValidationBestLimit = device.metadataValidationBestLimit;
      telemetry.activeMetadataValidations = device.activeMetadataValidations;
      telemetry.queuedMetadataValidations = device.queuedMetadataValidations;
      telemetry.completedMetadataValidations = device.completedMetadataValidations;
      telemetry.metadataValidationRetryAfterCompletion =
        device.metadataTrialRetryAfterCompletion;
      telemetry.metadataValidationThroughputPerSecond =
        device.latestMetadataThroughputPerSecond;
      telemetry.metadataValidationP95Nanoseconds = device.latestMetadataP95Nanoseconds;
      telemetry.metadataValidationSaturationPermille =
        device.latestMetadataSaturationPermille;
      telemetry.metadataValidatorBusyNanoseconds =
        device.metadataValidatorBusyNanoseconds;
      telemetry.metadataValidatorCapacityNanoseconds =
        device.metadataValidatorCapacityNanoseconds;
      telemetry.metadataWorkAvailableNanoseconds =
        device.metadataWorkAvailableNanoseconds;
      telemetry.metadataQueuedDemandNanoseconds = device.metadataQueuedDemandNanoseconds;
      telemetry.metadataQueuedDemandBusyNanoseconds =
        device.metadataQueuedDemandBusyNanoseconds;
      telemetry.metadataQueuedDemandCapacityNanoseconds =
        device.metadataQueuedDemandCapacityNanoseconds;
      telemetry.metadataValidationWindowSamples =
        static_cast<std::uint32_t>(std::min<std::uint64_t>(
          device.metadataWindowSampleCount, std::numeric_limits<std::uint32_t>::max()));
      telemetry.metadataValidationStoredSamples =
        static_cast<std::uint32_t>(std::min<std::size_t>(
          device.metadataSamples.size(), std::numeric_limits<std::uint32_t>::max()));
      telemetry.metadataValidationSaturatedWindows = device.metadataSaturatedWindowCount;
      telemetry.metadataValidationRegressionWindows = device.metadataRegressionWindowCount;
      telemetry.metadataValidationTrialWindows = device.metadataTrialWindowCount;
      telemetry.metadataValidationTrialActive = device.metadataIncreaseTrial;
      telemetry.metadataValidationPathological = device.metadataPathological;
      telemetry.metadataValidationDecisionReason = device.metadataDecisionReason;
      telemetry.metadataDispatchBlocker = device.metadataDispatchBlocker;
      telemetry.metadataLastDispatchBlocker = device.metadataLastDispatchBlocker;
      telemetry.metadataDispatchBlockCount = device.metadataDispatchBlockCount;
      telemetry.metadataDispatchBlockedNanoseconds = saturatingAdd(
        device.metadataDispatchBlockedNanoseconds,
        device.metadataDispatchBlocker == WorkScheduler::MetadataDispatchBlocker::None
          || !device.metadataDispatchBlockedSince.has_value()
          ? 0
          : State::elapsedNanoseconds(
              metadataTelemetryAt, *device.metadataDispatchBlockedSince));
      telemetry.metadataDispatchBlockerAgeNanoseconds =
        device.metadataDispatchBlocker == WorkScheduler::MetadataDispatchBlocker::None
          || !device.metadataDispatchBlockedSince.has_value()
          ? 0
          : State::elapsedNanoseconds(metadataTelemetryAt, *device.metadataDispatchBlockedSince);
      telemetry.admittedDescriptorCount = State::admittedDescriptorCountLocked(device);
      telemetry.externalDescriptorCount = device.externalDescriptorCount;
      telemetry.queuedDescriptorBytes = device.queuedDescriptorBytes;
      telemetry.activeDescriptorBytes = device.activeDescriptorBytes;
      telemetry.externalDescriptorBytes = device.externalDescriptorBytes;
      telemetry.activeOutstandingReadBufferBytes = device.activeOutstandingReadBufferBytes;
      telemetry.admittedMemoryBytes = State::admittedMemoryBytesLocked(device);
      telemetry.scopeCount = static_cast<std::uint64_t>(device.scopes.size());
      snapshot.devices.push_back(std::move(telemetry));
      deviceKeys.push_back(device.device.volume.key);
    }
    governor = state->governor;
  }

  const ResourceGovernor::TelemetrySnapshot governorTelemetry = governor->telemetrySnapshot();
  for (qsizetype index = 0; index < snapshot.devices.size(); ++index)
  {
    const QString& key = deviceKeys.at(index);
    const auto match = std::find_if(
      governorTelemetry.volumes.cbegin(),
      governorTelemetry.volumes.cend(),
      [&](const ResourceGovernor::VolumeTelemetry& volume) { return volume.key == key; });
    if (match == governorTelemetry.volumes.cend())
    {
      continue;
    }
    DeviceTelemetry& telemetry = snapshot.devices[index];
    telemetry.readerLimit = match->readerLimit;
    telemetry.activeReaders = match->activeReaders;
    telemetry.sampledReadBytes = match->sampledReadBytes;
    telemetry.sampledReadNanoseconds = match->sampledReadNanoseconds;
    telemetry.recentReadBytesPerSecond = match->recentReadBytesPerSecond;
    telemetry.p95NanosecondsPerMiB = match->p95NanosecondsPerMiB;
    telemetry.ioFailures = match->ioFailures;
  }
  return snapshot;
}

WorkScheduler::MetadataUtilizationSnapshot
  WorkScheduler::metadataUtilizationSnapshot() const
{
  MetadataUtilizationSnapshot snapshot;
  const std::shared_ptr<State> state = m_state;
  if (state == nullptr)
  {
    snapshot.closed = true;
    return snapshot;
  }

  std::lock_guard lock(state->mutex);
  const auto metadataTelemetryAt = state->nowLocked();
  for (State::DeviceQueue& device : state->devices)
  {
    state->accountMetadataActivityLocked(device, metadataTelemetryAt);
  }
  state->accountMetadataActivityLocked(metadataTelemetryAt);
  snapshot.workerCount = state->config.workerCount;
  snapshot.activeMetadataValidations = state->activeMetadataValidations;
  snapshot.queuedMetadataValidations = state->queuedMetadataValidations;
  snapshot.sampledReadBytes = state->sampledReadBytes.load(std::memory_order_relaxed);
  snapshot.metadataValidatorBusyNanoseconds = state->metadataValidatorBusyNanoseconds;
  snapshot.metadataValidatorCapacityNanoseconds =
    state->metadataValidatorCapacityNanoseconds;
  snapshot.metadataWorkAvailableNanoseconds = state->metadataWorkAvailableNanoseconds;
  snapshot.configured = state->configured;
  snapshot.closed = state->closed;
  snapshot.devices.reserve(static_cast<qsizetype>(state->devices.size()));
  for (const State::DeviceQueue& device : state->devices)
  {
    snapshot.devices.push_back(MetadataUtilizationDeviceSnapshot{
      .slot = device.device.slot,
      .metadataValidationLimit = device.metadataValidationLimit,
      .activeMetadataValidations = device.activeMetadataValidations,
      .queuedMetadataValidations = device.queuedMetadataValidations,
      .metadataValidatorBusyNanoseconds = device.metadataValidatorBusyNanoseconds,
      .metadataValidatorCapacityNanoseconds = device.metadataValidatorCapacityNanoseconds,
      .metadataWorkAvailableNanoseconds = device.metadataWorkAvailableNanoseconds,
      .metadataQueuedDemandNanoseconds = device.metadataQueuedDemandNanoseconds,
      .metadataQueuedDemandBusyNanoseconds = device.metadataQueuedDemandBusyNanoseconds,
      .metadataQueuedDemandCapacityNanoseconds =
        device.metadataQueuedDemandCapacityNanoseconds,
      .metadataDispatchBlocker = device.metadataDispatchBlocker,
      .metadataLastDispatchBlocker = device.metadataLastDispatchBlocker,
      .metadataDispatchBlockCount = device.metadataDispatchBlockCount,
      .metadataDispatchBlockedNanoseconds = saturatingAdd(
        device.metadataDispatchBlockedNanoseconds,
        device.metadataDispatchBlocker == WorkScheduler::MetadataDispatchBlocker::None
          || !device.metadataDispatchBlockedSince.has_value()
          ? 0
          : State::elapsedNanoseconds(
              metadataTelemetryAt, *device.metadataDispatchBlockedSince)),
      .metadataDispatchBlockerAgeNanoseconds =
        device.metadataDispatchBlocker == WorkScheduler::MetadataDispatchBlocker::None
          || !device.metadataDispatchBlockedSince.has_value()
          ? 0
          : State::elapsedNanoseconds(metadataTelemetryAt, *device.metadataDispatchBlockedSince),
    });
  }
  return snapshot;
}

WorkScheduler::MetadataAdmissionSnapshot
  WorkScheduler::metadataAdmissionSnapshot(const qsizetype deviceSlot) const
{
  MetadataAdmissionSnapshot snapshot;
  const std::shared_ptr<State> state = m_state;
  if (state == nullptr || deviceSlot < 0)
  {
    return snapshot;
  }

  const std::lock_guard lock(state->mutex);
  const std::size_t index = static_cast<std::size_t>(deviceSlot);
  if (state->closed || !state->configured || index >= state->devices.size())
  {
    return snapshot;
  }

  const State::DeviceQueue& device = state->devices[index];
  const auto metadataTelemetryAt = state->nowLocked();
  snapshot.valid = true;
  snapshot.queuedMetadataValidations = device.queuedMetadataValidations;
  snapshot.metadataValidationLimit = device.metadataValidationLimit;
  snapshot.activeMetadataValidations = device.activeMetadataValidations;
  snapshot.completedMetadataValidations = device.completedMetadataValidations;
  snapshot.metadataValidationThroughputPerSecond = device.latestMetadataThroughputPerSecond;
  snapshot.metadataValidationPathological = device.metadataPathological;
  snapshot.metadataDispatchBlocker = device.metadataDispatchBlocker;
  snapshot.metadataLastDispatchBlocker = device.metadataLastDispatchBlocker;
  snapshot.metadataDispatchBlockCount = device.metadataDispatchBlockCount;
  snapshot.metadataDispatchBlockedNanoseconds = saturatingAdd(
    device.metadataDispatchBlockedNanoseconds,
    device.metadataDispatchBlocker == WorkScheduler::MetadataDispatchBlocker::None
      || !device.metadataDispatchBlockedSince.has_value()
      ? 0
      : State::elapsedNanoseconds(metadataTelemetryAt, *device.metadataDispatchBlockedSince));
  snapshot.metadataDispatchBlockerAgeNanoseconds =
    device.metadataDispatchBlocker == WorkScheduler::MetadataDispatchBlocker::None
      || !device.metadataDispatchBlockedSince.has_value()
      ? 0
      : State::elapsedNanoseconds(metadataTelemetryAt, *device.metadataDispatchBlockedSince);
  return snapshot;
}

std::shared_ptr<ResourceGovernor> WorkScheduler::resourceGovernor() const
{
  const std::shared_ptr<State> state = m_state;
  if (state == nullptr)
  {
    return {};
  }
  std::lock_guard lock(state->mutex);
  return state->governor;
}

void WorkScheduler::close() noexcept
{
  const std::shared_ptr<State> state = m_state;
  if (state == nullptr)
  {
    return;
  }
  std::vector<CancelTask> callbacks;
  std::vector<std::unique_ptr<State::TaskNode>> retiredTasks;
  std::vector<std::jthread> workersToJoin;
  const std::thread::id callerThread = std::this_thread::get_id();
  bool callerIsWorker = false;
  {
    std::unique_lock lock(state->mutex);
    callerIsWorker = activeWorkSchedulerState == state.get();
    if (state->joined)
    {
      return;
    }
    if (state->closed)
    {
      // A running task or its cancellation callback cannot wait for the join
      // that includes its own worker. The existing external closer (or the
      // owned deferred closer below) remains the sole join owner.
      if (callerIsWorker || state->closingThread == callerThread)
      {
        return;
      }
      state->stateCondition.wait(lock, [&]() { return state->joined; });
      return;
    }
    state->closed = true;
    // A worker can exit before the deferred join is published, allowing its
    // std::thread::id to be reused by an unrelated external caller. Worker
    // reentrancy is identified by the scoped TLS marker instead; retain an ID
    // only for an external close owner whose thread cannot exit before join.
    state->closingThread = callerIsWorker ? std::thread::id{} : callerThread;
    state->collectAllLocked(callbacks, retiredTasks);
    state->governor->close();
  }

  retiredTasks.clear();
  // Cancellation callbacks remain prompt because an active task may be
  // waiting for a queued sibling's cancellation signal. Worker callbacks may
  // request close recursively; the sole join owner established above remains
  // responsible for every handle.
  for (CancelTask& callback : callbacks)
  {
    invokeCancellation(callback);
  }

  // Handle inspection, stop requests, interruption, and ownership transfer
  // are serialized under the State mutex. Once moved, no State path touches a
  // jthread object while the selected join owner operates on it.
  {
    std::lock_guard lock(state->mutex);
    for (std::jthread& worker : state->workers)
    {
      worker.request_stop();
    }
#ifdef Q_OS_WIN
    interruptSynchronousIo(state->workers);
#endif
    workersToJoin = std::move(state->workers);
  }
  state->workerCondition.notify_all();
  state->stateCondition.notify_all();

  if (callerIsWorker)
  {
    DeferredWorkerJoin request;
    request.workers = std::move(workersToJoin);
    request.context = state;
    request.publish = [](const std::shared_ptr<void>& context) noexcept {
      std::static_pointer_cast<State>(context)->publishJoined();
    };
    workerJoinReaper().submit(std::move(request));
    return;
  }

  for (std::jthread& worker : workersToJoin)
  {
    if (worker.joinable())
    {
      worker.join();
    }
  }
  state->publishJoined();
}

bool WorkScheduler::isClosed() const noexcept
{
  const std::shared_ptr<State> state = m_state;
  if (state == nullptr)
  {
    return true;
  }
  std::lock_guard lock(state->mutex);
  return state->closed;
}

}  // namespace dedup
