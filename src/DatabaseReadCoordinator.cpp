#include "DatabaseReadCoordinator.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QThread>
#include <QtCore/QUuid>

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

template<typename Value>
quintptr threadIdValue(Value value)
{
  if constexpr (std::is_pointer_v<Value>)
    return reinterpret_cast<quintptr>(value);
  else
    return static_cast<quintptr>(value);
}

qint64 elapsedMilliseconds(const Clock::time_point startedAt)
{
  return std::max<qint64>(
    0,
    std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - startedAt).count());
}

struct ReaderEntry final
{
  DatabaseReadOwner owner;
  Clock::time_point startedAt = Clock::now();
  std::function<void()> cancellationCallback;
  bool cancellationRequested = false;
};

}  // namespace

struct DatabaseReadCoordinator::State final
{
  mutable std::mutex mutex;
  std::condition_variable condition;
  std::unordered_map<std::uint64_t, std::shared_ptr<ReaderEntry>> readers;
  std::uint64_t nextLeaseId = 1;
  std::uint64_t nextBarrierId = 1;
  std::uint64_t activeBarriers = 0;
};

QString databaseReadKindName(const DatabaseReadKind kind)
{
  switch (kind)
  {
    case DatabaseReadKind::ProgressiveGroups:
      return QStringLiteral("progressive-groups");
    case DatabaseReadKind::SelectedFiles:
      return QStringLiteral("selected-files");
    case DatabaseReadKind::BulkMark:
      return QStringLiteral("bulk-mark");
    case DatabaseReadKind::LocationIndex:
      return QStringLiteral("location-index");
    case DatabaseReadKind::Other:
      return QStringLiteral("other");
  }
  return QStringLiteral("other");
}

DatabaseReadCoordinator::DatabaseReadCoordinator() : m_state(std::make_shared<State>())
{}

DatabaseReadCoordinator::Lease::Lease(
  std::shared_ptr<State> state, const std::uint64_t leaseId) noexcept
  : m_state(std::move(state)), m_leaseId(leaseId)
{}

DatabaseReadCoordinator::Lease::~Lease()
{
  release();
}

DatabaseReadCoordinator::Lease::Lease(Lease&& other) noexcept
  : m_state(std::move(other.m_state)), m_leaseId(std::exchange(other.m_leaseId, 0))
{}

DatabaseReadCoordinator::Lease& DatabaseReadCoordinator::Lease::operator=(Lease&& other) noexcept
{
  if (this == &other)
    return *this;
  release();
  m_state = std::move(other.m_state);
  m_leaseId = std::exchange(other.m_leaseId, 0);
  return *this;
}

bool DatabaseReadCoordinator::Lease::isValid() const noexcept
{
  return m_leaseId != 0 && static_cast<bool>(m_state);
}

std::uint64_t DatabaseReadCoordinator::Lease::id() const noexcept
{
  return m_leaseId;
}

DatabaseReadOwner DatabaseReadCoordinator::Lease::owner() const
{
  const auto state = m_state;
  if (!state || m_leaseId == 0)
    return {};

  std::lock_guard lock(state->mutex);
  const auto iterator = state->readers.find(m_leaseId);
  if (iterator == state->readers.end())
    return {};
  DatabaseReadOwner owner = iterator->second->owner;
  owner.ageMs = elapsedMilliseconds(iterator->second->startedAt);
  owner.cancellationRequested = iterator->second->cancellationRequested;
  return owner;
}

bool DatabaseReadCoordinator::Lease::cancellationRequested() const noexcept
{
  const auto state = m_state;
  if (!state || m_leaseId == 0)
    return false;
  std::lock_guard lock(state->mutex);
  const auto iterator = state->readers.find(m_leaseId);
  return iterator != state->readers.end() && iterator->second->cancellationRequested;
}

bool DatabaseReadCoordinator::Lease::updateProcessIdentity(
  const qint64 processId, const quintptr threadId) noexcept
{
  if (processId <= 0)
    return false;
  const auto state = m_state;
  if (!state || m_leaseId == 0)
    return false;
  std::lock_guard lock(state->mutex);
  const auto iterator = state->readers.find(m_leaseId);
  if (iterator == state->readers.end())
    return false;
  iterator->second->owner.processId = processId;
  if (threadId != 0)
    iterator->second->owner.threadId = threadId;
  return true;
}

void DatabaseReadCoordinator::Lease::release() noexcept
{
  const auto state = std::exchange(m_state, {});
  const std::uint64_t leaseId = std::exchange(m_leaseId, 0);
  if (!state || leaseId == 0)
    return;

  {
    std::lock_guard lock(state->mutex);
    state->readers.erase(leaseId);
  }
  state->condition.notify_all();
}

DatabaseReadCoordinator::Barrier::Barrier(
  std::shared_ptr<State> state, const std::uint64_t barrierId, QString reason) noexcept
  : m_state(std::move(state))
  , m_barrierId(barrierId)
  , m_id(QStringLiteral("reader-barrier-%1").arg(barrierId))
  , m_reason(std::move(reason))
{}

DatabaseReadCoordinator::Barrier::~Barrier()
{
  release();
}

DatabaseReadCoordinator::Barrier::Barrier(Barrier&& other) noexcept
  : m_state(std::move(other.m_state))
  , m_barrierId(std::exchange(other.m_barrierId, 0))
  , m_id(std::move(other.m_id))
  , m_reason(std::move(other.m_reason))
{}

DatabaseReadCoordinator::Barrier& DatabaseReadCoordinator::Barrier::operator=(Barrier&& other) noexcept
{
  if (this == &other)
    return *this;
  release();
  m_state = std::move(other.m_state);
  m_barrierId = std::exchange(other.m_barrierId, 0);
  m_id = std::move(other.m_id);
  m_reason = std::move(other.m_reason);
  return *this;
}

bool DatabaseReadCoordinator::Barrier::isActive() const noexcept
{
  return m_barrierId != 0 && static_cast<bool>(m_state);
}

QString DatabaseReadCoordinator::Barrier::id() const
{
  return m_id;
}

bool DatabaseReadCoordinator::Barrier::cancelActiveReaders() const noexcept
{
  const auto state = m_state;
  if (!state || m_barrierId == 0)
    return false;

  std::vector<std::shared_ptr<ReaderEntry>> entries;
  {
    std::lock_guard lock(state->mutex);
    entries.reserve(state->readers.size());
    for (const auto& [id, entry] : state->readers)
    {
      Q_UNUSED(id);
      if (!entry->cancellationRequested)
      {
        entry->cancellationRequested = true;
        entry->owner.cancellationRequested = true;
        entries.push_back(entry);
      }
    }
  }

  bool issued = false;
  for (const auto& entry : entries)
  {
    issued = true;
    if (!entry->cancellationCallback)
      continue;
    try
    {
      entry->cancellationCallback();
    }
    catch (...)
    {
      // Cancellation is best effort. The lease stays visible until the reader closes, so a throwing
      // callback cannot hide the reader from the barrier.
    }
  }
  return issued;
}

DatabaseReadBarrierResult DatabaseReadCoordinator::Barrier::cancelAndWait(
  const std::chrono::milliseconds timeout) const
{
  DatabaseReadBarrierResult result;
  result.barrierId = m_id;
  result.reason = m_reason;
  result.cancellationIssued = cancelActiveReaders();

  const auto state = m_state;
  if (!state || m_barrierId == 0)
  {
    result.drained = true;
    return result;
  }

  const auto boundedTimeout = std::max(timeout, std::chrono::milliseconds::zero());
  const auto startedAt = Clock::now();
  const auto deadline = startedAt + boundedTimeout;
  std::unique_lock lock(state->mutex);
  const bool drained = state->condition.wait_until(lock, deadline, [state]() {
    return state->readers.empty();
  });
  result.waitedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                      Clock::now() - startedAt)
                      .count();
  result.drained = drained;
  result.timedOut = !drained;
  result.activeReaders = static_cast<int>(state->readers.size());
  result.remainingOwners.reserve(result.activeReaders);
  for (const auto& [id, entry] : state->readers)
  {
    Q_UNUSED(id);
    DatabaseReadOwner owner = entry->owner;
    owner.ageMs = elapsedMilliseconds(entry->startedAt);
    owner.cancellationRequested = entry->cancellationRequested;
    result.remainingOwners.push_back(std::move(owner));
  }
  return result;
}

void DatabaseReadCoordinator::Barrier::release() noexcept
{
  const auto state = std::exchange(m_state, {});
  const std::uint64_t barrierId = std::exchange(m_barrierId, 0);
  if (!state || barrierId == 0)
    return;
  {
    std::lock_guard lock(state->mutex);
    if (state->activeBarriers > 0)
      --state->activeBarriers;
  }
  state->condition.notify_all();
}

std::optional<DatabaseReadCoordinator::Lease> DatabaseReadCoordinator::tryAcquire(
  const DatabaseReadKind kind,
  QString operationId,
  const qint64 generation,
  std::function<void()> cancellationCallback)
{
  return tryAcquire(DatabaseReadRegistration{
    kind,
    std::move(operationId),
    generation,
    0,
    0,
    std::move(cancellationCallback)});
}

std::optional<DatabaseReadCoordinator::Lease> DatabaseReadCoordinator::tryAcquire(
  DatabaseReadRegistration registration)
{
  const auto state = m_state;
  std::lock_guard lock(state->mutex);
  if (state->activeBarriers != 0)
    return std::nullopt;

  const std::uint64_t leaseId = state->nextLeaseId++;
  auto entry = std::make_shared<ReaderEntry>();
  entry->owner.leaseId = leaseId;
  entry->owner.kind = registration.kind;
  entry->owner.operationId = std::move(registration.operationId);
  entry->owner.generation = registration.generation;
  entry->owner.startedAtUtc = QDateTime::currentDateTimeUtc();
  entry->owner.threadId = registration.threadId == 0
                            ? threadIdValue(QThread::currentThreadId())
                            : registration.threadId;
  entry->owner.processId = registration.processId == 0
                             ? QCoreApplication::applicationPid()
                             : registration.processId;
  entry->startedAt = Clock::now();
  entry->cancellationCallback = std::move(registration.cancellationCallback);
  state->readers.emplace(leaseId, std::move(entry));
  return Lease(state, leaseId);
}

DatabaseReadCoordinator::Barrier DatabaseReadCoordinator::beginBarrier(QString reason)
{
  const auto state = m_state;
  std::lock_guard lock(state->mutex);
  const std::uint64_t barrierId = state->nextBarrierId++;
  ++state->activeBarriers;
  return Barrier(state, barrierId, std::move(reason));
}

bool DatabaseReadCoordinator::cancelActiveReaders() noexcept
{
  auto barrier = beginBarrier(QStringLiteral("reader-cancellation"));
  const bool issued = barrier.cancelActiveReaders();
  barrier.release();
  return issued;
}

DatabaseReadBarrierResult DatabaseReadCoordinator::waitForDrain(
  const std::chrono::milliseconds timeout) const
{
  DatabaseReadBarrierResult result;
  const auto state = m_state;
  const auto startedAt = Clock::now();
  const auto deadline = startedAt + std::max(timeout, std::chrono::milliseconds::zero());
  std::unique_lock lock(state->mutex);
  const bool drained = state->condition.wait_until(lock, deadline, [state]() {
    return state->readers.empty();
  });
  result.waitedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                      Clock::now() - startedAt)
                      .count();
  result.drained = drained;
  result.timedOut = !drained;
  result.activeReaders = static_cast<int>(state->readers.size());
  result.remainingOwners.reserve(result.activeReaders);
  for (const auto& [id, entry] : state->readers)
  {
    Q_UNUSED(id);
    DatabaseReadOwner owner = entry->owner;
    owner.ageMs = elapsedMilliseconds(entry->startedAt);
    owner.cancellationRequested = entry->cancellationRequested;
    result.remainingOwners.push_back(std::move(owner));
  }
  return result;
}

bool DatabaseReadCoordinator::admissionOpen() const noexcept
{
  const auto state = m_state;
  std::lock_guard lock(state->mutex);
  return state->activeBarriers == 0;
}

bool DatabaseReadCoordinator::barrierActive() const noexcept
{
  return !admissionOpen();
}

int DatabaseReadCoordinator::activeReaderCount() const noexcept
{
  const auto state = m_state;
  std::lock_guard lock(state->mutex);
  return static_cast<int>(state->readers.size());
}

QVector<DatabaseReadOwner> DatabaseReadCoordinator::activeReaders() const
{
  QVector<DatabaseReadOwner> owners;
  const auto state = m_state;
  std::lock_guard lock(state->mutex);
  owners.reserve(static_cast<qsizetype>(state->readers.size()));
  for (const auto& [id, entry] : state->readers)
  {
    Q_UNUSED(id);
    DatabaseReadOwner owner = entry->owner;
    owner.ageMs = elapsedMilliseconds(entry->startedAt);
    owner.cancellationRequested = entry->cancellationRequested;
    owners.push_back(std::move(owner));
  }
  return owners;
}
