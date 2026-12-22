#pragma once

// Discovery producer owned by the operation, with its native handle admission gate, writer context
// and resumable directory continuation.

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
  // The failed walk will be retried automatically. The directory is pending again (not skipped, not
  // completed) and no issue was recorded.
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

  // For a directory deleted or moved away since its parent was listed. The caller has proven that
  // it is missing (component not found under a live scope anchor), so dropping it is an ordinary
  // filesystem change and no issue is recorded.
  [[nodiscard]] std::future<QString> retireVanished(
    dedup::DiscoveryDirectory directory,
    dedup::DirectoryIssueFailureDetails details,
    quint64* mutationSequenceOut = nullptr) const;

  // The leased path now names a different directory. Requeue it under the identity we found and
  // drop the old path's issues and cached files. The replacement is then walked with the usual
  // no-follow checks.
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
  // Queued commands keep only the inputs. Holding the coordinator object would create a writer ->
  // command -> writer ownership cycle at shutdown.
  const std::shared_ptr<const Inputs> m_inputs;
  mutable std::mutex m_submissionMutex;
  mutable quint64 m_submittedAppendSequence = 0;
  const std::shared_ptr<std::atomic<quint64>> m_committedAppendSequence;
};

struct DurableDirectoryCompletionContext final
{
  int scopeIndex = -1;
  bool traversalIncomplete = false;
  // Set once the completion commits. The failed walk will be retried, so the directory is still
  // pending.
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
  // The directory inspection holds the root and all ancestor handles while the native walker is
  // suspended. Keep their budget lease with them across a yield, or the next validation admission
  // can spend the same reservation again.
  dedup::OperationHandleBudget::Lease openedDirectoryHandleBudget;
  std::optional<dedup::InspectedFile> openedDirectory;
  dedup::WorkScheduler::DescriptorLease nativeStreamMemory;
  bool nativeStreamAdmissionPending = false;
  // The producer may advance this continuation on its feeder actor while the coordinator handles
  // validation and Head work. While this is set the coordinator must not read or change the
  // continuation. It gets ownership back only when the matching result is reaped.
  std::atomic_bool nativeAdvancePending = false;
  // Native enumeration has its own owner. Only immutable, limited batches of entries come back to
  // this coordinator, which keeps SQLite writes, leases and scan counters to itself.
  std::unique_ptr<dedup::DirectoryDiscoveryStream> walker;
  int scopeIndex = -1;
  bool isRootDirectory = false;
  std::filesystem::path relativeDirectory;
  std::filesystem::path lexicalDirectory;
  QVector<dedup::DiscoveryChildDirectory> childDirectories;
  QVector<dedup::DiscoveryFileCandidate> fileCandidates;
  // The envelope's age has to survive a pump yield. The vectors above outlive one pump, so a timer
  // local to a pump would restart while the same entries were still buffered.
  std::optional<SteadyClock::time_point> discoveryEnvelopeStartedAt;
  bool enumerationContainsInvalidEntries = false;
  bool enumerationTraversalIncomplete = false;
  qint64 committedChildDirectoryCount = 0;
  qint64 committedFileCandidateCount = 0;
  // Goes up whenever the native producer advances, even before it reaches a saved directory or
  // candidate. The operation wrapper uses it to tell a large directory that is still being listed
  // from a cursor that is stuck. In memory only.
  quint64 progressRevision = 0;
  // One append in the writer and one successor waiting. With a deque, native enumeration can fill
  // the successor while the first SQLite transaction commits, and the writer backlog stays limited.
  std::deque<std::future<DurableDiscoveryEnumerationAppendResult>>
    pendingEnumerationWrites;
  // Completing a directory includes draining the completion queue and can be much slower than
  // publishing its candidates. Keep it behind the candidate lease so validation can start while the
  // single writer works on the directory. The future always comes after the append futures and is
  // reaped before another directory is leased.
  std::future<DurableDiscoveryEnumerationFinishResult> pendingDirectoryCompletion;
  std::optional<DurableDirectoryCompletionContext> pendingDirectoryCompletionContext;
  // At most one directory is leased ahead of the completion transaction. That lease is submitted
  // before the old directory's finish, so it runs first in the writer FIFO and can't see that
  // directory's children. pendingDirectoryLeasePrecedesCompletion records that case.
  std::optional<dedup::DiscoveryDirectory> prefetchedDirectory;
  // Leasing is writer work too. Keep the one request across quanta and slots, so nobody has to
  // drain validation queues synchronously while SQLite admits the next directory. The session id is
  // available before the future returns, so terminal recovery owns this lease even if a cancel
  // comes before the directory record arrives.
  std::future<DurableDiscoveryDirectoryLeaseResult> pendingDirectoryLease;
  qint64 pendingDirectoryLeaseSessionId = 0;
  bool pendingDirectoryLeasePrefetch = false;
  bool spoolBackpressureActive = false;
  // True when pendingDirectoryLease entered the writer FIFO before the current directory's finish
  // transaction. That directory was still state=1 when the lease ran and its children couldn't be
  // leased yet, so an empty answer doesn't prove the frontier is drained.
  bool pendingDirectoryLeasePrecedesCompletion = false;
  std::future<QString> pendingDirectoryDisposition;
  std::optional<DurableDirectoryDispositionContext>
    pendingDirectoryDispositionContext;
  bool directoryEnumerationCompleted = false;

  [[nodiscard]] bool active() const noexcept;

  [[nodiscard]] bool hasPendingWork() const noexcept;

  [[nodiscard]] bool nativeWorkInFlight() const noexcept;

  void noteProgress(const qint64 amount = 1) noexcept;

  void clearCurrentDirectory();

  // A finished walk can stay in the continuation while its completion transaction waits in the
  // writer FIFO. That transaction has its own copy of the lease record, so keeping the walker and
  // the open parent chain during candidate replay only wastes the operation's handle budget.
  // Release the handles only after the walker has finished. Keep the lease, completion future and
  // metadata until the writer is done with them.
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

  // Immutable inputs of the native side, copied once when the operation is admitted. The native
  // stream never holds a ScanResult, a rolling-slot callback or a mutable coordinator lambda, so a
  // producer command can advance it without borrowing a slot's stack state.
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

  // Mutable native stream state, moved as one value between the coordinator and the producer actor.
  // The walker, its descriptor lease and the filtered envelope have to travel together, so
  // retirement or telemetry code in the coordinator never sees half of an advance.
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
      // The walker owns the live traversal session. Destroy it before releasing the ancestor and
      // descriptor reservations that cover it. Reverse member destruction would release those
      // first.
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

  // Native advance and filtering go to the same operation-owned producer as admission. The command
  // carries no ScanResult, slot callback or mutable coordinator state. The actor owns the
  // continuation until this result is consumed.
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
    // The directory is missing under a live scope anchor (deleted or moved away since its parent
    // was listed). Drop it, don't reject it.
    bool vanished = false;
    // A different directory now has this path. Requeue the lease under the identity we found, don't
    // reject it.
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

  // Everything the service loop needs, copied when the operation is admitted. The values belong to
  // the operation (shared controls and snapshots, hooks for tests) and are never captured from a
  // slot's stack, so the service actor can outlive the slot that asked for a quantum.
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

  // Stable, immutable view for the coordinator's watchdog and retirement code. The service actor
  // updates it between commands. Callers never look at the mutable continuation or the native
  // walker directly.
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

  // Binds the immutable native inputs once per operation. The continuation and writer endpoint may
  // outlive a rolling slot, so neither may keep a slot-local callback or ScanResult. The copied
  // controls belong to the operation and stay valid until the producer is retired.
  [[nodiscard]] bool configureNativeInputs(NativeInputs inputs) noexcept;

  // Binds the resource owners for native admission, separate from the filter inputs above. The
  // actor only gets shared immutable operation state, never a ScanResult or a slot-local drain
  // callback. Rolling slots can safely bind again.
  [[nodiscard]] bool configureNativeAdmissionInputs(
    NativeAdmissionInputs inputs) noexcept;

  // Binds the service context once. The service loop gets no ScanResult, completion callback or
  // reference to a rolling slot. The copied hooks belong to the operation, so the producer actor
  // may call them after the slot that asked for the quantum has returned.
  [[nodiscard]] bool configureServiceInputs(ServiceInputs inputs) noexcept;

  // A Prepared wrapper can leave its local pause through a handoff and skip the usual
  // waitIfPaused() resume. The shared ScanControl decides in that case. Bring the local
  // admission-owner bookkeeping in line with it before accepting another pause owner.
  void syncNativeAdmissionPauseLocked() noexcept;

  // Submits an admission command without blocking. The queue holds one active command and one
  // successor. The coordinator has to consume an event before it can retry a third.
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

  // Submits one native/filter quantum to the producer. The coordinator must set
  // continuation.nativeAdvancePending only after this returns true. From then until
  // pollNativeAdvance() has the result, no coordinator code may read or change the continuation.
  [[nodiscard]] std::unique_ptr<NativeAdvanceState> takeNativeAdvanceState();

  void restoreNativeAdvanceState(std::unique_ptr<NativeAdvanceState> state) noexcept;

  [[nodiscard]] bool enqueueNativeAdvance() noexcept;

  [[nodiscard]] NativeAdvancePoll pollNativeAdvance(
    const bool waitForReady = false, const qint64 boundedWaitMs = 0) noexcept;

  void stopAndJoinNativeAdvanceActor() noexcept;

  void nativeAdvanceActorLoop(const std::stop_token stopToken) noexcept;

  // Stop and join only when the operation retires or is cancelled. After a normal slot the actor
  // stays alive in OperationResources, so a later slot can continue with the same producer and
  // native state.
  void stopAndJoinNativeAdmissionActor() noexcept;

  [[nodiscard]] bool nativeAdmissionPending() const noexcept;

  [[nodiscard]] bool nativeAdvancePending() const noexcept;

  [[nodiscard]] bool nativeAdmissionHandlePressure() const noexcept;

  // The coordinator calls this after a validator, hash or proof completes and after draining the
  // mailbox. The actor also wakes up on a short timeout, in case a native provider frees capacity
  // without a scheduler callback.
  void notifyNativeAdmissionWake() noexcept;

  // Closes native admission for a pause. Nothing is cancelled: the actor keeps its directory ticket
  // and unresolved future and continues the same request on resume. The returned generation token
  // stops an old Prepared or outer handoff from releasing a newer pause owner after the shared
  // pause state has been reconciled.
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

  // Moves an admitted, authorized session into the producer's stream. The admission actor has
  // already reserved descriptors and handles and done the no-follow identity check. This only
  // installs the session and its leases in the producer continuation.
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

  // Takes one stream batch and stages its filtered, path-free envelope in the producer
  // continuation. The coordinator gets only the typed Progress event. One call handles one batch,
  // so a command loop can call it without extending a rolling slot's stack lifetime.
  [[nodiscard]] NativeAdvanceResult advanceNative(NativeAdvanceState& continuation);

  // Session recovery may reserve a frozen journal successor after the operation resources are
  // built. The producer is created before that so OperationResources can own it, and gets its
  // session identity here once the successor is known. Call this once, before any writer, native,
  // event or advance work.
  [[nodiscard]] bool finalizeSessionIdentity(
    const qint64 sessionId,
    const quint64 authorizationEpoch) noexcept;

  [[nodiscard]] std::shared_ptr<DurableDiscoveryContinuation> continuationOwner() const noexcept;

  [[nodiscard]] DurableDiscoveryContinuation& continuation() noexcept;

  [[nodiscard]] const DurableDiscoveryContinuation& continuation() const noexcept;

  // Binds the writer endpoint, which is created after session recovery. Do this once, before any
  // producer work. It doesn't change for the rest of the operation.
  [[nodiscard]] bool bindWriterContext(
    std::shared_ptr<const DurableDiscoveryWriterContext> writerContext) noexcept;

  // The producer owns the writer work, so it isn't tied to a rolling slot. These methods only
  // change the continuation and publish checked operation events. ScanResult and progress counts
  // are the coordinator's job.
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

  // Limited wait for the service loop. Waits on the oldest outstanding write so the loop wakes as
  // soon as SQLite acknowledges it. The limit keeps pause, cancellation and deadline checks on
  // time.
  void waitForWriterProgress(const std::chrono::milliseconds bound);

  [[nodiscard]] EnumerationAppendPoll pollEnumerationWrite(
    const bool forceWait, const qint64 boundedWaitMs = 0);

  [[nodiscard]] CommandResult queueDirectoryCompletion(
    const int scopeIndex,
    const bool containsInvalidEntries,
    const bool traversalIncomplete);

  [[nodiscard]] DirectoryCompletionPoll pollDirectoryCompletion(const qint64 waitMs = 0);

  // Queues one producer service quantum. One command may run and one may wait, independently of the
  // writer and native queues, so an impatient feeder can't build up a backlog. The command holds
  // only a request value and a promise and no object from a slot's stack.
  [[nodiscard]] bool enqueueService(const AdvanceRequest& request) noexcept;

  [[nodiscard]] ServicePoll pollService(const bool waitForReady = false) noexcept;

  [[nodiscard]] ProducerSnapshot snapshot() const noexcept;

  [[nodiscard]] bool serviceRunning() const noexcept;

  // Don't acknowledge a pause while the producer actor can still advance the native walker. The
  // service actor normally drains a running native quantum before it returns for a pause. This
  // non-blocking check also covers commands that returned while the native future was only waiting
  // to be reaped. A ready future has no enumeration running, so the continuation can safely resume
  // and reap it on the next service quantum.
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
        // A full mailbox has to fail, or it would grow with native enumeration. Keep the events the
        // producer already acknowledged. The coordinator turns the false return into a terminal
        // producer error and returns the operation's leases.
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
      // A failed allocation ends this mailbox but must not lose earlier committed progress or error
      // events. The coordinator drains those before it recovers leases.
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
  // The native/filter actor owns the continuation only from enqueue until its result is handled.
  // Its command and future state is separate from native admission, so a ticket waiting for handles
  // can't hold the producer mutex while a stream quantum is consumed.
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
  // Native admission is separate from the event mailbox. The admission actor holds at most one
  // active and one queued request, and the coordinator polls finished results between slots.
  // Declare the actor last so its destructor joins before the synchronization objects and the
  // request and result queues are destroyed.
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
  // The service actor owns the lease, native, filter, append and completion state machine. Its
  // mailbox holds one running command and one queued successor, the same limits as for writer and
  // native work.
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
