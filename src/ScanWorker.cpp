#include "ScanWorker.h"

#include "DatabaseManager.h"
#include "DbWriteCoordinator.h"
#include "Diagnostics.h"
#include "DurableScanState.h"
#include "FileIdentity.h"
#include "PathUtils.h"
#include "ResourceGovernor.h"
#include "ScanDiscoveryProducer.h"
#include "ScanJournalReplay.h"
#include "ScanSlotRunner.h"
#include "ScanSpools.h"
#include "ScanStagedMerge.h"
#include "WorkScheduler.h"

#include <QtCore/QByteArray>
#include <QtCore/QDateTime>
#include <QtCore/QElapsedTimer>
#include <QtCore/QHash>
#include <QtCore/QScopeGuard>
#include <QtCore/QSet>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QVector>
#include <QtSql/QSqlDatabase>
#include <QtSql/QSqlError>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <stop_token>
#include <thread>
#include <utility>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#include <timeapi.h>
#pragma comment(lib, "winmm.lib")
#endif

// Components extracted from this translation unit live in scan_internal.
using namespace scan_internal;

namespace {

// The scan threads hand work over with 2 ms polling waits, which Windows otherwise rounds up to the
// default ~15.6 ms tick, leaving the discovery pipeline idle in between. Hold a 1 ms timer
// resolution only while a scan runs. The OS reference-counts the requests.
class ScanTimerResolutionGuard final
{
public:
  ScanTimerResolutionGuard() noexcept
  {
#ifdef Q_OS_WIN
    m_active = timeBeginPeriod(1U) == TIMERR_NOERROR;
#endif
  }
  ~ScanTimerResolutionGuard()
  {
#ifdef Q_OS_WIN
    if (m_active)
    {
      timeEndPeriod(1U);
    }
#endif
  }
  ScanTimerResolutionGuard(const ScanTimerResolutionGuard&) = delete;
  ScanTimerResolutionGuard& operator=(const ScanTimerResolutionGuard&) = delete;

private:
  [[maybe_unused]] bool m_active = false;
};

}  // namespace

bool ScanWorker::nativeReadErrorCountsAsDeviceFailure(const std::uint32_t nativeError) noexcept
{
  return nativeReadErrorIndicatesDeviceFailure(nativeError);
}

RollingAdaptiveDecision ScanWorker::evaluateRollingAdaptiveCommit(
  const RollingAdaptivePolicyState& state,
  const RollingAdaptiveCommitTelemetry& telemetry) noexcept
{
  RollingAdaptiveDecision decision;
  decision.state = state;
  decision.state.nextSlotCandidates = qBound<qint64>(
    qint64{2'048}, decision.state.nextSlotCandidates, qint64{8'192});

  // Use the size reserved by the slot that just finished. The adaptive target is for the next
  // reservation, and Head may already have changed it while an older Prepared slot was finishing.
  const qint64 evaluatedReservedSlotCandidates =
    telemetry.reservedSlotCandidates > 0
      ? telemetry.reservedSlotCandidates
      : telemetry.committedSlotCandidates;
  const bool actual4096Slot = evaluatedReservedSlotCandidates == 4'096;
  const bool actual8192Slot = evaluatedReservedSlotCandidates >= 8'192;

  // Older callers saved only the numeric target, so make the state match it. Newer callers set
  // adaptiveState, which wins, except that a 2,048 target always means hard-pressure recovery and
  // an 8,192 target a trial.
  if (decision.state.nextSlotCandidates == 2'048
      && decision.state.adaptiveState == RollingAdaptiveState::Normal4096)
  {
    decision.state.adaptiveState = RollingAdaptiveState::HardPressure2048;
  }
  else if (decision.state.nextSlotCandidates == 8'192
           && decision.state.adaptiveState == RollingAdaptiveState::Normal4096)
  {
    decision.state.adaptiveState = RollingAdaptiveState::Trial8192;
  }

  if (telemetry.committedSlotCandidates > 0)
  {
    decision.state.walMeasurementCommits = qMin(
      3, decision.state.walMeasurementCommits + 1);
  }

  const qint64 slotDurationMs = qMax<qint64>(1, telemetry.slotDurationMs);
  const bool hardResourcePressure = telemetry.hardResourcePressure
                                    || !telemetry.resourceAdmissionAllowed
                                    || !telemetry.slotAdmissionAllowed
                                    || telemetry.memoryPressure || telemetry.walPressure
                                    || telemetry.diskPressure
                                    || telemetry.pinnedReaderPressure;
  if (hardResourcePressure)
  {
    decision.state.nextSlotCandidates = 2'048;
    decision.state.adaptiveState = RollingAdaptiveState::HardPressure2048;
    decision.state.consecutiveHealthy2048Commits = 0;
    decision.state.consecutiveHealthy4096Commits = 0;
    decision.state.consecutiveUnhealthyCommits = 0;
    decision.state.stable4096AccumulatedCandidates = 0;
    decision.state.stable4096AccumulatedDurationMs = 0;
    decision.state.stable4096AccumulatedValidatedCandidates = 0;
    decision.state.stable4096AccumulatedReusedHashes = 0;
    decision.state.emergencyCooldownCommitsRemaining = 6;
    decision.reason = RollingAdaptiveDecisionReason::EmergencyPressure;
    decision.targetChanged = state.nextSlotCandidates != decision.state.nextSlotCandidates;
    return decision;
  }

  // 2,048 is only a temporary fallback. The next boundary that passes the hard resource gate goes
  // back to the normal 4,096 floor. Waiting for three good 2,048 commits leaves scans stuck on
  // small batches.
  if (decision.state.adaptiveState == RollingAdaptiveState::HardPressure2048
      || decision.state.nextSlotCandidates == 2'048)
  {
    decision.state.nextSlotCandidates = 4'096;
    decision.state.adaptiveState = RollingAdaptiveState::Normal4096;
    decision.state.consecutiveHealthy2048Commits = 0;
    decision.state.consecutiveHealthy4096Commits = 0;
    decision.state.consecutiveUnhealthyCommits = 0;
    decision.state.stable4096AccumulatedCandidates = 0;
    decision.state.stable4096AccumulatedDurationMs = 0;
    decision.state.stable4096AccumulatedValidatedCandidates = 0;
    decision.state.stable4096AccumulatedReusedHashes = 0;
    decision.state.emergencyCooldownCommitsRemaining = 0;
    decision.reason = RollingAdaptiveDecisionReason::RecoveredFromHardPressure;
    decision.targetChanged = state.nextSlotCandidates != decision.state.nextSlotCandidates;
    return decision;
  }

  // Applies only after a rejected 8,192 trial. It never lowers the normal floor, and a hard
  // admission failure above bypasses it.
  if (decision.state.emergencyCooldownCommitsRemaining > 0)
  {
    --decision.state.emergencyCooldownCommitsRemaining;
    decision.state.nextSlotCandidates = 4'096;
    decision.state.adaptiveState = RollingAdaptiveState::Normal4096;
    decision.state.consecutiveHealthy2048Commits = 0;
    decision.state.consecutiveHealthy4096Commits = 0;
    decision.state.consecutiveUnhealthyCommits = 0;
    decision.state.stable4096AccumulatedCandidates = 0;
    decision.state.stable4096AccumulatedDurationMs = 0;
    decision.state.stable4096AccumulatedValidatedCandidates = 0;
    decision.state.stable4096AccumulatedReusedHashes = 0;
    decision.reason = RollingAdaptiveDecisionReason::Cooldown;
    decision.targetChanged = state.nextSlotCandidates != decision.state.nextSlotCandidates;
    return decision;
  }

  const bool commitOverheadHealthy = telemetry.commitDurationMs * 100 < slotDurationMs * 15;
  const bool metadataHealthy =
    telemetry.metadataP95Ms <= 0 || decision.state.metadataP95ReferenceMs <= 0
    || telemetry.metadataP95Ms * 100 <= decision.state.metadataP95ReferenceMs * 110;
  const bool healthy = telemetry.commitDurationMs <= 2'000
                       && telemetry.writerQueueDelayMs < 250 && !telemetry.writerBacklog
                       && commitOverheadHealthy && metadataHealthy
                       && !telemetry.validationThroughputRegressed;
  decision.healthy = healthy;
  if (telemetry.metadataP95Ms > 0 && decision.state.metadataP95ReferenceMs <= 0)
  {
    decision.state.metadataP95ReferenceMs = telemetry.metadataP95Ms;
  }

  const double committedRowsPerSecond =
    telemetry.committedRowsPerSecond > 0.0
      ? telemetry.committedRowsPerSecond
      : (telemetry.committedSlotCandidates > 0 && telemetry.slotDurationMs > 0
           ? static_cast<double>(telemetry.committedSlotCandidates) * 1000.0
               / static_cast<double>(telemetry.slotDurationMs)
           : 0.0);

  // Compare 8,192 with the median rate of the preceding stable 4,096 slots. A slow 4,096 commit is
  // only recorded as telemetry and must not trigger the 2,048 fallback.
  if (decision.state.nextSlotCandidates == 8'192
      || decision.state.adaptiveState == RollingAdaptiveState::Trial8192
      || decision.state.adaptiveState == RollingAdaptiveState::Preferred8192)
  {
    // A 4,096 Prepared slot can finish after Head arms the trial. It counts as a baseline but says
    // nothing about 8,192, so keep the trial armed until a slot reserved at 8,192 gets here.
    if (!actual8192Slot)
    {
      decision.reason = RollingAdaptiveDecisionReason::TrialAwaitingActualSlot;
      decision.healthy = healthy;
      return decision;
    }

    // An 8,192 slot is only partly filled at the end of a frontier or after a pause. That isn't a
    // fair comparison, so keep the trial armed and don't start the rejection cooldown.
    if (telemetry.committedSlotCandidates < 8'192)
    {
      decision.reason = RollingAdaptiveDecisionReason::TrialInconclusive;
      decision.healthy = healthy;
      return decision;
    }

    const bool measurableTrial = committedRowsPerSecond > 0.0
                                 && decision.state.trialBaselineRowsPerSecond > 0.0;
    // The trial is judged end to end. Metadata latency and validation rate are useful diagnostics
    // but must not veto a larger slot that commits at least five percent more rows per second.
    // Failed resource admission was already handled above.
    const bool trialRegressed =
      (measurableTrial
       && committedRowsPerSecond < decision.state.trialBaselineRowsPerSecond * 1.05)
      || telemetry.writerBacklog || telemetry.writerQueueDelayMs >= 250;
    const bool trialTooSlow = telemetry.commitDurationMs > 10'000;
    if (trialTooSlow || trialRegressed || !measurableTrial)
    {
      decision.state.nextSlotCandidates = 4'096;
      decision.state.adaptiveState = RollingAdaptiveState::Normal4096;
      decision.state.emergencyCooldownCommitsRemaining = 6;
      decision.state.consecutiveHealthy4096Commits = 0;
      decision.state.stable4096ThroughputSampleCount = 0;
      decision.state.stable4096AccumulatedCandidates = 0;
      decision.state.stable4096AccumulatedDurationMs = 0;
      decision.state.stable4096AccumulatedValidatedCandidates = 0;
      decision.state.stable4096AccumulatedReusedHashes = 0;
      decision.state.trialBaselineRowsPerSecond = 0.0;
      decision.reason = RollingAdaptiveDecisionReason::TrialRejected;
      decision.targetChanged = state.nextSlotCandidates != decision.state.nextSlotCandidates;
      return decision;
    }

    if (decision.state.adaptiveState == RollingAdaptiveState::Trial8192)
    {
      decision.state.adaptiveState = RollingAdaptiveState::Preferred8192;
      decision.reason = RollingAdaptiveDecisionReason::TrialAccepted;
      // The target stays the same but the state changed, and telemetry should show that as a policy
      // change.
      decision.targetChanged = true;
    }
    else
    {
      decision.reason = RollingAdaptiveDecisionReason::HealthyCommit;
    }
    decision.state.consecutiveUnhealthyCommits = healthy
                                                   ? 0
                                                   : decision.state.consecutiveUnhealthyCommits + 1;
    return decision;
  }

  bool stable4096Commit = false;
  if (actual4096Slot && decision.state.nextSlotCandidates == 4'096)
  {
    const bool reuseEligible = telemetry.validatedCandidates > 0
                               && telemetry.reusedHashes * 100
                                    >= telemetry.validatedCandidates * 80;
    // Commit time and commit overhead are left out on purpose. 4,096 slots that spend 4-5 seconds
    // in each save are still a valid throughput baseline when validation, writer, metadata and
    // cache reuse are stable, even if the stricter latency check above calls them unhealthy.
    // The measured rows/second already include metadata and validation cost. Requiring every p95
    // sample to stay within ten percent of the first slot is too noisy for a cache-heavy replay to
    // ever get an 8,192 trial.
    stable4096Commit = reuseEligible && telemetry.writerQueueDelayMs < 250
                       && !telemetry.writerBacklog
                       && telemetry.resourceAdmissionAllowed
                       && telemetry.slotAdmissionAllowed
                       && !telemetry.slowVolumePressure;
    if (stable4096Commit)
    {
      decision.state.stable4096AccumulatedCandidates = qMin<qint64>(
        std::numeric_limits<qint64>::max(),
        decision.state.stable4096AccumulatedCandidates
          + qMax<qint64>(0, telemetry.committedSlotCandidates));
      decision.state.stable4096AccumulatedDurationMs = qMin<qint64>(
        std::numeric_limits<qint64>::max(),
        decision.state.stable4096AccumulatedDurationMs
          + qMax<qint64>(1, telemetry.slotDurationMs));
      decision.state.stable4096AccumulatedValidatedCandidates = qMin<qint64>(
        std::numeric_limits<qint64>::max(),
        decision.state.stable4096AccumulatedValidatedCandidates
          + qMax<qint64>(0, telemetry.validatedCandidates));
      decision.state.stable4096AccumulatedReusedHashes = qMin<qint64>(
        std::numeric_limits<qint64>::max(),
        decision.state.stable4096AccumulatedReusedHashes
          + qMax<qint64>(0, telemetry.reusedHashes));

      // Partial 4K commits still count once enough of them add up to one full baseline sample. Keep
      // the rate end to end across those boundaries.
      if (decision.state.stable4096AccumulatedCandidates >= 4'096)
      {
        const double aggregateRate =
          decision.state.stable4096AccumulatedDurationMs > 0
            ? static_cast<double>(decision.state.stable4096AccumulatedCandidates) * 1000.0
                / static_cast<double>(decision.state.stable4096AccumulatedDurationMs)
            : 0.0;
        if (aggregateRate > 0.0 && decision.state.stable4096ThroughputSampleCount < 3)
        {
          decision.state.stable4096ThroughputSamples[
            decision.state.stable4096ThroughputSampleCount++] = aggregateRate;
        }
        ++decision.state.consecutiveHealthy4096Commits;
        decision.state.stable4096AccumulatedCandidates = 0;
        decision.state.stable4096AccumulatedDurationMs = 0;
        decision.state.stable4096AccumulatedValidatedCandidates = 0;
        decision.state.stable4096AccumulatedReusedHashes = 0;
      }
    }
    else
    {
      decision.state.consecutiveHealthy4096Commits = 0;
      decision.state.stable4096ThroughputSampleCount = 0;
      decision.state.stable4096AccumulatedCandidates = 0;
      decision.state.stable4096AccumulatedDurationMs = 0;
      decision.state.stable4096AccumulatedValidatedCandidates = 0;
      decision.state.stable4096AccumulatedReusedHashes = 0;
    }
    if (decision.state.consecutiveHealthy4096Commits >= 3
        && decision.state.stable4096ThroughputSampleCount >= 3
        && (!telemetry.queueReadyEstimateKnown
            || telemetry.queueReadyCandidates < 8'192))
    {
      decision.reason = RollingAdaptiveDecisionReason::WaitingForQueueReady;
      return decision;
    }
    if (decision.state.consecutiveHealthy4096Commits >= 3
        && decision.state.stable4096ThroughputSampleCount >= 3
        && !telemetry.walSampleSufficient)
    {
      decision.reason = RollingAdaptiveDecisionReason::WaitingForWalSamples;
      return decision;
    }
    if (decision.state.consecutiveHealthy4096Commits >= 3
        && decision.state.stable4096ThroughputSampleCount >= 3
        && telemetry.walSampleSufficient && telemetry.resourceAdmissionAllowed
        && telemetry.slotAdmissionAllowed)
    {
      std::array<double, 3> sorted = decision.state.stable4096ThroughputSamples;
      std::sort(sorted.begin(), sorted.end());
      decision.state.trialBaselineRowsPerSecond = sorted[1];
      decision.state.nextSlotCandidates = 8'192;
      decision.state.adaptiveState = RollingAdaptiveState::Trial8192;
      decision.state.consecutiveHealthy4096Commits = 0;
      decision.state.stable4096ThroughputSampleCount = 0;
      decision.reason = RollingAdaptiveDecisionReason::GrewToMaximum;
      decision.targetChanged = true;
      return decision;
    }
  }

  if (!healthy)
  {
    ++decision.state.consecutiveUnhealthyCommits;
    decision.state.consecutiveHealthy2048Commits = 0;
    if (!stable4096Commit)
    {
      decision.state.consecutiveHealthy4096Commits = 0;
      decision.state.stable4096ThroughputSampleCount = 0;
      decision.state.stable4096AccumulatedCandidates = 0;
      decision.state.stable4096AccumulatedDurationMs = 0;
      decision.state.stable4096AccumulatedValidatedCandidates = 0;
      decision.state.stable4096AccumulatedReusedHashes = 0;
    }
    decision.reason = RollingAdaptiveDecisionReason::UnhealthyCommit;
    return decision;
  }
  decision.state.consecutiveUnhealthyCommits = 0;
  decision.reason = RollingAdaptiveDecisionReason::HealthyCommit;
  return decision;
}

bool ScanWorker::isRepresentativeRollingWalSample(
  const qint64 committedRows,
  const qint64 reservedRows,
  const bool logicalFullForTesting) noexcept
{
  // Calibrate only from rows that were really committed. The logical-full flag is for
  // production-sized tests that cap the physical lease but still model a full slot.
  if (committedRows <= 0)
  {
    return false;
  }
  const qint64 sampleRows = logicalFullForTesting
                              ? qMax(committedRows, reservedRows)
                              : committedRows;
  return sampleRows >= qint64{2'048};
}

qint64 ScanWorker::boundedRollingSlotTarget(
  const qint64 desiredTargetCandidates, const qint64 alreadyReservedCandidates) noexcept
{
  constexpr qint64 kMaximumRollingUncommittedCandidates = 16'384;
  const qint64 reserved = qBound<qint64>(qint64{0}, alreadyReservedCandidates,
                                        kMaximumRollingUncommittedCandidates);
  const qint64 remaining = kMaximumRollingUncommittedCandidates - reserved;
  if (remaining < 2'048)
  {
    return 0;
  }
  const qint64 desired = qBound<qint64>(
    qint64{2'048}, desiredTargetCandidates, qint64{8'192});
  return qMin(desired, (remaining / 2'048) * 2'048);
}

QVector<qsizetype> ScanWorker::allocateMetadataReplayQuotas(
  const QVector<MetadataReplayQuotaInput>& devices,
  const qsizetype globalValidationLimit,
  const qsizetype replayBatchLimit,
  const qsizetype rotationStart)
{
  QVector<qsizetype> quotas(devices.size(), 0);
  constexpr qsizetype kMaximumReplayValidationWindow = 64;
  const qsizetype boundedGlobalValidationLimit = qMin(
    qMax<qsizetype>(0, globalValidationLimit), kMaximumReplayValidationWindow);
  const qsizetype boundedReplayBatchLimit = qMin(
    qMax<qsizetype>(0, replayBatchLimit), kMaximumReplayValidationWindow);
  if (
    devices.isEmpty() || boundedGlobalValidationLimit <= 0 || boundedReplayBatchLimit <= 0)
  {
    return quotas;
  }

  qsizetype localInFlight = 0;
  QVector<qsizetype> eligible;
  eligible.reserve(devices.size());
  for (qsizetype index = 0; index < devices.size(); ++index)
  {
    const MetadataReplayQuotaInput& device = devices.at(index);
    if (device.inFlight < 0)
    {
      // Refuse invalid scheduler accounting. Treating it as zero would invent spare capacity for
      // the replay feeder.
      return QVector<qsizetype>(devices.size(), 0);
    }
    const qsizetype safeInFlight = qMax<qsizetype>(0, device.inFlight);
    const qsizetype remainingGlobal = boundedGlobalValidationLimit - localInFlight;
    localInFlight = safeInFlight >= remainingGlobal
                      ? boundedGlobalValidationLimit
                      : localInFlight + safeInFlight;
    if (device.hasRemainingEntries && device.schedulerCredits != 0)
    {
      eligible.push_back(index);
    }
  }
  qsizetype remaining = qMax<qsizetype>(0, boundedGlobalValidationLimit - localInFlight);
  remaining = qMin(remaining, boundedReplayBatchLimit);
  if (remaining <= 0 || eligible.isEmpty())
  {
    return quotas;
  }

  const qsizetype normalizedRotation =
    ((rotationStart % eligible.size()) + eligible.size()) % eligible.size();
  const auto capacityFor = [&](const qsizetype deviceIndex) {
    const std::uint64_t schedulerCredits = devices.at(deviceIndex).schedulerCredits;
    return static_cast<qsizetype>(qMin<std::uint64_t>(
      schedulerCredits,
      static_cast<std::uint64_t>(std::numeric_limits<qsizetype>::max())));
  };
  const auto rotatedDeviceAt = [&](const qsizetype offset) {
    return eligible.at((normalizedRotation + offset) % eligible.size());
  };

  // Hand out one validation slot at a time to the device with the fewest admitted. An equal share
  // of the total in-flight count isn't enough: a slow device can own half the window while a
  // healthy one is empty, and it would get the same share on every refill.
  // At most 64 iterations, each over all eligible devices so that none past the first 64 is
  // stranded. The rotated order breaks ties.
  while (remaining > 0)
  {
    qsizetype selectedDevice = -1;
    qsizetype selectedDepth = std::numeric_limits<qsizetype>::max();
    for (qsizetype offset = 0; offset < eligible.size(); ++offset)
    {
      const qsizetype deviceIndex = rotatedDeviceAt(offset);
      if (quotas.at(deviceIndex) >= capacityFor(deviceIndex))
      {
        continue;
      }
      const qsizetype depth = devices.at(deviceIndex).inFlight + quotas.at(deviceIndex);
      if (depth < selectedDepth)
      {
        selectedDevice = deviceIndex;
        selectedDepth = depth;
      }
    }
    if (selectedDevice < 0)
    {
      break;
    }
    ++quotas[selectedDevice];
    --remaining;
  }
  return quotas;
}

qsizetype ScanWorker::boundedPreparedReplayRefillLimit(
  const qsizetype batchLimit,
  const qsizetype validationWindow,
  const qsizetype metadataLimit) noexcept
{
  if (batchLimit <= 0 || validationWindow <= 0 || metadataLimit <= 0)
  {
    return 0;
  }
  const qsizetype halfWindow = qMax<qsizetype>(1, validationWindow / 2);
  // Clamp before multiplying so huge policy inputs can't overflow and produce a larger
  // refill/admission window.
  const qsizetype metadataQuantum =
    metadataLimit > halfWindow / 4 ? halfWindow : metadataLimit * 4;
  return qMin(batchLimit, metadataQuantum);
}

std::size_t ScanWorker::boundedRollingReplayScratchDescriptorCapacity(
  const std::size_t schedulerDescriptorLimit,
  const std::size_t maxInFlightTasks,
  const bool rollingPipeline) noexcept
{
  if (schedulerDescriptorLimit == 0)
  {
    return 1;
  }

  const auto saturatingMultiply = [](const std::size_t left, const std::size_t right) {
    return left != 0 && right > std::numeric_limits<std::size_t>::max() / left
             ? std::numeric_limits<std::size_t>::max()
             : left * right;
  };
  const auto saturatingAdd = [](const std::size_t left, const std::size_t right) {
    return right > std::numeric_limits<std::size_t>::max() - left
             ? std::numeric_limits<std::size_t>::max()
             : left + right;
  };

  // A candidate needs one descriptor for validation and one for its later hash/read headroom. Apply
  // the safety clamp for tiny scheduler budgets before multiplying by the number of rolling slots.
  const std::size_t perSlotTaskHeadroom = std::min(
    schedulerDescriptorLimit > 2 ? schedulerDescriptorLimit - 2 : std::size_t{0},
    saturatingMultiply(
      maxInFlightTasks,
      kReplayCandidateDescriptorCount + kReplayHashHeadroomDescriptorCount));
  if (!rollingPipeline)
  {
    // Keep the single-slot budget unchanged. Small test schedulers and automatic cleanup don't get
    // the rolling two-slot reservation.
    const std::size_t reserved = saturatingAdd(
      kReplayScratchControlDescriptorCount, perSlotTaskHeadroom);
    return schedulerDescriptorLimit > reserved
             ? qMax<std::size_t>(1, (schedulerDescriptorLimit - reserved) / 2)
             : 1;
  }

  constexpr std::size_t kRollingSlotCount = 2;
  const std::size_t allSlotTaskHeadroom = std::min(
    schedulerDescriptorLimit,
    saturatingMultiply(perSlotTaskHeadroom, kRollingSlotCount));
  // After both scratch leases and both slots' task headroom, leave room to admit one more
  // candidate. That lets a saturated Head still wake Prepared without releasing work first.
  const std::size_t firstPreparedAdmission =
    kReplayCandidateDescriptorCount + kReplayHashHeadroomDescriptorCount;
  const std::size_t fixedReservation = saturatingAdd(
    allSlotTaskHeadroom, firstPreparedAdmission);
  if (schedulerDescriptorLimit <= fixedReservation)
  {
    return 1;
  }
  const std::size_t perSlotBudget =
    (schedulerDescriptorLimit - fixedReservation) / kRollingSlotCount;
  // The scratch lease covers each replay row's schedule storage, but loading the row also takes its
  // validation and hash-headroom descriptors before the page can be submitted. Reserve all three
  // here. Otherwise a full page eats the headroom that keeps the previous page's validators running
  // and forces a short flush after the queues drain.
  constexpr std::size_t kMaterializedReplayRowDescriptors =
    1 + kReplayCandidateDescriptorCount + kReplayHashHeadroomDescriptorCount;
  return perSlotBudget > kReplayScratchControlDescriptorCount
           ? std::max<std::size_t>(
               1,
               (perSlotBudget - kReplayScratchControlDescriptorCount)
                 / kMaterializedReplayRowDescriptors)
           : 1;
}

RollingRateWindowSnapshot ScanWorker::calculateRollingRateWindow(
  const QVector<RollingRateWindowPoint>& samples) noexcept
{
  RollingRateWindowSnapshot snapshot;
  if (samples.size() < 2)
  {
    return snapshot;
  }
  const RollingRateWindowPoint& newest = samples.constLast();
  // The validation rate uses the same 60-second window as the ETA. With a shorter one, a commit or
  // a slow native open looks like a collapse, and a newly promoted slot loses the history of the
  // previous one.
  const qint64 cutoff = qMax<qint64>(0, newest.elapsedMs - 60'000);
  const RollingRateWindowPoint* base = &samples.constFirst();
  for (const RollingRateWindowPoint& sample : samples)
  {
    if (sample.elapsedMs > cutoff)
    {
      break;
    }
    base = &sample;
  }
  if (newest.elapsedMs <= base->elapsedMs)
  {
    return snapshot;
  }
  const double elapsedSeconds = static_cast<double>(newest.elapsedMs - base->elapsedMs) / 1000.0;
  snapshot.validationFilesPerSecond =
    static_cast<double>(qMax<qint64>(0, newest.validatedCandidates - base->validatedCandidates))
    / elapsedSeconds;
  snapshot.hashMiBPerSecond =
    static_cast<double>(qMax<qint64>(0, newest.contentHashedBytes - base->contentHashedBytes))
    / (elapsedSeconds * 1024.0 * 1024.0);
  return snapshot;
}

bool ScanWorker::isCloudPlaceholderPath(const QString& path)
{
  return dedup::localFileStateForCacheProbe(path) == dedup::LocalFileState::CloudPlaceholder;
}

ScanResult ScanWorker::run(
  const ScanRequest& request,
  const std::function<void(const ScanProgress&)>& progressCallback,
  const std::shared_ptr<ScanControl>& scanControl)
{
  [[maybe_unused]] const ScanTimerResolutionGuard timerResolutionGuard;
  [[maybe_unused]] const auto scanControlFinishGuard = qScopeGuard([scanControl]() {
    if (scanControl != nullptr)
    {
      scanControl->markFinished();
    }
  });
  // Only one foreground operation in this process may own recovery and publication for a cache.
  // Prepared work calls runPipelineSlot directly under that owner and never takes a second
  // admission. The key has both the canonical location and the physical identity, so a junction or
  // hard-link spelling can't make a live marker look abandoned to another run.
  static std::mutex admissionMutex;
  static QSet<QString> activeCacheKeys;
  const QFileInfo cacheInfo(request.databasePath);
  QString canonicalCachePath = cacheInfo.canonicalFilePath();
  if (canonicalCachePath.isEmpty())
  {
    const QFileInfo parentInfo(cacheInfo.absolutePath());
    const QString canonicalParent = parentInfo.canonicalFilePath();
    canonicalCachePath = canonicalParent.isEmpty()
      ? cacheInfo.absoluteFilePath()
      : QDir(canonicalParent).filePath(cacheInfo.fileName());
  }
  QString cacheLocationKey = dedup::normalizePathForCompare(canonicalCachePath);
  if (cacheLocationKey.isEmpty())
  {
    cacheLocationKey = QDir::cleanPath(canonicalCachePath);
  }
  QStringList cacheAdmissionKeys{QStringLiteral("path:") + cacheLocationKey};
  if (const auto physical = dedup::inspectPhysicalFile(dedup::nativePath(canonicalCachePath)))
  {
    cacheAdmissionKeys.push_back(
      QStringLiteral("identity:") + dedup::physicalIdentityKey(physical->identity));
  }
  {
    std::lock_guard lock(admissionMutex);
    if (std::ranges::any_of(cacheAdmissionKeys, [](const QString& key) {
          return activeCacheKeys.contains(key);
        }))
    {
      ScanResult blocked;
      blocked.operationId = request.context.operationId;
      blocked.dataEpoch = request.context.dataEpoch;
      blocked.terminationReason = dedup::ScanTerminationReason::Error;
      blocked.errorMessage = QStringLiteral("Another operation is already scanning this cache.");
      return blocked;
    }
    for (const QString& key : std::as_const(cacheAdmissionKeys))
    {
      activeCacheKeys.insert(key);
    }
  }
  [[maybe_unused]] const auto cacheAdmissionGuard = qScopeGuard([&]() noexcept {
    std::lock_guard lock(admissionMutex);
    for (const QString& key : std::as_const(cacheAdmissionKeys))
    {
      activeCacheKeys.remove(key);
    }
  });
  qint64 changedFilesProcessed = 0;
  qint64 committedFileResults = 0;
  qint64 validatedCandidatesAcrossDurableTakes = 0;
  qint64 reusedHashesAcrossDurableTakes = 0;
  qint64 contentHashedFilesAcrossDurableTakes = 0;
  qint64 contentHashedBytesAcrossDurableTakes = 0;
  qint64 databaseWaitMsAcrossDurableTakes = 0;
  qint64 stageRowsCommittedAcrossDurableTakes = 0;
  quint64 committedResultsGenerationAcrossDurableTakes = 0;
  bool committedResultsAvailable = false;
  int completedFilesAcrossDurableTakes = 0;
  int latestTotalAcrossDurableTakes = 0;
  qint64 discoveredCandidatesAcrossDurableTakes = 0;
  qint64 plannedTotalAcrossDurableTakes = 0;
  bool plannedTotalFinalAcrossDurableTakes = false;
  // Once a take has exposed the saved candidate ledger, later takes in this operation merge its
  // absolute count by maximum. A later take can start with an empty local spool and so no
  // per-packet marker, even though its count still describes the same session-wide plan.
  bool candidatePlanCountSessionWideAcrossDurableTakes = false;
  int candidatePlanGenerationAcrossDurableTakes = 0;
  int processedBeforeCandidatePlanGenerationAcrossDurableTakes = 0;
  int processedInCandidatePlanGenerationAcrossDurableTakes = 0;
  // `processed` counts only this operation, for rate and ETA. This is the number already checked
  // when the current plan generation was first seen, so a resumed operation can show an exact
  // checked count without counting that prefix twice.
  qint64 processedBaselineAcrossDurableTakes = 0;
  int processedBaselineGenerationAcrossDurableTakes = 0;
  bool processedBaselineKnownAcrossDurableTakes = false;
  int skippedCloudFilesAcrossDurableTakes = 0;
  int skippedUnreadableFilesAcrossDurableTakes = 0;
  int skippedDirectoriesAcrossDurableTakes = 0;
  int skippedInvalidEntriesAcrossDurableTakes = 0;
  int skippedScopesAcrossDurableTakes = 0;
  // The controller keeps only the latest progress packet, but the final ScanResult comes from the
  // local take. This operation-level plan snapshot keeps a cancel or failure from replacing a
  // larger discovery total that was already reported. An explicit plan invalidation resets it, so
  // an old membership count doesn't come back.
  struct TerminalPlanTelemetry final
  {
    std::mutex mutex;
    qint64 discoveredCandidates = 0;
    qint64 plannedTotal = 0;
    int candidatePlanGeneration = 0;
    bool candidatePlanCountSessionWide = false;
    // Once an exact membership fence is accepted for a generation, its total is fixed for the rest
    // of the operation. Later Prepared/open packets may raise the discovered high-water mark but
    // must not enlarge or reopen the exact plan.
    bool plannedTotalFinal = false;
    bool invalidated = false;
    bool initialized = false;
  };
  const auto terminalPlanTelemetry = std::make_shared<TerminalPlanTelemetry>();
  const auto mergeTerminalPlanTelemetry =
    [terminalPlanTelemetry](const ScanProgress& progress) {
      std::lock_guard lock(terminalPlanTelemetry->mutex);
      const int generation = qMax(0, progress.candidatePlanGeneration);
      if (terminalPlanTelemetry->initialized && generation > 0
          && generation < terminalPlanTelemetry->candidatePlanGeneration)
      {
        return;
      }
      if (progress.candidatePlanInvalidated)
      {
        // Keep the last known generation when the invalidation packet has none. Prepared callbacks
        // from it may still be in flight, and without this barrier a late one could restore the old
        // high-water mark.
        const int invalidationGeneration = qMax(
          generation, terminalPlanTelemetry->candidatePlanGeneration);
        terminalPlanTelemetry->discoveredCandidates = qMax<qint64>(
          0, progress.discoveredCandidates);
        terminalPlanTelemetry->plannedTotal = qMax<qint64>(
          0, progress.plannedTotal);
        terminalPlanTelemetry->candidatePlanGeneration = invalidationGeneration;
        terminalPlanTelemetry->candidatePlanCountSessionWide =
          progress.candidatePlanCountSessionWide;
        terminalPlanTelemetry->plannedTotalFinal = false;
        terminalPlanTelemetry->invalidated = true;
        terminalPlanTelemetry->initialized = true;
        return;
      }
      if (terminalPlanTelemetry->invalidated)
      {
        // Until a newer generation is seen, accept only local, non-plan progress. Session-wide
        // packets from the old generation are stale even when they arrive after the invalidation
        // marker, for example from a timed-out Prepared slot.
        const bool newerGeneration =
          generation > 0
          && (terminalPlanTelemetry->candidatePlanGeneration == 0
              || generation > terminalPlanTelemetry->candidatePlanGeneration);
        if (progress.candidatePlanCountSessionWide && !newerGeneration)
        {
          return;
        }
        if (newerGeneration)
        {
          terminalPlanTelemetry->invalidated = false;
        }
      }
      if (
        terminalPlanTelemetry->initialized
        && progress.candidatePlanCountSessionWide
        && generation > 0
        && terminalPlanTelemetry->candidatePlanGeneration > 0
        && generation < terminalPlanTelemetry->candidatePlanGeneration)
      {
        // A late Prepared packet from an older generation must not restore the old discovery lower
        // bound after an invalidation.
        return;
      }
      if (
        !terminalPlanTelemetry->initialized
        || generation > terminalPlanTelemetry->candidatePlanGeneration)
      {
        terminalPlanTelemetry->discoveredCandidates = qMax<qint64>(
          0, progress.discoveredCandidates);
        terminalPlanTelemetry->plannedTotal = qMax<qint64>(
          0, progress.plannedTotal);
        terminalPlanTelemetry->candidatePlanGeneration = generation;
        terminalPlanTelemetry->candidatePlanCountSessionWide =
          progress.candidatePlanCountSessionWide;
        terminalPlanTelemetry->plannedTotalFinal = progress.plannedTotalFinal;
        terminalPlanTelemetry->invalidated = false;
        terminalPlanTelemetry->initialized = true;
        return;
      }
      terminalPlanTelemetry->discoveredCandidates = qMax(
        terminalPlanTelemetry->discoveredCandidates,
        qMax<qint64>(0, progress.discoveredCandidates));
      if (!terminalPlanTelemetry->plannedTotalFinal)
      {
        if (progress.plannedTotalFinal)
        {
          terminalPlanTelemetry->plannedTotal = qMax<qint64>(
            0, progress.plannedTotal);
          terminalPlanTelemetry->plannedTotalFinal = true;
        }
        else
        {
          terminalPlanTelemetry->plannedTotal = qMax(
            terminalPlanTelemetry->plannedTotal,
            qMax<qint64>(0, progress.plannedTotal));
        }
      }
      terminalPlanTelemetry->candidatePlanCountSessionWide =
        terminalPlanTelemetry->candidatePlanCountSessionWide
        || progress.candidatePlanCountSessionWide;
    };
  const auto foldTerminalPlanTelemetry =
    [terminalPlanTelemetry](ScanResult& page) {
      if (page.candidatePlanInvalidated)
      {
        // The returned page is where the plan was invalidated. Don't replace its lower bound with
        // the old high-water mark.
        return;
      }
      std::lock_guard lock(terminalPlanTelemetry->mutex);
      if (!terminalPlanTelemetry->initialized)
      {
        return;
      }
      if (
        terminalPlanTelemetry->invalidated
        && page.candidatePlanCountSessionWide
        && (page.candidatePlanGeneration <= 0
            || terminalPlanTelemetry->candidatePlanGeneration <= 0
            || page.candidatePlanGeneration
                 <= terminalPlanTelemetry->candidatePlanGeneration))
      {
        // A final local page with an older Prepared snapshot must not revive a plan dropped earlier
        // in this operation.
        return;
      }
      if (
        terminalPlanTelemetry->invalidated
        && page.candidatePlanGeneration > terminalPlanTelemetry->candidatePlanGeneration)
      {
        terminalPlanTelemetry->invalidated = false;
      }
      if (
        page.candidatePlanCountSessionWide
        && page.candidatePlanGeneration > 0
        && terminalPlanTelemetry->candidatePlanGeneration > 0
        && page.candidatePlanGeneration < terminalPlanTelemetry->candidatePlanGeneration)
      {
        return;
      }
      const bool startsNewPlanGeneration =
        page.candidatePlanGeneration > 0
        && page.candidatePlanGeneration > terminalPlanTelemetry->candidatePlanGeneration;
      if (startsNewPlanGeneration)
      {
        // The final page can be the first packet seen from a new generation, for example when the
        // Prepared successor finishes after its progress callback was dropped. Treat it as a new
        // snapshot and replace every operation-level field, so the old high-water mark, exact latch
        // and session-wide marker don't carry over.
        terminalPlanTelemetry->discoveredCandidates = qMax<qint64>(
          0, page.discoveredCandidates);
        terminalPlanTelemetry->plannedTotal = qMax<qint64>(
          0, page.plannedTotal);
        terminalPlanTelemetry->candidatePlanGeneration = page.candidatePlanGeneration;
        terminalPlanTelemetry->candidatePlanCountSessionWide =
          page.candidatePlanCountSessionWide;
        terminalPlanTelemetry->plannedTotalFinal = page.plannedTotalFinal;
        terminalPlanTelemetry->invalidated = false;
        terminalPlanTelemetry->initialized = true;
        normalizeScanPlanTelemetry(
          planProcessedWithBaseline(
            page.processed, page.processedBaseline, page.processedBaselineKnown),
          page.discoveredCandidates,
          page.plannedTotal,
          page.remainingKnown,
          page.plannedTotalFinal,
          page.candidatePlanCountSessionWide, page.uniqueChecked);
        return;
      }
      page.discoveredCandidates = qMax(
        page.discoveredCandidates, terminalPlanTelemetry->discoveredCandidates);
      const bool samePlanGeneration =
        page.candidatePlanGeneration <= 0
        || terminalPlanTelemetry->candidatePlanGeneration <= 0
        || page.candidatePlanGeneration == terminalPlanTelemetry->candidatePlanGeneration;
      if (terminalPlanTelemetry->plannedTotalFinal && samePlanGeneration)
      {
        // A final fence seen in an adjusted progress callback wins even if the final local page has
        // a stale lower value. Keep the first exact total for this generation so a later
        // Prepared/open snapshot can't rewrite it.
        page.plannedTotal = terminalPlanTelemetry->plannedTotal;
        page.plannedTotalFinal = true;
      }
      else if (!page.plannedTotalFinal)
      {
        page.plannedTotal = qMax(page.plannedTotal, terminalPlanTelemetry->plannedTotal);
      }
      page.candidatePlanCountSessionWide =
        page.candidatePlanCountSessionWide
        || terminalPlanTelemetry->candidatePlanCountSessionWide;
      page.candidatePlanGeneration = qMax(
        page.candidatePlanGeneration, terminalPlanTelemetry->candidatePlanGeneration);
      normalizeScanPlanTelemetry(
        planProcessedWithBaseline(
          page.processed, page.processedBaseline, page.processedBaselineKnown),
        page.discoveredCandidates,
        page.plannedTotal,
        page.remainingKnown,
        page.plannedTotalFinal,
        page.candidatePlanCountSessionWide, page.uniqueChecked);
    };
  // Head and Prepared callbacks can arrive at the same time, so the last aggregate is atomic.
  // ScanProgress says separately whether it may be published, which keeps a Prepared snapshot from
  // overwriting it.
  std::atomic<qint64> activeDirectoryIssuesAcrossDurableTakes{-1};
  const auto saturatedAdd = [](const int left, const int right) {
    return right > std::numeric_limits<int>::max() - left
             ? std::numeric_limits<int>::max()
             : left + right;
  };
  const auto saturatedAdd64 = [](const qint64 left, const qint64 right) {
    return right > std::numeric_limits<qint64>::max() - left
             ? std::numeric_limits<qint64>::max()
             : left + right;
  };
  const auto saturatedAddUnsigned64 = [](const quint64 left, const quint64 right) {
    return right > std::numeric_limits<quint64>::max() - left
             ? std::numeric_limits<quint64>::max()
             : left + right;
  };
  QByteArray previousDurableFrontierContinuationToken;
  bool havePreviousDurableFrontierContinuation = false;
  int repeatedDurableFrontierContinuationCount = 0;
  // Retries for an empty saved boundary whose frontier still has a leasable directory. Limited, and
  // reset whenever the token advances.
  int leasableFrontierRearmCount = 0;
  constexpr int kMaximumLeasableFrontierRearms = 3;
  quint64 previousDurableDiscoveryProgressRevision = 0;
  QByteArray previousContinuationToken;
  bool havePreviousContinuation = false;
  int repeatedJournalContinuationCount = 0;
  std::optional<dedup::ScanKind> operationKind;
  OperationResources operationResources;
  operationResources.rollingCoordinator = std::make_shared<RollingOperationCoordinator>();
  operationResources.rollingPreparedHandoff =
    std::make_shared<OperationResources::RollingPreparedHandoff>();
  operationResources.rollingProgressSink =
    std::make_shared<OperationResources::RollingProgressSink>();
  operationResources.rollingProgressSink->coordinator = operationResources.rollingCoordinator;
  operationResources.rollingProgressSink->clock = request.rollingMonotonicMillisecondsForTesting;
  operationResources.rollingProgressSink->control = scanControl;
  operationResources.rollingProgressSink->durableBreakdown = operationResources.durableBreakdown;
  operationResources.durableDiscoveryHandleGate =
    std::make_shared<DurableDiscoveryHandleAdmissionGate>();
  operationResources.rollingSuccessorReservationEnabled =
    request.rollingPipelineSuccessorEnabledOverrideForTesting.value_or(true);
  operationResources.rollingAdaptivePolicy =
    request.rollingInitialAdaptiveStateOverrideForTesting.value_or(
      RollingAdaptivePolicyState{});
  operationResources.rollingAdaptiveTargetCandidates =
    request.rollingPipelineSlotLimitOverrideForTesting > 0
      ? qBound<qint64>(
          qint64{1},
          request.rollingPipelineSlotLimitOverrideForTesting,
          dedup::kMaximumPendingDiscoveryFiles)
      : ScanWorker::boundedRollingSlotTarget(
          operationResources.rollingAdaptivePolicy.nextSlotCandidates, 0);
  operationResources.rollingAdaptivePolicy.nextSlotCandidates =
    operationResources.rollingAdaptiveTargetCandidates;
  const auto beforeReturnCurrentTakeFileLeasesForTesting =
    request.beforeReturnCurrentTakeFileLeasesForTesting;
  const auto beforePreparedLeaseRecoveryRetryForTesting =
    request.beforePreparedLeaseRecoveryRetryForTesting;
  const auto retryPreparedLeaseRecovery =
    [beforeReturnCurrentTakeFileLeasesForTesting,
     beforePreparedLeaseRecoveryRetryForTesting](
      const std::shared_ptr<PreparedLeaseRecoveryState>& recovery,
      const std::shared_ptr<DbWriteCoordinator>& writer) -> bool {
      if (!recovery)
      {
        return true;
      }
      const std::optional<PreparedLeaseRecoverySnapshot> pending = recovery->snapshot();
      if (!pending.has_value())
      {
        return true;
      }
      if (!writer)
      {
        qCWarning(dedup::diagnostics::scan).noquote()
          << QStringLiteral(
               "Prepared exact lease recovery remains pending: its database writer is unavailable.");
        return false;
      }
      try
      {
        const PreparedLeaseRecoverySnapshot pendingSnapshot = *pending;
        if (pendingSnapshot.sessionId <= 0 || pendingSnapshot.runId <= 0)
        {
          qCWarning(dedup::diagnostics::scan).noquote()
            << QStringLiteral(
                 "Prepared exact lease recovery remains pending: its exact session/run proof is invalid.");
          return false;
        }
        if (beforePreparedLeaseRecoveryRetryForTesting)
        {
          try
          {
            beforePreparedLeaseRecoveryRetryForTesting(
              pendingSnapshot.sessionId, pendingSnapshot.runId, pendingSnapshot.fileIds);
          }
          catch (const std::exception& error)
          {
            qCWarning(dedup::diagnostics::scan).noquote()
              << QStringLiteral("Prepared exact lease recovery test hook failed: %1")
                   .arg(QString::fromUtf8(error.what()));
            return false;
          }
          catch (...)
          {
            qCWarning(dedup::diagnostics::scan).noquote()
              << QStringLiteral("Prepared exact lease recovery test hook failed.");
            return false;
          }
        }
        const QString error =
          writer
            ->submit(
              [pendingSnapshot, beforeReturnCurrentTakeFileLeasesForTesting](
                QSqlDatabase& writeDatabase) {
                if (beforeReturnCurrentTakeFileLeasesForTesting)
                {
                  // Same return point as in the Prepared pass. Tests use it to prove the outer
                  // retry.
                  beforeReturnCurrentTakeFileLeasesForTesting(true);
                }
                const std::optional<PreparedLeaseRecoverySnapshot> proof = pendingSnapshot;
                return cleanupPreparedLeaseAndRun(writeDatabase, pendingSnapshot.runId, proof);
              })
            .get();
        if (error.isEmpty())
        {
          // The update is saved, so the recovery latch can be cleared now. A failed or thrown
          // writer task stays retryable.
          recovery->clear();
          return true;
        }
        qCWarning(dedup::diagnostics::scan).noquote()
          << QStringLiteral("Prepared exact lease recovery remains pending: %1").arg(error);
      }
      catch (const std::exception& error)
      {
        qCWarning(dedup::diagnostics::scan).noquote()
          << QStringLiteral("Prepared exact lease recovery remains pending: %1")
               .arg(QString::fromUtf8(error.what()));
      }
      catch (...)
      {
        qCWarning(dedup::diagnostics::scan).noquote()
          << QStringLiteral("Prepared exact lease recovery remains pending after an unknown writer failure.");
      }
      return false;
    };
  QString preparedCleanupError;
  const auto finalizeTerminationReason = [&](ScanResult& value) {
    if (value.skippedScopes > 0)
    {
      value.baselineCoverageComplete = false;
      if (value.terminationReason == dedup::ScanTerminationReason::Completed)
      {
        value.terminationReason = dedup::ScanTerminationReason::PartialCoverage;
      }
    }
    if (value.cancellationOrigin == dedup::ScanCancellationOrigin::None && scanControl != nullptr)
    {
      value.cancellationOrigin = scanControl->cancellationOrigin();
    }
    if (!preparedCleanupError.isEmpty())
    {
      value.cancelled = false;
      value.terminationReason = dedup::ScanTerminationReason::Error;
      value.waitDetail = preparedCleanupError;
      if (value.errorMessage.isEmpty())
      {
        value.errorMessage = preparedCleanupError;
      }
      else if (value.errorMessage != preparedCleanupError)
      {
        value.errorMessage += QStringLiteral("\n") + preparedCleanupError;
      }
      return;
    }
    if (value.terminationReason != dedup::ScanTerminationReason::None)
    {
      return;
    }
    if (!value.errorMessage.isEmpty())
    {
      value.terminationReason = dedup::ScanTerminationReason::Error;
      return;
    }
    if (value.automaticConsistencyContinuation)
    {
      value.terminationReason =
        dedup::ScanTerminationReason::AutomaticConsistencyContinuation;
      return;
    }
    if (value.cancelled)
    {
      const dedup::ScanTerminationReason controlReason =
        scanControl != nullptr ? scanControl->terminationReason()
                               : dedup::ScanTerminationReason::None;
      if (controlReason == dedup::ScanTerminationReason::None)
      {
        // Cancellation without an origin is a bug. Report an internal abort, because showing it as
        // a user Cancel would promise that partial results were saved normally.
        value.terminationReason = dedup::ScanTerminationReason::InternalAbort;
        if (value.errorMessage.isEmpty())
        {
          value.errorMessage = QStringLiteral(
            "Scan stopped after an originless cancellation request; partial persistence could "
            "not identify the initiating operation.");
        }
        if (scanControl != nullptr)
        {
          static_cast<void>(scanControl->requestAbort(
            dedup::ScanCancellationOrigin::InternalSafetyAbort));
          value.cancellationOrigin = scanControl->cancellationOrigin();
        }
      }
      else
      {
        value.terminationReason = controlReason;
      }
      return;
    }
    value.terminationReason = value.baselineCoverageComplete
                                ? dedup::ScanTerminationReason::Completed
                                : dedup::ScanTerminationReason::PartialCoverage;
  };
  // The pipeline adds the saved breakdown when it publishes progress, but a caller may pass no
  // progress callback. The writer can then commit a membership receipt after the local ScanResult
  // was built, which leaves uniqueChecked missing or old. Apply the shared committed snapshot here,
  // after all Prepared work has finished and right before returning the page.
  const auto overlayDurableBreakdownForReturn = [&](ScanResult& value) {
    if (operationResources.durableBreakdown)
    {
      operationResources.durableBreakdown->overlay(value);
    }
  };
  const auto returnPreparedRollingSlot = [&]() {
    const std::shared_ptr<RollingSlotCommitGate> preparedReturnGate =
      operationResources.rollingPreparedResources
        ? operationResources.rollingPreparedResources->rollingCommitGate
        : nullptr;
    const qint64 preparedReturnSequence =
      operationResources.rollingPreparedSlotSequence > 0
        ? operationResources.rollingPreparedSlotSequence
        : operationResources.completedPreparedSlotSequence;
    if (!preparedCleanupError.isEmpty())
    {
      // Keep the run/lease recovery proof for the next retry on the writer. Don't detach it from
      // the retirement guard a second time once a final cleanup failure has been latched.
      return;
    }
    // A Prepared successor can still be validating after its Head has published and returned a
    // continuation. Wait for it before inspecting or deleting its reserved run, otherwise it can
    // race the DELETE below, keep leased candidates or outlive OperationResources. We wait only
    // here, when the operation ends. The Head commit path stays asynchronous.
    if (operationResources.rollingPreparedFuture.valid())
    {
      const std::shared_ptr<OperationResources> preparedResources =
        operationResources.rollingPreparedResources;
      if (preparedResources && preparedResources->rollingCommitGate)
      {
        preparedResources->rollingCommitGate->requestPreparedAbort();
      }

      std::optional<ScanResult> settledPrepared;
      try
      {
        operationResources.rollingPreparedFuture.wait();
        settledPrepared = operationResources.rollingPreparedFuture.get();
      }
      catch (const std::exception& error)
      {
        qCWarning(dedup::diagnostics::scan).noquote()
          << QStringLiteral("Prepared rolling slot failed while settling the operation: %1")
               .arg(QString::fromUtf8(error.what()));
      }
      catch (...)
      {
        qCWarning(dedup::diagnostics::scan).noquote()
          << QStringLiteral("Prepared rolling slot failed while settling the operation.");
      }
      operationResources.rollingPreparedFuture = {};
      // The abort above also signals the readiness watchdog. Drain its small task before releasing
      // the last gate reference so teardown is deterministic. The Head commit path still never
      // waits for Prepared validation.
      if (operationResources.rollingPreparedReadinessWatchdog.valid())
      {
        operationResources.rollingPreparedReadinessWatchdog.wait();
        operationResources.rollingPreparedReadinessWatchdog = {};
      }
      operationResources.rollingPreparedReadinessDeadlineMs = 0;
      if (settledPrepared.has_value())
      {
        const bool committedPreparedWork =
          settledPrepared->committedResultsAvailable
          || settledPrepared->committedResultsGeneration > 0
          || settledPrepared->committedFileResults > 0;
        if (committedPreparedWork)
        {
          // The helper has already published. Its run is saved history and no longer an empty
          // reservation.
          operationResources.preparedRunId = 0;
        }
        if (!settledPrepared->errorMessage.isEmpty() && !settledPrepared->cancelled)
        {
          qCWarning(dedup::diagnostics::scan).noquote()
            << QStringLiteral("Prepared rolling slot settled with an error: %1")
                 .arg(settledPrepared->errorMessage);
        }
      }
      operationResources.rollingPreparedResources.reset();
      operationResources.rollingPreparedReservedCandidates = 0;
      operationResources.rollingPreparedSlotState = QStringLiteral("returning");
    }

    if (operationResources.completedPreparedResult.has_value())
    {
      const ScanResult& settledPrepared = *operationResources.completedPreparedResult;
      const bool ownsCurrentReservation = operationResources.preparedRunId
                                           == operationResources.completedPreparedRunId;
      if (ownsCurrentReservation && (settledPrepared.committedResultsAvailable
          || settledPrepared.committedResultsGeneration > 0
          || settledPrepared.committedFileResults > 0))
      {
        operationResources.preparedRunId = 0;
      }
      if (operationResources.rollingPreparedResources
          && operationResources.rollingPreparedResources->rollingCommitGate)
      {
        operationResources.rollingPreparedResources->rollingCommitGate->requestPreparedAbort();
      }
      if (operationResources.rollingPreparedReadinessWatchdog.valid())
      {
        operationResources.rollingPreparedReadinessWatchdog.wait();
        operationResources.rollingPreparedReadinessWatchdog = {};
      }
      operationResources.rollingPreparedReadinessDeadlineMs = 0;
      operationResources.completedPreparedResult.reset();
      operationResources.completedPreparedRunId = 0;
      operationResources.completedPreparedSlotSequence = 0;
      operationResources.completedPreparedReservedCandidates = 0;
      operationResources.rollingPreparedResources.reset();
      operationResources.rollingPreparedReservedCandidates = 0;
      operationResources.rollingPreparedSlotState = QStringLiteral("returning");
    }

    // Detach the handoff even if the current Prepared run already committed. Otherwise the cycle
    // resource -> handoff -> queued resource keeps the writer alive after cancellation and skips
    // the successor cleanup.
    std::shared_ptr<OperationResources::RollingPreparedHandoff::QueuedSlot> queuedSlot;
    if (operationResources.rollingPreparedHandoff)
    {
      std::lock_guard lock(operationResources.rollingPreparedHandoff->mutex);
      queuedSlot = std::exchange(operationResources.rollingPreparedHandoff->queued, nullptr);
    }
    QVector<std::shared_ptr<OperationResources::RetiredPreparedSlot>> retiredSlots;
    if (operationResources.rollingRetiredPrepared)
    {
      retiredSlots.push_back(std::exchange(operationResources.rollingRetiredPrepared, nullptr));
    }
    if (queuedSlot && queuedSlot->retired && !retiredSlots.contains(queuedSlot->retired))
    {
      retiredSlots.push_back(queuedSlot->retired);
    }
    const auto retainPreparedCleanupFailure = [&](const QString& detail) {
        preparedCleanupError = QStringLiteral(
          "Prepared lease/run cleanup could not finish; retry the scan to recover its "
          "saved boundary. %1").arg(detail);
      };
    // A slot that hit the readiness timeout may still be returning when this Head finishes. Reap it
    // before dropping the operation coordinator so its reserved run doesn't leak into startup
    // recovery. Do this after Head has published, never on the readiness-deadline branch.
    for (const auto& retired : retiredSlots)
    {
      bool retiredCleanupSucceeded = true;
      if (retired->future.valid())
      {
        retired->future.wait();
        try
        {
          static_cast<void>(retired->future.get());
        }
        catch (const std::exception& error)
        {
          qCWarning(dedup::diagnostics::scan).noquote()
            << QStringLiteral("Prepared rolling slot %1 failed while returning: %2")
                 .arg(retired->sequence)
                 .arg(QString::fromUtf8(error.what()));
        }
        catch (...)
        {
          qCWarning(dedup::diagnostics::scan).noquote()
            << QStringLiteral("Prepared rolling slot %1 failed while returning.")
                 .arg(retired->sequence);
        }
      }
      if (retired->readinessWatchdog.valid())
      {
        retired->readinessWatchdog.wait();
        retired->readinessWatchdog = {};
      }
      const std::shared_ptr<DbWriteCoordinator> retiredCoordinator =
        retired->resources ? retired->resources->writeCoordinator : nullptr;
      const std::shared_ptr<PreparedLeaseRecoveryState> retiredLeaseRecovery =
        retired->resources ? retired->resources->preparedLeaseRecovery : nullptr;
      const std::optional<PreparedLeaseRecoverySnapshot> retiredPendingLeaseReturn =
        retiredLeaseRecovery ? retiredLeaseRecovery->snapshot() : std::nullopt;
      bool retiredCleanupComplete = false;
      if (retired->cleanupFuture.valid())
      {
        // An earlier boundary may already have queued the cleanup. Wait for that future instead of
        // submitting a second DELETE.
        retired->cleanupFuture.wait();
        try
        {
          const QString cleanupError = retired->cleanupFuture.get();
          retired->cleanupFuture = {};
          if (cleanupError.isEmpty())
          {
            retiredCleanupComplete = true;
            if (retiredLeaseRecovery && retiredPendingLeaseReturn.has_value())
            {
              retiredLeaseRecovery->clear();
            }
          }
          else
          {
            qCWarning(dedup::diagnostics::scan).noquote()
              << QStringLiteral("Could not return empty prepared rolling slot %1: %2")
                   .arg(retired->runId)
                   .arg(cleanupError);
          }
        }
        catch (const std::exception& error)
        {
          retired->cleanupFuture = {};
          qCWarning(dedup::diagnostics::scan).noquote()
            << QStringLiteral("Could not return empty prepared rolling slot %1: %2")
                 .arg(retired->runId)
                 .arg(QString::fromUtf8(error.what()));
        }
      }
      if (!retiredCleanupComplete
          && (retired->runId > 0 || retiredPendingLeaseReturn.has_value())
          && !retiredCoordinator)
      {
        const QString cleanupError = QStringLiteral(
          "Prepared exact lease recovery cannot run without a database writer.");
        qCWarning(dedup::diagnostics::scan).noquote() << cleanupError;
        retiredCleanupSucceeded = false;
        retainPreparedCleanupFailure(cleanupError);
      }
      if (!retiredCleanupComplete
          && (retired->runId > 0 || retiredPendingLeaseReturn.has_value())
          && retiredCoordinator)
      {
        invokeBeforePreparedLeaseCleanupForTesting(request, retired->runId);
        try
        {
          const QString cleanupError =
            retiredCoordinator
              ->submitCancellable(
                [abandonedRunId = retired->runId,
                 retiredPendingLeaseReturn,
                 preparedLeaseReturnHook =
                   request.beforeReturnCurrentTakeFileLeasesForTesting](
                   QSqlDatabase& writeDatabase) {
                   if (preparedLeaseReturnHook)
                   {
                     preparedLeaseReturnHook(true);
                   }
                   return cleanupPreparedLeaseAndRun(
                     writeDatabase, abandonedRunId, retiredPendingLeaseReturn);
                },
                std::stop_token{},
                DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
              .get();
          if (!cleanupError.isEmpty())
          {
            qCWarning(dedup::diagnostics::scan).noquote()
                   << QStringLiteral("Could not return empty prepared rolling slot %1: %2")
                        .arg(retired->runId)
                        .arg(cleanupError);
            retiredCleanupSucceeded = false;
            retainPreparedCleanupFailure(cleanupError);
          }
          else if (retiredLeaseRecovery && retiredPendingLeaseReturn.has_value())
          {
            retiredLeaseRecovery->clear();
          }
        }
        catch (const std::exception& error)
        {
          qCWarning(dedup::diagnostics::scan).noquote()
            << QStringLiteral("Could not return empty prepared rolling slot %1: %2")
                 .arg(retired->runId)
                 .arg(QString::fromUtf8(error.what()));
          retiredCleanupSucceeded = false;
          retainPreparedCleanupFailure(QString::fromUtf8(error.what()));
        }
      }
      const std::shared_ptr<RollingSlotCommitGate> retiredReturnGate =
        retired->resources ? retired->resources->rollingCommitGate : nullptr;
      if (retiredCleanupSucceeded && request.observeRollingSlotForTesting
          && retired->sequence > 0 && retiredReturnGate
          && retiredReturnGate->claimReturnedNotification())
      {
        request.observeRollingSlotForTesting(retired->sequence, QStringLiteral("returned"));
      }
    }
    // All active, completed and retired Prepared futures have finished by now. Retry the exact IDs
    // once on the writer before the parent drops its slot resources. If that fails, the shared
    // latch stays set for startup recovery. Head is never reset here.
    if (!retryPreparedLeaseRecovery(
          operationResources.preparedLeaseRecovery, operationResources.writeCoordinator))
    {
      const QString cleanupError = QStringLiteral(
        "Prepared exact lease recovery remains pending after terminal cleanup.");
      qCWarning(dedup::diagnostics::scan).noquote() << cleanupError;
      retainPreparedCleanupFailure(cleanupError);
    }
    const qint64 preparedRunId = std::exchange(operationResources.preparedRunId, 0);
    // No empty current reservation doesn't mean there is no admitted successor, so always go on to
    // the handoff drain below.
    if (preparedRunId > 0 && operationResources.writeCoordinator)
    try
    {
      const QString cleanupError =
        operationResources.writeCoordinator
          ->submitCancellable(
            [preparedRunId](QSqlDatabase& writeDatabase) {
              if (!writeDatabase.transaction())
              {
                return writeDatabase.lastError().text();
              }
              const QString cleanupError = cleanupPreparedLeaseAndRun(
                writeDatabase, preparedRunId, std::nullopt, false);
              if (!cleanupError.isEmpty())
              {
                writeDatabase.rollback();
                return cleanupError;
              }
              if (!writeDatabase.commit())
              {
                const QString error = writeDatabase.lastError().text();
                writeDatabase.rollback();
                return error;
              }
              return QString{};
            },
            std::stop_token{},
            DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
          .get();
      if (!cleanupError.isEmpty())
      {
        qCWarning(dedup::diagnostics::scan).noquote()
          << QStringLiteral("Could not return empty prepared rolling slot %1: %2")
               .arg(preparedRunId)
               .arg(cleanupError);
        operationResources.preparedRunId = preparedRunId;
        retainPreparedCleanupFailure(cleanupError);
      }
    }
    catch (const std::exception& error)
    {
      qCWarning(dedup::diagnostics::scan).noquote()
        << QStringLiteral("Could not return empty prepared rolling slot %1: %2")
             .arg(preparedRunId)
             .arg(QString::fromUtf8(error.what()));
      operationResources.preparedRunId = preparedRunId;
      retainPreparedCleanupFailure(QString::fromUtf8(error.what()));
    }
    if (preparedRunId > 0 && !operationResources.writeCoordinator)
    {
      const QString cleanupError = QStringLiteral(
        "Prepared reserved run cannot be cleaned without a database writer.");
      qCWarning(dedup::diagnostics::scan).noquote() << cleanupError;
      operationResources.preparedRunId = preparedRunId;
      retainPreparedCleanupFailure(cleanupError);
    }
    // runPipelineSlot may already have consumed a finished Prepared future (for example for
    // PreparedSlotTimeout), so the branches above may not have released these fields. They are safe
    // to drop only after both the lease retry and the reserved-run cleanup have been attempted on
    // the writer.
    operationResources.rollingPreparedResources.reset();
    operationResources.rollingPreparedReservedCandidates = 0;
    operationResources.rollingReservedTargetCandidates = 0;
    operationResources.rollingPreparedReadinessDeadlineMs = 0;
    operationResources.rollingPreparedSlotSequence = 0;
    operationResources.rollingPreparedSlotState.clear();
    if (operationResources.rollingPreparedHandoff)
    {
      if (queuedSlot && !queuedSlot->retired && queuedSlot->resources)
      {
        const std::shared_ptr<OperationResources> queued = queuedSlot->resources;
        if (queued->rollingCommitGate)
        {
          queued->rollingCommitGate->requestPreparedAbort();
        }
        if (queuedSlot->future.valid())
        {
          queuedSlot->future.wait();
          try
          {
            static_cast<void>(queuedSlot->future.get());
          }
          catch (const std::exception& error)
          {
            qCWarning(dedup::diagnostics::scan).noquote()
              << QStringLiteral("Queued Prepared rolling slot failed during operation retirement: %1")
                   .arg(QString::fromUtf8(error.what()));
          }
          catch (...)
          {
            qCWarning(dedup::diagnostics::scan).noquote()
              << QStringLiteral("Queued Prepared rolling slot failed during operation retirement.");
          }
        }
        if (queuedSlot->readinessWatchdog.valid())
        {
          queuedSlot->readinessWatchdog.wait();
        }
        if (!retryPreparedLeaseRecovery(
              queued->preparedLeaseRecovery, queued->writeCoordinator))
        {
          const QString cleanupError = QStringLiteral(
            "Queued Prepared exact lease recovery remains pending after terminal cleanup.");
          qCWarning(dedup::diagnostics::scan).noquote() << cleanupError;
          retainPreparedCleanupFailure(cleanupError);
        }
        if (queuedSlot->runId > 0 && queued->writeCoordinator)
        {
          invokeBeforePreparedLeaseCleanupForTesting(request, queuedSlot->runId);
          try
          {
            const QString cleanupError =
              queued->writeCoordinator
                ->submitCancellable(
                  [abandonedRunId = queuedSlot->runId](QSqlDatabase& writeDatabase) {
                    if (!writeDatabase.transaction())
                    {
                      return writeDatabase.lastError().text();
                    }
                    const QString cleanupError = cleanupPreparedLeaseAndRun(
                      writeDatabase, abandonedRunId, std::nullopt, false);
                    if (!cleanupError.isEmpty())
                    {
                      writeDatabase.rollback();
                      return cleanupError;
                    }
                    if (!writeDatabase.commit())
                    {
                      const QString error = writeDatabase.lastError().text();
                      writeDatabase.rollback();
                      return error;
                    }
                    return QString{};
                  },
                  std::stop_token{},
                  DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
                .get();
            if (!cleanupError.isEmpty())
            {
              qCWarning(dedup::diagnostics::scan).noquote()
                << QStringLiteral("Could not clean queued Prepared run %1: %2")
                     .arg(queuedSlot->runId)
                     .arg(cleanupError);
              retainPreparedCleanupFailure(cleanupError);
            }
          }
          catch (const std::exception& error)
          {
            qCWarning(dedup::diagnostics::scan).noquote()
              << QStringLiteral("Could not clean queued Prepared run %1: %2")
                   .arg(queuedSlot->runId)
                   .arg(QString::fromUtf8(error.what()));
            retainPreparedCleanupFailure(QString::fromUtf8(error.what()));
          }
        }
      }
    }
    if (preparedCleanupError.isEmpty()
        && request.observeRollingSlotForTesting && preparedReturnSequence > 0
        && preparedReturnGate && preparedReturnGate->claimReturnedNotification())
    {
      request.observeRollingSlotForTesting(
        preparedReturnSequence, QStringLiteral("returned"));
    }
  };
  const auto preparedRetirementGuard = qScopeGuard([&]() {
    operationResources.candidatePlanFence->stopAndJoin();
    operationResources.journalMaterializer->stopAndJoin();
    returnPreparedRollingSlot();
    // If the exact Prepared cleanup failed, recovery will use the saved run/lease proof, so don't
    // reset the whole session's Head leases underneath it. The producer may still be stopped below,
    // but its saved session stays as it is for the retry.
    const bool preparedCleanupBlocked = !preparedCleanupError.isEmpty();
    // Cancellation can arrive after the last foreground pass returned and its guard has run, and
    // Prepared never owns directory leases. So the producer needs one more cleanup here, once per
    // operation.
    const auto producer = operationResources.durableDiscoveryProducer;
    const auto writer = operationResources.writeCoordinator;
    if (!producer)
    {
      return;
    }
    // Capture ownership before the joins, which can consume a completion-only boundary or discard a
    // detached native result. What is left after them doesn't prove which lease was held on entry.
    const DurableDiscoveryProducer::ProducerSnapshot preRetirementSnapshot =
      producer->snapshot();
    const qint64 producerSessionId = producer->inputs().sessionId;

    // The service actor may still own a command after the last foreground page returned. Join every
    // producer actor before reading or resetting its continuation, otherwise this races with lease,
    // completion and native state the actor owns.
    producer->stopAndJoinServiceActor();
    producer->stopAndJoinNativeAdvanceActor();
    producer->stopAndJoinNativeAdmissionActor();

    const auto continuation = producer->continuationOwner();
    if (!continuation || !writer)
    {
      return;
    }
    QSet<qint64> sessions;
    if (continuation->leasedDirectory && continuation->leasedDirectory->sessionId > 0)
    {
      sessions.insert(continuation->leasedDirectory->sessionId);
    }
    if (continuation->prefetchedDirectory && continuation->prefetchedDirectory->sessionId > 0)
    {
      sessions.insert(continuation->prefetchedDirectory->sessionId);
    }
    if (continuation->pendingDirectoryLeaseSessionId > 0)
    {
      sessions.insert(continuation->pendingDirectoryLeaseSessionId);
    }
    // After a finished command the producer may have no directory pointer while the session still
    // owns saved work. Use the deferred identity captured by the Head guard. An empty producer
    // snapshot doesn't prove that nothing needs recovery.
    if (operationResources.deferredDurableLeaseRecoverySessionId > 0)
    {
      sessions.insert(operationResources.deferredDurableLeaseRecoverySessionId);
    }
    // clearCurrentDirectory() drops leasedDirectory once a finish transaction is queued. When that
    // completion is the only work left we still need the producer's session, otherwise a late
    // cancellation can strand the in-progress lease because the field-based session set is empty.
    if ((preRetirementSnapshot.hasPendingWork || producer->hasPendingWork())
        && producerSessionId > 0)
    {
      sessions.insert(producerSessionId);
    }
    if (preparedCleanupBlocked)
    {
      qCWarning(dedup::diagnostics::scan).noquote()
        << QStringLiteral(
             "Prepared cleanup failed; retaining the durable discovery session for recovery.");
      return;
    }
    if (sessions.isEmpty())
    {
      return;
    }
    continuation->walker.reset();
    continuation->nativeStreamMemory.release();
    continuation->nativeStreamAdmissionPending = false;
    continuation->nativeAdvancePending = false;
    sessions.remove(operationResources.partialPersistenceLeaseOwnerSessionId);
    if (sessions.isEmpty())
    {
      // The final partial pump returns these leases together with its staged prefix. Waiting for
      // another writer task behind it would make cancellation block on saving the partial results.
      return;
    }
    if (request.beforeOperationRetirementDurableLeaseRecoveryForTesting)
    {
      request.beforeOperationRetirementDurableLeaseRecoveryForTesting();
    }
    try
    {
      const QString error = writer->submit([sessions](QSqlDatabase& database) {
        QString failure;
        for (const qint64 sessionId : sessions)
        {
          if (!dedup::DurableScanState::returnOutstandingLeases(database, sessionId, &failure))
          {
            return failure.isEmpty()
              ? QStringLiteral("The retained discovery leases could not be returned.") : failure;
          }
        }
        return QString{};
      }).get();
      if (!error.isEmpty())
      {
        qCWarning(dedup::diagnostics::scan).noquote() << error;
      }
      else
      {
        operationResources.deferredDurableLeaseRecoverySessionId = 0;
      }
    }
    catch (...)
    {
      logDatabaseWarningNoexcept(
        "Retained discovery leases could not be returned; startup recovery will reset them.");
    }
  });

  // A frontier continuation is still the same scan for the user, so don't start another pass while
  // it is paused. The normal pause gate sits below the worker setup, and this one covers the gap
  // between passes. Cancellation falls through to runSinglePass(), which saves partial results
  // crash-safely.
  QElapsedTimer operationPauseStatusTimer;
  operationPauseStatusTimer.start();
  quint64 operationPauseAdmissionToken = 0;
  const auto releaseOperationPauseAdmission = [&]() noexcept {
    if (operationPauseAdmissionToken != 0 && operationResources.durableDiscoveryProducer)
    {
      operationResources.durableDiscoveryProducer->releaseNativeAdmissionPause(
        operationPauseAdmissionToken);
      operationPauseAdmissionToken = 0;
    }
  };
  [[maybe_unused]] const auto operationPauseAdmissionGuard =
    qScopeGuard(releaseOperationPauseAdmission);
  const auto waitForOperationResume = [&]() {
    if (scanControl == nullptr)
    {
      return true;
    }
    bool pauseAcknowledged = false;
    while (scanControl->pauseRequested.load(std::memory_order_acquire))
    {
      if (scanControl->cancellationRequested())
      {
        releaseOperationPauseAdmission();
        return false;
      }
      if (operationResources.durableDiscoveryProducer)
      {
        if (operationPauseAdmissionToken == 0)
        {
          operationPauseAdmissionToken =
            operationResources.durableDiscoveryProducer->acquireNativeAdmissionPause();
        }
        if (!operationResources.durableDiscoveryProducer->pauseBoundaryQuiescent())
        {
          QMutexLocker locker(&scanControl->pauseMutex);
          if (scanControl->pauseRequested.load(std::memory_order_acquire))
          {
            scanControl->pauseCondition.wait(&scanControl->pauseMutex, 25);
          }
          continue;
        }
      }
      if (!pauseAcknowledged && operationResources.preparedProgressPublicationFence)
      {
        // The shared pause is published here. Prepared native work and results are not cancelled.
        // Only a callback that hasn't been admitted yet is suppressed.
        operationResources.preparedProgressPublicationFence->acknowledgePause();
        pauseAcknowledged = true;
        if (scanControl->cancellationRequested())
        {
          releaseOperationPauseAdmission();
          return false;
        }
      }
      if (progressCallback && operationPauseStatusTimer.elapsed() >= 1200)
      {
        ScanProgress paused;
        paused.processed = completedFilesAcrossDurableTakes;
        paused.total = qMax(completedFilesAcrossDurableTakes, latestTotalAcrossDurableTakes);
        paused.discoveredCandidates = qMax<qint64>(
          discoveredCandidatesAcrossDurableTakes,
          static_cast<qint64>(paused.processed));
        paused.plannedTotal = qMax<qint64>(
          plannedTotalAcrossDurableTakes,
          paused.discoveredCandidates);
        paused.candidatePlanCountSessionWide =
          candidatePlanCountSessionWideAcrossDurableTakes;
        paused.candidatePlanGeneration = candidatePlanGenerationAcrossDurableTakes;
        paused.plannedTotalFinal = plannedTotalFinalAcrossDurableTakes;
        paused.processedBaseline = processedBaselineAcrossDurableTakes;
        paused.processedBaselineKnown = processedBaselineKnownAcrossDurableTakes;
        paused.remainingKnown = qMax<qint64>(
          0, paused.plannedTotal - static_cast<qint64>(paused.processed));
        paused.elapsedMs = operationResources.rollingCoordinator
                             ? operationResources.rollingCoordinator->monotonicMilliseconds(
                                 request.rollingMonotonicMillisecondsForTesting)
                             : 0;
        paused.skippedCloudFiles = skippedCloudFilesAcrossDurableTakes;
        paused.skippedUnreadableFiles = skippedUnreadableFilesAcrossDurableTakes;
        paused.skippedDirectories = skippedDirectoriesAcrossDurableTakes;
        paused.skippedInvalidEntries = skippedInvalidEntriesAcrossDurableTakes;
        paused.activeDirectoryIssues =
          activeDirectoryIssuesAcrossDurableTakes.load(std::memory_order_acquire);
        paused.stage = QStringLiteral("Paused. Resume to continue.");
        paused.phase = dedup::ScanPhase::BaselineDiscovery;
        paused.kind = operationKind.value_or(dedup::ScanKind::NewBaseline);
        paused.validatedCandidates = validatedCandidatesAcrossDurableTakes;
        paused.reusedHashes = reusedHashesAcrossDurableTakes;
        paused.contentHashedFiles = contentHashedFilesAcrossDurableTakes;
        paused.contentHashedBytes = contentHashedBytesAcrossDurableTakes;
        paused.databaseWaitMs = databaseWaitMsAcrossDurableTakes;
        paused.stageRowsCommitted = stageRowsCommittedAcrossDurableTakes;
        paused.committedResultsAvailable = committedResultsAvailable;
        paused.committedResultsGeneration = committedResultsGenerationAcrossDurableTakes;
        paused.rollingCommitMetricsAuthoritative = true;
        paused.rollingCommitMetricsValid = operationResources.rollingCommitMetricsValid;
        paused.rollingLastCompletedHeadSlotSequence =
          operationResources.rollingLastCompletedHeadSlotSequence;
        paused.rollingCommitDurationMs = operationResources.rollingCommitDurationMs;
        paused.rollingCommitOverlapMs = operationResources.rollingCommitOverlapMs;
        if (operationResources.rollingCoordinator)
        {
          paused.telemetryRevision =
            operationResources.rollingCoordinator->reserveTelemetryRevision();
          const RollingRateWindowSnapshot rate =
            operationResources.rollingCoordinator->currentRate();
          paused.validationFilesPerSecond = rate.validationFilesPerSecond;
          paused.hashMiBPerSecond = rate.hashMiBPerSecond;
          // A paused scan has no meaningful ETA. Keep the rate samples so Resume can estimate again
          // without counting the pause as working time.
          paused.estimatedRemainingMs = -1;
          paused.etaStable = false;
        }
        normalizeScanPlanTelemetry(
          planProcessedWithBaseline(
            paused.processed, paused.processedBaseline, paused.processedBaselineKnown),
          paused.discoveredCandidates,
          paused.plannedTotal,
          paused.remainingKnown,
          paused.plannedTotalFinal,
          paused.candidatePlanCountSessionWide, paused.uniqueChecked);
        // The pause packet comes straight from the coordinator and skips the per-take adjusted
        // callback. Fold it into the final snapshot too, so cancelling while paused doesn't lose
        // the discovery high-water mark the UI already showed.
        mergeTerminalPlanTelemetry(paused);
        progressCallback(paused);
        operationPauseStatusTimer.restart();
      }
      QMutexLocker locker(&scanControl->pauseMutex);
      if (!scanControl->pauseRequested.load(std::memory_order_acquire))
      {
        break;
      }
      scanControl->pauseCondition.wait(&scanControl->pauseMutex, 250);
    }
    if (pauseAcknowledged && !scanControl->cancellationRequested())
    {
      operationResources.preparedProgressPublicationFence->resume();
    }
    releaseOperationPauseAdmission();
    return !scanControl->cancellationRequested();
  };

  struct ActiveScanReclaimState final
  {
    std::atomic_bool inFlight{false};
    std::atomic_bool gcExhausted{false};
    std::mutex continuationMutex;
    dedup::SupersededSessionGcContinuation gcContinuation;
  };
  const auto activeScanReclaim = std::make_shared<ActiveScanReclaimState>();
  QElapsedTimer activeScanReclaimTimer;

  while (true)
  {
    if (!preparedCleanupError.isEmpty())
    {
      ScanResult failed;
      failed.operationId = request.context.operationId;
      failed.dataEpoch = request.context.dataEpoch;
      finalizeTerminationReason(failed);
      overlayDurableBreakdownForReturn(failed);
      return failed;
    }
    // Ignore the return value. If the scan was cancelled while paused, runSinglePass() still has to
    // run so it can return leases and save the validated Head prefix atomically.
    static_cast<void>(waitForOperationResume());
    const int filesBeforeThisTake = completedFilesAcrossDurableTakes;
    const qint64 discoveredBeforeThisTake = discoveredCandidatesAcrossDurableTakes;
    const qint64 plannedBeforeThisTake = plannedTotalAcrossDurableTakes;
    const bool plannedTotalFinalBeforeThisTake = plannedTotalFinalAcrossDurableTakes;
    const int candidatePlanGenerationBeforeThisTake =
      candidatePlanGenerationAcrossDurableTakes;
    const int processedBeforeCandidatePlanGenerationThisTake =
      processedBeforeCandidatePlanGenerationAcrossDurableTakes;
    const int processedInCandidatePlanGenerationBeforeThisTake =
      processedInCandidatePlanGenerationAcrossDurableTakes;
    const qint64 processedBaselineBeforeThisTake = processedBaselineAcrossDurableTakes;
    const int processedBaselineGenerationBeforeThisTake =
      processedBaselineGenerationAcrossDurableTakes;
    const bool processedBaselineKnownBeforeThisTake =
      processedBaselineKnownAcrossDurableTakes;
    // Head and Prepared callbacks both go through this lambda, so the switch from local to
    // session-wide plan telemetry is an atomic latch. It lives on the heap because a timed-out
    // Prepared slot is reaped asynchronously and its callback can outlive this loop iteration.
    const auto candidatePlanCountSessionWideThisTake =
      std::make_shared<std::atomic_bool>(candidatePlanCountSessionWideAcrossDurableTakes);
    // The low-level invalidation marker is sent only once, so remember it for the rest of this
    // take. Otherwise a later packet from the new plan could bring back the old discovered/planned
    // bases or exact latch.
    const auto candidatePlanInvalidatedThisTake = std::make_shared<std::atomic_bool>(false);
    if (!operationResources.rollingProgressSink)
    {
      operationResources.rollingProgressSink =
        std::make_shared<OperationResources::RollingProgressSink>();
    }
    const auto rollingProgressSink = operationResources.rollingProgressSink;
    std::function<void(const ScanProgress&)> adjustedProgressCallback;
    if (progressCallback)
    {
      adjustedProgressCallback =
        [progressCallback,
         scanControl,
         filesBeforeThisTake,
         validatedCandidatesAcrossDurableTakes,
         reusedHashesAcrossDurableTakes,
         contentHashedFilesAcrossDurableTakes,
         contentHashedBytesAcrossDurableTakes,
         databaseWaitMsAcrossDurableTakes,
         stageRowsCommittedAcrossDurableTakes,
         committedResultsGenerationAcrossDurableTakes,
         rollingCoordinator = operationResources.rollingCoordinator,
         configuredScopeUnavailable = operationResources.configuredScopeUnavailable,
         rollingClock = request.rollingMonotonicMillisecondsForTesting,
         rollingRateObserver = request.observeRollingRateForTesting,
         saturatedAdd,
         saturatedAdd64,
          saturatedAddUnsigned64,
          discoveredBeforeThisTake,
          plannedBeforeThisTake,
          plannedTotalFinalBeforeThisTake,
             candidatePlanGenerationBeforeThisTake,
             processedBeforeCandidatePlanGenerationThisTake,
             processedInCandidatePlanGenerationBeforeThisTake,
             processedBaselineBeforeThisTake,
             processedBaselineGenerationBeforeThisTake,
             processedBaselineKnownBeforeThisTake,
             candidatePlanCountSessionWideThisTake,
             candidatePlanInvalidatedThisTake,
             mergeTerminalPlanTelemetry,
             weakRollingProgressSink =
               std::weak_ptr<OperationResources::RollingProgressSink>(rollingProgressSink),
            &activeDirectoryIssuesAcrossDurableTakes](const ScanProgress& progress) {
              ScanProgress adjusted = progress;
              if (configuredScopeUnavailable->load(std::memory_order_acquire))
              {
                adjusted.baselineCoverageComplete = false;
              }
             if (progress.candidatePlanInvalidated)
             {
               candidatePlanCountSessionWideThisTake->store(false, std::memory_order_release);
               candidatePlanInvalidatedThisTake->store(true, std::memory_order_release);
             }
             const bool planWasInvalidated =
               candidatePlanInvalidatedThisTake->load(std::memory_order_acquire);
            const bool sessionWidePlan =
              (!progress.candidatePlanInvalidated
               && candidatePlanCountSessionWideThisTake->load(std::memory_order_acquire))
              || progress.candidatePlanCountSessionWide;
            const bool startsNewPlanGeneration =
              progress.candidatePlanGeneration > candidatePlanGenerationBeforeThisTake;
            const int progressBaselineGeneration =
              qMax(0, progress.candidatePlanGeneration);
            const bool progressBaselineGenerationAcceptable =
              progress.processedBaselineKnown
              && (!processedBaselineKnownBeforeThisTake
                  || (progressBaselineGeneration > 0
                      && (processedBaselineGenerationBeforeThisTake <= 0
                          || progressBaselineGeneration >= processedBaselineGenerationBeforeThisTake))
                  || (progressBaselineGeneration <= 0
                      && processedBaselineGenerationBeforeThisTake <= 0));
            if (planWasInvalidated)
            {
              // An invalidated plan must not inherit the previous generation's checked prefix. A
              // later packet sets a new baseline through the normal generation branch.
              adjusted.processedBaseline = 0;
              adjusted.processedBaselineKnown = false;
            }
            else if (progressBaselineGenerationAcceptable)
            {
              adjusted.processedBaseline = qMax<qint64>(0, progress.processedBaseline);
              adjusted.processedBaselineKnown = true;
            }
            else if (startsNewPlanGeneration)
            {
              // A new generation without an accepted saved snapshot has an unknown baseline.
              // Keeping the older prefix would make the new total look already checked.
              adjusted.processedBaseline = 0;
              adjusted.processedBaselineKnown = false;
            }
            else if (processedBaselineKnownBeforeThisTake)
            {
              adjusted.processedBaseline = processedBaselineBeforeThisTake;
              adjusted.processedBaselineKnown = true;
            }
            if (sessionWidePlan && startsNewPlanGeneration)
            {
              // A new discovery generation revalidates an absolute membership snapshot, so its
              // local count overlaps the previous one. Merge by maximum so the same files aren't
              // reported as newly checked twice.
              adjusted.processed = qMax(filesBeforeThisTake, progress.processed);
              adjusted.total = qMax(filesBeforeThisTake, progress.total);
            }
            else if (sessionWidePlan)
            {
              adjusted.processed = qMax(
                processedBeforeCandidatePlanGenerationThisTake,
                saturatedAdd(
                  processedInCandidatePlanGenerationBeforeThisTake,
                  progress.processed));
              adjusted.total = qMax(
                processedBeforeCandidatePlanGenerationThisTake,
                saturatedAdd(
                  processedInCandidatePlanGenerationBeforeThisTake,
                  progress.total));
            }
            else
            {
              adjusted.processed = saturatedAdd(filesBeforeThisTake, progress.processed);
              adjusted.total = saturatedAdd(filesBeforeThisTake, progress.total);
            }
            if (sessionWidePlan)
            {
              candidatePlanCountSessionWideThisTake->store(true, std::memory_order_release);
            }
            if (sessionWidePlan)
            {
              // Saved candidate-plan counters are absolute for their session generation and already
              // include earlier takes. Adding the processed prefix would count the same files
              // twice, also when a new generation is first seen.
              // A Prepared/open snapshot from the same generation can be older than the last Head
              // snapshot, for example when the successor was admitted before the previous discovery
              // envelope committed. Keep the high-water mark then. Only a new generation or an
              // invalidated plan may lower the count.
              adjusted.discoveredCandidates = startsNewPlanGeneration || planWasInvalidated
                                                ? progress.discoveredCandidates
                                                : qMax(
                                                    discoveredBeforeThisTake,
                                                    progress.discoveredCandidates);
              adjusted.plannedTotal = startsNewPlanGeneration || planWasInvalidated
                                        ? progress.plannedTotal
                                        : qMax(plannedBeforeThisTake, progress.plannedTotal);
              adjusted.candidatePlanGeneration = qMax(
                candidatePlanGenerationBeforeThisTake,
                progress.candidatePlanGeneration);
            }
            else
            {
              adjusted.discoveredCandidates = saturatedAdd64(
                planWasInvalidated ? qint64{0} : discoveredBeforeThisTake,
                progress.discoveredCandidates);
              adjusted.plannedTotal = saturatedAdd64(
                planWasInvalidated ? qint64{0} : plannedBeforeThisTake,
                progress.plannedTotal);
            }
            adjusted.candidatePlanCountSessionWide = sessionWidePlan;
            adjusted.plannedTotalFinal =
              planWasInvalidated
                ? progress.plannedTotalFinal
                : startsNewPlanGeneration
                ? progress.plannedTotalFinal
                : plannedTotalFinalBeforeThisTake || progress.plannedTotalFinal;
           if (!adjusted.plannedTotalFinal)
           {
             adjusted.plannedTotal = qMax<qint64>(
               adjusted.plannedTotal, adjusted.discoveredCandidates);
           }
           normalizeScanPlanTelemetry(
             planProcessedWithBaseline(
               adjusted.processed,
               adjusted.processedBaseline,
               adjusted.processedBaselineKnown),
             adjusted.discoveredCandidates,
             adjusted.plannedTotal,
             adjusted.remainingKnown,
             adjusted.plannedTotalFinal,
             adjusted.candidatePlanCountSessionWide, adjusted.uniqueChecked);
           if (sessionWidePlan)
           {
             // The saved membership ledger is already an upper bound for the whole operation. Clamp
             // the int `total` to it. Adding the processed prefix again would double count when a
             // take resumes, and replacing `total` would turn members from an earlier user
             // operation into new work.
             adjusted.total = static_cast<int>(qMin<qint64>(
               std::numeric_limits<int>::max(),
               qMax<qint64>(
                 adjusted.processed,
                 qMin<qint64>(adjusted.total, adjusted.plannedTotal))));
           }
          adjusted.validatedCandidates = saturatedAdd64(
            validatedCandidatesAcrossDurableTakes, progress.validatedCandidates);
          adjusted.reusedHashes =
            saturatedAdd64(reusedHashesAcrossDurableTakes, progress.reusedHashes);
          adjusted.contentHashedFiles = saturatedAdd64(
            contentHashedFilesAcrossDurableTakes, progress.contentHashedFiles);
          adjusted.contentHashedBytes = saturatedAdd64(
            contentHashedBytesAcrossDurableTakes, progress.contentHashedBytes);
          // Consistency generations can revalidate files of the same plan. Cap the visible
          // candidate and rate counters at the unique checked prefix so that pass isn't counted as
          // a second set of files.
          adjusted.validatedCandidates = qMin<qint64>(
            adjusted.validatedCandidates, adjusted.processed);
          adjusted.reusedHashes = qMin(
            adjusted.reusedHashes, adjusted.validatedCandidates);
           adjusted.contentHashedFiles = qMin(
             adjusted.contentHashedFiles, adjusted.validatedCandidates);
           // These counters describe unique checked files. A fallback consistency generation may
           // reuse a file this operation already hashed, so count it in only one category. Physical
           // read totals are still available in contentHashedBytes and the advanced stage
           // diagnostics.
           adjusted.reusedHashes = qMin(
             adjusted.reusedHashes,
             qMax<qint64>(0, adjusted.validatedCandidates - adjusted.contentHashedFiles));
          adjusted.databaseWaitMs =
            saturatedAdd64(databaseWaitMsAcrossDurableTakes, progress.databaseWaitMs);
           adjusted.stageRowsCommitted = saturatedAdd64(
              stageRowsCommittedAcrossDurableTakes, progress.stageRowsCommitted);
            if (progress.activeDirectoryIssuesAuthoritative
                && progress.activeDirectoryIssues >= 0)
            {
              activeDirectoryIssuesAcrossDurableTakes.store(
                progress.activeDirectoryIssues, std::memory_order_release);
            }
            adjusted.activeDirectoryIssuesAuthoritative =
              progress.activeDirectoryIssuesAuthoritative;
            adjusted.activeDirectoryIssues = progress.activeDirectoryIssuesAuthoritative
                                               ? activeDirectoryIssuesAcrossDurableTakes.load(
                                                   std::memory_order_acquire)
                                               : -1;
           adjusted.committedResultsGeneration = saturatedAddUnsigned64(
             committedResultsGenerationAcrossDurableTakes,
             progress.committedResultsGeneration);
           if (rollingCoordinator)
           {
              const qint64 elapsedMs = qMax<qint64>(
                1, rollingCoordinator->monotonicMilliseconds(rollingClock));
              adjusted.elapsedMs = elapsedMs;
              // Pause packets sent inside a slot keep their processing phase and have no database
              // wait reason. Don't put a positive ETA back on them.
              const bool etaAllowed =
                (scanControl == nullptr
                 || (!scanControl->cancellationRequested()
                     && !scanControl->pauseRequested.load(std::memory_order_acquire)))
                && routineScanWaitAllowsEta(adjusted.waitReason)
                && adjusted.cancellationStep == dedup::ScanCancellationStep::None
                && adjusted.phase != dedup::ScanPhase::Cancelling
                && adjusted.phase != dedup::ScanPhase::Finalizing;
              if (etaAllowed)
              {
                const auto eta = rollingCoordinator->progressEta(
                  elapsedMs,
                  adjusted.processed,
                  adjusted.plannedTotal,
                  adjusted.plannedTotalFinal,
                  adjusted.processedBaseline,
                  adjusted.processedBaselineKnown);
                adjusted.estimatedRemainingMs = eta.estimatedRemainingMs;
                adjusted.etaStable = eta.stable;
              }
              else
              {
                adjusted.estimatedRemainingMs = -1;
                adjusted.etaStable = false;
              }
              const RollingRateWindowSnapshot rate = rollingCoordinator->appendRateSample(
               RollingRateWindowPoint{
                 .elapsedMs = elapsedMs,
                 .validatedCandidates = adjusted.validatedCandidates,
                 .reusedHashes = adjusted.reusedHashes,
                 .contentHashedFiles = adjusted.contentHashedFiles,
                 .contentHashedBytes = adjusted.contentHashedBytes,
               });
             const RollingRateWindowPoint currentPoint = rollingCoordinator->currentPoint();
             adjusted.validatedCandidates = currentPoint.validatedCandidates;
             adjusted.reusedHashes = currentPoint.reusedHashes;
             adjusted.contentHashedFiles = currentPoint.contentHashedFiles;
             adjusted.contentHashedBytes = currentPoint.contentHashedBytes;
             adjusted.validationFilesPerSecond = rate.validationFilesPerSecond;
             adjusted.hashMiBPerSecond = rate.hashMiBPerSecond;
             if (rollingRateObserver)
             {
               rollingRateObserver(
                 elapsedMs,
                 adjusted.validatedCandidates,
                 adjusted.contentHashedBytes,
                 rate);
              }
            }
            else
            {
              adjusted.elapsedMs = 0;
            }
            mergeTerminalPlanTelemetry(adjusted);
            if (const auto finalSink = weakRollingProgressSink.lock())
            {
              finalSink->publishFinal(std::move(adjusted));
            }
        };
    }
    {
      std::lock_guard lock(operationResources.rollingProgressSink->mutex);
      operationResources.rollingProgressSink->callback = adjustedProgressCallback;
      operationResources.rollingProgressSink->operationId = request.context.operationId;
      operationResources.rollingProgressSink->dataEpoch = request.context.dataEpoch;
      operationResources.rollingProgressSink->finalCallback =
        [progressCallback, mergeTerminalPlanTelemetry](const ScanProgress& packet) {
          // Discovery-only notifications bypass the additive take wrapper but still count for the
          // totals of a cancelled or failed result.
          mergeTerminalPlanTelemetry(packet);
          if (progressCallback)
          {
            progressCallback(packet);
          }
        };
    }
    if (operationResources.rollingPreparedResources
        && operationResources.rollingPreparedResources->rollingTelemetrySuppressed)
    {
      // Promotion changed the slot's telemetry base while it was hidden. Release it only after the
      // sink above points at this take's adjusted callback, so no packet combines the old wrapper
      // with the new base.
      operationResources.rollingPreparedResources->rollingTelemetrySuppressed->store(
        false, std::memory_order_release);
    }
    // A generation change can happen inside the slot, since journal reconciliation may restart a
    // scope after part of the old snapshot was checked. Pass in how much work earlier pages already
    // cover, so the slot doesn't take the new snapshot as a second baseline.
    operationResources.processedBeforeCurrentPass = qMax<qint64>(0, filesBeforeThisTake);
    ScanResult page = runSinglePass(
      request, adjustedProgressCallback, scanControl, &operationResources);
    if (request.beforeReturnedPageBaselineGuardForTesting)
    {
      request.beforeReturnedPageBaselineGuardForTesting(page);
    }
    // runPipelineSlot may return a page from a Prepared or final path after the last progress
    // callback, so apply the operation's baseline again. The page's own processed count doesn't
    // change.
    // A slot that finishes after a candidate-plan restart belongs to the new generation and keeps
    // its own baseline, because copying the old one would give the new generation a stale checked
    // prefix. A page without a generation matches only when the operation has none either.
    const int returnedPageBaselineGeneration = qMax(0, page.candidatePlanGeneration);
    const bool returnedPageBaselineGenerationMatches =
      returnedPageBaselineGeneration == operationResources.processedBaselineGeneration
      || (returnedPageBaselineGeneration == 0
          && operationResources.processedBaselineGeneration == 0);
    if (operationResources.processedBaselineKnown && returnedPageBaselineGenerationMatches)
    {
      page.processedBaseline = operationResources.processedBaseline;
      page.processedBaselineKnown = true;
    }
    page.rollingHeadSlotSequence = operationResources.rollingHeadSlotSequence;
    page.rollingPreparedSlotSequence = operationResources.rollingPreparedSlotSequence;
    page.rollingHeadSlotState = operationResources.rollingHeadSlotState;
    page.rollingPreparedSlotState = operationResources.rollingPreparedSlotState;
    page.rollingHeadSlotStateCode = rollingSlotStateCode(page.rollingHeadSlotState);
    page.rollingPreparedSlotStateCode = rollingSlotStateCode(page.rollingPreparedSlotState);
    page.telemetryRevision = operationResources.rollingCoordinator
                               ? operationResources.rollingCoordinator->currentTelemetryRevision()
                               : page.telemetryRevision;
    page.rollingActiveCandidates = operationResources.rollingActiveCandidates;
    page.rollingPreparedCandidates = operationResources.rollingPreparedCandidates;
    page.rollingSealedCandidates = operationResources.rollingSealedCandidates;
    page.rollingValidatedUncommitted = operationResources.rollingValidatedUncommitted;
    page.rollingWriterQueueDelayMs = operationResources.rollingWriterQueueDelayMs;
    page.rollingStageWriteDurationMs = operationResources.rollingStageWriteDurationMs;
    page.rollingCommitDurationMs = operationResources.rollingCommitDurationMs;
    page.rollingCommitOverlapMs = operationResources.rollingCommitOverlapMs;
    page.rollingCommitMetricsAuthoritative = true;
    page.rollingCommitMetricsValid = operationResources.rollingCommitMetricsValid;
    page.rollingLastCompletedHeadSlotSequence =
      operationResources.rollingLastCompletedHeadSlotSequence;
    page.rollingValidatorIdleMs = operationResources.rollingValidatorIdleMs;
    page.rollingAdaptiveTargetCandidates = operationResources.rollingAdaptiveTargetCandidates;
    page.rollingHeadReservedCandidates = operationResources.rollingHeadReservedCandidates;
    page.rollingPreparedReservedCandidates = operationResources.rollingPreparedReservedCandidates;
    page.rollingCommittedFilesPerSecond = operationResources.rollingCommittedFilesPerSecond;
    page.rollingPredictedWalBytes = operationResources.rollingPredictedWalBytes;
    page.rollingPredictedCandidateMemoryBytes =
      operationResources.rollingPredictedCandidateMemoryBytes;
    page.rollingAdaptiveDecisionReason = operationResources.rollingAdaptiveDecisionReason;
    if (operationResources.rollingCoordinator)
    {
      const RollingRateWindowSnapshot rate =
        operationResources.rollingCoordinator->currentRate();
      page.validationFilesPerSecond = rate.validationFilesPerSecond;
      page.hashMiBPerSecond = rate.hashMiBPerSecond;
    }
     if (page.candidatePlanInvalidated)
     {
       candidatePlanCountSessionWideThisTake->store(false, std::memory_order_release);
     }
     const bool sessionWidePlan =
       (!page.candidatePlanInvalidated
        && candidatePlanCountSessionWideThisTake->load(std::memory_order_acquire))
       || page.candidatePlanCountSessionWide;
     const bool startsNewPlanGeneration =
       page.candidatePlanGeneration > candidatePlanGenerationBeforeThisTake;
     const int localPageProcessed = page.processed;
     const int localPageTotal = page.total;
     if (sessionWidePlan && startsNewPlanGeneration)
     {
       page.processed = qMax(filesBeforeThisTake, localPageProcessed);
       page.total = qMax(filesBeforeThisTake, localPageTotal);
     }
     else if (sessionWidePlan)
     {
       page.processed = qMax(
         processedBeforeCandidatePlanGenerationThisTake,
         saturatedAdd(
           processedInCandidatePlanGenerationBeforeThisTake,
           page.processed));
       page.total = qMax(
         processedBeforeCandidatePlanGenerationThisTake,
         saturatedAdd(
           processedInCandidatePlanGenerationBeforeThisTake,
           localPageTotal));
     }
     else
     {
       page.processed = saturatedAdd(filesBeforeThisTake, page.processed);
       page.total = saturatedAdd(filesBeforeThisTake, page.total);
     }
     candidatePlanCountSessionWideThisTake->store(
       sessionWidePlan, std::memory_order_release);
     if (sessionWidePlan)
     {
       if (!startsNewPlanGeneration && !page.candidatePlanInvalidated)
       {
         page.discoveredCandidates = qMax<qint64>(
           discoveredBeforeThisTake, page.discoveredCandidates);
         page.plannedTotal = qMax<qint64>(plannedBeforeThisTake, page.plannedTotal);
       }
       else
       {
         page.discoveredCandidates = qMax<qint64>(0, page.discoveredCandidates);
         page.plannedTotal = qMax<qint64>(0, page.plannedTotal);
       }
     }
     else
     {
       page.discoveredCandidates = saturatedAdd64(
         page.candidatePlanInvalidated ? qint64{0} : discoveredBeforeThisTake,
         page.discoveredCandidates);
       page.plannedTotal = saturatedAdd64(
         page.candidatePlanInvalidated ? qint64{0} : plannedBeforeThisTake,
         page.plannedTotal);
     }
     page.plannedTotalFinal = page.candidatePlanInvalidated
                               ? page.plannedTotalFinal
                               : startsNewPlanGeneration
                               ? page.plannedTotalFinal
                               : plannedTotalFinalBeforeThisTake || page.plannedTotalFinal;
     if (!page.candidatePlanInvalidated && !startsNewPlanGeneration
         && plannedTotalFinalBeforeThisTake)
     {
       // The operation already accepted an exact fence for this generation. A later open or local
       // page must not replace that total with its own lower bound or a stale Prepared snapshot.
       // Validation events can include a consistency revisit, so they must not enlarge it either.
       page.plannedTotal = plannedTotalAcrossDurableTakes;
       page.plannedTotalFinal = true;
     }
    if (!page.plannedTotalFinal)
    {
      page.plannedTotal = qMax<qint64>(page.plannedTotal, page.discoveredCandidates);
    }
    normalizeScanPlanTelemetry(
      planProcessedWithBaseline(
        page.processed, page.processedBaseline, page.processedBaselineKnown),
      page.discoveredCandidates,
      page.plannedTotal,
      page.remainingKnown,
      page.plannedTotalFinal,
      page.candidatePlanCountSessionWide, page.uniqueChecked);
    // `mergeTerminalPlanTelemetry()` works with operation-level values from the adjusted callback.
    // Convert this local page to operation totals first, otherwise the previous take is added twice
    // when the count isn't session-wide.
    if (request.beforeTerminalPlanTelemetryFoldForTesting)
    {
      request.beforeTerminalPlanTelemetryFoldForTesting(page);
    }
    foldTerminalPlanTelemetry(page);
    const int pageBaselineGeneration = qMax(0, page.candidatePlanGeneration);
    if (page.candidatePlanInvalidated)
    {
      // The invalidation marker drops the old prefix even when the generation number is reused.
      // Wait for the new snapshot before showing a baseline again.
      processedBaselineAcrossDurableTakes = 0;
      processedBaselineGenerationAcrossDurableTakes = pageBaselineGeneration;
      processedBaselineKnownAcrossDurableTakes = false;
      page.processedBaseline = 0;
      page.processedBaselineKnown = false;
    }
    else if (page.processedBaselineKnown)
    {
      const bool newerOrSameGeneration =
        !processedBaselineKnownAcrossDurableTakes
        || pageBaselineGeneration <= 0
        || processedBaselineGenerationAcrossDurableTakes <= 0
        || pageBaselineGeneration >= processedBaselineGenerationAcrossDurableTakes;
      if (newerOrSameGeneration)
      {
        if (!processedBaselineKnownAcrossDurableTakes
            || pageBaselineGeneration > processedBaselineGenerationAcrossDurableTakes)
        {
          processedBaselineAcrossDurableTakes = qMax<qint64>(0, page.processedBaseline);
          processedBaselineGenerationAcrossDurableTakes = pageBaselineGeneration;
          processedBaselineKnownAcrossDurableTakes = true;
        }
      }
    }
    else if (
      processedBaselineKnownAcrossDurableTakes
      && pageBaselineGeneration > processedBaselineGenerationAcrossDurableTakes)
    {
      // A new generation has appeared without a saved progress snapshot. Don't carry the old
      // checked prefix into its total.
      processedBaselineAcrossDurableTakes = 0;
      processedBaselineGenerationAcrossDurableTakes = pageBaselineGeneration;
      processedBaselineKnownAcrossDurableTakes = false;
    }
    const bool pageBaselineGenerationMatches =
      pageBaselineGeneration == processedBaselineGenerationAcrossDurableTakes
      || (pageBaselineGeneration == 0
          && processedBaselineGenerationAcrossDurableTakes == 0);
    if (processedBaselineKnownAcrossDurableTakes && pageBaselineGenerationMatches)
    {
      // Packets from the same generation use the value latched first. A late Prepared snapshot
      // after a Head commit is not a new resume baseline.
      page.processedBaseline = processedBaselineAcrossDurableTakes;
      page.processedBaselineKnown = true;
    }
    normalizeScanPlanTelemetry(
      planProcessedWithBaseline(
        page.processed, page.processedBaseline, page.processedBaselineKnown),
      page.discoveredCandidates,
      page.plannedTotal,
      page.remainingKnown,
      page.plannedTotalFinal,
      page.candidatePlanCountSessionWide, page.uniqueChecked);
    if (sessionWidePlan)
    {
      page.total = static_cast<int>(qMin<qint64>(
        std::numeric_limits<int>::max(),
        qMax<qint64>(
          page.processed,
          qMin<qint64>(page.total, page.plannedTotal))));
    }
    page.elapsedMs = operationResources.rollingCoordinator
                       ? operationResources.rollingCoordinator->monotonicMilliseconds(
                           request.rollingMonotonicMillisecondsForTesting)
                       : 0;
    if (operationResources.rollingCoordinator)
    {
      const bool etaAllowed =
        (scanControl == nullptr
         || (!scanControl->cancellationRequested()
             && !scanControl->pauseRequested.load(std::memory_order_acquire)))
        && routineScanWaitAllowsEta(page.waitReason)
        && page.cancellationStep == dedup::ScanCancellationStep::None
        && page.phase != dedup::ScanPhase::Cancelling
        && page.phase != dedup::ScanPhase::Finalizing
        && !page.cancelled;
      if (etaAllowed)
      {
        const auto eta = operationResources.rollingCoordinator->progressEta(
          page.elapsedMs,
          page.processed,
          page.plannedTotal,
          page.plannedTotalFinal,
          page.processedBaseline,
          page.processedBaselineKnown);
        page.estimatedRemainingMs = eta.estimatedRemainingMs;
        page.etaStable = eta.stable;
      }
      else
      {
        page.estimatedRemainingMs = -1;
        page.etaStable = false;
      }
    }
    // `page` may be the Prepared result promoted after the Head commit, and its local snapshot says
    // nothing about order. For the live badge use only the aggregate published by Head progress
    // callbacks.
    page.activeDirectoryIssues =
      activeDirectoryIssuesAcrossDurableTakes.load(std::memory_order_acquire);
    latestTotalAcrossDurableTakes = qMax(latestTotalAcrossDurableTakes, page.total);
    page.skippedCloudFiles =
      saturatedAdd(skippedCloudFilesAcrossDurableTakes, page.skippedCloudFiles);
    page.skippedUnreadableFiles =
      saturatedAdd(skippedUnreadableFilesAcrossDurableTakes, page.skippedUnreadableFiles);
    page.skippedDirectories =
      saturatedAdd(skippedDirectoriesAcrossDurableTakes, page.skippedDirectories);
    page.skippedInvalidEntries =
      saturatedAdd(skippedInvalidEntriesAcrossDurableTakes, page.skippedInvalidEntries);
    page.skippedScopes =
      saturatedAdd(skippedScopesAcrossDurableTakes, page.skippedScopes);
    page.validatedCandidates = saturatedAdd64(
      validatedCandidatesAcrossDurableTakes, page.validatedCandidates);
    page.reusedHashes =
      saturatedAdd64(reusedHashesAcrossDurableTakes, page.reusedHashes);
    page.contentHashedFiles = saturatedAdd64(
      contentHashedFilesAcrossDurableTakes, page.contentHashedFiles);
    page.contentHashedBytes = saturatedAdd64(
      contentHashedBytesAcrossDurableTakes, page.contentHashedBytes);
    page.validatedCandidates = qMin<qint64>(page.validatedCandidates, page.processed);
    page.reusedHashes = qMin(page.reusedHashes, page.validatedCandidates);
    page.contentHashedFiles = qMin(page.contentHashedFiles, page.validatedCandidates);
    page.reusedHashes = qMin(
      page.reusedHashes,
      qMax<qint64>(0, page.validatedCandidates - page.contentHashedFiles));
    page.databaseWaitMs =
      saturatedAdd64(databaseWaitMsAcrossDurableTakes, page.databaseWaitMs);
    page.stageRowsCommitted = saturatedAdd64(
      stageRowsCommittedAcrossDurableTakes, page.stageRowsCommitted);
    page.committedResultsGeneration = saturatedAddUnsigned64(
      committedResultsGenerationAcrossDurableTakes,
      page.committedResultsGeneration);
    if (!operationKind.has_value())
    {
      operationKind = page.kind;
    }
    else if (page.kind == dedup::ScanKind::FallbackTraversal)
    {
      operationKind = page.kind;
    }
    changedFilesProcessed = qMax(changedFilesProcessed, page.changedFilesProcessed);
    committedResultsAvailable =
      committedResultsAvailable || page.committedResultsAvailable;
    committedFileResults =
      page.committedFileResults > std::numeric_limits<qint64>::max() - committedFileResults
        ? std::numeric_limits<qint64>::max()
        : committedFileResults + page.committedFileResults;
    page.changedFilesProcessed = changedFilesProcessed;
    page.committedResultsAvailable =
      committedResultsAvailable || page.committedResultsAvailable;
    page.committedFileResults = committedFileResults;
    if (page.candidatePlanInvalidated)
    {
      candidatePlanCountSessionWideAcrossDurableTakes = false;
      discoveredCandidatesAcrossDurableTakes = page.discoveredCandidates;
      plannedTotalAcrossDurableTakes = page.plannedTotal;
      plannedTotalFinalAcrossDurableTakes = false;
      processedBeforeCandidatePlanGenerationAcrossDurableTakes = page.processed;
      processedInCandidatePlanGenerationAcrossDurableTakes = 0;
      operationResources.processedBaseline = 0;
      operationResources.processedBaselineGeneration =
        qMax(0, page.candidatePlanGeneration);
      operationResources.processedBaselineKnown = false;
    }
    else
    {
      candidatePlanCountSessionWideAcrossDurableTakes =
        candidatePlanCountSessionWideAcrossDurableTakes
        || candidatePlanCountSessionWideThisTake->load(std::memory_order_acquire);
    }
    const bool startsNewAggregatePlanGeneration =
      page.candidatePlanGeneration > candidatePlanGenerationAcrossDurableTakes;
    if (startsNewAggregatePlanGeneration)
    {
      const bool hadPreviousPlanGeneration =
        candidatePlanGenerationAcrossDurableTakes > 0;
      // A new membership generation is a new snapshot phase. Don't carry the previous lower bound
      // into its absolute plan fields, because journal reconciliation may have removed candidates.
      // The processed count was already normalized above without adding that prefix twice.
      candidatePlanGenerationAcrossDurableTakes = page.candidatePlanGeneration;
      // A new generation revalidates the existing snapshot, so its local prefix must not be added
      // to the operation total again. The first generation belongs to this operation and seeds the
      // accumulator for later takes.
      processedBeforeCandidatePlanGenerationAcrossDurableTakes =
        hadPreviousPlanGeneration ? page.processed : 0;
      processedInCandidatePlanGenerationAcrossDurableTakes =
        hadPreviousPlanGeneration ? 0 : page.processed;
      discoveredCandidatesAcrossDurableTakes = page.discoveredCandidates;
      plannedTotalAcrossDurableTakes = page.plannedTotal;
      plannedTotalFinalAcrossDurableTakes =
        page.plannedTotalFinal && !page.journalReconciliationMorePending;
    }
    else if (!page.candidatePlanInvalidated)
    {
      if (sessionWidePlan)
      {
        processedInCandidatePlanGenerationAcrossDurableTakes = saturatedAdd(
          processedInCandidatePlanGenerationAcrossDurableTakes,
          localPageProcessed);
      }
      discoveredCandidatesAcrossDurableTakes = qMax(
        discoveredCandidatesAcrossDurableTakes, page.discoveredCandidates);
      plannedTotalAcrossDurableTakes = page.plannedTotalFinal
                                        ? page.plannedTotal
                                        : qMax(plannedTotalAcrossDurableTakes, page.plannedTotal);
      plannedTotalFinalAcrossDurableTakes =
        plannedTotalFinalAcrossDurableTakes
        || (page.plannedTotalFinal && !page.journalReconciliationMorePending);
    }
    latestTotalAcrossDurableTakes = static_cast<int>(qMin<qint64>(
      std::numeric_limits<int>::max(), plannedTotalAcrossDurableTakes));
    page.kind = *operationKind;
    validatedCandidatesAcrossDurableTakes = page.validatedCandidates;
    reusedHashesAcrossDurableTakes = page.reusedHashes;
    contentHashedFilesAcrossDurableTakes = page.contentHashedFiles;
    contentHashedBytesAcrossDurableTakes = page.contentHashedBytes;
    databaseWaitMsAcrossDurableTakes = page.databaseWaitMs;
    stageRowsCommittedAcrossDurableTakes = page.stageRowsCommitted;
    committedResultsGenerationAcrossDurableTakes = page.committedResultsGeneration;
    if (page.terminationReason == dedup::ScanTerminationReason::PreparedSlotTimeout
        && !page.cancelled && page.errorMessage.isEmpty()
        && !(scanControl != nullptr && scanControl->cancellationRequested())
        && !(scanControl == nullptr && request.context.cancellationRequested()))
    {
      // A Prepared timeout is recoverable and never the final result of a Head. Head's counters are
      // already merged above, so drop the timed-out slot now and continue with a normal Head from
      // saved state. Clear the continuation guards, or the timeout's stale token trips the
      // no-progress detector on the next pass.
      returnPreparedRollingSlot();
      havePreviousDurableFrontierContinuation = false;
      previousDurableFrontierContinuationToken.clear();
      repeatedDurableFrontierContinuationCount = 0;
      havePreviousContinuation = false;
      previousContinuationToken.clear();
      repeatedJournalContinuationCount = 0;
      continue;
    }
    if (operationResources.cloudRediscoveryRequested->load(std::memory_order_acquire)
        && !page.cancelled && page.errorMessage.isEmpty()
        && !(scanControl != nullptr && scanControl->cancellationRequested())
        && !(scanControl == nullptr && request.context.cancellationRequested())
        && !operationResources.rollingPreparedFuture.valid()
        && !operationResources.rollingPreparedResources
        && !operationResources.rollingRetiredPrepared
        && !operationResources.completedPreparedResult.has_value())
    {
      const auto producer = operationResources.durableDiscoveryProducer;
      const auto snapshot = producer ? producer->snapshot()
                                     : DurableDiscoveryProducer::ProducerSnapshot{};
      if ((!producer || (!snapshot.hasPendingWork && !snapshot.serviceRunning
                         && !producer->advancing()))
          && operationResources.writeCoordinator
          && operationResources.durableSession.sessionId > 0)
      {
        try
        {
          const bool leasesDrained = operationResources.writeCoordinator->submit(
            [sessionId = operationResources.durableSession.sessionId](QSqlDatabase& database) {
              QSqlQuery leases(database);
              leases.prepare(QStringLiteral(
                "SELECT NOT EXISTS(SELECT 1 FROM scan_discovery_files "
                "WHERE session_id=? AND state=1) AND NOT EXISTS("
                "SELECT 1 FROM scan_discovery_dirs WHERE session_id=? AND state=1)"));
              leases.addBindValue(sessionId);
              leases.addBindValue(sessionId);
              if (!leases.exec() || !leases.next())
                throw std::runtime_error(leases.lastError().text().toStdString());
              return leases.value(0).toBool();
            }).get();
          if (leasesDrained
              && operationResources.cloudRediscoveryRequested->exchange(
                false, std::memory_order_acq_rel))
          {
            // No slot or native producer owns the frontier now. Pending cloud jobs may stay parked:
            // restartScope keeps their retry markers while the next Head rediscovers replacements.
            operationResources.cacheValidationRequeueOperationPrepared = false;
            operationResources.rollingTerminalFinalizationPending = false;
            havePreviousDurableFrontierContinuation = false;
            previousDurableFrontierContinuationToken.clear();
            repeatedDurableFrontierContinuationCount = 0;
            havePreviousContinuation = false;
            previousContinuationToken.clear();
            repeatedJournalContinuationCount = 0;
            completedFilesAcrossDurableTakes = page.processed;
            skippedCloudFilesAcrossDurableTakes = page.skippedCloudFiles;
            skippedUnreadableFilesAcrossDurableTakes = page.skippedUnreadableFiles;
            skippedDirectoriesAcrossDurableTakes = page.skippedDirectories;
            skippedInvalidEntriesAcrossDurableTakes = page.skippedInvalidEntries;
            skippedScopesAcrossDurableTakes = page.skippedScopes;
            continue;
          }
        }
        catch (const std::exception& error)
        {
          page.errorMessage = QString::fromUtf8(error.what());
        }
      }
    }
    if (!page.durableFrontierMorePending && !page.journalReconciliationMorePending)
    {
      // The end of this take doesn't prove that discovery is finished. The plan may already be
      // exact because the saved membership ledger latched it, but a missing next frontier page must
      // not make it exact. runPipelineSlot reports plan closure after its discovery fence succeeds.
      returnPreparedRollingSlot();
      if (page.baselineCoverageComplete && !page.cancelled && page.errorMessage.isEmpty()
          && !operationResources.cacheValidationRequeueDiscoveryScopes.isEmpty()
          && operationResources.writeCoordinator)
      {
        // A full traversal of these roots proves a file is absent without opening it again.
        // Observed or unresolved members and parked cloud attempts keep their findings. Only
        // locators known to be absent are dropped.
        QByteArray cursor = QByteArrayLiteral("");
        while (!(scanControl != nullptr && scanControl->cancellationRequested())
               && !(scanControl == nullptr && request.context.cancellationRequested()))
        {
          struct RequeueCleanupBatch
          {
            QByteArray cursor;
            bool more = false;
            QString error;
          };
          try
          {
            const auto cleaned = operationResources.writeCoordinator->submit(
              [sessionId = operationResources.durableSession.sessionId, cursor,
               scopes = operationResources.cacheValidationRequeueDiscoveryScopes,
               excludedScopes = request.excludedScopes, mediaMode = request.mediaMode](
                QSqlDatabase& database) {
                RequeueCleanupBatch batch;
                if (!database.transaction())
                {
                  batch.error = database.lastError().text();
                  return batch;
                }
                QSqlQuery fileExistsQuery(database);
                fileExistsQuery.prepare(QStringLiteral(
                  "SELECT 1 FROM files "
                  "JOIN file_directories AS dir ON dir.dir_id = files.dir_id "
                  "WHERE dir.dir_key = ? AND files.leaf_name = ? LIMIT 1"));
                QSqlQuery rows(database);
                rows.prepare(QStringLiteral(
                  "SELECT queued.path_key,queued.path "
                  "FROM cache_validation_requeue AS queued "
                  "WHERE queued.state<>1 AND queued.path_key>? "
                  "AND EXISTS(SELECT 1 FROM scan_discovery_sessions "
                  "WHERE id=? AND state=? AND coverage_state=?) "
                  "AND NOT EXISTS(SELECT 1 FROM scan_discovery_cloud_work WHERE session_id=?) "
                  "ORDER BY queued.path_key LIMIT ?"));
                rows.addBindValue(cursor);
                rows.addBindValue(sessionId);
                rows.addBindValue(static_cast<int>(dedup::DiscoverySessionState::Complete));
                rows.addBindValue(static_cast<int>(dedup::DiscoveryCoverageState::Complete));
                rows.addBindValue(sessionId);
                rows.addBindValue(dedup::kDiscoveryFileCommitBatchSize);
                if (!rows.exec())
                  batch.error = rows.lastError().text();
                QVector<QByteArray> absent;
                int scanned = 0;
                while (batch.error.isEmpty() && rows.next())
                {
                  ++scanned;
                  batch.cursor = rows.value(0).toByteArray();
                  const QString path = rows.value(1).toString();
                  const auto key = dedup::binaryPathKeyForDatabase(QStringView(path));
                  if (!key || *key != batch.cursor || !classifyMediaPath(path, mediaMode, nullptr))
                    continue;
                  int coverageGeneration = 0;
                  for (auto scope = scopes.cbegin(); scope != scopes.cend(); ++scope)
                    if (dedup::pathContains(scope.key(), path))
                      coverageGeneration = qMax(coverageGeneration, scope.value());
                  const bool excluded = std::ranges::any_of(excludedScopes, [&](const QString& scope) {
                    return dedup::pathContains(scope, path);
                  });
                  if (coverageGeneration > 0 && !excluded)
                  {
                    if (const auto split = dedup::splitBinaryPathKey(QByteArrayView(*key)))
                    {
                      fileExistsQuery.bindValue(0, split->dirKey);
                      fileExistsQuery.bindValue(1, split->leafName);
                      if (!fileExistsQuery.exec())
                      {
                        batch.error = fileExistsQuery.lastError().text();
                        break;
                      }
                      const bool existsInFiles = fileExistsQuery.next();
                      fileExistsQuery.finish();
                      if (existsInFiles)
                        continue;
                    }
                    const auto memberGen =
                      dedup::DurableScanState::lookupCandidateMembershipPlanGeneration(
                        database, sessionId, batch.cursor, &batch.error);
                    if (!memberGen.has_value())
                    {
                      if (batch.error.isEmpty())
                        batch.error = QStringLiteral("Membership lookup failed.");
                      break;
                    }
                    if (*memberGen < coverageGeneration)
                      absent.push_back(batch.cursor);
                  }
                }
                if (rows.lastError().isValid())
                  batch.error = rows.lastError().text();
                rows.finish();
                if (batch.error.isEmpty() && !absent.isEmpty()
                    && !dedup::DurableScanState::clearCacheValidationArtifacts(
                      database, absent, &batch.error, false)
                    && batch.error.isEmpty())
                  batch.error = QStringLiteral("Absent cache-validation findings could not be retired.");
                if (!batch.error.isEmpty())
                {
                  database.rollback();
                  return batch;
                }
                if (!database.commit())
                {
                  batch.error = database.lastError().text();
                  database.rollback();
                }
                batch.more = scanned == dedup::kDiscoveryFileCommitBatchSize;
                return batch;
              }).get();
            if (!cleaned.error.isEmpty())
            {
              page.errorMessage = cleaned.error;
              break;
            }
            if (!cleaned.more)
              break;
            cursor = cleaned.cursor;
          }
          catch (const std::exception& error)
          {
            page.errorMessage = QString::fromUtf8(error.what());
            break;
          }
        }
        if ((scanControl != nullptr && scanControl->cancellationRequested())
            || (scanControl == nullptr && request.context.cancellationRequested()))
          page.cancelled = true;
      }
      finalizeTerminationReason(page);
      overlayDurableBreakdownForReturn(page);
      return page;
    }
    if (
      page.cancelled || !page.errorMessage.isEmpty()
      || (scanControl != nullptr && scanControl->cancellationRequested())
      || (scanControl == nullptr && request.context.cancellationRequested()))
    {
      // A failed cleanup is an error even when Cancel started it. Don't turn it back into an
      // ordinary cancellation once the slot wrapper has seen a recovery failure outside its scope
      // guards.
      if (page.terminationReason != dedup::ScanTerminationReason::Error)
      {
        page.cancelled =
          page.cancelled
          || (scanControl != nullptr && scanControl->cancellationRequested())
          || (scanControl == nullptr && request.context.cancellationRequested());
      }
      returnPreparedRollingSlot();
      finalizeTerminationReason(page);
      overlayDurableBreakdownForReturn(page);
      return page;
    }
    if (
      page.terminationReason == dedup::ScanTerminationReason::PartialCoverage
      || page.terminationReason == dedup::ScanTerminationReason::PartialCoverageBlocked)
    {
      // Resource admission leaves a frontier that can be resumed later. Don't start another take in
      // the same operation: it would hit the same low-space or pinned-reader limit, overwrite the
      // useful stop reason and could turn an uncommitted directory prefix into a generic
      // no-progress error.
      returnPreparedRollingSlot();
      finalizeTerminationReason(page);
      overlayDurableBreakdownForReturn(page);
      return page;
    }
    if (page.durableFrontierMorePending)
    {
      if (operationResources.rollingPreparedFuture.valid()
          && page.durableFrontierContinuationToken.startsWith(
            QByteArrayLiteral("rolling-paused-prepared:")))
      {
        // A pause is not an attempt at the frontier. The user may pause again before this future
        // finishes, so an unchanged handoff token doesn't mean discovery has stalled. Don't repair
        // the frontier or drop the successor because of it.
        continue;
      }
      const std::shared_ptr<DurableDiscoveryProducer> discoveryProducer =
        operationResources.durableDiscoveryProducer;
      const DurableDiscoveryProducer::ProducerSnapshot discoverySnapshot =
        discoveryProducer ? discoveryProducer->snapshot()
                           : DurableDiscoveryProducer::ProducerSnapshot{};
      const bool discoveryWorkPending =
        discoveryProducer != nullptr && discoverySnapshot.hasPendingWork;
      const bool directoryCompletionInFlight =
        discoveryProducer != nullptr
        && (discoverySnapshot.pendingDirectoryCompletion
            || discoverySnapshot.pendingDirectoryLease);
      const bool nativeDiscoveryInFlight =
        discoveryProducer != nullptr
        && (discoverySnapshot.nativeAdvancePending
            || discoverySnapshot.nativeAdmissionPending
            || discoverySnapshot.currentDirectoryActive
            || discoveryProducer->advancing());
      const quint64 discoveryProgressRevision =
        discoverySnapshot.producerRevision;
      if (
        havePreviousDurableFrontierContinuation
        && (page.durableFrontierContinuationToken.isEmpty()
            || page.durableFrontierContinuationToken
                 == previousDurableFrontierContinuationToken))
      {
        if (operationResources.rollingRetiredPrepared)
        {
          // Head has used up the available frontier while the timed-out Prepared slot still owns
          // leased candidates. Only now does waiting not hold up useful Head work, so finish that
          // return and retry the frontier. Otherwise the temporary lease would be reported as a
          // no-progress failure.
          returnPreparedRollingSlot();
          havePreviousDurableFrontierContinuation = false;
          previousDurableFrontierContinuationToken.clear();
          continue;
        }
        const bool discoveryAdvanced =
          discoveryProgressRevision != previousDurableDiscoveryProgressRevision;
        if (repeatedDurableFrontierContinuationCount == 0
            || repeatedDurableFrontierContinuationCount % 64 == 0)
        {
          qCInfo(dedup::diagnostics::scan).noquote()
            << QStringLiteral(
                 "discovery_pending_boundary repeated=%1 revision=%2 work=%3 native=%4 "
                 "lease=%5 completion=%6 active=%7 advance=%8 admission=%9 "
                 "buffered=%10 completed=%11 prefetched=%12")
                 .arg(repeatedDurableFrontierContinuationCount)
                 .arg(discoveryProgressRevision).arg(discoveryWorkPending)
                 .arg(nativeDiscoveryInFlight)
                 .arg(discoverySnapshot.pendingDirectoryLease)
                 .arg(discoverySnapshot.pendingDirectoryCompletion)
                 .arg(discoverySnapshot.currentDirectoryActive)
                 .arg(discoverySnapshot.nativeAdvancePending)
                 .arg(discoverySnapshot.nativeAdmissionPending)
                 .arg(discoverySnapshot.bufferedEntries)
                 .arg(discoverySnapshot.directoryEnumerationCompleted)
                 .arg(discoverySnapshot.prefetchedDirectory);
        }
        if (
          discoveryWorkPending
          && (discoveryAdvanced || repeatedDurableFrontierContinuationCount == 0
              || directoryCompletionInFlight || nativeDiscoveryInFlight))
        {
          // An empty Prepared result can take up one continuation while the foreground producer
          // still has a suspended native walker. Give the producer one turn, then require its
          // revision to move each time the same cursor comes back. Huge directories work, even
          // without media, and a stuck producer can't loop forever.
          repeatedDurableFrontierContinuationCount =
            discoveryAdvanced ? 0 : repeatedDurableFrontierContinuationCount + 1;
          previousDurableDiscoveryProgressRevision = discoveryProgressRevision;
          completedFilesAcrossDurableTakes = page.processed;
          skippedCloudFilesAcrossDurableTakes = page.skippedCloudFiles;
          skippedUnreadableFilesAcrossDurableTakes = page.skippedUnreadableFiles;
          skippedDirectoriesAcrossDurableTakes = page.skippedDirectories;
          skippedInvalidEntriesAcrossDurableTakes = page.skippedInvalidEntries;
          skippedScopesAcrossDurableTakes = page.skippedScopes;
          if ((directoryCompletionInFlight || nativeDiscoveryInFlight) && !discoveryAdvanced)
          {
            // A native producer or deferred completion is still working. Sleep briefly so we don't
            // create empty slots in a busy loop. Cancellation is checked on every iteration.
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
          }
          continue;
        }
        // A crash or interrupted writer can leave the last state-2, pending-zero directory without
        // its completion-queue edge. That row then returns the same empty continuation token
        // forever with no files to validate. Run the repair/drain transaction once before declaring
        // the frontier stuck. Ordinary commits don't pay for this.
        bool repairedFrontierBoundary = false;
        if (
          operationResources.writeCoordinator
          && operationResources.durableSession.sessionId > 0)
        {
          try
          {
            const auto pendingCloud = operationResources.writeCoordinator->submit(
              [sessionId = operationResources.durableSession.sessionId](QSqlDatabase& database) {
                QString error;
                const auto summary = dedup::DurableScanState::cloudPendingSummary(
                  database, sessionId, &error);
                return std::pair{summary, error};
              }).get();
            if (!pendingCloud.second.isEmpty() || !pendingCloud.first.has_value())
              throw std::runtime_error(pendingCloud.second.toStdString());
            if (pendingCloud.first->files > 0 || pendingCloud.first->directories > 0)
            {
              const auto pending = *pendingCloud.first;
              // Wait here only after all other ready discovery and validation has drained. A parked
              // cloud item is neither finished nor a stalled volume, so keep retrying it through
              // the same leases with no limit.
              const qint64 retryAt = qMax(QDateTime::currentMSecsSinceEpoch() + 100,
                                         pending.nextRetryMs);
              QElapsedTimer status;
              status.start();
              bool first = true;
              while (QDateTime::currentMSecsSinceEpoch() < retryAt)
              {
                if (!waitForOperationResume()
                    || (scanControl != nullptr && scanControl->cancellationRequested())
                    || (scanControl == nullptr && request.context.cancellationRequested()))
                  break;
                if (first || status.elapsed() >= 1000)
                {
                  if (progressCallback)
                  {
                    ScanProgress progress;
                    progress.processed = page.processed;
                    progress.total = page.total;
                    progress.plannedTotal = page.plannedTotal;
                    progress.plannedTotalFinal = page.plannedTotalFinal;
                    progress.candidatePlanGeneration = page.candidatePlanGeneration;
                    progress.candidatePlanCountSessionWide = page.candidatePlanCountSessionWide;
                    progress.processedBaseline = page.processedBaseline;
                    progress.processedBaselineKnown = page.processedBaselineKnown;
                    progress.phase = page.phase;
                    progress.kind = page.kind;
                    progress.baselineCoverageComplete = false;
                    progress.directoriesPending = page.directoriesPending;
                    progress.validatedCandidates = page.validatedCandidates;
                    progress.reusedHashes = page.reusedHashes;
                    progress.contentHashedFiles = page.contentHashedFiles;
                    progress.contentHashedBytes = page.contentHashedBytes;
                    progress.stage = QStringLiteral(
                      "Pending cloud media: %1 file(s), %2 folder(s). Next retry at %3.")
                        .arg(pending.files).arg(pending.directories)
                        .arg(QDateTime::fromMSecsSinceEpoch(retryAt).toString(QStringLiteral("HH:mm:ss")));
                    progress.waitDetail = progress.stage;
                    progressCallback(progress);
                  }
                  first = false;
                  status.restart();
                }
                std::this_thread::sleep_for(std::chrono::milliseconds{100});
              }
              havePreviousDurableFrontierContinuation = false;
              previousDurableFrontierContinuationToken.clear();
              repeatedDurableFrontierContinuationCount = 0;
              completedFilesAcrossDurableTakes = page.processed;
              continue;
            }
            const auto repaired = operationResources.writeCoordinator
                                    ->submit(
                                      [sessionId = operationResources.durableSession.sessionId,
                                       pruner = operationResources.successfulFilePruner](
                                        QSqlDatabase& writeDatabase) {
                                        QString error;
                                        auto outcome =
                                          dedup::DurableScanState::repairDirectoryCompletionState(
                                            writeDatabase,
                                            sessionId,
                                            dedup::kDirectoryCompletionBatchSize,
                                            &error);
                                        if (outcome && pruner)
                                          pruner->completed(sessionId, outcome->completedDirectoryIds);
                                        return std::pair{std::move(outcome), error};
                                      })
                                    .get();
            if (!repaired.second.isEmpty())
            {
              page.errorMessage = repaired.second;
              returnPreparedRollingSlot();
              finalizeTerminationReason(page);
              overlayDurableBreakdownForReturn(page);
              return page;
            }
            if (repaired.first.has_value())
            {
              repairedFrontierBoundary = repaired.first->directoriesRepaired > 0
                || repaired.first->queueRowsProcessed > 0
                || repaired.first->directoriesCompleted > 0
                || repaired.first->directoriesRequeuedForTraversalRetry > 0
                || repaired.first->moreRemaining;
              if (repairedFrontierBoundary)
              {
                qCInfo(dedup::diagnostics::scan).noquote()
                  << QStringLiteral(
                       "durable_frontier_repaired repaired=%1 queue=%2 completed=%3 "
                       "traversal_retries=%4 more=%5")
                       .arg(repaired.first->directoriesRepaired)
                       .arg(repaired.first->queueRowsProcessed)
                       .arg(repaired.first->directoriesCompleted)
                       .arg(repaired.first->directoriesRequeuedForTraversalRetry)
                       .arg(repaired.first->moreRemaining ? 1 : 0);
              }
            }
          }
          catch (const std::exception& error)
          {
            page.errorMessage = QString::fromUtf8(error.what());
            returnPreparedRollingSlot();
            finalizeTerminationReason(page);
            overlayDurableBreakdownForReturn(page);
            return page;
          }
        }
        if (repairedFrontierBoundary)
        {
          havePreviousDurableFrontierContinuation = false;
          previousDurableFrontierContinuationToken.clear();
          repeatedDurableFrontierContinuationCount = 0;
          continue;
        }
        // FrontierDrained is only an in-memory observation, and the frontier may have grown since.
        // Trust the saved rows: if a directory can be leased now, run one more take, whose pump
        // submits a fresh lease. The number of retries is limited and resets when the token moves.
        if (!discoveryWorkPending
            && operationResources.writeCoordinator
            && operationResources.durableSession.sessionId > 0
            && leasableFrontierRearmCount < kMaximumLeasableFrontierRearms)
        {
          std::optional<bool> leasable;
          QString leasableError;
          try
          {
            auto probe = operationResources.writeCoordinator
              ->submit([sessionId = operationResources.durableSession.sessionId](
                         QSqlDatabase& database) {
                QString error;
                auto value = dedup::DurableScanState::hasLeasableDirectory(
                  database, sessionId, &error);
                return std::pair{value, error};
              })
              .get();
            leasable = probe.first;
            leasableError = probe.second;
          }
          catch (const std::exception& error)
          {
            leasableError = QString::fromUtf8(error.what());
          }
          if (!leasableError.isEmpty() || !leasable.has_value())
          {
            page.errorMessage = leasableError.isEmpty()
              ? QStringLiteral("The durable directory frontier could not be verified.")
              : leasableError;
            returnPreparedRollingSlot();
            finalizeTerminationReason(page);
            overlayDurableBreakdownForReturn(page);
            return page;
          }
          if (*leasable)
          {
            ++leasableFrontierRearmCount;
            qCWarning(dedup::diagnostics::scan).noquote()
              << QStringLiteral("durable_frontier_rearmed session=%1 attempt=%2 token=%3")
                   .arg(operationResources.durableSession.sessionId)
                   .arg(leasableFrontierRearmCount)
                   .arg(QString::fromLatin1(page.durableFrontierContinuationToken));
            // Keep the previous token: a retry that still returns it re-enters
            // this branch and spends another attempt, while a moved token takes
            // the progress path below and resets the budget.
            repeatedDurableFrontierContinuationCount = 0;
            continue;
          }
        }
        page.durableFrontierMorePending = false;
        page.errorMessage =
          QStringLiteral("Durable scan frontier made no committed progress.");
        returnPreparedRollingSlot();
        finalizeTerminationReason(page);
        overlayDurableBreakdownForReturn(page);
        return page;
      }
      previousDurableFrontierContinuationToken =
        page.durableFrontierContinuationToken;
      havePreviousDurableFrontierContinuation = true;
      repeatedDurableFrontierContinuationCount = 0;
      leasableFrontierRearmCount = 0;
      previousDurableDiscoveryProgressRevision = discoveryProgressRevision;
      completedFilesAcrossDurableTakes = page.processed;
      skippedCloudFilesAcrossDurableTakes = page.skippedCloudFiles;
      skippedUnreadableFilesAcrossDurableTakes = page.skippedUnreadableFiles;
      skippedDirectoriesAcrossDurableTakes = page.skippedDirectories;
      skippedInvalidEntriesAcrossDurableTakes = page.skippedInvalidEntries;
      skippedScopesAcrossDurableTakes = page.skippedScopes;
      if (operationResources.successfulFilePruner)
      {
        operationResources.successfulFilePruner->nudge();
      }
      const bool stoppingActiveReclaim =
        (scanControl != nullptr
         && (scanControl->cancellationRequested()
             || scanControl->pauseRequested.load(std::memory_order_acquire)))
        || (request.context.cancellationToken
            && request.context.cancellationToken->load(std::memory_order_acquire));
      if (
        !stoppingActiveReclaim && operationResources.writeCoordinator
        && operationResources.writeCoordinator->ready()
        && operationResources.durableSession.sessionId > 0
        && (!activeScanReclaimTimer.isValid() || activeScanReclaimTimer.elapsed() >= 2'000)
        && !activeScanReclaim->inFlight.exchange(true, std::memory_order_acq_rel))
      {
        activeScanReclaimTimer.restart();
        const qint64 sessionId = operationResources.durableSession.sessionId;
        const QString databasePath = request.databasePath;
        const auto cancelToken = request.context.cancellationToken;
        const std::stop_token writerStop = operationResources.writeCoordinator->stopToken();
        const bool submitted = operationResources.writeCoordinator->continuationPort().submit(
          [activeScanReclaim, sessionId, databasePath, scanControl, cancelToken, writerStop](
            QSqlDatabase& writeDatabase) {
            [[maybe_unused]] const auto release = qScopeGuard([&activeScanReclaim]() {
              activeScanReclaim->inFlight.store(false, std::memory_order_release);
            });
            const auto aborted = [&]() {
              return writerStop.stop_requested()
                     || (scanControl != nullptr
                         && (scanControl->cancellationRequested()
                             || scanControl->pauseRequested.load(std::memory_order_acquire)))
                     || (cancelToken && cancelToken->load(std::memory_order_acquire));
            };
            if (aborted())
            {
              return;
            }
            try
            {
              const auto wal = dedup::DurableScanState::inspectWalFileSize(databasePath);
              if (!wal.known || wal.bytes >= dedup::kWalCheckpointWarningBytes)
              {
                return;
              }
              if (!activeScanReclaim->gcExhausted.load(std::memory_order_acquire))
              {
                std::lock_guard gcLock(activeScanReclaim->continuationMutex);
                QString gcError;
                const auto gc = dedup::DurableScanState::retireSupersededSessions(
                  writeDatabase,
                  sessionId,
                  dedup::kMaximumSupersededSessionGcRows,
                  &gcError,
                  0,
                  &activeScanReclaim->gcContinuation,
                  dedup::kSupersededSessionGcWalBudgetBytes);
                if (!gc.has_value())
                {
                  if (writeDatabase.isOpen())
                  {
                    static_cast<void>(writeDatabase.rollback());
                  }
                  activeScanReclaim->gcExhausted.store(true, std::memory_order_release);
                }
                else if (
                  (!gc->moreRemaining && !gc->auditMoreRemaining)
                  || gc->blockedByLease || gc->blockedByUnresolvedIssues
                  || gc->blockedByDependencies)
                {
                  activeScanReclaim->gcExhausted.store(true, std::memory_order_release);
                }
              }
              if (aborted())
              {
                return;
              }
              QSqlQuery freelist(writeDatabase);
              if (freelist.exec(QStringLiteral("PRAGMA freelist_count")) && freelist.next())
              {
                const qint64 freelistPages = freelist.value(0).toLongLong();
                freelist.finish();
                if (freelistPages >= 4'096)
                {
                  const auto walNow = dedup::DurableScanState::inspectWalFileSize(databasePath);
                  if (walNow.known && walNow.bytes < 32LL * 1024LL * 1024LL)
                  {
                    DatabaseManager::IncrementalVacuumOptions vacuumOptions;
                    vacuumOptions.maximumElapsedMs = 25;
                    vacuumOptions.cancellationToken = cancelToken.get();
                    vacuumOptions.maximumPagesCap = 1024;
                    vacuumOptions.maximumBytes = 4LL * 1024LL * 1024LL;
                    static_cast<void>(DatabaseManager::incrementalVacuumAtSafeBoundary(
                      writeDatabase, 1024, vacuumOptions));
                  }
                }
              }
            }
            catch (...)
            {
              if (writeDatabase.isOpen())
              {
                static_cast<void>(writeDatabase.rollback());
              }
            }
          });
        if (!submitted)
        {
          activeScanReclaim->inFlight.store(false, std::memory_order_release);
        }
      }
      continue;
    }
    const bool repeatedJournalContinuation =
      havePreviousContinuation
      && (page.journalContinuationToken.isEmpty()
          || page.journalContinuationToken == previousContinuationToken);
    if (repeatedJournalContinuation && ++repeatedJournalContinuationCount > 1)
    {
      page.journalReconciliationMorePending = false;
      page.errorMessage =
        QStringLiteral("Journal reconciliation made no durable cursor progress.");
      returnPreparedRollingSlot();
      finalizeTerminationReason(page);
      overlayDurableBreakdownForReturn(page);
      return page;
    }
    previousContinuationToken = page.journalContinuationToken;
    havePreviousContinuation = true;
    if (!repeatedJournalContinuation)
    {
      repeatedJournalContinuationCount = 0;
    }
    completedFilesAcrossDurableTakes = page.processed;
    skippedCloudFilesAcrossDurableTakes = page.skippedCloudFiles;
    skippedUnreadableFilesAcrossDurableTakes = page.skippedUnreadableFiles;
    skippedDirectoriesAcrossDurableTakes = page.skippedDirectories;
    skippedInvalidEntriesAcrossDurableTakes = page.skippedInvalidEntries;
    skippedScopesAcrossDurableTakes = page.skippedScopes;
  }
}

ScanResult ScanWorker::runSinglePass(
  const ScanRequest& request,
  const std::function<void(const ScanProgress&)>& progressCallback,
  const std::shared_ptr<ScanControl>& scanControl,
  OperationResources* const operationResources)
{
  return runPipelineSlot(
    request, progressCallback, scanControl, operationResources, ScanPassRole::Foreground);
}

ScanResult ScanWorker::runPipelineSlot(
  const ScanRequest& request,
  const std::function<void(const ScanProgress&)>& progressCallback,
  const std::shared_ptr<ScanControl>& scanControl,
  OperationResources* const operationResources,
  const ScanPassRole role)
{
  // Slot guards run after the return value has been moved, so cleanup failures are kept outside it.
  // Inspect this only after all workers and stage writers have drained, for both Head and Prepared
  // callers.
  QString journalCleanupError;
  ScanResult result = runPipelineSlotOwned(
    request, progressCallback, scanControl, operationResources, role, journalCleanupError);
  if (!journalCleanupError.isEmpty())
  {
    result.cancelled = false;
    result.terminationReason = dedup::ScanTerminationReason::Error;
    result.waitDetail = journalCleanupError;
    if (result.errorMessage.isEmpty())
    {
      result.errorMessage = journalCleanupError;
    }
    else if (result.errorMessage != journalCleanupError)
    {
      result.errorMessage += QStringLiteral("\n") + journalCleanupError;
    }
  }
  return result;
}

ScanResult ScanWorker::runPipelineSlotOwned(
  const ScanRequest& request,
  const std::function<void(const ScanProgress&)>& progressCallback,
  const std::shared_ptr<ScanControl>& scanControl,
  OperationResources* const operationResources,
  const ScanPassRole role,
  QString& journalCleanupError)
{
  PipelineSlotRunner runner(
    request, progressCallback, scanControl, operationResources, role, journalCleanupError);
  return runner.run();
}
