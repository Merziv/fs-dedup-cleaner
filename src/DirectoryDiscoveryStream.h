#pragma once

#include "NativeDirectoryWalker.h"
#include "CloudFileWorkerClient.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

#include <QString>
#include <QVector>

namespace dedup {

// Streams one authorized native traversal from a single producer thread. That thread owns the
// session, its no-follow handles and the handle lease until it stops. Consumers only get copied
// entries in limited batches and never call NativeDirectoryWalker.
class DirectoryDiscoveryStream final
{
public:
  using CancellationCallback = std::function<bool()>;
  using PauseCallback = std::function<bool()>;

  struct Batch final
  {
    QVector<NativeDirectoryEntry> entries;
    NativeDirectoryWalker::AuthorizedAdvanceResult advance;
    // Only for unexpected producer or resource failures. Native failures keep their operation,
    // status and code in advance.error.
    QString error;
    // Cloud failures are postponed and never reject the traversal for good.
    std::optional<CloudFileStatus> cloudStatus;
  };

  DirectoryDiscoveryStream(
    NativeDirectoryWalker::AuthorizedSession&& session,
    CancellationCallback cancelled,
    PauseCallback paused = {},
    std::size_t maxBufferedEntries = 4096U,
    std::size_t maxBufferedBytes = std::size_t{8U} * 1024U * 1024U,
    // For tests: lets one throw in the producer after a published quantum. Empty in production.
    std::function<void()> afterNonTerminalAdvanceForTesting = {},
    // Pause gate owned by the operation. The producer checks it under its queue mutex before
    // starting a native quantum or publishing a batch. It is separate from the callback, so the
    // coordinator can pause even while the stream's thread is running.
    std::shared_ptr<std::atomic_bool> pauseGate = {},
    // Optional activity value owned by the operation: 0 idle, 1 native traversal, 2 publishing to
    // the queue.
    std::shared_ptr<std::atomic_int> activity = {},
    // Shared with the coordinator so the gate, the native activity and the final queue push use one
    // lock order.
    std::shared_ptr<std::mutex> pauseMutex = {});

  DirectoryDiscoveryStream(
    const InspectedFile& scopeAnchor,
    CloudFileWorkerRequest request,
    CancellationCallback cancelled,
    PauseCallback paused = {},
    std::size_t maxBufferedEntries = 4096U,
    std::size_t maxBufferedBytes = std::size_t{8U} * 1024U * 1024U,
    std::shared_ptr<std::atomic_bool> pauseGate = {},
    std::shared_ptr<std::atomic_int> activity = {},
    std::shared_ptr<std::mutex> pauseMutex = {},
    CloudFileWorkerClient::Options cloudOptions = {});

  DirectoryDiscoveryStream(const DirectoryDiscoveryStream&) = delete;
  DirectoryDiscoveryStream& operator=(const DirectoryDiscoveryStream&) = delete;
  DirectoryDiscoveryStream(DirectoryDiscoveryStream&&) = delete;
  DirectoryDiscoveryStream& operator=(DirectoryDiscoveryStream&&) = delete;

  ~DirectoryDiscoveryStream();

  // Takes one batch. Empty means none is available right now. The stream may still be running.
  [[nodiscard]] std::optional<Batch> tryTake();

  // Waits for a batch or for the producer to finish. Returns true for either and false only on
  // timeout.
  [[nodiscard]] bool waitForData(std::chrono::milliseconds timeout);

  // Requests cancellation. Batches already published stay available, followed by one cancellation
  // terminal. When the queue is full that terminal is kept aside until the queue drains, so
  // destruction never waits for a consumer.
  void requestStop() noexcept;

  // Entries published to the queue so far. Does not go down when a batch is taken.
  [[nodiscard]] std::size_t publishedEntries() const noexcept;

  // Number of entries currently retained by queued batches.
  [[nodiscard]] std::size_t bufferedEntries() const noexcept;

  // True when a batch is queued, including a terminal one with no entries. bufferedEntries() is
  // zero for an empty terminal batch, which still has to be consumed.
  [[nodiscard]] bool hasQueuedBatches() const noexcept;

  // Bytes held by queued batches: the entry array, path string capacities and batch/vector
  // bookkeeping. The batch being built is checked against the same limit before it is published.
  [[nodiscard]] std::size_t bufferedBytes() const noexcept;

  // True after the producer has stopped and destroyed its native session.
  [[nodiscard]] bool finished() const noexcept;

  // True once tryTake() has returned a terminal batch (published or deferred). Tells a consumed
  // terminal from a producer that finished without publishing one.
  [[nodiscard]] bool terminalConsumed() const noexcept;

  // True at an idle cursor boundary, or while the producer waits to publish with the gate closed.
  // Its current batch then stays on the producer's stack.
  [[nodiscard]] bool pauseBoundaryQuiescent() const noexcept;

  // Wakes a producer that the pause gate stopped, after Resume.
  void wakeForResume() noexcept;

private:
  struct State;

  static void runProducer(
    const std::shared_ptr<State>& state,
    std::unique_ptr<NativeDirectoryWalker::AuthorizedSession> session,
    CancellationCallback cancelled,
    PauseCallback paused,
    std::stop_token stopToken,
    std::function<void()> afterNonTerminalAdvanceForTesting) noexcept;

  std::shared_ptr<State> m_state;
  std::jthread m_worker;
};

}  // namespace dedup
