#include "OperationHandleBudget.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <utility>

namespace dedup {

struct OperationHandleBudget::State
{
  mutable std::mutex mutex;
  std::condition_variable_any changed;
  Telemetry telemetry;
  bool valid = true;
};

OperationHandleBudget::AcquireOutcome OperationHandleBudget::validateRequestLocked(
  OperationHandleBudget::State& state, const qsizetype handles)
{
  if (!state.valid || handles <= 0)
  {
    ++state.telemetry.invalidRequests;
    return OperationHandleBudget::AcquireOutcome::InvalidRequest;
  }
  if (handles > state.telemetry.limit - state.telemetry.retainedHandles)
  {
    ++state.telemetry.oversizedRequests;
    return OperationHandleBudget::AcquireOutcome::RequestTooLarge;
  }
  return OperationHandleBudget::AcquireOutcome::Acquired;
}

bool OperationHandleBudget::hasCapacityLocked(
  const OperationHandleBudget::State& state, const qsizetype handles) noexcept
{
  return handles <= state.telemetry.limit - state.telemetry.liveHandles;
}

OperationHandleBudget::Lease OperationHandleBudget::acquireLocked(const qsizetype handles)
{
  m_state->telemetry.liveHandles += handles;
  m_state->telemetry.peakLiveHandles =
    std::max(m_state->telemetry.peakLiveHandles, m_state->telemetry.liveHandles);
  ++m_state->telemetry.totalAcquisitions;
  return Lease(m_state, handles);
}

OperationHandleBudget::Lease::Lease(std::shared_ptr<State> state, const qsizetype count) noexcept
  : m_state(std::move(state)), m_count(count)
{}

OperationHandleBudget::Lease::~Lease() noexcept
{
  release();
}

OperationHandleBudget::Lease::Lease(Lease&& other) noexcept
  : m_state(std::move(other.m_state)), m_count(std::exchange(other.m_count, 0))
{}

OperationHandleBudget::Lease& OperationHandleBudget::Lease::operator=(Lease&& other) noexcept
{
  if (this != &other)
  {
    release();
    m_state = std::move(other.m_state);
    m_count = std::exchange(other.m_count, 0);
  }
  return *this;
}

bool OperationHandleBudget::Lease::valid() const noexcept
{
  return m_state != nullptr && m_count > 0;
}

OperationHandleBudget::Lease
  OperationHandleBudget::Lease::splitOff(const qsizetype handles) noexcept
{
  if (!valid() || handles <= 0 || handles > m_count)
  {
    return {};
  }
  if (handles == m_count)
  {
    return Lease(std::move(m_state), std::exchange(m_count, 0));
  }
  m_count -= handles;
  return Lease(m_state, handles);
}

bool OperationHandleBudget::Lease::belongsTo(const OperationHandleBudget& budget) const noexcept
{
  return valid() && m_state == budget.m_state;
}

void OperationHandleBudget::Lease::release() noexcept
{
  if (!valid()) return;
  const std::shared_ptr<State> state = std::move(m_state);
  const qsizetype count = std::exchange(m_count, 0);
  {
    std::scoped_lock lock(state->mutex);
    state->telemetry.liveHandles -= count;
    ++state->telemetry.totalReleases;
  }
  state->changed.notify_all();
}

OperationHandleBudget::OperationHandleBudget(const qsizetype retainedHandles, const qsizetype limit)
  : m_state(std::make_shared<State>())
{
  const qsizetype normalizedLimit = std::clamp(limit, qsizetype{1}, MaximumHandles);
  m_state->telemetry.limit = normalizedLimit;
  m_state->valid = retainedHandles >= 0 && retainedHandles <= normalizedLimit;
  m_state->telemetry.retainedHandles = std::clamp(retainedHandles, qsizetype{0}, normalizedLimit);
  m_state->telemetry.liveHandles = m_state->telemetry.retainedHandles;
  m_state->telemetry.peakLiveHandles = m_state->telemetry.retainedHandles;
}

OperationHandleBudget::AcquireResult
  OperationHandleBudget::acquire(const qsizetype handles, const std::stop_token stopToken)
{
  if (!m_state) return {};
  std::unique_lock lock(m_state->mutex);
  const AcquireOutcome validation = validateRequestLocked(*m_state, handles);
  if (validation != AcquireOutcome::Acquired) return {validation, {}};
  ++m_state->telemetry.waitingAcquisitions;
  const bool ready =
    m_state->changed.wait(lock, stopToken, [&]() { return hasCapacityLocked(*m_state, handles); });
  --m_state->telemetry.waitingAcquisitions;
  if (!ready)
  {
    ++m_state->telemetry.cancelledAcquisitions;
    return {AcquireOutcome::Cancelled, {}};
  }
  return {AcquireOutcome::Acquired, acquireLocked(handles)};
}

OperationHandleBudget::AcquireResult
  OperationHandleBudget::acquire(const qsizetype handles, const std::atomic_bool* cancelToken)
{
  if (!m_state) return {};
  std::unique_lock lock(m_state->mutex);
  const AcquireOutcome validation = validateRequestLocked(*m_state, handles);
  if (validation != AcquireOutcome::Acquired) return {validation, {}};
  ++m_state->telemetry.waitingAcquisitions;
  while (!hasCapacityLocked(*m_state, handles))
  {
    if (cancelToken != nullptr && cancelToken->load(std::memory_order_acquire))
    {
      --m_state->telemetry.waitingAcquisitions;
      ++m_state->telemetry.cancelledAcquisitions;
      return {AcquireOutcome::Cancelled, {}};
    }
    m_state->changed.wait_for(lock, std::chrono::milliseconds(10));
  }
  if (cancelToken != nullptr && cancelToken->load(std::memory_order_acquire))
  {
    --m_state->telemetry.waitingAcquisitions;
    ++m_state->telemetry.cancelledAcquisitions;
    return {AcquireOutcome::Cancelled, {}};
  }
  --m_state->telemetry.waitingAcquisitions;
  return {AcquireOutcome::Acquired, acquireLocked(handles)};
}

OperationHandleBudget::AcquireResult OperationHandleBudget::tryAcquire(const qsizetype handles)
{
  if (!m_state) return {};
  std::scoped_lock lock(m_state->mutex);
  const AcquireOutcome validation = validateRequestLocked(*m_state, handles);
  if (validation != AcquireOutcome::Acquired) return {validation, {}};
  if (!hasCapacityLocked(*m_state, handles))
  {
    ++m_state->telemetry.wouldBlockAcquisitions;
    return {AcquireOutcome::WouldBlock, {}};
  }
  return {AcquireOutcome::Acquired, acquireLocked(handles)};
}

OperationHandleBudget::Telemetry OperationHandleBudget::telemetry() const noexcept
{
  if (!m_state) return {};
  std::scoped_lock lock(m_state->mutex);
  return m_state->telemetry;
}

void OperationHandleBudget::notifyWaiters() noexcept
{
  if (m_state) m_state->changed.notify_all();
}

}  // namespace dedup
