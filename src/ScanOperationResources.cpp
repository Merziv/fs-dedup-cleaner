#include "ScanSlotRunner.h"

#include "Diagnostics.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <ranges>
#include <utility>

namespace scan_internal {

namespace {

std::atomic<dedup::WorkScheduler::TaskGroupId> nextScanTaskGroupId{1};

}  // namespace

[[nodiscard]] std::optional<qint64> authoritativeUniqueCheckedProgress(
  const ScanUniqueCheckedSnapshot& uniqueChecked) noexcept
{
  if (!uniqueChecked.authoritative || !uniqueChecked.known)
  {
    return std::nullopt;
  }
  const qint64 committed = qMax<qint64>(0, uniqueChecked.count);
  const qint64 provisional = qMax<qint64>(0, uniqueChecked.provisionalCount);
  return provisional > std::numeric_limits<qint64>::max() - committed
    ? std::numeric_limits<qint64>::max() : committed + provisional;
}

void normalizeScanPlanTelemetry(
  const qint64 processed,
  qint64& discoveredCandidates,
  qint64& plannedTotal,
  qint64& remainingKnown,
  const bool plannedTotalFinal,
  const bool sessionWideMembership,
  const ScanUniqueCheckedSnapshot& uniqueChecked) noexcept
{
  qint64 safeProcessed = qMax<qint64>(qint64{0}, processed);
  if (const auto authoritativeProcessed =
        authoritativeUniqueCheckedProgress(uniqueChecked);
      authoritativeProcessed.has_value())
  {
    safeProcessed = *authoritativeProcessed;
  }
  discoveredCandidates = qMax<qint64>(qint64{0}, discoveredCandidates);
  if (!sessionWideMembership && !plannedTotalFinal)
  {
    discoveredCandidates = qMax(discoveredCandidates, safeProcessed);
  }
  plannedTotal = qMax<qint64>(qint64{0}, plannedTotal);
  if (!plannedTotalFinal)
  {
    plannedTotal = qMax(plannedTotal, discoveredCandidates);
  }
  remainingKnown = qMax<qint64>(qint64{0}, plannedTotal - safeProcessed);
}

// Plan totals are durable session snapshots, while `processed` intentionally
// remains an operation-local delta for rate/ETA compatibility.  Use the
// optional durable prefix only when deriving denominator/remaining telemetry;
// never feed it back into the operation's throughput counters.
[[nodiscard]] qint64 planProcessedWithBaseline(
  const qint64 processed,
  const qint64 processedBaseline,
  const bool processedBaselineKnown) noexcept
{
  const qint64 safeProcessed = qMax<qint64>(0, processed);
  if (!processedBaselineKnown)
  {
    return safeProcessed;
  }
  const qint64 safeBaseline = qMax<qint64>(0, processedBaseline);
  return safeBaseline > std::numeric_limits<qint64>::max() - safeProcessed
           ? std::numeric_limits<qint64>::max()
           : safeBaseline + safeProcessed;
}

[[nodiscard]] bool routineScanWaitAllowsEta(const dedup::ScanWaitReason reason) noexcept
{
  // These labels can describe Head while Prepared continues useful work.
  // The ETA estimator separately requires recent candidate completions.
  switch (reason)
  {
    case dedup::ScanWaitReason::None:
    case dedup::ScanWaitReason::DatabaseCommit:
    case dedup::ScanWaitReason::WriterBackpressure:
    case dedup::ScanWaitReason::CandidateBackpressure:
    case dedup::ScanWaitReason::NativeFilesystem:
      return true;
    default:
      return false;
  }
}

[[nodiscard]] dedup::WorkScheduler::TaskGroupId allocateScanTaskGroupId() noexcept
{
  dedup::WorkScheduler::TaskGroupId id =
    nextScanTaskGroupId.fetch_add(1, std::memory_order_relaxed);
  if (id == 0)
  {
    id = nextScanTaskGroupId.fetch_add(1, std::memory_order_relaxed);
  }
  return id == 0 ? 1 : id;
}

void PreparedProgressPublicationState::close() noexcept{
  std::lock_guard lock(mutex);
  closed = true;
}

bool PreparedProgressPublicationFence::tryBegin(
  const std::shared_ptr<PreparedProgressPublicationState>& slot,
  const bool pauseRequested) noexcept{
  std::unique_lock<std::mutex> slotLock;
  if (slot)
  {
    slotLock = std::unique_lock<std::mutex>(slot->mutex);
    if (slot->closed)
    {
      return false;
    }
  }
  std::lock_guard operationLock(mutex);
  if (pauseAcknowledged || pauseRequested)
  {
    return false;
  }
  ++inFlight;
  return true;
}

void PreparedProgressPublicationFence::finish() noexcept{
  std::lock_guard lock(mutex);
  if (inFlight > 0)
  {
    --inFlight;
  }
  if (inFlight == 0)
  {
    condition.notify_all();
  }
}

void PreparedProgressPublicationFence::acknowledgePause(){
  std::unique_lock lock(mutex);
  pauseAcknowledged = true;
  condition.wait(lock, [&]() { return inFlight == 0; });
}

void PreparedProgressPublicationFence::resume() noexcept{
  std::lock_guard lock(mutex);
  pauseAcknowledged = false;
}

void RollingSlotCommitGate::incrementSaturated(qint64& value, const qint64 amount) noexcept{
  if (amount <= 0)
  {
    return;
  }
  value = value > std::numeric_limits<qint64>::max() - amount
            ? std::numeric_limits<qint64>::max()
            : value + amount;
}

qint64 RollingSlotCommitGate::elapsedNanoseconds(
  const std::chrono::steady_clock::time_point begin,
  const std::chrono::steady_clock::time_point end) noexcept{
  if (begin == std::chrono::steady_clock::time_point{} || end <= begin)
  {
    return 0;
  }
  const auto nanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin);
  if (nanoseconds.count() <= 0)
  {
    return 0;
  }
  return nanoseconds.count() > std::numeric_limits<qint64>::max()
           ? std::numeric_limits<qint64>::max()
           : nanoseconds.count();
}

RollingPreparedFeederPhase RollingSlotCommitGate::setPreparedFeederPhase(
  const RollingPreparedFeederPhase phase) noexcept{
  std::lock_guard lock(mutex);
  const auto now = std::chrono::steady_clock::now();
  accountPreparedWorkUntil(now);
  const RollingPreparedFeederPhase previous = preparedFeederPhase;
  preparedFeederPhase = phase;
  return previous;
}

void RollingSlotCommitGate::restorePreparedFeederPhase(const RollingPreparedFeederPhase phase) noexcept{
  std::lock_guard lock(mutex);
  const auto now = std::chrono::steady_clock::now();
  accountPreparedWorkUntil(now);
  preparedFeederPhase = phase;
}

RollingSlotCommitGate::FeederPhaseScope RollingSlotCommitGate::scopedPreparedFeederPhase(
  const RollingPreparedFeederPhase phase) noexcept{
  return FeederPhaseScope(this, phase);
}

void RollingSlotCommitGate::setPreparedQueueDeviceSlots(const QVector<qsizetype>& deviceSlots){
  std::lock_guard lock(mutex);
  const auto now = std::chrono::steady_clock::now();
  accountPreparedWorkUntil(now);
  preparedQueueByDevice.clear();
  for (const qsizetype deviceSlot : deviceSlots)
  {
    if (deviceSlot >= 0 && !preparedQueueByDevice.contains(deviceSlot))
    {
      preparedQueueByDevice.insert(
        deviceSlot,
        PreparedQueueDeviceObservation{.deviceSlot = deviceSlot});
    }
  }
  preparedQueueInvalidDeviceCount =
    static_cast<std::size_t>(preparedQueueByDevice.size());
  preparedQueueBlockedDeviceCount = 0;
  preparedQueuedMetadataValidations = 0;
  preparedMetadataDispatchBlocked = false;
  preparedQueueObservationValid = false;
  preparedQueueUnexpectedDevice = false;
}

void RollingSlotCommitGate::resetPreparedQueueAggregationLocked() noexcept{
  preparedQueuedMetadataValidations = 0;
  preparedQueueBlockedDeviceCount = 0;
  preparedQueueInvalidDeviceCount =
    static_cast<std::size_t>(preparedQueueByDevice.size());
  preparedQueueUnexpectedDevice = false;
  preparedQueueObservationValid = false;
  preparedMetadataDispatchBlocked = false;
  for (auto iterator = preparedQueueByDevice.begin();
       iterator != preparedQueueByDevice.end();
       ++iterator)
  {
    iterator.value().valid = false;
    iterator.value().queuedMetadataValidations = 0;
    iterator.value().metadataDispatchBlocked = false;
  }
}

void RollingSlotCommitGate::updatePreparedQueueAggregationLocked(
  const qsizetype deviceSlot,
  const bool valid,
  const std::uint64_t queuedMetadataValidations,
  const bool metadataDispatchBlocked) noexcept{
  auto iterator = preparedQueueByDevice.find(deviceSlot);
  if (iterator == preparedQueueByDevice.end())
  {
    preparedQueueUnexpectedDevice = true;
    preparedQueueObservationValid = false;
    return;
  }

  PreparedQueueDeviceObservation& previous = iterator.value();
  if (previous.valid)
  {
    preparedQueuedMetadataValidations =
      previous.queuedMetadataValidations > preparedQueuedMetadataValidations
        ? 0
        : preparedQueuedMetadataValidations - previous.queuedMetadataValidations;
    if (previous.metadataDispatchBlocked && preparedQueueBlockedDeviceCount > 0)
    {
      --preparedQueueBlockedDeviceCount;
    }
  }
  else if (preparedQueueInvalidDeviceCount > 0)
  {
    --preparedQueueInvalidDeviceCount;
  }

  previous.valid = valid;
  previous.queuedMetadataValidations = valid ? queuedMetadataValidations : 0;
  previous.metadataDispatchBlocked = valid && metadataDispatchBlocked;
  if (previous.valid)
  {
    if (previous.queuedMetadataValidations > std::numeric_limits<std::uint64_t>::max()
          - preparedQueuedMetadataValidations)
    {
      preparedQueuedMetadataValidations = std::numeric_limits<std::uint64_t>::max();
    }
    else
    {
      preparedQueuedMetadataValidations += previous.queuedMetadataValidations;
    }
    if (previous.metadataDispatchBlocked)
    {
      ++preparedQueueBlockedDeviceCount;
    }
  }
  else
  {
    ++preparedQueueInvalidDeviceCount;
  }
  preparedMetadataDispatchBlocked = preparedQueueBlockedDeviceCount > 0;
  preparedQueueObservationValid =
    !preparedQueueByDevice.isEmpty()
    && preparedQueueInvalidDeviceCount == 0
    && !preparedQueueUnexpectedDevice;
}

void RollingSlotCommitGate::accountPreparedWorkUntil(
  const std::chrono::steady_clock::time_point now) noexcept{
  if (preparedWorkAccountingAt == std::chrono::steady_clock::time_point{})
  {
    return;
  }
  if (now <= preparedWorkAccountingAt)
  {
    preparedWorkAccountingAt = now;
    return;
  }
  if (headCommitMeasurementActive
      && headCommitStartedAt != std::chrono::steady_clock::time_point{})
  {
    const auto overlapStart = std::max(preparedWorkAccountingAt, headCommitStartedAt);
    if (activePreparedWorkCount > 0 && now > overlapStart)
    {
      const auto elapsed = now - overlapStart;
      if (elapsed > std::chrono::steady_clock::duration::zero())
      {
        const auto maximum = std::chrono::steady_clock::duration::max();
        preparedWorkOverlapDuration =
          elapsed > maximum - preparedWorkOverlapDuration
            ? maximum
            : preparedWorkOverlapDuration + elapsed;
      }
    }
    else if (activePreparedWorkCount == 0 && preparedIdleIntervalActive && now > overlapStart)
    {
      const auto elapsed = now - overlapStart;
      if (elapsed > std::chrono::steady_clock::duration::zero())
      {
        const auto addDuration = [](std::chrono::steady_clock::duration& total,
                                    const std::chrono::steady_clock::duration delta) noexcept {
          const auto maximum = std::chrono::steady_clock::duration::max();
          total = delta > maximum - total ? maximum : total + delta;
        };
        addDuration(preparedIdleDuration, elapsed);
        if (!preparedQueueObservationValid)
        {
          addDuration(preparedUnknownIdleDuration, elapsed);
        }
        else if (preparedQueuedMetadataValidations == 0)
        {
          addDuration(preparedFeederEmptyIdleDuration, elapsed);
          addDuration(
            preparedFeederPhaseIdleDuration.at(feederPhaseIndex(preparedFeederPhase)),
            elapsed);
        }
        else
        {
          addDuration(preparedSchedulerQueuedIdleDuration, elapsed);
          if (preparedMetadataDispatchBlocked)
          {
            addDuration(preparedSchedulerBlockedIdleDuration, elapsed);
          }
        }
      }
    }
  }
  preparedWorkAccountingAt = now;
}

void RollingSlotCommitGate::observePreparedQueueState(
  const qsizetype deviceSlot,
  const bool valid,
  const std::uint64_t queuedMetadataValidations,
  const bool metadataDispatchBlocked) noexcept{
  std::lock_guard lock(mutex);
  const auto now = std::chrono::steady_clock::now();
  accountPreparedWorkUntil(now);
  updatePreparedQueueAggregationLocked(
    deviceSlot, valid, queuedMetadataValidations, metadataDispatchBlocked);
}

void RollingSlotCommitGate::notePreparedLeaseCount(const qsizetype count) noexcept{
  if (count <= 0)
  {
    return;
  }
  std::lock_guard lock(mutex);
  const qint64 boundedCount = static_cast<qint64>(count);
  if (boundedCount <= 0)
  {
    preparedLeaseCountKnown = false;
    return;
  }
  if (preparedLeaseCount > std::numeric_limits<qint64>::max() - boundedCount)
  {
    preparedLeaseCount = std::numeric_limits<qint64>::max();
    preparedLeaseCountKnown = false;
    return;
  }
  preparedLeaseCount += boundedCount;
}

void RollingSlotCommitGate::markPreparedCohortSealed() noexcept{
  std::lock_guard lock(mutex);
  preparedCohortSealed = true;
}

void RollingSlotCommitGate::notePreparedNativeCohortUnknown() noexcept{
  std::lock_guard lock(mutex);
  preparedNativeCohortKnown = false;
}

void RollingSlotCommitGate::notePreparedNativeStarted() noexcept{
  std::lock_guard lock(mutex);
  incrementSaturated(preparedNativeStartedCount);
  if (headCommitMeasurementActive)
  {
    const auto now = std::chrono::steady_clock::now();
    if (preparedNativeStartFirstAt == std::chrono::steady_clock::time_point{})
    {
      preparedNativeStartFirstAt = now;
    }
    preparedNativeStartLastAt = now;
  }
}

void RollingSlotCommitGate::notePreparedNativeRetired() noexcept{
  std::lock_guard lock(mutex);
  incrementSaturated(preparedNativeRetiredCount);
  if (headCommitMeasurementActive)
  {
    const auto now = std::chrono::steady_clock::now();
    if (preparedNativeRetireFirstAt == std::chrono::steady_clock::time_point{})
    {
      preparedNativeRetireFirstAt = now;
    }
    preparedNativeRetireLastAt = now;
  }
}

bool RollingSlotCommitGate::headCommitDiagnosticsEnabled() const noexcept{
  return headCommitDiagnosticsActive.load(std::memory_order_acquire);
}

void RollingSlotCommitGate::notePreparedSlotFinished() noexcept{
  std::lock_guard lock(mutex);
  const auto now = std::chrono::steady_clock::now();
  accountPreparedWorkUntil(now);
  preparedWorkFinished = true;
  preparedWorkFinishedAt = now;
  preparedIdleIntervalActive = false;
  if (activePreparedWorkCount == 0 && !headCommitMeasurementActive)
  {
    preparedWorkAccountingAt = {};
  }
  condition.notify_all();
}

bool RollingSlotCommitGate::claimPreparedReadinessHook() noexcept{
  std::lock_guard lock(mutex);
  if (
    preparedValidationStarted || preparedNoWorkReady || preparedReadinessHookClaimed
    || abortPrepared.load(std::memory_order_acquire))
  {
    return false;
  }
  preparedReadinessHookClaimed = true;
  return true;
}

bool RollingSlotCommitGate::notePreparedWorkStarted(const bool publishReadiness) noexcept{
  std::lock_guard lock(mutex);
  const auto now = std::chrono::steady_clock::now();
  if (abortPrepared.load(std::memory_order_acquire) || preparedNoWorkReady)
  {
    return false;
  }
  accountPreparedWorkUntil(now);
  if (activePreparedWorkCount == 0)
  {
    preparedWorkAccountingAt = now;
    preparedIdleIntervalActive = false;
  }
  ++activePreparedWorkCount;
  incrementSaturated(preparedWorkStartedCount);
  if (publishReadiness && !preparedValidationStarted)
  {
    preparedValidationStarted = true;
    preparedWorkStartedAt = now;
    condition.notify_all();
  }
  return true;
}

bool RollingSlotCommitGate::notePreparedNoWorkReady() noexcept{
  std::lock_guard lock(mutex);
  if (
    preparedValidationStarted || preparedNoWorkReady || preparedWorkFinished
    || abortPrepared.load(std::memory_order_acquire))
  {
    return false;
  }
  preparedNoWorkReady = true;
  condition.notify_all();
  return true;
}

void RollingSlotCommitGate::notePreparedLeaseReady() noexcept{
  {
    const std::lock_guard lock(mutex);
    preparedLeaseReady = true;
  }
  condition.notify_all();
}

void RollingSlotCommitGate::notePreparedWorkFinished() noexcept{
  std::lock_guard lock(mutex);
  const auto now = std::chrono::steady_clock::now();
  accountPreparedWorkUntil(now);
  if (activePreparedWorkCount > 0)
  {
    --activePreparedWorkCount;
    incrementSaturated(preparedWorkFinishedCount);
    if (activePreparedWorkCount == 0)
    {
      if (
        headCommitMeasurementActive && preparedValidationStarted && !preparedNoWorkReady
        && !preparedWorkFinished)
      {
        preparedWorkAccountingAt = now;
        preparedIdleIntervalActive = true;
        if (preparedIdleTransitionCount < std::numeric_limits<qint64>::max())
        {
          ++preparedIdleTransitionCount;
        }
      }
      else
      {
        preparedWorkAccountingAt = {};
        preparedIdleIntervalActive = false;
      }
    }
  }
}

RollingSlotCommitGate::HeadCommitMeasurementSnapshot RollingSlotCommitGate::beginHeadCommitMeasurement(
  const QVector<PreparedQueueDeviceObservation>& initialQueueObservations) noexcept{
  std::lock_guard lock(mutex);
  const auto now = std::chrono::steady_clock::now();
  accountPreparedWorkUntil(now);
  resetPreparedQueueAggregationLocked();
  for (const PreparedQueueDeviceObservation& observation : initialQueueObservations)
  {
    updatePreparedQueueAggregationLocked(
      observation.deviceSlot,
      observation.valid,
      observation.queuedMetadataValidations,
      observation.metadataDispatchBlocked);
  }
  HeadCommitMeasurementSnapshot snapshot;
  snapshot.preparedReadyAtStart = preparedValidationStarted || preparedNoWorkReady;
  snapshot.preparedActiveAtStart = activePreparedWorkCount > 0;
  snapshot.preparedLeaseCount = preparedLeaseCount;
  snapshot.preparedLeaseCountKnown = preparedLeaseCountKnown;
  snapshot.preparedWorkStartedBegin = preparedWorkStartedCount;
  snapshot.preparedWorkFinishedBegin = preparedWorkFinishedCount;
  snapshot.preparedActiveWorkersBegin = activePreparedWorkCount;
  snapshot.preparedNativeStartedBegin = preparedNativeStartedCount;
  snapshot.preparedNativeRetiredBegin = preparedNativeRetiredCount;
  snapshot.preparedNativeCohortKnown = preparedNativeCohortKnown;
  headCommitStartedAt = now;
  headCommitMeasurementActive = true;
  headCommitDiagnosticsActive.store(true, std::memory_order_release);
  preparedWorkOverlapDuration = {};
  preparedIdleDuration = {};
  preparedFeederEmptyIdleDuration = {};
  preparedSchedulerQueuedIdleDuration = {};
  preparedSchedulerBlockedIdleDuration = {};
  preparedUnknownIdleDuration = {};
  preparedFeederPhaseIdleDuration.fill({});
  preparedIdleTransitionCount = 0;
  preparedIdleIntervalActive =
    activePreparedWorkCount == 0 && preparedValidationStarted && !preparedNoWorkReady
    && !preparedWorkFinished;
  if (preparedIdleIntervalActive
      && preparedIdleTransitionCount < std::numeric_limits<qint64>::max())
  {
    ++preparedIdleTransitionCount;
  }
  if (activePreparedWorkCount > 0 || preparedIdleIntervalActive)
  {
    preparedWorkAccountingAt = now;
  }
  else
  {
    preparedWorkAccountingAt = {};
  }
  return snapshot;
}

RollingSlotCommitGate::HeadCommitMeasurementSnapshot RollingSlotCommitGate::finishHeadCommitMeasurement() noexcept{
  std::lock_guard lock(mutex);
  const auto now = std::chrono::steady_clock::now();
  accountPreparedWorkUntil(now);
  headCommitMeasurementActive = false;
  headCommitDiagnosticsActive.store(false, std::memory_order_release);
  HeadCommitMeasurementSnapshot snapshot;
  snapshot.preparedFinishedBeforeCommitEnd = preparedWorkFinished;
  snapshot.preparedLeaseCount = preparedLeaseCount;
  snapshot.preparedLeaseCountKnown = preparedLeaseCountKnown;
  snapshot.preparedWorkStartedEnd = preparedWorkStartedCount;
  snapshot.preparedWorkFinishedEnd = preparedWorkFinishedCount;
  snapshot.preparedActiveWorkersEnd = activePreparedWorkCount;
  snapshot.preparedNativeStartedEnd = preparedNativeStartedCount;
  snapshot.preparedNativeRetiredEnd = preparedNativeRetiredCount;
  snapshot.preparedNativeCohortKnown = preparedNativeCohortKnown;
  const bool sealedNativeCohort =
    preparedCohortSealed && preparedLeaseCountKnown && preparedNativeCohortKnown
    && preparedLeaseCount > 0
    && preparedNativeStartedCount == preparedLeaseCount
    && preparedNativeRetiredCount == preparedLeaseCount
    && preparedWorkStartedCount == preparedLeaseCount
    && preparedWorkFinishedCount == preparedLeaseCount && activePreparedWorkCount == 0;
  snapshot.preparedCohortExhaustionWitness = sealedNativeCohort;
  snapshot.preparedNativeStartFirstElapsedNs =
    elapsedNanoseconds(headCommitStartedAt, preparedNativeStartFirstAt);
  snapshot.preparedNativeStartLastElapsedNs =
    elapsedNanoseconds(headCommitStartedAt, preparedNativeStartLastAt);
  snapshot.preparedNativeRetireFirstElapsedNs =
    elapsedNanoseconds(headCommitStartedAt, preparedNativeRetireFirstAt);
  snapshot.preparedNativeRetireLastElapsedNs =
    elapsedNanoseconds(headCommitStartedAt, preparedNativeRetireLastAt);
  snapshot.preparedOverlapNs = preparedWorkOverlapNanosecondsLocked();
  const auto durationToNanoseconds = [](const std::chrono::steady_clock::duration duration) {
    const auto nanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>(duration);
    return nanoseconds.count() <= 0
             ? qint64{0}
             : nanoseconds.count() > std::numeric_limits<qint64>::max()
                 ? std::numeric_limits<qint64>::max()
                 : nanoseconds.count();
  };
  snapshot.preparedIdleNs = durationToNanoseconds(preparedIdleDuration);
  snapshot.preparedFeederEmptyIdleNs = durationToNanoseconds(preparedFeederEmptyIdleDuration);
  snapshot.preparedSchedulerQueuedIdleNs =
    durationToNanoseconds(preparedSchedulerQueuedIdleDuration);
  snapshot.preparedSchedulerBlockedIdleNs =
    durationToNanoseconds(preparedSchedulerBlockedIdleDuration);
  snapshot.preparedUnknownIdleNs = durationToNanoseconds(preparedUnknownIdleDuration);
  for (std::size_t index = 0; index < kRollingPreparedFeederPhaseCount; ++index)
  {
    snapshot.preparedFeederPhaseIdleNs[index] =
      durationToNanoseconds(preparedFeederPhaseIdleDuration.at(index));
  }
  snapshot.preparedIdleTransitions = preparedIdleTransitionCount;
  preparedIdleIntervalActive = false;
  preparedWorkAccountingAt = {};
  preparedNativeStartFirstAt = {};
  preparedNativeStartLastAt = {};
  preparedNativeRetireFirstAt = {};
  preparedNativeRetireLastAt = {};
  return snapshot;
}

qint64 RollingSlotCommitGate::preparedWorkOverlapNanosecondsLocked() const noexcept{
  const auto nanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>(
    preparedWorkOverlapDuration);
  if (nanoseconds.count() <= 0)
  {
    return 0;
  }
  return nanoseconds.count() > std::numeric_limits<qint64>::max()
           ? std::numeric_limits<qint64>::max()
           : nanoseconds.count();
}

qint64 RollingSlotCommitGate::preparedWorkOverlap() noexcept{
  std::lock_guard lock(mutex);
  const qint64 nanoseconds = preparedWorkOverlapNanosecondsLocked();
  if (nanoseconds <= 0)
  {
    return 0;
  }
  return nanoseconds / 1'000'000;
}

bool RollingSlotCommitGate::claimReturnedNotification() noexcept{
  bool expected = false;
  return returnedNotificationClaimed.compare_exchange_strong(
    expected, true, std::memory_order_acq_rel, std::memory_order_acquire);
}

void RollingSlotCommitGate::requestPreparedAbort() noexcept{
  if (progressPublicationState)
  {
    progressPublicationState->close();
  }
  {
    // Store under the gate mutex so a waiter between its predicate check
    // and its sleep cannot miss this wake-up. The stop callbacks below run
    // outside the lock: they may publish a completion that takes this gate.
    const std::lock_guard lock(mutex);
    abortPrepared.store(true, std::memory_order_release);
  }
  static_cast<void>(preparedStopSource.request_stop());
  condition.notify_all();
}

void RollingSlotCommitGate::publishAdaptivePolicy(
  const RollingAdaptivePolicyState& policy,
  const qint64 targetCandidates,
  const qint64 sourceSequence,
  const double metadataThroughputReference,
  const qint64 observedP95WalBytesPerRow,
  const qint64 observedP95CandidateBytes,
  const int walSampleCount,
  const int writerBacklogSamples,
  const QVector<qint64>& walBytesPerRowSamples,
  const QVector<qint64>& candidateBytesSamples) noexcept{
  std::lock_guard lock(mutex);
  if (adaptivePolicyPublication.has_value()
      && adaptivePolicyPublication->sourceSequence >= sourceSequence)
  {
    return;
  }
  adaptivePolicyPublication = AdaptivePolicyPublication{
    .policy = policy,
    .targetCandidates = targetCandidates,
    .sourceSequence = sourceSequence,
    .metadataThroughputReference = metadataThroughputReference,
    .observedP95WalBytesPerRow = observedP95WalBytesPerRow,
    .observedP95CandidateBytes = observedP95CandidateBytes,
    .walSampleCount = walSampleCount,
    .writerBacklogSamples = writerBacklogSamples,
    .walBytesPerRowSamples = walBytesPerRowSamples,
    .candidateBytesSamples = candidateBytesSamples,
  };
  condition.notify_all();
}

std::optional<RollingSlotCommitGate::AdaptivePolicyPublication> RollingSlotCommitGate::takeAdaptivePolicy() noexcept{
  std::lock_guard lock(mutex);
  if (!adaptivePolicyPublication.has_value())
  {
    return std::nullopt;
  }
  std::optional<AdaptivePolicyPublication> publication =
    std::move(adaptivePolicyPublication);
  adaptivePolicyPublication.reset();
  return publication;
}

qint64 RollingOperationCoordinator::reserveSequence(){
  std::lock_guard lock(mutex);
  return nextSequence++;
}

quint64 RollingOperationCoordinator::reserveTelemetryRevision() noexcept{
  return nextTelemetryRevision.fetch_add(1, std::memory_order_relaxed);
}

quint64 RollingOperationCoordinator::currentTelemetryRevision() const noexcept{
  return nextTelemetryRevision.load(std::memory_order_relaxed) - 1;
}

qint64 RollingOperationCoordinator::monotonicMilliseconds(
  const std::function<qint64()>& overrideClock) const{
  return overrideClock ? overrideClock() : operationClock.elapsed();
}

RollingRateWindowSnapshot RollingOperationCoordinator::appendRateSample(
  const RollingRateWindowPoint& sample){
  std::lock_guard lock(mutex);
  if (!rateSamples.isEmpty() && sample.elapsedMs < rateSamples.constLast().elapsedMs)
  {
    return ScanWorker::calculateRollingRateWindow(rateSamples);
  }
  RollingRateWindowPoint monotonic = sample;
  if (!rateSamples.isEmpty())
  {
    monotonic.validatedCandidates = qMax(
      monotonic.validatedCandidates, rateSamples.constLast().validatedCandidates);
    monotonic.reusedHashes = qMax(
      monotonic.reusedHashes, rateSamples.constLast().reusedHashes);
    monotonic.contentHashedFiles = qMax(
      monotonic.contentHashedFiles, rateSamples.constLast().contentHashedFiles);
    monotonic.contentHashedBytes = qMax(
      monotonic.contentHashedBytes, rateSamples.constLast().contentHashedBytes);
  }
  if (!rateSamples.isEmpty()
      && monotonic.elapsedMs == rateSamples.constLast().elapsedMs)
  {
    rateSamples.last() = monotonic;
  }
  else
  {
    rateSamples.push_back(monotonic);
  }
  const qint64 cutoff = qMax<qint64>(0, monotonic.elapsedMs - 60'000);
  while (rateSamples.size() > 2 && rateSamples.at(1).elapsedMs <= cutoff)
  {
    rateSamples.removeFirst();
  }
  return ScanWorker::calculateRollingRateWindow(rateSamples);
}

RollingRateWindowSnapshot RollingOperationCoordinator::currentRate() const{
  std::lock_guard lock(mutex);
  return ScanWorker::calculateRollingRateWindow(rateSamples);
}

RollingRateWindowPoint RollingOperationCoordinator::currentPoint() const{
  std::lock_guard lock(mutex);
  return rateSamples.isEmpty() ? RollingRateWindowPoint{} : rateSamples.constLast();
}

void RollingOperationCoordinator::appendProgressSample(
  const qint64 sessionId, const int generation, const qint64 elapsedMs, const qint64 processed){
  if (elapsedMs < 0 || processed < 0)
  {
    return;
  }
  std::lock_guard lock(mutex);
  if (sessionId != progressSampleSessionId || generation != progressSampleGeneration)
  {
    // The checked count restarts with every durable session and plan generation.
    progressSamples.clear();
    progressSampleSessionId = sessionId;
    progressSampleGeneration = generation;
  }
  if (processed == 0)
  {
    // Rediscovery before the first check is not checking time.
    return;
  }
  if (!progressSamples.isEmpty())
  {
    const ProgressSample& previous = progressSamples.constLast();
    if (elapsedMs < previous.elapsedMs || processed <= previous.processed)
    {
      return;
    }
  }
  progressSamples.push_back(ProgressSample{elapsedMs, processed});
  // Retain a little history beyond the advertised 60-second window so the
  // first sample on the boundary remains a useful stable-rate anchor.
  const qint64 cutoff = qMax<qint64>(0, elapsedMs - 60'000);
  while (progressSamples.size() > 3 && progressSamples.at(1).elapsedMs <= cutoff)
  {
    progressSamples.removeFirst();
  }
}

RollingOperationCoordinator::ProgressEtaSnapshot RollingOperationCoordinator::progressEta(
  const qint64 elapsedMs,
  const qint64 processed,
  const qint64 plannedTotal,
  const bool plannedTotalFinal,
  const qint64 processedBaseline,
  const bool processedBaselineKnown) const{
  // `processed` only sizes the remaining work. The rate comes from the
  // sample history alone, so callers may count in other units.
  ProgressEtaSnapshot snapshot;
  const qint64 effectiveProcessed = planProcessedWithBaseline(
    processed, processedBaseline, processedBaselineKnown);
  if (!plannedTotalFinal || elapsedMs < 10'000 || plannedTotal <= 0 || processed < 0)
  {
    return snapshot;
  }

  std::lock_guard lock(mutex);
  if (progressSamples.size() < 3)
  {
    return snapshot;
  }
  // Heartbeats and routine pipeline wait labels must not keep an old rate
  // alive through a stalled native call or writer. Judge freshness from both
  // strictly advancing unique-checked samples and strictly advancing
  // validation/hashing counters so a slow slot whose 8,192-key live tracker
  // is full keeps its ETA while real validation events are still arriving,
  // yet still blanks after 15 s of genuine inactivity.
  qint64 lastActivityMs = progressSamples.constLast().elapsedMs;
  if (!rateSamples.isEmpty())
  {
    const RollingRateWindowPoint& latestRate = rateSamples.constLast();
    if (latestRate.validatedCandidates > 0 || latestRate.reusedHashes > 0
        || latestRate.contentHashedFiles > 0 || latestRate.contentHashedBytes > 0)
    {
      qsizetype earliestMatching = rateSamples.size() - 1;
      while (earliestMatching > 0)
      {
        const RollingRateWindowPoint& previous = rateSamples.at(earliestMatching - 1);
        if (previous.validatedCandidates != latestRate.validatedCandidates
            || previous.reusedHashes != latestRate.reusedHashes
            || previous.contentHashedFiles != latestRate.contentHashedFiles
            || previous.contentHashedBytes != latestRate.contentHashedBytes)
        {
          break;
        }
        --earliestMatching;
      }
      const qint64 validationActivityMs = rateSamples.at(earliestMatching).elapsedMs;
      if (validationActivityMs <= elapsedMs)
      {
        lastActivityMs = qMax(lastActivityMs, validationActivityMs);
      }
    }
  }
  if (elapsedMs - lastActivityMs >= 15'000)
  {
    return snapshot;
  }
  const ProgressSample& oldest = progressSamples.constFirst();
  const qint64 elapsedSinceOldest = elapsedMs - oldest.elapsedMs;
  const qint64 processedSinceOldest = progressSamples.constLast().processed - oldest.processed;
  if (elapsedSinceOldest < 10'000 || processedSinceOldest <= 0)
  {
    return snapshot;
  }
  if (effectiveProcessed >= plannedTotal)
  {
    snapshot.estimatedRemainingMs = 0;
    snapshot.stable = true;
    return snapshot;
  }

  const long double ratePerMillisecond =
    static_cast<long double>(processedSinceOldest)
    / static_cast<long double>(elapsedSinceOldest);
  if (!(ratePerMillisecond > 0.0L))
  {
    return snapshot;
  }
  const qint64 remaining = qMax<qint64>(0, plannedTotal - effectiveProcessed);
  const long double estimate = static_cast<long double>(remaining) / ratePerMillisecond;
  if (estimate >= static_cast<long double>(std::numeric_limits<qint64>::max()))
  {
    snapshot.estimatedRemainingMs = std::numeric_limits<qint64>::max();
  }
  else
  {
    snapshot.estimatedRemainingMs = qMax<qint64>(0, static_cast<qint64>(std::ceil(estimate)));
  }
  snapshot.stable = true;
  return snapshot;
}

RollingOperationCoordinator::RollingOperationCoordinator(){
  operationClock.start();
  rateSamples.push_back(RollingRateWindowPoint{});
}

void PreparedLeaseRecoveryState::capture(const qint64 newSessionId, const qint64 newRunId, QVector<qint64> ids){
  if (newSessionId <= 0 || newRunId <= 0 || ids.isEmpty())
  {
    return;
  }
  std::ranges::sort(ids);
  ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
  std::lock_guard lock(mutex);
  if (!pending.has_value())
  {
    pending = PreparedLeaseRecoverySnapshot{newSessionId, newRunId, std::move(ids)};
    return;
  }
  // A Prepared resource has one bounded exact-prefix return. A different
  // session or reserved run here would indicate that the resource was
  // reused incorrectly; keep the first proof rather than replacing it with
  // a later successor.
  if (pending->sessionId != newSessionId || pending->runId != newRunId)
  {
    qCWarning(dedup::diagnostics::scan).noquote()
      << QStringLiteral(
           "Prepared exact lease recovery received a different session or run while pending.");
    return;
  }
  QSet<qint64> merged(pending->fileIds.cbegin(), pending->fileIds.cend());
  for (const qint64 id : std::as_const(ids))
  {
    merged.insert(id);
  }
  pending->fileIds = QVector<qint64>(merged.cbegin(), merged.cend());
  std::ranges::sort(pending->fileIds);
}

std::optional<PreparedLeaseRecoverySnapshot> PreparedLeaseRecoveryState::snapshot() const{
  std::lock_guard lock(mutex);
  return pending;
}

void PreparedLeaseRecoveryState::clear(){
  std::lock_guard lock(mutex);
  pending.reset();
}

}  // namespace scan_internal

using namespace scan_internal;

qint64 ScanWorker::OperationResources::DurableBreakdown::add(const qint64 current, const qint64 delta){
  return delta >= 0
    ? (delta > std::numeric_limits<qint64>::max() - current
        ? std::numeric_limits<qint64>::max() : current + delta)
    : qMax<qint64>(0, current + delta);
}

quint64 ScanWorker::OperationResources::DurableBreakdown::currentRevision() const{
  std::lock_guard lock(mutex);
  return revision;
}

void ScanWorker::OperationResources::DurableBreakdown::bindContext(const qint64 sessionId, const quint64 dataEpoch, const int planGeneration){
  std::lock_guard lock(mutex);
  if (sessionId <= 0 || planGeneration <= 0
      || (epoch != 0 && dataEpoch < epoch)
      || (dataEpoch == epoch && sessionId < session)
      || (dataEpoch == epoch && sessionId == session && planGeneration < generation))
  {
    // A late Prepared/Head slot from an older context must not erase a
    // newer operation's committed frontier. Context replacement is
    // monotonic by authorization epoch, then durable session, then plan
    // generation; a genuinely new operation advances the epoch.
    return;
  }
  if (session == sessionId && epoch == dataEpoch && generation == planGeneration)
  {
    return;
  }
  value.reset();
  committedFilesByScope.clear();
  appendSequence = 0;
  uniqueChecked = {};
  ++uniqueRevision;
  session = sessionId;
  epoch = dataEpoch;
  generation = planGeneration;
  uniqueProgress.bindContext({sessionId, dataEpoch, planGeneration});
  uniqueReceiptAdmissionOpen = true;
  ++revision;
}

std::optional<std::pair<dedup::DiscoveryProgress, quint64>> ScanWorker::OperationResources::DurableBreakdown::currentSnapshot(
  const qint64 sessionId, const quint64 dataEpoch, const int planGeneration) const{
  std::lock_guard lock(mutex);
  if (!value || session != sessionId || epoch != dataEpoch || generation != planGeneration)
  {
    return std::nullopt;
  }
  return std::pair{*value, appendSequence};
}

bool ScanWorker::OperationResources::DurableBreakdown::seed(const dedup::DiscoveryProgress& progress, const qint64 sessionId,
          const quint64 dataEpoch, const int planGeneration,
          const quint64 sequence, const quint64 beforeQueryRevision){
  std::lock_guard lock(mutex);
  if (sessionId <= 0 || planGeneration <= 0
      || (epoch != 0 && dataEpoch < epoch)
      || (dataEpoch == epoch && sessionId < session)
      || (dataEpoch == epoch && sessionId == session && planGeneration < generation))
  {
    return false;
  }
  if (revision != beforeQueryRevision
      || (value && session == sessionId && epoch == dataEpoch
          && generation == planGeneration && sequence < appendSequence))
  {
    // A producer receipt overtook this query's delivery. Retain that
    // newer summary instead of relabelling a stale read with a new version.
    return false;
  }
  const bool sameIdentity = session == sessionId && epoch == dataEpoch
    && generation == planGeneration;
  QHash<QByteArray, qint64> knownCommittedFiles;
  if (sameIdentity && value)
  {
    for (const auto& volume : value->volumes)
    {
      knownCommittedFiles.insert(volume.volumeKey, volume.filesProcessed);
    }
  }
  else
  {
    committedFilesByScope.clear();
  }
  value = progress;
  const bool invalidatedPlan = !progress.candidateCountValid
    && progress.candidatePlanState == dedup::DiscoveryCandidatePlanState::Partial
    && !progress.uniqueCheckedCountValid;
  uniqueReceiptAdmissionOpen = !invalidatedPlan;
  // Retired frontier rows need not remain in the database aggregate.
  // Preserve observed operation-local commits, never invent historical
  // per-volume counts that the aggregate did not supply.
  for (auto& volume : value->volumes)
  {
    volume.filesProcessed = qMax(volume.filesProcessed, knownCommittedFiles.value(volume.volumeKey));
  }
  const ScanUniqueCheckedSnapshot seededUnique{
    .sessionId = sessionId,
    .dataEpoch = dataEpoch,
    .generation = planGeneration,
    .count = progress.uniqueCheckedCountValid
      ? qMax<qint64>(0, progress.uniqueCheckedCount) : 0,
    .known = progress.uniqueCheckedCountValid,
    .authoritative = true,
    .revision = uniqueRevision + 1,
  };
  const bool uniqueIdentityChanged =
    !uniqueChecked.authoritative
    || uniqueChecked.sessionId != seededUnique.sessionId
    || uniqueChecked.dataEpoch != seededUnique.dataEpoch
    || uniqueChecked.generation != seededUnique.generation;
  const bool uniqueWouldRegress =
    uniqueChecked.authoritative
    && uniqueChecked.sessionId == seededUnique.sessionId
    && uniqueChecked.dataEpoch == seededUnique.dataEpoch
    && uniqueChecked.generation == seededUnique.generation
    && uniqueChecked.known
    && (!seededUnique.known || seededUnique.count < uniqueChecked.count);
  if (invalidatedPlan || uniqueIdentityChanged || !uniqueWouldRegress
      && (uniqueChecked.known != seededUnique.known
          || uniqueChecked.count != seededUnique.count
          || !uniqueChecked.authoritative))
  {
    uniqueChecked = seededUnique;
    uniqueRevision = seededUnique.revision;
  }
  uniqueProgress.bindContext({sessionId, dataEpoch, planGeneration});
  if (invalidatedPlan)
  {
    // This fresh, revision-checked SQL response explicitly revokes the
    // plan proof. Unlike an unknown-count receipt, it must retract the
    // previous known count and every live slot token. Late writer/slot
    // callbacks cannot reopen admission until a valid durable seed or a
    // newer context is accepted.
    uniqueProgress.invalidate({sessionId, dataEpoch, planGeneration});
  }
  else
  {
    uniqueProgress.seedDurable(uniqueChecked);
  }
  uniqueChecked.provisionalCount = uniqueProgress.snapshot().provisionalCount;
  session = sessionId;
  epoch = dataEpoch;
  generation = planGeneration;
  appendSequence = sequence;
  ++revision;
  return true;
}

void ScanWorker::OperationResources::DurableBreakdown::invalidate(){
  std::lock_guard lock(mutex);
  value.reset();
  committedFilesByScope.clear();
  uniqueChecked = {};
  uniqueProgress.invalidate({session, epoch, generation});
  uniqueReceiptAdmissionOpen = false;
  ++uniqueRevision;
  ++revision;
}

void ScanWorker::OperationResources::DurableBreakdown::applyUniqueCheckedReceipt(
  const dedup::CandidateMembershipCheckDelta& receipt,
  const qint64 sessionId,
  const quint64 dataEpoch,
  const int planGeneration,
  const std::optional<dedup::ScanUniqueCheckedSlotToken>& slot,
  const QVector<QByteArray>& committedKeys,
  const bool cancellationBoundary){
  std::lock_guard lock(mutex);
  // The membership receipt is an independent committed ledger.  Journal
  // fast paths can settle a candidate page without producing a directory
  // frontier snapshot, so do not discard a valid receipt merely because
  // the optional detailed `value` has not been seeded for this context.
  if (!uniqueReceiptAdmissionOpen
      || session != sessionId || epoch != dataEpoch || generation != planGeneration)
  {
    return;
  }
  const bool known = receipt.uniqueCheckedCountValid;
  const qint64 count = known ? qMax<qint64>(0, receipt.uniqueCheckedCount) : 0;
  if (uniqueChecked.authoritative
      && (uniqueChecked.sessionId != sessionId
          || uniqueChecked.dataEpoch != dataEpoch
          || uniqueChecked.generation != planGeneration))
  {
    return;
  }
  if (uniqueChecked.authoritative && uniqueChecked.known
      && (!known || count < uniqueChecked.count))
  {
    // A delayed/unknown receipt must not roll back a committed high-water
    // count from the same plan identity.
    return;
  }
  const bool changed =
    !uniqueChecked.authoritative
    || uniqueChecked.sessionId != sessionId
    || uniqueChecked.dataEpoch != dataEpoch
    || uniqueChecked.generation != planGeneration
    || uniqueChecked.count != count
    || uniqueChecked.known != known;
  ScanUniqueCheckedSnapshot durable{
    .sessionId = sessionId, .dataEpoch = dataEpoch, .generation = planGeneration,
    .count = count, .known = known, .authoritative = true,
    .revision = uniqueRevision + 1,
  };
  if (cancellationBoundary)
  {
    // No new validation is admissible after this terminal boundary.
    // Invalidate old tokens and retract both unpublished slot prefixes;
    // the successful cancellation receipt is now the entire known base.
    uniqueProgress.invalidate({sessionId, dataEpoch, planGeneration});
  }
  // This method is called on the sole writer immediately after COMMIT.
  // Reconcile the exact committed prefix before publishing its count, so
  // a reader can never combine a new durable base with those same keys
  // still counted as provisional validation work.
  const bool reconciled = slot
    ? uniqueProgress.reconcileCommitted(*slot, durable, committedKeys)
    : uniqueProgress.seedDurable(durable);
  if (slot && !reconciled && !uniqueProgress.isInvalidated())
  {
    // A telemetry failure cannot interfere with a successful data commit.
    // Drop the live prefix rather than count its keys a second time.
    uniqueProgress.invalidate({sessionId, dataEpoch, planGeneration});
    qCWarning(dedup::diagnostics::scan)
      << "unique_checked_live_prefix_invalidated" << sessionId << planGeneration;
  }
  if (!changed && !reconciled)
  {
    return;
  }
  uniqueChecked.sessionId = sessionId;
  uniqueChecked.dataEpoch = dataEpoch;
  uniqueChecked.generation = planGeneration;
  uniqueChecked.count = receipt.uniqueCheckedCountValid ? count : 0;
  uniqueChecked.known = known;
  uniqueChecked.authoritative = true;
  uniqueChecked.provisionalCount = uniqueProgress.snapshot().provisionalCount;
  uniqueChecked.revision = ++uniqueRevision;
  ++revision;
}

std::optional<dedup::ScanUniqueCheckedSlotToken> ScanWorker::OperationResources::DurableBreakdown::beginUniqueSlot(){
  std::lock_guard lock(mutex);
  return uniqueReceiptAdmissionOpen ? uniqueProgress.beginSlot() : std::nullopt;
}

ScanUniqueCheckedSnapshot ScanWorker::OperationResources::DurableBreakdown::currentUniqueSnapshot() const{
  std::lock_guard lock(mutex);
  auto snapshot = uniqueChecked;
  snapshot.provisionalCount = uniqueProgress.snapshot().provisionalCount;
  return snapshot;
}

dedup::ScanUniqueCheckedRecordResult ScanWorker::OperationResources::DurableBreakdown::recordUniqueCompletion(const dedup::ScanUniqueCheckedSlotToken& slot,
                            const QByteArray& key,
                            const dedup::ScanUniqueCheckedLeaseHint& hint){
  std::lock_guard lock(mutex);
  if (!uniqueReceiptAdmissionOpen)
  {
    return dedup::ScanUniqueCheckedRecordResult::Rejected;
  }
  const auto recorded = uniqueProgress.recordCompleted(slot, key, hint);
  if (recorded == dedup::ScanUniqueCheckedRecordResult::Recorded)
  {
    uniqueChecked.provisionalCount = uniqueProgress.snapshot().provisionalCount;
    uniqueChecked.revision = ++uniqueRevision;
    ++revision;
  }
  return recorded;
}

void ScanWorker::OperationResources::DurableBreakdown::abandonUniqueSlot(const dedup::ScanUniqueCheckedSlotToken& slot){
  std::lock_guard lock(mutex);
  if (uniqueProgress.abandonSlot(slot))
  {
    uniqueChecked.provisionalCount = uniqueProgress.snapshot().provisionalCount;
    uniqueChecked.revision = ++uniqueRevision;
    ++revision;
  }
}

void ScanWorker::OperationResources::DurableBreakdown::delta(const qint64 sessionId, const quint64 dataEpoch, const int planGeneration,
           const int scopeOrdinal,
           const qint64 completed, const qint64 pending, const qint64 rejected,
           const qint64 filesPending, const quint64 sequence){
  std::lock_guard lock(mutex);
  if (!value || session != sessionId || epoch != dataEpoch || generation != planGeneration
      || (sequence > 0 && sequence <= appendSequence))
  {
    return;
  }
  auto scope = std::find_if(value->scopes.begin(), value->scopes.end(),
    [scopeOrdinal](const auto& item) { return item.ordinal == scopeOrdinal; });
  if (scope == value->scopes.end())
  {
    return;
  }
  value->directoriesCompleted = add(value->directoriesCompleted, completed);
  value->directoriesPending = add(value->directoriesPending, pending);
  value->directoriesRejected = add(value->directoriesRejected, rejected);
  value->filesPending = add(value->filesPending, filesPending);
  scope->directoriesCompleted = add(scope->directoriesCompleted, completed);
  scope->directoriesPending = add(scope->directoriesPending, pending);
  scope->directoriesRejected = add(scope->directoriesRejected, rejected);
  scope->filesPending = add(scope->filesPending, filesPending);
  for (auto& volume : value->volumes)
  {
    if (volume.volumeKey == scope->volumeKey)
    {
      volume.directoriesCompleted = add(volume.directoriesCompleted, completed);
      volume.directoriesPending = add(volume.directoriesPending, pending);
      volume.directoriesRejected = add(volume.directoriesRejected, rejected);
      volume.filesPending = add(volume.filesPending, filesPending);
      break;
    }
  }
  appendSequence = qMax(appendSequence, sequence);
  if (completed != 0 || pending != 0 || rejected != 0 || filesPending != 0)
  {
    ++revision;
  }
}

void ScanWorker::OperationResources::DurableBreakdown::completeFiles(const qint64 sessionId, const quint64 dataEpoch,
                   const int planGeneration,
                   const QHash<int, qint64>& counts,
                   const dedup::DirectoryCompletionDrainResult& directories){
  std::lock_guard lock(mutex);
  if (!value || session != sessionId || epoch != dataEpoch || generation != planGeneration)
  {
    return;
  }
  bool changed = false;
  for (auto& scope : value->scopes)
  {
    const qint64 completed = counts.value(scope.ordinal);
    const qint64 directoriesCompleted = directories.directoriesCompletedByScope.value(scope.ordinal);
    const qint64 directoriesRejected = directories.directoriesRejectedByScope.value(scope.ordinal);
    const qint64 directoriesPending = -(directoriesCompleted + directoriesRejected);
    if (completed <= 0 && directoriesPending == 0)
    {
      continue;
    }
    changed = true;
    value->directoriesCompleted = add(value->directoriesCompleted, directoriesCompleted);
    value->directoriesRejected = add(value->directoriesRejected, directoriesRejected);
    value->directoriesPending = add(value->directoriesPending, directoriesPending);
    scope.directoriesCompleted = add(scope.directoriesCompleted, directoriesCompleted);
    scope.directoriesRejected = add(scope.directoriesRejected, directoriesRejected);
    scope.directoriesPending = add(scope.directoriesPending, directoriesPending);
    value->filesProcessed = add(value->filesProcessed, completed);
    committedFilesByScope[scope.ordinal] = add(committedFilesByScope.value(scope.ordinal), completed);
    value->filesPending = add(value->filesPending, -completed);
    scope.filesPending = add(scope.filesPending, -completed);
    for (auto& volume : value->volumes)
    {
      if (volume.volumeKey == scope.volumeKey)
      {
        volume.directoriesCompleted = add(volume.directoriesCompleted, directoriesCompleted);
        volume.directoriesRejected = add(volume.directoriesRejected, directoriesRejected);
        volume.directoriesPending = add(volume.directoriesPending, directoriesPending);
        volume.filesProcessed = add(volume.filesProcessed, completed);
        volume.filesPending = add(volume.filesPending, -completed);
        break;
      }
    }
  }
  if (changed)
  {
    ++revision;
  }
}

void ScanWorker::OperationResources::RollingProgressSink::refreshExactPlanEta(ScanProgress& packet) const{
  if (!coordinator)
  {
    return;
  }
  const qint64 elapsedMs = qMax<qint64>(1, coordinator->monotonicMilliseconds(clock));
  const auto authoritativeProcessed =
    authoritativeUniqueCheckedProgress(packet.uniqueChecked);
  if (authoritativeProcessed.has_value())
  {
    // Sample before the plan closes too, so the ETA is warm at closure.
    coordinator->appendProgressSample(
      packet.uniqueChecked.sessionId, packet.uniqueChecked.generation, elapsedMs,
      *authoritativeProcessed);
  }
  if (!(packet.plannedTotalFinal || packet.plannedTotalProvisional))
  {
    return;
  }
  packet.elapsedMs = elapsedMs;
  const auto scanControl = control.lock();
  if ((scanControl && (scanControl->cancellationRequested()
        || scanControl->pauseRequested.load(std::memory_order_acquire)))
      || !routineScanWaitAllowsEta(packet.waitReason)
      || packet.cancellationStep != dedup::ScanCancellationStep::None
      || packet.phase == dedup::ScanPhase::Cancelling
      || packet.phase == dedup::ScanPhase::Finalizing)
  {
    packet.estimatedRemainingMs = -1;
    packet.etaStable = false;
    return;
  }
  if (!authoritativeProcessed.has_value())
  {
    // A final denominator without an exact committed membership snapshot
    // cannot produce a trustworthy ETA. Keep the samples intact for the
    // next authoritative publication.
    packet.estimatedRemainingMs = -1;
    packet.etaStable = false;
    return;
  }
  const auto eta = coordinator->progressEta(
    packet.elapsedMs, *authoritativeProcessed, packet.plannedTotal, true);
  packet.estimatedRemainingMs = eta.estimatedRemainingMs;
  packet.etaStable = eta.stable;
}

void ScanWorker::OperationResources::RollingProgressSink::drainFinalPublications(){
  for (;;)
  {
    ScanProgress next;
    std::function<void(const ScanProgress&)> publish;
    {
      std::lock_guard lock(mutex);
      if (!pendingFinalProgress.has_value())
      {
        finalPublicationActive = false;
        return;
      }
      next = std::move(*pendingFinalProgress);
      pendingFinalProgress.reset();
      publish = finalCallback;
    }
    if (publish)
    {
      publish(next);
    }
  }
}

void ScanWorker::OperationResources::RollingProgressSink::publishFinal(ScanProgress packet){
  bool ownsPublication = false;
  {
    std::lock_guard lock(mutex);
    // Internal worker packets normally have no controller provenance yet.
    // Bind it here before retaining the packet: discovery notifications
    // must work with the nonzero epoch used by the real controller too.
    if ((!packet.operationId.isEmpty() && packet.operationId != operationId)
        || (packet.dataEpoch != 0 && packet.dataEpoch != dataEpoch))
    {
      return;
    }
    packet.operationId = operationId;
    packet.dataEpoch = dataEpoch;
    if (latestFinalProgress.has_value() && packet.candidatePlanGeneration > 0
        && packet.candidatePlanGeneration < latestFinalProgress->candidatePlanGeneration)
    {
      // In particular, an old invalidation marker must not retire a
      // replacement plan that has already reached the foreground.
      return;
    }
    if (packet.candidatePlanInvalidated)
    {
      invalidatedPlanGeneration = qMax(
        qMax(invalidatedPlanGeneration, packet.candidatePlanGeneration),
        latestFinalProgress.has_value()
          ? latestFinalProgress->candidatePlanGeneration : 0);
      lastForwardedDiscoveryRevision = 0;
      lastForwardedDiscoveryPublicationMs = 0;
    }
    else if (packet.candidatePlanGeneration > invalidatedPlanGeneration)
    {
      invalidatedPlanGeneration = -1;
    }
    else if (invalidatedPlanGeneration >= 0)
    {
      // A late packet from a retired plan may still carry validation
      // progress, but cannot reinstate that plan's denominator or ETA.
      packet.discoveredCandidates = qMax<qint64>(0, packet.processed);
      packet.plannedTotal = packet.discoveredCandidates;
      packet.remainingKnown = 0;
      packet.plannedTotalFinal = false;
      packet.plannedTotalProvisional = false;
      packet.candidatePlanCountSessionWide = false;
      packet.processedBaseline = 0;
      packet.processedBaselineKnown = false;
      packet.estimatedRemainingMs = -1;
      packet.etaStable = false;
    }
    if (!packet.candidatePlanInvalidated && invalidatedPlanGeneration < 0
        && latestFinalProgress.has_value()
        && !latestFinalProgress->candidatePlanInvalidated
        && latestFinalProgress->dataEpoch == packet.dataEpoch
        && latestFinalProgress->candidatePlanGeneration
             == packet.candidatePlanGeneration)
    {
      packet.discoveredCandidates = qMax(
        packet.discoveredCandidates, latestFinalProgress->discoveredCandidates);
      if (latestFinalProgress->plannedTotalFinal)
      {
        packet.plannedTotalFinal = true;
        packet.plannedTotal = latestFinalProgress->plannedTotal;
      }
      else if (!packet.plannedTotalFinal
               && latestFinalProgress->plannedTotalProvisional)
      {
        // Only the discovery overlay owns the provisional marker; a
        // validation packet keeps the last accepted provisional total.
        packet.plannedTotalProvisional = true;
        packet.plannedTotal = qMax(packet.plannedTotal, latestFinalProgress->plannedTotal);
      }
      if (!packet.plannedTotalFinal)
      {
        packet.plannedTotal = qMax(packet.plannedTotal, packet.discoveredCandidates);
      }
      packet.candidatePlanCountSessionWide =
        packet.candidatePlanCountSessionWide
        || latestFinalProgress->candidatePlanCountSessionWide;
    }
    if (packet.plannedTotalFinal || packet.candidatePlanInvalidated)
    {
      packet.plannedTotalProvisional = false;
    }
    if (durableBreakdown)
    {
      durableBreakdown->overlay(packet);
    }
    normalizeScanPlanTelemetry(
      planProcessedWithBaseline(
        packet.processed, packet.processedBaseline, packet.processedBaselineKnown),
      packet.discoveredCandidates,
      packet.plannedTotal,
      packet.remainingKnown,
      packet.plannedTotalFinal,
      packet.candidatePlanCountSessionWide, packet.uniqueChecked);
    refreshExactPlanEta(packet);
    latestFinalProgress = packet;
    pendingFinalProgress = std::move(packet);
    if (!finalPublicationActive)
    {
      finalPublicationActive = true;
      ownsPublication = true;
    }
  }
  if (ownsPublication)
  {
    drainFinalPublications();
  }
}

bool ScanWorker::OperationResources::RollingProgressSink::publishDiscoveryOverlay(
  const qint64 session,
  const quint64 epoch,
  const int generation,
  const quint64 revision,
  const qint64 nowMs,
  const qint64 discovered,
  const QString& directory,
  const qint64 directoryEntries,
  const qint64 directoryFiles,
  const qint64 exactCount,
  const qint64 provisionalCount){
  ScanProgress overlay;
  bool ownsPublication = false;
  {
    std::lock_guard lock(mutex);
    if (forwardedSessionId != session || forwardedAuthorizationEpoch != epoch
        || forwardedCandidatePlanGeneration != generation)
    {
      forwardedSessionId = session;
      forwardedAuthorizationEpoch = epoch;
      forwardedCandidatePlanGeneration = generation;
      lastForwardedDiscoveryRevision = 0;
      lastForwardedDiscoveryPublicationMs = 0;
    }
    if (!latestFinalProgress.has_value() || revision == 0
        || generation <= invalidatedPlanGeneration
        || latestFinalProgress->candidatePlanInvalidated
        || revision <= lastForwardedDiscoveryRevision
        || (lastForwardedDiscoveryPublicationMs > 0
            && nowMs - lastForwardedDiscoveryPublicationMs < 1000
            && !(exactCount >= 0 && !latestFinalProgress->plannedTotalFinal)
            && (provisionalCount >= 0) == latestFinalProgress->plannedTotalProvisional))
    {
      return false;
    }
    overlay = *latestFinalProgress;
    if (overlay.dataEpoch != epoch
        || (generation > 0 && overlay.candidatePlanGeneration != generation))
    {
      return false;
    }
    overlay.discoveredCandidates = qMax(overlay.discoveredCandidates, discovered);
    if (exactCount >= 0)
    {
      overlay.plannedTotal = exactCount;
      overlay.plannedTotalFinal = true;
      overlay.candidatePlanCountSessionWide = true;
    }
    overlay.plannedTotalProvisional =
      !overlay.plannedTotalFinal && provisionalCount >= 0;
    if (overlay.plannedTotalProvisional)
    {
      overlay.plannedTotal = qMax(overlay.plannedTotal, provisionalCount);
    }
    if (!overlay.plannedTotalFinal)
    {
      overlay.plannedTotal = qMax(overlay.plannedTotal, overlay.discoveredCandidates);
    }
    overlay.candidatePlanCountSessionWide =
      overlay.candidatePlanCountSessionWide || discovered > 0;
    if (!directory.isEmpty())
    {
      overlay.currentDirectory = directory;
      overlay.currentDirectoryEntriesProcessed = directoryEntries;
      overlay.currentDirectoryFilesDiscovered = directoryFiles;
    }
    lastForwardedDiscoveryRevision = revision;
    lastForwardedDiscoveryPublicationMs = nowMs;
    if (durableBreakdown)
    {
      durableBreakdown->overlay(overlay);
    }
    normalizeScanPlanTelemetry(
      planProcessedWithBaseline(
        overlay.processed, overlay.processedBaseline, overlay.processedBaselineKnown),
      overlay.discoveredCandidates,
      overlay.plannedTotal,
      overlay.remainingKnown,
      overlay.plannedTotalFinal,
      overlay.candidatePlanCountSessionWide, overlay.uniqueChecked);
    refreshExactPlanEta(overlay);
    latestFinalProgress = overlay;
    pendingFinalProgress = overlay;
    if (!finalPublicationActive)
    {
      finalPublicationActive = true;
      ownsPublication = true;
    }
  }
  if (ownsPublication)
  {
    drainFinalPublications();
  }
  return true;
}

void ScanWorker::OperationResources::ForwardedDiscoveryState::bindContext(const qint64 session, const quint64 epoch, const int generation,
                 const QByteArray& digest){
  std::lock_guard lock(mutex);
  if (sessionId == session && authorizationEpoch == epoch
      && (candidatePlanGeneration > generation
          || (candidatePlanGeneration == generation && configurationDigest == digest)))
  {
    return;
  }
  sessionId = session;
  authorizationEpoch = epoch;
  candidatePlanGeneration = generation;
  configurationDigest = digest;
  discoveredCandidates = 0;
  currentDirectory.clear();
  currentDirectoryEntries = 0;
  currentDirectoryFiles = 0;
  skippedDirectories = 0;
  skippedInvalidEntries = 0;
  touchedScopes.clear();
  durableMutation = false;
  partialAttention = false;
  frontierDrained = false;
  frontierClosedGeneration = 0;
  exactCandidateCount = -1;
  provisionalCandidateCount = -1;
  nativeWait = false;
  cancelled = false;
  storageBlocked = false;
  recoverLeases = false;
  error.clear();
  storageMessage.clear();
  revision = 0;
}

void ScanWorker::OperationResources::ForwardedDiscoveryState::resetPlan(const int generation){
  std::lock_guard lock(mutex);
  candidatePlanGeneration = generation;
  discoveredCandidates = 0;
  currentDirectory.clear();
  currentDirectoryEntries = 0;
  currentDirectoryFiles = 0;
  skippedDirectories = 0;
  skippedInvalidEntries = 0;
  touchedScopes.clear();
  durableMutation = false;
  partialAttention = false;
  frontierDrained = false;
  frontierClosedGeneration = 0;
  exactCandidateCount = -1;
  provisionalCandidateCount = -1;
  nativeWait = false;
  revision = 0;
}

bool ScanWorker::OperationResources::ForwardedDiscoveryState::terminal() const noexcept{
  std::lock_guard lock(mutex);
  return cancelled || storageBlocked || !error.isEmpty();
}

bool ScanWorker::OperationResources::ForwardedDiscoveryState::needsForegroundFence() const noexcept{
  std::lock_guard lock(mutex);
  return (frontierDrained && frontierClosedGeneration != candidatePlanGeneration)
    || cancelled || storageBlocked || !error.isEmpty();
}

bool ScanWorker::OperationResources::ForwardedDiscoveryState::discoveryClosed() const noexcept{
  std::lock_guard lock(mutex);
  return candidatePlanGeneration > 0
    && frontierClosedGeneration == candidatePlanGeneration;
}

void ScanWorker::OperationResources::ForwardedDiscoveryState::acknowledgeFrontierClosed(const int generation) noexcept{
  std::lock_guard lock(mutex);
  if (candidatePlanGeneration != generation)
  {
    return;
  }
  frontierClosedGeneration = generation;
  frontierDrained = false;
}

void ScanWorker::OperationResources::CandidatePlanFenceTicket::requestStop() noexcept{
  std::stop_source source;
  {
    std::lock_guard lock(mutex);
    source = stopSource;
  }
  source.request_stop();
}

void ScanWorker::OperationResources::CandidatePlanFenceTicket::stopAndJoin() noexcept{
  std::shared_future<Result> pending;
  std::stop_source source;
  {
    std::lock_guard lock(mutex);
    retiring = true;
    source = stopSource;
    pending = std::exchange(future, {});
  }
  // Stop callbacks and native/writer completion can re-enter coordinator
  // code. Neither is allowed to run under the ticket-state mutex.
  source.request_stop();
  if (pending.valid())
  {
    pending.wait();
  }
}

JournalPlanMaterializationResult ScanWorker::OperationResources::JournalMaterializer::service(
  JournalPlanMaterializationInputs inputs){
  std::unique_lock lock(mutex);
  JournalPlanMaterializationResult result;
  result.deferred = true;
  if (retiring)
  {
    return result;
  }
  const bool sameContext = sessionId == inputs.sessionId
    && identity.generation == inputs.identity.generation
    && identity.authorizationEpoch == inputs.identity.authorizationEpoch
    && identity.configurationDigest == inputs.identity.configurationDigest;
  if (future.valid())
  {
    if (future.wait_for(std::chrono::milliseconds{0}) != std::future_status::ready)
    {
      if (!sameContext)
      {
        const auto source = stopSource;
        lock.unlock();
        auto mutableSource = source;
        mutableSource.request_stop();
      }
      return result;
    }
    auto receipt = future.get();
    future = {};
    retryNotBefore = SteadyClock::now() + std::chrono::milliseconds{500};
    if (sameContext && !stopSource.stop_requested()
        && (!receipt.error.isEmpty() || receipt.staleIdentity || receipt.complete))
    {
      return receipt;
    }
  }
  if (sameContext && SteadyClock::now() < retryNotBefore)
  {
    return result;
  }
  sessionId = inputs.sessionId;
  identity = inputs.identity;
  stopSource = std::stop_source{};
  // Keep both the actor-local stop and operation lifetime stop. A pause
  // returns this actor at its bounded writer boundary; Resume admits a
  // new actor from the persisted materialization cursor.
  const auto parentToken = inputs.nativeOptions.stopToken;
  inputs.nativeOptions.stopToken = stopSource.get_token();
  future = std::async(std::launch::async,
    [inputs = std::move(inputs), source = stopSource, parentToken]() mutable {
      std::stop_callback parentStop(parentToken, [source]() mutable {
        source.request_stop();
      });
      return materializeJournalPlan(std::move(inputs));
    }).share();
  return result;
}

void ScanWorker::OperationResources::JournalMaterializer::requestStop() noexcept{
  std::stop_source source;
  {
    std::lock_guard lock(mutex);
    source = stopSource;
  }
  source.request_stop();
}

void ScanWorker::OperationResources::JournalMaterializer::stopAndJoin() noexcept{
  std::shared_future<JournalPlanMaterializationResult> pending;
  std::stop_source source;
  {
    std::lock_guard lock(mutex);
    retiring = true;
    source = stopSource;
    pending = std::exchange(future, {});
  }
  source.request_stop();
  if (pending.valid())
  {
    pending.wait();
  }
}

void ScanWorker::OperationResources::mergeCompletedCommitMetrics(const OperationResources& completed) noexcept
{
  if (!completed.rollingCommitMetricsValid
      || completed.rollingLastCompletedHeadSlotSequence <= 0
      || (rollingCommitMetricsValid
          && completed.rollingLastCompletedHeadSlotSequence
               <= rollingLastCompletedHeadSlotSequence))
  {
    return;
  }
  rollingCommitDurationMs = completed.rollingCommitDurationMs;
  rollingCommitOverlapMs = completed.rollingCommitOverlapMs;
  rollingCommitMetricsValid = true;
  rollingLastCompletedHeadSlotSequence =
    completed.rollingLastCompletedHeadSlotSequence;
}

void ScanWorker::OperationResources::adoptRollingAdaptivePolicy(const OperationResources& completed) noexcept
{
  if (completed.rollingAdaptivePolicySourceSequence
      <= rollingAdaptivePolicySourceSequence)
  {
    return;
  }
  rollingAdaptivePolicy = completed.rollingAdaptivePolicy;
  rollingAdaptiveTargetCandidates = completed.rollingAdaptiveTargetCandidates;
  rollingHealthyCommittedSlots = completed.rollingHealthyCommittedSlots;
  rollingAdaptiveDecisionReason = completed.rollingAdaptiveDecisionReason;
  rollingMetadataThroughputReference = completed.rollingMetadataThroughputReference;
  rollingCommittedFilesPerSecond = completed.rollingCommittedFilesPerSecond;
  rollingObservedP95WalBytesPerRow = completed.rollingObservedP95WalBytesPerRow;
  rollingObservedP95CandidateBytes = completed.rollingObservedP95CandidateBytes;
  rollingWalBytesPerRowSamples = completed.rollingWalBytesPerRowSamples;
  rollingCandidateBytesSamples = completed.rollingCandidateBytesSamples;
  rollingWalSampleCount = rollingWalBytesPerRowSamples.size();
  rollingConsecutiveWriterBacklogSamples =
    completed.rollingConsecutiveWriterBacklogSamples;
  rollingAdaptivePolicySourceSequence =
    completed.rollingAdaptivePolicySourceSequence;
}

void ScanWorker::OperationResources::releaseSuccessorAdmission()
{
  rollingSuccessorReservationEnabled.store(true, std::memory_order_release);
  if (rollingCommitGate)
  {
    rollingCommitGate->condition.notify_all();
  }
}
