#include "DirectoryDiscoveryStream.h"

#include "Diagnostics.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <limits>
#include <mutex>
#include <stop_token>
#include <utility>

#include <QtCore/QScopeGuard>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <qt_windows.h>
#endif

namespace dedup {
namespace {

constexpr std::size_t kMaximumBufferedEntries = 4096U;
constexpr std::size_t kEntriesPerQuantum = 512U;
constexpr std::size_t kDirectoriesPerQuantum = 1U;
constexpr std::size_t kDefaultBufferedBytes = std::size_t{8U} * 1024U * 1024U;
constexpr std::size_t kBatchAllocationOverhead = sizeof(void*) * 4U;
constexpr auto kNativeQuantumDiagnosticThreshold = std::chrono::milliseconds{100};
// Native walk errors can contain a path several thousand characters long, which could push a
// terminal batch over the stream's byte limit. The path is dropped here. The operation and
// error_code stay in AuthorizedAdvanceResult.
constexpr int kMaximumDiagnosticCharacters = 256;
constexpr auto kPausePollInterval = std::chrono::milliseconds{25};

[[nodiscard]] std::size_t saturatingAdd(const std::size_t left, const std::size_t right) noexcept
{
  return right > std::numeric_limits<std::size_t>::max() - left
         ? std::numeric_limits<std::size_t>::max()
         : left + right;
}

[[nodiscard]] std::size_t saturatingMultiply(
  const std::size_t left,
  const std::size_t right) noexcept
{
  return left != 0U && right > std::numeric_limits<std::size_t>::max() / left
           ? std::numeric_limits<std::size_t>::max()
           : left * right;
}

[[nodiscard]] std::size_t nativePathCapacityBytes(const std::filesystem::path& path) noexcept
{
  using ValueType = std::filesystem::path::value_type;
  return saturatingMultiply(path.native().capacity(), sizeof(ValueType));
}

[[nodiscard]] std::size_t nativeEntryPathBytes(
  const NativeDirectoryEntry& entry) noexcept
{
  std::size_t bytes = nativePathCapacityBytes(entry.path);
  bytes = saturatingAdd(bytes, nativePathCapacityBytes(entry.name));
  bytes = saturatingAdd(bytes, nativePathCapacityBytes(entry.relativePath));
  return bytes;
}

[[nodiscard]] std::size_t batchRetainedBytes(
  const DirectoryDiscoveryStream::Batch& batch) noexcept
{
  std::size_t bytes = saturatingAdd(sizeof(DirectoryDiscoveryStream::Batch),
                                    kBatchAllocationOverhead);
  const qsizetype capacity = batch.entries.capacity();
  if (capacity > 0)
  {
    bytes = saturatingAdd(
      bytes,
      saturatingMultiply(static_cast<std::size_t>(capacity), sizeof(NativeDirectoryEntry)));
  }
  for (const NativeDirectoryEntry& entry : batch.entries)
  {
    bytes = saturatingAdd(bytes, nativeEntryPathBytes(entry));
  }
  const qsizetype errorCapacity = batch.error.capacity();
  if (errorCapacity > 0)
  {
    bytes = saturatingAdd(
      bytes,
      saturatingMultiply(static_cast<std::size_t>(errorCapacity), sizeof(QChar)));
  }
  if (batch.advance.error.has_value())
  {
    bytes = saturatingAdd(bytes, nativePathCapacityBytes(batch.advance.error->path));
  }
  return bytes;
}

void compactBatchDiagnostics(DirectoryDiscoveryStream::Batch& batch)
{
  if (batch.advance.error.has_value())
  {
    // Drop the path, which can be very long. The operation and native error code stay, and the
    // caller knows which scope failed.
    std::filesystem::path omittedPath;
    batch.advance.error->path.swap(omittedPath);
  }
  if (batch.error.size() > kMaximumDiagnosticCharacters)
  {
    batch.error = batch.error.left(kMaximumDiagnosticCharacters);
    batch.error.squeeze();
  }
}

[[nodiscard]] const char* authorizedAdvanceStatusName(
  const NativeDirectoryWalker::AuthorizedAdvanceStatus status) noexcept
{
  switch (status)
  {
    case NativeDirectoryWalker::AuthorizedAdvanceStatus::Yielded:
      return "yielded";
    case NativeDirectoryWalker::AuthorizedAdvanceStatus::Completed:
      return "completed";
    case NativeDirectoryWalker::AuthorizedAdvanceStatus::Cancelled:
      return "cancelled";
    case NativeDirectoryWalker::AuthorizedAdvanceStatus::Failed:
      return "failed";
  }
  return "unknown";
}

}  // namespace

struct DirectoryDiscoveryStream::State final
{
  enum class ProducerActivity : std::uint8_t
  {
    Idle = 0,
    NativeAdvance = 1,
    QueuePublish = 2,
  };

  mutable std::mutex mutex;
  std::condition_variable condition;
  std::deque<Batch> batches;
  std::size_t bufferedEntryCount = 0U;
  std::size_t bufferedByteCount = 0U;
  std::size_t maxBufferedEntries = kMaximumBufferedEntries;
  std::size_t maxBufferedBatches = kMaximumBufferedEntries / kEntriesPerQuantum;
  std::size_t maxBufferedBytes = kDefaultBufferedBytes;
  std::size_t publishedEntryCount = 0U;
  std::atomic<bool> stopRequested{false};
  std::atomic<bool> finished{false};
  std::shared_ptr<std::atomic_bool> pauseGate;
  std::shared_ptr<std::atomic_int> activity;
  std::shared_ptr<std::mutex> pauseMutex;
  ProducerActivity producerActivity = ProducerActivity::Idle;
  bool terminalBatchPublished = false;
  bool terminalBatchTaken = false;
  // A full queue must not delay cancellation, destruction or a terminal error. Keep only the
  // terminal status here until the queue drains, so no diagnostic text gets around the byte limit.
  std::optional<NativeDirectoryWalker::AuthorizedAdvanceStatus> deferredTerminalStatus;
  std::optional<CloudFileStatus> deferredCloudStatus;
};

DirectoryDiscoveryStream::DirectoryDiscoveryStream(
  NativeDirectoryWalker::AuthorizedSession&& session,
  CancellationCallback cancelled,
  PauseCallback paused,
  const std::size_t maxBufferedEntries,
  const std::size_t maxBufferedBytes,
  std::function<void()> afterNonTerminalAdvanceForTesting,
  std::shared_ptr<std::atomic_bool> pauseGate,
  std::shared_ptr<std::atomic_int> activity,
  std::shared_ptr<std::mutex> pauseMutex)
  : m_state(std::make_shared<State>())
{
  m_state->maxBufferedEntries = std::clamp<std::size_t>(
    maxBufferedEntries, std::size_t{1U}, kMaximumBufferedEntries);
  m_state->maxBufferedBatches = std::max(
    std::size_t{1U},
    (m_state->maxBufferedEntries + kEntriesPerQuantum - 1U) / kEntriesPerQuantum);
  const std::size_t minimumBufferedBytes = saturatingAdd(
    saturatingAdd(sizeof(Batch), kBatchAllocationOverhead), sizeof(NativeDirectoryEntry));
  m_state->maxBufferedBytes = std::max(maxBufferedBytes, minimumBufferedBytes);
  m_state->pauseGate = pauseGate ? std::move(pauseGate)
                                 : std::make_shared<std::atomic_bool>(false);
  m_state->activity = activity ? std::move(activity)
                               : std::make_shared<std::atomic_int>(0);
  m_state->pauseMutex = pauseMutex ? std::move(pauseMutex)
                                   : std::make_shared<std::mutex>();

  auto ownedSession = std::make_unique<NativeDirectoryWalker::AuthorizedSession>(
    std::move(session));
  m_worker = std::jthread(
    [state = m_state,
     ownedSession = std::move(ownedSession),
     cancelled = std::move(cancelled),
     paused = std::move(paused),
     afterNonTerminalAdvanceForTesting = std::move(afterNonTerminalAdvanceForTesting)](
      const std::stop_token stopToken) mutable {
#ifdef Q_OS_WIN
      static_cast<void>(SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL));
#endif
      DirectoryDiscoveryStream::runProducer(
        state,
        std::move(ownedSession),
        std::move(cancelled),
        std::move(paused),
        stopToken,
        std::move(afterNonTerminalAdvanceForTesting));
    });
}

DirectoryDiscoveryStream::~DirectoryDiscoveryStream()
{
  requestStop();
  // std::jthread joins here. The producer destroys its session before it returns, so every
  // no-follow handle is closed by the time the stream is gone.
}

DirectoryDiscoveryStream::DirectoryDiscoveryStream(
  const InspectedFile& scopeAnchor,
  CloudFileWorkerRequest request,
  CancellationCallback cancelled,
  PauseCallback paused,
  const std::size_t maxBufferedEntries,
  const std::size_t maxBufferedBytes,
  std::shared_ptr<std::atomic_bool> pauseGate,
  std::shared_ptr<std::atomic_int> activity,
  std::shared_ptr<std::mutex> pauseMutex,
  CloudFileWorkerClient::Options cloudOptions)
  : m_state(std::make_shared<State>())
{
  m_state->maxBufferedEntries = std::clamp<std::size_t>(maxBufferedEntries, 1, kMaximumBufferedEntries);
  m_state->maxBufferedBatches = m_state->maxBufferedEntries;
  m_state->maxBufferedBytes = std::max(maxBufferedBytes,
    sizeof(Batch) + kBatchAllocationOverhead + sizeof(NativeDirectoryEntry));
  m_state->pauseGate = pauseGate ? std::move(pauseGate) : std::make_shared<std::atomic_bool>(false);
  m_state->activity = activity ? std::move(activity) : std::make_shared<std::atomic_int>(0);
  m_state->pauseMutex = pauseMutex ? std::move(pauseMutex) : std::make_shared<std::mutex>();
  auto anchor = std::make_shared<InspectedFile>();
  if (auto duplicate = duplicatePhysicalFileHandle(scopeAnchor)) anchor->handle = std::move(*duplicate);
  anchor->identity = scopeAnchor.identity;
  anchor->ancestorIdentities = scopeAnchor.ancestorIdentities;
  anchor->reparseAccess = scopeAnchor.reparseAccess;
  request.operation = CloudFileOperation::EnumerateDirectory;
  m_worker = std::jthread([state = m_state, anchor = std::move(anchor), request = std::move(request),
    cancelled = std::move(cancelled), paused = std::move(paused), cloudOptions = std::move(cloudOptions)](
    const std::stop_token stopToken) mutable {
    const auto stopped = [&] {
      return stopToken.stop_requested() || state->stopRequested.load(std::memory_order_acquire)
        || (cancelled && cancelled());
    };
    const auto setActivity = [&](State::ProducerActivity value) {
      const std::scoped_lock lock(state->mutex);
      state->producerActivity = value;
      state->activity->store(static_cast<int>(value), std::memory_order_release);
    };
    bool oversized = false;
    const auto publish = [&](const QVector<NativeDirectoryEntry>& entries) {
      setActivity(State::ProducerActivity::QueuePublish);
      for (const auto& entry : entries)
      {
        Batch batch;
        batch.entries.push_back(entry);
        batch.advance.status = NativeDirectoryWalker::AuthorizedAdvanceStatus::Yielded;
        batch.advance.quantumEntries = 1;
        const std::size_t bytes = batchRetainedBytes(batch);
        if (bytes > state->maxBufferedBytes) { oversized = true; return false; }
        for (;;)
        {
          if (stopped()) return false;
          const bool externalPause = paused && paused();
          std::unique_lock pauseLock(*state->pauseMutex);
          std::unique_lock lock(state->mutex);
          if (!externalPause && !state->pauseGate->load(std::memory_order_acquire)
              && state->batches.size() < state->maxBufferedBatches
              && state->bufferedEntryCount < state->maxBufferedEntries
              && bytes <= state->maxBufferedBytes - state->bufferedByteCount)
          {
            ++state->publishedEntryCount; ++state->bufferedEntryCount;
            state->bufferedByteCount += bytes;
            state->batches.push_back(std::move(batch));
            lock.unlock(); pauseLock.unlock(); state->condition.notify_all(); break;
          }
          pauseLock.unlock();
          state->condition.wait_for(lock, kPausePollInterval);
        }
      }
      setActivity(State::ProducerActivity::NativeAdvance);
      return true;
    };
    CloudFileWorkerResult result;
    try
    {
      setActivity(State::ProducerActivity::NativeAdvance);
      result = CloudFileWorkerClient(std::move(cloudOptions)).run(*anchor, request,
        &state->stopRequested, {}, publish, stopped);
      if (oversized)
      { result.status = CloudFileStatus::DeferredProvider; result.error = QStringLiteral("Cloud directory entry exceeds the stream memory budget."); }
    }
    catch (...)
    { result.status = CloudFileStatus::DeferredProvider; }
    // Source I/O runs only in the helper process, so joining this thread never waits for a
    // filesystem provider to cancel.
    anchor.reset();
    const auto status = result.completed() ? NativeDirectoryWalker::AuthorizedAdvanceStatus::Completed
      : result.status == CloudFileStatus::Cancelled ? NativeDirectoryWalker::AuthorizedAdvanceStatus::Cancelled
      : NativeDirectoryWalker::AuthorizedAdvanceStatus::Failed;
    {
      const std::scoped_lock lock(state->mutex);
      state->deferredTerminalStatus = status;
      state->deferredCloudStatus = result.status;
      state->producerActivity = State::ProducerActivity::Idle;
      state->activity->store(0, std::memory_order_release);
      state->finished.store(true, std::memory_order_release);
    }
    state->condition.notify_all();
  });
}

std::optional<DirectoryDiscoveryStream::Batch> DirectoryDiscoveryStream::tryTake()
{
  const std::shared_ptr<State> state = m_state;
  std::unique_lock lock(state->mutex);
  if (state->batches.empty())
  {
    if (state->deferredTerminalStatus.has_value()
        && state->finished.load(std::memory_order_acquire))
    {
      const NativeDirectoryWalker::AuthorizedAdvanceStatus status =
        *state->deferredTerminalStatus;
      state->deferredTerminalStatus.reset();
      state->terminalBatchTaken = true;
      Batch terminal;
      terminal.advance.status = status;
      terminal.cloudStatus = state->deferredCloudStatus;
      state->deferredCloudStatus.reset();
      if (status == NativeDirectoryWalker::AuthorizedAdvanceStatus::Failed)
      {
        terminal.error = QStringLiteral("Authorized directory stream failed.");
      }
      return terminal;
    }
    return std::nullopt;
  }

  const std::size_t batchBytes = batchRetainedBytes(state->batches.front());
  Batch batch = std::move(state->batches.front());
  state->bufferedEntryCount -= batch.entries.size();
  state->bufferedByteCount = batchBytes > state->bufferedByteCount
                               ? 0U
                               : state->bufferedByteCount - batchBytes;
  state->batches.pop_front();
  if (batch.advance.terminal())
  {
    state->terminalBatchTaken = true;
  }
  lock.unlock();
  state->condition.notify_all();
  return batch;
}

bool DirectoryDiscoveryStream::waitForData(const std::chrono::milliseconds timeout)
{
  const std::shared_ptr<State> state = m_state;
  std::unique_lock lock(state->mutex);
  const auto ready = [&]() { return !state->batches.empty() || state->finished.load(); };
  if (!ready() && !state->condition.wait_for(lock, timeout, ready))
  {
    return false;
  }
  return ready();
}

void DirectoryDiscoveryStream::requestStop() noexcept
{
  if (!m_state)
  {
    return;
  }
  m_state->stopRequested.store(true, std::memory_order_release);
  m_state->condition.notify_all();
  if (m_worker.joinable())
  {
    m_worker.request_stop();
#ifdef Q_OS_WIN
    // Also interrupt a native directory read that is blocking. The thread stays joinable until the
    // read returns. Never detach a producer that owns a cursor or release its lease under it.
    static_cast<void>(CancelSynchronousIo(m_worker.native_handle()));
#endif
  }
}

std::size_t DirectoryDiscoveryStream::publishedEntries() const noexcept
{
  const std::shared_ptr<State> state = m_state;
  if (!state)
  {
    return 0U;
  }
  const std::scoped_lock lock(state->mutex);
  return state->publishedEntryCount;
}

std::size_t DirectoryDiscoveryStream::bufferedEntries() const noexcept
{
  const std::shared_ptr<State> state = m_state;
  if (!state)
  {
    return 0U;
  }
  const std::scoped_lock lock(state->mutex);
  return state->bufferedEntryCount;
}

bool DirectoryDiscoveryStream::hasQueuedBatches() const noexcept
{
  const std::shared_ptr<State> state = m_state;
  if (!state)
  {
    return false;
  }
  const std::scoped_lock lock(state->mutex);
  return !state->batches.empty()
    || (state->deferredTerminalStatus.has_value()
        && state->finished.load(std::memory_order_acquire));
}

std::size_t DirectoryDiscoveryStream::bufferedBytes() const noexcept
{
  const std::shared_ptr<State> state = m_state;
  if (!state)
  {
    return 0U;
  }
  const std::scoped_lock lock(state->mutex);
  return state->bufferedByteCount;
}

bool DirectoryDiscoveryStream::finished() const noexcept
{
  return m_state && m_state->finished.load(std::memory_order_acquire);
}

bool DirectoryDiscoveryStream::terminalConsumed() const noexcept
{
  const std::shared_ptr<State> state = m_state;
  if (!state)
  {
    return false;
  }
  const std::scoped_lock lock(state->mutex);
  return state->terminalBatchTaken;
}

bool DirectoryDiscoveryStream::pauseBoundaryQuiescent() const noexcept
{
  const std::shared_ptr<State> state = m_state;
  if (!state)
  {
    return true;
  }
  const std::scoped_lock pauseLock(*state->pauseMutex);
  const std::scoped_lock lock(state->mutex);
  // Do not acknowledge a pause during a native walk. A producer waiting to publish is safe only
  // while the gate is closed: its batch stays on its stack and the queue cannot change until
  // Resume.
  if (state->producerActivity == State::ProducerActivity::NativeAdvance)
  {
    return false;
  }
  if (state->producerActivity == State::ProducerActivity::QueuePublish)
  {
    return state->pauseGate->load(std::memory_order_acquire);
  }
  return true;
}

void DirectoryDiscoveryStream::wakeForResume() noexcept
{
  const std::shared_ptr<State> state = m_state;
  if (state)
  {
    state->condition.notify_all();
  }
}

void DirectoryDiscoveryStream::runProducer(
  const std::shared_ptr<State>& state,
  std::unique_ptr<NativeDirectoryWalker::AuthorizedSession> session,
  CancellationCallback cancelled,
  PauseCallback paused,
  const std::stop_token stopToken,
  std::function<void()> afterNonTerminalAdvanceForTesting) noexcept
{
  const auto stopRequested = [&]() noexcept {
    if (stopToken.stop_requested() || state->stopRequested.load(std::memory_order_acquire))
    {
      return true;
    }
    if (!cancelled)
    {
      return false;
    }
    try
    {
      return cancelled();
    }
    catch (...)
    {
      // An exception from the cancel callback counts as a cancellation and must not leave the
      // producer thread. The coordinator can retry from the last saved boundary.
      return true;
    }
  };

  const auto pausedNow = [&]() noexcept {
    if (!paused)
    {
      return false;
    }
    try
    {
      return paused();
    }
    catch (...)
    {
      return false;
    }
  };

  const auto pauseGateActive = [&]() noexcept {
    return state->pauseGate != nullptr
      && state->pauseGate->load(std::memory_order_acquire);
  };

  const auto setActivity = [&](const State::ProducerActivity activity) noexcept {
    {
      const std::scoped_lock lock(state->mutex);
      state->producerActivity = activity;
      if (state->activity != nullptr)
      {
        state->activity->store(static_cast<int>(activity), std::memory_order_release);
      }
    }
    state->condition.notify_all();
  };

  const auto finalize = [&]() noexcept {
    // The session, its root handles, the frontier and the handle lease are destroyed before the
    // finished flag becomes visible.
    session.reset();
    state->finished.store(true, std::memory_order_release);
    state->condition.notify_all();
  };

  enum class PublishStatus : std::uint8_t
  {
    Published,
    Stopped,
    Failed,
  };

  const auto waitForPauseRelease = [&](const bool nativeActivity) noexcept {
    setActivity(State::ProducerActivity::QueuePublish);
    std::unique_lock pauseWaitLock(state->mutex);
    while (pauseGateActive()
           && !state->stopRequested.load(std::memory_order_acquire)
           && !stopToken.stop_requested())
    {
      static_cast<void>(state->condition.wait_for(pauseWaitLock, kPausePollInterval));
    }
    const bool stopped = state->stopRequested.load(std::memory_order_acquire)
      || stopToken.stop_requested();
    pauseWaitLock.unlock();
    setActivity(nativeActivity
                  ? State::ProducerActivity::NativeAdvance
                  : State::ProducerActivity::Idle);
    return !stopped;
  };

  const auto publish = [&](Batch& batch, const bool terminal, const bool nativeActivity)
    -> PublishStatus {
    // Compact before measuring. A failed advance can carry a very long path, and rejecting that
    // terminal batch would leave the consumer waiting forever.
    compactBatchDiagnostics(batch);
    const std::size_t batchBytes = batchRetainedBytes(batch);
    if (batchBytes > state->maxBufferedBytes)
    {
      return PublishStatus::Failed;
    }
    for (;;)
    {
      std::unique_lock lock(state->mutex);
      const auto room = [&]() {
        return state->batches.size() < state->maxBufferedBatches
          && static_cast<std::size_t>(batch.entries.size())
               <= state->maxBufferedEntries - state->bufferedEntryCount
          && batchBytes <= state->maxBufferedBytes - state->bufferedByteCount;
      };
      bool retryAfterPause = false;
      while (!room())
      {
        if (state->stopRequested.load(std::memory_order_acquire)
            || stopToken.stop_requested())
        {
          return PublishStatus::Stopped;
        }
        if (pauseGateActive())
        {
          lock.unlock();
          if (!waitForPauseRelease(nativeActivity))
          {
            return PublishStatus::Stopped;
          }
          retryAfterPause = true;
          break;
        }
        static_cast<void>(state->condition.wait_for(lock, kPausePollInterval));
        if (room())
        {
          break;
        }
        // Do not invoke the external callback while holding the queue mutex.
        lock.unlock();
        const bool externallyCancelled = stopRequested();
        lock.lock();
        if (externallyCancelled)
        {
          return PublishStatus::Stopped;
        }
      }
      if (retryAfterPause)
      {
        continue;
      }

      // Check the gate and push to the queue in one step with the coordinator locked out. The
      // producer holds pauseMutex only for this short section, never while waiting for room.
      lock.unlock();
      std::unique_lock pauseLock(*state->pauseMutex);
      lock.lock();
      if (pauseGateActive())
      {
        lock.unlock();
        pauseLock.unlock();
        if (!waitForPauseRelease(nativeActivity))
        {
          return PublishStatus::Stopped;
        }
        continue;
      }

      const std::size_t entryCount = batch.entries.size();
      state->batches.push_back(std::move(batch));
      state->publishedEntryCount = saturatingAdd(state->publishedEntryCount, entryCount);
      state->bufferedEntryCount = saturatingAdd(state->bufferedEntryCount, entryCount);
      state->bufferedByteCount = saturatingAdd(state->bufferedByteCount, batchBytes);
      if (terminal)
      {
        state->terminalBatchPublished = true;
      }
      lock.unlock();
      pauseLock.unlock();
      state->condition.notify_all();
      return PublishStatus::Published;
    }
  };

  const auto publishTerminalOrDefer = [&](Batch terminal) noexcept {
    const NativeDirectoryWalker::AuthorizedAdvanceStatus status = terminal.advance.status;
    try
    {
      compactBatchDiagnostics(terminal);
      if (publish(terminal, true, false) == PublishStatus::Published)
      {
        return;
      }
    }
    catch (...)
    {
      // Publishing the terminal batch can fail on a full queue or an allocation. Keep only its
      // status below, and the consumer builds a generic message.
    }
    const std::scoped_lock lock(state->mutex);
    if (!state->terminalBatchPublished && !state->deferredTerminalStatus.has_value())
    {
      state->deferredTerminalStatus = status;
    }
  };

  try
  {
    if (!session)
    {
      finalize();
      return;
    }

    NativeDirectoryWalker::AuthorizedAdvanceStatus terminalStatusOnAbort =
      NativeDirectoryWalker::AuthorizedAdvanceStatus::Cancelled;
    while (!stopRequested())
    {
      // Poll the pause flag, so the owner can clear it while the worker sleeps without another
      // stream call. requestStop() wakes the wait at once.
      if (pausedNow() || pauseGateActive())
      {
        setActivity(State::ProducerActivity::Idle);
        std::unique_lock lock(state->mutex);
        state->condition.wait_for(lock, kPausePollInterval, [&]() {
          return state->stopRequested.load(std::memory_order_acquire)
            || stopToken.stop_requested();
        });
        continue;
      }

      std::size_t entryCapacity = 0U;
      bool externallyCancelledWhileWaiting = false;
      {
        std::unique_lock lock(state->mutex);
        const auto room = [&]() {
          return state->batches.size() < state->maxBufferedBatches
            && state->bufferedEntryCount < state->maxBufferedEntries;
        };
        while (
          !room() && !state->stopRequested.load(std::memory_order_acquire)
          && !stopToken.stop_requested())
        {
          static_cast<void>(state->condition.wait_for(lock, kPausePollInterval));
          if (room())
          {
            break;
          }
          // Never call the external cancel callback with the stream mutex held. It may depend on
          // coordinator state.
          lock.unlock();
          externallyCancelledWhileWaiting = stopRequested();
          lock.lock();
          if (externallyCancelledWhileWaiting)
          {
            break;
          }
        }
        if (
          externallyCancelledWhileWaiting
          || state->stopRequested.load(std::memory_order_acquire)
          || stopToken.stop_requested())
        {
          entryCapacity = 0U;
        }
        else
        {
          entryCapacity = state->maxBufferedEntries - state->bufferedEntryCount;
        }
      }
      if (externallyCancelledWhileWaiting)
      {
        break;
      }
      // Do not call the cancel callback with the queue mutex held: it may take a batch.
      if (stopRequested())
      {
        break;
      }
      // A pause may have started while waiting for room. Check again right before the native call.
      if (pausedNow() || pauseGateActive())
      {
        continue;
      }
      if (entryCapacity == 0U)
      {
        continue;
      }

      // The coordinator closes pauseGate before it checks the activity. Taking the stream mutex
      // before setting NativeAdvance avoids a race: either the gate wins and no native call starts,
      // or pauseBoundaryQuiescent sees this advance and the pause waits for its next cursor
      // boundary.
      {
        const std::scoped_lock pauseLock(*state->pauseMutex);
        const std::scoped_lock lock(state->mutex);
        if (pauseGateActive())
        {
          continue;
        }
        state->producerActivity = State::ProducerActivity::NativeAdvance;
        if (state->activity != nullptr)
        {
          state->activity->store(
            static_cast<int>(State::ProducerActivity::NativeAdvance),
            std::memory_order_release);
        }
      }
      state->condition.notify_all();
      const auto nativeAdvanceActivityGuard = qScopeGuard([&]() noexcept {
        setActivity(State::ProducerActivity::Idle);
      });

      // Both native implementations publish from this callback. Windows can yield from
      // AuthorizedSession::advance, but the portable one cannot, so publishing here is what limits
      // its memory and lets it see a cancel.
      const std::size_t requestedBatchLimit = std::min(
        kEntriesPerQuantum, std::min(entryCapacity, state->maxBufferedEntries));
      const std::size_t batchBaseBytes = saturatingAdd(
        saturatingAdd(sizeof(Batch), kBatchAllocationOverhead), sizeof(NativeDirectoryEntry));
      const std::size_t byteEntryLimit = state->maxBufferedBytes > batchBaseBytes
                                           ? (state->maxBufferedBytes - batchBaseBytes)
                                               / sizeof(NativeDirectoryEntry)
                                           : 0U;
      const std::size_t batchEntryLimit = std::max<std::size_t>(
        1U, std::min(requestedBatchLimit, std::max<std::size_t>(1U, byteEntryLimit)));
      Batch pending;
      bool publicationStopped = false;
      bool resourceFailure = false;
      bool publishedDataBatchThisAdvance = false;
      bool entryDeliveredThisAdvance = false;
      QString resourceFailureDetail;

      const auto waitForRetainedBudget = [&](const std::size_t stagedBytes) {
        if (stagedBytes > state->maxBufferedBytes)
        {
          return false;
        }
        while (true)
        {
          {
            std::unique_lock lock(state->mutex);
            if (pauseGateActive())
            {
              lock.unlock();
              if (!waitForPauseRelease(true))
              {
                return false;
              }
              continue;
            }
            if (state->bufferedByteCount <= state->maxBufferedBytes - stagedBytes)
            {
              return true;
            }
            if (
              state->stopRequested.load(std::memory_order_acquire)
              || stopToken.stop_requested())
            {
              return false;
            }
            static_cast<void>(state->condition.wait_for(lock, kPausePollInterval));
          }
          if (stopRequested())
          {
            return false;
          }
        }
      };
      std::size_t pendingRetainedBytes = batchRetainedBytes(pending);
      if (pendingRetainedBytes > state->maxBufferedBytes)
      {
        resourceFailure = true;
        resourceFailureDetail = QStringLiteral(
          "Directory discovery stream could not reserve its bounded memory budget.");
      }
      const auto publishStagedBatch = [&](Batch& batch) {
        if (batch.entries.isEmpty())
        {
          return true;
        }
        batch.advance.status = NativeDirectoryWalker::AuthorizedAdvanceStatus::Yielded;
        batch.advance.quantumEntries = static_cast<std::size_t>(batch.entries.size());
        batch.advance.quantumDirectories = 0U;
        const PublishStatus status = publish(batch, false, true);
        if (status != PublishStatus::Published)
        {
          publicationStopped = true;
          return false;
        }
        publishedDataBatchThisAdvance = true;
        batch = Batch{};
        pendingRetainedBytes = batchRetainedBytes(batch);
        if (pendingRetainedBytes > state->maxBufferedBytes)
        {
          resourceFailure = true;
          resourceFailureDetail = QStringLiteral(
            "Directory discovery stream could not reserve its bounded memory budget.");
          return false;
        }
        return true;
      };
      const auto onEntry = [&](const NativeDirectoryEntry& entry) {
        // A pause is not a cancel. Waits for room or memory block here with this entry still
        // referenced, and the native cursor moves on only after Resume.
        if (publicationStopped || resourceFailure)
        {
          return;
        }
        if (stopRequested())
        {
          publicationStopped = true;
          return;
        }

        const std::size_t entryPathBytes = nativeEntryPathBytes(entry);
        const auto stagedWithEntry = [&]() {
          return saturatingAdd(pendingRetainedBytes, entryPathBytes);
        };
        const auto fitsQueuedAndStaged = [&](const std::size_t stagedBytes) {
          if (stagedBytes > state->maxBufferedBytes)
          {
            return false;
          }
          const std::shared_ptr<State> currentState = state;
          const std::scoped_lock lock(currentState->mutex);
          return currentState->bufferedByteCount
            <= currentState->maxBufferedBytes - stagedBytes;
        };

        const bool pendingCapacityReached =
          pending.entries.capacity() != 0
          && static_cast<std::size_t>(pending.entries.size())
               >= static_cast<std::size_t>(pending.entries.capacity());
        if (
          static_cast<std::size_t>(pending.entries.size()) >= batchEntryLimit
          || pendingCapacityReached
          || (!pending.entries.isEmpty() && !fitsQueuedAndStaged(stagedWithEntry())))
        {
          if (!pending.entries.isEmpty() && !publishStagedBatch(pending))
          {
            return;
          }
        }

        // Reserve only after seeing the first path. The allocation counts against the memory limit,
        // and one long path still has to fit. Larger entries later on flush the batch and get a new
        // reservation.
        if (pending.entries.isEmpty() && pending.entries.capacity() == 0)
        {
          const std::size_t entryWithPathBytes = saturatingAdd(
            sizeof(NativeDirectoryEntry), entryPathBytes);
          const std::size_t availableBytes = state->maxBufferedBytes > pendingRetainedBytes
                                                ? state->maxBufferedBytes - pendingRetainedBytes
                                                : 0U;
          const std::size_t capacityByBudget = entryWithPathBytes != 0U
                                                 ? availableBytes / entryWithPathBytes
                                                 : 0U;
          const std::size_t effectiveBatchCapacity = std::min(
            batchEntryLimit, capacityByBudget);
          if (effectiveBatchCapacity == 0U)
          {
            resourceFailure = true;
            resourceFailureDetail = QStringLiteral(
              "Directory discovery entry exceeds the bounded stream memory budget.");
            return;
          }

          const std::size_t plannedPendingBytes = saturatingAdd(
            pendingRetainedBytes,
            saturatingAdd(
              saturatingMultiply(effectiveBatchCapacity, sizeof(NativeDirectoryEntry)),
              entryPathBytes));
          if (plannedPendingBytes > state->maxBufferedBytes)
          {
            resourceFailure = true;
            resourceFailureDetail = QStringLiteral(
              "Directory discovery entry exceeds the bounded stream memory budget.");
            return;
          }
          if (!waitForRetainedBudget(plannedPendingBytes))
          {
            if (!stopRequested())
            {
              resourceFailure = true;
              resourceFailureDetail = QStringLiteral(
                "Directory discovery stream could not reserve its bounded memory budget.");
            }
            else
            {
              publicationStopped = true;
            }
            return;
          }
          pending.entries.reserve(static_cast<qsizetype>(effectiveBatchCapacity));
          pendingRetainedBytes = batchRetainedBytes(pending);
          if (pendingRetainedBytes > state->maxBufferedBytes)
          {
            resourceFailure = true;
            resourceFailureDetail = QStringLiteral(
              "Directory discovery stream could not reserve its bounded memory budget.");
            return;
          }
        }

        const std::size_t entryBatchBytes = stagedWithEntry();
        if (entryBatchBytes > state->maxBufferedBytes)
        {
          resourceFailure = true;
          resourceFailureDetail = QStringLiteral(
            "Directory discovery entry exceeds the bounded stream memory budget.");
          return;
        }
        if (!waitForRetainedBudget(entryBatchBytes))
        {
          if (!stopRequested())
          {
            resourceFailure = true;
            resourceFailureDetail = QStringLiteral(
              "Directory discovery stream could not reserve its bounded memory budget.");
          }
          else
          {
            publicationStopped = true;
          }
          return;
        }
        pending.entries.push_back(entry);
        pendingRetainedBytes = entryBatchBytes;
        entryDeliveredThisAdvance = true;
      };
      const auto streamCancellation = [&]() {
        return publicationStopped || resourceFailure || stopRequested();
      };
      const NativeDirectoryWalker::AuthorizedWalkQuantum quantum{
        std::min(kEntriesPerQuantum, entryCapacity), kDirectoriesPerQuantum};
      const auto nativeAdvanceStarted = std::chrono::steady_clock::now();
      // The outer loop already waits before a paused quantum. If a pause arrives during the call,
      // deliver the entry the cursor has read, then yield. Do not call pausedNow before that first
      // entry, or a pause callback could block before the entry is in a batch.
      const auto shouldYield = [&]() {
        const bool gateRequested = pauseGateActive();
        const bool callbackPause = pausedNow();
        const bool shouldYieldAtBoundary = gateRequested
          || (entryDeliveredThisAdvance && callbackPause);
        // Keep NativeAdvance set until AuthorizedSession::advance returns. The cursor or callback
        // may still change state after deciding to yield, and showing Idle here would let the
        // coordinator acknowledge a pause in the middle of the call.
        return shouldYieldAtBoundary;
      };
      NativeDirectoryWalker::AuthorizedAdvanceResult advance = session->advance(
        onEntry,
        streamCancellation,
        quantum,
        [](const NativeDirectoryEntry&) { return false; },
        shouldYield);
      const auto nativeAdvanceElapsed =
        std::chrono::steady_clock::now() - nativeAdvanceStarted;
      if (nativeAdvanceElapsed >= kNativeQuantumDiagnosticThreshold)
      {
        std::size_t bufferedEntryCount = 0U;
        {
          const std::scoped_lock lock(state->mutex);
          bufferedEntryCount = state->bufferedEntryCount;
        }
        // Time of the whole quantum, including onEntry publishing and waiting for queue space. This
        // is more than native I/O.
        const qint64 durationMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    nativeAdvanceElapsed)
                                    .count();
        qCInfo(dedup::diagnostics::scan).noquote()
          << QStringLiteral(
               "{\"event\":\"native_discovery_quantum\",\"duration_ms\":%1,"
               "\"duration_includes_backpressure\":true,\"entries\":%2,"
               "\"status\":\"%3\",\"buffered_entries\":%4}")
               .arg(durationMs)
               .arg(static_cast<qulonglong>(advance.quantumEntries))
               .arg(QString::fromLatin1(authorizedAdvanceStatusName(advance.status)))
               .arg(static_cast<qulonglong>(bufferedEntryCount));
      }

      if (resourceFailure)
      {
        advance.status = NativeDirectoryWalker::AuthorizedAdvanceStatus::Failed;
        advance.error.reset();
      }
      // Batches published from the callback already counted their own entries. Keep the final
      // status, error and statistics, but count only what is pending so a portable traversal is not
      // counted twice.
      advance.quantumEntries = static_cast<std::size_t>(pending.entries.size());
      advance.quantumDirectories = 0U;
      if (!pending.entries.isEmpty())
      {
        pending.advance = advance;
        pending.error = resourceFailureDetail;
        const PublishStatus status = publish(pending, advance.terminal(), true);
        if (status != PublishStatus::Published)
        {
          if (advance.status == NativeDirectoryWalker::AuthorizedAdvanceStatus::Failed)
          {
            terminalStatusOnAbort = advance.status;
          }
          break;
        }
      }
      else if (advance.terminal() || resourceFailure)
      {
        Batch terminal;
        terminal.advance = advance;
        terminal.error = resourceFailureDetail;
        const PublishStatus status = publish(terminal, true, true);
        if (status != PublishStatus::Published)
        {
          if (advance.status == NativeDirectoryWalker::AuthorizedAdvanceStatus::Failed)
          {
            terminalStatusOnAbort = advance.status;
          }
          break;
        }
      }
      else if (!publishedDataBatchThisAdvance)
      {
        // Publish a quantum that yielded with no entries. An empty queue would otherwise look like
        // there is no native work left.
        Batch yielded;
        yielded.advance = advance;
        const PublishStatus status = publish(yielded, false, true);
        if (status != PublishStatus::Published)
        {
          break;
        }
      }
      if (advance.terminal() || resourceFailure)
      {
        finalize();
        return;
      }
      if (afterNonTerminalAdvanceForTesting)
      {
        afterNonTerminalAdvanceForTesting();
      }
    }

    // Keep the batches already produced. If the queue is full, keep only a marker that tryTake()
    // returns once after the queue drains and the native handles are released. Destruction must not
    // wait for a consumer that is gone.
    if (!state->terminalBatchPublished)
    {
      Batch cancellation;
      cancellation.advance.status = terminalStatusOnAbort;
      if (terminalStatusOnAbort == NativeDirectoryWalker::AuthorizedAdvanceStatus::Failed)
      {
        cancellation.error = QStringLiteral("Authorized directory stream failed.");
      }
      publishTerminalOrDefer(std::move(cancellation));
    }
  }
  catch (const std::exception&)
  {
    Batch failure;
    failure.advance.status = NativeDirectoryWalker::AuthorizedAdvanceStatus::Failed;
    failure.error = QStringLiteral("Authorized directory stream failed.");
    publishTerminalOrDefer(std::move(failure));
  }
  catch (...)
  {
    Batch failure;
    failure.advance.status = NativeDirectoryWalker::AuthorizedAdvanceStatus::Failed;
    failure.error = QStringLiteral("Authorized directory stream failed.");
    publishTerminalOrDefer(std::move(failure));
  }

  finalize();
}

}  // namespace dedup
