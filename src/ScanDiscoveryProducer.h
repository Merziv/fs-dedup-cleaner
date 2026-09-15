#pragma once

// Operation-owned durable discovery producer, native handle-admission gate,
// discovery writer context, and resumable native directory continuation.

#include "CloudFileWorkerClient.h"
#include "DbWriteCoordinator.h"
#include "DirectoryDiscoveryStream.h"
#include "DurableScanState.h"
#include "FileIdentity.h"
#include "NativeDirectoryWalker.h"
#include "OperationHandleBudget.h"
#include "ScanWorker.h"
#include "ScopeAuthorization.h"
#include "WorkScheduler.h"

#include <QtCore/QByteArray>
#include <QtCore/QMutex>
#include <QtCore/QMutexLocker>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QVector>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>
#include <utility>
#include <variant>

namespace scan_internal {

class SuccessfulFilePrunePump;

using SteadyClock = std::chrono::steady_clock;

[[nodiscard]] qint64 nativeTimestampToMs(const dedup::NativeDirectoryTimestamp& timestamp);

[[nodiscard]] dedup::CloudFileWorkerRequest cloudRequestForPath(
  dedup::CloudFileOperation operation,
  const QString& path,
  const std::filesystem::path& relativePath,
  const dedup::PhysicalFileIdentity& identity,
  const std::optional<dedup::PhysicalFileIdentity>& parentIdentity,
  const QString& scope,
  const QStringList& exclusions,
  const QString& attemptToken);

struct DurableDiscoveryHandleAdmissionState final
{
  mutable QMutex mutex;
  qsizetype pendingProducerDemand = 0;
  qsizetype producerHeadroom = 0;
  qsizetype activeCandidateReservations = 0;
};

class DurableDiscoveryCandidateReservation final
{
public:
  explicit DurableDiscoveryCandidateReservation(
    std::shared_ptr<DurableDiscoveryHandleAdmissionState> state) noexcept
    : m_state(std::move(state))
  {}

  ~DurableDiscoveryCandidateReservation() noexcept
  {
    if (!m_state)
    {
      return;
    }
    QMutexLocker locker(&m_state->mutex);
    m_state->activeCandidateReservations =
      qMax<qsizetype>(0, m_state->activeCandidateReservations - 1);
  }

private:
  std::shared_ptr<DurableDiscoveryHandleAdmissionState> m_state;
};

class DurableDiscoveryHandleAdmissionGate final
{
public:
  using Budget = dedup::OperationHandleBudget;
  using State = DurableDiscoveryHandleAdmissionState;
  using CandidateToken = std::shared_ptr<DurableDiscoveryCandidateReservation>;

  enum class CandidateBlockReason : std::uint8_t
  {
    None,
    ProducerDemand,
    ProducerHeadroom,
    PhysicalBudget,
  };

  void announceProducerDemand(const qsizetype requested) noexcept;

  [[nodiscard]] Budget::AcquireResult tryAcquireProducer(
    const std::shared_ptr<Budget>& budget, const qsizetype requested) noexcept;

  [[nodiscard]] Budget::AcquireResult tryAcquireCandidate(
    const std::shared_ptr<Budget>& budget,
    const qsizetype requested,
    CandidateToken* const tokenOut,
    CandidateBlockReason* const blockReason = nullptr) noexcept;

  [[nodiscard]] bool producerDemandPending() const noexcept;

  bool clear() noexcept;

private:
  std::shared_ptr<State> m_state = std::make_shared<State>();
};

struct DurableDiscoveryEnumerationAppendResult final
{
  QString error;
  qint64 insertedCandidates = 0;
  qint64 insertedChildDirectories = 0;
  qint64 discoveredCandidatesAfterCommit = -1;
  quint64 appendSequence = 0;
  bool storageBlocked = false;
};

struct DurableDiscoveryProgressResult final
{
  dedup::DiscoveryProgress progress;
  QString error;
  quint64 committedAppendSequence = 0;
};

struct DurableDiscoveryEnumerationFinishResult final
{
  QString error;
  quint64 mutationSequence = 0;
  bool storageBlocked = false;
  // The failed walk was queued for an automatic retry: the directory is
  // pending again (not skipped, not completed) and no issue was recorded.
  bool traversalRetryScheduled = false;
};

struct DurableDiscoveryDirectoryLeaseResult final
{
  std::optional<dedup::DiscoveryDirectory> directory;
  QString error;
  bool capacityReached = false;
};

class DurableDiscoveryWriterContext final
{
public:
  DurableDiscoveryWriterContext(
    std::shared_ptr<DbWriteCoordinator> writer,
    const ScanRequest& request,
    const qint64 sessionId,
    const std::stop_token stopToken,
    const quint64 initialAppendSequence = 0,
    std::shared_ptr<std::atomic_bool> cloudRediscoveryRequested = {},
    std::shared_ptr<SuccessfulFilePrunePump> successfulFilePruner = {});

  [[nodiscard]] bool matches(
    const std::shared_ptr<DbWriteCoordinator>& writer,
    const ScanRequest& request,
    const qint64 sessionId,
    const std::stop_token stopToken) const noexcept;

  [[nodiscard]] std::future<DurableDiscoveryDirectoryLeaseResult> lease(
    const bool allowPrefetch,
    const qint64 maximumSpooledDiscoveryFiles = dedup::kMaximumSpooledDiscoveryFiles) const;

  [[nodiscard]] std::future<DurableDiscoveryEnumerationAppendResult> append(
    dedup::DiscoveryDirectory directory,
    QVector<dedup::DiscoveryChildDirectory> children,
    QVector<dedup::DiscoveryFileCandidate> files,
    const QByteArray& cloudAttemptToken = {}) const;

  [[nodiscard]] std::future<DurableDiscoveryProgressResult> progress(
    const QStringList& enabledExclusions) const;

  [[nodiscard]] std::future<DurableDiscoveryEnumerationFinishResult> finish(
    dedup::DiscoveryDirectory directory,
    const bool containsInvalidEntries,
    const bool traversalIncomplete,
    const QByteArray& cloudAttemptToken = {},
    const QString& cloudDeferredReason = {},
    const bool cloudIdentityInvalidated = false) const;

  [[nodiscard]] std::future<QString> beginCloudDirectory(
    const dedup::DiscoveryDirectory& directory, const QByteArray& token) const;

  [[nodiscard]] std::future<QString> reject(
    dedup::DiscoveryDirectory directory,
    QString reason,
    std::optional<dedup::DirectoryIssueFailureDetails> details,
    quint64* mutationSequenceOut = nullptr) const;

  [[nodiscard]] std::future<QString> retireIntrinsic(
    dedup::DiscoveryDirectory directory, quint64* mutationSequenceOut = nullptr) const;

  // A directory deleted or moved away since its parent was listed.  The caller
  // has proven the miss is authoritative (component not found beneath a live
  // scope anchor); retiring it is an ordinary filesystem change, not an issue.
  [[nodiscard]] std::future<QString> retireVanished(
    dedup::DiscoveryDirectory directory,
    dedup::DirectoryIssueFailureDetails details,
    quint64* mutationSequenceOut = nullptr) const;

  // The leased path now names a different directory.  Requeue it under the
  // observed identity (dropping the old path's issues and cached files); the
  // replacement is then traversed with the ordinary no-follow proofs.
  [[nodiscard]] std::future<QString> requeueReplaced(
    dedup::DiscoveryDirectory directory,
    QByteArray observedFileId,
    quint64* mutationSequenceOut = nullptr) const;

  [[nodiscard]] std::future<bool> returnOutstandingLeases() const;

private:
  struct Inputs final
  {
    qint64 sessionId;
    quint64 authorizationEpoch;
    QString databasePath;
    QString operationId;
    std::stop_token stopToken;
    std::function<void()> beforeLease;
    std::function<void(qint64, qsizetype, qsizetype)> beforeAppend;
    std::function<void()> beforeFinish;
    std::function<QString()> storageFailure;
    std::shared_ptr<std::atomic_bool> cloudRediscoveryRequested;
    std::shared_ptr<SuccessfulFilePrunePump> successfulFilePruner;
  };

  const std::shared_ptr<DbWriteCoordinator> m_writer;
  // Queued commands retain inputs only, not the coordinator object. This
  // avoids a writer -> command -> writer ownership cycle during shutdown.
  const std::shared_ptr<const Inputs> m_inputs;
  mutable std::mutex m_submissionMutex;
  mutable quint64 m_submittedAppendSequence = 0;
  const std::shared_ptr<std::atomic<quint64>> m_committedAppendSequence;
};

struct DurableDirectoryCompletionContext final
{
  int scopeIndex = -1;
  bool traversalIncomplete = false;
  // Set once the completion commits: the failed walk will be retried, so the
  // directory is still pending rather than skipped or completed.
  bool traversalRetryScheduled = false;
  qint64 committedChildDirectoryCount = 0;
  qint64 committedFileCandidateCount = 0;
  bool detached = false;
};

struct DurableDirectoryDispositionContext final
{
  dedup::DiscoveryDirectory directory;
  int scopeIndex = -1;
  bool intrinsic = false;
  bool vanished = false;
  bool replaced = false;
  quint64 mutationSequence = 0;
};

struct DurableDiscoveryContinuation final
{
  QByteArray cloudAttemptToken;
  QString cloudDeferredReason;
  bool cloudIdentityInvalidated = false;
  std::shared_ptr<const DurableDiscoveryWriterContext> writerContext;
  std::optional<dedup::DiscoveryDirectory> leasedDirectory;
  // The authorized directory inspection retains the root and every ancestor
  // handle while the native walker is suspended. Keep the matching budget
  // lease with those handles across a bounded yield; otherwise the next
  // validation admission can spend the same reservation a second time.
  dedup::OperationHandleBudget::Lease openedDirectoryHandleBudget;
  std::optional<dedup::InspectedFile> openedDirectory;
  dedup::WorkScheduler::DescriptorLease nativeStreamMemory;
  bool nativeStreamAdmissionPending = false;
  // The operation-owned producer may advance this native continuation on its
  // feeder actor while the coordinator drains validation/Head work.  While
  // this is set the coordinator must not inspect or mutate the continuation;
  // ownership returns only when the corresponding typed result is reaped.
  std::atomic_bool nativeAdvancePending = false;
  // Native enumeration has one independent owner. Only immutable bounded
  // entry batches cross back to this coordinator; SQLite writes, leases and
  // scan counters remain coordinator-owned.
  std::unique_ptr<dedup::DirectoryDiscoveryStream> walker;
  int scopeIndex = -1;
  bool isRootDirectory = false;
  std::filesystem::path relativeDirectory;
  std::filesystem::path lexicalDirectory;
  QVector<dedup::DiscoveryChildDirectory> childDirectories;
  QVector<dedup::DiscoveryFileCandidate> fileCandidates;
  // The envelope age must survive a bounded pump yield.  The vectors above
  // live in this operation-scope continuation, so a timer local to one pump
  // would restart while the same partial publication remained buffered.
  std::optional<SteadyClock::time_point> discoveryEnvelopeStartedAt;
  bool enumerationContainsInvalidEntries = false;
  bool enumerationTraversalIncomplete = false;
  qint64 committedChildDirectoryCount = 0;
  qint64 committedFileCandidateCount = 0;
  // Monotonic in-memory proof that the retained native producer advanced even
  // when it has not yet crossed a durable directory/candidate boundary.  The
  // operation wrapper uses this to distinguish a large, still-enumerating
  // directory from a genuinely stuck repeated durable cursor.
  quint64 progressRevision = 0;
  // Keep one publication in the writer and one bounded successor queued.  A
  // deque is used instead of a single future so native enumeration can keep
  // filling the successor envelope while the first SQLite transaction is
  // committing, without allowing an unbounded writer backlog.
  std::deque<std::future<DurableDiscoveryEnumerationAppendResult>>
    pendingEnumerationWrites;
  // Directory completion includes the bounded completion-queue drain and can
  // be much slower than publishing the already-enumerated candidates.  Keep
  // it behind the candidate lease boundary so validation can start while the
  // single writer settles the directory.  The future is always ordered after
  // the append futures and is reaped before another directory is leased.
  std::future<DurableDiscoveryEnumerationFinishResult> pendingDirectoryCompletion;
  std::optional<DurableDirectoryCompletionContext> pendingDirectoryCompletionContext;
  // At most one next directory is leased ahead of the completion transaction.
  // The speculative successor lease is submitted before the old directory's
  // finish, so it runs first in writer FIFO and cannot see that directory's
  // children; pendingDirectoryLeasePrecedesCompletion records that case.
  std::optional<dedup::DiscoveryDirectory> prefetchedDirectory;
  // Leasing is writer work too. Retain exactly one immutable request across
  // feeder quanta/rolling slots instead of synchronously draining validation
  // queues while SQLite admits the next directory. The session id remains
  // available before the future returns so terminal recovery owns this lease
  // even if cancellation arrives before its directory record is delivered.
  std::future<DurableDiscoveryDirectoryLeaseResult> pendingDirectoryLease;
  qint64 pendingDirectoryLeaseSessionId = 0;
  bool pendingDirectoryLeasePrefetch = false;
  bool spoolBackpressureActive = false;
  // True when pendingDirectoryLease entered the writer FIFO before the current
  // directory's finish transaction. That lease ran while the finishing
  // directory was still state=1, so its children were not yet leasable: an
  // empty answer is not proof of a drained frontier.
  bool pendingDirectoryLeasePrecedesCompletion = false;
  std::future<QString> pendingDirectoryDisposition;
  std::optional<DurableDirectoryDispositionContext>
    pendingDirectoryDispositionContext;
  bool directoryEnumerationCompleted = false;
  // The first completed, candidate-bearing directory boundary yields once
  // before its finalization write is submitted.  That lets the ordinary file
  // lease transaction enter the single-writer FIFO first, so validation can
  // start while directory completion drains behind it.  A later discovery
  // quantum submits/reaps the completion future before another directory is
  // leased.

  [[nodiscard]] bool active() const noexcept;

  [[nodiscard]] bool hasPendingWork() const noexcept;

  [[nodiscard]] bool nativeWorkInFlight() const noexcept;

  void noteProgress(const qint64 amount = 1) noexcept;

  void clearCurrentDirectory();

  // A completed native walk can remain in the operation continuation while
  // its durable completion transaction is waiting in the single-writer FIFO.
  // The database completion owns only the copied lease record, so retaining
  // the no-follow walker and opened parent chain during candidate replay
  // needlessly consumes the operation's native-handle budget.  Release those
  // handles only after the walker has reached its terminal boundary; keep the
  // durable lease, completion future, and metadata until the writer settles
  // them normally.
  [[nodiscard]] bool releaseDormantNativeHandles() noexcept;

  void clear();
};

class DurableDiscoveryProducer final
{
public:
  struct Inputs final
  {
    qint64 sessionId = 0;
    quint64 authorizationEpoch = 0;
    QString operationId;
    QString databasePath;
    QStringList scopes;
    QStringList excludedScopes;
    QStringList locatorOnlyExcludedScopes;
    std::shared_ptr<const dedup::ScopeAuthorizationSnapshot> authorizationSnapshot;
    std::shared_ptr<const dedup::ScanVolumePlan> scanVolumePlan;
    std::shared_ptr<std::atomic_bool> cancellationToken;
    std::stop_token stopToken;
    qint64 maximumSpooledDiscoveryFiles = dedup::kMaximumSpooledDiscoveryFiles;
    qint64 resumeSpooledDiscoveryFiles = dedup::kResumeSpooledDiscoveryFiles;
  };

  // Immutable native-side inputs.  The producer copies these once at
  // operation admission; no ScanResult, rolling-slot callback, or mutable
  // coordinator lambda is retained by the native stream.  This is the first
  // extraction boundary for the independently wakeable producer: native
  // admission/stream/filtering can now be advanced by a producer-owned
  // command without borrowing a slot's stack state.
  struct NativeInputs final
  {
    std::shared_ptr<ScanControl> scanControl;
    std::shared_ptr<std::atomic_bool> cancellationToken;
    std::shared_ptr<const dedup::ScopeAuthorizationSnapshot> authorizationSnapshot;
    QStringList scanScopes;
    QStringList normalizedExcludedScopePrefixes;
    dedup::MediaMode mediaMode = dedup::MediaMode::Both;
    std::function<bool(const QString&)> invalidateEntry;
    std::function<void(qsizetype)> observeBufferedEntries;
    std::function<void(qint64, qint64, quint64)> observeNativeAdvance;
  };

  // Mutable native stream state is transferred as a move-only value between
  // the coordinator and the producer actor.  Keeping the walker, its
  // descriptor lease, and the filtered envelope in one handoff object is
  // important: a coordinator-side retirement/telemetry path must not observe
  // half of an advance while the actor is still mutating the other half.
  struct NativeAdvanceState final
  {
    bool cloudBacked = false;
    QString cloudDeferredReason;
    bool cloudIdentityInvalidated = false;
    std::unique_ptr<dedup::DirectoryDiscoveryStream> walker;
    dedup::WorkScheduler::DescriptorLease nativeStreamMemory;
    std::optional<dedup::InspectedFile> openedDirectory;
    dedup::OperationHandleBudget::Lease openedDirectoryHandleBudget;
    std::filesystem::path relativeDirectory;
    std::filesystem::path lexicalDirectory;
    QVector<dedup::DiscoveryChildDirectory> childDirectories;
    QVector<dedup::DiscoveryFileCandidate> fileCandidates;
    std::optional<SteadyClock::time_point> discoveryEnvelopeStartedAt;
    bool enumerationContainsInvalidEntries = false;
    bool enumerationTraversalIncomplete = false;
    bool directoryEnumerationCompleted = false;
    quint64 progressRevision = 0;

    void noteProgress(const qint64 amount = 1) noexcept
    {
      if (amount <= 0)
      {
        return;
      }
      const quint64 increment = static_cast<quint64>(amount);
      progressRevision = increment > std::numeric_limits<quint64>::max() - progressRevision
                           ? std::numeric_limits<quint64>::max()
                           : progressRevision + increment;
    }

    ~NativeAdvanceState() noexcept
    {
      // The walker owns the live traversal session.  Tear it down before
      // releasing the ancestor/descriptor reservations that justify that
      // session; reverse member destruction would release those budgets first.
      walker.reset();
      openedDirectory.reset();
      openedDirectoryHandleBudget.release();
      nativeStreamMemory.release();
    }
  };

  enum class NativeAdvanceStatus
  {
    NotPending,
    Waiting,
    NoBatch,
    Batch,
    FinishedWithoutBatch,
    Cancelled,
    Failed,
  };

  struct NativeAdvanceResult final
  {
    NativeAdvanceStatus status = NativeAdvanceStatus::NoBatch;
    qint64 sessionId = 0;
    quint64 authorizationEpoch = 0;
    std::unique_ptr<NativeAdvanceState> state;
    std::optional<dedup::NativeDirectoryWalker::AuthorizedAdvanceResult> advance;
    QString error;
  };

  // Native/filter advancement is handed to the same operation-owned producer
  // boundary as admission.  The command carries no ScanResult, slot callback,
  // or mutable coordinator state; the actor temporarily owns the continuation
  // until this result is consumed.
  struct NativeAdvanceCommand final
  {
    std::unique_ptr<NativeAdvanceState> state;
    std::promise<NativeAdvanceResult> completion;
  };

  struct NativeAdvancePoll final
  {
    NativeAdvanceStatus status = NativeAdvanceStatus::NotPending;
    NativeAdvanceResult result;
  };

  struct NativeAdmissionInputs final
  {
    std::shared_ptr<ScanControl> scanControl;
    std::shared_ptr<std::atomic_bool> cancellationToken;
    std::shared_ptr<const dedup::ScopeAuthorizationSnapshot> authorizationSnapshot;
    std::shared_ptr<dedup::WorkScheduler> workScheduler;
    std::shared_ptr<dedup::OperationHandleBudget> operationHandleBudget;
    std::shared_ptr<DurableDiscoveryHandleAdmissionGate> discoveryHandleGate;
    std::size_t schedulerDescriptorLimit = 0;
    std::uint64_t traversalMemoryBytes = 0;
    std::uint64_t globalQueuedMemoryBytes = 0;
    std::uint64_t perVolumeOutstandingBytes = 0;
    std::stop_token stopToken;
    std::function<void(qsizetype, qint64, quint64)> observeAdmission;
    std::function<void(bool)> observeInspection;
  };

  enum class NativeAdmissionStatus
  {
    NotPending,
    Waiting,
    Acquired,
    RequestTooLarge,
    Cancelled,
    Rejected,
    Failed,
  };

  struct NativeAdmissionResult final
  {
    NativeAdmissionStatus status = NativeAdmissionStatus::NotPending;
    std::optional<dedup::DiscoveryDirectory> directory;
    int scopeIndex = -1;
    std::filesystem::path relativeDirectory;
    bool isRootDirectory = false;
    std::optional<dedup::InspectedFile> openedDirectory;
    dedup::OperationHandleBudget::Lease openedDirectoryHandleBudget;
    dedup::OperationHandleBudget::Lease walkerBudget;
    dedup::WorkScheduler::DescriptorLease nativeStreamMemory;
    qsizetype openedHandleCount = 0;
    qsizetype requestedHandleCount = 0;
    std::size_t streamMaxBufferedEntries = 1;
    std::size_t streamMaxBufferedBytes = 1;
    std::optional<dedup::DirectoryIssueFailureDetails> issueDetails;
    // The directory is absent beneath a live scope anchor (deleted or moved
    // away since its parent was listed); retire it instead of rejecting it.
    bool vanished = false;
    // A different directory now has this path; requeue the lease under the
    // observed identity instead of rejecting it.
    bool replaced = false;
    QByteArray replacementFileId;
    QString error;
  };

  struct NativeAdmissionRequest final
  {
    dedup::DiscoveryDirectory directory;
    int scopeIndex = -1;
    std::filesystem::path relativeDirectory;
    bool isRootDirectory = false;
  };

  // Everything needed by the durable service loop is copied at operation
  // admission.  In particular, these hooks are never captured from the
  // rolling-slot stack by a producer command.  The values are deliberately
  // operation-owned (shared controls/snapshots and immutable test seams), so
  // the service actor can outlive the slot which requested a quantum.
  struct ServiceInputs final
  {
    std::shared_ptr<ScanControl> scanControl;
    std::shared_ptr<std::atomic_bool> cancellationToken;
    std::shared_ptr<const dedup::ScopeAuthorizationSnapshot> authorizationSnapshot;
    std::shared_ptr<dedup::WorkScheduler> workScheduler;
    std::shared_ptr<dedup::OperationHandleBudget> operationHandleBudget;
    std::shared_ptr<DurableDiscoveryHandleAdmissionGate> discoveryHandleGate;
    std::size_t schedulerDescriptorLimit = 0;
    std::uint64_t traversalMemoryBytes = 0;
    std::uint64_t globalQueuedMemoryBytes = 0;
    std::uint64_t perVolumeOutstandingBytes = 0;
    QStringList scanScopes;
    QStringList normalizedExcludedScopePrefixes;
    dedup::MediaMode mediaMode = dedup::MediaMode::Both;
    std::function<bool(qsizetype)> rejectScopeTraversal;
    std::function<std::optional<int>(const QString&, int)> directoryWalkErrorOverride;
    std::function<void()> afterDirectoryLease;
    std::function<void(int, const QString&)> observeDirectoryLease;
    std::function<void()> beforeDirectoryEnumerationCommit;
    std::function<void(qsizetype)> observeEnumerationWriteQueueDepth;
    std::function<void(qint64, qint64)> observeEnumerationAppend;
    std::function<void(bool)> observePump;
    std::function<void(qsizetype, qint64)> observeEnvelope;
    std::function<void()> observeServiceWait;
    bool settleDetachedCompletionBeforePoll = false;
    std::function<void(qint64)> observeFrontierDrained;
    qint64 maximumEnvelopeAgeMs = 100;
  };

  struct NativeAdmissionPoll final
  {
    NativeAdmissionStatus status = NativeAdmissionStatus::NotPending;
    NativeAdmissionResult result;
  };

  struct NativeAdmissionCommand final
  {
    NativeAdmissionRequest request;
    std::promise<NativeAdmissionResult> completion;
  };

  struct AdvanceRequest final
  {
    int directoryBudget = 0;
    bool settleCurrentDirectoryOnly = false;
    qint64 maximumServiceMs = 0;
  };

  enum class ServiceStatus
  {
    Idle,
    Progressed,
    WaitingForWriter,
    WaitingForNative,
    WaitingForAdmission,
    NeedValidationLease,
    FrontierDrained,
    StorageBlocked,
    Cancelled,
    Failed,
  };

  struct ServiceResult final
  {
    ServiceStatus status = ServiceStatus::Idle;
    qint64 sessionId = 0;
    quint64 authorizationEpoch = 0;
    quint64 sequence = 0;
    bool currentDirectoryActive = false;
    bool completionPending = false;
    bool nativeWait = false;
    bool frontierDrained = false;
    bool cancelled = false;
    QString error;
  };

  // A stable, immutable view used by the coordinator's watchdog/retirement
  // paths.  It is updated by the service actor at command boundaries; callers
  // never inspect the mutable continuation or native walker directly.
  struct ProducerSnapshot final
  {
    qint64 sessionId = 0;
    quint64 authorizationEpoch = 0;
    bool hasPendingWork = false;
    bool currentDirectoryActive = false;
    bool nativeAdmissionPending = false;
    bool nativeAdvancePending = false;
    bool pendingDirectoryLease = false;
    bool pendingDirectoryCompletion = false;
    bool detachedCompletion = false;
    bool serviceRunning = false;
    bool directoryEnumerationCompleted = false;
    bool prefetchedDirectory = false;
    qsizetype bufferedEntries = 0;
    qsizetype pendingAppendCount = 0;
    qint64 committedChildDirectoryCount = 0;
    qint64 committedFileCandidateCount = 0;
    quint64 producerRevision = 0;
    qint64 pendingDirectoryLeaseSessionId = 0;
  };

  struct ServiceCommand final
  {
    AdvanceRequest request;
    std::promise<ServiceResult> completion;
  };

  enum class PollStatus
  {
    NotPending,
    Waiting,
    Ready,
    Completed,
    Cancelled,
    Failed,
    StorageBlocked,
  };

  struct ServicePoll final
  {
    PollStatus status = PollStatus::NotPending;
    ServiceResult result;
  };

  struct AdvanceStarted final
  {
    quint64 sequence = 0;
    AdvanceRequest request;
  };

  struct DirectoryLeased final
  {
    qint64 sessionId = 0;
    quint64 authorizationEpoch = 0;
    bool prefetch = false;
    bool capacityReached = false;
    std::optional<dedup::DiscoveryDirectory> directory;
  };

  struct EnumerationAppended final
  {
    qint64 sessionId = 0;
    quint64 authorizationEpoch = 0;
    int scopeIndex = -1;
    qint64 insertedChildDirectories = 0;
    qint64 insertedCandidates = 0;
    qint64 discoveredCandidatesAfterCommit = -1;
    quint64 appendSequence = 0;
    quint64 producerRevision = 0;
  };

  struct DirectoryDisposition final
  {
    qint64 sessionId = 0;
    quint64 authorizationEpoch = 0;
    int scopeIndex = -1;
    qint64 sessionDirectoryId = 0;
    bool intrinsic = false;
    bool vanished = false;
    // Requeued under a new identity: the directory is still pending.
    bool replaced = false;
    quint64 mutationSequence = 0;
  };

  struct StorageBlocked final
  {
    qint64 sessionId = 0;
    quint64 authorizationEpoch = 0;
    QString message;
  };

  struct DirectoryFinished final
  {
    qint64 sessionId = 0;
    quint64 authorizationEpoch = 0;
    int scopeIndex = -1;
    qint64 committedChildDirectories = 0;
    qint64 committedCandidates = 0;
    bool traversalIncomplete = false;
    bool traversalRetryScheduled = false;
    quint64 mutationSequence = 0;
  };

  struct Progress final
  {
    qint64 sessionId = 0;
    quint64 authorizationEpoch = 0;
    quint64 producerRevision = 0;
    QString directoryPath;
    qint64 nativeEntries = 0;
    qint64 entriesProcessed = 0;
    qint64 skippedInvalidEntries = 0;
    qint64 filesDiscovered = 0;
    bool containsInvalidEntries = false;
    bool traversalIncomplete = false;
  };

  struct Error final
  {
    qint64 sessionId = 0;
    quint64 authorizationEpoch = 0;
    QString message;
    bool recoverLeases = false;
  };

  struct Cancelled final
  {
    qint64 sessionId = 0;
    quint64 authorizationEpoch = 0;
  };

  struct DirectoryLeasePoll final
  {
    PollStatus status = PollStatus::NotPending;
    std::optional<dedup::DiscoveryDirectory> directory;
    QString error;
    bool capacityReached = false;
    bool precededCompletion = false;
  };

  struct EnumerationAppendPoll final
  {
    PollStatus status = PollStatus::NotPending;
    DurableDiscoveryEnumerationAppendResult result;
    QString error;
  };

  struct DirectoryCompletionPoll final
  {
    PollStatus status = PollStatus::NotPending;
    DurableDiscoveryEnumerationFinishResult result;
    std::optional<DurableDirectoryCompletionContext> context;
    QString error;
  };

  struct CommandResult final
  {
    PollStatus status = PollStatus::Ready;
    QString error;
    bool submittedFileCandidates = false;
  };

  using EventPayload = std::variant<
    AdvanceStarted,
    DirectoryLeased,
    EnumerationAppended,
    DirectoryDisposition,
    DirectoryFinished,
    Progress,
    StorageBlocked,
    Error,
    Cancelled>;

  struct Event final
  {
    qint64 sessionId = 0;
    quint64 authorizationEpoch = 0;
    quint64 sequence = 0;
    EventPayload payload;
  };

  struct AdvanceGuard final
  {
    DurableDiscoveryProducer* producer = nullptr;
    quint64 sequence = 0;
    bool mailboxFailure = false;

    AdvanceGuard() = default;
    AdvanceGuard(
      DurableDiscoveryProducer* producerValue,
      const quint64 sequenceValue,
      const bool mailboxFailureValue = false) noexcept
      : producer(producerValue), sequence(sequenceValue), mailboxFailure(mailboxFailureValue)
    {}
    AdvanceGuard(const AdvanceGuard&) = delete;
    AdvanceGuard& operator=(const AdvanceGuard&) = delete;
    AdvanceGuard(AdvanceGuard&& other) noexcept
      : producer(std::exchange(other.producer, nullptr)),
        sequence(other.sequence),
        mailboxFailure(other.mailboxFailure)
    {}
    AdvanceGuard& operator=(AdvanceGuard&& other) noexcept
    {
      if (this != &other)
      {
        release();
        producer = std::exchange(other.producer, nullptr);
        sequence = other.sequence;
        mailboxFailure = other.mailboxFailure;
      }
      return *this;
    }
    ~AdvanceGuard() { release(); }

    [[nodiscard]] bool failedToStart() const noexcept
    {
      return mailboxFailure;
    }

    void release() noexcept
    {
      if (producer != nullptr)
      {
        producer->endAdvance(sequence);
        producer = nullptr;
      }
    }
  };

  explicit DurableDiscoveryProducer(Inputs inputs);

  ~DurableDiscoveryProducer();

  DurableDiscoveryProducer(const DurableDiscoveryProducer&) = delete;
  DurableDiscoveryProducer& operator=(const DurableDiscoveryProducer&) = delete;

  [[nodiscard]] const Inputs& inputs() const noexcept;

  // Bind the immutable native side of the producer once per operation.  The
  // continuation and writer endpoint may survive rolling-slot promotion, but
  // neither is allowed to retain a slot-local callback or ScanResult.  The
  // copied controls below are operation-owned and remain valid until the
  // producer is retired.
  [[nodiscard]] bool configureNativeInputs(NativeInputs inputs) noexcept;

  // Bind the resource owners used by native admission separately from the
  // filtering inputs above.  The actor only receives shared immutable
  // operation state; it never receives a ScanResult or a slot-local drain
  // callback.  Rebinding is intentionally idempotent for rolling slots.
  [[nodiscard]] bool configureNativeAdmissionInputs(
    NativeAdmissionInputs inputs) noexcept;

  // Bind the complete durable service context once.  Unlike the old pump
  // lambda, the service loop receives no ScanResult, completion callback, or
  // reference to a rolling slot.  The copied hooks below are operation-owned
  // seams and may therefore be invoked by the producer actor after the slot
  // which requested a service quantum has returned.
  [[nodiscard]] bool configureServiceInputs(ServiceInputs inputs) noexcept;

  // A Prepared wrapper can leave its local pause lambda through a handoff
  // path rather than the common waitIfPaused() resume path.  The operation's
  // shared ScanControl is the authority for that case; reconcile the local
  // admission-owner bookkeeping before accepting another pause owner.
  void syncNativeAdmissionPauseLocked() noexcept;

  // Submit a nonblocking producer-owned admission command.  The queue is
  // deliberately limited to one active command and one queued successor;
  // a third request must be retried by the coordinator after it consumes an
  // event, never accumulated in an unbounded native backlog.
  enum class NativeAdmissionEnqueueStatus
  {
    Accepted,
    Backpressure,
    Stopped,
    Failed,
  };

  [[nodiscard]] NativeAdmissionEnqueueStatus enqueueNativeAdmission(
    NativeAdmissionRequest request) noexcept;

  [[nodiscard]] NativeAdmissionPoll pollNativeAdmission(
    const bool waitForReady = false, const qint64 boundedWaitMs = 0) noexcept;

  // Submit exactly one bounded native/filter quantum to the operation-owned
  // producer.  The coordinator must set continuation.nativeAdvancePending
  // only after this returns true; from that point until pollNativeAdvance()
  // settles, no coordinator path may inspect or mutate the continuation.
  [[nodiscard]] std::unique_ptr<NativeAdvanceState> takeNativeAdvanceState();

  void restoreNativeAdvanceState(std::unique_ptr<NativeAdvanceState> state) noexcept;

  [[nodiscard]] bool enqueueNativeAdvance() noexcept;

  [[nodiscard]] NativeAdvancePoll pollNativeAdvance(
    const bool waitForReady = false, const qint64 boundedWaitMs = 0) noexcept;

  void stopAndJoinNativeAdvanceActor() noexcept;

  void nativeAdvanceActorLoop(const std::stop_token stopToken) noexcept;

  // Stop and join only at operation retirement/cancellation.  A normal
  // bounded slot leaves this actor alive in OperationResources so a later
  // slot can continue the same producer without recreating native state.
  void stopAndJoinNativeAdmissionActor() noexcept;

  [[nodiscard]] bool nativeAdmissionPending() const noexcept;

  [[nodiscard]] bool nativeAdvancePending() const noexcept;

  [[nodiscard]] bool nativeAdmissionHandlePressure() const noexcept;

  // Called by the coordinator after a validator/hash/proof completion or
  // mailbox drain.  The actor also uses a short bounded wait as a safety net
  // for native providers that release capacity without a scheduler callback.
  void notifyNativeAdmissionWake() noexcept;

  // Close native admission at a cooperative pause boundary.  This is a gate,
  // not cancellation: the actor retains its immutable directory ticket and
  // unresolved future, then resumes the same request when the scan resumes.
  // Return a generation token so an old Prepared/outer handoff cannot release
  // a newer pause owner after the shared pause state has been reconciled.
  [[nodiscard]] quint64 acquireNativeAdmissionPause() noexcept;

  void releaseNativeAdmissionPause(const quint64 token) noexcept;

  [[nodiscard]] NativeAdmissionResult admitNativeDirectory(
    NativeAdmissionRequest request) noexcept;

  void admissionActorLoop(const std::stop_token stopToken) noexcept;

  [[nodiscard]] bool attachCloudStream(
    dedup::DiscoveryDirectory directory, const int scopeIndex,
    const std::filesystem::path& relativeDirectory, const bool isRootDirectory,
    const std::filesystem::path& lexicalDirectory,
    dedup::OperationHandleBudget::Lease rootHandleBudget,
    dedup::WorkScheduler::DescriptorLease streamMemory,
    const std::size_t maxBufferedEntries, const std::size_t maxBufferedBytes,
    QString* error);

  // Transfer an admitted authorized session into the producer-owned stream.
  // Descriptor/handle admission and the no-follow identity proof are already
  // complete on the operation-owned admission actor; this boundary only
  // installs the resulting authorized session and its leases into the
  // producer continuation.
  [[nodiscard]] bool attachNativeStream(
    dedup::DiscoveryDirectory leasedDirectory,
    const int scopeIndex,
    std::filesystem::path relativeDirectory,
    const bool isRootDirectory,
    std::filesystem::path lexicalDirectory,
    std::optional<dedup::InspectedFile> openedDirectory,
    dedup::OperationHandleBudget::Lease openedDirectoryHandleBudget,
    dedup::WorkScheduler::DescriptorLease nativeStreamMemory,
    dedup::NativeDirectoryWalker::AuthorizedSession&& session,
    const std::size_t maxBufferedEntries,
    const std::size_t maxBufferedBytes,
    QString* error) noexcept;

  // Consume one immutable stream batch and stage its filtered, path-free
  // durable envelope in the producer continuation.  The coordinator receives
  // only the typed Progress event; it no longer owns native entry filtering or
  // stream advancement.  This method is intentionally bounded to one stream
  // batch so a future producer command loop can call it independently without
  // extending a rolling slot's stack lifetime.
  [[nodiscard]] NativeAdvanceResult advanceNative(NativeAdvanceState& continuation);

  // Session recovery may reserve a frozen journal successor after the
  // operation resources have been assembled.  The producer is deliberately
  // constructed before that bounded reservation so its lifetime/continuation
  // can already be owned by OperationResources, but its identity is not
  // finalized until the successor is known.  No writer, native, event, or
  // advance work is permitted before this one-shot binding.
  [[nodiscard]] bool finalizeSessionIdentity(
    const qint64 sessionId,
    const quint64 authorizationEpoch) noexcept;

  [[nodiscard]] std::shared_ptr<DurableDiscoveryContinuation> continuationOwner() const noexcept;

  [[nodiscard]] DurableDiscoveryContinuation& continuation() noexcept;

  [[nodiscard]] const DurableDiscoveryContinuation& continuation() const noexcept;

  // The writer endpoint is created after durable session recovery. It is bound
  // once, before any producer work, and then remains immutable in the
  // continuation for the lifetime of this operation.
  [[nodiscard]] bool bindWriterContext(
    std::shared_ptr<const DurableDiscoveryWriterContext> writerContext) noexcept;

  // Writer work is owned by the producer rather than by a rolling slot. These
  // methods only mutate the continuation and publish checked operation events;
  // ScanResult/progress accounting remains the coordinator's responsibility.
  void publishErrorEvent(const QString& message, const bool recoverLeases) noexcept;

  void publishCancelledEvent() noexcept;

  [[nodiscard]] bool enqueueDirectoryLease(
    const bool allowPrefetch,
    QString* error,
    bool* cancelled);

  [[nodiscard]] DirectoryLeasePoll pollDirectoryLease(
    const bool waitForReady, const qint64 boundedWaitMs = 0);

  [[nodiscard]] bool waitForDirectoryLease(const qint64 waitMs) const;

  [[nodiscard]] CommandResult submitEnumerationChunk(const bool cancellationRequested);

  // Bounded writer back-off for the service loop.  Waits on the oldest
  // outstanding writer ticket instead of sleeping blindly, so the loop wakes
  // as soon as SQLite acknowledges it.  The bound is unchanged, so pause,
  // cancellation and deadline checks keep their existing cadence.
  void waitForWriterProgress(const std::chrono::milliseconds bound);

  [[nodiscard]] EnumerationAppendPoll pollEnumerationWrite(
    const bool forceWait, const qint64 boundedWaitMs = 0);

  [[nodiscard]] CommandResult queueDirectoryCompletion(
    const int scopeIndex,
    const bool containsInvalidEntries,
    const bool traversalIncomplete);

  [[nodiscard]] DirectoryCompletionPoll pollDirectoryCompletion(const qint64 waitMs = 0);

  // Queue one bounded producer service quantum.  The queue is intentionally
  // independent from the writer/native queues: one command may be executing
  // and one successor may wait, but an impatient rolling feeder can never
  // accumulate an unbounded backlog of requests.  The command owns only a
  // value request and a promise; no slot stack object crosses this boundary.
  [[nodiscard]] bool enqueueService(const AdvanceRequest& request) noexcept;

  [[nodiscard]] ServicePoll pollService(const bool waitForReady = false) noexcept;

  [[nodiscard]] ProducerSnapshot snapshot() const noexcept;

  [[nodiscard]] bool serviceRunning() const noexcept;

  // A pause acknowledgement must not be published while the producer actor
  // can still advance the native walker.  The service actor normally drains
  // an in-flight native quantum before returning its pause boundary; the
  // non-blocking check below also covers bounded service commands whose
  // result is returned while the native future is merely ready to be reaped.
  // A ready future owns no live enumeration call, so the continuation can be
  // safely resumed and reaped on the next service quantum.
  [[nodiscard]] bool pauseBoundaryQuiescent() const noexcept;

  void stopAndJoinServiceActor() noexcept;

  [[nodiscard]] AdvanceGuard beginAdvance(const AdvanceRequest& request) noexcept;

  [[nodiscard]] bool advancing() const noexcept;

  [[nodiscard]] bool publish(EventPayload payload) noexcept;

  [[nodiscard]] bool mailboxFailed() const noexcept;

  [[nodiscard]] std::deque<Event> takeEvents() noexcept;

  [[nodiscard]] bool eventContractFailed() const noexcept;

  [[nodiscard]] bool active() const noexcept;
  [[nodiscard]] bool hasPendingWork() const noexcept;
  [[nodiscard]] bool nativeWorkInFlight() const noexcept;
  [[nodiscard]] bool releaseDormantNativeHandles() noexcept;

  void clear();

private:
  [[nodiscard]] std::optional<ServiceInputs> serviceInputsCopy() const noexcept;

  [[nodiscard]] bool serviceCancelled(const ServiceInputs& inputs) const noexcept;

  void refreshProducerSnapshot() const noexcept;

  [[nodiscard]] ServiceResult runServiceCore(
    const AdvanceRequest& request,
    const quint64 sequence,
    const bool emitStart = true) noexcept;

  void serviceActorLoop(const std::stop_token stopToken) noexcept;

  static constexpr std::size_t kMaximumEvents = 32;

  template<typename Payload>
  [[nodiscard]] bool publishLocked(Payload payload) noexcept
  {
    try
    {
      if (m_mailboxFailure)
      {
        return false;
      }
      if (m_events.size() >= kMaximumEvents)
      {
        // A bounded mailbox must fail closed rather than grow with native
        // enumeration. Preserve events already acknowledged by the producer;
        // the coordinator converts the false return into a terminal producer
        // error and returns operation-owned leases.
        m_mailboxFailure = true;
        return false;
      }
      if (m_eventSequence == std::numeric_limits<quint64>::max())
      {
        m_mailboxFailure = true;
        return false;
      }
      m_events.push_back(Event{
        .sessionId = m_inputs->sessionId,
        .authorizationEpoch = m_inputs->authorizationEpoch,
        .sequence = ++m_eventSequence,
        .payload = std::move(payload)});
      return true;
    }
    catch (...)
    {
      // An allocation failure is terminal for this bounded mailbox, but must
      // not discard earlier committed progress/error events. The coordinator
      // will drain those events before performing lease recovery.
      m_mailboxFailure = true;
      return false;
    }
  }

  void endAdvance(const quint64 sequence) noexcept;

  std::shared_ptr<const Inputs> m_inputs;
  const std::shared_ptr<DurableDiscoveryContinuation> m_continuation;
  mutable std::mutex m_nativeMutex;
  std::optional<NativeInputs> m_nativeInputs;
  mutable std::mutex m_mutex;
  std::deque<Event> m_events;
  quint64 m_eventSequence = 0;
  quint64 m_lastConsumedEventSequence = 0;
  quint64 m_advanceSequence = 0;
  bool m_advancing = false;
  bool m_mailboxFailure = false;
  bool m_eventContractFailure = false;
  std::atomic_bool m_identityFinalized = false;
  // The native/filter actor owns the continuation only between enqueue and
  // result settlement.  Keep its command/future state separate from native
  // admission so a waiting handle ticket cannot hold the producer mutex while
  // a bounded stream quantum is being consumed.
  mutable std::mutex m_nativeAdvanceMutex;
  std::condition_variable m_nativeAdvanceCondition;
  std::deque<NativeAdvanceCommand> m_nativeAdvanceCommands;
  std::optional<std::future<NativeAdvanceResult>> m_nativeAdvanceResult;
  bool m_nativeAdvanceOutstanding = false;
  std::atomic_bool m_nativeAdvanceStopRequested = false;
  std::jthread m_nativeAdvanceActor;
  std::shared_ptr<std::atomic_bool> m_nativePauseRequested =
    std::make_shared<std::atomic_bool>(false);
  std::shared_ptr<std::atomic_int> m_nativeActivity =
    std::make_shared<std::atomic_int>(0);
  std::shared_ptr<std::mutex> m_nativePauseMutex = std::make_shared<std::mutex>();
  // Native admission is deliberately kept separate from the event mailbox:
  // the admission actor owns at most one active and one queued request, while
  // the coordinator polls completed results at its normal slot boundary.
  // Declare the actor last so its destructor joins before the synchronization
  // objects and request/result queues are destroyed.
  mutable std::mutex m_admissionMutex;
  std::condition_variable m_admissionCondition;
  std::optional<NativeAdmissionInputs> m_nativeAdmissionInputs;
  std::deque<NativeAdmissionCommand> m_admissionCommands;
  std::deque<std::future<NativeAdmissionResult>> m_admissionResults;
  std::size_t m_admissionOutstanding = 0;
  quint64 m_admissionWakeGeneration = 0;
  std::array<quint64, 8> m_admissionPauseTokens{};
  std::size_t m_admissionPauseTokenCount = 0;
  quint64 m_admissionPauseGeneration = 0;
  bool m_admissionPauseRequested = false;
  bool m_admissionActorPaused = false;
  std::atomic_bool m_admissionHandlePressure = false;
  std::atomic_bool m_admissionStopRequested = false;
  std::jthread m_admissionActor;
  // The service actor owns the lease/native/filter/append/completion state
  // machine. Its mailbox is bounded to one running command plus one queued
  // successor, matching the producer's explicit writer/native bounds.
  mutable std::mutex m_serviceMutex;
  std::condition_variable m_serviceCondition;
  std::optional<ServiceInputs> m_serviceInputs;
  std::deque<ServiceCommand> m_serviceCommands;
  std::deque<std::future<ServiceResult>> m_serviceResults;
  std::size_t m_serviceOutstanding = 0;
  quint64 m_completedServiceSequence = 0;
  bool m_serviceRunning = false;
  std::atomic_bool m_serviceStopRequested = false;
  std::jthread m_serviceActor;
  mutable std::mutex m_snapshotMutex;
  mutable ProducerSnapshot m_snapshot;
};

}  // namespace scan_internal
