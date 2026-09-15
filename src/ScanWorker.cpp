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

// On Windows the short polling waits (2 ms) that hand work between the scan
// pipeline threads otherwise round up to the default ~15.6 ms system tick,
// which serializes the discovery pipeline on idle gaps. Hold a 1 ms timer
// resolution only while a scan runs; the OS reference-counts the requests.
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

  // Evaluate the immutable reservation of the slot that just completed.  The
  // adaptive target is for the *next* reservation and may already have been
  // changed by the Head while an older Prepared slot was finishing.
  const qint64 evaluatedReservedSlotCandidates =
    telemetry.reservedSlotCandidates > 0
      ? telemetry.reservedSlotCandidates
      : telemetry.committedSlotCandidates;
  const bool actual4096Slot = evaluatedReservedSlotCandidates == 4'096;
  const bool actual8192Slot = evaluatedReservedSlotCandidates >= 8'192;

  // Keep state and target compatible with older callers that only persisted
  // the numeric target.  New callers use adaptiveState as the authority, but
  // an observed 2,048 target is always treated as a hard-pressure recovery
  // state and an observed 8,192 target as a trial.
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

  // A 2,048 slot is a temporary admission fallback, not a performance mode.
  // The very next boundary that passes the hard resource gate returns to the
  // normal 4,096 floor; requiring three successful 2,048 commits was the
  // source of the sticky small-batch behavior seen in production.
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

  // This cooldown applies only after rejecting an 8,192 performance trial.
  // It deliberately never lowers the normal floor and is bypassed by a hard
  // admission failure above.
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

  // 8,192 is evaluated against the median rate of the preceding stable 4,096
  // slots.  A slow 4,096 commit is recorded as telemetry only; it must never
  // trigger the emergency 2,048 path.
  if (decision.state.nextSlotCandidates == 8'192
      || decision.state.adaptiveState == RollingAdaptiveState::Trial8192
      || decision.state.adaptiveState == RollingAdaptiveState::Preferred8192)
  {
    // A 4,096 Prepared slot can finish after Head arms the trial.  It is a
    // valid baseline completion, but it is not evidence for or against the
    // 8,192 trial.  Keep the trial armed until an actually 8,192-reserved
    // slot reaches this evaluator.
    if (!actual8192Slot)
    {
      decision.reason = RollingAdaptiveDecisionReason::TrialAwaitingActualSlot;
      decision.healthy = healthy;
      return decision;
    }

    // A partially filled 8,192 slot occurs at the end of a frontier or after
    // a pause.  It cannot provide a fair end-to-end comparison, so leave the
    // trial armed and do not start rejection cooldown.
    if (telemetry.committedSlotCandidates < 8'192)
    {
      decision.reason = RollingAdaptiveDecisionReason::TrialInconclusive;
      decision.healthy = healthy;
      return decision;
    }

    const bool measurableTrial = committedRowsPerSecond > 0.0
                                 && decision.state.trialBaselineRowsPerSecond > 0.0;
    // The trial decision is intentionally end-to-end: metadata latency and
    // validation-rate probes are useful diagnostics, but they must not veto a
    // larger slot that commits at least five percent more rows per second.
    // Resource admission has already failed closed above.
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
      // The numeric target is unchanged, but the state transition is useful
      // to telemetry consumers and must be visible as a policy change.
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
    // Commit time and commit-overhead percentage are deliberately excluded
    // here.  The live 4,096-slot sequence that exposed the sticky fallback
    // spent roughly 4-5 seconds in each atomic save while validation, writer,
    // metadata, and cache-reuse health remained stable.  Those slots are a
    // valid throughput baseline even though they are not "healthy" according
    // to the stricter latency diagnostic above.
    // Use the measured rows/second samples themselves to represent metadata
    // and validation cost. Requiring every p95 sample to remain within ten
    // percent of the first slot made a healthy cache-heavy replay too noisy to
    // ever receive an 8,192 trial.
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

      // A partial 4K commit is still useful once enough adjacent work has
      // accumulated to represent one complete baseline sample.  Keep the
      // sample rate end-to-end across those boundaries.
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
  // Production calibration must be based on rows that actually crossed the
  // atomic publication boundary.  The logical-full seam is deliberately
  // explicit and exists only for production-sized tests that cap the physical
  // fixture lease while still modelling a full slot.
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
      // Invalid scheduler accounting must fail closed. Treating it as zero
      // would manufacture spare admission capacity for the replay feeder.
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

  // Allocate one validation slot at a time to the device with the shallowest
  // admitted depth.  A simple equal share based only on the aggregate
  // in-flight count is not sufficient: a slow device can already own half of
  // the global window while a healthy device is empty, and would otherwise
  // keep receiving the same share on every refill.  The bounded window makes
  // this water-fill pass at most 64 allocation iterations; each scans the
  // configured eligible devices so a device beyond the first 64 cannot be
  // stranded by an arbitrary vector-order cap.  The rotated scan is the
  // deterministic tie-breaker.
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
  // Saturate before multiplication so even invalidly large policy inputs
  // cannot overflow and manufacture a larger refill/admission window.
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

  // A candidate validation owns one descriptor and its eventual hash/native
  // read headroom owns another.  Keep the existing safety clamp for tiny
  // scheduler budgets before multiplying by the number of rolling slots.
  const std::size_t perSlotTaskHeadroom = std::min(
    schedulerDescriptorLimit > 2 ? schedulerDescriptorLimit - 2 : std::size_t{0},
    saturatingMultiply(
      maxInFlightTasks,
      kReplayCandidateDescriptorCount + kReplayHashHeadroomDescriptorCount));
  if (!rollingPipeline)
  {
    // Preserve the established single-slot budget exactly.  In particular,
    // small test schedulers and automatic cleanup do not inherit the rolling
    // two-slot reservation policy.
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
  // Leave one complete candidate admission available after both scratch
  // leases and both slots' task headroom have been accounted for.  This is
  // what lets a saturated Head still wake Prepared readiness without waiting
  // for Head to release work.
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
  // The scratch lease accounts for each replay row's schedule storage, but
  // materializing that row also acquires its validation and hash-headroom
  // descriptors before the page can be submitted. Reserve all three here.
  // Otherwise a full page consumes the headroom intended to keep the prior
  // page's validators running, forcing a short flush after the queues drain.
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
  // Keep the advertised validation rate on the same 60-second horizon as the
  // operation ETA.  A short window makes a commit or native-open pause look
  // like a sudden throughput collapse and lets a newly promoted rolling slot
  // discard the useful history from the preceding slot.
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
  // Only one foreground operation may own recovery/publication for a cache
  // in this process. Prepared work uses runPipelineSlot directly and shares
  // that owner's lifetime; it never takes a second admission. Include both
  // canonical location and existing physical identity so junction/hardlink
  // spellings cannot make a live marker look abandoned to another run.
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
  // Once a foreground take has exposed the durable candidate membership
  // ledger, all subsequent bounded takes in this operation must merge its
  // absolute count by maximum.  A later take can begin with an empty local
  // spool (and therefore omit the per-packet marker) even though its count is
  // still a snapshot of the same session-wide plan.
  bool candidatePlanCountSessionWideAcrossDurableTakes = false;
  int candidatePlanGenerationAcrossDurableTakes = 0;
  int processedBeforeCandidatePlanGenerationAcrossDurableTakes = 0;
  int processedInCandidatePlanGenerationAcrossDurableTakes = 0;
  // `processed` remains an operation-local delta for rate/ETA compatibility.
  // This separate field is the durable checked prefix present when the
  // current plan generation was first observed, so a resumed operation can
  // render an exact checked count without counting that prefix twice.
  qint64 processedBaselineAcrossDurableTakes = 0;
  int processedBaselineGenerationAcrossDurableTakes = 0;
  bool processedBaselineKnownAcrossDurableTakes = false;
  int skippedCloudFilesAcrossDurableTakes = 0;
  int skippedUnreadableFilesAcrossDurableTakes = 0;
  int skippedDirectoriesAcrossDurableTakes = 0;
  int skippedInvalidEntriesAcrossDurableTakes = 0;
  int skippedScopesAcrossDurableTakes = 0;
  // Progress packets are deliberately latest-only at the controller
  // boundary, but the terminal ScanResult is produced from the local take.
  // Keep a small operation-level plan snapshot so a cancellation/failure
  // cannot replace a larger discovery high-water mark that was already
  // reported by an adjusted progress callback.  This state is generation
  // aware: an explicit plan invalidation resets it instead of resurrecting a
  // retired membership count.
  struct TerminalPlanTelemetry final
  {
    std::mutex mutex;
    qint64 discoveredCandidates = 0;
    qint64 plannedTotal = 0;
    int candidatePlanGeneration = 0;
    bool candidatePlanCountSessionWide = false;
    // Once an exact membership fence has been accepted for a generation, its
    // denominator is authoritative for the remainder of this operation.
    // Prepared/open packets can arrive after that fence; they may advance the
    // discovered high-water, but must not inflate or reopen the exact plan.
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
        // Keep the last known generation when the invalidation packet itself
        // does not carry one.  Prepared callbacks can be in flight from that
        // generation; forgetting the barrier would let one of those late
        // packets restore the retired high-water mark.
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
        // Until a strictly newer generation is observed, only local/non-plan
        // progress can be folded.  Session-wide packets from the retired
        // generation are stale even if they arrive after the invalidation
        // marker (for example from a timed-out Prepared slot).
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
        // A late Prepared packet from a superseded generation cannot restore
        // the old discovery lower bound after an invalidation boundary.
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
        // The returned page is the authoritative invalidation boundary.  Its
        // lower bound must not be replaced with the superseded high-water.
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
        // Do not let a terminal local page carrying an older Prepared
        // snapshot revive a plan retired earlier in this operation.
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
        // A terminal page can be the first observable packet from a
        // replacement generation (for example when the Prepared successor
        // finishes after its progress callback was retired).  It is a new
        // snapshot, not another bounded take in the old one.  Replace every
        // operation-level field instead of carrying the old discovered
        // high-water, exact latch, or session-wide marker into the new plan.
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
        // A final fence observed through an adjusted progress callback is
        // authoritative even when the terminal local page carries a stale
        // lower final value.  Preserve the first exact denominator for this
        // generation rather than allowing a later Prepared/open snapshot to
        // rewrite it.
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
  // Head and Prepared rolling callbacks can arrive concurrently.  Keep the
  // last aggregate in an atomic snapshot; publication eligibility is carried
  // separately on ScanProgress so a Prepared snapshot cannot overwrite it.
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
  // Bounded re-arms of a repeated empty durable boundary whose frontier still
  // contains a leasable directory. Reset whenever the token advances.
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
                  // This is the same exact-return boundary as the Prepared
                  // pass. Tests use it to prove the outer retry, while
                  // production leaves the hook empty.
                  beforeReturnCurrentTakeFileLeasesForTesting(true);
                }
                const std::optional<PreparedLeaseRecoverySnapshot> proof = pendingSnapshot;
                return cleanupPreparedLeaseAndRun(writeDatabase, pendingSnapshot.runId, proof);
              })
            .get();
        if (error.isEmpty())
        {
          // The exact update is durable.  Only now may the recovery latch be
          // cleared; a failed or thrown writer task remains retryable.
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
        // Cancellation without an origin is a broken termination contract.
        // Fail closed instead of presenting it as a user Cancel, which would
        // incorrectly promise that partial persistence completed normally.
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
  // The per-take pipeline overlays the durable breakdown when it publishes a
  // progress packet, but a direct caller is allowed to omit a progress
  // callback altogether.  In that case the writer can commit a membership
  // receipt after the local ScanResult was constructed, leaving the terminal
  // result with an omitted/older uniqueChecked snapshot.  Apply the shared,
  // commit-only snapshot at the outer operation boundary, after all Prepared
  // work has been settled and immediately before returning the page.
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
      // The exact run/lease recovery proof is intentionally retained for the
      // next serialized retry. Do not detach it a second time from the
      // retirement guard after a terminal cleanup failure has been latched.
      return;
    }
    // A normal Prepared successor can still be validating after its Head has
    // published and returned a durable continuation.  Terminal operation
    // paths must settle that helper before inspecting/deleting its reserved
    // run: otherwise the helper can race the DELETE below, retain leased
    // candidates, or outlive OperationResources.  This wait is deliberately
    // confined to operation retirement; the Head commit path remains fully
    // asynchronous.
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
      // The readiness watchdog is signalled by the same abort above.  Drain
      // its tiny coordinator task before releasing the last gate reference;
      // this keeps cancellation/terminal teardown deterministic without ever
      // waiting for Prepared validation itself on the Head commit path.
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
          // The helper already crossed its atomic publication boundary.  Its
          // run is durable operation history, not an empty reservation.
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

    // Detach the handoff even when the current Prepared run already committed.
    // Otherwise its resource -> handoff -> queued resource cycle retains the
    // writer after cancellation and bypasses exact successor retirement.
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
    // A readiness-timeout slot may still be finishing its cooperative return
    // while this Head reaches a terminal boundary.  Reap it before dropping
    // the operation coordinator so the reserved run cannot leak into startup
    // recovery.  This is intentionally after Head publication, never on the
    // readiness-deadline branch itself.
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
        // A non-terminal boundary may already have queued the cleanup.  Drain
        // that exact future here instead of submitting a second DELETE task.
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
    // All active/completed/retired Prepared futures have been settled by this
    // point. Retry the exact IDs once on the serialized writer before the
    // parent drops its slot resources. A failed retry intentionally leaves the
    // shared latch populated for startup recovery; Head is never reset here.
    if (!retryPreparedLeaseRecovery(
          operationResources.preparedLeaseRecovery, operationResources.writeCoordinator))
    {
      const QString cleanupError = QStringLiteral(
        "Prepared exact lease recovery remains pending after terminal cleanup.");
      qCWarning(dedup::diagnostics::scan).noquote() << cleanupError;
      retainPreparedCleanupFailure(cleanupError);
    }
    const qint64 preparedRunId = std::exchange(operationResources.preparedRunId, 0);
    // Absence of an empty current reservation does not imply absence of an
    // admitted successor. Always continue to the handoff drain below.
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
    // A completed Prepared future can already have been consumed by
    // runPipelineSlot (notably for PreparedSlotTimeout), so neither of the
    // future/result branches above necessarily released these fields.  They
    // are safe to drop only after the exact lease retry and reserved-run
    // cleanup attempt have both crossed their writer boundary.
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
    // A failed Prepared exact cleanup is a hard ownership boundary: the
    // saved run/lease proof remains the recovery authority, so do not perform
    // a whole-session Head reset underneath it. The producer may still be
    // stopped below, but its durable session stays untouched for retry.
    const bool preparedCleanupBlocked = !preparedCleanupError.isEmpty();
    // A cancellation can arrive after the last foreground pass returned.
    // Its per-pass guard has already run, and Prepared never owns directory
    // leases. The operation's retained producer therefore needs a final
    // retirement fence too. This runs once per operation, not per slot.
    const auto producer = operationResources.durableDiscoveryProducer;
    const auto writer = operationResources.writeCoordinator;
    if (!producer)
    {
      return;
    }
    // Capture ownership before joins can consume a completion-only boundary
    // or discard a detached native result. The post-join continuation is not
    // sufficient proof of the lease that was retained at retirement entry.
    const DurableDiscoveryProducer::ProducerSnapshot preRetirementSnapshot =
      producer->snapshot();
    const qint64 producerSessionId = producer->inputs().sessionId;

    // The service actor may still own a bounded command after the last
    // foreground page returned. Join every producer actor before reading or
    // resetting its continuation; otherwise this late operation fence races
    // lease/completion/native state owned by the actor.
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
    // The producer can have no directory pointer after a completed command
    // even though the session still owns durable work. Preserve the explicit
    // deferred identity captured by the Head guard instead of treating an
    // empty producer snapshot as proof that no recovery is required.
    if (operationResources.deferredDurableLeaseRecoverySessionId > 0)
    {
      sessions.insert(operationResources.deferredDurableLeaseRecoverySessionId);
    }
    // clearCurrentDirectory() intentionally drops leasedDirectory after a
    // finish transaction is queued.  The immutable producer session is still
    // needed when that completion future/context is the only retained work;
    // otherwise late cancellation can strand the in-progress lease because
    // the field-based session set is empty.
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
      // The terminal partial pump returns these leases atomically with its
      // staged prefix. Waiting on another writer task behind it would turn
      // asynchronous partial persistence into a synchronous cancellation wait.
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

  // A durable frontier continuation is still part of the same user-visible
  // scan.  Do not immediately start another bounded pass while the user has
  // paused the operation: the normal per-pass pause gate lives below the
  // worker setup, so this small gate protects the hand-off between passes as
  // well.  Cancellation deliberately falls through to runSinglePass(), which
  // owns the crash-safe partial-persistence path.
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
        // This is the publication boundary for the shared pause. Prepared
        // native work/results are intentionally not cancelled here; only a
        // callback which has not already crossed admission is suppressed.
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
          // A paused scan has no meaningful time-to-completion estimate.  Keep
          // the warm rate samples so Resume can recover an estimate without
          // pretending that the paused interval is productive work.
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
        // The pause acknowledgement is emitted directly from the operation
        // coordinator rather than through the per-take adjusted callback.
        // Fold it into the terminal snapshot as well, so cancelling while a
        // scan is paused cannot lose the latest durable discovery high-water
        // that the UI has already seen.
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
    // Ignore the return value here.  If cancellation arrived while paused,
    // runSinglePass() must still run so it can return leases and persist the
    // validated Head prefix atomically.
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
    // The foreground and Prepared rolling callbacks can both forward through
    // this lambda.  Use an atomic latch rather than allowing those callbacks
    // to race while upgrading the operation from local to session-wide plan
    // telemetry.
    // A timed-out Prepared slot is retired and reaped asynchronously. Its
    // progress callback can therefore outlive this loop iteration; keep the
    // per-take plan latch heap-owned with the callback instead of capturing a
    // stack atomic by reference.
    const auto candidatePlanCountSessionWideThisTake =
      std::make_shared<std::atomic_bool>(candidatePlanCountSessionWideAcrossDurableTakes);
    // Keep the invalidation boundary sticky for the remainder of this
    // bounded take even though the low-level marker is intentionally emitted
    // only once. This prevents a later replacement-plan packet from
    // reintroducing the superseded take's discovered/planned bases or exact
    // latch.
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
              // An invalidated plan must not inherit the previous generation's
              // checked prefix. A later packet will establish a replacement
              // baseline through the normal generation-aware branch.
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
              // A replacement generation with no accepted durable snapshot
              // yet is intentionally unknown; carrying the older prefix would
              // make the new denominator appear already checked.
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
              // A replacement discovery generation revalidates an absolute
              // membership snapshot.  Its local processed count overlaps the
              // preceding generation, so merge by maximum instead of
              // reporting the same files as newly checked a second time.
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
              // Durable candidate-plan counters are absolute snapshots for
              // their discovery session generation.  They already include
              // candidates processed by earlier bounded takes, so adding the
              // processed prefix (including when a replacement generation is
              // first observed) would count the same membership twice.
              // A same-generation Prepared/open snapshot can be older than
              // the last Head snapshot (for example when a successor was
              // admitted before the previous discovery envelope committed).
              // Keep the operation high-water in that case; only an explicit
              // generation rollover may legitimately lower the count.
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
             // The durable membership ledger is already an operation-wide
             // upper bound.  Do not add the processed prefix a second time
             // through the int `total` field when a bounded take resumes,
             // but also do not turn historical membership from an earlier
             // user operation into new work.  The int total is
             // therefore clamped by the session-wide plan rather than
             // replaced by it.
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
          // Consistency generations can revalidate members of the same
          // operation-wide plan. Keep user-facing candidate/rate counters
          // bounded by the unique checked prefix instead of counting that
          // internal proof pass as a second set of files.
          adjusted.validatedCandidates = qMin<qint64>(
            adjusted.validatedCandidates, adjusted.processed);
          adjusted.reusedHashes = qMin(
            adjusted.reusedHashes, adjusted.validatedCandidates);
           adjusted.contentHashedFiles = qMin(
             adjusted.contentHashedFiles, adjusted.validatedCandidates);
           // The visible generation-bound counters describe unique checked
           // members. A fallback consistency generation may securely reuse a
           // file that this same operation already content-hashed; keep the
           // two categories a partition instead of reporting both for one
           // visible member. Physical read totals remain available through
           // contentHashedBytes and the advanced stage diagnostics.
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
              // In-slot pause packets retain their processing phase and have
              // no database wait reason. Do not recompute a positive ETA on
              // top of that pause acknowledgement.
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
          // Discovery-only notifications bypass the additive take wrapper,
          // but remain authoritative for cancellation/error result counts.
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
      // Promotion rebased the slot's telemetry base while it was still
      // hidden.  Release it only after the sink above points at this take's
      // adjusted callback, so no packet can use a predecessor wrapper with a
      // successor base.
      operationResources.rollingPreparedResources->rollingTelemetrySuppressed->store(
        false, std::memory_order_release);
    }
    // A generation rollover can happen inside the slot (journal
    // reconciliation may restart a scope after the slot has already checked
    // part of the old snapshot).  Let the slot's baseline calculation know
    // how much operation-local work is already represented by prior bounded
    // pages so the new durable snapshot cannot become a second baseline.
    operationResources.processedBeforeCurrentPass = qMax<qint64>(0, filesBeforeThisTake);
    ScanResult page = runSinglePass(
      request, adjustedProgressCallback, scanControl, &operationResources);
    if (request.beforeReturnedPageBaselineGuardForTesting)
    {
      request.beforeReturnedPageBaselineGuardForTesting(page);
    }
    // runPipelineSlot may return a page from a Prepared/terminal path after
    // the last progress callback. Re-apply the operation's latched baseline
    // without changing the page's operation-local processed delta.
    // A slot can finish after a localized candidate-plan restart.  In that
    // case its terminal page belongs to the replacement generation and must
    // retain the page's own baseline; copying the older operation latch here
    // would make the new generation inherit a stale checked prefix.  Pages
    // without a generation match only when the operation also has no
    // generation marker.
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
       // The operation accumulator already accepted an exact fence for this
       // generation.  A later open/local page must not replace that frozen
       // denominator with its bounded-take lower bound (or a stale Prepared
       // snapshot). Validation events can include a consistency revisit, so
       // they must not enlarge this generation's unique membership fence.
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
    // `mergeTerminalPlanTelemetry()` observes operation-level values from the
    // adjusted progress callback.  Fold those values only after converting
    // this local page to operation coordinates; doing it before the
    // (non-session-wide) offset is applied would add the prior take twice.
    if (request.beforeTerminalPlanTelemetryFoldForTesting)
    {
      request.beforeTerminalPlanTelemetryFoldForTesting(page);
    }
    foldTerminalPlanTelemetry(page);
    const int pageBaselineGeneration = qMax(0, page.candidatePlanGeneration);
    if (page.candidatePlanInvalidated)
    {
      // The invalidation marker retires the old prefix even when the durable
      // generation number is reused. Wait for the replacement snapshot before
      // exposing a baseline again.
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
      // A replacement generation has appeared without a durable progress
      // snapshot yet. Do not carry the old generation's checked prefix into
      // its denominator.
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
      // Same-generation packets must use the originally latched value. In
      // particular, a late Prepared snapshot after Head commits is not a new
      // resume baseline.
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
    // `page` may be the prepared result promoted after the Head commit.  Its
    // local durable snapshot is not an ordering point for the live badge; use
    // only the aggregate published by authoritative Head progress callbacks.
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
      // A new durable membership generation is a new snapshot phase. Do not
      // carry the previous phase's lower bound into its absolute plan fields:
      // journal reconciliation may have removed candidates. The processed
      // snapshot is normalized above, without adding that prefix twice.
      candidatePlanGenerationAcrossDurableTakes = page.candidatePlanGeneration;
      // A replacement generation revalidates the existing snapshot, so its
      // local prefix must not be added to the already-counted operation total.
      // The first generation is part of this operation and seeds the
      // accumulator so later bounded takes can add their local work.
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
      // A Prepared timeout is a recoverable successor boundary, never a
      // terminal Head result.  Head counters above are already merged into
      // the operation accumulators; retire the timed-out slot only after that
      // boundary, then start a normal Head continuation from durable state.
      // Clear continuation guards so the timeout's stale token cannot trip
      // the no-progress detector on the next pass.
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
            // No slot or native producer owns the frontier now. Pending
            // cloud jobs may remain parked; restartScope preserves their
            // retry markers while the next Head rediscovers replacements.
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
      // Reaching the end of this bounded take is not, by itself, proof that
      // discovery has closed.  A candidate plan may already be exact (the
      // durable membership ledger has latched it), but terminal processing
      // must never manufacture exactness from the absence of another local
      // frontier page.  The plan-closure boundary is emitted by
      // runPipelineSlot after its authoritative discovery fence succeeds.
      returnPreparedRollingSlot();
      if (page.baselineCoverageComplete && !page.cancelled && page.errorMessage.isEmpty()
          && !operationResources.cacheValidationRequeueDiscoveryScopes.isEmpty()
          && operationResources.writeCoordinator)
      {
        // Successful full traversal of these roots proves absence without
        // another source open. Observed/unresolved members and parked cloud
        // attempts retain their findings; only exact absent locators retire.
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
      // A failed durable cleanup is an error even when Cancel initiated it.
      // Do not resurrect an ordinary cancellation after the slot wrapper has
      // observed a terminal recovery failure outside its scope guards.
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
      // Resource admission intentionally leaves a resumable durable frontier.
      // Do not immediately launch another bounded take in the same user
      // operation: that would retry the identical low-space/pinned-reader
      // boundary, overwrite the actionable termination, and can turn an
      // uncommitted directory prefix into a generic no-progress error.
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
        // A pause is a control boundary, not a durable frontier attempt.
        // Resume may be followed by another Pause before this same future
        // settles; its unchanged handoff token is not stalled discovery and
        // must not trigger frontier repair or retire the retained successor.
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
          // Other Head work has exhausted the currently available frontier
          // while the timed-out Prepared slot still owns leased candidates.
          // This is the first boundary where waiting cannot hide useful Head
          // validation, so settle that return and retry the frontier instead
          // of misreporting its temporary lease as a no-progress failure.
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
          // An empty Prepared result can occupy one continuation boundary while
          // the foreground producer still owns a suspended native walker. Give
          // that producer one foreground turn; after that, require its monotonic
          // revision to move on every repeated durable cursor. This permits
          // arbitrarily large directories (including directories with no media)
          // without turning a truly motionless producer into an endless loop.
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
            // A native producer or deferred completion still owns a real
            // boundary. Avoid manufacturing empty slots in a busy loop while
            // it advances; cancellation remains checked on every iteration.
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
          }
          continue;
        }
        // A crash or interrupted writer can leave the final state-2,
        // pending-zero directory without its completion-queue edge.  That
        // durable row produces the same empty continuation token forever even
        // though there is no file work to validate.  Before declaring the
        // frontier motionless, run the existing bounded repair/drain
        // transaction once.  Ordinary scan commits never pay for this
        // fail-closed recovery path.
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
              // Only enter this wait after other ready discovery/validation
              // has drained. A parked cloud item is neither completion nor a
              // stalled volume; retry it indefinitely through the same leases.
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
        // A FrontierDrained verdict is an in-memory observation that a later
        // take can consume after the frontier has grown again. The durable rows
        // are the authority: if a directory is leasable right now, run one more
        // take (its pump submits a fresh lease) instead of failing. Bounded,
        // and reset on any real token progress below.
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
  // Slot guards run after its return value has been moved. Keep cleanup
  // failure outside that value and inspect it only after all workers and
  // stage writers have drained, for both Head and Prepared callers.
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
