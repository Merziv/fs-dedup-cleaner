#include "BoundedScopeRevalidation.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace dedup {
namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
inline constexpr FileAttributes kDirectoryAttribute = 0x00000010U;

struct ExpectedScopeBinding final
{
  PersistedScopeKind kind{PersistedScopeKind::Included};
  QString locator;
  QByteArray locatorBinaryKey;
  PhysicalFileIdentity identity;
  std::vector<PhysicalFileIdentity> ancestorIdentities;
  TrashCapability trashCapability{TrashCapability::ScanOnly};
};

[[nodiscard]] BoundedScopeRevalidationCompletion
  mapIncompleteAuthorization(const ScopeAuthorizationCompletion completion) noexcept
{
  switch (completion)
  {
    case ScopeAuthorizationCompletion::Completed:
      return BoundedScopeRevalidationCompletion::Changed;
    case ScopeAuthorizationCompletion::Cancelled:
      return BoundedScopeRevalidationCompletion::Cancelled;
    case ScopeAuthorizationCompletion::DeadlineExceeded:
      return BoundedScopeRevalidationCompletion::DeadlineExceeded;
    case ScopeAuthorizationCompletion::WorkerOccupied:
      return BoundedScopeRevalidationCompletion::WorkerOccupied;
    case ScopeAuthorizationCompletion::QuarantineOccupied:
      return BoundedScopeRevalidationCompletion::QuarantineOccupied;
    case ScopeAuthorizationCompletion::WorkerStartFailed:
      return BoundedScopeRevalidationCompletion::WorkerStartFailed;
    case ScopeAuthorizationCompletion::InternalFailure:
      return BoundedScopeRevalidationCompletion::InternalFailure;
  }
  return BoundedScopeRevalidationCompletion::InternalFailure;
}

[[nodiscard]] bool stableNamespaceIdentity(
  const PhysicalFileIdentity& retained, const PhysicalFileIdentity& reopened) noexcept
{
  return samePhysicalFile(retained, reopened) && retained.source == reopened.source
         && retained.finalNormalizedPath == reopened.finalNormalizedPath && !retained.deletePending
         && !reopened.deletePending && !isReparsePoint(retained.attributes)
         && !isReparsePoint(reopened.attributes)
         && (retained.attributes & kDirectoryAttribute) != 0U
         && (reopened.attributes & kDirectoryAttribute) != 0U
         && retained.reparseTag == kNoReparseTag && reopened.reparseTag == kNoReparseTag;
}

[[nodiscard]] bool stableAncestorIdentity(
  const PhysicalFileIdentity& retained, const PhysicalFileIdentity& reopened) noexcept
{
  return samePhysicalFile(retained, reopened) && retained.source == reopened.source
         && !retained.deletePending && !reopened.deletePending
         && !isReparsePoint(retained.attributes) && !isReparsePoint(reopened.attributes)
         && (retained.attributes & kDirectoryAttribute) != 0U
         && (reopened.attributes & kDirectoryAttribute) != 0U;
}

[[nodiscard]] bool sameStableAncestorChain(
  const std::vector<PhysicalFileIdentity>& retained,
  const std::vector<PhysicalFileIdentity>& reopened) noexcept
{
  return retained.size() == reopened.size()
         && std::ranges::equal(
           retained,
           reopened,
           [](const PhysicalFileIdentity& left, const PhysicalFileIdentity& right) {
             return stableAncestorIdentity(left, right);
           });
}

[[nodiscard]] bool exactScopeBindingMatches(
  const ExpectedScopeBinding& retained, const AuthorizedScope& reopened) noexcept
{
  return retained.kind == reopened.kind()
         && retained.locatorBinaryKey == reopened.normalizedLocator().binaryKey()
         && retained.trashCapability == reopened.trashCapability()
         && stableNamespaceIdentity(retained.identity, reopened.identity())
         && stableNamespaceIdentity(retained.identity, reopened.openedScope().identity)
         && sameStableAncestorChain(
           retained.ancestorIdentities, reopened.openedScope().ancestorIdentities);
}

[[nodiscard]] std::chrono::milliseconds
  boundedTimeout(const std::chrono::milliseconds requested) noexcept
{
  return std::clamp(
    requested,
    std::chrono::milliseconds::zero(),
    ScopeAuthorizationOptions::MaximumBackgroundPlanTimeout);
}

[[nodiscard]] std::optional<BoundedScopeRevalidationCompletion> requestedInterruption(
  const ScopeAuthorizationOptions& options, const Clock::time_point deadline) noexcept
{
  if (
    options.stopToken.stop_requested()
    || (options.cancellationToken && options.cancellationToken->load(std::memory_order_acquire)))
  {
    return BoundedScopeRevalidationCompletion::Cancelled;
  }
  if (Clock::now() >= deadline)
  {
    return BoundedScopeRevalidationCompletion::DeadlineExceeded;
  }
  return std::nullopt;
}

struct BoundedRevalidationState final
{
  std::mutex mutex;
  std::condition_variable condition;
  bool completed = false;
  BoundedScopeRevalidationResult result;
};

class BoundedRevalidationTask final
{
public:
  BoundedRevalidationTask(
    ScopeAuthorizationOptions options,
    ExpectedScopeBinding expected,
    const quint64 authorizationEpoch,
    std::shared_ptr<OperationHandleBudget> handleBudget)
    : m_state(std::make_shared<BoundedRevalidationState>())
  {
    m_worker = std::jthread(
      [state = m_state,
       options = std::move(options),
       expected = std::move(expected),
       authorizationEpoch,
       handleBudget = std::move(handleBudget)](const std::stop_token workerStopToken) mutable {
        BoundedScopeRevalidationResult plainResult;
        try
        {
          // The outer bounded worker owns all accepted temporary handles. The
          // inner authorization coordinator remains responsible for native-open
          // cancellation/quarantine, while this worker also bounds a pathological
          // accepted-result CloseHandle tail.
          options.stopToken = workerStopToken;
          options.waitForHandleBudget = true;
          QVector<PersistedScope> persisted;
          persisted.push_back(PersistedScope{expected.kind, expected.locator});
          {
            ScopeAuthorizationResult reopened = authorizePersistedScopes(
              std::move(options), persisted, authorizationEpoch, std::move(handleBudget));
            plainResult.workerQuarantined = reopened.workerQuarantined;
            if (reopened.completion != ScopeAuthorizationCompletion::Completed)
            {
              plainResult.completion = mapIncompleteAuthorization(reopened.completion);
            }
            else if (
              !reopened.quarantinedScopes.isEmpty() || !reopened.snapshot
              || reopened.authorizedScopes().size() != std::size_t{1}
              || reopened.snapshot->authorizationEpoch() != authorizationEpoch)
            {
              plainResult.completion = BoundedScopeRevalidationCompletion::Changed;
            }
            else
            {
              plainResult.completion =
                exactScopeBindingMatches(expected, reopened.authorizedScopes().front())
                  ? BoundedScopeRevalidationCompletion::Matches
                  : BoundedScopeRevalidationCompletion::Changed;
            }
            // `reopened` and every temporary handle/lease are deliberately
            // destroyed here, on this worker, before completion is published.
          }
        }
        catch (...)
        {
          plainResult.completion = BoundedScopeRevalidationCompletion::InternalFailure;
        }

        {
          const std::lock_guard lock(state->mutex);
          state->result = plainResult;
          state->completed = true;
        }
        state->condition.notify_all();
      });
  }

  BoundedRevalidationTask(const BoundedRevalidationTask&) = delete;
  BoundedRevalidationTask& operator=(const BoundedRevalidationTask&) = delete;

  [[nodiscard]] bool completed() const
  {
    const std::lock_guard lock(m_state->mutex);
    return m_state->completed;
  }

  [[nodiscard]] bool waitUntil(const Clock::time_point deadline) const
  {
    std::unique_lock lock(m_state->mutex);
    return m_state->condition.wait_until(lock, deadline, [&]() { return m_state->completed; });
  }

  [[nodiscard]] BoundedScopeRevalidationResult result() const
  {
    const std::lock_guard lock(m_state->mutex);
    return m_state->completed ? m_state->result : BoundedScopeRevalidationResult{};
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

private:
  std::shared_ptr<BoundedRevalidationState> m_state;
  std::jthread m_worker;
};

class RevalidationQuarantine final
{
public:
  enum class Admission : std::uint8_t
  {
    Admitted,
    WorkerOccupied,
    QuarantineOccupied,
  };

  [[nodiscard]] Admission tryBegin(std::unique_ptr<BoundedRevalidationTask>& completedQuarantine)
  {
    const std::lock_guard lock(m_mutex);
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
    const std::lock_guard lock(m_mutex);
    m_callInProgress = false;
  }

  void quarantine(std::unique_ptr<BoundedRevalidationTask> task) noexcept
  {
    const std::lock_guard lock(m_mutex);
    if (!m_quarantinedTask)
    {
      m_quarantinedTask = std::move(task);
    }
    m_callInProgress = false;
  }

private:
  std::mutex m_mutex;
  bool m_callInProgress = false;
  std::unique_ptr<BoundedRevalidationTask> m_quarantinedTask;
};

[[nodiscard]] RevalidationQuarantine& revalidationQuarantine()
{
  // A broken provider can make CloseHandle itself non-cooperative. Keep one
  // process-lifetime slot so shutdown remains bounded and retained
  // handles/leases remain strictly capped.
  static auto* const quarantine = new RevalidationQuarantine;
  return *quarantine;
}

class RevalidationAdmissionGuard final
{
public:
  explicit RevalidationAdmissionGuard(RevalidationQuarantine& quarantine) noexcept
    : m_quarantine(quarantine)
  {}

  ~RevalidationAdmissionGuard()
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
  RevalidationQuarantine& m_quarantine;
  bool m_active = true;
};

[[nodiscard]] BoundedScopeRevalidationResult immediateResult(
  const BoundedScopeRevalidationCompletion completion,
  const bool workerQuarantined = false) noexcept
{
  return BoundedScopeRevalidationResult{completion, workerQuarantined};
}

}  // namespace

BoundedScopeRevalidationResult revalidateAuthorizedScopeBounded(
  ScopeAuthorizationOptions options,
  const std::shared_ptr<const ScopeAuthorizationSnapshot>& snapshot,
  const qsizetype scopeIndex)
{
  constexpr auto kCompletionPoll = 5ms;
  constexpr auto kCancellationGrace = 75ms;
  // Hard return follows the effective plan timeout (400 ms GUI call -> 480 ms).
  constexpr auto kHardReturnSlack = 80ms;

  const Clock::time_point startedAt = Clock::now();
  const std::chrono::milliseconds planTimeout = boundedTimeout(options.planTimeout);
  const Clock::time_point deadline = startedAt + planTimeout;
  if (const auto interruption = requestedInterruption(options, deadline))
  {
    return immediateResult(*interruption);
  }
  if (
    !snapshot || !snapshot->handleBudget() || scopeIndex < 0
    || scopeIndex >= static_cast<qsizetype>(snapshot->authorizedScopes().size()))
  {
    return immediateResult(BoundedScopeRevalidationCompletion::InternalFailure);
  }

  const AuthorizedScope& retained = snapshot->authorizedScopes().at(scopeIndex);
  ExpectedScopeBinding expected{
    retained.kind(),
    retained.locator(),
    retained.normalizedLocator().binaryKey(),
    retained.identity(),
    retained.openedScope().ancestorIdentities,
    retained.trashCapability()};
  const quint64 authorizationEpoch = snapshot->authorizationEpoch();
  std::shared_ptr<OperationHandleBudget> handleBudget = snapshot->handleBudget();

  RevalidationQuarantine& quarantine = revalidationQuarantine();
  std::unique_ptr<BoundedRevalidationTask> completedQuarantine;
  switch (quarantine.tryBegin(completedQuarantine))
  {
    case RevalidationQuarantine::Admission::WorkerOccupied:
      return immediateResult(BoundedScopeRevalidationCompletion::WorkerOccupied);
    case RevalidationQuarantine::Admission::QuarantineOccupied:
      return immediateResult(BoundedScopeRevalidationCompletion::QuarantineOccupied);
    case RevalidationQuarantine::Admission::Admitted:
      break;
  }
  RevalidationAdmissionGuard admissionGuard(quarantine);
  completedQuarantine.reset();

  std::unique_ptr<BoundedRevalidationTask> task;
  try
  {
    task = std::make_unique<BoundedRevalidationTask>(
      options, std::move(expected), authorizationEpoch, std::move(handleBudget));
  }
  catch (...)
  {
    return immediateResult(BoundedScopeRevalidationCompletion::WorkerStartFailed);
  }

  std::optional<BoundedScopeRevalidationCompletion> interruption;
  while (!task->completed())
  {
    interruption = requestedInterruption(options, deadline);
    if (interruption)
    {
      break;
    }
    static_cast<void>(task->waitUntil(std::min(deadline, Clock::now() + kCompletionPoll)));
  }
  if (!interruption && task->completed())
  {
    const BoundedScopeRevalidationResult result = task->result();
    task.reset();
    return result;
  }

  if (!interruption)
  {
    interruption = requestedInterruption(options, deadline);
  }
  const BoundedScopeRevalidationCompletion completion =
    interruption.value_or(BoundedScopeRevalidationCompletion::DeadlineExceeded);
  const Clock::time_point hardReturnDeadline =
    std::min(startedAt + planTimeout + kHardReturnSlack, Clock::now() + kCancellationGrace);
  while (!task->completed() && Clock::now() < hardReturnDeadline)
  {
    task->requestStopAndCancelSynchronousIo();
    static_cast<void>(
      task->waitUntil(std::min(hardReturnDeadline, Clock::now() + kCompletionPoll)));
  }
  if (task->completed())
  {
    const bool innerWorkerQuarantined = task->result().workerQuarantined;
    task.reset();
    return immediateResult(completion, innerWorkerQuarantined);
  }

  quarantine.quarantine(std::move(task));
  admissionGuard.release();
  return immediateResult(completion, true);
}

}  // namespace dedup
