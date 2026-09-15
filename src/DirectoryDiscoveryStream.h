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

// Streams one authorized native traversal from a single producer thread.  The
// session, its no-follow handles, and the associated handle lease are owned by
// that producer until the thread has stopped.  Consumers only observe copied
// entries in bounded batches; they never call into NativeDirectoryWalker.
class DirectoryDiscoveryStream final
{
public:
  using CancellationCallback = std::function<bool()>;
  using PauseCallback = std::function<bool()>;

  struct Batch final
  {
    QVector<NativeDirectoryEntry> entries;
    NativeDirectoryWalker::AuthorizedAdvanceResult advance;
    // Reserved for unexpected producer/resource failures. Native failures
    // retain their typed operation/status/code in advance.error.
    QString error;
    // Cloud failures are postponements, never terminal traversal rejections.
    std::optional<CloudFileStatus> cloudStatus;
  };

  DirectoryDiscoveryStream(
    NativeDirectoryWalker::AuthorizedSession&& session,
    CancellationCallback cancelled,
    PauseCallback paused = {},
    std::size_t maxBufferedEntries = 4096U,
    std::size_t maxBufferedBytes = std::size_t{8U} * 1024U * 1024U,
    // Narrow test seam: production callers leave this empty. It lets the
    // stream regression force a producer exception after a published quantum
    // without introducing a process-global fault injector.
    std::function<void()> afterNonTerminalAdvanceForTesting = {},
    // Operation-owned pause gate. The producer checks this under its queue
    // mutex before starting a native quantum or publishing a queued batch.
    // Keeping it separate from the callback lets the coordinator close the
    // boundary even while the stream owns the continuation on its thread.
    std::shared_ptr<std::atomic_bool> pauseGate = {},
    // Optional operation-owned activity telemetry. Zero means idle, one means
    // native traversal, and two means bounded queue publication.
    std::shared_ptr<std::atomic_int> activity = {},
    // Shared with the operation coordinator so the gate claim, native
    // activity claim, and final queue push have one lock ordering.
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

  // Removes one immutable producer batch.  An empty optional means that no
  // batch is currently available; it does not mean that the stream finished.
  [[nodiscard]] std::optional<Batch> tryTake();

  // Waits until a batch is available or the producer has finished.  Returns
  // true for either condition and false only when the timeout expires.
  [[nodiscard]] bool waitForData(std::chrono::milliseconds timeout);

  // Requests cooperative cancellation.  Already published batches remain
  // available. Exactly one cancellation terminal follows that prefix; when
  // the queue is full it is retained as scalar state until the prefix drains.
  // Destruction never waits for a consumer to drain a full queue.
  void requestStop() noexcept;

  // Number of entries successfully published into the bounded queue.  This
  // is monotonic and intentionally does not decrease when a batch is taken.
  [[nodiscard]] std::size_t publishedEntries() const noexcept;

  // Number of entries currently retained by queued batches.
  [[nodiscard]] std::size_t bufferedEntries() const noexcept;

  // True when at least one batch is queued, including a terminal batch with
  // zero entries.  This is intentionally distinct from bufferedEntries(): an
  // empty terminal batch is still progress that the coordinator must consume.
  [[nodiscard]] bool hasQueuedBatches() const noexcept;

  // Bytes retained by queued batches.  This includes the copied entry array,
  // path string capacities, and batch/vector bookkeeping; the producer's
  // staged batch is admitted against the same limit before publication.
  [[nodiscard]] std::size_t bufferedBytes() const noexcept;

  // True after the producer has stopped and destroyed its native session.
  [[nodiscard]] bool finished() const noexcept;

  // True once tryTake() has returned a terminal batch (published or deferred).
  // Lets the consumer distinguish an already-consumed terminal boundary from a
  // producer that finished without ever publishing one.
  [[nodiscard]] bool terminalConsumed() const noexcept;

  // Returns true at an idle cursor boundary or while the producer is parked
  // in a bounded publication wait with the operation gate closed. In the
  // latter case its current batch remains on the producer stack.
  [[nodiscard]] bool pauseBoundaryQuiescent() const noexcept;

  // Wakes a producer parked by the operation-owned pause gate after Resume.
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
