#include "WorkScheduler.h"

#include "Diagnostics.h"

#include <QtCore/QDir>
#include <QtCore/QStringList>
#include <algorithm>
#include <array>
#include <bit>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <new>
#include <optional>
#include <set>
#include <utility>
#include <vector>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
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

}  // namespace dedup
