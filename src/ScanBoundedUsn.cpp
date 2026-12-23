#include "ScanBoundedUsn.h"

#include "ResourceGovernor.h"

#include <QtCore/QScopeGuard>
#include <algorithm>
#include <condition_variable>
#include <exception>
#include <future>
#include <limits>
#include <mutex>
#include <new>
#include <thread>
#include <utility>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace scan_internal {
namespace {

using SteadyClock = std::chrono::steady_clock;
using namespace std::chrono_literals;

struct BoundedUsnState final
{
  std::mutex mutex;
  std::condition_variable condition;
  bool completed = false;
  BoundedUsnResult result;
  // Guarded by the mutex. The worker returns it after the native call, or the caller does when it
  // quarantines the task. The second one finds it empty.
  dedup::WorkScheduler::DescriptorLease nativeScratchLease;

  void releaseNativeScratch()
  {
    // Declared before the lock, so the scheduler gets the lease back after this mutex is free.
    dedup::WorkScheduler::DescriptorLease lease;
    const std::lock_guard lock(mutex);
    lease = std::move(nativeScratchLease);
  }
};

class BoundedUsnTask final
{
public:
  BoundedUsnTask(
    BoundedUsnOptions options,
    BoundedUsnRequest request,
    dedup::OperationHandleBudget::Lease handleLease,
    dedup::WorkScheduler::DescriptorLease nativeScratchLease)
    : m_state(std::make_shared<BoundedUsnState>())
    , m_cancellation(std::make_shared<std::atomic_bool>(false))
  {
    m_state->nativeScratchLease = std::move(nativeScratchLease);
    m_worker = std::jthread([state = m_state,
                             cancellation = m_cancellation,
                             options = std::move(options),
                             request = std::move(request),
                             handleLease = std::move(handleLease)](
                              const std::stop_token& workerStopToken) mutable {
      BoundedUsnResult result;
      try
      {
        if (
          workerStopToken.stop_requested()
          || (options.cancellationToken && options.cancellationToken->load(std::memory_order_acquire)))
        {
          cancellation->store(true, std::memory_order_release);
          result.completion = BoundedUsnCompletion::Cancelled;
        }
        else
        {
          if (options.beforeNativeOperationForTesting)
          {
            options.beforeNativeOperationForTesting();
          }
          if (
            workerStopToken.stop_requested()
            || (options.cancellationToken && options.cancellationToken->load(std::memory_order_acquire)))
          {
            cancellation->store(true, std::memory_order_release);
          }

          switch (request.kind)
          {
            case BoundedUsnRequest::Kind::Query:
              result.value = options.queryOverrideForTesting
                               ? options.queryOverrideForTesting(request.path, cancellation.get())
                               : dedup::UsnJournal::query(request.path, cancellation.get());
              break;
            case BoundedUsnRequest::Kind::ReadSince:
              request.readOptions.cancellationToken = cancellation.get();
              result.value = options.readOverrideForTesting
                               ? options.readOverrideForTesting(
                                   request.path, request.checkpoint, request.readOptions)
                               : dedup::UsnJournal::readSince(
                                   request.path, request.checkpoint, request.readOptions);
              break;
            case BoundedUsnRequest::Kind::ResolvePathByFileId:
              result.value = options.resolveOverrideForTesting
                               ? options.resolveOverrideForTesting(
                                   request.path, request.identity, cancellation.get())
                               : dedup::UsnJournal::resolvePathByFileId(
                                   request.path, request.identity, cancellation.get());
              break;
          }
          result.completion = cancellation->load(std::memory_order_acquire)
                                ? BoundedUsnCompletion::Cancelled
                                : BoundedUsnCompletion::Completed;
        }
      }
      catch (...)
      {
        result.completion = BoundedUsnCompletion::InternalFailure;
      }

      // All UsnJournal calls have returned, so their volume, root and file-ID handles are closed.
      // Release the worst-case lease before publishing completion. If a native call hangs, this
      // capture and its handle lease stay in the single quarantine slot.
      handleLease.release();
      state->releaseNativeScratch();
      {
        const std::lock_guard lock(state->mutex);
        state->result = std::move(result);
        state->completed = true;
      }
      state->condition.notify_all();
    });
  }

  BoundedUsnTask(const BoundedUsnTask&) = delete;
  BoundedUsnTask& operator=(const BoundedUsnTask&) = delete;

  [[nodiscard]] bool completed() const
  {
    const std::lock_guard lock(m_state->mutex);
    return m_state->completed;
  }

  [[nodiscard]] bool waitUntil(const SteadyClock::time_point deadline) const
  {
    std::unique_lock lock(m_state->mutex);
    return m_state->condition.wait_until(lock, deadline, [&]() { return m_state->completed; });
  }

  [[nodiscard]] BoundedUsnResult takeResult()
  {
    const std::lock_guard lock(m_state->mutex);
    return m_state->completed ? std::move(m_state->result) : BoundedUsnResult{};
  }

  void cancel() noexcept
  {
    m_cancellation->store(true, std::memory_order_release);
    m_worker.request_stop();
#ifdef Q_OS_WIN
    if (m_worker.joinable())
    {
      static_cast<void>(CancelSynchronousIo(m_worker.native_handle()));
    }
#endif
    m_state->condition.notify_all();
  }

  void releaseNativeScratch()
  {
    m_state->releaseNativeScratch();
  }

private:
  std::shared_ptr<BoundedUsnState> m_state;
  std::shared_ptr<std::atomic_bool> m_cancellation;
  std::jthread m_worker;
};

class BoundedUsnQuarantine final
{
public:
  enum class Admission : std::uint8_t
  {
    Admitted,
    WorkerOccupied,
    QuarantineOccupied,
  };

  [[nodiscard]] Admission tryBegin(std::unique_ptr<BoundedUsnTask>& completedQuarantine)
  {
    const std::lock_guard lock(m_mutex);
    if (m_inProgress)
    {
      return Admission::WorkerOccupied;
    }
    if (m_quarantined)
    {
      if (!m_quarantined->completed())
      {
        return Admission::QuarantineOccupied;
      }
      completedQuarantine = std::move(m_quarantined);
    }
    m_inProgress = true;
    return Admission::Admitted;
  }

  void finish() noexcept
  {
    const std::lock_guard lock(m_mutex);
    m_inProgress = false;
  }

  void quarantine(std::unique_ptr<BoundedUsnTask> task) noexcept
  {
    const std::lock_guard lock(m_mutex);
    m_quarantined = std::move(task);
    m_inProgress = false;
  }

  [[nodiscard]] static BoundedUsnQuarantine& instance() noexcept
  {
    static auto* const quarantine = []() noexcept {
      auto* const allocated = new (std::nothrow) BoundedUsnQuarantine;
      if (allocated == nullptr)
      {
        std::terminate();
      }
      return allocated;
    }();
    return *quarantine;
  }

private:
  std::mutex m_mutex;
  bool m_inProgress = false;
  std::unique_ptr<BoundedUsnTask> m_quarantined;
};

class BoundedUsnAdmissionGuard final
{
public:
  explicit BoundedUsnAdmissionGuard(BoundedUsnQuarantine& quarantine) noexcept
    : m_quarantine(quarantine)
  {}

  ~BoundedUsnAdmissionGuard()
  {
    if (m_active)
    {
      m_quarantine.finish();
    }
  }

  void release() noexcept
  {
    m_active = false;
  }

private:
  BoundedUsnQuarantine& m_quarantine;
  bool m_active = true;
};

[[nodiscard]] bool boundedUsnCancellationRequested(
  const BoundedUsnOptions& options, const SteadyClock::time_point deadline) noexcept
{
  return options.stopToken.stop_requested()
         || (options.cancellationToken && options.cancellationToken->load(std::memory_order_acquire))
         || SteadyClock::now() >= deadline;
}

[[nodiscard]] BoundedUsnResult executeBoundedUsn(
  const BoundedUsnOptions& options,
  BoundedUsnRequest request,
  dedup::OperationHandleBudget::Lease handleLease,
  dedup::WorkScheduler::DescriptorLease nativeScratchLease)
{
  constexpr auto kPoll = 5ms;
  constexpr auto kCancellationGrace = 75ms;
  constexpr auto kHardReturnBound = 400ms;
  const SteadyClock::time_point startedAt = SteadyClock::now();
  const std::chrono::milliseconds timeout =
    std::clamp(options.timeout, 0ms, std::chrono::milliseconds{300});
  const SteadyClock::time_point deadline = startedAt + timeout;
  if (boundedUsnCancellationRequested(options, deadline))
  {
    return BoundedUsnResult{
      options.stopToken.stop_requested()
          || (options.cancellationToken && options.cancellationToken->load(std::memory_order_acquire))
        ? BoundedUsnCompletion::Cancelled
        : BoundedUsnCompletion::DeadlineExceeded,
      {}};
  }

  BoundedUsnQuarantine& quarantine = BoundedUsnQuarantine::instance();
  std::unique_ptr<BoundedUsnTask> completedQuarantine;
  switch (quarantine.tryBegin(completedQuarantine))
  {
    case BoundedUsnQuarantine::Admission::WorkerOccupied:
      return BoundedUsnResult{BoundedUsnCompletion::WorkerOccupied, {}};
    case BoundedUsnQuarantine::Admission::QuarantineOccupied:
      return BoundedUsnResult{BoundedUsnCompletion::QuarantineOccupied, {}};
    case BoundedUsnQuarantine::Admission::Admitted:
      break;
  }
  BoundedUsnAdmissionGuard admissionGuard(quarantine);
  completedQuarantine.reset();

  std::unique_ptr<BoundedUsnTask> task;
  try
  {
    task = std::make_unique<BoundedUsnTask>(
      options, std::move(request), std::move(handleLease), std::move(nativeScratchLease));
  }
  catch (...)
  {
    return BoundedUsnResult{BoundedUsnCompletion::WorkerStartFailed, {}};
  }

  while (!task->completed() && !boundedUsnCancellationRequested(options, deadline))
  {
    static_cast<void>(task->waitUntil(std::min(deadline, SteadyClock::now() + kPoll)));
  }
  if (task->completed())
  {
    BoundedUsnResult result = task->takeResult();
    task.reset();
    return result;
  }

  const bool cancelled =
    options.stopToken.stop_requested()
    || (options.cancellationToken && options.cancellationToken->load(std::memory_order_acquire));
  const SteadyClock::time_point hardReturnDeadline =
    std::min(startedAt + kHardReturnBound, SteadyClock::now() + kCancellationGrace);
  while (!task->completed() && SteadyClock::now() < hardReturnDeadline)
  {
    task->cancel();
    static_cast<void>(task->waitUntil(std::min(hardReturnDeadline, SteadyClock::now() + kPoll)));
  }
  if (task->completed())
  {
    task.reset();
    return BoundedUsnResult{
      cancelled ? BoundedUsnCompletion::Cancelled : BoundedUsnCompletion::DeadlineExceeded, {}};
  }

  // WorkScheduler::configure() refuses a new scan while any external descriptor is held, and a hung
  // driver call may never return. The single quarantine slot limits the uncounted buffer to one.
  task->releaseNativeScratch();
  quarantine.quarantine(std::move(task));
  admissionGuard.release();
  return BoundedUsnResult{
    cancelled ? BoundedUsnCompletion::Cancelled : BoundedUsnCompletion::DeadlineExceeded, {}};
}

class ScheduledUsnCompletion final
{
public:
  explicit ScheduledUsnCompletion(dedup::WorkScheduler::DescriptorLease resultMemoryLease)
    : m_resultMemoryLease(std::move(resultMemoryLease)), m_future(m_promise.get_future())
  {}

  [[nodiscard]] std::future<BoundedUsnResult>& future() noexcept
  {
    return m_future;
  }

  void complete(BoundedUsnResult result) noexcept
  {
    const std::lock_guard lock(m_mutex);
    if (m_completed)
    {
      return;
    }
    result.resultMemoryLease = std::move(m_resultMemoryLease);
    try
    {
      m_promise.set_value(std::move(result));
      m_completed = true;
    }
    catch (...)
    {
      // This mutex prevents setting the promise twice. If the standard library still rejects the
      // value, publish that failure so the waiter can't hang.
      try
      {
        m_promise.set_exception(std::current_exception());
      }
      catch (...)
      {
        // promise_already_satisfied means the future is already ready. A missing state would break
        // this class's construction invariant, but mark completion anyway to avoid retries.
        m_completed = true;
        return;
      }
      m_completed = true;
    }
  }

private:
  std::mutex m_mutex;
  dedup::WorkScheduler::DescriptorLease m_resultMemoryLease;
  std::promise<BoundedUsnResult> m_promise;
  std::future<BoundedUsnResult> m_future;
  bool m_completed = false;
};

[[nodiscard]] std::uint64_t
  saturatedUsnAdmissionAdd(const std::uint64_t left, const std::uint64_t right) noexcept
{
  return right > std::numeric_limits<std::uint64_t>::max() - left
           ? std::numeric_limits<std::uint64_t>::max()
           : left + right;
}

[[nodiscard]] std::uint64_t scheduledUsnDescriptorBytes(const BoundedUsnRequest& request) noexcept
{
  const std::uint64_t pathBytes = static_cast<std::uint64_t>(request.path.native().capacity())
                                  * sizeof(std::filesystem::path::value_type);
  constexpr std::uint64_t kWrapperBytes =
    sizeof(BoundedUsnRequest) + sizeof(BoundedUsnOptions) + sizeof(ScheduledUsnCompletion)
    + sizeof(dedup::OperationHandleBudget::Lease) + sizeof(dedup::WorkScheduler::TaskRequest)
    + 3U * sizeof(std::shared_ptr<void>);
  return qMax<std::uint64_t>(1, saturatedUsnAdmissionAdd(kWrapperBytes, pathBytes));
}

[[nodiscard]] std::uint64_t
  scheduledUsnRetainedResultBytes(const BoundedUsnRequest& request) noexcept
{
  if (request.kind != BoundedUsnRequest::Kind::ReadSince)
  {
    // A resolved NT path can reach the Windows extended-path bound.
    return request.kind == BoundedUsnRequest::Kind::ResolvePathByFileId
             ? std::uint64_t{64ULL * 1024ULL}
             : std::uint64_t{4096};
  }
  const std::uint64_t recordOverhead =
    request.readOptions.maxRecords
        > std::numeric_limits<std::uint64_t>::max() / sizeof(dedup::UsnChangeRecord)
      ? std::numeric_limits<std::uint64_t>::max()
      : static_cast<std::uint64_t>(request.readOptions.maxRecords) * sizeof(dedup::UsnChangeRecord);
  // maxBytes limits all collected journal bytes, including names. The vector objects are extra
  // allocations on top.
  return qMax<std::uint64_t>(
    1, saturatedUsnAdmissionAdd(request.readOptions.maxBytes, recordOverhead));
}

[[nodiscard]] std::uint64_t scheduledUsnLiveNativeBytes(const BoundedUsnRequest& request) noexcept
{
  return request.kind == BoundedUsnRequest::Kind::ReadSince
           ? qMax<std::uint64_t>(1, request.readOptions.bufferBytes)
           : std::uint64_t{4096};
}

}  // namespace

[[nodiscard]] BoundedUsnRequest makeUsnQueryRequest(std::filesystem::path path)
{
  BoundedUsnRequest request;
  request.kind = BoundedUsnRequest::Kind::Query;
  request.path = std::move(path);
  return request;
}

[[nodiscard]] BoundedUsnRequest makeUsnReadRequest(
  std::filesystem::path path, const dedup::UsnCheckpoint checkpoint, dedup::UsnReadOptions options)
{
  BoundedUsnRequest request;
  request.kind = BoundedUsnRequest::Kind::ReadSince;
  request.path = std::move(path);
  request.checkpoint = checkpoint;
  request.readOptions = options;
  request.readOptions.cancellationToken = nullptr;
  return request;
}

[[nodiscard]] BoundedUsnRequest
  makeUsnResolveRequest(std::filesystem::path path, const dedup::VolumeFileId& identity)
{
  BoundedUsnRequest request;
  request.kind = BoundedUsnRequest::Kind::ResolvePathByFileId;
  request.path = std::move(path);
  request.identity = identity;
  return request;
}

namespace {

[[nodiscard]] BoundedUsnResult executeScheduledUsnAttempt(
  const std::shared_ptr<dedup::WorkScheduler>& scheduler,
  const std::shared_ptr<dedup::OperationHandleBudget>& handleBudget,
  const qsizetype scopeIndex,
  BoundedUsnOptions options,
  BoundedUsnRequest request)
{
  if (!scheduler || !handleBudget)
  {
    return BoundedUsnResult{BoundedUsnCompletion::InternalFailure, {}};
  }
  const std::stop_token stopToken = options.stopToken;
  const std::shared_ptr<const std::atomic_bool> cancellationToken = options.cancellationToken;
  if (
    stopToken.stop_requested()
    || (cancellationToken && cancellationToken->load(std::memory_order_acquire)))
  {
    return BoundedUsnResult{BoundedUsnCompletion::Cancelled, {}};
  }

  constexpr qsizetype kUsnNativeHandleReservation = 2;
  const dedup::OperationHandleBudget::Telemetry beforeHandleAdmission = handleBudget->telemetry();
  if (
    beforeHandleAdmission.liveHandles > beforeHandleAdmission.limit
    || kUsnNativeHandleReservation
         > beforeHandleAdmission.limit - beforeHandleAdmission.liveHandles)
  {
    return BoundedUsnResult{BoundedUsnCompletion::InternalFailure, {}};
  }
  dedup::OperationHandleBudget::AcquireResult handleAdmission =
    cancellationToken ? handleBudget->acquire(kUsnNativeHandleReservation, cancellationToken.get())
                      : handleBudget->acquire(kUsnNativeHandleReservation, stopToken);
  if (!handleAdmission)
  {
    return BoundedUsnResult{
      handleAdmission.outcome == dedup::OperationHandleBudget::AcquireOutcome::Cancelled
          || stopToken.stop_requested()
          || (cancellationToken && cancellationToken->load(std::memory_order_acquire))
        ? BoundedUsnCompletion::Cancelled
        : BoundedUsnCompletion::InternalFailure,
      {}};
  }

  const std::uint64_t descriptorBytes = scheduledUsnDescriptorBytes(request);
  const std::uint64_t retainedResultBytes = scheduledUsnRetainedResultBytes(request);
  const std::uint64_t liveNativeBytes = scheduledUsnLiveNativeBytes(request);
  const std::uint64_t totalExternalBytes =
    saturatedUsnAdmissionAdd(retainedResultBytes, liveNativeBytes);
  dedup::WorkScheduler::DescriptorAcquireResult externalMemoryAdmission =
    scheduler->tryReserveDescriptors(
      dedup::WorkScheduler::DescriptorRequest{
        .scopeIndex = scopeIndex,
        .descriptorCount = 2,
        .queuedDescriptorBytes = totalExternalBytes,
      });
  if (!externalMemoryAdmission)
  {
    return BoundedUsnResult{BoundedUsnCompletion::InternalFailure, {}};
  }
  dedup::WorkScheduler::DescriptorLease nativeScratchLease =
    externalMemoryAdmission.lease.splitOff(1, liveNativeBytes);
  if (!nativeScratchLease || !externalMemoryAdmission.lease)
  {
    return BoundedUsnResult{BoundedUsnCompletion::InternalFailure, {}};
  }
  auto completion =
    std::make_shared<ScheduledUsnCompletion>(std::move(externalMemoryAdmission.lease));
  const dedup::WorkScheduler::TaskGroupId taskGroupId = options.taskGroupId;
  const dedup::WorkScheduler::SubmitOutcome submitted = scheduler->submit(
    dedup::WorkScheduler::TaskRequest{
      .scopeIndex = scopeIndex,
      .taskGroupId = taskGroupId,
      .workload = dedup::ResourceGovernor::WorkloadClass::ScopeEnumeration,
      .queuedDescriptorBytes = descriptorBytes,
      .outstandingReadBufferBytes = liveNativeBytes,
      .stopToken = stopToken,
    },
    [completion,
     options = std::move(options),
     request = std::move(request),
     handleLease = std::move(handleAdmission.lease),
     nativeScratchLease = std::move(nativeScratchLease),
     descriptorBytes,
     retainedResultBytes,
     liveNativeBytes](dedup::ResourceGovernor::Permit) mutable {
      try
      {
        if (options.observeAdmissionForTesting)
        {
          options.observeAdmissionForTesting(
            handleLease.count(),
            saturatedUsnAdmissionAdd(
              descriptorBytes, saturatedUsnAdmissionAdd(retainedResultBytes, liveNativeBytes)),
            liveNativeBytes);
        }
        completion->complete(executeBoundedUsn(
          options, std::move(request), std::move(handleLease), std::move(nativeScratchLease)));
      }
      catch (...)
      {
        completion->complete(BoundedUsnResult{BoundedUsnCompletion::InternalFailure, {}});
      }
      if (options.afterPromiseCompletionForTesting)
      {
        options.afterPromiseCompletionForTesting();
      }
    },
    [completion]() {
      completion->complete(BoundedUsnResult{BoundedUsnCompletion::Cancelled, {}});
    });
  if (submitted != dedup::WorkScheduler::SubmitOutcome::Accepted)
  {
    return BoundedUsnResult{
      submitted == dedup::WorkScheduler::SubmitOutcome::Cancelled
        ? BoundedUsnCompletion::Cancelled
        : BoundedUsnCompletion::InternalFailure,
      {}};
  }

  std::stop_callback cancelSchedulerOnStop(
    stopToken, [scheduler, taskGroupId]() {
      scheduler->cancelPending(taskGroupId);
    });
  while (completion->future().wait_for(5ms) != std::future_status::ready)
  {
    if (
      stopToken.stop_requested()
      || (cancellationToken && cancellationToken->load(std::memory_order_acquire)))
    {
      scheduler->cancelPending(taskGroupId);
    }
  }
  BoundedUsnResult result;
  try
  {
    result = completion->future().get();
  }
  catch (...)
  {
    result = BoundedUsnResult{BoundedUsnCompletion::InternalFailure, {}};
  }
  // The promise is fulfilled inside the scheduler callback, just before WorkScheduler updates its
  // active-task count. Wait for that here so a caller can configure the scheduler for an immediate
  // rescan. Before traversal starts, journal work is the only scheduler traffic.
  scheduler->waitForIdle(taskGroupId);
  return result;
}

}  // namespace

BoundedUsnResult executeScheduledUsn(
  const std::shared_ptr<dedup::WorkScheduler>& scheduler,
  const std::shared_ptr<dedup::OperationHandleBudget>& handleBudget,
  const qsizetype scopeIndex,
  BoundedUsnOptions options,
  BoundedUsnRequest request)
{
  // Missing the 300 ms limit by a few milliseconds on a busy volume, or finding the single native
  // slot briefly taken, is temporary. Without a retry the caller marks the whole volume for
  // fallback and restarts every scope on it as a full traversal. A quarantined (hung) call still
  // fails at once and takes the usual fallback.
  constexpr int kTransientAttempts = 3;
  BoundedUsnResult result;
  for (int attempt = 1;; ++attempt)
  {
    result = executeScheduledUsnAttempt(scheduler, handleBudget, scopeIndex, options, request);
    const bool transient = result.completion == BoundedUsnCompletion::DeadlineExceeded
                           || result.completion == BoundedUsnCompletion::WorkerOccupied;
    if (!transient || attempt >= kTransientAttempts || options.stopToken.stop_requested()
        || (options.cancellationToken
            && options.cancellationToken->load(std::memory_order_acquire)))
    {
      return result;
    }
    if (result.completion == BoundedUsnCompletion::WorkerOccupied)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds{25});
    }
  }
}

}  // namespace scan_internal
