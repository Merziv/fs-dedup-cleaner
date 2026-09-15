#include "BoundedTrashCapability.h"

#include "ScopeAuthorization.h"

#include <algorithm>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <qt_windows.h>
#endif

namespace dedup {
namespace {

using Clock = std::chrono::steady_clock;

constexpr auto kCancellationGrace = std::chrono::milliseconds{75};
constexpr auto kCompletionPoll = std::chrono::milliseconds{5};
constexpr auto kHardReturnBound = std::chrono::milliseconds{480};

[[nodiscard]] BoundedTrashCapabilityResult failedResult(
  const BoundedTrashCapabilityCompletion completion, const bool workerQuarantined = false) noexcept
{
  return BoundedTrashCapabilityResult{
    .capability = TrashCapability::ScanOnly,
    .completion = completion,
    .workerQuarantined = workerQuarantined};
}

[[nodiscard]] std::chrono::milliseconds
  boundedTimeout(const std::chrono::milliseconds requested) noexcept
{
  return std::clamp(
    requested,
    std::chrono::milliseconds::zero(),
    BoundedTrashCapabilityOptions::MaximumPlanTimeout);
}

[[nodiscard]] std::optional<BoundedTrashCapabilityCompletion> requestedInterruption(
  const BoundedTrashCapabilityOptions& options, const Clock::time_point deadline) noexcept
{
  if (
    options.stopToken.stop_requested()
    || (options.cancellationToken && options.cancellationToken->load(std::memory_order_acquire)))
  {
    return BoundedTrashCapabilityCompletion::Cancelled;
  }
  if (Clock::now() >= deadline)
  {
    return BoundedTrashCapabilityCompletion::DeadlineExceeded;
  }
  return std::nullopt;
}

struct BoundedTrashCapabilityState final
{
  enum class Disposition : std::uint8_t
  {
    Pending,
    Accepted,
    Abandoned,
  };

  std::mutex mutex;
  std::condition_variable condition;
  Disposition disposition{Disposition::Pending};
  bool resultReady = false;
  bool completed = false;
  TrashCapability capability{TrashCapability::ScanOnly};
  BoundedTrashCapabilityCompletion completion{BoundedTrashCapabilityCompletion::InternalFailure};
};

class BoundedTrashCapabilityTask final
{
public:
  BoundedTrashCapabilityTask(QString locator, TrashCapabilityResolver resolver)
    : m_state(std::make_shared<BoundedTrashCapabilityState>())
    , m_worker([state = m_state, locator = std::move(locator), resolver = std::move(resolver)](
                 const std::stop_token&) mutable {
      TrashCapability capability = TrashCapability::ScanOnly;
      BoundedTrashCapabilityCompletion completion = BoundedTrashCapabilityCompletion::Completed;
      try
      {
        capability = resolver ? resolver(locator) : dedup::trashCapabilityForLocator(locator);
      }
      catch (...)
      {
        capability = TrashCapability::ScanOnly;
        completion = BoundedTrashCapabilityCompletion::InternalFailure;
      }

      {
        std::unique_lock lock(state->mutex);
        state->capability = capability;
        state->completion = completion;
        state->resultReady = true;
        state->condition.notify_all();
        state->condition.wait(lock, [&]() {
          return state->disposition != BoundedTrashCapabilityState::Disposition::Pending;
        });
      }

      {
        const std::scoped_lock lock(state->mutex);
        state->completed = true;
      }
      state->condition.notify_all();
    })
  {}

  BoundedTrashCapabilityTask(const BoundedTrashCapabilityTask&) = delete;
  BoundedTrashCapabilityTask& operator=(const BoundedTrashCapabilityTask&) = delete;
  BoundedTrashCapabilityTask(BoundedTrashCapabilityTask&&) = delete;
  BoundedTrashCapabilityTask& operator=(BoundedTrashCapabilityTask&&) = delete;
  ~BoundedTrashCapabilityTask() = default;

  [[nodiscard]] const std::shared_ptr<BoundedTrashCapabilityState>& state() const noexcept
  {
    return m_state;
  }

  [[nodiscard]] bool resultReady() const
  {
    const std::scoped_lock lock(m_state->mutex);
    return m_state->resultReady;
  }

  [[nodiscard]] bool completed() const
  {
    const std::scoped_lock lock(m_state->mutex);
    return m_state->completed;
  }

  [[nodiscard]] bool waitUntilResultReady(const Clock::time_point deadline) const
  {
    std::unique_lock lock(m_state->mutex);
    return m_state->condition.wait_until(
      lock, deadline, [&]() { return m_state->resultReady || m_state->completed; });
  }

  [[nodiscard]] bool waitUntilCompleted(const Clock::time_point deadline) const
  {
    std::unique_lock lock(m_state->mutex);
    return m_state->condition.wait_until(lock, deadline, [&]() { return m_state->completed; });
  }

  void requestStopAndCancelSynchronousIo() noexcept
  {
    m_worker.request_stop();
#ifdef Q_OS_WIN
    if (m_worker.joinable())
    {
      static_cast<void>(CancelSynchronousIo(m_worker.native_handle()));
    }
#endif
    m_state->condition.notify_all();
  }

  void abandon() noexcept
  {
    {
      const std::scoped_lock lock(m_state->mutex);
      if (m_state->disposition == BoundedTrashCapabilityState::Disposition::Pending)
      {
        m_state->disposition = BoundedTrashCapabilityState::Disposition::Abandoned;
      }
    }
    m_state->condition.notify_all();
  }

  [[nodiscard]] BoundedTrashCapabilityResult takeResult()
  {
    BoundedTrashCapabilityResult result =
      failedResult(BoundedTrashCapabilityCompletion::InternalFailure);
    {
      const std::scoped_lock lock(m_state->mutex);
      if (
        m_state->resultReady
        && m_state->disposition == BoundedTrashCapabilityState::Disposition::Pending)
      {
        result.capability = m_state->capability;
        result.completion = m_state->completion;
        m_state->disposition = BoundedTrashCapabilityState::Disposition::Accepted;
      }
    }
    m_state->condition.notify_all();
    return result;
  }

private:
  std::shared_ptr<BoundedTrashCapabilityState> m_state;
  std::jthread m_worker;
};

class TrashCapabilityQuarantine final
{
public:
  enum class Admission : std::uint8_t
  {
    Admitted,
    WorkerOccupied,
    QuarantineOccupied,
  };

  [[nodiscard]] Admission tryBegin(std::unique_ptr<BoundedTrashCapabilityTask>& completedQuarantine)
  {
    const std::scoped_lock lock(m_mutex);
    if (m_callInProgress)
    {
      return Admission::WorkerOccupied;
    }
    if (m_quarantinedTask)
    {
      if (!m_quarantinedTask->completed())
      {
        return Admission::QuarantineOccupied;
      }
      completedQuarantine = std::move(m_quarantinedTask);
    }
    m_callInProgress = true;
    return Admission::Admitted;
  }

  void finish() noexcept
  {
    const std::scoped_lock lock(m_mutex);
    m_callInProgress = false;
  }

  void quarantine(std::unique_ptr<BoundedTrashCapabilityTask> task) noexcept
  {
    const std::scoped_lock lock(m_mutex);
    if (!m_quarantinedTask)
    {
      m_quarantinedTask = std::move(task);
    }
    m_callInProgress = false;
  }

private:
  std::mutex m_mutex;
  bool m_callInProgress = false;
  std::unique_ptr<BoundedTrashCapabilityTask> m_quarantinedTask;
};

[[nodiscard]] TrashCapabilityQuarantine& trashCapabilityQuarantine()
{
  // A provider blocked in a defective filesystem/redirector cannot be joined
  // during process shutdown. One leaked coordinator bounds retained state.
  // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
  static auto* const quarantine = new TrashCapabilityQuarantine;
  return *quarantine;
}

class TrashCapabilityAdmissionGuard final
{
public:
  explicit TrashCapabilityAdmissionGuard(TrashCapabilityQuarantine& quarantine) noexcept
    : m_quarantine(quarantine)
  {}

  ~TrashCapabilityAdmissionGuard()
  {
    if (m_active)
    {
      m_quarantine.finish();
    }
  }

  TrashCapabilityAdmissionGuard(const TrashCapabilityAdmissionGuard&) = delete;
  TrashCapabilityAdmissionGuard& operator=(const TrashCapabilityAdmissionGuard&) = delete;
  TrashCapabilityAdmissionGuard(TrashCapabilityAdmissionGuard&&) = delete;
  TrashCapabilityAdmissionGuard& operator=(TrashCapabilityAdmissionGuard&&) = delete;

  void release() noexcept
  {
    m_active = false;
  }

private:
  TrashCapabilityQuarantine& m_quarantine;
  bool m_active = true;
};

}  // namespace

BoundedTrashCapabilityResult boundedTrashCapabilityForLocator(
  const BoundedTrashCapabilityOptions& options, QString locator, TrashCapabilityResolver resolver)
{
  const Clock::time_point startedAt = Clock::now();
  const Clock::time_point deadline = startedAt + boundedTimeout(options.planTimeout);

  TrashCapabilityQuarantine& quarantine = trashCapabilityQuarantine();
  std::unique_ptr<BoundedTrashCapabilityTask> completedQuarantine;
  switch (quarantine.tryBegin(completedQuarantine))
  {
    case TrashCapabilityQuarantine::Admission::WorkerOccupied:
      return failedResult(BoundedTrashCapabilityCompletion::WorkerOccupied);
    case TrashCapabilityQuarantine::Admission::QuarantineOccupied:
      return failedResult(BoundedTrashCapabilityCompletion::QuarantineOccupied);
    case TrashCapabilityQuarantine::Admission::Admitted:
      break;
  }
  TrashCapabilityAdmissionGuard admissionGuard(quarantine);
  completedQuarantine.reset();

  if (const auto interruption = requestedInterruption(options, deadline))
  {
    return failedResult(*interruption);
  }

  std::unique_ptr<BoundedTrashCapabilityTask> task;
  try
  {
    task = std::make_unique<BoundedTrashCapabilityTask>(std::move(locator), std::move(resolver));
  }
  catch (...)
  {
    return failedResult(BoundedTrashCapabilityCompletion::WorkerStartFailed);
  }

  const std::shared_ptr<BoundedTrashCapabilityState> taskState = task->state();
  std::stop_callback stopWake(
    options.stopToken, [taskState]() { taskState->condition.notify_all(); });

  std::optional<BoundedTrashCapabilityCompletion> interruption;
  while (!task->resultReady())
  {
    interruption = requestedInterruption(options, deadline);
    if (interruption)
    {
      break;
    }
    static_cast<void>(
      task->waitUntilResultReady(std::min(deadline, Clock::now() + kCompletionPoll)));
  }

  if (!interruption)
  {
    interruption = requestedInterruption(options, deadline);
  }
  if (!interruption && task->resultReady())
  {
    BoundedTrashCapabilityResult result = task->takeResult();
    task.reset();
    return result;
  }

  const BoundedTrashCapabilityCompletion completion =
    interruption.value_or(BoundedTrashCapabilityCompletion::DeadlineExceeded);
  task->abandon();
  const Clock::time_point hardReturnDeadline =
    std::min(startedAt + kHardReturnBound, Clock::now() + kCancellationGrace);
  while (!task->completed() && Clock::now() < hardReturnDeadline)
  {
    task->requestStopAndCancelSynchronousIo();
    static_cast<void>(
      task->waitUntilCompleted(std::min(hardReturnDeadline, Clock::now() + kCompletionPoll)));
  }
  if (task->completed())
  {
    task.reset();
    return failedResult(completion);
  }

  quarantine.quarantine(std::move(task));
  admissionGuard.release();
  return failedResult(completion, true);
}

}  // namespace dedup
