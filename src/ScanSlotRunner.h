#pragma once

// Shared operation-lifetime resources, rolling-slot coordination primitives,
// and telemetry helpers used across ScanWorker and the pipeline slot runner.

#include "BoundedScopeRevalidation.h"
#include "DbWriteCoordinator.h"
#include "DurableScanState.h"
#include "ScanDiscoveryProducer.h"
#include "ScanFileHashing.h"
#include "ScanJournalReplay.h"
#include "ScanSpools.h"
#include "ScanStagedMerge.h"
#include "ScanUniqueCheckedProgressTracker.h"
#include "ScanWorker.h"
#include "ScopeAuthorization.h"
#include "WorkScheduler.h"

#include <QtCore/QByteArray>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFuture>
#include <QtCore/QHash>
#include <QtCore/QPromise>
#include <QtCore/QWaitCondition>
#include <QtSql/QSqlQuery>
#include <QtCore/QSet>
#include <QtCore/QString>
#include <QtCore/QVector>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <type_traits>
#include <utility>

namespace scan_internal {

[[nodiscard]] std::optional<qint64> authoritativeUniqueCheckedProgress(
  const ScanUniqueCheckedSnapshot& uniqueChecked) noexcept;

void normalizeScanPlanTelemetry(
  qint64 processed,
  qint64& discoveredCandidates,
  qint64& plannedTotal,
  qint64& remainingKnown,
  bool plannedTotalFinal,
  bool sessionWideMembership,
  const ScanUniqueCheckedSnapshot& uniqueChecked) noexcept;

[[nodiscard]] qint64 planProcessedWithBaseline(
  qint64 processed, qint64 processedBaseline, bool processedBaselineKnown) noexcept;

[[nodiscard]] bool routineScanWaitAllowsEta(dedup::ScanWaitReason reason) noexcept;

[[nodiscard]] dedup::WorkScheduler::TaskGroupId allocateScanTaskGroupId() noexcept;

struct DurableSessionStart
{
  qint64 sessionId = 0;
  int generation = 1;
  dedup::DiscoverySessionState state = dedup::DiscoverySessionState::BaselineDiscovery;
  dedup::DiscoveryCoverageState coverage = dedup::DiscoveryCoverageState::Partial;
  // The durable session's immutable configuration may include a temporarily
  // unavailable included scope.  Keep the persisted digest alongside the
  // lightweight descriptor so a continuation can distinguish that expected
  // quarantine from a real mid-operation configuration change.
  QByteArray configurationDigest;
  bool created = false;
  QString errorMessage;
};

struct PreparedProgressPublicationState final
{
  std::mutex mutex;
  bool closed = false;

  void close() noexcept;
};

struct PreparedProgressPublicationFence final
{
  std::mutex mutex;
  std::condition_variable condition;
  bool pauseAcknowledged = false;
  std::size_t inFlight = 0;

  // Admission is linearized with both the per-slot retirement state and the
  // operation-level pause acknowledgement.  Once this returns true, the
  // caller owns one in-flight publication and must call finish() exactly once.
  [[nodiscard]] bool tryBegin(
    const std::shared_ptr<PreparedProgressPublicationState>& slot,
    const bool pauseRequested) noexcept;

  void finish() noexcept;

  // Mark the operation-level acknowledgement before emitting the paused
  // packet, then wait only for callbacks that had already crossed admission.
  // No native validation future or writer boundary is waited on here.
  void acknowledgePause();

  void resume() noexcept;
};

struct RollingSlotCommitGate
{
  struct AdaptivePolicyPublication final
  {
    RollingAdaptivePolicyState policy;
    qint64 targetCandidates = 0;
    qint64 sourceSequence = 0;
    double metadataThroughputReference = 0.0;
    qint64 observedP95WalBytesPerRow = 0;
    qint64 observedP95CandidateBytes = 0;
    int walSampleCount = 0;
    int writerBacklogSamples = 0;
    // The policy snapshot carries the bounded history used by the next
    // resource-admission decision.  Keeping the samples, rather than only
    // their count/P95, prevents a Prepared child from evaluating against a
    // pre-predecessor history after its gate is released.
    QVector<qint64> walBytesPerRowSamples;
    QVector<qint64> candidateBytesSamples;
  };

  struct FeederPhaseScope final
  {
    RollingSlotCommitGate* gate = nullptr;
    RollingPreparedFeederPhase previous = RollingPreparedFeederPhase::Other;

    FeederPhaseScope() noexcept = default;

    FeederPhaseScope(
      RollingSlotCommitGate* const owner,
      const RollingPreparedFeederPhase phase) noexcept
      : gate(owner), previous(owner != nullptr ? owner->setPreparedFeederPhase(phase)
                                                : RollingPreparedFeederPhase::Other)
    {
    }

    FeederPhaseScope(const FeederPhaseScope&) = delete;
    FeederPhaseScope& operator=(const FeederPhaseScope&) = delete;

    FeederPhaseScope(FeederPhaseScope&& other) noexcept
      : gate(std::exchange(other.gate, nullptr)), previous(other.previous)
    {
    }

    FeederPhaseScope& operator=(FeederPhaseScope&& other) noexcept
    {
      if (this != &other)
      {
        if (gate != nullptr)
        {
          gate->restorePreparedFeederPhase(previous);
        }
        gate = std::exchange(other.gate, nullptr);
        previous = other.previous;
      }
      return *this;
    }

    ~FeederPhaseScope()
    {
      if (gate != nullptr)
      {
        gate->restorePreparedFeederPhase(previous);
      }
    }
  };

  struct PreparedQueueDeviceObservation final
  {
    qsizetype deviceSlot = -1;
    bool valid = false;
    std::uint64_t queuedMetadataValidations = 0;
    bool metadataDispatchBlocked = false;
  };

  struct HeadCommitMeasurementSnapshot
  {
    bool preparedReadyAtStart = false;
    bool preparedActiveAtStart = false;
    bool preparedFinishedBeforeCommitEnd = false;
    qint64 preparedOverlapNs = 0;
    qint64 preparedIdleNs = 0;
    qint64 preparedFeederEmptyIdleNs = 0;
    qint64 preparedSchedulerQueuedIdleNs = 0;
    qint64 preparedSchedulerBlockedIdleNs = 0;
    qint64 preparedUnknownIdleNs = 0;
    qint64 preparedIdleTransitions = 0;
    std::array<qint64, kRollingPreparedFeederPhaseCount> preparedFeederPhaseIdleNs{};
    qint64 preparedLeaseCount = 0;
    bool preparedLeaseCountKnown = false;
    qint64 preparedWorkStartedBegin = 0;
    qint64 preparedWorkStartedEnd = 0;
    qint64 preparedWorkFinishedBegin = 0;
    qint64 preparedWorkFinishedEnd = 0;
    qint64 preparedActiveWorkersBegin = 0;
    qint64 preparedActiveWorkersEnd = 0;
    qint64 preparedNativeStartedBegin = 0;
    qint64 preparedNativeStartedEnd = 0;
    qint64 preparedNativeRetiredBegin = 0;
    qint64 preparedNativeRetiredEnd = 0;
    qint64 preparedNativeStartFirstElapsedNs = 0;
    qint64 preparedNativeStartLastElapsedNs = 0;
    qint64 preparedNativeRetireFirstElapsedNs = 0;
    qint64 preparedNativeRetireLastElapsedNs = 0;
    bool preparedNativeCohortKnown = false;
    bool preparedCohortExhaustionWitness = false;
  };

  std::mutex mutex;
  std::condition_variable condition;
  // Set only after the Prepared slot owns a durable candidate prefix and an
  // actual processing worker has started. Queue admission alone is not a
  // readiness signal: a task can remain queued behind the shared scheduler.
  bool preparedValidationStarted = false;
  // An empty replay successor has no validation worker to admit.  It may
  // cross the readiness boundary once its replay has proved that it owns no
  // leases, publication rows, or pending validation work, but it must remain
  // distinct from both an active validator and the future-completion flag.
  bool preparedNoWorkReady = false;
  // The replay lease is a writer transaction that can take seconds on a large
  // cache; the readiness grace is measured from its return, not its start.
  bool preparedLeaseReady = false;
  bool preparedReadinessTimedOut = false;
  // Exactly one actual Prepared worker claims the test seam/readiness handoff.
  // This is separate from preparedValidationStarted so the callback can run
  // without holding mutex (the callback may deliberately block in tests).
  bool preparedReadinessHookClaimed = false;
  bool preparedWorkFinished = false;
  std::chrono::steady_clock::time_point preparedWorkStartedAt;
  std::chrono::steady_clock::time_point preparedWorkFinishedAt;
  std::chrono::steady_clock::time_point headCommitStartedAt;
  // These fields measure the interval in which a Prepared scheduler worker
  // is actually executing validation or content hashing, rather than the
  // broader lifetime from slot admission through its writer-gate wait. They
  // are all protected by
  // `mutex`; the interval is kept as one active-count window so a large slot
  // cannot allocate an unbounded event history.
  int activePreparedWorkCount = 0;
  qint64 preparedWorkStartedCount = 0;
  qint64 preparedWorkFinishedCount = 0;
  qint64 preparedNativeStartedCount = 0;
  qint64 preparedNativeRetiredCount = 0;
  qint64 preparedLeaseCount = 0;
  bool preparedLeaseCountKnown = true;
  bool preparedNativeCohortKnown = true;
  // Set only after the slot's exact durable lease quota has been reached.
  // This is a membership/admission boundary, not a claim that validation or
  // hashing has finished; the counters below still determine the witness.
  bool preparedCohortSealed = false;
  std::chrono::steady_clock::time_point preparedNativeStartFirstAt;
  std::chrono::steady_clock::time_point preparedNativeStartLastAt;
  std::chrono::steady_clock::time_point preparedNativeRetireFirstAt;
  std::chrono::steady_clock::time_point preparedNativeRetireLastAt;
  std::chrono::steady_clock::time_point preparedWorkAccountingAt;
  bool headCommitMeasurementActive = false;
  std::chrono::steady_clock::duration preparedWorkOverlapDuration{};
  std::chrono::steady_clock::duration preparedIdleDuration{};
  std::chrono::steady_clock::duration preparedFeederEmptyIdleDuration{};
  std::chrono::steady_clock::duration preparedSchedulerQueuedIdleDuration{};
  std::chrono::steady_clock::duration preparedSchedulerBlockedIdleDuration{};
  std::chrono::steady_clock::duration preparedUnknownIdleDuration{};
  std::array<std::chrono::steady_clock::duration, kRollingPreparedFeederPhaseCount>
    preparedFeederPhaseIdleDuration{};
  qint64 preparedIdleTransitionCount = 0;
  bool preparedIdleIntervalActive = false;
  bool preparedQueueObservationValid = false;
  std::uint64_t preparedQueuedMetadataValidations = 0;
  bool preparedMetadataDispatchBlocked = false;
  // Queue observations are retained per scheduler device so an observation
  // from a second Prepared device cannot overwrite a still-queued first
  // device.  The map is populated once per gate with the bounded device list;
  // worker callbacks update existing entries only and therefore do not
  // allocate on the validation hot path.
  QHash<qsizetype, PreparedQueueDeviceObservation> preparedQueueByDevice;
  std::size_t preparedQueueInvalidDeviceCount = 0;
  std::size_t preparedQueueBlockedDeviceCount = 0;
  bool preparedQueueUnexpectedDevice = false;
  RollingPreparedFeederPhase preparedFeederPhase = RollingPreparedFeederPhase::Other;
  // Fast gate for the diagnostics-only scheduler snapshot.  Prepared tasks
  // are numerous; do not take a scheduler/device snapshot outside the one
  // Head transaction currently being measured.
  std::atomic_bool headCommitDiagnosticsActive = false;
  bool headCommitFinished = false;
  // A predecessor publishes the result of its adaptive evaluation before it
  // releases this gate.  Prepared consumes this once, immediately before it
  // reserves its own successor.  Keeping the snapshot on the gate makes the
  // hand-off immutable and sequence ordered: no active Prepared resource is
  // mutated while it is validating, and no policy sample can be evaluated a
  // second time by the foreground reaper.
  std::optional<AdaptivePolicyPublication> adaptivePolicyPublication;
  std::atomic_bool abortPrepared = false;
  // A Prepared slot may cross its exact return boundary on the worker thread
  // before the foreground reaper observes the settled future.  Keep the
  // diagnostic returned event linearized with that same slot gate so the
  // foreground retirement path cannot emit a duplicate notification.
  std::atomic_bool returnedNotificationClaimed = false;
  // Closing this state is the linearized retirement boundary for Prepared
  // progress. Native work/result ownership remains with the slot and is
  // still drained normally; only new telemetry publication is suppressed.
  std::shared_ptr<PreparedProgressPublicationState> progressPublicationState =
    std::make_shared<PreparedProgressPublicationState>();
  // Prepared can be blocked before it reaches its validation gate while it
  // waits for scheduler descriptors.  The readiness watchdog must be able to
  // wake that admission wait independently of the saturated scheduler; the
  // slot-local stop source is bridged to the child's scheduler below.
  std::stop_source preparedStopSource;

  static void incrementSaturated(qint64& value, const qint64 amount = 1) noexcept;

  [[nodiscard]] static qint64 elapsedNanoseconds(
    const std::chrono::steady_clock::time_point begin,
    const std::chrono::steady_clock::time_point end) noexcept;

  [[nodiscard]] static constexpr std::size_t feederPhaseIndex(
    const RollingPreparedFeederPhase phase) noexcept
  {
    const std::size_t index = static_cast<std::size_t>(phase);
    return index < kRollingPreparedFeederPhaseCount
             ? index
             : static_cast<std::size_t>(RollingPreparedFeederPhase::Other);
  }

  [[nodiscard]] RollingPreparedFeederPhase setPreparedFeederPhase(
    const RollingPreparedFeederPhase phase) noexcept;

  void restorePreparedFeederPhase(const RollingPreparedFeederPhase phase) noexcept;

  [[nodiscard]] FeederPhaseScope scopedPreparedFeederPhase(
    const RollingPreparedFeederPhase phase) noexcept;

  // The Head writer supplies a fresh, bounded scheduler snapshot immediately
  // before timing begins.  The device list is established before Prepared is
  // launched, so this operation only creates fixed map entries and never
  // broadens scheduler admission.
  void setPreparedQueueDeviceSlots(const QVector<qsizetype>& deviceSlots);

  void resetPreparedQueueAggregationLocked() noexcept;

  void updatePreparedQueueAggregationLocked(
    const qsizetype deviceSlot,
    const bool valid,
    const std::uint64_t queuedMetadataValidations,
    const bool metadataDispatchBlocked) noexcept;

  void accountPreparedWorkUntil(
    const std::chrono::steady_clock::time_point now) noexcept;

  // Capture the last O(1) scheduler view alongside the gate's active-worker
  // count.  The observation is deliberately diagnostic-only: it never admits,
  // retires, or resizes scheduler work.
  void observePreparedQueueState(
    const qsizetype deviceSlot,
    const bool valid,
    const std::uint64_t queuedMetadataValidations,
    const bool metadataDispatchBlocked) noexcept;

  // Record only durable file leases that this Prepared slot actually received.
  // The target/reservation is intentionally not used as a cohort-size proxy.
  void notePreparedLeaseCount(const qsizetype count) noexcept;

  // The replay source has no further candidates for this Prepared slot.  The
  // caller must establish this from an actual finite lease quota or an
  // authoritative exhausted replay index; reservation targets alone are not
  // accepted here.  Work may still be executing after this boundary.
  void markPreparedCohortSealed() noexcept;

  // Cache requeues, journal-only candidates, explicit skips and content-hash
  // follow-up work make the exact metadata-native cohort unknowable from the
  // file-lease count alone.  Keep the raw timing, but suppress any exhaustion
  // witness for this slot.
  void notePreparedNativeCohortUnknown() noexcept;

  void notePreparedNativeStarted() noexcept;

  void notePreparedNativeRetired() noexcept;

  [[nodiscard]] bool headCommitDiagnosticsEnabled() const noexcept;

  void notePreparedSlotFinished() noexcept;

  // Claim the one readiness callback without holding the gate while user/test
  // code runs. A queued task never reaches this method, so it cannot falsely
  // satisfy the two-second Prepared watchdog.
  bool claimPreparedReadinessHook() noexcept;

  // Begin measuring one actual Prepared processing task. When publishReadiness
  // is true this also wakes Head; the caller invokes the testing seam before
  // this method, keeping the seam immediately before the real signal.
  bool notePreparedWorkStarted(const bool publishReadiness) noexcept;

  // Publish a readiness boundary for a replay that has no work to schedule.
  // This deliberately does not set preparedValidationStarted or
  // preparedWorkFinished: the future still has to complete its normal FIFO
  // settlement after Head releases the predecessor boundary.
  bool notePreparedNoWorkReady() noexcept;

  void notePreparedLeaseReady() noexcept;

  // Bounded readiness wait shared by the Head commit and its watchdog so both
  // agree on the deadline: it slides while the replay lease still holds the
  // writer, capped at three graces so a stuck lease stays bounded.
  template <typename Predicate>
  bool waitForPreparedReadiness(
    std::unique_lock<std::mutex>& lock, const qint64 timeoutMs, Predicate&& ready)
  {
    const auto grace = std::chrono::milliseconds(qMax<qint64>(1, timeoutMs));
    const auto start = std::chrono::steady_clock::now();
    const auto hardDeadline = start + 3 * grace;
    auto deadline = start + grace;
    for (auto now = start; now < deadline; now = std::chrono::steady_clock::now())
    {
      if (!preparedLeaseReady)
      {
        deadline = std::min(hardDeadline, now + grace);
      }
      const auto poll = std::min(
        std::chrono::milliseconds(50),
        std::chrono::ceil<std::chrono::milliseconds>(deadline - now));
      if (condition.wait_for(lock, poll, ready))
      {
        return true;
      }
    }
    return ready();
  }

  void notePreparedWorkFinished() noexcept;

  [[nodiscard]] HeadCommitMeasurementSnapshot beginHeadCommitMeasurement(
    const QVector<PreparedQueueDeviceObservation>& initialQueueObservations = {}) noexcept;

  [[nodiscard]] HeadCommitMeasurementSnapshot finishHeadCommitMeasurement() noexcept;

  [[nodiscard]] qint64 preparedWorkOverlapNanosecondsLocked() const noexcept;

  [[nodiscard]] qint64 preparedWorkOverlap() noexcept;

  [[nodiscard]] bool claimReturnedNotification() noexcept;

  void requestPreparedAbort() noexcept;

  void publishAdaptivePolicy(
    const RollingAdaptivePolicyState& policy,
    const qint64 targetCandidates,
    const qint64 sourceSequence,
    const double metadataThroughputReference,
    const qint64 observedP95WalBytesPerRow,
    const qint64 observedP95CandidateBytes,
    const int walSampleCount,
    const int writerBacklogSamples,
    const QVector<qint64>& walBytesPerRowSamples,
    const QVector<qint64>& candidateBytesSamples) noexcept;

  [[nodiscard]] std::optional<AdaptivePolicyPublication> takeAdaptivePolicy() noexcept;
};

struct RollingOperationCoordinator final
{
  struct ProgressSample
  {
    qint64 elapsedMs = 0;
    qint64 processed = 0;
  };

  struct ProgressEtaSnapshot
  {
    qint64 estimatedRemainingMs = -1;
    bool stable = false;
  };

  [[nodiscard]] qint64 reserveSequence();

  [[nodiscard]] quint64 reserveTelemetryRevision() noexcept;

  [[nodiscard]] quint64 currentTelemetryRevision() const noexcept;

  [[nodiscard]] qint64 monotonicMilliseconds(
    const std::function<qint64()>& overrideClock = {}) const;

  [[nodiscard]] RollingRateWindowSnapshot appendRateSample(
    const RollingRateWindowPoint& sample);

  [[nodiscard]] RollingRateWindowSnapshot currentRate() const;

  [[nodiscard]] RollingRateWindowPoint currentPoint() const;

  // Rate samples follow the plan-scoped checked count the user sees, so they
  // include writer/commit waits. Operation-level `processed` stands still
  // while a replacement plan generation re-checks files it already counted,
  // which starved the ETA.
  void appendProgressSample(
    const qint64 sessionId, const int generation, const qint64 elapsedMs, const qint64 processed);

  [[nodiscard]] ProgressEtaSnapshot progressEta(
    const qint64 elapsedMs,
    const qint64 processed,
    const qint64 plannedTotal,
    const bool plannedTotalFinal,
    const qint64 processedBaseline = 0,
    const bool processedBaselineKnown = false) const;

  mutable std::mutex mutex;
  qint64 nextSequence = 1;
  std::atomic<quint64> nextTelemetryRevision{1};
  QElapsedTimer operationClock;
  QVector<RollingRateWindowPoint> rateSamples;
  QVector<ProgressSample> progressSamples;
  qint64 progressSampleSessionId = 0;
  int progressSampleGeneration = 0;
  quint64 committedResultsGeneration = 0;
  bool committedResultsAvailable = false;
  QString committedHeadState;
  qint64 committedCandidates = 0;
  qint64 committedRateStartMs = -1;
  double committedFilesPerSecond = 0.0;

  RollingOperationCoordinator();
};

struct PreparedLeaseRecoveryState final
{
  mutable std::mutex mutex;
  std::optional<PreparedLeaseRecoverySnapshot> pending;

  void capture(const qint64 newSessionId, const qint64 newRunId, QVector<qint64> ids);

  [[nodiscard]] std::optional<PreparedLeaseRecoverySnapshot> snapshot() const;

  void clear();
};

}  // namespace scan_internal

struct ScanWorker::OperationResources
{
  // One bounded, revisioned frontier summary shared by Head, Prepared and the
  // operation-owned discovery producer. No filesystem or SQL work occurs
  // under this lock. Only committed receipts may change its counters.
  struct DurableBreakdown final
  {
    mutable std::mutex mutex;
    std::optional<dedup::DiscoveryProgress> value;
    qint64 session = 0;
    quint64 epoch = 0;
    int generation = 0;
    quint64 revision = 0;
    quint64 appendSequence = 0;
    QHash<int, qint64> committedFilesByScope;
    // Unique-membership progress has a separate revision from the detailed
    // directory frontier.  The generic frontier revision is still advanced
    // when a receipt is accepted so an in-flight durable-progress query
    // cannot overwrite a committed writer result.
    ScanUniqueCheckedSnapshot uniqueChecked;
    dedup::ScanUniqueCheckedProgressTracker uniqueProgress;
    quint64 uniqueRevision = 0;
    // A plan invalidation clears the unique snapshot but retains the context
    // tombstone.  Receipts already admitted by the old plan can arrive after
    // that boundary; they must not recreate an authoritative count until a
    // new context is bound or an accepted progress seed reopens admission.
    bool uniqueReceiptAdmissionOpen = false;

    static qint64 add(const qint64 current, const qint64 delta);

    quint64 currentRevision() const;

    void bindContext(const qint64 sessionId, const quint64 dataEpoch, const int planGeneration);

    std::optional<std::pair<dedup::DiscoveryProgress, quint64>> currentSnapshot(
      const qint64 sessionId, const quint64 dataEpoch, const int planGeneration) const;

    bool seed(const dedup::DiscoveryProgress& progress, const qint64 sessionId,
              const quint64 dataEpoch, const int planGeneration,
              const quint64 sequence, const quint64 beforeQueryRevision);

    void invalidate();

    void applyUniqueCheckedReceipt(
      const dedup::CandidateMembershipCheckDelta& receipt,
      const qint64 sessionId,
      const quint64 dataEpoch,
      const int planGeneration,
      const std::optional<dedup::ScanUniqueCheckedSlotToken>& slot = std::nullopt,
      const QVector<QByteArray>& committedKeys = {},
      const bool cancellationBoundary = false);

    std::optional<dedup::ScanUniqueCheckedSlotToken> beginUniqueSlot();

    ScanUniqueCheckedSnapshot currentUniqueSnapshot() const;

    dedup::ScanUniqueCheckedRecordResult recordUniqueCompletion(const dedup::ScanUniqueCheckedSlotToken& slot,
                                const QByteArray& key,
                                const dedup::ScanUniqueCheckedLeaseHint& hint);

    void abandonUniqueSlot(const dedup::ScanUniqueCheckedSlotToken& slot);

    void delta(const qint64 sessionId, const quint64 dataEpoch, const int planGeneration,
               const int scopeOrdinal,
               const qint64 completed, const qint64 pending, const qint64 rejected,
               const qint64 filesPending, const quint64 sequence = 0);

    void completeFiles(const qint64 sessionId, const quint64 dataEpoch,
                       const int planGeneration,
                       const QHash<int, qint64>& counts,
                       const dedup::DirectoryCompletionDrainResult& directories);

    template<class Packet>
    void overlay(Packet& packet) const
    {
      std::lock_guard lock(mutex);
      // ScanResult retains the operation's invalidation history for its outer
      // consumer. It must not suppress a later matching, freshly seeded
      // directory summary. Progress packets carry the separate one-shot reset
      // notification, which must remain empty at that notification boundary.
      if constexpr (std::is_same_v<Packet, ScanProgress>)
      {
        if (packet.candidatePlanInvalidated)
        {
          packet.uniqueChecked = {};
          return;
        }
      }
      const bool packetContextMatches =
        (packet.dataEpoch == 0 || packet.dataEpoch == epoch)
        && (packet.candidatePlanGeneration <= 0
            || packet.candidatePlanGeneration == generation);
      if (!packetContextMatches)
      {
        packet.uniqueChecked = {};
        return;
      }
      // The operation-owned summary is the only source allowed to advance
      // this field. Clear any copied slot-local value before conditionally
      // publishing the matching committed snapshot below.
      packet.uniqueChecked = {};
      if (value)
      {
        packet.directoriesCompleted = value->directoriesCompleted;
        packet.directoriesPending = value->directoriesPending;
        packet.directoriesSnapshotAuthoritative = true;
        packet.durableBreakdownRevision = revision;
        QVector<ScanScopeProgress> scopes;
        scopes.reserve(value->scopes.size());
        for (const auto& source : value->scopes)
        {
          ScanScopeProgress scope;
          scope.ordinal = source.ordinal;
          scope.locator = source.locator;
          scope.enabled = source.enabled;
          scope.journalSupported = source.journalSupported;
          scope.volumeState = source.volumeState;
          scope.directoriesCompleted = source.directoriesCompleted;
          scope.directoriesPending = source.directoriesPending;
          scope.directoriesRejected = source.directoriesRejected;
          scope.activeIssues = source.activeIssues;
          scope.volumeDeferred = source.volumeDeferred;
          scope.deferralReason = source.deferralReason;
          scope.filesProcessed = committedFilesByScope.value(source.ordinal);
          scope.filesPending = source.filesPending;
          scope.filesDeferred = source.filesDeferred;
          scopes.push_back(std::move(scope));
        }
        packet.scopeProgress = std::move(scopes);
        QVector<ScanVolumeProgress> volumes;
        volumes.reserve(value->volumes.size());
        for (const auto& source : value->volumes)
        {
          const auto existing = std::find_if(packet.volumeProgress.cbegin(), packet.volumeProgress.cend(),
            [&](const auto& item) { return item.volumeKey == source.volumeKey; });
          ScanVolumeProgress volume = existing != packet.volumeProgress.cend()
            ? *existing : ScanVolumeProgress{};
          volume.volumeKey = source.volumeKey;
          volume.sampleLocator = source.sampleLocator;
          volume.includedScopeCount = source.includedScopeCount;
          volume.journalSupported = source.journalSupported;
          volume.state = source.state;
          volume.cursorUsn = source.cursorUsn;
          volume.fenceUsn = source.fenceUsn;
          volume.directoriesCompleted = source.directoriesCompleted;
          volume.directoriesPending = source.directoriesPending;
          volume.directoriesRejected = source.directoriesRejected;
          volume.activeIssues = source.activeIssues;
          volume.changesProcessed = source.changesProcessed;
          volume.changesPending = source.changesPending;
          volume.filesProcessed = source.filesProcessed;
          volume.filesPending = source.filesPending;
          volume.filesDeferred = source.filesDeferred;
          volume.deferred = source.deferred;
          volume.deferralReason = source.deferralReason;
          volume.deferredMs = source.deferredMs;
          volumes.push_back(std::move(volume));
        }
        packet.volumeProgress = std::move(volumes);
      }
      if (uniqueChecked.authoritative
          && (packet.dataEpoch == 0 || packet.dataEpoch == epoch)
          && (packet.candidatePlanGeneration <= 0
              || packet.candidatePlanGeneration == generation))
      {
        packet.uniqueChecked = uniqueChecked;
        packet.uniqueChecked.provisionalCount = uniqueProgress.snapshot().provisionalCount;
      }
    }
  };
  std::shared_ptr<DurableBreakdown> durableBreakdown = std::make_shared<DurableBreakdown>();
  struct RetiredPreparedSlot;
  // The rolling coordinator owns at most one successor beyond the currently
  // admitted Prepared slot.  It is intentionally separate from the slot's
  // incoming commit gate: the slot that creates this resource publishes it
  // here only after its predecessor Head has committed, and the outer
  // operation consumes it only when that Prepared slot is promoted.
  struct RollingPreparedHandoff final
  {
    struct QueuedSlot final
    {
      std::shared_ptr<OperationResources> resources;
      // The future belongs to the predecessor OperationResources because
      // that object launched runPipelineSlot for `resources`.  Keeping it in
      // the handoff avoids accidentally adopting the successor's (initially
      // empty) outgoing future.
      std::shared_future<ScanResult> future;
      std::shared_future<void> readinessWatchdog;
      qint64 runId = 0;
      qint64 sequence = 0;
      qint64 readinessDeadlineMs = 0;
      qint64 reservedCandidates = 0;
      qint64 targetCandidates = 0;
      std::shared_ptr<RetiredPreparedSlot> retired;
    };

    mutable std::mutex mutex;
    std::shared_ptr<QueuedSlot> queued;
  };

  struct RollingTelemetryBase final
  {
    mutable std::mutex mutex;
    ScanResult value;
  };

  // Every rolling slot forwards through one operation-owned sink.  A
  // Prepared successor must not capture the predecessor's already-adjusted
  // callback: doing so nests the per-take counters again for slot 3 and later
  // successors.  The outer operation replaces this callback at each bounded
  // take while the slot callbacks only copy and invoke the current sink.
  struct RollingProgressSink final
  {
    mutable std::mutex mutex;
    std::function<void(const ScanProgress&)> callback;
    std::function<void(const ScanProgress&)> finalCallback;
    std::shared_ptr<scan_internal::RollingOperationCoordinator> coordinator;
    std::function<qint64()> clock;
    std::weak_ptr<ScanControl> control;
    std::shared_ptr<DurableBreakdown> durableBreakdown;
    QString operationId;
    quint64 dataEpoch = 0;
    std::optional<ScanProgress> latestFinalProgress;
    std::optional<ScanProgress> pendingFinalProgress;
    bool finalPublicationActive = false;
    qint64 forwardedSessionId = 0;
    quint64 forwardedAuthorizationEpoch = 0;
    int forwardedCandidatePlanGeneration = 0;
    quint64 lastForwardedDiscoveryRevision = 0;
    qint64 lastForwardedDiscoveryPublicationMs = 0;
    int invalidatedPlanGeneration = -1;

    void refreshExactPlanEta(ScanProgress& packet) const;

    void drainFinalPublications();

    void publishFinal(ScanProgress packet);

    bool publishDiscoveryOverlay(
      const qint64 session,
      const quint64 epoch,
      const int generation,
      const quint64 revision,
      const qint64 nowMs,
      const qint64 discovered,
      const QString& directory,
      const qint64 directoryEntries,
      const qint64 directoryFiles,
      const qint64 exactCount = -1,
      const qint64 provisionalCount = -1);
  };

  // Discovery continues to be owned by the operation while a recursive
  // Prepared chain is promoted.  The producer mailbox is deliberately tiny;
  // fold every serviced quantum into this bounded summary instead of retaining
  // an unbounded list of per-path events or borrowing a foreground slot's
  // stack-local reducer.
  struct ForwardedDiscoveryState final
  {
    mutable std::mutex mutex;
    qint64 sessionId = 0;
    quint64 authorizationEpoch = 0;
    int candidatePlanGeneration = 0;
    QByteArray configurationDigest;
    qint64 discoveredCandidates = 0;
    QString currentDirectory;
    qint64 currentDirectoryEntries = 0;
    qint64 currentDirectoryFiles = 0;
    qint64 skippedDirectories = 0;
    qint64 skippedInvalidEntries = 0;
    QSet<int> touchedScopes;
    bool durableMutation = false;
    bool partialAttention = false;
    bool frontierDrained = false;
    int frontierClosedGeneration = 0;
    qint64 exactCandidateCount = -1;
    // Durable count reported by an open fence whose only remaining frontier
    // is traversal retries; -1 when no such estimate is current.
    qint64 provisionalCandidateCount = -1;
    bool nativeWait = false;
    bool cancelled = false;
    bool storageBlocked = false;
    bool recoverLeases = false;
    QString error;
    QString storageMessage;
    quint64 revision = 0;

    void bindContext(const qint64 session, const quint64 epoch, const int generation,
                     const QByteArray& digest);

    void resetPlan(const int generation);

    [[nodiscard]] bool terminal() const noexcept;

    [[nodiscard]] bool needsForegroundFence() const noexcept;

    [[nodiscard]] bool discoveryClosed() const noexcept;

    void acknowledgeFrontierClosed(const int generation) noexcept;
  };

  // One operation-owned root/plan ticket, independent of the two validation
  // slots. It retains no slot callbacks or stack references and never leases
  // files. Native root proofs are bounded; SQLite still has one writer.
  struct CandidatePlanFenceTicket final
  {
    struct Result final
    {
      qint64 sessionId = 0;
      dedup::DiscoveryCandidatePlanIdentity identity;
      std::optional<dedup::DiscoveryProgress> plan;
      QString error;
    };
    // Several recursive rolling slots may service the same operation-owned
    // ticket. Serialize admission/receipt/retry state, not its native work.
    std::mutex mutex;
    bool retiring = false;
    std::shared_future<Result> future;
    std::stop_source stopSource;
    qint64 attemptedSessionId = 0;
    quint64 attemptedEpoch = 0;
    int attemptedGeneration = 0;
    scan_internal::SteadyClock::time_point retryNotBefore{};
    std::chrono::milliseconds retryDelay{250};
    // executeScheduledUsn joins/cancels per group; never the scheduler-wide default group 0.
    dedup::WorkScheduler::TaskGroupId taskGroupId = scan_internal::allocateScanTaskGroupId();

    void requestStop() noexcept;

    void stopAndJoin() noexcept;
  };

  // Discovery owns this actor for the entire operation, not for a rolling
  // validation slot. Its one future serializes journal pages through the
  // existing writer; neither Head nor Prepared waits for its native reads.
  struct JournalMaterializer final
  {
    std::mutex mutex;
    bool retiring = false;
    std::shared_future<scan_internal::JournalPlanMaterializationResult> future;
    std::stop_source stopSource;
    qint64 sessionId = 0;
    dedup::DiscoveryCandidatePlanIdentity identity;
    scan_internal::SteadyClock::time_point retryNotBefore{};

    [[nodiscard]] scan_internal::JournalPlanMaterializationResult service(
      scan_internal::JournalPlanMaterializationInputs inputs);

    void requestStop() noexcept;

    void stopAndJoin() noexcept;
  };

  struct RetiredPreparedSlot final
  {
    qint64 runId = 0;
    std::shared_ptr<OperationResources> resources;
    std::shared_future<ScanResult> future;
    std::shared_future<void> readinessWatchdog;
    // Cleanup of an empty reserved run is deliberately decoupled from the
    // Head publication path.  Once the Prepared future has returned, the
    // cleanup can still be queued on the sole writer while Head publishes its
    // own boundary.  Keep the shared future here so successor admission never
    // submits a duplicate DELETE and terminal teardown can drain the same
    // operation instead of racing it.
    std::shared_future<QString> cleanupFuture;
    qint64 sequence = 0;
  };

  std::shared_ptr<const dedup::ScopeAuthorizationSnapshot> authorizationSnapshot;
  std::shared_ptr<DbWriteCoordinator> writeCoordinator;
  std::shared_ptr<dedup::WorkScheduler> workScheduler;
  // Each rolling slot owns a scheduler task group.  Group ids are deliberately
  // independent from durable run ids because a Prepared slot is reserved
  // before its database run is published and multiple operations may share a
  // scheduler during tests or controlled shutdown.
  dedup::WorkScheduler::TaskGroupId schedulerTaskGroupId = 0;
  std::shared_ptr<const dedup::ScanVolumePlan> scanVolumePlan;
  std::shared_ptr<scan_internal::RollingOperationCoordinator> rollingCoordinator;
  bool staleSpoolsScavenged = false;
  bool stagedRunsResumed = false;
  bool schedulerConfigured = false;
  // A durable-frontier continuation is one user operation, not a new scan.
  // Retain the journal J0 probes and compatible session handle so every
  // bounded rolling slot does not re-query every configured volume and recover
  // the whole session before dispatching the next batch.
  bool journalBootstrapComplete = false;
  bool journalFastPathAvailable = false;
  QVector<scan_internal::ScanJournalBaseline> journalBaselines;
  // Head resolves at most one nonempty journal page per take. Rotate the
  // first physical-volume lane so bounded publication cannot starve peers.
  qsizetype nextJournalVolumeIndex = 0;
  QSet<QByteArray> journalFallbackVolumeKeys;
  QHash<QByteArray, QString> journalFallbackReasons;
  // A directory rename may be safely re-enumerated only for a proven
  // subtree.  Keep that volume marker for the lifetime of the foreground
  // operation so a later bounded continuation does not retire unrelated
  // siblings with a whole-scope stale-row sweep.
  QSet<QByteArray> localizedJournalFallbackVolumeKeys;
  bool durableSessionOpened = false;
  // Unlike DurableSessionStart::created, this survives the descriptor refresh
  // performed by each bounded in-process continuation.
  bool durableSessionCreatedInOperation = false;
  // Stale-row retirement must use the first run of the foreground operation,
  // not the first run of each bounded durable continuation. Otherwise the
  // final take deletes rows committed by its already-successful predecessors.
  qint64 firstRunIdInOperation = 0;
  scan_internal::DurableSessionStart durableSession;
  // A successfully queued partial-persistence bootstrap already owns the
  // atomic lease return for this session. Operation retirement must not wait
  // behind that asynchronous owner before reporting scan cancellation.
  qint64 partialPersistenceLeaseOwnerSessionId = 0;
  // A Head pass that exits abnormally while a Prepared successor is still
  // alive must defer whole-session directory-lease recovery until operation
  // retirement has settled that successor. Keep the immutable session id even
  // when the producer has already dropped its last directory pointer; an
  // empty producer snapshot is not proof that the session has no lease.
  qint64 deferredDurableLeaseRecoverySessionId = 0;
  bool deferredVolumesRetried = false;
  bool excludedWorkRepaired = false;
  // The durable contract contains reachable roots only. Keep user-facing
  // coverage incomplete when an enabled root could not be authorized.
  std::shared_ptr<std::atomic_bool> configuredScopeUnavailable =
    std::make_shared<std::atomic_bool>(false);
  bool cacheValidationRequeueOperationPrepared = false;
  QHash<QString, int> cacheValidationRequeueDiscoveryScopes;
  // Shared across rolling slots: a confirmed replacement must reach fresh
  // foreground discovery before this user-visible scan can finish.
  std::shared_ptr<std::atomic_bool> cloudRediscoveryRequested =
    std::make_shared<std::atomic_bool>(false);
  // A scope whose durable directory enumeration completed in an earlier
  // bounded take remains a valid candidate-publication scope for later takes
  // that only drain its already-leased files. The proof is still revalidated
  // before every publication and removed immediately on any failed proof.
  QSet<int> completedEnumerationScopeIndices;
  // Finalization-only root proofs can be reused across bounded rolling
  // continuations in the same authorization epoch.  The authoritative
  // publication proof still revalidates applicable scopes immediately before
  // the atomic commit; this set avoids reopening every completed scope while
  // earlier bounded slots are draining.
  std::shared_ptr<const dedup::ScopeAuthorizationSnapshot>
    completedScopeLocatorRevalidationSnapshot;
  quint64 completedScopeLocatorRevalidationEpoch = 0;
  QSet<int> completedScopeLocatorRevalidated;
  // Table-swap publication test hooks intentionally keep the validated rows
  // in the staging image until the final table swap.  A bounded durable
  // continuation must therefore keep using the same unfinished run; opening
  // a fresh run would strand the prior staged rows under an older run id and
  // make the final publication appear empty.
  qint64 tableSwapPublicationRunId = 0;
  qint64 durableProgressSessionId = 0;
  int durableProgressGeneration = 0;
  std::optional<dedup::DiscoveryProgress> durableProgressCache;
  quint64 durableProgressCommittedAppendSequence = 0;
  // The durable candidate rows completed before this user-visible operation
  // started. Keep this immutable for a plan generation while bounded Head /
  // Prepared takes advance the cached progress snapshot; otherwise a later
  // take would turn its own commits into a second baseline on resume.
  qint64 processedBaseline = 0;
  int processedBaselineGeneration = 0;
  bool processedBaselineKnown = false;
  // Operation-local work already represented by the outer continuation
  // accumulator before the current slot starts.  When a journal/fallback
  // boundary installs a new plan generation, the durable progress snapshot
  // includes that earlier work; subtracting this value keeps the new
  // generation baseline from counting it twice in the UI.
  qint64 processedBeforeCurrentPass = 0;
  // Adaptive rolling-pipeline state. A successor run keeps the target that was
  // reserved for it even when a later Head commit changes the next target.
  // It is marked partial only after the preceding Head transaction commits.
  // That makes crash recovery deterministic without exposing successor rows.
  qint64 preparedRunId = 0;
  qint64 rollingHeadSlotSequence = 0;
  qint64 rollingPreparedSlotSequence = 0;
  QString rollingHeadSlotState;
  QString rollingPreparedSlotState;
  qint64 rollingActiveCandidates = 0;
  qint64 rollingPreparedCandidates = 0;
  qint64 rollingSealedCandidates = 0;
  qint64 rollingValidatedUncommitted = 0;
  qint64 rollingWriterQueueDelayMs = 0;
  int rollingConsecutiveWriterBacklogSamples = 0;
  qint64 rollingStageWriteDurationMs = 0;
  qint64 rollingCommitDurationMs = 0;
  qint64 rollingCommitOverlapMs = 0;
  qint64 rollingValidatorIdleMs = 0;
  bool rollingCommitMetricsValid = false;
  qint64 rollingLastCompletedHeadSlotSequence = 0;
  qint64 rollingAdaptiveTargetCandidates = 4'096;
  qint64 rollingHeadReservedCandidates = 0;
  qint64 rollingPreparedReservedCandidates = 0;
  // A Prepared resource object represents the successor of an already
  // reserved Head slot. Keep that Head reservation separately from the
  // current slot fields above so replay admission can size the durable active
  // queue for both bounded slots without mistaking the successor target for
  // the preceding Head target.
  qint64 rollingPrecedingHeadReservedCandidates = 0;
  double rollingCommittedFilesPerSecond = 0.0;
  qint64 rollingPredictedWalBytes = 0;
  qint64 rollingPredictedCandidateMemoryBytes = 0;
  // Exact bounded admission estimate (Pending + Leased, excluding private
  // spool/deferred work) captured at the latest durable lease boundary.  A
  // zero value means no estimate has been obtained and must not be treated as
  // proof that an 8K trial is ready.
  qint64 rollingQueueReadyCandidates = 0;
  bool rollingQueueReadyKnown = false;
  QString rollingAdaptiveDecisionReason;
  qint64 rollingReservedTargetCandidates = 0;
  RollingAdaptivePolicyState rollingAdaptivePolicy;
  qint64 rollingObservedP95WalBytesPerRow = 0;
  int rollingWalSampleCount = 0;
  qint64 rollingLastCommittedWalBytesPerRow = 0;
  // A slot-local sample is merged into the operation only when its durable
  // commit crossed a representative rolling boundary.  Prepared inherits the
  // accumulated operation samples, but never inherits this one-shot marker.
  bool rollingLastCommittedWalSampleRepresentative = false;
  qint64 rollingPreviousWalBytes = -1;
  QVector<qint64> rollingWalBytesPerRowSamples;
    qint64 rollingObservedP95CandidateBytes = 0;
    qint64 rollingLastCandidateP95Bytes = 0;
    QVector<qint64> rollingCandidateBytesSamples;
    // Sequence of the slot whose adaptive decision is represented by the
    // policy/history above.  A Prepared slot that is cancelled or times out
    // before its own commit retains the predecessor sequence and must never
    // overwrite a newer Head policy when it is reaped.
    qint64 rollingAdaptivePolicySourceSequence = 0;
    bool rollingLastResourceAdmissionAllowed = true;
  // This is scoped to the currently owned slot.  The operation-level flag
  // above summarizes the latest decision, but a Prepared successor's
  // admission outcome must never overwrite the Head's result.
  bool rollingSlotResourceAdmissionAllowed = true;
  bool rollingSlowVolumePressure = false;
  double rollingMetadataThroughputReference = 0.0;
  qint64 rollingSlotStartedMs = 0;
  int rollingHealthyCommittedSlots = 0;
  // This is changed by the predecessor Head after its atomic publication and
  // read by the Prepared worker at its next bounded commit boundary.  It must
  // be atomic: the worker may be validating while the Head publishes.
  std::atomic_bool rollingSuccessorReservationEnabled = true;
  bool deferRollingTailCommit = false;
  std::shared_ptr<scan_internal::RollingSlotCommitGate> rollingCommitGate;
  // Optional memory admission for the extra Prepared stage backlog.  The
  // permit is shared with any released writer callable so cancellation
  // cannot make the bytes look available while that callable still owns its
  // records.
  std::shared_ptr<scan_internal::PreparedStageBufferBudget> preparedStageBufferBudget;
  // A failed Prepared exact-prefix return is retained independently from the
  // slot future.  Outer retirement retries this state only after the future
  // has settled, so Head never performs a whole-session reset while Prepared
  // still owns file leases.
  std::shared_ptr<scan_internal::PreparedLeaseRecoveryState> preparedLeaseRecovery;
  std::shared_ptr<OperationResources> rollingPreparedResources;
  // Shared by every bounded slot in this operation.  The active slot may
  // publish one queued successor after its predecessor Head is durable; no
  // slot may publish another successor while this value is occupied.
  std::shared_ptr<RollingPreparedHandoff> rollingPreparedHandoff;
  std::shared_ptr<std::atomic_bool> rollingTelemetrySuppressed;
  std::shared_ptr<RollingTelemetryBase> rollingTelemetryBase;
  std::shared_ptr<RollingProgressSink> rollingProgressSink;
  // A Prepared slot owns its own rolling telemetry while it validates and
  // publishes.  Once its future is settled, its completed Head sample can be
  // adopted by the operation owner.  Keep the sequence monotonic so a late
  // reaping path can never replace a newer Head sample with an older one.
  void mergeCompletedCommitMetrics(const OperationResources& completed) noexcept;
  void adoptRollingAdaptivePolicy(const OperationResources& completed) noexcept;
  void releaseSuccessorAdmission();
  // A shared future keeps the worker-owned async state alive without making
  // std::future's destructor join on the Head/operation thread.  The future
  // is still reaped at the next pass boundary (or the operation guard) before
  // another Prepared successor is admitted.
  std::shared_future<ScanResult> rollingPreparedFuture;
  // The readiness deadline is monitored independently of the Head slot.  The
  // watchdog only touches the slot gate, so a slow Prepared setup can be
  // retired after its deadline without making Head wait before publication.
  std::shared_future<void> rollingPreparedReadinessWatchdog;
  qint64 rollingPreparedReadinessDeadlineMs = 0;
  std::shared_ptr<RetiredPreparedSlot> rollingRetiredPrepared;
  std::optional<ScanResult> completedPreparedResult;
  qint64 completedPreparedRunId = 0;
  qint64 completedPreparedSlotSequence = 0;
  qint64 completedPreparedReservedCandidates = 0;
  bool rollingTerminalFinalizationPending = false;
  // The durable producer, rather than an individual rolling slot, owns the
  // native continuation and its bounded event mailbox.  Slots retain only a
  // shared producer handle and never borrow its stack state.
  std::shared_ptr<scan_internal::DurableDiscoveryProducer> durableDiscoveryProducer;
  std::shared_ptr<scan_internal::SuccessfulFilePrunePump> successfulFilePruner;
  std::shared_ptr<ForwardedDiscoveryState> forwardedDiscovery =
    std::make_shared<ForwardedDiscoveryState>();
  std::shared_ptr<CandidatePlanFenceTicket> candidatePlanFence =
    std::make_shared<CandidatePlanFenceTicket>();
  std::shared_ptr<JournalMaterializer> journalMaterializer =
    std::make_shared<JournalMaterializer>();
  std::shared_ptr<scan_internal::DurableDiscoveryHandleAdmissionGate> durableDiscoveryHandleGate;
  // Shared by the foreground Head and every Prepared successor in this
  // operation.  It serializes pause acknowledgement with already-admitted
  // Prepared telemetry without serializing native validation or SQLite work.
  std::shared_ptr<scan_internal::PreparedProgressPublicationFence> preparedProgressPublicationFence =
    std::make_shared<scan_internal::PreparedProgressPublicationFence>();
};


#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace scan_internal {

[[nodiscard]] QString scopeRevalidationFailureDetails(
  const dedup::AuthorizedScope& scope, const dedup::BoundedScopeRevalidationResult& result);

[[nodiscard]] dedup::BoundedScopeRevalidationResult revalidateScanScope(
  dedup::ScopeAuthorizationOptions options,
  const std::shared_ptr<const dedup::ScopeAuthorizationSnapshot>& snapshot,
  qsizetype scopeIndex,
  QStringView phase);

struct CachedFileEntry
{
  bool exists = false;
  QByteArray hash;
  qint64 sizeBytes = 0;
  int width = -1;
  int height = -1;
  qint64 createdMs = 0;
  qint64 modifiedMs = 0;
  dedup::MediaType mediaType = dedup::MediaType::Photo;
  dedup::PhysicalFileIdentity identity;
  bool identityValid = false;
};

struct CandidateValidationTask
{
  HashTask task;
  CachedFileEntry cached;
  // Release the candidate-admission marker after all native leases below.
  // This keeps the shared gate's active count aligned with the full lease
  // lifetime, including the brief destruction window at task handoff.
  std::shared_ptr<DurableDiscoveryCandidateReservation> candidateAdmissionToken;
  dedup::OperationHandleBudget::Lease handleReservation;
  dedup::WorkScheduler::DescriptorLease hashHeadroom;
  bool identityValid = false;
  bool parentIdentityValid = false;
};

struct ValidatedCandidate final
{
  HashTask task;
  CachedFileEntry cached;
  bool unchangedAndReusable = false;
  // Keep this before every native holder so the admission marker is released
  // only after the authorized path and revalidation lease are gone.
  std::shared_ptr<DurableDiscoveryCandidateReservation> candidateAdmissionToken;
  std::optional<dedup::AuthorizedPath> authorizedPath;
  dedup::OperationHandleBudget::Lease revalidationHeadroom;
  dedup::WorkScheduler::DescriptorLease hashHeadroom;
};

enum class CandidateValidationStatus : std::uint8_t
{
  Valid,
  Unreadable,
  Cancelled,
  AuthorizationInvalidated,
  Error,
};

struct CandidateValidationResult
{
  std::optional<dedup::CloudFileWorkerResult> cloudResult;
  CandidateValidationStatus status = CandidateValidationStatus::Cancelled;
  HashTask task;
  std::shared_ptr<ValidatedCandidate> validated;
  QString errorMessage;
  // Set only after this candidate crosses the metadata-native validation
  // boundary.  A queued cancellation has no native start and therefore must
  // not be counted as a retired native candidate.
  bool nativeValidationStarted = false;
};

// Candidate validation is intentionally split into a small number of
// observable stages.  These counters are local to one pipeline slot and are
// published only as diagnostics, so a slow native operation on one slot
// cannot contaminate another scan operation's adaptive policy.
struct CandidateValidationStageMetrics final
{
  static void addSaturated(std::atomic<qint64>& target, const qint64 value) noexcept
  {
    if (value <= 0)
    {
      return;
    }
    qint64 observed = target.load(std::memory_order_relaxed);
    while (true)
    {
      const qint64 next =
        value > std::numeric_limits<qint64>::max() - observed
          ? std::numeric_limits<qint64>::max()
          : observed + value;
      if (target.compare_exchange_weak(
            observed, next, std::memory_order_relaxed, std::memory_order_relaxed))
      {
        return;
      }
    }
  }

  struct Timing final
  {
    std::atomic<qint64> totalMs{0};
    std::atomic<qint64> samples{0};
    std::atomic<qint64> maximumMs{0};
  };

  static void record(Timing& target, const qint64 elapsedMs) noexcept
  {
    const qint64 boundedElapsedMs = qMax<qint64>(0, elapsedMs);
    addSaturated(target.totalMs, boundedElapsedMs);
    addSaturated(target.samples, 1);
    qint64 observedMaximum = target.maximumMs.load(std::memory_order_relaxed);
    while (
      observedMaximum < boundedElapsedMs
      && !target.maximumMs.compare_exchange_weak(
        observedMaximum,
        boundedElapsedMs,
        std::memory_order_relaxed,
        std::memory_order_relaxed))
    {
    }
  }

  // Keep total, sample count, and maximum for every stage.  The count and
  // maximum are important on a reuse-heavy scan: a large total can otherwise
  // be mistaken for one slow outlier, while many sub-millisecond operations
  // disappear entirely when only integer milliseconds are retained.
  Timing schedulerQueueWait;
  Timing rootProof;
  Timing authorizedOpen;
  Timing identityRevalidation;
  Timing cacheLookup;
};

// A proof owns native directory handles and an exact handle-budget lease.
// Keep this cache bounded by both entry count and retained handles.  Entries
// are shared so an eviction cannot invalidate a proof currently being used by
// another validation worker; the next worker simply falls back to a full
// anchored open when the proof no longer matches.
class ParentDirectoryProofCache final
{
public:
  struct Snapshot final
  {
    qint64 hits = 0;
    qint64 misses = 0;
    qint64 evictions = 0;
    qint64 fallbacks = 0;
    qsizetype entries = 0;
    qsizetype retainedHandles = 0;
  };

  explicit ParentDirectoryProofCache(const qsizetype budgetLimit) noexcept
    : m_handleLimit(qMax<qsizetype>(0, qMin<qsizetype>(256, budgetLimit / 4)))
  {}

  [[nodiscard]] static QString key(
    const qsizetype scopeIndex, const std::filesystem::path& relativeDirectory)
  {
    QString relative;
#ifdef Q_OS_WIN
    relative = QString::fromStdWString(relativeDirectory.native());
#else
    relative = QString::fromStdString(relativeDirectory.native());
#endif
    return QString::number(scopeIndex) + QLatin1Char('\0') + relative;
  }

  [[nodiscard]] std::shared_ptr<dedup::AuthorizedDirectoryProof> find(
    const qsizetype scopeIndex, const std::filesystem::path& relativeDirectory)
  {
    const QString cacheKey = key(scopeIndex, relativeDirectory);
    QMutexLocker locker(&m_mutex);
    const auto entry = m_entries.find(cacheKey);
    if (entry == m_entries.end())
    {
      ++m_misses;
      return {};
    }
    entry->lastUse = ++m_useSequence;
    ++m_hits;
    return entry->proof;
  }

  void insert(
    const qsizetype scopeIndex,
    const std::filesystem::path& relativeDirectory,
    std::shared_ptr<dedup::AuthorizedDirectoryProof> proof)
  {
    if (!proof || m_handleLimit <= 0)
    {
      return;
    }
    const QString cacheKey = key(scopeIndex, relativeDirectory);
    const qsizetype proofHandles = proof->retainedHandleReservation();
    if (proofHandles <= 0 || proofHandles > m_handleLimit)
    {
      return;
    }
    QMutexLocker locker(&m_mutex);
    if (m_entries.contains(cacheKey))
    {
      return;
    }
    while (
      !m_entries.isEmpty()
      && (m_entries.size() >= 256
          || m_liveRetainedHandles->load(std::memory_order_acquire)
               > m_handleLimit - proofHandles))
    {
      evictLeastRecentlyUsedLocked();
    }
    if (
      m_liveRetainedHandles->load(std::memory_order_acquire)
      > m_handleLimit - proofHandles)
    {
      return;
    }
    auto tracked = std::make_shared<TrackedProof>(
      std::move(proof), m_liveRetainedHandles, proofHandles);
    std::shared_ptr<dedup::AuthorizedDirectoryProof> aliasedProof(
      tracked, tracked->proof.get());
    m_entries.insert(cacheKey, Entry{std::move(aliasedProof), ++m_useSequence});
  }

  void evict(
    const qsizetype scopeIndex,
    const std::filesystem::path& relativeDirectory,
    const std::shared_ptr<dedup::AuthorizedDirectoryProof>& expected = {})
  {
    const QString cacheKey = key(scopeIndex, relativeDirectory);
    QMutexLocker locker(&m_mutex);
    const auto entry = m_entries.find(cacheKey);
    if (entry == m_entries.end() || (expected && entry->proof != expected))
    {
      return;
    }
    m_entries.erase(entry);
    ++m_evictions;
  }

  void noteFallback() noexcept
  {
    QMutexLocker locker(&m_mutex);
    ++m_fallbacks;
  }

  void clear() noexcept
  {
    QMutexLocker locker(&m_mutex);
    m_entries.clear();
  }

  [[nodiscard]] Snapshot snapshot() const noexcept
  {
    QMutexLocker locker(&m_mutex);
    return Snapshot{
      .hits = m_hits,
      .misses = m_misses,
      .evictions = m_evictions,
      .fallbacks = m_fallbacks,
      .entries = m_entries.size(),
      .retainedHandles = m_liveRetainedHandles->load(std::memory_order_acquire)};
  }

private:
  struct TrackedProof final
  {
    TrackedProof(
      std::shared_ptr<dedup::AuthorizedDirectoryProof> proofValue,
      std::shared_ptr<std::atomic<qsizetype>> liveRetainedHandlesValue,
      const qsizetype handlesValue) noexcept
      : proof(std::move(proofValue)),
        liveRetainedHandles(std::move(liveRetainedHandlesValue)),
        handles(handlesValue)
    {
      liveRetainedHandles->fetch_add(handles, std::memory_order_release);
    }

    ~TrackedProof() noexcept
    {
      liveRetainedHandles->fetch_sub(handles, std::memory_order_release);
    }

    std::shared_ptr<dedup::AuthorizedDirectoryProof> proof;
    std::shared_ptr<std::atomic<qsizetype>> liveRetainedHandles;
    qsizetype handles = 0;
  };

  struct Entry final
  {
    std::shared_ptr<dedup::AuthorizedDirectoryProof> proof;
    quint64 lastUse = 0;
  };

  void evictLeastRecentlyUsedLocked() noexcept
  {
    auto oldest = m_entries.end();
    for (auto it = m_entries.begin(); it != m_entries.end(); ++it)
    {
      if (oldest == m_entries.end() || it->lastUse < oldest->lastUse)
      {
        oldest = it;
      }
    }
    if (oldest == m_entries.end())
    {
      return;
    }
    m_entries.erase(oldest);
    ++m_evictions;
  }

  const qsizetype m_handleLimit = 0;
  mutable QMutex m_mutex;
  QHash<QString, Entry> m_entries;
  // Cache eviction removes discoverability, not ownership: a validation
  // worker may still hold an aliasing shared pointer to the proof.  Keep the
  // live-handle count in the proof's control block so capacity and diagnostics
  // remain accurate until the final borrower releases it.
  std::shared_ptr<std::atomic<qsizetype>> m_liveRetainedHandles =
    std::make_shared<std::atomic<qsizetype>>(0);
  quint64 m_useSequence = 0;
  qint64 m_hits = 0;
  qint64 m_misses = 0;
  qint64 m_evictions = 0;
  qint64 m_fallbacks = 0;
};

class CandidateNativeCancellation final
{
public:
  CandidateNativeCancellation() = default;
  ~CandidateNativeCancellation() noexcept
  {
    detachCurrentWorker();
  }

  CandidateNativeCancellation(const CandidateNativeCancellation&) = delete;
  CandidateNativeCancellation& operator=(const CandidateNativeCancellation&) = delete;

  void attachCurrentWorker() noexcept
  {
    m_startedNanoseconds.store(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
        SteadyClock::now().time_since_epoch())
        .count(),
      std::memory_order_release);
#ifdef Q_OS_WIN
    HANDLE duplicated = nullptr;
    if (
      DuplicateHandle(
        GetCurrentProcess(),
        GetCurrentThread(),
        GetCurrentProcess(),
        &duplicated,
        0,
        FALSE,
        DUPLICATE_SAME_ACCESS)
      == FALSE)
    {
      return;
    }
    const std::scoped_lock lock(m_mutex);
    if (m_workerHandle != nullptr)
    {
      CloseHandle(m_workerHandle);
    }
    m_workerHandle = duplicated;
    if (m_cancellationRequested.load(std::memory_order_acquire))
    {
      static_cast<void>(CancelSynchronousIo(m_workerHandle));
    }
#endif
  }

  void detachCurrentWorker() noexcept
  {
#ifdef Q_OS_WIN
    const std::scoped_lock lock(m_mutex);
    if (m_workerHandle != nullptr)
    {
      CloseHandle(m_workerHandle);
      m_workerHandle = nullptr;
    }
#endif
    m_startedNanoseconds.store(0, std::memory_order_release);
  }

  void requestCancellation() noexcept
  {
    m_cancellationRequested.store(true, std::memory_order_release);
#ifdef Q_OS_WIN
    const std::scoped_lock lock(m_mutex);
    if (m_workerHandle != nullptr)
    {
      static_cast<void>(CancelSynchronousIo(m_workerHandle));
    }
#endif
  }

  [[nodiscard]] bool cancellationRequested() const noexcept
  {
    return m_cancellationRequested.load(std::memory_order_acquire);
  }

  [[nodiscard]] std::chrono::nanoseconds runningFor() const noexcept
  {
    const std::int64_t started = m_startedNanoseconds.load(std::memory_order_acquire);
    if (started <= 0)
    {
      return std::chrono::nanoseconds::zero();
    }
    const std::int64_t now =
      std::chrono::duration_cast<std::chrono::nanoseconds>(
        SteadyClock::now().time_since_epoch())
        .count();
    return std::chrono::nanoseconds(qMax<std::int64_t>(0, now - started));
  }

private:
  std::atomic_bool m_cancellationRequested = false;
  std::atomic<std::int64_t> m_startedNanoseconds = 0;
#ifdef Q_OS_WIN
  mutable std::mutex m_mutex;
  HANDLE m_workerHandle = nullptr;
#endif
};

struct InFlightCandidateValidation
{
  bool cloudBacked = false;
  qsizetype deviceSlot = -1;
  int scopeIndex = -1;
  qint64 durableJobId = 0;
  QByteArray volumeKey;
  std::shared_ptr<CandidateNativeCancellation> nativeCancellation;
  QFuture<CandidateValidationResult> future;
};

// Candidate validation and hashing complete on WorkScheduler workers. A shared pulse lets the
// coordinator wait for whichever future finishes first without sleeping for a fixed polling
// interval after every file. The bounded timeout remains a cancellation/shutdown backstop.
class ScanCompletionPulse final
{
public:
  [[nodiscard]] std::uint64_t generation() const noexcept
  {
    return m_generation.load(std::memory_order_acquire);
  }

  void signal()
  {
    const QMutexLocker locker(&m_mutex);
    m_generation.fetch_add(1U, std::memory_order_release);
    m_condition.wakeAll();
  }

  void waitForChange(
    const std::uint64_t observedGeneration, const unsigned long timeoutMs = 2)
  {
    QMutexLocker locker(&m_mutex);
    if (m_generation.load(std::memory_order_acquire) == observedGeneration)
    {
      static_cast<void>(m_condition.wait(&m_mutex, timeoutMs));
    }
  }

private:
  std::atomic<std::uint64_t> m_generation = 0U;
  QMutex m_mutex;
  QWaitCondition m_condition;
};

class CandidateValidationPromiseCompletion final
{
public:
  CandidateValidationPromiseCompletion(
    HashTask task, std::shared_ptr<ScanCompletionPulse> completionPulse)
    : m_task(std::move(task)), m_completionPulse(std::move(completionPulse))
  {
    m_promise.start();
  }

  ~CandidateValidationPromiseCompletion()
  {
    CandidateValidationResult cancelled;
    cancelled.task = m_task;
    cancelled.status = CandidateValidationStatus::Cancelled;
    complete(std::move(cancelled));
  }

  [[nodiscard]] QFuture<CandidateValidationResult> future()
  {
    return m_promise.future();
  }

  void complete(CandidateValidationResult result)
  {
    if (m_completed.exchange(true, std::memory_order_acq_rel))
    {
      return;
    }
    m_promise.addResult(std::move(result));
    m_promise.finish();
    m_completionPulse->signal();
  }

private:
  HashTask m_task;
  std::shared_ptr<ScanCompletionPulse> m_completionPulse;
  QPromise<CandidateValidationResult> m_promise;
  std::atomic_bool m_completed = false;
};

struct HashResult
{
  bool valid = false;
  bool cancelled = false;
  bool contentSnapshotChanged = false;
  bool authorizationInvalidated = false;
  HashTask task;
  QByteArray hash;
  QString errorMessage;
  int width = -1;
  int height = -1;
};

// WorkScheduler may discard a queued task during cancellation. Keep the future completion in the
// task capture itself so destroying an unstarted task still publishes one cancelled result and no
// accepted hash future can remain unfinished.
class HashPromiseCompletion final
{
public:
  HashPromiseCompletion(HashTask task, std::shared_ptr<ScanCompletionPulse> completionPulse)
    : m_task(std::move(task)), m_completionPulse(std::move(completionPulse))
  {
    m_promise.start();
  }

  ~HashPromiseCompletion()
  {
    HashResult cancelled;
    cancelled.task = m_task;
    cancelled.cancelled = true;
    complete(std::move(cancelled));
  }

  [[nodiscard]] QFuture<HashResult> future()
  {
    return m_promise.future();
  }

  void complete(HashResult result)
  {
    if (m_completed.exchange(true, std::memory_order_acq_rel))
    {
      return;
    }
    m_promise.addResult(std::move(result));
    m_promise.finish();
    m_completionPulse->signal();
  }

private:
  HashTask m_task;
  std::shared_ptr<ScanCompletionPulse> m_completionPulse;
  QPromise<HashResult> m_promise;
  std::atomic_bool m_completed = false;
};

[[nodiscard]] std::uint64_t stringStorageBytes(const QString& value) noexcept;
[[nodiscard]] std::uint64_t discoveredCandidateDescriptorBytes(
  const DiscoveredCandidate& candidate) noexcept;
[[nodiscard]] std::uint64_t replayCandidateDescriptorBytes(
  const DiscoveredCandidate& candidate, std::size_t scheduleEntryBytes) noexcept;

struct ScopeEnumerationResult
{
  int sourceScopeIndex = -1;
  int discoveredCandidates = 0;
  int skippedCloudFiles = 0;
  int skippedUnreadableFiles = 0;
  int skippedDirectories = 0;
  int skippedInvalidEntries = 0;
  QString errorMessage;
  bool completed = false;
};

class ScopePromiseCompletion final
{
public:
  ScopePromiseCompletion(
    const int scopeIndex, std::function<void(ScopeEnumerationResult)> completed)
    : m_scopeIndex(scopeIndex), m_completedCallback(std::move(completed))
  {}

  ~ScopePromiseCompletion()
  {
    ScopeEnumerationResult cancelled;
    cancelled.sourceScopeIndex = m_scopeIndex;
    complete(std::move(cancelled));
  }

  void complete(ScopeEnumerationResult result)
  {
    if (m_completed.exchange(true, std::memory_order_acq_rel))
    {
      return;
    }
    if (m_completedCallback)
    {
      m_completedCallback(std::move(result));
    }
  }

private:
  int m_scopeIndex = -1;
  std::function<void(ScopeEnumerationResult)> m_completedCallback;
  std::atomic_bool m_completed = false;
};

struct TraversalAdmissionCounters final
{
  explicit TraversalAdmissionCounters(const qsizetype deviceCount) : activeByDevice(deviceCount, 0)
  {}

  [[nodiscard]] bool
    tryReserve(const qsizetype deviceSlot, const int globalLimit, const int perDeviceLimit)
  {
    QMutexLocker locker(&mutex);
    if (
      deviceSlot < 0 || deviceSlot >= activeByDevice.size() || activeGlobal >= globalLimit
      || activeByDevice.at(deviceSlot) >= perDeviceLimit)
    {
      return false;
    }
    ++activeGlobal;
    ++activeByDevice[deviceSlot];
    return true;
  }

  void release(const qsizetype deviceSlot)
  {
    QMutexLocker locker(&mutex);
    if (activeGlobal > 0)
    {
      --activeGlobal;
    }
    if (deviceSlot >= 0 && deviceSlot < activeByDevice.size() && activeByDevice.at(deviceSlot) > 0)
    {
      --activeByDevice[deviceSlot];
    }
  }

  [[nodiscard]] int active() const
  {
    QMutexLocker locker(&mutex);
    return activeGlobal;
  }

  mutable QMutex mutex;
  QVector<int> activeByDevice;
  int activeGlobal = 0;
};

struct ScopeTraversalJob final
{
  int scopeIndex = -1;
  qsizetype deviceSlot = -1;
  QString scopePath;
  qsizetype startupHandleReservation = 0;
  ScopeEnumerationResult result;
  std::shared_ptr<ScopePromiseCompletion> completion;
  std::shared_ptr<TraversalAdmissionCounters> admissionCounters;
  dedup::WorkScheduler::DescriptorLease metadataLease;
  dedup::OperationHandleBudget::Lease startupLease;
  std::optional<dedup::NativeDirectoryWalker::AuthorizedSession> session;
  bool callbackFailed = false;
  std::atomic_bool admissionCounted = false;
  std::atomic_bool finished = false;

  void releaseAdmission() noexcept
  {
    if (
      admissionCounted.exchange(false, std::memory_order_acq_rel) && admissionCounters
      && deviceSlot >= 0)
    {
      admissionCounters->release(deviceSlot);
    }
  }

  void finishOnce(dedup::ResourceGovernor::Permit* permit = nullptr) noexcept
  {
    if (finished.exchange(true, std::memory_order_acq_rel))
    {
      return;
    }
    // Producer completion is the traversal/content-open barrier. Tear down
    // every native cursor/frontier/root handle and its exact lease first.
    session.reset();
    startupLease.release();
    metadataLease.release();
    if (permit != nullptr)
    {
      permit->release();
    }
    releaseAdmission();
    if (completion)
    {
      completion->complete(std::move(result));
    }
  }
};

inline constexpr std::uint64_t kTraversalAdmissionBytes = 8ULL * 1024ULL * 1024ULL;
inline constexpr qsizetype kAuthorizedTraversalPendingDirectories = 4096;
inline constexpr std::size_t kCleanupScheduleReplayDescriptorCount = 32;
inline constexpr std::size_t kReplayScratchControlDescriptorCount = 1;
inline constexpr std::size_t kReplayCandidateDescriptorCount = 1;
inline constexpr std::size_t kReplayHashHeadroomDescriptorCount = 1;
// Cleanup retains its 32-row numeric schedule quantum plus one scratch
// descriptor. Two candidate-owned descriptors and one active hash allow the
// minimum configuration to keep making progress without weakening 31:1 aging.
inline constexpr std::size_t kMinimumCleanupSchedulerDescriptorCount =
  kCleanupScheduleReplayDescriptorCount + kReplayScratchControlDescriptorCount
  + kReplayCandidateDescriptorCount + kReplayHashHeadroomDescriptorCount + 1;
static_assert(kMinimumCleanupSchedulerDescriptorCount == 36);
// Pending directories are identity-bound descriptors. The reservation covers
// the retained reopen root, current cursor, just-opened child, delete-on-close
// frontier spool, and two transient native metadata/reopen handles.
inline constexpr qsizetype kAuthorizedTraversalHandleReservation = 6;
inline constexpr std::uint32_t kNativeFileAttributeOffline = 0x00001000U;
inline constexpr std::uint32_t kNativeFileAttributeRecallOnOpen = 0x00040000U;
inline constexpr std::uint32_t kNativeFileAttributeRecallOnDataAccess = 0x00400000U;

[[nodiscard]] constexpr bool isCloudPlaceholderAttributes(const std::uint32_t attributes) noexcept
{
  return (attributes
          & (kNativeFileAttributeOffline | kNativeFileAttributeRecallOnOpen | kNativeFileAttributeRecallOnDataAccess))
         != 0U;
}

[[nodiscard]] std::uint64_t hashTaskDescriptorBytes(const HashTask& task);
[[nodiscard]] std::uint64_t futureHashTaskDescriptorBytes(const DiscoveredCandidate& candidate);
[[nodiscard]] std::uint64_t futureCandidateValidationDescriptorBytes(
  const DiscoveredCandidate& candidate);
[[nodiscard]] std::uint64_t candidateValidationDescriptorBytes(
  const CandidateValidationTask& task);
[[nodiscard]] qsizetype coherentHashHandleReservation(
  const dedup::ScopeAuthorizationSnapshot& snapshot,
  qsizetype scopeIndex,
  const std::filesystem::path& relativePath) noexcept;

[[nodiscard]] bool isValidMediaTypeValue(int value);
[[nodiscard]] QString completedRunWhereClause();
void bindValues(QSqlQuery& query, int* bindIndex, const QStringList& values);
void bindValues(QSqlQuery& query, int* bindIndex, const QVariantList& values);
[[nodiscard]] QString mediaWhereClause(dedup::MediaMode mode);

// Owns the execution state and lifecycle of one ScanWorker pipeline slot
// (either Foreground Head or Prepared successor).
//
// Member declaration order enforces safe reverse-order destruction:
//   1. Caller inputs/references & output ScanResult (outlive everything)
//   2. Mutexes, atomics & shared coordination primitives
//   3. Immutable config, timers, and plain slot state/bookkeeping
//   4. External service/budget handles (authorization, writer, scheduler, governor)
//   5. SQLite read connection + ScopedSqlConnection guard, spools, permits & queues
//   6. Producers, in-flight futures/tasks & stop callbacks (destroyed FIRST)
//
// In addition, run() / executePhases() arms all 10 original RAII scope guards
// in exact original phase order so every worker thread, traversal job, stop
// callback, and durable lease is explicitly joined/settled before run() returns.
class PipelineSlotRunner final
{
public:
  PipelineSlotRunner(
    const ScanRequest& requestArg,
    const std::function<void(const ScanProgress&)>& progressCallbackArg,
    const std::shared_ptr<ScanControl>& scanControlArg,
    ScanWorker::OperationResources* operationResourcesArg,
    ScanWorker::ScanPassRole roleArg,
    QString& journalCleanupErrorArg);

  ~PipelineSlotRunner();

  PipelineSlotRunner(const PipelineSlotRunner&) = delete;
  PipelineSlotRunner& operator=(const PipelineSlotRunner&) = delete;
  PipelineSlotRunner(PipelineSlotRunner&&) = delete;
  PipelineSlotRunner& operator=(PipelineSlotRunner&&) = delete;

  [[nodiscard]] ScanResult run();

private:
  using OperationResources = ScanWorker::OperationResources;
  using ScanPassRole = ScanWorker::ScanPassRole;
  using StageRecord = StagedFileRecord;
  using SchedulerStopCallback = std::stop_callback<std::function<void()>>;
  using EnumerationAppendResult = DurableDiscoveryEnumerationAppendResult;

  static constexpr int kStageWriteBatchSize = dedup::kDiscoveryFileCommitBatchSize;
  static constexpr int kCacheLookupBatchSize = 256;
  static constexpr int kEmptyDirectoryContinuationBudget = 16;
  static constexpr int kDiscoveryPrefetchDirectoryBudget = 8;
  static constexpr qsizetype kDiscoveryEnvelopeMaximumEntries = 4'096;
  static constexpr qint64 kMaximumRollingSlotCandidates = 8'192;
  static constexpr qint64 kMaximumRollingActiveCandidates = kMaximumRollingSlotCandidates * 2;
  static constexpr int kPublicationBatchSize = 512;

  struct PreparedDeferredStageBatch final
  {
    std::shared_ptr<QVector<StageRecord>> records;
    std::shared_ptr<PreparedStageBufferBudget> budget;
    qint64 retainedBytes = 0;
  };

  struct InFlightStageWrite
  {
    struct Timings final
    {
      std::atomic<qint64> writerQueueDelayMs{-1};
      std::atomic<qint64> stageWriteDurationMs{-1};
    };
    std::shared_ptr<QVector<StageRecord>> records;
    std::shared_ptr<PreparedStageBufferBudget> bufferBudget;
    qint64 retainedBytes = 0;
    std::shared_ptr<Timings> timings;
    std::future<QString> future;
  };

  struct PublicationBatchResult
  {
    int rows = 0;
    qint64 cursor = 0;
    QString errorMessage;
  };

  // --- Main execution driver & scope-guard hooks (ScanSlotRunnerFinalization.cpp) ---
  void executePhases();
  void normalizePlanTelemetryOnExit() noexcept;
  void onDurableLeaseReturnExit();
  void onJournalContinuationStateExit();
  void onUniqueSlotExit();
  void onJournalLeaseReturnExit() noexcept;
  void onPreparedLeaseRecoveryExit();
  void onCacheValidationLeaseReturnExit();
  void onSchedulerRunExit();
  void onScopeJoinExit();

  [[nodiscard]] DurableDiscoveryContinuation& currentDiscoveryContinuation() noexcept;

  // --- Phase drivers (split across Discovery, Validation, Commit, Finalization) ---
  [[nodiscard]] std::optional<ScanResult> prepareRollingAndAuthorization();
  [[nodiscard]] std::optional<ScanResult> openDatabaseAndScheduler();
  [[nodiscard]] std::optional<ScanResult> bootstrapJournalAndSession();
  [[nodiscard]] std::optional<ScanResult> prepareJournalAndFallbackRoutes();
  [[nodiscard]] std::optional<ScanResult> startScanRunAndStageContext();
  [[nodiscard]] std::optional<ScanResult> initializePipelineWorkersAndJournalIntake();
  [[nodiscard]] std::optional<ScanResult> admitRollingSlotResources();
  [[nodiscard]] std::optional<ScanResult> configureDiscoveryProducer();
  [[nodiscard]] std::optional<ScanResult> intakeDiscoveryAndLeaseBatch();
  [[nodiscard]] std::optional<ScanResult> openSpoolsAndIndexes();
  [[nodiscard]] std::optional<ScanResult> drainLegacyDiscoveryQueueAndBarrier();
  [[nodiscard]] std::optional<ScanResult> runReplayAndValidationLoop();
  [[nodiscard]] std::optional<ScanResult> settlePostReplayCommitsAndDeferrals();
  [[nodiscard]] ScanResult finalizeAndPublishSlot();

  // --- Control, authorization, pause/resume & telemetry (ScanSlotRunnerFinalization.cpp) ---
  [[nodiscard]] RollingSlotCommitGate::FeederPhaseScope preparedFeederPhaseScope(
    RollingPreparedFeederPhase phase) noexcept;
  [[nodiscard]] bool preparedAbortRequested();
  [[nodiscard]] bool sharedCancellationRequested();
  [[nodiscard]] bool cancellationRequested();
  [[nodiscard]] bool waitForResumeAtPassBoundary();
  [[nodiscard]] bool handleReservationCanFit(qsizetype requested, qsizetype pinned);
  [[nodiscard]] bool authorizationEpochMatches() noexcept;
  [[nodiscard]] bool authorizationLocatorsMatch(
    QStringView phase, const QSet<int>* completedIncludedScopes = nullptr);
  [[nodiscard]] const dedup::WorkScheduler::TelemetrySnapshot& currentSchedulerProgressTelemetry();
  void accumulateDatabaseWait(qint64 elapsedMs);
  void logScanStage(const char* stage);
  void emitProgress(const QString& stage, int processed, int total);
  [[nodiscard]] bool waitIfPaused(int processed, int total);
  [[nodiscard]] bool waitIfPausedDuringDiscovery(int processed, int total);
  [[nodiscard]] bool waitIfPausedQuietly();
  void stopScheduledWorkLocally();
  void cancelScheduledWork();
  [[nodiscard]] bool abortFinalizationIfCancelled();
  [[nodiscard]] static QString placeholderList(qsizetype count);
  [[nodiscard]] PublicationBatchResult executeDeleteBatch(
    const QString& sql, const QVariantList& values);

  // --- Discovery, journal & forwarded-producer methods (ScanSlotRunnerDiscovery.cpp) ---
  [[nodiscard]] std::optional<bool> reapRetiredPrepared(bool waitForReturn);
  void settleQueuedPrepared();
  [[nodiscard]] bool retirePreparedAfterReadinessDeadline();
  void serviceForwardedDiscovery();
  [[nodiscard]] BoundedUsnOptions boundedUsnOptions();
  void captureProcessedBaseline(const dedup::DiscoveryProgress& progress);
  [[nodiscard]] DurableDiscoveryProducer::Inputs makeDurableDiscoveryProducerInputs();
  void retainDurableProgressCache();
  void clearInvalidatedCandidatePlanProgress();
  void publishDurableCandidatePlan(const dedup::DiscoveryProgress& progress);
  [[nodiscard]] std::optional<dedup::DiscoveryProgress> durableProgress(
    bool forceAuthoritative = false);
  void publishLocalActiveCandidateEstimate();
  [[nodiscard]] bool refreshActiveCandidateEstimate();
  void applyLocalDurableDelta(
    int scopeOrdinal,
    qint64 completedDirectories,
    qint64 pendingDirectories,
    qint64 rejectedDirectories,
    qint64 pendingFiles,
    qint64 discoveredCandidatesAfterCommit = -1,
    quint64 appendSequence = 0);
  void applyDetailedDurableProgress(
    const dedup::DiscoveryProgress& progress, bool refreshBreakdown = true);
  [[nodiscard]] bool refreshDurableProgressForGeneration();
  [[nodiscard]] bool tryCloseCandidatePlan(bool revalidatedFallbackTraversalBarrier = false);
  [[nodiscard]] bool rejectDurableDirectory(
    const dedup::DiscoveryDirectory& directory,
    const QString& reason,
    const dedup::DirectoryIssueFailureDetails* details = nullptr);
  [[nodiscard]] bool retireIntrinsicDirectory(const dedup::DiscoveryDirectory& directory);
  [[nodiscard]] bool requeueReplacedDurableDirectory(
    const dedup::DiscoveryDirectory& directory, const QByteArray& observedFileId);
  [[nodiscard]] bool retireVanishedDurableDirectory(
    const dedup::DiscoveryDirectory& directory,
    const dedup::DirectoryIssueFailureDetails& details);
  [[nodiscard]] bool publishProducerEvent(DurableDiscoveryProducer::EventPayload payload);
  [[nodiscard]] bool drainProducerEvents();
  [[nodiscard]] bool pumpDurableDiscovery(
    int directoryBudget, bool settleCurrentDirectoryOnly = false, qint64 maximumServiceMs = 0);
  [[nodiscard]] bool advanceDiscoveryWhileWaitingImpl();
  [[nodiscard]] bool servicePreparedDiscoveryWhileWaitingImpl();
  void applyTraversalTerminalResult(
    const std::shared_ptr<ScopeTraversalJob>& job,
    const dedup::NativeDirectoryWalker::AuthorizedAdvanceResult& walkResult);
  [[nodiscard]] bool countCompletedSpoolRecordsByScope(QVector<qint64>* countsByScope);
  void collectScopeResult(const ScopeEnumerationResult& scopeResult);
  void finishPendingTraversalJobs(const QString& errorMessage);
  [[nodiscard]] bool fillPendingTraversalJobs();
  [[nodiscard]] bool tryAdmitPendingTraversalScopes();
  bool joinScopeEnumeration();
  void reportDiscoveryProgress(bool force);
  void closeTraversalQueues();

  // --- Validation, hashing, spools & replay methods (ScanSlotRunnerValidation.cpp) ---
  [[nodiscard]] std::function<void(
    const dedup::DirectoryCompletionDrainResult&, const dedup::CandidateMembershipCheckDelta*)>
    makeDurableCompletionPublisher(
      const QVector<qint64>& accepted,
      const QVector<qint64>& rejected,
      bool includeJournal = false);
  [[nodiscard]] bool flushDurableFileStates();
  void applyCommittedDurableFileDelta(
    const QVector<qint64>& acceptedIds,
    const QVector<qint64>& rejectedIds,
    const dedup::DirectoryCompletionDrainResult& directoryCompletions);
  [[nodiscard]] bool finishCandidate(
    qint64 durableJobId = 0,
    bool rejected = false,
    const QByteArray& cacheRequeuePathKey = QByteArray{},
    const QByteArray& candidatePathKey = QByteArray{},
    bool membershipPresentAtLease = false,
    bool checkedGenerationAtLeaseKnown = false,
    int checkedGenerationAtLease = 0);
  template<typename CandidateLike>
  [[nodiscard]] bool finishLeasedCandidate(const CandidateLike& candidate, const bool rejected)
  {
    return finishCandidate(
      candidate.durableJobId,
      rejected,
      candidate.cacheValidationRequeuePathKey,
      candidate.pathKey,
      candidate.membershipPresentAtLease,
      candidate.checkedGenerationAtLeaseKnown,
      candidate.checkedGenerationAtLease);
  }
  [[nodiscard]] bool upsertFileRecord(
    const QString& path,
    const QByteArray& pathKey,
    const QByteArray& hash,
    qint64 sizeBytes,
    dedup::MediaType mediaType,
    int width,
    int height,
    qint64 createdMs,
    qint64 modifiedMs,
    qint64 accessedMs,
    qint64 oldestMs,
    qint64 newestMs,
    const dedup::PhysicalFileIdentity& identity,
    bool cloudVerified = false);
  [[nodiscard]] bool stageSkippedFileRecord(
    const QString& path,
    const QByteArray& pathKey,
    dedup::MediaType mediaType,
    CandidateSkipReason skipReason);
  [[nodiscard]] bool processHashedResult(const HashResult& hashResult);
  [[nodiscard]] bool pauseBeforeCompletionDrain();
  [[nodiscard]] bool drainCompletedHashTasksBounded(
    bool waitForAtLeastOne, qsizetype maximumCompletions);
  [[nodiscard]] bool drainCompletedHashTasks(bool waitForAtLeastOne);
  [[nodiscard]] std::function<void(qsizetype)> makePreparedSchedulerStateObserver() const noexcept;
  void observePreparedSchedulerState(qsizetype deviceSlot) noexcept;
  [[nodiscard]] bool enqueueHashTask(const std::shared_ptr<ValidatedCandidate>& validated);
  [[nodiscard]] bool drainPendingHashCandidates(bool waitForCapacity);
  [[nodiscard]] ScanResult handleSpoolOpenFailure(const QString& error);
  void observePhysicalIdentitySetUsage();
  [[nodiscard]] bool loadCachedEntriesForCandidates(
    const QVector<DiscoveredCandidate>& candidates,
    QHash<QByteArray, CachedFileEntry>* cachedEntriesByPathKey,
    qint64 maximumElapsedMs = 0,
    bool* deadlineExpired = nullptr);
  [[nodiscard]] static HashTask buildHashTask(DiscoveredCandidate& candidate);
  [[nodiscard]] bool processValidatedCandidate(CandidateValidationResult&& validation);
  [[nodiscard]] QByteArray observePathologicalVolume(
    int scopeIndex,
    const dedup::WorkScheduler::MetadataAdmissionSnapshot* admissionSnapshot = nullptr);
  [[nodiscard]] bool drainIdentityAdmissionQueue(const QByteArray& identityKey);
  [[nodiscard]] bool processValidationInIdentityAdmissionOrder(
    CandidateValidationResult&& validation);
  [[nodiscard]] bool discardIdentityAdmission(const HashTask& task);
  void cancelAllNativeValidations() noexcept;
  void deferOverdueNativeValidations();
  [[nodiscard]] bool drainCompletedCandidateValidationsBounded(
    bool waitForAtLeastOne, qsizetype maximumCompletions);
  [[nodiscard]] bool drainCompletedCandidateValidations(bool waitForAtLeastOne);
  [[nodiscard]] bool drainInFlightCandidateWork();
  [[nodiscard]] bool retireCleanupLookaheadSlot();
  [[nodiscard]] std::uint64_t metadataQueueAvailableCredits(
    qsizetype deviceSlot,
    dedup::WorkScheduler::MetadataAdmissionSnapshot* snapshotOut = nullptr);
  [[nodiscard]] bool metadataQueueHasCredit(
    qsizetype deviceSlot,
    dedup::WorkScheduler::MetadataAdmissionSnapshot* snapshotOut = nullptr);
  [[nodiscard]] bool waitForMetadataCredit(const QVector<DiscoveredCandidate>& blockedCandidates);
  [[nodiscard]] bool enqueueCandidateValidation(
    CandidateValidationTask validationTask,
    dedup::WorkScheduler::DescriptorLease* replayDescriptorLease);
  [[nodiscard]] bool processCandidate(
    DiscoveredCandidate& candidate,
    QHash<QByteArray, CachedFileEntry>& cachedEntriesByPathKey,
    const dedup::WorkScheduler::MetadataAdmissionSnapshot* admissionSnapshot = nullptr);
  [[nodiscard]] bool serviceIdleControl();
  [[nodiscard]] bool processCandidateBatch(QVector<DiscoveredCandidate>& batch);
  [[nodiscard]] bool scheduleControlRequested();
  [[nodiscard]] bool hydrateSpooledCandidate(DiscoveredCandidate* candidate);
  [[nodiscard]] bool flushReplayCandidateBatch();
  [[nodiscard]] bool admitReplayCandidate(
    DiscoveredCandidate& candidate, std::size_t scheduleEntryBytes);

  // --- Staged writes, commits, leases, cancellation & deferral (ScanSlotRunnerCommit.cpp) ---
  template<typename Future>
  void waitForWriterFuture(Future& future)
  {
    [[maybe_unused]] auto feederPhase = preparedFeederPhaseScope(
      RollingPreparedFeederPhase::StageWriterWait);
    future.wait();
  }
  [[nodiscard]] bool preparedWorkOutstanding() const;
  [[nodiscard]] bool returnDurableLeases();
  bool cleanupStagedRun();
  [[nodiscard]] ScanResult rollbackAndClose(const QString& error);
  [[nodiscard]] static qint64 stageRecordRetainedBytes(const StageRecord& record);
  [[nodiscard]] static qint64 stageRecordsRetainedBytes(const QVector<StageRecord>& records);
  void refreshPendingStageRowTelemetry();
  void clearPendingStageRecords();
  void clearAllBufferedStageRecords();
  void restoreStageWriteRecords(
    const QVector<StageRecord>& records,
    const std::shared_ptr<PreparedStageBufferBudget>& bufferBudget = nullptr);
  [[nodiscard]] bool reapInFlightStageWrite(
    const QVector<StageRecord>* newerRecords = nullptr,
    const std::shared_ptr<PreparedStageBufferBudget>& newerBudget = nullptr);
  [[nodiscard]] bool submitStageRecordBatch(
    QVector<StageRecord> recordsToSubmit,
    const std::shared_ptr<PreparedStageBufferBudget>& bufferBudget = nullptr);
  [[nodiscard]] std::shared_ptr<PreparedStageBufferBudget> preparedStageBudget();
  void enqueuePreparedDeferredBatch(
    QVector<StageRecord> records,
    const std::shared_ptr<PreparedStageBufferBudget>& bufferBudget);
  [[nodiscard]] bool submitPendingStageWrite(bool forceBoundary = false);
  [[nodiscard]] bool flushStageWriteBatch();
  [[nodiscard]] bool queueStageRecord(StageRecord record);
  [[nodiscard]] bool returnCurrentTakeFileLeases();
  void settlePreparedLeasesBeforeEarlyReturn();
  [[nodiscard]] bool returnCurrentTakeCacheValidationLeases();
  [[nodiscard]] ScanResult commitCancelledRun();
  [[nodiscard]] ScanResult commitCancelledOrRollback();
  void beginCancellationMode();
  void applyRollingAdaptiveTarget(
    qint64 commitDurationMs,
    qint64 slotStartedMs,
    qint64 committedCandidates,
    qint64 validatedCandidates,
    qint64 reusedHashes,
    OperationResources* metricSource = nullptr,
    qint64 reservedSlotCandidates = 0,
    qint64 queueReadyCandidates = 0);
  [[nodiscard]] bool commitProgressiveBatch(
    bool announceCommittedResults = true, bool createNextRun = true);
  [[nodiscard]] QVector<qint64> ownedLeasesOnVolume(const QByteArray& volumeKey);
  void settleAsSlowVolumeDeferred();

  // =========================================================================
  // GROUP 1: Caller inputs/references & output ScanResult (destroyed LAST)
  // =========================================================================
  const ScanRequest& request;
  const std::function<void(const ScanProgress&)>& progressCallback;
  const std::shared_ptr<ScanControl>& scanControl;
  OperationResources* const operationResources = nullptr;
  const ScanPassRole role = ScanPassRole::Foreground;
  QString& journalCleanupError;
  ScanResult result;
  std::optional<ScanResult> alternateReturnResult;

  // =========================================================================
  // GROUP 2: Mutexes, atomics & shared coordination primitives
  // =========================================================================
  QMutex scopeResultsMutex;
  std::atomic_bool handleAdmissionFailed{false};
  std::atomic_int activeValidationWorkerCount{0};
  std::atomic<qint64> knownCandidatesForProgress{0};
  std::atomic<qint64> durableCandidateCountForProgress{0};
  std::atomic<qint64> durableCandidateExactCountForProgress{-1};
  std::atomic_bool durableCandidateCountKnown{false};
  std::atomic_int liveTraversalJobs{0};
  std::shared_ptr<ScanCompletionPulse> completionPulse;
  std::shared_ptr<CandidateValidationStageMetrics> validationStageMetrics;
  std::shared_ptr<ParentDirectoryProofCache> parentProofCache;
  std::shared_ptr<DurableDiscoveryHandleAdmissionGate> discoveryHandleGate;
  std::shared_ptr<RollingSlotCommitGate> preparedWorkGate;
  std::shared_ptr<TraversalAdmissionCounters> traversalAdmissions;

  // =========================================================================
  // GROUP 3: Slot configuration, timers & plain state/bookkeeping
  // =========================================================================
  dedup::WorkScheduler::TaskGroupId schedulerTaskGroupId = 0;
  bool preparedRollingPass = false;
  qint64 preparedSlotSequence = 0;
  bool rollingTerminalFinalizationPass = false;
  bool durableLeaseReturnGuardDismissed = false;
  bool ownsWriteCoordinator = false;
  int stagedCleanupBatchSize = 512;
  bool tableSwapPublicationRequiredForTesting = false;
  bool hashDuringDiscoveryActive = false;
  bool cleanupScheduling = false;
  bool preparingRollingSuccessor = false;
  bool rollingPreparedReplayOnly = false;
  std::function<void()> beforeStageWriteForTesting;
  std::function<void()> beforePreparedWorkStart;
  int progressiveCommitRowThreshold = 50'000;
  qint64 progressiveCommitIntervalMs = 30'000;
  QByteArray journalLeaseToken;
  const std::atomic_bool* operationCancelPtr = nullptr;
  std::stop_token scanStopToken;
  std::stop_token preparedSlotStopToken;

  QStringList scanScopes;
  QStringList configuredIncludedScopes;
  QStringList configuredExcludedScopes;
  QStringList configuredAllExcludedScopes;
  QStringList requestedLocatorOnlyExcludedScopes;
  QSet<QByteArray> configuredExcludedKeys;
  QStringList scanLocatorOnlyExcludedScopes;
  QHash<QString, QByteArray> binaryScopeKeyByTextKey;
  dedup::BoundedScopeRevalidationCompletion lastScopeRevalidationCompletion =
    dedup::BoundedScopeRevalidationCompletion::Matches;
  QString lastScopeRevalidationFailureDetails;
  bool publicationCommitted = false;
  QString connectionName;
  QVector<QString> scanScopeVolumeKeys;
  QVector<qsizetype> preparedQueueDeviceSlots;
  QSet<QString> governedVolumeKeys;
  dedup::ResourceGovernor::Limits governorLimits;
  dedup::WorkScheduler::TelemetrySnapshot schedulerTelemetry;
  std::size_t schedulerDescriptorLimit = 0;
  int aggregateVolumeReaderCapacity = 0;
  std::uint64_t hashQueuedMemoryBytes = 0;
  std::uint64_t traversalMemoryBytes = 0;
  QStringList normalizedScopePrefixes;
  QStringList normalizedExcludedScopePrefixes;
  QString scopeSetKey;

  QVector<ScanJournalBaseline> journalBaselines;
  QSet<QByteArray> journalFallbackVolumeKeys;
  QHash<QByteArray, QString> journalFallbackReasons;
  QSet<QByteArray> localizedJournalFallbackVolumeKeys;
  bool journalFastPathAvailable = false;
  dedup::DiscoverySessionSeed durableSeed;
  QHash<QByteArray, dedup::DiscoveryVolumeSeed> volumeSeeds;
  QHash<QByteArray, ScanJournalBaseline> journalByVolumeKey;
  QSet<QByteArray> unsupportedConsistencyVolumeKeys;
  DurableSessionStart durableSession;
  QSet<QByteArray> configuredIncludedScopeKeys;
  QSet<QByteArray> configuredExcludedScopeKeys;
  bool includedScopeTemporarilyUnavailable = false;
  bool durableFrontierHandedToContinuation = false;
  bool durableLeaseRecoveryRequested = false;

  QVector<ResolvedJournalChange> resolvedJournalChanges;
  bool journalDeltaAvailable = false;
  bool journalDeltaModeRequested = false;
  bool journalCheckpointNeedsAdvance = false;
  bool journalReconciliationMorePending = false;
  QSet<QByteArray> journalCursorEligibleVolumes;
  QHash<QByteArray, qint64> journalPageFromCursorByVolume;
  QSet<QByteArray> frozenJournalFenceVolumeKeys;
  bool durableJournalReconciliation = false;
  bool journalReconciliationActive = false;
  bool baselineStartedWithinThisOperation = false;
  bool fallbackConsistencyStateEstablished = false;
  bool fallbackTraversalRequired = false;

  QElapsedTimer statusTimer;
  QElapsedTimer scanElapsedTimer;
  std::optional<dedup::WorkScheduler::TelemetrySnapshot> schedulerProgressTelemetry;
  QElapsedTimer schedulerProgressTelemetryTimer;
  QElapsedTimer pauseStatusTimer;
  qint64 runId = 0;
  qint64 exactPreparedRunId = 0;
  std::optional<dedup::PreparedStageRunMarkerOwner> preparedStageOwner;
  qint64 firstRunIdThisTake = 0;
  QString currentDirectoryProgress;
  qint64 currentDirectoryEntriesProcessed = 0;
  qint64 currentDirectoryFilesDiscovered = 0;
  bool candidatePlanClosed = false;
  bool candidatePlanInvalidationNotificationPending = false;
  dedup::ScanWaitReason rollingReaderBarrierWaitReason = dedup::ScanWaitReason::None;
  QString rollingReaderBarrierWaitDetail;
  dedup::ScanWaitReason metadataCreditWaitReason = dedup::ScanWaitReason::None;
  QString metadataCreditWaitDetail;

  QVector<StageRecord> pendingStageRecords;
  QHash<QByteArray, int> pendingStageRowsByPathKey;
  qint64 preparedDeferredStageRows = 0;
  qint64 preparedDeferredStageBytes = 0;
  qint64 preparedInFlightStageRows = 0;
  qint64 preparedInFlightStageBytes = 0;

  std::optional<dedup::DiscoveryProgress> cachedDurableProgress;
  quint64 cachedDurableProgressCommittedAppendSequence = 0;
  qint64 durableDirectoriesCompleted = 0;
  qint64 durableDirectoriesPending = 0;
  bool durableFrontierDrained = false;
  bool preparedSuccessorPending = false;
  bool completedPreparedDiscoveryServiced = false;
  std::optional<dedup::ScanUniqueCheckedSlotToken> uniqueSlot;
  QHash<qint64, QByteArray> uniqueFileKeysById;
  QHash<qint64, QByteArray> uniqueJournalKeysById;

  QHash<qint64, int> durableJobScopeIndexById;
  QVector<qint64> durableAcceptedIds;
  QVector<qint64> durableRejectedIds;
  QSet<qint64> durableLeasedJobIds;
  QVector<qint64> preparedDeferredReturnIds;
  QHash<QByteArray, qint64> journalCandidateIdsByPathKey;
  QHash<QByteArray, std::pair<qint64, dedup::JournalMaterializationOperation>>
    journalCandidateEvents;
  QVector<qint64> journalAcceptedIds;
  QVector<qint64> journalRejectedIds;
  QVector<qint64> journalLeaseIds;
  qint64 journalLeaseRunId = 0;
  dedup::DiscoveryCandidatePlanIdentity journalLeaseIdentity;
  QVector<qint64> preparedLeaseRecoveryIds;
  QSet<QByteArray> cacheValidationRequeueLeasedKeys;
  QVector<QByteArray> cacheValidationRequeueAcceptedKeys;
  QVector<QByteArray> cacheValidationRequeueRejectedKeys;
  bool rollingSuccessorReservedForLastCommit = false;
  bool currentRunAlreadyFinalized = false;
  bool durableDiscoveryPauseObserved = false;

  int maxInFlightHashTasks = 1;
  int maxInFlightCandidateValidations = 1;
  int maxInFlightPipelineTasks = 2;
  std::size_t maxInFlightReplayTasks = 1;
  qint64 nextIdentityAdmissionSequence = 0;
  QHash<QByteArray, std::deque<qint64>> pendingIdentityAdmissions;
  qsizetype pendingHashCapacity = 1;
  bool cancellationMode = false;
  qint64 rowsSinceProgressiveCommit = 0;
  QElapsedTimer progressiveCommitTimer;
  QSet<QByteArray> runtimeDeferredVolumeKeys;

  QVector<DiscoveredCandidate> durableBatchCandidates;
  QSet<int> durableTouchedScopeIndices;
  QHash<int, int> durableCandidateCounts;
  bool durablePartialAttentionRequired = false;
  bool journalDeltaMode = false;
  QStringList journalDeltaDeletePaths;
  QStringList journalDeltaUpsertPaths;
  QVector<QByteArray> journalDeltaDeletePathKeys;
  QVector<QByteArray> journalDeltaUpsertPathKeys;
  bool journalDeltaLedgerIdentityComplete = true;
  QHash<QByteArray, QVector<qint64>> journalQueueIdsByVolume;
  QHash<QByteArray, qint64> journalCursorByVolume;
  QHash<QByteArray, qint64> journalFenceByVolume;
  bool localizedJournalFallback = false;
  bool preparedProgressRefreshForTestingPending = false;
  std::optional<dedup::DiscoveryActiveCandidateCounts> activeCandidateEstimate;
  qint64 durableFrontierTakeFileLimit = 0;
  bool rollingResourceAdmissionRequired = false;
  bool durableDiscoveryChunkYielded = false;
  bool durableDiscoveryNeedValidationLease = false;
  bool discoveryFallbackBarrierRevalidated = false;

  int scopeCount = 0;
  QString eligibilitySpoolError;
  QString cleanupScheduleError;
  QVector<int> cleanupDeviceSlotsByScope;
  QHash<QString, int> cleanupDeviceSlotByKey;
  QVector<QVector<int>> scanScopesByDeviceSlot;
  QString physicalIdentitySetError;
  const std::atomic_bool* enumerationCancelPtr = nullptr;
  std::uint64_t boundedTraversalMemoryBytes = 1;
  int globalTraversalSessionLimit = 1;
  int perDeviceTraversalSessionLimit = 1;
  std::size_t traversalTaskDescriptorCount = 2;
  dedup::NativeDirectoryWalkOptions traversalOptions;
  dedup::NativeDirectoryWalker::AuthorizedWalkQuantum traversalQuantum{};
  QSet<int> completedScopeIndices;
  QHash<int, int> completedCandidateCounts;
  int completedCandidateCount = 0;
  bool everyAuthorizedScopeCompleted = false;
  int completedSkippedDirectories = 0;
  int completedSkippedInvalidEntries = 0;
  int completedSkippedScopes = 0;
  QVector<qsizetype> nextTraversalScopeByDevice;
  qsizetype nextTraversalDeviceCursor = 0;
  int createdTraversalScopeCount = 0;
  bool scopeEnumerationJoined = false;
  QHash<QByteArray, CachedFileEntry> preparedCacheSnapshot;
  bool preparedCacheSnapshotAvailable = false;
  QHash<QByteArray, QSet<qint64>> runtimeDeferredJobIds;

  bool rollingReplayPipeline = false;
  std::size_t replayDescriptorCapacity = 1;
  qsizetype replayBatchLimit = 1;
  bool creditAwareDeduplicateReplay = false;
  qsizetype replayValidationRefillLimit = 1;
  QVector<DiscoveredCandidate> candidateBatch;
  QVector<qsizetype> nextScopeByDevice;
  QElapsedTimer discoveryProgressTimer;
  qint64 lastReportedDiscoveryCount = -1;
  dedup::ScopeLikeFilter publicationScopeFilter;
  bool replayDescriptorBlockLogged = false;
  bool returnDeferredLeasesAtPreparedPublication = false;
  QSet<QByteArray> consistencyTraversalVolumeKeys;
  QSet<QByteArray> completedConsistencyVolumeKeys;
  bool finalFenceCaptureRetryRequired = false;
  QSet<QByteArray> initialJournalReconciliationVolumeKeys;
  QSet<QByteArray> completedJournalFallbackVolumeKeys;

  // =========================================================================
  // GROUP 4: External service & budget handles (outlive spools/queues/tasks)
  // =========================================================================
  std::shared_ptr<const dedup::ScopeAuthorizationSnapshot> authorizationSnapshot;
  std::shared_ptr<dedup::OperationHandleBudget> operationHandleBudget;
  std::shared_ptr<DbWriteCoordinator> writeCoordinator;
  std::shared_ptr<SuccessfulFilePrunePump> successfulFilePruner;
  std::shared_ptr<dedup::WorkScheduler> workScheduler;
  std::shared_ptr<dedup::ResourceGovernor> resourceGovernor;
  dedup::ScanVolumePlan scanVolumePlan;

  // =========================================================================
  // GROUP 5: SQLite read connection, spools, permits & bounded queues
  // =========================================================================
  QSqlDatabase db;
  std::optional<ScopedSqlConnection> connectionGuard;
  CandidateQueue candidateQueue;
  EligibilitySpool eligibilitySpool;
  dedup::ResourceGovernor::Permit preparedCacheSnapshotPermit;
  std::deque<PreparedDeferredStageBatch> preparedDeferredStageBatches;
  std::shared_ptr<PreparedStageBufferBudget> pendingStageBufferBudget;
  QHash<qint64, CandidateValidationResult> completedIdentityValidations;
  std::unique_ptr<CleanupScheduleIndex> cleanupScheduleIndex;
  std::unique_ptr<DeduplicateScheduleIndex> deduplicateScheduleIndex;
  PhysicalIdentitySpoolSet physicalIdentitySet;
  std::unique_ptr<PhysicalIdentitySpoolSet> cleanupCanonicalIdentitySet;

  // =========================================================================
  // GROUP 6: Producers, in-flight work & stop callbacks (destroyed FIRST)
  // =========================================================================
  std::function<bool()> advanceDiscoveryWhileWaiting;
  std::function<bool()> servicePreparedDiscoveryWhileWaiting;
  std::shared_ptr<DurableDiscoveryProducer> localDurableDiscoveryProducer;
  std::shared_ptr<DurableDiscoveryProducer> durableDiscoveryProducerOwner;
  std::shared_ptr<DurableDiscoveryContinuation> durableDiscoveryContinuationOwner;
  std::shared_ptr<const DurableDiscoveryWriterContext> discoveryWriterContext;
  std::optional<InFlightStageWrite> inFlightStageWrite;
  QVector<QFuture<HashResult>> inFlightHashTasks;
  QVector<InFlightCandidateValidation> inFlightCandidateValidations;
  std::deque<std::shared_ptr<ValidatedCandidate>> pendingHashCandidates;
  std::deque<std::shared_ptr<ScopeTraversalJob>> pendingTraversalJobs;
  std::stop_source schedulerStopSource;
  std::unique_ptr<SchedulerStopCallback> schedulerStopForwarder;
  std::unique_ptr<SchedulerStopCallback> preparedSchedulerStopForwarder;
};

}  // namespace scan_internal
