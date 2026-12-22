#include "Diagnostics.h"
#include "ResourceGovernor.h"
#include "WorkScheduler.h"

#include <QtCore/QElapsedTimer>
#include <QtCore/QMutex>
#include <QtCore/QMutexLocker>
#include <QtCore/QScopeGuard>
#include <QtCore/QThread>
#include <QtCore/QWaitCondition>
#include <QtTest/QTest>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <limits>
#include <mutex>
#include <semaphore>
#include <stdexcept>
#include <stop_token>
#include <thread>
#include <vector>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace {

using namespace std::chrono_literals;
using Governor = dedup::ResourceGovernor;
using Scheduler = dedup::WorkScheduler;
using VolumePlan = dedup::ScanVolumePlan;

std::mutex schedulerMessageMutex;
std::vector<QString> schedulerMessages;

void captureSchedulerMessage(QtMsgType, const QMessageLogContext& context, const QString& message)
{
  if (context.category == nullptr || qstrcmp(context.category, "fsdedup.scheduler") != 0)
  {
    return;
  }
  const std::lock_guard lock(schedulerMessageMutex);
  schedulerMessages.push_back(message);
}

Governor::WorkRequest requestFor(
  const QString& volumeKey,
  const std::uint64_t queuedBytes,
  const std::uint64_t outstandingBytes,
  const bool needsReader)
{
  return Governor::WorkRequest{
    .workload = Governor::WorkloadClass::HashRead,
    .path = QStringLiteral("C:\\fixture\\file.bin"),
    .volumeKey = volumeKey,
    .queuedMemoryBytes = queuedBytes,
    .volumeOutstandingBytes = outstandingBytes,
    .needsReader = needsReader,
  };
}

using TestClock = std::chrono::steady_clock;

Governor::NativeReadSample nativeReadSample(
  const std::uint64_t bytesRead,
  const TestClock::time_point startedAt,
  const std::chrono::nanoseconds elapsed)
{
  return Governor::NativeReadSample{
    .bytesRead = bytesRead, .startedAt = startedAt, .completedAt = startedAt + elapsed};
}

void recordSerialReads(
  Governor& governor,
  const QString& volumeKey,
  const int sampleCount,
  const std::uint64_t bytesPerRead,
  const std::chrono::nanoseconds elapsedPerRead,
  TestClock::time_point* nextStart,
  const std::chrono::nanoseconds cpuGap = 0ns)
{
  Q_ASSERT(sampleCount > 0);
  Q_ASSERT(nextStart != nullptr);
  for (int sample = 0; sample < sampleCount; ++sample)
  {
    const Governor::ReadSampleResult recorded = governor.recordReadSample(
      volumeKey, nativeReadSample(bytesPerRead, *nextStart, elapsedPerRead));
    Q_ASSERT(recorded.accepted);
    *nextStart += elapsedPerRead + cpuGap;
  }
}

void recordConcurrentReads(
  Governor& governor,
  const QString& volumeKey,
  const int readerCount,
  const int sampleCount,
  const std::uint64_t bytesPerRead,
  const std::chrono::nanoseconds elapsedPerRead,
  TestClock::time_point* nextStart)
{
  Q_ASSERT(readerCount > 0);
  Q_ASSERT(sampleCount > 0);
  Q_ASSERT(nextStart != nullptr);
  for (int recordedSamples = 0; recordedSamples < sampleCount;)
  {
    const int batch = std::min(readerCount, sampleCount - recordedSamples);
    for (int reader = 0; reader < batch; ++reader)
    {
      const Governor::ReadSampleResult recorded = governor.recordReadSample(
        volumeKey, nativeReadSample(bytesPerRead, *nextStart, elapsedPerRead));
      Q_ASSERT(recorded.accepted);
      ++recordedSamples;
    }
    *nextStart += elapsedPerRead;
  }
}

}  // namespace

class ResourceGovernorTests final : public QObject
{
  Q_OBJECT

private slots:
  void defaultReaderLimitsMatchStoragePolicy();
  void actualGovernorSanitizesReaderSeedsAndCaps();
  void workerAndDescriptorBoundsFollowHardwarePolicy();
  void schedulerRejectsInvalidWorkloadValuesBeforeQueueing();
  void volumePlanCoalescesAliasesAndConservativeFallbacks();
  void volumePlanCoalescesOverlappingExtentsAndFailedLocalIdentity();
  void volumePlanCollapsesUnknownClassificationsAcrossResolvedExtents();
  void volumePlanClassAggregationIsConservativeAndOrderIndependent();
  void uncAliasesUseOneConservativeNetworkKey();
  void handleFinalNetworkAliasesCoalesceAndFailuresFallBackConservatively();
  void queuedMemoryAdmissionIsBoundedAndReleasedAtStart();
  void combinedGlobalAdmissionIncludesOutstandingBuffers();
  void siblingScopesShareOnePerVolumeBudget();
  void separateVolumesAcquireReadersConcurrently();
  void nonBlockingReservationNeverWaitsBehindSaturatedVolume();
  void nonBlockingReaderAdmissionLeavesWorkerRunnable();
  void schedulerMetadataValidationLimitsMatchBalancedPolicy();
  void schedulerMetadataValidationDoesNotConsumeContentReaderPermit();
  void schedulerSkipsBlockedContentForEligibleMetadata();
  void schedulerNonValidationWorkDoesNotPolluteMetadataAdaptation();
  void schedulerMetadataValidationRequiresTwentySecondProductionWindow();
  void schedulerBoundsMetadataLatencyReservoir();
  void schedulerMetadataValidationRetainsMeasuredGrowth();
  void schedulerMetadataValidationDoesNotTrialAfterQueueDrainsAtWindowBoundary();
  void schedulerMetadataValidationPromotesAfterTwoImprovingWindows();
  void schedulerMetadataValidationDownshiftRetainsBestLimit();
  void schedulerMetadataValidationAcceptsInitialBaselineAndDownshiftsBeforePromotion();
  void schedulerMetadataValidationTrialRollsBackAfterSingleSignificantRegression_data();
  void schedulerMetadataValidationTrialRollsBackAfterSingleSignificantRegression();
  void schedulerMetadataValidationRollbackHasCooldown();
  void schedulerMetadataValidationIgnoresStarvedTrialWindow();
  void schedulerMetadataValidationMostlySaturatedWindowsCanPromote();
  void schedulerMetadataValidationSparseWindowsCannotPromote();
  void schedulerPathologicalMetadataWindowNeverGrows();
  void schedulerTracksQueuedMetadataPerDevice();
  void schedulerReportsMetadataDispatchBlockerAndClearsAfterNotify();
  void schedulerRetainsResourceDispatchBlockerUntilMetadataAdmissionSucceeds();
  void schedulerMetadataQueueSnapshotIsBoundedAndPerDevice();
  void schedulerMetadataUtilizationAccountsTransitionsWithFakeClock();
  void schedulerMetadataQueueDemandExcludesActiveOnlyWork();
  void schedulerMetadataUtilizationTracksCancellation();
  void schedulerMetadataUtilizationIgnoresOutOfOrderClockSamples();
  void schedulerMetadataUtilizationAdjustsForLimitChanges();
  void schedulerMetadataUtilizationExcludesIdleConfiguredDevices();
  void schedulerReadSampleBytesAreLightweightAndResetForConfiguration();
  void schedulerKeepsFastDeviceRunnable();
  void schedulerWeightsFastDevicesWithoutStarvingSlowDevices();
  void schedulerAgeOverrideBoundsExtremeWeightedStarvation();
  void schedulerWorkersUseBelowNormalThreadPriorityOnly();
  void schedulerBoundsQueuedDescriptorsAndBytes();
  void schedulerDescriptorLimitIncludesActiveTasks();
  void schedulerMemoryAdmissionIncludesActiveReadBuffers();
  void schedulerPerDeviceAdmissionIncludesQueuedDescriptorsAndActiveBuffers();
  void schedulerExternalDescriptorsShareTaskCountAndMemoryAdmission();
  void schedulerDescriptorLeaseSplitIsCounterNeutral();
  void schedulerAtomicDescriptorReplacementPreservesOwnershipAndBufferHeadroom();
  void schedulerDownsizedDescriptorReplacementWakesBlockedReservation();
  void schedulerExternalDescriptorsEnforcePerDeviceCapAndCancelPromptly();
  void schedulerDescriptorStopAtWaitBoundaryDoesNotLoseWake();
  void schedulerDispatchIncludesExternalDescriptorsWithConcurrentBuffers();
  void schedulerFutureBufferHeadroomKeepsFifoHeadRunnable();
  void schedulerIndefiniteIdleWaitJoinsActiveTask();
  void schedulerIdleWorkersSleepUntilNotified();
  void schedulerQueuedTaskStopTokenWakesBlockedWorker();
  void schedulerAdaptiveReaderIncreaseWakesBlockedWorker();
  void schedulerCancelsBlockingSynchronousRead();
  void schedulerCancelPendingSerializesWithClose();
  void schedulerConcurrentCloseCallersBothWaitForJoin();
  void schedulerWorkerAndExternalCloseSerializeJoinOwnership();
  void schedulerReentrantCloseFromCancellationCallbackDoesNotDeadlock();
  void schedulerWorkerCancellationCallbackDefersJoinWithoutDeadlock();
  void schedulerLastOwnerCanBeDestroyedFromWorkerCallback();
  void schedulerWorkerLaunchFailureRollsBackStartedThreads();
  void schedulerConfigurationTelemetryIsBoundedAndPathRedacted();
  void schedulerTelemetryIsBoundedAndPathRedacted();
  void schedulerRoundRobinsSiblingScopes();
  void schedulerResumableTasksYieldWithoutGrowingBounds();
  void schedulerDescriptorAccountingSurvivesYieldAndRelease();
  void schedulerCancellationRetiresActiveYieldExactlyOnce();
  void schedulerCancelsPendingCallbacksPromptly();
  void schedulerTelemetryResetsForEachConfiguredScan();
  void volumeReaderLimitQueuesAndWakesInFifoOrder();
  void blockedReservationCancelsPromptly();
  void blockedReservationStopTokenCancelsWithoutExplicitNotify();
  void blockedReaderStopTokenCancelsWithoutExplicitNotify();
  void closeWakesReaderWaiters();
  void nativeReadTelemetryExcludesCpuGaps();
  void nativeReadTelemetryScalesSubMiBReadsByActualBytes();
  void nativeReadTelemetryUsesNearestRankP95();
  void nativeReadTelemetryMergesNestedOutOfOrderIntervals();
  void nativeReadTelemetryRejectsInvalidIntervals();
  void nativeReadTelemetryRejectsSamplesAfterClose();
  void adaptiveReaderLimitUsesBoundedLatencyWindows();
  void adaptiveReaderLimitRequiresTwoQualifiedWindowsAfterBothFloors();
  void adaptiveReaderTrialRetainsAggregateGainFromOverlappingReads();
  void adaptiveReaderTrialRollsBackWithoutMeasuredGain();
  void adaptiveReaderCooldownPreventsTransientRegressionBounce();
  void readFailureImmediatelyDownshiftsAdaptiveStorage();
  void readFailureCooldownStartsAtFailureTime();
  void singleReadFailureDoesNotCascadeAcrossPostFailureWindow();
  void telemetryDownshiftRebasesAtReducedReaderLimit();
  void unsaturatedTailDoesNotDownshiftReaderLimit();
  void conservativeStorageClassesNeverAdapt();
  void unknownStorageTrialsOneReaderAndReadFailureRollsItBack();
  void manualReaderLimitDisablesAdaptation();
};

void ResourceGovernorTests::defaultReaderLimitsMatchStoragePolicy()
{
  const Governor::Limits limits;
  QCOMPARE(Governor::defaultReaderLimit(Governor::VolumeClass::Nvme, limits), std::uint32_t{4});
  QCOMPARE(Governor::defaultReaderLimit(Governor::VolumeClass::FixedSsd, limits), std::uint32_t{2});
  QCOMPARE(Governor::defaultReaderLimit(Governor::VolumeClass::UsbSsd, limits), std::uint32_t{2});
  QCOMPARE(
    Governor::defaultReaderLimit(Governor::VolumeClass::Rotational, limits), std::uint32_t{1});
  QCOMPARE(Governor::defaultReaderLimit(Governor::VolumeClass::Network, limits), std::uint32_t{1});
  QCOMPARE(Governor::defaultReaderLimit(Governor::VolumeClass::Unknown, limits), std::uint32_t{1});
}

void ResourceGovernorTests::actualGovernorSanitizesReaderSeedsAndCaps()
{
  struct Policy final
  {
    Governor::VolumeClass volumeClass;
    std::uint32_t seed;
    std::uint32_t cap;
  };
  constexpr std::array policies{
    Policy{Governor::VolumeClass::Nvme, 4, 8},
    Policy{Governor::VolumeClass::FixedSsd, 2, 8},
    Policy{Governor::VolumeClass::UsbSsd, 2, 8},
    Policy{Governor::VolumeClass::Rotational, 1, 2},
    Policy{Governor::VolumeClass::Network, 1, 1},
    Policy{Governor::VolumeClass::Unknown, 1, 2},
  };

  Governor seeded;
  Governor::Limits hostile;
  hostile.nvmeReaders = std::numeric_limits<std::uint32_t>::max();
  hostile.fixedSsdReaders = std::numeric_limits<std::uint32_t>::max();
  hostile.usbSsdReaders = std::numeric_limits<std::uint32_t>::max();
  hostile.rotationalReaders = std::numeric_limits<std::uint32_t>::max();
  hostile.networkReaders = std::numeric_limits<std::uint32_t>::max();
  hostile.unknownReaders = std::numeric_limits<std::uint32_t>::max();
  Governor capped(hostile);

  const Governor::Limits sanitized = capped.limits();
  QCOMPARE(sanitized.nvmeReaders, std::uint32_t{8});
  QCOMPARE(sanitized.fixedSsdReaders, std::uint32_t{8});
  QCOMPARE(sanitized.usbSsdReaders, std::uint32_t{8});
  QCOMPARE(sanitized.rotationalReaders, std::uint32_t{2});
  QCOMPARE(sanitized.networkReaders, std::uint32_t{1});
  QCOMPARE(sanitized.unknownReaders, std::uint32_t{2});

  for (std::size_t index = 0; index < policies.size(); ++index)
  {
    const Policy policy = policies.at(index);
    const QString seedKey = QStringLiteral("seed:%1").arg(index);
    const QString capKey = QStringLiteral("cap:%1").arg(index);
    QVERIFY(seeded.registerVolume(
      Governor::VolumeInfo{
        .key = seedKey, .rootPath = QString{}, .volumeClass = policy.volumeClass}));
    QVERIFY(capped.registerVolume(
      Governor::VolumeInfo{
        .key = capKey, .rootPath = QString{}, .volumeClass = policy.volumeClass}));

    const auto seedTelemetry = seeded.telemetrySnapshot().volumes;
    const auto seededVolume = std::find_if(
      seedTelemetry.cbegin(), seedTelemetry.cend(), [&](const Governor::VolumeTelemetry& volume) {
        return volume.key == seedKey;
      });
    QVERIFY(seededVolume != seedTelemetry.cend());
    QCOMPARE(seededVolume->readerLimit, policy.seed);

    std::vector<Governor::Permit> activeReaders;
    activeReaders.reserve(policy.cap);
    for (std::uint32_t reader = 0; reader < policy.cap; ++reader)
    {
      auto admission = capped.reserveWork(requestFor(capKey, 1, 1, true));
      QVERIFY(admission);
      QCOMPARE(admission.permit.beginRead(), Governor::AcquireOutcome::Acquired);
      activeReaders.push_back(std::move(admission.permit));
    }
    TestClock::time_point nextRead = TestClock::time_point{} + 1s;
    recordSerialReads(capped, capKey, 96, 8ULL * 1024ULL * 1024ULL, 8ms, &nextRead);
    const auto capTelemetry = capped.telemetrySnapshot().volumes;
    const auto cappedVolume = std::find_if(
      capTelemetry.cbegin(), capTelemetry.cend(), [&](const Governor::VolumeTelemetry& volume) {
        return volume.key == capKey;
      });
    QVERIFY(cappedVolume != capTelemetry.cend());
    QCOMPARE(cappedVolume->readerLimit, policy.cap);
    for (Governor::Permit& permit : activeReaders)
    {
      permit.release();
    }
  }
}

void ResourceGovernorTests::workerAndDescriptorBoundsFollowHardwarePolicy()
{
  QCOMPARE(Scheduler::workerCountForHardwareConcurrency(0), 1U);
  QCOMPARE(Scheduler::workerCountForHardwareConcurrency(1), 1U);
  QCOMPARE(Scheduler::workerCountForHardwareConcurrency(2), 1U);
  QCOMPARE(Scheduler::workerCountForHardwareConcurrency(3), 2U);
  QCOMPARE(Scheduler::workerCountForHardwareConcurrency(4), 2U);
  QCOMPARE(Scheduler::workerCountForHardwareConcurrency(24), 16U);
  QCOMPARE(Scheduler::workerCountForHardwareConcurrency(128), 16U);

  QCOMPARE(Scheduler::descriptorLimitForWorkers(0), std::size_t{512});
  QCOMPARE(Scheduler::descriptorLimitForWorkers(1), std::size_t{512});
  QCOMPARE(Scheduler::descriptorLimitForWorkers(8), std::size_t{512});
  QCOMPARE(Scheduler::descriptorLimitForWorkers(16), std::size_t{1024});
  QCOMPARE(Scheduler::descriptorLimitForWorkers(128), std::size_t{8192});
}

void ResourceGovernorTests::schedulerRejectsInvalidWorkloadValuesBeforeQueueing()
{
  Scheduler::Config config;
  config.hardwareConcurrency = 2;
  config.workerCount = 1;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:invalid-workload"),
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Rotational,
    }})));

  std::atomic_int taskInvocations = 0;
  std::atomic_int cancellationInvocations = 0;
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0,
        .workload = Governor::WorkloadClass::Count,
        .queuedDescriptorBytes = 1,
        .outstandingReadBufferBytes = 1,
      },
      [&](Governor::Permit) { taskInvocations.fetch_add(1, std::memory_order_relaxed); },
      [&]() { cancellationInvocations.fetch_add(1, std::memory_order_relaxed); }),
    Scheduler::SubmitOutcome::InvalidRequest);
  QCOMPARE(
    scheduler.submitResumable(
      Scheduler::TaskRequest{
        .scopeIndex = 0,
        // This fixture intentionally verifies fail-closed handling of an invalid enum payload.
        // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
        .workload = static_cast<Governor::WorkloadClass>(std::numeric_limits<std::uint8_t>::max()),
        .queuedDescriptorBytes = 1,
        .outstandingReadBufferBytes = 1,
      },
      [&](Governor::Permit) {
        taskInvocations.fetch_add(1, std::memory_order_relaxed);
        return Scheduler::TaskDisposition::Complete;
      },
      [&]() { cancellationInvocations.fetch_add(1, std::memory_order_relaxed); }),
    Scheduler::SubmitOutcome::InvalidRequest);

  const auto waitStarted = std::chrono::steady_clock::now();
  QVERIFY(scheduler.waitForIdle(100ms));
  QVERIFY(std::chrono::steady_clock::now() - waitStarted < 250ms);
  QCOMPARE(taskInvocations.load(std::memory_order_relaxed), 0);
  QCOMPARE(cancellationInvocations.load(std::memory_order_relaxed), 0);

  const Scheduler::TelemetrySnapshot schedulerTelemetry = scheduler.telemetrySnapshot();
  QCOMPARE(schedulerTelemetry.queuedTasks, std::uint64_t{0});
  QCOMPARE(schedulerTelemetry.activeTasks, std::uint64_t{0});
  QCOMPARE(schedulerTelemetry.queuedDescriptorBytes, std::uint64_t{0});
  QCOMPARE(schedulerTelemetry.activeDescriptorBytes, std::uint64_t{0});
  QCOMPARE(schedulerTelemetry.activeOutstandingReadBufferBytes, std::uint64_t{0});
  QCOMPARE(schedulerTelemetry.admittedMemoryBytes, std::uint64_t{0});
  QCOMPARE(schedulerTelemetry.rejectedTasks, std::uint64_t{0});
  QCOMPARE(schedulerTelemetry.completedTasks, std::uint64_t{0});
  QCOMPARE(schedulerTelemetry.failedTasks, std::uint64_t{0});
  QCOMPARE(schedulerTelemetry.devices.size(), qsizetype{1});
  QCOMPARE(schedulerTelemetry.devices.constFirst().queuedTasks, std::uint64_t{0});
  QCOMPARE(schedulerTelemetry.devices.constFirst().activeTasks, std::uint64_t{0});
  QCOMPARE(schedulerTelemetry.devices.constFirst().admittedMemoryBytes, std::uint64_t{0});

  const std::shared_ptr<Governor> governor = scheduler.resourceGovernor();
  QVERIFY(governor != nullptr);
  const Governor::TelemetrySnapshot governorTelemetry = governor->telemetrySnapshot();
  QCOMPARE(governorTelemetry.queuedMemoryBytes, std::uint64_t{0});
  QCOMPARE(governorTelemetry.outstandingBytes, std::uint64_t{0});
  QCOMPARE(governorTelemetry.activePermits, std::uint64_t{0});
  QCOMPARE(governorTelemetry.activeReaders, std::uint64_t{0});
  QCOMPARE(governorTelemetry.waitingReservations, std::uint64_t{0});
  QCOMPARE(governorTelemetry.waitingReaders, std::uint64_t{0});
  QCOMPARE(governorTelemetry.totalReservations, std::uint64_t{0});
  QCOMPARE(governorTelemetry.invalidRequests, std::uint64_t{0});

  scheduler.close();
  QCOMPARE(taskInvocations.load(std::memory_order_relaxed), 0);
  QCOMPARE(cancellationInvocations.load(std::memory_order_relaxed), 0);
}

void ResourceGovernorTests::volumePlanCoalescesAliasesAndConservativeFallbacks()
{
  const VolumePlan plan = VolumePlan::fromResolvedScopes({
    VolumePlan::ResolvedScope{
      .scopeIndex = 10,
      .deviceKey = QStringLiteral("device:shared"),
      .rootPath = QStringLiteral("C:\\one"),
      .volumeClass = Governor::VolumeClass::FixedSsd,
      .network = false},
    VolumePlan::ResolvedScope{
      .scopeIndex = 11,
      .deviceKey = QStringLiteral("device:shared"),
      .rootPath = QStringLiteral("C:\\two"),
      .volumeClass = Governor::VolumeClass::FixedSsd,
      .network = false},
    VolumePlan::ResolvedScope{
      .scopeIndex = 20,
      .rootPath = QStringLiteral("D:\\one"),
      .volumeClass = Governor::VolumeClass::Unknown,
      .network = false},
    VolumePlan::ResolvedScope{
      .scopeIndex = 21,
      .rootPath = QStringLiteral("E:\\two"),
      .volumeClass = Governor::VolumeClass::Unknown,
      .network = false},
    VolumePlan::ResolvedScope{
      .scopeIndex = 30,
      .rootPath = QStringLiteral("//server/share/one"),
      .volumeClass = Governor::VolumeClass::Network,
      .network = true},
    VolumePlan::ResolvedScope{
      .scopeIndex = 31,
      .rootPath = QStringLiteral("//alias/share/two"),
      .volumeClass = Governor::VolumeClass::Network,
      .network = true},
  });

  QCOMPARE(plan.devices().size(), qsizetype{3});
  QCOMPARE(plan.deviceSlotForScope(10), plan.deviceSlotForScope(11));
  QCOMPARE(plan.deviceSlotForScope(20), plan.deviceSlotForScope(21));
  QCOMPARE(plan.deviceSlotForScope(30), plan.deviceSlotForScope(31));
  QVERIFY(plan.deviceSlotForScope(10) != plan.deviceSlotForScope(20));
  QVERIFY(plan.deviceSlotForScope(20) != plan.deviceSlotForScope(30));
  QCOMPARE(plan.deviceSlotForScope(999), qsizetype{-1});
  QVERIFY(plan.deviceKeyForScope(999).isEmpty());

  const auto localFallback = std::find_if(
    plan.devices().cbegin(), plan.devices().cend(), [](const VolumePlan::Device& device) {
      return device.scopeIndexes.contains(20);
    });
  QVERIFY(localFallback != plan.devices().cend());
  QCOMPARE(localFallback->volume.volumeClass, Governor::VolumeClass::Unknown);
  QCOMPARE(localFallback->scopeIndexes.size(), qsizetype{2});

  const auto networkFallback = std::find_if(
    plan.devices().cbegin(), plan.devices().cend(), [](const VolumePlan::Device& device) {
      return device.scopeIndexes.contains(30);
    });
  QVERIFY(networkFallback != plan.devices().cend());
  QCOMPARE(networkFallback->volume.volumeClass, Governor::VolumeClass::Network);
  QCOMPARE(networkFallback->scopeIndexes.size(), qsizetype{2});
}

void ResourceGovernorTests::volumePlanCoalescesOverlappingExtentsAndFailedLocalIdentity()
{
  const VolumePlan plan = VolumePlan::fromResolvedScopes({
    VolumePlan::ResolvedScope{
      .scopeIndex = 1,
      .deviceKey = QStringLiteral("ignored:volume-a"),
      .rootPath = QStringLiteral("C:\\active-a"),
      .volumeClass = Governor::VolumeClass::Nvme,
      .network = false,
      .physicalDiskNumbers = {4U, 7U},
      .physicalIdentityAttempted = true,
      .physicalIdentityResolved = true},
    VolumePlan::ResolvedScope{
      .scopeIndex = 2,
      .deviceKey = QStringLiteral("ignored:volume-b"),
      .rootPath = QStringLiteral("D:\\active-b"),
      .volumeClass = Governor::VolumeClass::FixedSsd,
      .network = false,
      .physicalDiskNumbers = {7U, 9U},
      .physicalIdentityAttempted = true,
      .physicalIdentityResolved = true},
    VolumePlan::ResolvedScope{
      .scopeIndex = 3,
      .deviceKey = QStringLiteral("ignored:volume-c"),
      .rootPath = QStringLiteral("E:\\active-c"),
      .volumeClass = Governor::VolumeClass::UsbSsd,
      .network = false,
      .physicalDiskNumbers = {9U, 12U},
      .physicalIdentityAttempted = true,
      .physicalIdentityResolved = true},
    VolumePlan::ResolvedScope{
      .scopeIndex = 10,
      .deviceKey = QStringLiteral("win:active-volume:failed-a"),
      .rootPath = QStringLiteral("F:\\failed-a"),
      .volumeClass = Governor::VolumeClass::Nvme,
      .network = false,
      .physicalIdentityAttempted = true,
      .physicalIdentityResolved = false},
    VolumePlan::ResolvedScope{
      .scopeIndex = 11,
      .deviceKey = QStringLiteral("win:active-volume:failed-b"),
      .rootPath = QStringLiteral("G:\\failed-b"),
      .volumeClass = Governor::VolumeClass::FixedSsd,
      .network = false,
      .physicalIdentityAttempted = true,
      .physicalIdentityResolved = false},
  });

  QCOMPARE(plan.devices().size(), qsizetype{2});
  QCOMPARE(plan.deviceSlotForScope(1), plan.deviceSlotForScope(2));
  QCOMPARE(plan.deviceSlotForScope(2), plan.deviceSlotForScope(3));
  QCOMPARE(plan.deviceSlotForScope(10), plan.deviceSlotForScope(11));
  QVERIFY(plan.deviceSlotForScope(1) != plan.deviceSlotForScope(10));
  QCOMPARE(plan.deviceKeyForScope(1), QStringLiteral("win:active-disks:4,7,9,12"));
  QCOMPARE(plan.deviceKeyForScope(10), QStringLiteral("scheduler:unknown-local"));
  QCOMPARE(
    plan.devices().at(plan.deviceSlotForScope(10)).volume.volumeClass,
    Governor::VolumeClass::Unknown);
}

void ResourceGovernorTests::volumePlanCollapsesUnknownClassificationsAcrossResolvedExtents()
{
  const VolumePlan plan = VolumePlan::fromResolvedScopes({
    VolumePlan::ResolvedScope{
      .scopeIndex = 1,
      .deviceKey = QStringLiteral("ignored:unknown-a"),
      .rootPath = QStringLiteral("C:\\unknown-a"),
      .volumeClass = Governor::VolumeClass::Unknown,
      .physicalDiskNumbers = {101U},
      .physicalIdentityAttempted = true,
      .physicalIdentityResolved = true},
    VolumePlan::ResolvedScope{
      .scopeIndex = 2,
      .deviceKey = QStringLiteral("ignored:unknown-b"),
      .rootPath = QStringLiteral("D:\\unknown-b"),
      .volumeClass = Governor::VolumeClass::Unknown,
      .physicalDiskNumbers = {202U},
      .physicalIdentityAttempted = true,
      .physicalIdentityResolved = true},
    VolumePlan::ResolvedScope{
      .scopeIndex = 3,
      .deviceKey = QStringLiteral("ignored:known-peer"),
      .rootPath = QStringLiteral("E:\\known-peer"),
      .volumeClass = Governor::VolumeClass::Nvme,
      .physicalDiskNumbers = {101U},
      .physicalIdentityAttempted = true,
      .physicalIdentityResolved = true},
    VolumePlan::ResolvedScope{
      .scopeIndex = 4,
      .deviceKey = QStringLiteral("ignored:known-independent"),
      .rootPath = QStringLiteral("F:\\known-independent"),
      .volumeClass = Governor::VolumeClass::FixedSsd,
      .physicalDiskNumbers = {303U},
      .physicalIdentityAttempted = true,
      .physicalIdentityResolved = true},
  });

  QCOMPARE(plan.devices().size(), qsizetype{2});
  QCOMPARE(plan.deviceKeyForScope(1), QStringLiteral("scheduler:unknown-local"));
  QCOMPARE(plan.deviceSlotForScope(1), plan.deviceSlotForScope(2));
  QCOMPARE(plan.deviceSlotForScope(1), plan.deviceSlotForScope(3));
  QVERIFY(plan.deviceSlotForScope(1) != plan.deviceSlotForScope(4));
  QCOMPARE(
    plan.devices().at(plan.deviceSlotForScope(1)).volume.volumeClass,
    Governor::VolumeClass::Unknown);
  QCOMPARE(plan.deviceKeyForScope(4), QStringLiteral("win:active-disks:303"));
}

void ResourceGovernorTests::volumePlanClassAggregationIsConservativeAndOrderIndependent()
{
  const Governor::Limits limits;
  const QVector<VolumePlan::ResolvedScope> conflictingScopes{
    VolumePlan::ResolvedScope{
      .scopeIndex = 101,
      .rootPath = QStringLiteral("C:\\first"),
      .volumeClass = Governor::VolumeClass::Nvme,
      .physicalDiskNumbers = {20U, 21U},
      .physicalIdentityAttempted = true,
      .physicalIdentityResolved = true},
    VolumePlan::ResolvedScope{
      .scopeIndex = 102,
      .rootPath = QStringLiteral("D:\\bridge"),
      .volumeClass = Governor::VolumeClass::Nvme,
      .physicalDiskNumbers = {21U, 22U},
      .physicalIdentityAttempted = true,
      .physicalIdentityResolved = true},
    VolumePlan::ResolvedScope{
      .scopeIndex = 103,
      .rootPath = QStringLiteral("E:\\last"),
      .volumeClass = Governor::VolumeClass::Rotational,
      .physicalDiskNumbers = {22U, 23U},
      .physicalIdentityAttempted = true,
      .physicalIdentityResolved = true},
  };

  QVector<int> order{0, 1, 2};
  do
  {
    QVector<VolumePlan::ResolvedScope> permuted;
    permuted.reserve(order.size());
    for (const int index : std::as_const(order))
    {
      permuted.push_back(conflictingScopes.at(index));
    }

    const VolumePlan plan = VolumePlan::fromResolvedScopes(permuted);
    QCOMPARE(plan.devices().size(), qsizetype{1});
    QCOMPARE(plan.deviceKeyForScope(101), QStringLiteral("win:active-disks:20,21,22,23"));
    QCOMPARE(plan.deviceSlotForScope(101), plan.deviceSlotForScope(102));
    QCOMPARE(plan.deviceSlotForScope(102), plan.deviceSlotForScope(103));
    QCOMPARE(plan.devices().constFirst().volume.volumeClass, Governor::VolumeClass::Unknown);
    QCOMPARE(
      Governor::defaultReaderLimit(plan.devices().constFirst().volume.volumeClass, limits),
      std::uint32_t{1});
  } while (std::next_permutation(order.begin(), order.end()));

  const VolumePlan identicalKnown = VolumePlan::fromResolvedScopes({
    VolumePlan::ResolvedScope{
      .scopeIndex = 201,
      .volumeClass = Governor::VolumeClass::FixedSsd,
      .physicalDiskNumbers = {30U, 31U},
      .physicalIdentityAttempted = true,
      .physicalIdentityResolved = true},
    VolumePlan::ResolvedScope{
      .scopeIndex = 202,
      .volumeClass = Governor::VolumeClass::FixedSsd,
      .physicalDiskNumbers = {31U, 32U},
      .physicalIdentityAttempted = true,
      .physicalIdentityResolved = true},
  });
  QCOMPARE(identicalKnown.devices().size(), qsizetype{1});
  QCOMPARE(
    identicalKnown.devices().constFirst().volume.volumeClass, Governor::VolumeClass::FixedSsd);
  QCOMPARE(
    Governor::defaultReaderLimit(identicalKnown.devices().constFirst().volume.volumeClass, limits),
    std::uint32_t{2});

  const VolumePlan includesUnknown = VolumePlan::fromResolvedScopes({
    VolumePlan::ResolvedScope{
      .scopeIndex = 301,
      .volumeClass = Governor::VolumeClass::Nvme,
      .physicalDiskNumbers = {40U},
      .physicalIdentityAttempted = true,
      .physicalIdentityResolved = true},
    VolumePlan::ResolvedScope{
      .scopeIndex = 302,
      .volumeClass = Governor::VolumeClass::Unknown,
      .physicalDiskNumbers = {40U},
      .physicalIdentityAttempted = true,
      .physicalIdentityResolved = true},
  });
  QCOMPARE(includesUnknown.devices().size(), qsizetype{1});
  QCOMPARE(
    includesUnknown.devices().constFirst().volume.volumeClass, Governor::VolumeClass::Unknown);
  QCOMPARE(
    Governor::defaultReaderLimit(includesUnknown.devices().constFirst().volume.volumeClass, limits),
    std::uint32_t{1});

  const VolumePlan conflictingNetworkAliases = VolumePlan::fromResolvedScopes({
    VolumePlan::ResolvedScope{
      .scopeIndex = 401,
      .deviceKey = QStringLiteral("unc:server/share"),
      .volumeClass = Governor::VolumeClass::Network,
      .network = true},
    VolumePlan::ResolvedScope{
      .scopeIndex = 402,
      .deviceKey = QStringLiteral("unc:server/share"),
      .volumeClass = Governor::VolumeClass::FixedSsd,
      .network = false},
  });
  QCOMPARE(conflictingNetworkAliases.devices().size(), qsizetype{1});
  QCOMPARE(
    conflictingNetworkAliases.devices().constFirst().volume.volumeClass,
    Governor::VolumeClass::Unknown);
  QCOMPARE(
    Governor::defaultReaderLimit(
      conflictingNetworkAliases.devices().constFirst().volume.volumeClass, limits),
    std::uint32_t{1});

  Scheduler::Config schedulerConfig;
  schedulerConfig.hardwareConcurrency = 4;
  schedulerConfig.workerCount = 2;
  Scheduler scheduler(schedulerConfig);
  QVERIFY(scheduler.configure(VolumePlan::fromResolvedScopes(conflictingScopes)));
  QCOMPARE(scheduler.telemetrySnapshot().devices.size(), qsizetype{1});
  QCOMPARE(scheduler.telemetrySnapshot().devices.constFirst().readerLimit, std::uint32_t{1});
  QVERIFY(scheduler.configure(identicalKnown));
  QCOMPARE(scheduler.telemetrySnapshot().devices.size(), qsizetype{1});
  QCOMPARE(scheduler.telemetrySnapshot().devices.constFirst().readerLimit, std::uint32_t{2});
  scheduler.close();
}

void ResourceGovernorTests::uncAliasesUseOneConservativeNetworkKey()
{
  const Governor::VolumeInfo direct =
    Governor::defaultVolumeInfoForPath(QStringLiteral("\\\\Server\\Share\\first\\file.bin"));
  const Governor::VolumeInfo extended = Governor::defaultVolumeInfoForPath(
    QStringLiteral("\\\\?\\UNC\\server\\share\\second\\file.bin"));
  QVERIFY(direct.isValid());
  QCOMPARE(direct.key, extended.key);
  QCOMPARE(direct.volumeClass, Governor::VolumeClass::Network);
  QCOMPARE(extended.volumeClass, Governor::VolumeClass::Network);

  QVERIFY(!Governor::defaultVolumeInfoForPath(QString{}).isValid());
}

void ResourceGovernorTests::handleFinalNetworkAliasesCoalesceAndFailuresFallBackConservatively()
{
#ifdef Q_OS_WIN
  const QString expected =
    VolumePlan::networkDeviceKeyForFinalName(QStringLiteral("\\\\Server\\Share\\direct\\file.bin"));
  QVERIFY(!expected.isEmpty());
  for (const QString& finalName : {
         QStringLiteral("\\\\?\\UNC\\server\\share\\extended\\file.bin"),
         QStringLiteral("\\Device\\Mup\\SERVER\\SHARE\\mup\\file.bin"),
         QStringLiteral(
           "\\Device\\LanmanRedirector\\;Z:0000000000000000\\server\\share\\mapped\\file.bin"),
       })
  {
    QCOMPARE(VolumePlan::networkDeviceKeyForFinalName(finalName), expected);
  }
  QVERIFY(
    VolumePlan::networkDeviceKeyForFinalName(QStringLiteral("C:\\local\\file.bin")).isEmpty());
  QVERIFY(
    VolumePlan::networkDeviceKeyForFinalName(QStringLiteral("\\Device\\Mup\\server")).isEmpty());

  const VolumePlan knownAliases = VolumePlan::fromResolvedScopes({
    VolumePlan::ResolvedScope{
      .scopeIndex = 1,
      .deviceKey = expected,
      .volumeClass = Governor::VolumeClass::Network,
      .network = true},
    VolumePlan::ResolvedScope{
      .scopeIndex = 2,
      .deviceKey = VolumePlan::networkDeviceKeyForFinalName(
        QStringLiteral("\\Device\\Mup\\server\\share\\other")),
      .volumeClass = Governor::VolumeClass::Network,
      .network = true},
  });
  QCOMPARE(knownAliases.devices().size(), qsizetype{1});
  QCOMPARE(knownAliases.deviceSlotForScope(1), knownAliases.deviceSlotForScope(2));
  QCOMPARE(knownAliases.deviceKeyForScope(1), expected);

  const VolumePlan unresolvedRemoteAliases = VolumePlan::fromResolvedScopes({
    VolumePlan::ResolvedScope{
      .scopeIndex = 10, .volumeClass = Governor::VolumeClass::Network, .network = true},
    VolumePlan::ResolvedScope{
      .scopeIndex = 11, .volumeClass = Governor::VolumeClass::Network, .network = true},
  });
  QCOMPARE(unresolvedRemoteAliases.devices().size(), qsizetype{1});
  QCOMPARE(
    unresolvedRemoteAliases.deviceSlotForScope(10), unresolvedRemoteAliases.deviceSlotForScope(11));
  QCOMPARE(
    unresolvedRemoteAliases.deviceKeyForScope(10), QStringLiteral("scheduler:unknown-network"));
  QCOMPARE(
    unresolvedRemoteAliases.devices().constFirst().volume.volumeClass,
    Governor::VolumeClass::Network);
#else
  QSKIP("Windows handle final-name forms are Windows-only.");
#endif
}

void ResourceGovernorTests::queuedMemoryAdmissionIsBoundedAndReleasedAtStart()
{
  Governor::Limits limits;
  limits.globalQueuedMemoryBytes = 1024;
  limits.perVolumeOutstandingBytes = 2048;
  Governor governor(limits);
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = QStringLiteral("test:memory"),
      .rootPath = QStringLiteral("C:\\"),
      .volumeClass = Governor::VolumeClass::FixedSsd}));

  auto first = governor.tryReserveWork(requestFor(QStringLiteral("test:memory"), 768, 0, false));
  QVERIFY(first);
  QCOMPARE(
    governor.tryReserveWork(requestFor(QStringLiteral("test:memory"), 512, 0, false)).outcome,
    Governor::AcquireOutcome::WouldBlock);

  QCOMPARE(first.permit.beginWithoutReader(), Governor::AcquireOutcome::Acquired);
  auto second = governor.tryReserveWork(requestFor(QStringLiteral("test:memory"), 512, 0, false));
  QVERIFY(second);
  QCOMPARE(second.permit.beginWithoutReader(), Governor::AcquireOutcome::Acquired);

  const Governor::TelemetrySnapshot active = governor.telemetrySnapshot();
  QCOMPARE(active.queuedMemoryBytes, std::uint64_t{0});
  QCOMPARE(active.activePermits, std::uint64_t{2});
  first.permit.release();
  second.permit.release();
  const Governor::TelemetrySnapshot released = governor.telemetrySnapshot();
  QCOMPARE(released.activePermits, std::uint64_t{0});
  QCOMPARE(released.totalReservations, released.totalReleases);
}

void ResourceGovernorTests::combinedGlobalAdmissionIncludesOutstandingBuffers()
{
  Governor::Limits limits;
  limits.globalQueuedMemoryBytes = 1000;
  limits.perVolumeOutstandingBytes = 1000;
  Governor governor(limits);
  const QString key = QStringLiteral("test:combined-admission");
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = key,
      .rootPath = QStringLiteral("C:\\fixture"),
      .volumeClass = Governor::VolumeClass::FixedSsd}));

  auto first = governor.tryReserveWork(requestFor(key, 100, 600, false));
  QVERIFY(first);
  QCOMPARE(
    governor.tryReserveWork(requestFor(key, 300, 100, false)).outcome,
    Governor::AcquireOutcome::WouldBlock);
  const Governor::TelemetrySnapshot bounded = governor.telemetrySnapshot();
  QVERIFY(bounded.queuedMemoryBytes + bounded.outstandingBytes <= limits.globalQueuedMemoryBytes);

  QCOMPARE(first.permit.beginWithoutReader(), Governor::AcquireOutcome::Acquired);
  first.permit.release();
  auto second = governor.tryReserveWork(requestFor(key, 300, 100, false));
  QVERIFY(second);
  second.permit.release();
}

void ResourceGovernorTests::siblingScopesShareOnePerVolumeBudget()
{
  Governor::Limits limits;
  limits.globalQueuedMemoryBytes = 4096;
  limits.perVolumeOutstandingBytes = 1024;
  Governor governor(limits);
  const QString sharedDeviceKey = QStringLiteral("device:shared");
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = sharedDeviceKey,
      .rootPath = QStringLiteral("C:\\fixture-a"),
      .volumeClass = Governor::VolumeClass::FixedSsd}));

  Governor::WorkRequest firstRequest = requestFor(sharedDeviceKey, 64, 768, false);
  firstRequest.path = QStringLiteral("C:\\fixture-a\\first.bin");
  auto first = governor.tryReserveWork(firstRequest);
  QVERIFY(first);

  Governor::WorkRequest siblingRequest = requestFor(sharedDeviceKey, 64, 512, false);
  siblingRequest.path = QStringLiteral("C:\\fixture-b\\second.bin");
  QCOMPARE(governor.tryReserveWork(siblingRequest).outcome, Governor::AcquireOutcome::WouldBlock);

  QCOMPARE(first.permit.beginWithoutReader(), Governor::AcquireOutcome::Acquired);
  first.permit.release();
  auto sibling = governor.tryReserveWork(siblingRequest);
  QVERIFY(sibling);
  QCOMPARE(sibling.permit.beginWithoutReader(), Governor::AcquireOutcome::Acquired);
  sibling.permit.release();

  const Governor::TelemetrySnapshot telemetry = governor.telemetrySnapshot();
  QCOMPARE(telemetry.volumes.size(), qsizetype{1});
  QVERIFY(telemetry.volumes.constFirst().peakOutstandingBytes <= 1024U);
}

void ResourceGovernorTests::separateVolumesAcquireReadersConcurrently()
{
  Governor::Limits limits;
  limits.rotationalReaders = 1;
  Governor governor(limits);
  const QString firstKey = QStringLiteral("device:first");
  const QString secondKey = QStringLiteral("device:second");
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = firstKey,
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Rotational}));
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = secondKey,
      .rootPath = QStringLiteral("E:\\"),
      .volumeClass = Governor::VolumeClass::Rotational}));

  auto first = governor.tryReserveWork(requestFor(firstKey, 64, 64, true));
  auto second = governor.tryReserveWork(requestFor(secondKey, 64, 64, true));
  QVERIFY(first && second);
  QCOMPARE(first.permit.beginRead(), Governor::AcquireOutcome::Acquired);
  QCOMPARE(second.permit.beginRead(), Governor::AcquireOutcome::Acquired);

  const Governor::TelemetrySnapshot telemetry = governor.telemetrySnapshot();
  QCOMPARE(telemetry.volumes.size(), qsizetype{2});
  QCOMPARE(telemetry.activeReaders, std::uint64_t{2});
  first.permit.release();
  second.permit.release();
}

void ResourceGovernorTests::nonBlockingReservationNeverWaitsBehindSaturatedVolume()
{
  Governor::Limits limits;
  limits.globalQueuedMemoryBytes = 4096;
  limits.perVolumeOutstandingBytes = 512;
  Governor governor(limits);
  const QString slowKey = QStringLiteral("device:slow");
  const QString fastKey = QStringLiteral("device:fast");
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = slowKey,
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Rotational}));
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = fastKey,
      .rootPath = QStringLiteral("E:\\"),
      .volumeClass = Governor::VolumeClass::Nvme}));

  auto slow = governor.tryReserveWork(requestFor(slowKey, 64, 512, false));
  QVERIFY(slow);

  const auto started = std::chrono::steady_clock::now();
  const Governor::AcquireResult blocked =
    governor.tryReserveWork(requestFor(slowKey, 64, 1, false));
  const auto elapsed = std::chrono::steady_clock::now() - started;
  QCOMPARE(blocked.outcome, Governor::AcquireOutcome::WouldBlock);
  QVERIFY(elapsed < 250ms);

  auto fast = governor.tryReserveWork(requestFor(fastKey, 64, 512, false));
  QVERIFY(fast);
  QCOMPARE(fast.permit.beginWithoutReader(), Governor::AcquireOutcome::Acquired);
  QCOMPARE(slow.permit.beginWithoutReader(), Governor::AcquireOutcome::Acquired);
  slow.permit.release();
  fast.permit.release();
}

void ResourceGovernorTests::nonBlockingReaderAdmissionLeavesWorkerRunnable()
{
  Governor::Limits limits;
  limits.rotationalReaders = 1;
  Governor governor(limits);
  const QString volumeKey = QStringLiteral("device:single-reader");
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = volumeKey,
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Rotational}));

  auto active = governor.tryReserveWork(requestFor(volumeKey, 64, 64, true));
  auto waiting = governor.tryReserveWork(requestFor(volumeKey, 64, 64, true));
  QVERIFY(active && waiting);
  QCOMPARE(active.permit.tryBeginRead(), Governor::AcquireOutcome::Acquired);

  const auto started = std::chrono::steady_clock::now();
  QCOMPARE(waiting.permit.tryBeginRead(), Governor::AcquireOutcome::WouldBlock);
  QVERIFY(std::chrono::steady_clock::now() - started < 250ms);
  QCOMPARE(governor.telemetrySnapshot().waitingReaders, std::uint64_t{0});

  active.permit.release();
  QCOMPARE(waiting.permit.tryBeginRead(), Governor::AcquireOutcome::Acquired);
  waiting.permit.release();
}

void ResourceGovernorTests::schedulerMetadataValidationLimitsMatchBalancedPolicy()
{
  struct Policy final
  {
    Governor::VolumeClass volumeClass;
    std::uint32_t expectedSeed;
  };
  const std::array policies{
    Policy{Governor::VolumeClass::Nvme, 8U},
    Policy{Governor::VolumeClass::FixedSsd, 4U},
    Policy{Governor::VolumeClass::UsbSsd, 2U},
    Policy{Governor::VolumeClass::Rotational, 1U},
    Policy{Governor::VolumeClass::Network, 1U},
    // Unknown media has no trustworthy queue-depth signal; start with the
    // conservative single-validator lane and let clean measurements promote
    // it through the adaptive policy.
    Policy{Governor::VolumeClass::Unknown, 1U},
  };
  for (const Policy& policy : policies)
  {
    Scheduler::Config config;
    config.workerCount = 1;
    Scheduler scheduler(config);
    QVERIFY(scheduler.configure(
      VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
        .scopeIndex = 0,
        .deviceKey = QStringLiteral("device:metadata-policy"),
        .rootPath = QStringLiteral("D:\\"),
        .volumeClass = policy.volumeClass}})));
    const Scheduler::TelemetrySnapshot telemetry = scheduler.telemetrySnapshot();
    QCOMPARE(telemetry.devices.size(), qsizetype{1});
    QCOMPARE(telemetry.devices.constFirst().metadataValidationLimit, policy.expectedSeed);
  }
}

void ResourceGovernorTests::schedulerMetadataValidationDoesNotConsumeContentReaderPermit()
{
  Scheduler::Config config;
  config.workerCount = 16;
  config.descriptorLimit = 64;
  config.governorLimits.nvmeReaders = 1;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:metadata-independent"),
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Nvme}})));

  std::promise<void> releaseMetadata;
  const std::shared_future<void> releaseMetadataFuture = releaseMetadata.get_future().share();
  std::promise<void> releaseContent;
  const std::shared_future<void> releaseContentFuture = releaseContent.get_future().share();
  bool metadataReleased = false;
  bool contentReleased = false;
  const auto releaseTasks = qScopeGuard([&]() {
    if (!metadataReleased)
    {
      metadataReleased = true;
      releaseMetadata.set_value();
    }
    if (!contentReleased)
    {
      contentReleased = true;
      releaseContent.set_value();
    }
  });
  std::atomic_int metadataStarted = 0;
  std::atomic_bool metadataReceivedReader = false;
  for (int index = 0; index < 9; ++index)
  {
    QCOMPARE(
      scheduler.submit(
        Scheduler::TaskRequest{
          .scopeIndex = 0,
          .queuedDescriptorBytes = 1,
          .outstandingReadBufferBytes = 0,
          .needsContentReader = false,
        },
        [&](Governor::Permit permit) {
          if (permit.hasReader())
          {
            metadataReceivedReader.store(true, std::memory_order_release);
          }
          metadataStarted.fetch_add(1, std::memory_order_acq_rel);
          releaseMetadataFuture.wait();
        }),
      Scheduler::SubmitOutcome::Accepted);
  }

  QElapsedTimer metadataWait;
  metadataWait.start();
  while (metadataStarted.load(std::memory_order_acquire) < 8 && metadataWait.elapsed() < 2000)
  {
    std::this_thread::yield();
  }
  QCOMPARE(metadataStarted.load(std::memory_order_acquire), 8);
  QTest::qWait(50);
  QCOMPARE(metadataStarted.load(std::memory_order_acquire), 8);
  QVERIFY(!metadataReceivedReader.load(std::memory_order_acquire));
  Scheduler::TelemetrySnapshot bounded = scheduler.telemetrySnapshot();
  QCOMPARE(bounded.devices.constFirst().metadataValidationLimit, std::uint32_t{8});
  QCOMPARE(bounded.devices.constFirst().activeMetadataValidations, std::uint32_t{8});
  QCOMPARE(bounded.devices.constFirst().activeReaders, std::uint32_t{0});

  std::promise<void> contentStarted;
  std::atomic_bool contentReceivedReader = false;
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [&](Governor::Permit permit) {
        contentReceivedReader.store(permit.hasReader(), std::memory_order_release);
        contentStarted.set_value();
        releaseContentFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(contentStarted.get_future().wait_for(2s) == std::future_status::ready);
  QVERIFY(contentReceivedReader.load(std::memory_order_acquire));
  bounded = scheduler.telemetrySnapshot();
  QCOMPARE(bounded.devices.constFirst().activeReaders, std::uint32_t{1});

  contentReleased = true;
  releaseContent.set_value();
  metadataReleased = true;
  releaseMetadata.set_value();
  QVERIFY(scheduler.waitForIdle(2s));
  QCOMPARE(metadataStarted.load(std::memory_order_acquire), 9);
}

void ResourceGovernorTests::schedulerSkipsBlockedContentForEligibleMetadata()
{
  Scheduler::Config config;
  config.workerCount = 2;
  config.descriptorLimit = 16;
  config.governorLimits.rotationalReaders = 1;
  Scheduler scheduler(config);
  const QString deviceKey = QStringLiteral("device:metadata-behind-blocked-reader");
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = deviceKey,
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Rotational}})));

  std::promise<void> activeContentStarted;
  std::promise<void> releaseActiveContent;
  const std::shared_future<void> releaseActiveContentFuture =
    releaseActiveContent.get_future().share();
  std::promise<void> metadataStarted;
  std::future<void> metadataStartedFuture = metadataStarted.get_future();
  std::promise<void> releaseMetadata;
  const std::shared_future<void> releaseMetadataFuture = releaseMetadata.get_future().share();
  std::atomic_int contentRuns = 0;
  std::atomic_int metadataRuns = 0;
  std::atomic_bool activeContentReceivedReader = false;
  std::atomic_bool metadataReceivedReader = false;
  bool activeContentReleased = false;
  bool metadataReleased = false;
  const auto cleanup = qScopeGuard([&]() {
    if (!activeContentReleased)
    {
      activeContentReleased = true;
      releaseActiveContent.set_value();
    }
    if (!metadataReleased)
    {
      metadataReleased = true;
      releaseMetadata.set_value();
    }
    scheduler.cancelPending();
    scheduler.close();
  });

  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [&](Governor::Permit permit) {
        activeContentReceivedReader.store(permit.hasReader(), std::memory_order_release);
        contentRuns.fetch_add(1, std::memory_order_acq_rel);
        activeContentStarted.set_value();
        releaseActiveContentFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(activeContentStarted.get_future().wait_for(2s) == std::future_status::ready);
  QVERIFY(activeContentReceivedReader.load(std::memory_order_acquire));

  // The second content task reaches a saturated reader. The metadata task is
  // queued behind it in the same scope, but does not need that reader.
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [&](Governor::Permit permit) {
        // The second content task must remain queued while the first holds
        // the device's single reader.
        static_cast<void>(permit);
        contentRuns.fetch_add(1, std::memory_order_acq_rel);
      }),
    Scheduler::SubmitOutcome::Accepted);
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0,
        .queuedDescriptorBytes = 1,
        .outstandingReadBufferBytes = 0,
        .needsContentReader = false},
      [&](Governor::Permit permit) {
        metadataReceivedReader.store(permit.hasReader(), std::memory_order_release);
        metadataRuns.fetch_add(1, std::memory_order_acq_rel);
        metadataStarted.set_value();
        releaseMetadataFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);

  QVERIFY2(
    metadataStartedFuture.wait_for(1s) == std::future_status::ready,
    "An eligible metadata task was stranded behind a temporarily reader-blocked content task.");
  QCOMPARE(metadataRuns.load(std::memory_order_acquire), 1);
  QCOMPARE(contentRuns.load(std::memory_order_acquire), 1);
  QVERIFY(!metadataReceivedReader.load(std::memory_order_acquire));
  const Scheduler::TelemetrySnapshot telemetry = scheduler.telemetrySnapshot();
  QCOMPARE(telemetry.devices.constFirst().activeMetadataValidations, std::uint32_t{1});
  QCOMPARE(telemetry.devices.constFirst().activeReaders, std::uint32_t{1});

  metadataReleased = true;
  releaseMetadata.set_value();
  activeContentReleased = true;
  releaseActiveContent.set_value();
  QVERIFY(scheduler.waitForIdle(2s));
  QCOMPARE(contentRuns.load(std::memory_order_acquire), 2);
}

void ResourceGovernorTests::schedulerNonValidationWorkDoesNotPolluteMetadataAdaptation()
{
  Scheduler::Config config;
  config.workerCount = 16;
  config.descriptorLimit = 128;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:non-validation-work"),
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Nvme}})));

  // Keep work queued when the second synthetic window closes.  The adaptive
  // +1 admission requires current saturation with queued metadata, not only
  // two historical saturated windows.
  for (int index = 0; index < 48; ++index)
  {
    QCOMPARE(
      scheduler.submit(
        Scheduler::TaskRequest{
          .scopeIndex = 0,
          .workload = Governor::WorkloadClass::MaintenanceRead,
          .queuedDescriptorBytes = 1,
          .outstandingReadBufferBytes = 0,
          .needsContentReader = false,
        },
        [](Governor::Permit) {}),
      Scheduler::SubmitOutcome::Accepted);
  }
  QVERIFY(scheduler.waitForIdle(5s));
  const Scheduler::DeviceTelemetry device = scheduler.telemetrySnapshot().devices.constFirst();
  QCOMPARE(device.completedMetadataValidations, std::uint64_t{0});
  QCOMPARE(device.metadataValidationLimit, std::uint32_t{8});
  QCOMPARE(device.metadataValidationWindowSamples, std::uint32_t{0});
  QCOMPARE(device.metadataValidationDecisionReason, QStringLiteral("awaiting validation samples"));
}

void ResourceGovernorTests::schedulerMetadataValidationRequiresTwentySecondProductionWindow()
{
  Scheduler::Config config;
  config.workerCount = 16;
  config.descriptorLimit = 256;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:metadata-production-window"),
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Nvme}})));

  QElapsedTimer elapsed;
  elapsed.start();
  for (int index = 0; index < 128; ++index)
  {
    QCOMPARE(
      scheduler.submit(
        Scheduler::TaskRequest{
          .scopeIndex = 0,
          .queuedDescriptorBytes = 1,
          .outstandingReadBufferBytes = 0,
          .needsContentReader = false,
        },
        [](Governor::Permit) { std::this_thread::sleep_for(1ms); }),
      Scheduler::SubmitOutcome::Accepted);
  }
  QVERIFY(scheduler.waitForIdle(5s));
  QVERIFY(elapsed.elapsed() < 5000);
  const Scheduler::DeviceTelemetry device = scheduler.telemetrySnapshot().devices.constFirst();
  QCOMPARE(device.completedMetadataValidations, std::uint64_t{128});
  QCOMPARE(device.metadataValidationLimit, std::uint32_t{8});
  QCOMPARE(device.metadataValidationBestLimit, std::uint32_t{8});
  QCOMPARE(device.metadataValidationWindowSamples, std::uint32_t{128});
  QCOMPARE(
    device.metadataValidationDecisionReason,
    QStringLiteral("collecting a 20-second validation window"));
}

void ResourceGovernorTests::schedulerBoundsMetadataLatencyReservoir()
{
  Scheduler::Config config;
  config.workerCount = 16;
  config.descriptorLimit = 8192;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:bounded-metadata-latencies"),
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Nvme}})));

  constexpr int CompletionCount = 5000;
  for (int index = 0; index < CompletionCount; ++index)
  {
    QCOMPARE(
      scheduler.submit(
        Scheduler::TaskRequest{
          .scopeIndex = 0,
          .queuedDescriptorBytes = 1,
          .needsContentReader = false,
        },
        [](Governor::Permit) { std::this_thread::sleep_for(1ms); }),
      Scheduler::SubmitOutcome::Accepted);
  }
  QVERIFY(scheduler.waitForIdle(10s));

  const Scheduler::DeviceTelemetry device = scheduler.telemetrySnapshot().devices.constFirst();
  QCOMPARE(device.completedMetadataValidations, std::uint64_t{CompletionCount});
  QCOMPARE(device.metadataValidationWindowSamples, std::uint32_t{CompletionCount});
  QCOMPARE(device.metadataValidationStoredSamples, std::uint32_t{4096});
}

void ResourceGovernorTests::schedulerMetadataValidationRetainsMeasuredGrowth()
{
  Scheduler::Config config;
  config.workerCount = 1;
  config.descriptorLimit = 128;
  config.metadataMetricsForTesting = [](const std::uint64_t evaluation) {
    return Scheduler::Config::MetadataValidationMetrics{
      .throughputPerSecond = evaluation == 1 ? 100U : 111U,
      .p95Nanoseconds = 100U,
      .saturatedWindow = true,
    };
  };
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:metadata-growth"),
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Unknown}})));

  // Keep work queued when the second synthetic window closes.  The adaptive
  // +1 admission requires current saturation with queued metadata, not only
  // two historical saturated windows.
  for (int index = 0; index < 33; ++index)
  {
    QCOMPARE(
      scheduler.submit(
        Scheduler::TaskRequest{
          .scopeIndex = 0,
          .queuedDescriptorBytes = 1,
          .outstandingReadBufferBytes = 0,
          .needsContentReader = false,
        },
        [](Governor::Permit) { std::this_thread::sleep_for(5ms); }),
      Scheduler::SubmitOutcome::Accepted);
  }
  QVERIFY(scheduler.waitForIdle(5s));
  const Scheduler::TelemetrySnapshot telemetry = scheduler.telemetrySnapshot();
  QCOMPARE(telemetry.devices.size(), qsizetype{1});
  QCOMPARE(telemetry.devices.constFirst().completedMetadataValidations, std::uint64_t{33});
  QCOMPARE(telemetry.devices.constFirst().metadataValidationLimit, std::uint32_t{2});
  QCOMPARE(
    telemetry.devices.constFirst().metadataValidationRetryAfterCompletion, std::uint64_t{0});
}

void ResourceGovernorTests::schedulerMetadataValidationDoesNotTrialAfterQueueDrainsAtWindowBoundary()
{
  Scheduler::Config config;
  config.workerCount = 1;
  config.descriptorLimit = 128;
  config.metadataMetricsForTesting = [](const std::uint64_t) {
    return Scheduler::Config::MetadataValidationMetrics{
      .throughputPerSecond = 100U,
      .p95Nanoseconds = 100U,
      .saturatedWindow = true,
    };
  };
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:metadata-drained-boundary"),
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Unknown}})));

  // With one validator, the first 31 completions observe queued metadata and
  // establish two saturated synthetic windows.  The 32nd completion closes
  // the second window after the queue has drained; historical saturation must
  // not start a new trial without current queued work.
  for (int index = 0; index < 32; ++index)
  {
    QCOMPARE(
      scheduler.submit(
        Scheduler::TaskRequest{
          .scopeIndex = 0,
          .queuedDescriptorBytes = 1,
          .outstandingReadBufferBytes = 0,
          .needsContentReader = false,
        },
        [](Governor::Permit) {}),
      Scheduler::SubmitOutcome::Accepted);
  }
  QVERIFY(scheduler.waitForIdle(5s));

  const Scheduler::DeviceTelemetry device = scheduler.telemetrySnapshot().devices.constFirst();
  QCOMPARE(device.completedMetadataValidations, std::uint64_t{32});
  QCOMPARE(device.activeMetadataValidations, std::uint32_t{0});
  QCOMPARE(device.queuedMetadataValidations, std::uint64_t{0});
  QCOMPARE(device.metadataValidationLimit, std::uint32_t{1});
  QVERIFY(!device.metadataValidationTrialActive);
  QCOMPARE(device.metadataValidationTrialWindows, std::uint32_t{0});
  QCOMPARE(device.metadataValidationRetryAfterCompletion, std::uint64_t{0});
  QVERIFY(device.metadataValidationDecisionReason.contains(
    QStringLiteral("waiting for current metadata saturation and queued work")));
}

void ResourceGovernorTests::schedulerMetadataValidationPromotesAfterTwoImprovingWindows()
{
  Scheduler::Config config;
  config.workerCount = 16;
  config.descriptorLimit = 256;
  config.metadataMetricsForTesting = [](const std::uint64_t evaluation) {
    // The first two windows establish the saturated baseline and start a +1
    // trial.  Two subsequent windows prove the increase before it is kept.
    return Scheduler::Config::MetadataValidationMetrics{
      .throughputPerSecond = evaluation < 3U ? 100U : 111U,
      .p95Nanoseconds = 100U,
      .saturatedWindow = true,
    };
  };
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:metadata-two-window-promotion"),
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Nvme}})));

  // Hold every callback until the main thread releases exactly one completion.
  // This makes each synthetic window boundary observe the real active lane and
  // a queued tail, even when worker completion and replacement dispatch race.
  // The initial Nvme lane is eight validators; after the +1 trial the ninth
  // worker must become observable before the next token is released.
  // Keep cleanup releases below the semaphore's maximum even if an assertion
  // fires while a previously released token is still waiting to be consumed.
  std::counting_semaphore<1024> releaseOne{0};
  const auto releaseSchedulerOnExit = qScopeGuard([&]() {
    releaseOne.release(64);
    scheduler.cancelPending();
    static_cast<void>(scheduler.close());
  });

  for (int index = 0; index < 64; ++index)
  {
    QCOMPARE(
      scheduler.submit(
        Scheduler::TaskRequest{
          .scopeIndex = 0,
          .queuedDescriptorBytes = 1,
          .outstandingReadBufferBytes = 0,
          .needsContentReader = false,
        },
        [&releaseOne](Governor::Permit) {
          releaseOne.acquire();
          std::this_thread::sleep_for(2ms);
        }),
      Scheduler::SubmitOutcome::Accepted);
  }

  const auto currentDevice = [&]() {
    return scheduler.telemetrySnapshot().devices.constFirst();
  };
  QTRY_COMPARE_WITH_TIMEOUT(currentDevice().activeMetadataValidations, std::uint32_t{8}, 2000);

  constexpr std::uint64_t TotalTasks = 64;
  std::uint64_t completedTasks = 0;
  while (completedTasks < TotalTasks)
  {
    const Scheduler::DeviceTelemetry beforeRelease = currentDevice();
    const std::uint32_t expectedActive = static_cast<std::uint32_t>(std::min<std::uint64_t>(
      beforeRelease.metadataValidationLimit, TotalTasks - completedTasks));
    QTRY_COMPARE_WITH_TIMEOUT(
      currentDevice().activeMetadataValidations, expectedActive, 2000);

    releaseOne.release();
    ++completedTasks;
    QTRY_COMPARE_WITH_TIMEOUT(
      currentDevice().completedMetadataValidations, completedTasks, 2000);
  }
  QVERIFY(scheduler.waitForIdle(5s));
  const Scheduler::DeviceTelemetry device = scheduler.telemetrySnapshot().devices.constFirst();
  QCOMPARE(device.completedMetadataValidations, std::uint64_t{64});
  QCOMPARE(device.metadataValidationLimit, std::uint32_t{9});
  QCOMPARE(device.metadataValidationBestLimit, std::uint32_t{9});
  QCOMPARE(device.metadataValidationTrialWindows, std::uint32_t{0});
  QVERIFY(!device.metadataValidationTrialActive);
  QVERIFY(device.metadataValidationDecisionReason.contains(
    QStringLiteral("promoted after two improving windows")));
}

void ResourceGovernorTests::schedulerMetadataValidationDownshiftRetainsBestLimit()
{
  Scheduler::Config config;
  config.workerCount = 1;
  config.descriptorLimit = 512;
  config.metadataMetricsForTesting = [](const std::uint64_t evaluation) {
    // Establish the seed baseline, promote +1 after the two trial windows,
    // then make one later window regress by more than 15%. The active limit should fall back
    // to the previously proven setting while the per-operation best remains
    // visible as the promoted value.
    return Scheduler::Config::MetadataValidationMetrics{
      .throughputPerSecond = evaluation < 3U ? 100U : evaluation < 5U ? 111U : 70U,
      .p95Nanoseconds = 100U,
      .saturatedWindow = true,
    };
  };
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:metadata-downshift-best"),
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Unknown}})));

  for (int index = 0; index < 80; ++index)
  {
    QCOMPARE(
      scheduler.submit(
        Scheduler::TaskRequest{
          .scopeIndex = 0,
          .queuedDescriptorBytes = 1,
          .outstandingReadBufferBytes = 0,
          .needsContentReader = false,
        },
        [](Governor::Permit) { std::this_thread::sleep_for(2ms); }),
      Scheduler::SubmitOutcome::Accepted);
  }
  QVERIFY(scheduler.waitForIdle(5s));
  const Scheduler::DeviceTelemetry device = scheduler.telemetrySnapshot().devices.constFirst();
  QCOMPARE(device.completedMetadataValidations, std::uint64_t{80});
  QCOMPARE(device.metadataValidationLimit, std::uint32_t{1});
  QCOMPARE(device.metadataValidationBestLimit, std::uint32_t{2});
  QVERIFY(device.metadataValidationDecisionReason.contains(
    QStringLiteral("downshifted after a significant throughput regression")));
}

void ResourceGovernorTests::schedulerMetadataValidationAcceptsInitialBaselineAndDownshiftsBeforePromotion()
{
  Scheduler::Config config;
  config.workerCount = 2;
  config.descriptorLimit = 256;
  config.metadataMetricsForTesting = [](const std::uint64_t evaluation) {
    // Window 1 establishes the initial baseline at the UsbSsd seed limit (2).
    // Window 2 degrades throughput by 50% before any +1 trial ever starts or
    // promotes, proving the initial baseline was accepted and drives downshift.
    return Scheduler::Config::MetadataValidationMetrics{
      .throughputPerSecond = evaluation == 1U ? 100U : 50U,
      .p95Nanoseconds = 100U,
      .saturatedWindow = true,
    };
  };
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:metadata-initial-baseline-downshift"),
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::UsbSsd}})));

  std::counting_semaphore<1024> releaseCallback{0};
  std::counting_semaphore<1024> callbackStarted{0};
  const auto releaseSchedulerOnExit = qScopeGuard([&]() {
    releaseCallback.release(64);
    scheduler.cancelPending();
    scheduler.close();
  });

  constexpr int kSubmittedTasks = 33;
  for (int index = 0; index < kSubmittedTasks; ++index)
  {
    QCOMPARE(
      scheduler.submit(
        Scheduler::TaskRequest{
          .scopeIndex = 0,
          .queuedDescriptorBytes = 1,
          .outstandingReadBufferBytes = 0,
          .needsContentReader = false,
        },
        [&releaseCallback, &callbackStarted](Governor::Permit) {
          callbackStarted.release();
          releaseCallback.acquire();
        }),
      Scheduler::SubmitOutcome::Accepted);
  }

  // Wait for both UsbSsd seed lanes to fill, then complete exactly 16 tasks
  // (Window 1) and verify the initial baseline is accepted without promotion.
  QVERIFY(callbackStarted.try_acquire_for(2s));
  QVERIFY(callbackStarted.try_acquire_for(2s));
  for (int completion = 0; completion < 16; ++completion)
  {
    releaseCallback.release();
    QVERIFY(callbackStarted.try_acquire_for(2s));
  }
  QTRY_COMPARE_WITH_TIMEOUT(
    scheduler.telemetrySnapshot().devices.constFirst().completedMetadataValidations,
    std::uint64_t{16},
    2000);
  const Scheduler::DeviceTelemetry afterBaseline =
    scheduler.telemetrySnapshot().devices.constFirst();
  QCOMPARE(afterBaseline.completedMetadataValidations, std::uint64_t{16});
  QCOMPARE(afterBaseline.metadataValidationLimit, std::uint32_t{2});
  QVERIFY(!afterBaseline.metadataValidationTrialActive);
  QCOMPARE(
    afterBaseline.metadataValidationDecisionReason,
    QStringLiteral("baseline validation window accepted"));

  // Release the remaining tasks so Window 2 (completions 17..32) evaluates the
  // 50% throughput regression against the accepted initial baseline and downshifts 2 -> 1.
  releaseCallback.release(kSubmittedTasks - 16);
  QVERIFY(scheduler.waitForIdle(5s));

  const Scheduler::DeviceTelemetry afterDownshift =
    scheduler.telemetrySnapshot().devices.constFirst();
  QCOMPARE(afterDownshift.completedMetadataValidations, std::uint64_t{kSubmittedTasks});
  QCOMPARE(afterDownshift.metadataValidationLimit, std::uint32_t{1});
  QVERIFY(!afterDownshift.metadataValidationTrialActive);
  QCOMPARE(
    afterDownshift.metadataValidationDecisionReason,
    QStringLiteral("downshifted after a significant throughput regression"));
}

void ResourceGovernorTests::schedulerMetadataValidationTrialRollsBackAfterSingleSignificantRegression_data()
{
  QTest::addColumn<int>("trialThroughput");
  QTest::newRow("exactly-15-percent-loss") << 85;
  QTest::newRow("20-percent-loss") << 80;
}

void ResourceGovernorTests::schedulerMetadataValidationTrialRollsBackAfterSingleSignificantRegression()
{
  QFETCH(int, trialThroughput);

  Scheduler::Config config;
  config.workerCount = 1;
  config.descriptorLimit = 512;
  config.metadataMetricsForTesting = [trialThroughput](const std::uint64_t evaluation) {
    // Two clean saturated windows establish the baseline and start the
    // Unknown-volume +1 trial.  The next clean window loses at least 15%, so
    // one significant regression must roll the active limit back immediately.
    return Scheduler::Config::MetadataValidationMetrics{
      .throughputPerSecond = evaluation < 3U
        ? 100U
        : static_cast<std::uint64_t>(trialThroughput),
      .p95Nanoseconds = 100U,
      .saturatedWindow = true,
    };
  };
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:metadata-trial-significant-regression"),
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Unknown}})));

  // Release one callback at a time.  WorkerCount=1 makes the next callback's
  // start signal a completion barrier for the previous callback, so the 49th
  // callback can be held while the 48th completion's rollback telemetry is
  // inspected before any later window can overwrite its decision reason.
  std::counting_semaphore<1024> releaseCallback{0};
  std::counting_semaphore<1024> callbackStarted{0};
  const auto releaseSchedulerOnExit = qScopeGuard([&]() {
    releaseCallback.release(64);
    scheduler.cancelPending();
    scheduler.close();
  });

  constexpr int kSubmittedTasks = 64;
  for (int index = 0; index < kSubmittedTasks; ++index)
  {
    QCOMPARE(
      scheduler.submit(
        Scheduler::TaskRequest{
          .scopeIndex = 0,
          .queuedDescriptorBytes = 1,
          .outstandingReadBufferBytes = 0,
          .needsContentReader = false,
        },
        [&releaseCallback, &callbackStarted](Governor::Permit) {
          callbackStarted.release();
          releaseCallback.acquire();
        }),
      Scheduler::SubmitOutcome::Accepted);
  }

  QVERIFY(callbackStarted.try_acquire_for(2s));
  constexpr int kRollbackCompletion = 48;
  for (int completion = 0; completion < kRollbackCompletion; ++completion)
  {
    releaseCallback.release();
    QVERIFY(callbackStarted.try_acquire_for(2s));
  }

  // The 49th callback is now blocked.  Its predecessor completed the third
  // clean synthetic window and rolled the active +1 trial back, while no
  // later completion has had a chance to replace the exact decision reason.
  const Scheduler::DeviceTelemetry rollbackDevice =
    scheduler.telemetrySnapshot().devices.constFirst();
  QCOMPARE(rollbackDevice.completedMetadataValidations, std::uint64_t{kRollbackCompletion});
  QCOMPARE(rollbackDevice.metadataValidationLimit, std::uint32_t{1});
  QCOMPARE(rollbackDevice.metadataValidationBestLimit, std::uint32_t{1});
  QCOMPARE(
    rollbackDevice.metadataValidationThroughputPerSecond,
    static_cast<std::uint64_t>(trialThroughput));
  QCOMPARE(rollbackDevice.metadataValidationRetryAfterCompletion, std::uint64_t{288});
  QVERIFY(
    rollbackDevice.completedMetadataValidations
    < rollbackDevice.metadataValidationRetryAfterCompletion);
  QVERIFY(!rollbackDevice.metadataValidationTrialActive);
  QCOMPARE(rollbackDevice.metadataValidationTrialWindows, std::uint32_t{0});
  QCOMPARE(
    rollbackDevice.metadataValidationDecisionReason,
    QStringLiteral("rolled back after a significant throughput regression"));

  // Permit the remaining callbacks only after the rollback boundary has been
  // observed.  The cooldown must prevent an immediate retrial during this
  // tail, while the final limit and best-limit remain conservative.
  releaseCallback.release(kSubmittedTasks - kRollbackCompletion);
  QVERIFY(scheduler.waitForIdle(5s));
  const Scheduler::DeviceTelemetry device = scheduler.telemetrySnapshot().devices.constFirst();
  QCOMPARE(device.completedMetadataValidations, std::uint64_t{kSubmittedTasks});
  QCOMPARE(device.metadataValidationLimit, std::uint32_t{1});
  QCOMPARE(device.metadataValidationBestLimit, std::uint32_t{1});
  QCOMPARE(device.metadataValidationRetryAfterCompletion, std::uint64_t{288});
  QVERIFY(device.completedMetadataValidations < device.metadataValidationRetryAfterCompletion);
  QVERIFY(!device.metadataValidationTrialActive);
}

void ResourceGovernorTests::schedulerMetadataValidationRollbackHasCooldown()
{
  Scheduler::Config config;
  config.workerCount = 1;
  config.descriptorLimit = 512;
  config.metadataMetricsForTesting = [](const std::uint64_t) {
    return Scheduler::Config::MetadataValidationMetrics{
      .throughputPerSecond = 100U,
      .p95Nanoseconds = 100U,
      .saturatedWindow = true,
    };
  };
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:metadata-cooldown"),
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Unknown}})));

  constexpr int kCompletedBeforeRetry = 272;
  for (int index = 0; index < kCompletedBeforeRetry; ++index)
  {
    QCOMPARE(
      scheduler.submit(
        Scheduler::TaskRequest{
          .scopeIndex = 0,
          .queuedDescriptorBytes = 1,
          .outstandingReadBufferBytes = 0,
          .needsContentReader = false,
        },
        [](Governor::Permit) { std::this_thread::sleep_for(5ms); }),
      Scheduler::SubmitOutcome::Accepted);
  }
  QVERIFY(scheduler.waitForIdle(10s));
  const Scheduler::TelemetrySnapshot telemetry = scheduler.telemetrySnapshot();
  QCOMPARE(telemetry.devices.size(), qsizetype{1});
  const Scheduler::DeviceTelemetry& device = telemetry.devices.constFirst();
  QCOMPARE(device.completedMetadataValidations, std::uint64_t{kCompletedBeforeRetry});
  QCOMPARE(device.metadataValidationLimit, std::uint32_t{1});
  QCOMPARE(device.metadataValidationRetryAfterCompletion, std::uint64_t{288});
  QVERIFY(device.completedMetadataValidations < device.metadataValidationRetryAfterCompletion);
}

void ResourceGovernorTests::schedulerMetadataValidationIgnoresStarvedTrialWindow()
{
  Scheduler::Config config;
  config.workerCount = 2;
  config.descriptorLimit = 128;
  config.metadataMetricsForTesting = [](const std::uint64_t evaluation) {
    // Establish a clean baseline and start the Unknown-volume 1 -> 2 trial.
    // The third window represents a discovery/Prepared producer stall: its
    // throughput is lower, but the scheduler must not treat that unavailable
    // work as evidence against the trial.
    return Scheduler::Config::MetadataValidationMetrics{
      .throughputPerSecond = evaluation < 3U ? 100U : 50U,
      .p95Nanoseconds = 100U,
      .saturatedWindow = evaluation < 3U ? std::optional<bool>{true}
                                        : std::optional<bool>{false},
    };
  };
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:unknown-producer-stall"),
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Unknown}})));

  // Hold the first metadata operation until the complete producer burst has
  // been queued.  The Unknown-volume starts at one validator, so this leaves
  // a deterministic queued-work tail for the completion that closes each
  // synthetic saturation window.  Without the gate, very fast test workers
  // can drain the queue before that completion and correctly refuse to start
  // a trial, making this test timing-dependent.
  std::promise<void> releaseFirst;
  const std::shared_future<void> releaseFirstFuture = releaseFirst.get_future().share();
  const auto firstStarted = std::make_shared<std::atomic_int>(0);
  bool firstReleased = false;
  const auto releaseFirstOnExit = qScopeGuard([&]() {
    if (!firstReleased)
    {
      firstReleased = true;
      releaseFirst.set_value();
    }
  });
  for (int index = 0; index < 48; ++index)
  {
    QCOMPARE(
      scheduler.submit(
        Scheduler::TaskRequest{
          .scopeIndex = 0,
          .queuedDescriptorBytes = 1,
          .needsContentReader = false,
        },
        [firstStarted, releaseFirstFuture](Governor::Permit) {
          if (firstStarted->fetch_add(1, std::memory_order_release) == 0)
          {
            releaseFirstFuture.wait();
          }
        }),
      Scheduler::SubmitOutcome::Accepted);
  }
  QTRY_COMPARE_WITH_TIMEOUT(firstStarted->load(std::memory_order_acquire), 1, 2000);
  firstReleased = true;
  releaseFirst.set_value();
  QVERIFY(scheduler.waitForIdle(5s));

  const Scheduler::DeviceTelemetry device = scheduler.telemetrySnapshot().devices.constFirst();
  QCOMPARE(device.completedMetadataValidations, std::uint64_t{48});
  QCOMPARE(device.metadataValidationLimit, std::uint32_t{2});
  QVERIFY(device.metadataValidationTrialActive);
  QCOMPARE(device.metadataValidationTrialWindows, std::uint32_t{0});
  QVERIFY(device.metadataValidationDecisionReason.contains(
    QStringLiteral("discarding validation window")));
}

void ResourceGovernorTests::schedulerMetadataValidationMostlySaturatedWindowsCanPromote()
{
  Scheduler::Config config;
  config.workerCount = 2;
  config.descriptorLimit = 256;
  config.metadataMetricsForTesting = [](const std::uint64_t evaluation) {
    return Scheduler::Config::MetadataValidationMetrics{
      .throughputPerSecond = evaluation < 3U ? 100U : 112U,
      .p95Nanoseconds = 100U,
      .saturationPermille = 900U,
    };
  };
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:metadata-mostly-saturated"),
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Unknown}})));

  for (int index = 0; index < 64; ++index)
  {
    QCOMPARE(
      scheduler.submit(
        Scheduler::TaskRequest{
          .scopeIndex = 0,
          .queuedDescriptorBytes = 1,
          .needsContentReader = false,
        },
        [](Governor::Permit) { std::this_thread::sleep_for(1ms); }),
      Scheduler::SubmitOutcome::Accepted);
  }
  QVERIFY(scheduler.waitForIdle(5s));

  const Scheduler::DeviceTelemetry device = scheduler.telemetrySnapshot().devices.constFirst();
  QCOMPARE(device.metadataValidationLimit, std::uint32_t{2});
  QCOMPARE(device.metadataValidationBestLimit, std::uint32_t{2});
  QCOMPARE(device.metadataValidationSaturationPermille, std::uint32_t{900});
  QVERIFY(!device.metadataValidationTrialActive);
  QVERIFY(device.metadataValidationDecisionReason.contains(
    QStringLiteral("promoted after two improving windows")));
}

void ResourceGovernorTests::schedulerMetadataValidationSparseWindowsCannotPromote()
{
  Scheduler::Config config;
  config.workerCount = 2;
  config.descriptorLimit = 256;
  config.metadataMetricsForTesting = [](const std::uint64_t) {
    return Scheduler::Config::MetadataValidationMetrics{
      .throughputPerSecond = 100U,
      .p95Nanoseconds = 100U,
    };
  };
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:metadata-sparse"),
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Unknown}})));

  for (int index = 0; index < 64; ++index)
  {
    QCOMPARE(
      scheduler.submit(
        Scheduler::TaskRequest{
          .scopeIndex = 0,
          .queuedDescriptorBytes = 1,
          .needsContentReader = false,
        },
        [](Governor::Permit) {}),
      Scheduler::SubmitOutcome::Accepted);
    QVERIFY(scheduler.waitForIdle(5s));
  }

  const Scheduler::DeviceTelemetry device = scheduler.telemetrySnapshot().devices.constFirst();
  QCOMPARE(device.metadataValidationLimit, std::uint32_t{1});
  QCOMPARE(device.metadataValidationBestLimit, std::uint32_t{1});
  QCOMPARE(device.metadataValidationSaturationPermille, std::uint32_t{0});
  QVERIFY(!device.metadataValidationTrialActive);
  QVERIFY(device.metadataValidationDecisionReason.contains(QStringLiteral("below 85%")));
}

void ResourceGovernorTests::schedulerPathologicalMetadataWindowNeverGrows()
{
  Scheduler::Config config;
  config.workerCount = 16;
  config.descriptorLimit = 128;
  config.metadataMetricsForTesting = [](const std::uint64_t) {
    return Scheduler::Config::MetadataValidationMetrics{
      .throughputPerSecond = 1U,
      .p95Nanoseconds = 6'000'000'000ULL,
      .windowNanoseconds = 60'000'000'000ULL,
    };
  };
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:pathological-metadata"),
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Nvme}})));

  std::promise<void> release;
  const std::shared_future<void> releaseFuture = release.get_future().share();
  std::atomic_int started = 0;
  for (int index = 0; index < 16; ++index)
  {
    QCOMPARE(
      scheduler.submit(
        Scheduler::TaskRequest{
          .scopeIndex = 0,
          .queuedDescriptorBytes = 1,
          .outstandingReadBufferBytes = 0,
          .needsContentReader = false,
        },
        [&started, releaseFuture](Governor::Permit) {
          started.fetch_add(1, std::memory_order_release);
          releaseFuture.wait();
        }),
      Scheduler::SubmitOutcome::Accepted);
  }
  QTRY_COMPARE_WITH_TIMEOUT(started.load(std::memory_order_acquire), 8, 2000);
  release.set_value();
  QVERIFY(scheduler.waitForIdle(5s));

  const Scheduler::DeviceTelemetry device = scheduler.telemetrySnapshot().devices.constFirst();
  QCOMPARE(device.completedMetadataValidations, std::uint64_t{16});
  QCOMPARE(device.metadataValidationLimit, std::uint32_t{8});
  QCOMPARE(device.metadataValidationThroughputPerSecond, std::uint64_t{1});
  QCOMPARE(device.metadataValidationP95Nanoseconds, std::uint64_t{6'000'000'000ULL});
  QVERIFY(device.metadataValidationPathological);
}

void ResourceGovernorTests::schedulerTracksQueuedMetadataPerDevice()
{
  Scheduler::Config config;
  config.workerCount = 1;
  config.descriptorLimit = 32;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:bounded-metadata-queue"),
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Rotational}})));

  std::promise<void> started;
  std::promise<void> release;
  const std::shared_future<void> releaseFuture = release.get_future().share();
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .needsContentReader = false},
      [&started, releaseFuture](Governor::Permit) {
        started.set_value();
        releaseFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(started.get_future().wait_for(2s) == std::future_status::ready);

  for (int index = 0; index < 4; ++index)
  {
    QCOMPARE(
      scheduler.submit(
        Scheduler::TaskRequest{
          .scopeIndex = 0, .queuedDescriptorBytes = 1, .needsContentReader = false},
        [](Governor::Permit) {}),
      Scheduler::SubmitOutcome::Accepted);
  }
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .needsContentReader = false},
      [](Governor::Permit) {}),
    Scheduler::SubmitOutcome::Accepted);
  QCOMPARE(
    scheduler.telemetrySnapshot().devices.constFirst().queuedMetadataValidations,
    std::uint64_t{5});

  release.set_value();
  QVERIFY(scheduler.waitForIdle(5s));
}

void ResourceGovernorTests::schedulerReportsMetadataDispatchBlockerAndClearsAfterNotify()
{
  std::atomic<std::int64_t> fakeNanoseconds = 0;
  Scheduler::Config config;
  config.workerCount = 2;
  config.descriptorLimit = 16;
  config.nowForTesting = [&fakeNanoseconds]() {
    return TestClock::time_point{std::chrono::nanoseconds(
      fakeNanoseconds.load(std::memory_order_acquire))};
  };
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:metadata-dispatch-blocker"),
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Rotational}})));

  std::promise<void> firstStarted;
  const std::shared_future<void> firstStartedFuture = firstStarted.get_future().share();
  std::promise<void> releaseFirst;
  const std::shared_future<void> releaseFirstFuture = releaseFirst.get_future().share();
  std::promise<void> secondStarted;
  const std::shared_future<void> secondStartedFuture = secondStarted.get_future().share();
  std::promise<void> releaseSecond;
  const std::shared_future<void> releaseSecondFuture = releaseSecond.get_future().share();
  bool firstReleased = false;
  bool secondReleased = false;
  const auto cleanup = qScopeGuard([&]() {
    if (!firstReleased)
    {
      firstReleased = true;
      releaseFirst.set_value();
    }
    if (!secondReleased)
    {
      secondReleased = true;
      releaseSecond.set_value();
    }
    scheduler.cancelPending();
    scheduler.close();
  });

  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .needsContentReader = false},
      [&firstStarted, releaseFirstFuture](Governor::Permit) {
        firstStarted.set_value();
        releaseFirstFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(firstStartedFuture.wait_for(2s) == std::future_status::ready);

  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .needsContentReader = false},
      [&secondStarted, releaseSecondFuture](Governor::Permit) {
        secondStarted.set_value();
        releaseSecondFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);

  Scheduler::TelemetrySnapshot blocked;
  QElapsedTimer blockerTimer;
  blockerTimer.start();
  while (blockerTimer.elapsed() < 2000)
  {
    blocked = scheduler.telemetrySnapshot();
    if (
      blocked.devices.size() == 1
      && blocked.devices.constFirst().metadataDispatchBlocker
           != Scheduler::MetadataDispatchBlocker::None)
    {
      break;
    }
    QTest::qWait(1);
  }
  QCOMPARE(blocked.devices.size(), qsizetype{1});
  const Scheduler::DeviceTelemetry blockedDevice = blocked.devices.constFirst();
  QCOMPARE(
    blockedDevice.metadataDispatchBlocker,
    Scheduler::MetadataDispatchBlocker::MetadataValidationLimit);
  QCOMPARE(
    blockedDevice.metadataLastDispatchBlocker,
    Scheduler::MetadataDispatchBlocker::MetadataValidationLimit);
  QCOMPARE(blockedDevice.activeMetadataValidations, std::uint32_t{1});
  QCOMPARE(blockedDevice.queuedMetadataValidations, std::uint64_t{1});
  QVERIFY(blockedDevice.metadataDispatchBlockCount >= std::uint64_t{1});

  // Advance the injected clock only after observing the blocked state so the
  // snapshot proves a real interval rather than merely a transition count.
  fakeNanoseconds.store(5'000'000, std::memory_order_release);
  const Scheduler::MetadataAdmissionSnapshot admission =
    scheduler.metadataAdmissionSnapshot(0);
  QVERIFY(admission.valid);
  QCOMPARE(
    admission.metadataDispatchBlocker,
    Scheduler::MetadataDispatchBlocker::MetadataValidationLimit);
  QVERIFY(admission.metadataDispatchBlockerAgeNanoseconds >= 5'000'000ULL);

  firstReleased = true;
  releaseFirst.set_value();
  QVERIFY(secondStartedFuture.wait_for(2s) == std::future_status::ready);
  secondReleased = true;
  releaseSecond.set_value();
  QVERIFY(scheduler.waitForIdle(2s));

  const Scheduler::TelemetrySnapshot drained = scheduler.telemetrySnapshot();
  QVERIFY(drained.devices.size() == 1);
  const Scheduler::DeviceTelemetry drainedDevice = drained.devices.constFirst();
  QCOMPARE(
    drainedDevice.metadataDispatchBlocker,
    Scheduler::MetadataDispatchBlocker::None);
  QCOMPARE(
    drainedDevice.metadataLastDispatchBlocker,
    Scheduler::MetadataDispatchBlocker::MetadataValidationLimit);
  QVERIFY(drainedDevice.metadataDispatchBlockedNanoseconds >= 5'000'000ULL);
  const Scheduler::MetadataAdmissionSnapshot drainedAdmission =
    scheduler.metadataAdmissionSnapshot(0);
  QVERIFY(drainedAdmission.valid);
  QCOMPARE(
    drainedAdmission.metadataDispatchBlocker,
    Scheduler::MetadataDispatchBlocker::None);
  QCOMPARE(
    drainedAdmission.metadataLastDispatchBlocker,
    Scheduler::MetadataDispatchBlocker::MetadataValidationLimit);
}

void ResourceGovernorTests::schedulerRetainsResourceDispatchBlockerUntilMetadataAdmissionSucceeds()
{
  Scheduler::Config config;
  config.workerCount = 1;
  config.descriptorLimit = 16;
  config.queuedDescriptorBytesLimit = 1024;
  config.governorLimits.globalQueuedMemoryBytes = 1024;
  config.governorLimits.perVolumeOutstandingBytes = 1024;
  Scheduler scheduler(config);
  const QString deviceKey = QStringLiteral("device:metadata-resource-blocker");
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({
      VolumePlan::ResolvedScope{
        .scopeIndex = 0,
        .deviceKey = deviceKey,
        .rootPath = QStringLiteral("D:\\metadata"),
        .volumeClass = Governor::VolumeClass::Nvme},
      VolumePlan::ResolvedScope{
        .scopeIndex = 1,
        .deviceKey = deviceKey,
        .rootPath = QStringLiteral("D:\\maintenance"),
        .volumeClass = Governor::VolumeClass::Nvme},
    })));

  const std::shared_ptr<Governor> governor = scheduler.resourceGovernor();
  QVERIFY(governor != nullptr);
  Governor::AcquireResult external = governor->tryReserveWork(
    Governor::WorkRequest{
      .workload = Governor::WorkloadClass::HashRead,
      .path = QStringLiteral("D:\\metadata\\external.bin"),
      .volumeKey = deviceKey,
      .queuedMemoryBytes = 0,
      .volumeOutstandingBytes = 1023,
      .needsReader = false,
    });
  QCOMPARE(external.outcome, Governor::AcquireOutcome::Acquired);
  QCOMPARE(external.permit.beginWithoutReader(), Governor::AcquireOutcome::Acquired);
  Governor::AcquireResult externalBlocker = governor->tryReserveWork(
    Governor::WorkRequest{
      .workload = Governor::WorkloadClass::HashRead,
      .path = QStringLiteral("D:\\metadata\\external-blocker.bin"),
      .volumeKey = deviceKey,
      .queuedMemoryBytes = 0,
      .volumeOutstandingBytes = 1,
      .needsReader = false,
    });
  QCOMPARE(externalBlocker.outcome, Governor::AcquireOutcome::Acquired);
  QCOMPARE(
    externalBlocker.permit.beginWithoutReader(), Governor::AcquireOutcome::Acquired);

  std::promise<void> firstStarted;
  std::promise<void> releaseFirst;
  const std::shared_future<void> releaseFirstFuture = releaseFirst.get_future().share();
  bool firstReleased = false;
  std::promise<void> blockerObserved;
  std::promise<void> secondAdmissionObserved;
  const std::shared_future<void> secondAdmissionObservedFuture =
    secondAdmissionObserved.get_future().share();
  std::promise<void> releaseSecond;
  const std::shared_future<void> releaseSecondFuture = releaseSecond.get_future().share();
  bool secondReleased = false;
  std::atomic_int observedDuringUnrelatedFailure{-1};
  std::atomic_int observedAfterMetadataDispatch{-1};
  const auto cleanup = qScopeGuard([&]() {
    if (!firstReleased)
    {
      firstReleased = true;
      releaseFirst.set_value();
    }
    if (!secondReleased)
    {
      secondReleased = true;
      releaseSecond.set_value();
    }
    external.permit.release();
    externalBlocker.permit.release();
    scheduler.cancelPending();
    scheduler.close();
  });

  const Scheduler::TaskRequest firstMetadataRequest{
    .scopeIndex = 0,
    .workload = Governor::WorkloadClass::HashRead,
    .descriptorCount = 1,
    .queuedDescriptorBytes = 1,
    .outstandingReadBufferBytes = 0,
    .needsContentReader = false,
  };
  const Scheduler::TaskRequest blockedMetadataRequest{
    .scopeIndex = 0,
    .workload = Governor::WorkloadClass::HashRead,
    .descriptorCount = 1,
    .queuedDescriptorBytes = 1,
    .outstandingReadBufferBytes = 1,
    .needsContentReader = false,
  };
  QCOMPARE(
    scheduler.submit(
      firstMetadataRequest,
      [&firstStarted, releaseFirstFuture](Governor::Permit) {
        firstStarted.set_value();
        releaseFirstFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(firstStarted.get_future().wait_for(2s) == std::future_status::ready);

  QCOMPARE(
    scheduler.submit(
      blockedMetadataRequest,
      [&scheduler, &observedAfterMetadataDispatch, &secondAdmissionObserved,
       releaseSecondFuture](Governor::Permit) {
        const Scheduler::MetadataAdmissionSnapshot snapshot =
          scheduler.metadataAdmissionSnapshot(0);
        observedAfterMetadataDispatch.store(
          static_cast<int>(snapshot.metadataDispatchBlocker), std::memory_order_release);
        secondAdmissionObserved.set_value();
        releaseSecondFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);
  firstReleased = true;
  releaseFirst.set_value();
  Scheduler::MetadataAdmissionSnapshot blocked;
  QElapsedTimer blockerTimer;
  blockerTimer.start();
  while (blockerTimer.elapsed() < 2000)
  {
    blocked = scheduler.metadataAdmissionSnapshot(0);
    if (
      blocked.metadataDispatchBlocker
      == Scheduler::MetadataDispatchBlocker::DeviceAdmissionBudget)
    {
      break;
    }
    QTest::qWait(1);
  }
  QCOMPARE(
    blocked.metadataDispatchBlocker,
    Scheduler::MetadataDispatchBlocker::DeviceAdmissionBudget);
  QCOMPARE(blocked.activeMetadataValidations, std::uint32_t{0});
  QCOMPARE(blocked.queuedMetadataValidations, std::uint64_t{1});

  // The second scope shares the device but is not metadata work. Its failing
  // completion invokes the callback after finishTask() has refreshed the
  // device telemetry, before the worker gets another dispatch attempt. This
  // makes the retention assertion deterministic rather than sampling a
  // transient state between two worker wakeups.
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 1,
        .workload = Governor::WorkloadClass::MaintenanceRead,
        .queuedDescriptorBytes = 1,
        .outstandingReadBufferBytes = 0,
        .needsContentReader = false,
      },
      [](Governor::Permit) { throw std::runtime_error("telemetry regression fixture"); },
      [&scheduler, &observedDuringUnrelatedFailure, &blockerObserved]() {
        const Scheduler::MetadataAdmissionSnapshot snapshot =
          scheduler.metadataAdmissionSnapshot(0);
        observedDuringUnrelatedFailure.store(
          static_cast<int>(snapshot.metadataDispatchBlocker), std::memory_order_release);
        blockerObserved.set_value();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(blockerObserved.get_future().wait_for(2s) == std::future_status::ready);
  QCOMPARE(
    observedDuringUnrelatedFailure.load(std::memory_order_acquire),
    static_cast<int>(Scheduler::MetadataDispatchBlocker::DeviceAdmissionBudget));

  // An external governor reservation does not own the scheduler condition;
  // this tiny scope-1 task is only the explicit wake that lets the queued
  // metadata request retry after the external reservation is released.
  external.permit.release();
  externalBlocker.permit.release();
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 1,
        .workload = Governor::WorkloadClass::MaintenanceRead,
        .queuedDescriptorBytes = 1,
        .outstandingReadBufferBytes = 0,
        .needsContentReader = false,
      },
      [](Governor::Permit) {}),
    Scheduler::SubmitOutcome::Accepted);

  QVERIFY(secondAdmissionObservedFuture.wait_for(2s) == std::future_status::ready);
  QCOMPARE(
    observedAfterMetadataDispatch.load(std::memory_order_acquire),
    static_cast<int>(Scheduler::MetadataDispatchBlocker::None));
  secondReleased = true;
  releaseSecond.set_value();
  QVERIFY(scheduler.waitForIdle(2s));
}

void ResourceGovernorTests::schedulerMetadataQueueSnapshotIsBoundedAndPerDevice()
{
  Scheduler::Config config;
  config.workerCount = 1;
  config.descriptorLimit = 8;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:metadata-queue-snapshot"),
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Rotational}})));

  std::promise<void> started;
  std::promise<void> release;
  const std::shared_future<void> releaseFuture = release.get_future().share();
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .needsContentReader = false},
      [&started, releaseFuture](Governor::Permit) {
        started.set_value();
        releaseFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(started.get_future().wait_for(2s) == std::future_status::ready);

  for (int index = 0; index < 4; ++index)
  {
    QCOMPARE(
      scheduler.submit(
        Scheduler::TaskRequest{
          .scopeIndex = 0, .queuedDescriptorBytes = 1, .needsContentReader = false},
        [](Governor::Permit) {}),
      Scheduler::SubmitOutcome::Accepted);
  }

  const Scheduler::MetadataAdmissionSnapshot bounded = scheduler.metadataAdmissionSnapshot(0);
  QVERIFY(bounded.valid);
  QCOMPARE(bounded.metadataValidationLimit, std::uint32_t{1});
  QCOMPARE(bounded.activeMetadataValidations, std::uint32_t{1});
  QCOMPARE(bounded.queuedMetadataValidations, std::uint64_t{4});
  QCOMPARE(bounded.completedMetadataValidations, std::uint64_t{0});
  QVERIFY(!bounded.metadataValidationPathological);
  QVERIFY(
    bounded.queuedMetadataValidations
    >= std::max<std::uint64_t>(4U, 2ULL * bounded.metadataValidationLimit));
  QVERIFY(!scheduler.metadataAdmissionSnapshot(-1).valid);
  QVERIFY(!scheduler.metadataAdmissionSnapshot(1).valid);

  release.set_value();
  QVERIFY(scheduler.waitForIdle(5s));
  const Scheduler::MetadataAdmissionSnapshot drained = scheduler.metadataAdmissionSnapshot(0);
  QVERIFY(drained.valid);
  QCOMPARE(drained.activeMetadataValidations, std::uint32_t{0});
  QCOMPARE(drained.queuedMetadataValidations, std::uint64_t{0});
  QCOMPARE(drained.completedMetadataValidations, std::uint64_t{5});

  scheduler.close();
  const Scheduler::MetadataAdmissionSnapshot closed = scheduler.metadataAdmissionSnapshot(0);
  QVERIFY(!closed.valid);
}

void ResourceGovernorTests::schedulerMetadataUtilizationAccountsTransitionsWithFakeClock()
{
  std::atomic<std::int64_t> fakeNanoseconds = 0;
  Scheduler::Config config;
  config.workerCount = 1;
  config.descriptorLimit = 8;
  config.nowForTesting = [&fakeNanoseconds]() {
    return TestClock::time_point{std::chrono::nanoseconds(
      fakeNanoseconds.load(std::memory_order_acquire))};
  };
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:metadata-utilization-transitions"),
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Rotational}})));

  std::promise<void> firstStarted;
  const std::shared_future<void> firstStartedFuture = firstStarted.get_future().share();
  std::promise<void> releaseFirst;
  const std::shared_future<void> releaseFirstFuture = releaseFirst.get_future().share();
  std::promise<void> secondStarted;
  const std::shared_future<void> secondStartedFuture = secondStarted.get_future().share();
  std::promise<void> releaseSecond;
  const std::shared_future<void> releaseSecondFuture = releaseSecond.get_future().share();
  bool firstReleased = false;
  bool secondReleased = false;
  const auto releaseTasks = qScopeGuard([&]() {
    if (!firstReleased)
    {
      firstReleased = true;
      releaseFirst.set_value();
    }
    if (!secondReleased)
    {
      secondReleased = true;
      releaseSecond.set_value();
    }
    // Join while the start/release promises and their shared futures are
    // still alive. This keeps an assertion-failure path from letting a
    // worker race destruction of a promise captured by reference.
    scheduler.close();
  });

  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .needsContentReader = false},
      [&firstStarted, releaseFirstFuture](Governor::Permit) {
        firstStarted.set_value();
        releaseFirstFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(firstStartedFuture.wait_for(2s) == std::future_status::ready);

  fakeNanoseconds.store(5'000'000, std::memory_order_release);
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .needsContentReader = false},
      [&secondStarted, releaseSecondFuture](Governor::Permit) {
        secondStarted.set_value();
        releaseSecondFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);

  fakeNanoseconds.store(10'000'000, std::memory_order_release);
  firstReleased = true;
  releaseFirst.set_value();
  QVERIFY(secondStartedFuture.wait_for(2s) == std::future_status::ready);

  fakeNanoseconds.store(20'000'000, std::memory_order_release);
  secondReleased = true;
  releaseSecond.set_value();
  QVERIFY(scheduler.waitForIdle(2s));

  const Scheduler::MetadataUtilizationSnapshot raw = scheduler.metadataUtilizationSnapshot();
  QCOMPARE(raw.workerCount, 1U);
  QCOMPARE(raw.activeMetadataValidations, std::uint64_t{0});
  QCOMPARE(raw.queuedMetadataValidations, std::uint64_t{0});
  QCOMPARE(raw.metadataValidatorBusyNanoseconds, std::uint64_t{20'000'000});
  QCOMPARE(raw.metadataValidatorCapacityNanoseconds, std::uint64_t{20'000'000});
  QCOMPARE(raw.metadataWorkAvailableNanoseconds, std::uint64_t{20'000'000});
  QCOMPARE(raw.devices.size(), qsizetype{1});
  const Scheduler::MetadataUtilizationDeviceSnapshot& device = raw.devices.constFirst();
  QCOMPARE(device.metadataValidatorBusyNanoseconds, std::uint64_t{20'000'000});
  QCOMPARE(device.metadataValidatorCapacityNanoseconds, std::uint64_t{20'000'000});
  QCOMPARE(device.metadataWorkAvailableNanoseconds, std::uint64_t{20'000'000});
  // Only the five-millisecond interval with the second validation queued is
  // demand evidence.  The other fifteen milliseconds were active-only work.
  QCOMPARE(device.metadataQueuedDemandNanoseconds, std::uint64_t{5'000'000});
  QCOMPARE(device.metadataQueuedDemandBusyNanoseconds, std::uint64_t{5'000'000});
  QCOMPARE(device.metadataQueuedDemandCapacityNanoseconds, std::uint64_t{5'000'000});
}

void ResourceGovernorTests::schedulerMetadataQueueDemandExcludesActiveOnlyWork()
{
  std::atomic<std::int64_t> fakeNanoseconds = 0;
  Scheduler::Config config;
  config.workerCount = 1;
  config.descriptorLimit = 8;
  config.nowForTesting = [&fakeNanoseconds]() {
    return TestClock::time_point{std::chrono::nanoseconds(
      fakeNanoseconds.load(std::memory_order_acquire))};
  };
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:metadata-queue-demand-active-only"),
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Rotational}})));

  std::promise<void> started;
  const std::shared_future<void> startedFuture = started.get_future().share();
  std::promise<void> release;
  const std::shared_future<void> releaseFuture = release.get_future().share();
  bool released = false;
  const auto releaseTask = qScopeGuard([&]() {
    if (!released)
    {
      released = true;
      release.set_value();
    }
  });

  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .needsContentReader = false},
      [&started, releaseFuture](Governor::Permit) {
        started.set_value();
        releaseFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(startedFuture.wait_for(2s) == std::future_status::ready);

  fakeNanoseconds.store(20'000'000, std::memory_order_release);
  const Scheduler::MetadataUtilizationSnapshot raw = scheduler.metadataUtilizationSnapshot();
  QVERIFY(!raw.devices.isEmpty());
  const Scheduler::MetadataUtilizationDeviceSnapshot& device = raw.devices.constFirst();
  QCOMPARE(device.metadataWorkAvailableNanoseconds, std::uint64_t{20'000'000});
  QCOMPARE(device.metadataValidatorBusyNanoseconds, std::uint64_t{20'000'000});
  QCOMPARE(device.metadataValidatorCapacityNanoseconds, std::uint64_t{20'000'000});
  QCOMPARE(device.metadataQueuedDemandNanoseconds, std::uint64_t{0});
  QCOMPARE(device.metadataQueuedDemandBusyNanoseconds, std::uint64_t{0});
  QCOMPARE(device.metadataQueuedDemandCapacityNanoseconds, std::uint64_t{0});

  released = true;
  release.set_value();
  QVERIFY(scheduler.waitForIdle(2s));
}

void ResourceGovernorTests::schedulerMetadataUtilizationTracksCancellation()
{
  std::atomic<std::int64_t> fakeNanoseconds = 0;
  Scheduler::Config config;
  config.workerCount = 1;
  config.descriptorLimit = 8;
  config.nowForTesting = [&fakeNanoseconds]() {
    return TestClock::time_point{std::chrono::nanoseconds(
      fakeNanoseconds.load(std::memory_order_acquire))};
  };
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:metadata-utilization-cancel"),
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Rotational}})));

  std::promise<void> started;
  const std::shared_future<void> startedFuture = started.get_future().share();
  std::promise<void> release;
  const std::shared_future<void> releaseFuture = release.get_future().share();
  bool released = false;
  const auto releaseTask = qScopeGuard([&]() {
    if (!released)
    {
      released = true;
      release.set_value();
    }
  });
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .needsContentReader = false},
      [&started, releaseFuture](Governor::Permit) {
        started.set_value();
        releaseFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(startedFuture.wait_for(2s) == std::future_status::ready);

  fakeNanoseconds.store(10'000'000, std::memory_order_release);
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .needsContentReader = false},
      [](Governor::Permit) {}),
    Scheduler::SubmitOutcome::Accepted);
  fakeNanoseconds.store(15'000'000, std::memory_order_release);
  scheduler.cancelPending();
  fakeNanoseconds.store(20'000'000, std::memory_order_release);
  released = true;
  release.set_value();
  QVERIFY(scheduler.waitForIdle(2s));

  const Scheduler::MetadataUtilizationSnapshot raw = scheduler.metadataUtilizationSnapshot();
  QCOMPARE(raw.activeMetadataValidations, std::uint64_t{0});
  QCOMPARE(raw.queuedMetadataValidations, std::uint64_t{0});
  QCOMPARE(raw.metadataValidatorBusyNanoseconds, std::uint64_t{20'000'000});
  QCOMPARE(raw.metadataValidatorCapacityNanoseconds, std::uint64_t{20'000'000});
  QCOMPARE(raw.metadataWorkAvailableNanoseconds, std::uint64_t{20'000'000});
  QVERIFY(!raw.devices.isEmpty());
  const Scheduler::MetadataUtilizationDeviceSnapshot& device = raw.devices.constFirst();
  // The cancelled queued task contributes only the five milliseconds during
  // which it remained queued; the active task's cancellation tail is not
  // demand evidence after that queue drains.
  QCOMPARE(device.metadataQueuedDemandNanoseconds, std::uint64_t{5'000'000});
  QCOMPARE(device.metadataQueuedDemandBusyNanoseconds, std::uint64_t{5'000'000});
  QCOMPARE(device.metadataQueuedDemandCapacityNanoseconds, std::uint64_t{5'000'000});
}

void ResourceGovernorTests::schedulerMetadataUtilizationIgnoresOutOfOrderClockSamples()
{
  std::atomic<std::int64_t> fakeNanoseconds = 0;
  Scheduler::Config config;
  config.workerCount = 1;
  config.descriptorLimit = 8;
  config.nowForTesting = [&fakeNanoseconds]() {
    return TestClock::time_point{std::chrono::nanoseconds(
      fakeNanoseconds.load(std::memory_order_acquire))};
  };
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:metadata-utilization-clock"),
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Rotational}})));

  std::promise<void> started;
  const std::shared_future<void> startedFuture = started.get_future().share();
  std::promise<void> release;
  const std::shared_future<void> releaseFuture = release.get_future().share();
  bool released = false;
  const auto releaseTask = qScopeGuard([&]() {
    if (!released)
    {
      released = true;
      release.set_value();
    }
  });
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .needsContentReader = false},
      [&started, releaseFuture](Governor::Permit) {
        started.set_value();
        releaseFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(startedFuture.wait_for(2s) == std::future_status::ready);

  fakeNanoseconds.store(10'000'000, std::memory_order_release);
  static_cast<void>(scheduler.metadataUtilizationSnapshot());
  // This sample is older than the already-accounted boundary.  It must not
  // rewind the timestamp and cause the final ten milliseconds to be charged
  // twice when the worker completes.
  fakeNanoseconds.store(5'000'000, std::memory_order_release);
  static_cast<void>(scheduler.metadataUtilizationSnapshot());
  fakeNanoseconds.store(20'000'000, std::memory_order_release);
  released = true;
  release.set_value();
  QVERIFY(scheduler.waitForIdle(2s));

  const Scheduler::MetadataUtilizationSnapshot raw = scheduler.metadataUtilizationSnapshot();
  QCOMPARE(raw.metadataValidatorBusyNanoseconds, std::uint64_t{20'000'000});
  QCOMPARE(raw.metadataValidatorCapacityNanoseconds, std::uint64_t{20'000'000});
  QCOMPARE(raw.metadataWorkAvailableNanoseconds, std::uint64_t{20'000'000});
}

void ResourceGovernorTests::schedulerMetadataUtilizationAdjustsForLimitChanges()
{
  std::atomic<std::int64_t> fakeNanoseconds = 0;
  Scheduler::Config config;
  config.workerCount = 1;
  config.descriptorLimit = 128;
  config.nowForTesting = [&fakeNanoseconds]() {
    return TestClock::time_point{std::chrono::nanoseconds(
      fakeNanoseconds.load(std::memory_order_acquire))};
  };
  config.metadataMetricsForTesting = [](const std::uint64_t) {
    return Scheduler::Config::MetadataValidationMetrics{
      .throughputPerSecond = 100U,
      .p95Nanoseconds = 100U,
      .saturatedWindow = true,
    };
  };
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:metadata-utilization-limit"),
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Unknown}})));

  std::promise<void> firstStarted;
  const std::shared_future<void> firstStartedFuture = firstStarted.get_future().share();
  std::promise<void> releaseFirst;
  const std::shared_future<void> releaseFirstFuture = releaseFirst.get_future().share();
  bool firstReleased = false;
  const auto releaseFirstOnExit = qScopeGuard([&]() {
    if (!firstReleased)
    {
      firstReleased = true;
      releaseFirst.set_value();
    }
  });
  std::atomic_int taskIndex = 0;
  for (int index = 0; index < 64; ++index)
  {
    QCOMPARE(
      scheduler.submit(
        Scheduler::TaskRequest{
          .scopeIndex = 0, .queuedDescriptorBytes = 1, .needsContentReader = false},
        [&fakeNanoseconds, &firstStarted, releaseFirstFuture, &taskIndex](Governor::Permit) {
          const int currentIndex = taskIndex.fetch_add(1, std::memory_order_acq_rel);
          if (currentIndex == 0)
          {
            firstStarted.set_value();
            releaseFirstFuture.wait();
          }
          fakeNanoseconds.fetch_add(1'000'000, std::memory_order_acq_rel);
        }),
      Scheduler::SubmitOutcome::Accepted);
  }
  QVERIFY(firstStartedFuture.wait_for(2s) == std::future_status::ready);
  firstReleased = true;
  releaseFirst.set_value();
  QVERIFY(scheduler.waitForIdle(5s));

  const Scheduler::MetadataUtilizationSnapshot raw = scheduler.metadataUtilizationSnapshot();
  QCOMPARE(raw.workerCount, 1U);
  QCOMPARE(raw.activeMetadataValidations, std::uint64_t{0});
  QCOMPARE(raw.queuedMetadataValidations, std::uint64_t{0});
  QCOMPARE(raw.devices.size(), qsizetype{1});
  const Scheduler::MetadataUtilizationDeviceSnapshot& device = raw.devices.constFirst();
  QCOMPARE(device.metadataValidationLimit, std::uint32_t{1});
  QVERIFY(device.metadataQueuedDemandNanoseconds > 0);
  QVERIFY(
    device.metadataQueuedDemandCapacityNanoseconds
    >= device.metadataQueuedDemandBusyNanoseconds);
  // The unknown-volume lane starts with one slot, is promoted to two while
  // queued work remains nonempty, and later rolls back after the unchanged
  // trial window. A capacity integral equal to only one slot would prove
  // that the limit transition was not accounted.
  QVERIFY(device.metadataValidatorCapacityNanoseconds > device.metadataWorkAvailableNanoseconds);
  QVERIFY(raw.metadataValidatorCapacityNanoseconds <= raw.metadataWorkAvailableNanoseconds);
}

void ResourceGovernorTests::schedulerMetadataUtilizationExcludesIdleConfiguredDevices()
{
  std::atomic<std::int64_t> fakeNanoseconds = 0;
  Scheduler::Config config;
  config.workerCount = 4;
  config.descriptorLimit = 32;
  config.nowForTesting = [&fakeNanoseconds]() {
    return TestClock::time_point{std::chrono::nanoseconds(
      fakeNanoseconds.load(std::memory_order_acquire))};
  };
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(VolumePlan::fromResolvedScopes({
    VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:metadata-utilization-active"),
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Rotational},
    VolumePlan::ResolvedScope{
      .scopeIndex = 1,
      .deviceKey = QStringLiteral("device:metadata-utilization-idle-one"),
      .rootPath = QStringLiteral("E:\\"),
      .volumeClass = Governor::VolumeClass::Unknown},
    VolumePlan::ResolvedScope{
      .scopeIndex = 2,
      .deviceKey = QStringLiteral("device:metadata-utilization-idle-two"),
      .rootPath = QStringLiteral("F:\\"),
      .volumeClass = Governor::VolumeClass::Unknown},
  })));

  std::promise<void> firstStarted;
  const std::shared_future<void> firstStartedFuture = firstStarted.get_future().share();
  std::promise<void> releaseFirst;
  const std::shared_future<void> releaseFirstFuture = releaseFirst.get_future().share();
  std::promise<void> secondStarted;
  const std::shared_future<void> secondStartedFuture = secondStarted.get_future().share();
  std::promise<void> releaseSecond;
  const std::shared_future<void> releaseSecondFuture = releaseSecond.get_future().share();
  bool firstReleased = false;
  bool secondReleased = false;
  const auto releaseTasks = qScopeGuard([&]() {
    if (!firstReleased)
    {
      firstReleased = true;
      releaseFirst.set_value();
    }
    if (!secondReleased)
    {
      secondReleased = true;
      releaseSecond.set_value();
    }
    // Assertion failure also returns through this guard. Join callbacks
    // before their referenced promises/futures are destroyed below us.
    scheduler.close();
  });

  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .needsContentReader = false},
      [&firstStarted, releaseFirstFuture](Governor::Permit) {
        firstStarted.set_value();
        releaseFirstFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(firstStartedFuture.wait_for(2s) == std::future_status::ready);

  fakeNanoseconds.store(10'000'000, std::memory_order_release);
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .needsContentReader = false},
      [&secondStarted, releaseSecondFuture](Governor::Permit) {
        secondStarted.set_value();
        releaseSecondFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QTRY_COMPARE_WITH_TIMEOUT(
    scheduler.metadataAdmissionSnapshot(0).queuedMetadataValidations,
    std::uint64_t{1},
    2'000);

  fakeNanoseconds.store(20'000'000, std::memory_order_release);
  const Scheduler::MetadataUtilizationSnapshot activeAndQueued =
    scheduler.metadataUtilizationSnapshot();
  QCOMPARE(activeAndQueued.workerCount, 4U);
  QCOMPARE(activeAndQueued.devices.size(), qsizetype{3});
  QCOMPARE(activeAndQueued.activeMetadataValidations, std::uint64_t{1});
  QCOMPARE(activeAndQueued.queuedMetadataValidations, std::uint64_t{1});
  // Only the active/queued rotational device contributes one configured
  // validator slot. The two configured-but-idle devices must not dilute the
  // global conditional denominator with their unused limits.
  QCOMPARE(
    activeAndQueued.metadataValidatorBusyNanoseconds,
    std::uint64_t{20'000'000});
  QCOMPARE(
    activeAndQueued.metadataValidatorCapacityNanoseconds,
    std::uint64_t{20'000'000});
  QCOMPARE(
    activeAndQueued.metadataWorkAvailableNanoseconds,
    std::uint64_t{20'000'000});
  const Scheduler::MetadataUtilizationDeviceSnapshot& activeDevice =
    activeAndQueued.devices.at(0);
  QCOMPARE(activeDevice.slot, qsizetype{0});
  QCOMPARE(activeDevice.metadataValidationLimit, std::uint32_t{1});
  QCOMPARE(
    activeDevice.metadataValidatorCapacityNanoseconds,
    std::uint64_t{20'000'000});
  QCOMPARE(activeDevice.metadataWorkAvailableNanoseconds, std::uint64_t{20'000'000});
  for (qsizetype index = 1; index < activeAndQueued.devices.size(); ++index)
  {
    const Scheduler::MetadataUtilizationDeviceSnapshot& idleDevice =
      activeAndQueued.devices.at(index);
    QCOMPARE(idleDevice.metadataValidatorBusyNanoseconds, std::uint64_t{0});
    QCOMPARE(idleDevice.metadataValidatorCapacityNanoseconds, std::uint64_t{0});
    QCOMPARE(idleDevice.metadataWorkAvailableNanoseconds, std::uint64_t{0});
  }

  fakeNanoseconds.store(30'000'000, std::memory_order_release);
  firstReleased = true;
  releaseFirst.set_value();
  QVERIFY(secondStartedFuture.wait_for(2s) == std::future_status::ready);

  fakeNanoseconds.store(40'000'000, std::memory_order_release);
  secondReleased = true;
  releaseSecond.set_value();
  QVERIFY(scheduler.waitForIdle(2s));

  fakeNanoseconds.store(50'000'000, std::memory_order_release);
  const Scheduler::MetadataUtilizationSnapshot drained =
    scheduler.metadataUtilizationSnapshot();
  QCOMPARE(drained.activeMetadataValidations, std::uint64_t{0});
  QCOMPARE(drained.queuedMetadataValidations, std::uint64_t{0});
  QCOMPARE(drained.metadataValidatorBusyNanoseconds, std::uint64_t{40'000'000});
  QCOMPARE(drained.metadataValidatorCapacityNanoseconds, std::uint64_t{40'000'000});
  QCOMPARE(drained.metadataWorkAvailableNanoseconds, std::uint64_t{40'000'000});
  for (qsizetype index = 1; index < drained.devices.size(); ++index)
  {
    const Scheduler::MetadataUtilizationDeviceSnapshot& idleDevice =
      drained.devices.at(index);
    QCOMPARE(idleDevice.metadataValidatorBusyNanoseconds, std::uint64_t{0});
    QCOMPARE(idleDevice.metadataValidatorCapacityNanoseconds, std::uint64_t{0});
    QCOMPARE(idleDevice.metadataWorkAvailableNanoseconds, std::uint64_t{0});
  }
}

void ResourceGovernorTests::schedulerReadSampleBytesAreLightweightAndResetForConfiguration()
{
  Scheduler::Config config;
  config.workerCount = 1;
  config.descriptorLimit = 8;
  Scheduler scheduler(config);
  const QString deviceKey = QStringLiteral("device:scheduler-read-byte-counter");
  const auto plan = VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
    .scopeIndex = 0,
    .deviceKey = deviceKey,
    .rootPath = QStringLiteral("D:\\"),
    .volumeClass = Governor::VolumeClass::Unknown}});
  QVERIFY(scheduler.configure(plan));

  const TestClock::time_point origin = TestClock::time_point{} + 1s;
  QCOMPARE(
    scheduler.metadataUtilizationSnapshot().sampledReadBytes, std::uint64_t{0});

  scheduler.recordReadSample(deviceKey, nativeReadSample(1024ULL, origin, 1ms));
  scheduler.recordReadSample(
    deviceKey, nativeReadSample(2048ULL, origin + 1ms, 1ms));
  // These accepted samples occur before the governor's diagnostic cadence
  // boundary, so the lightweight counter must still include them.
  QCOMPARE(
    scheduler.metadataUtilizationSnapshot().sampledReadBytes, std::uint64_t{3072});

  // Invalid intervals and unknown devices are rejected by the governor and
  // must not make the scheduler's accepted-byte total appear to advance.
  scheduler.recordReadSample(
    deviceKey,
    Governor::NativeReadSample{
      .bytesRead = 4096ULL, .startedAt = origin + 3ms, .completedAt = origin + 3ms});
  scheduler.recordReadSample(
    QStringLiteral("device:not-registered"), nativeReadSample(8192ULL, origin, 1ms));
  QCOMPARE(
    scheduler.metadataUtilizationSnapshot().sampledReadBytes, std::uint64_t{3072});

  // Reconfiguration starts a new scheduler/scan telemetry epoch.  The
  // cumulative accepted-byte counter must not leak samples from the prior
  // operation into that epoch.
  QVERIFY(scheduler.configure(VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
    .scopeIndex = 0,
    .deviceKey = deviceKey,
    .rootPath = QStringLiteral("D:\\"),
    .volumeClass = Governor::VolumeClass::Unknown}})));
  QCOMPARE(
    scheduler.metadataUtilizationSnapshot().sampledReadBytes, std::uint64_t{0});
}

void ResourceGovernorTests::schedulerKeepsFastDeviceRunnable()
{
  Scheduler::Config config;
  config.hardwareConcurrency = 4;
  config.workerCount = 2;
  config.descriptorLimit = 16;
  config.governorLimits.rotationalReaders = 1;
  config.governorLimits.nvmeReaders = 1;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({
      VolumePlan::ResolvedScope{
        .scopeIndex = 0,
        .deviceKey = QStringLiteral("device:slow"),
        .rootPath = QStringLiteral("D:\\"),
        .volumeClass = Governor::VolumeClass::Rotational},
      VolumePlan::ResolvedScope{
        .scopeIndex = 1,
        .deviceKey = QStringLiteral("device:fast"),
        .rootPath = QStringLiteral("E:\\"),
        .volumeClass = Governor::VolumeClass::Nvme},
    })));

  std::promise<void> slowStarted;
  std::promise<void> releaseSlow;
  const std::shared_future<void> releaseFuture = releaseSlow.get_future().share();
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 64, .outstandingReadBufferBytes = 64},
      [&slowStarted, releaseFuture](Governor::Permit) {
        slowStarted.set_value();
        releaseFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);

  const bool firstStarted = slowStarted.get_future().wait_for(2s) == std::future_status::ready;
  std::promise<void> secondSlowRan;
  std::promise<void> fastRan;
  Scheduler::SubmitOutcome secondOutcome = Scheduler::SubmitOutcome::NotConfigured;
  Scheduler::SubmitOutcome fastOutcome = Scheduler::SubmitOutcome::NotConfigured;
  bool fastRanBeforeRelease = false;
  bool secondSlowStayedQueued = false;
  if (firstStarted)
  {
    secondOutcome = scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 64, .outstandingReadBufferBytes = 64},
      [&secondSlowRan](Governor::Permit) { secondSlowRan.set_value(); });
    fastOutcome = scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 1, .queuedDescriptorBytes = 64, .outstandingReadBufferBytes = 64},
      [&fastRan](Governor::Permit) { fastRan.set_value(); });
    fastRanBeforeRelease = fastRan.get_future().wait_for(1s) == std::future_status::ready;
    secondSlowStayedQueued =
      secondSlowRan.get_future().wait_for(0ms) == std::future_status::timeout;
  }
  releaseSlow.set_value();
  const bool becameIdle = scheduler.waitForIdle(2s);
  scheduler.close();

  QVERIFY(firstStarted);
  QCOMPARE(secondOutcome, Scheduler::SubmitOutcome::Accepted);
  QCOMPARE(fastOutcome, Scheduler::SubmitOutcome::Accepted);
  QVERIFY(fastRanBeforeRelease);
  QVERIFY(secondSlowStayedQueued);
  QVERIFY(becameIdle);
}

void ResourceGovernorTests::schedulerWeightsFastDevicesWithoutStarvingSlowDevices()
{
  Scheduler::Config config;
  config.hardwareConcurrency = 2;
  config.workerCount = 1;
  config.descriptorLimit = 128;
  config.governorLimits.nvmeReaders = 4;
  config.governorLimits.rotationalReaders = 1;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({
      VolumePlan::ResolvedScope{
        .scopeIndex = 0,
        .deviceKey = QStringLiteral("device:weighted-nvme"),
        .rootPath = QStringLiteral("C:\\fast"),
        .volumeClass = Governor::VolumeClass::Nvme},
      VolumePlan::ResolvedScope{
        .scopeIndex = 1,
        .deviceKey = QStringLiteral("device:weighted-rotational"),
        .rootPath = QStringLiteral("D:\\slow"),
        .volumeClass = Governor::VolumeClass::Rotational},
    })));

  // Hold the only worker until both device queues are complete. Dispatch is
  // then deterministic and measures the scheduler policy rather than producer
  // timing.
  std::promise<void> sentinelStarted;
  std::promise<void> releaseSentinel;
  const std::shared_future<void> releaseFuture = releaseSentinel.get_future().share();
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [&sentinelStarted, releaseFuture](Governor::Permit) {
        sentinelStarted.set_value();
        releaseFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(sentinelStarted.get_future().wait_for(2s) == std::future_status::ready);

  std::mutex orderMutex;
  QVector<int> order;
  order.reserve(100);
  for (int index = 0; index < 80; ++index)
  {
    QCOMPARE(
      scheduler.submit(
        Scheduler::TaskRequest{
          .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
        [&orderMutex, &order](Governor::Permit) {
          const std::lock_guard lock(orderMutex);
          order.push_back(0);
        }),
      Scheduler::SubmitOutcome::Accepted);
  }
  for (int index = 0; index < 20; ++index)
  {
    QCOMPARE(
      scheduler.submit(
        Scheduler::TaskRequest{
          .scopeIndex = 1, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
        [&orderMutex, &order](Governor::Permit) {
          const std::lock_guard lock(orderMutex);
          order.push_back(1);
        }),
      Scheduler::SubmitOutcome::Accepted);
  }

  releaseSentinel.set_value();
  QVERIFY(scheduler.waitForIdle(2s));
  const Scheduler::TelemetrySnapshot telemetry = scheduler.telemetrySnapshot();
  scheduler.close();

  QCOMPARE(order.size(), qsizetype{100});
  QCOMPARE(std::count(order.cbegin(), order.cbegin() + 50, 0), qsizetype{40});
  QCOMPARE(std::count(order.cbegin(), order.cbegin() + 50, 1), qsizetype{10});

  // A ready one-reader device receives one dispatch in every five-device
  // weighted round. This is the bounded-aging/non-starvation guarantee for a
  // continuously runnable slow device, not merely an eventual-drain check.
  qsizetype previousSlow = -1;
  for (qsizetype index = 0; index < 50; ++index)
  {
    if (order.at(index) != 1)
    {
      continue;
    }
    if (previousSlow >= 0)
    {
      QVERIFY(index - previousSlow <= 5);
    }
    previousSlow = index;
  }
  QVERIFY(previousSlow >= 0);
  QVERIFY(previousSlow < 50);
  QCOMPARE(telemetry.completedTasks, std::uint64_t{101});
  QCOMPARE(telemetry.queuedTasks, std::uint64_t{0});
  QCOMPARE(telemetry.activeTasks, std::uint64_t{0});
}

void ResourceGovernorTests::schedulerAgeOverrideBoundsExtremeWeightedStarvation()
{
  Scheduler::Config config;
  config.hardwareConcurrency = 2;
  config.workerCount = 1;
  config.descriptorLimit = 16;
  Scheduler scheduler(config);
  const QString fastKey = QStringLiteral("device:age-fast");
  const QString slowKey = QStringLiteral("device:age-slow");
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({
      VolumePlan::ResolvedScope{
        .scopeIndex = 0,
        .deviceKey = fastKey,
        .rootPath = QStringLiteral("C:\\fast"),
        .volumeClass = Governor::VolumeClass::Nvme},
      VolumePlan::ResolvedScope{
        .scopeIndex = 1,
        .deviceKey = slowKey,
        .rootPath = QStringLiteral("D:\\slow"),
        .volumeClass = Governor::VolumeClass::Rotational},
    })));
  QVERIFY(scheduler.resourceGovernor()->setVolumeReaderLimit(fastKey, 1000));

  std::promise<void> sentinelStarted;
  std::promise<void> releaseSentinel;
  const std::shared_future<void> releaseFuture = releaseSentinel.get_future().share();
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [&sentinelStarted, releaseFuture](Governor::Permit) {
        sentinelStarted.set_value();
        releaseFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(sentinelStarted.get_future().wait_for(2s) == std::future_status::ready);

  std::mutex orderMutex;
  QVector<int> order;
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 1, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [&orderMutex, &order](Governor::Permit) {
        const std::lock_guard lock(orderMutex);
        order.push_back(1);
      }),
    Scheduler::SubmitOutcome::Accepted);

  std::uint64_t fastDispatches = 0;
  QCOMPARE(
    scheduler.submitResumable(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [&orderMutex, &order, &fastDispatches](Governor::Permit) {
        {
          const std::lock_guard lock(orderMutex);
          order.push_back(0);
        }
        ++fastDispatches;
        return fastDispatches <= Scheduler::MaximumDispatchAge * 2
                 ? Scheduler::TaskDisposition::Yield
                 : Scheduler::TaskDisposition::Complete;
      }),
    Scheduler::SubmitOutcome::Accepted);

  releaseSentinel.set_value();
  QVERIFY(scheduler.waitForIdle(5s));
  const Scheduler::TelemetrySnapshot telemetry = scheduler.telemetrySnapshot();
  scheduler.close();

  const auto slow = std::find(order.cbegin(), order.cend(), 1);
  QVERIFY(slow != order.cend());
  const qsizetype slowDispatchIndex = std::distance(order.cbegin(), slow);
  QVERIFY(slowDispatchIndex <= static_cast<qsizetype>(Scheduler::MaximumDispatchAge));
  QVERIFY(fastDispatches > Scheduler::MaximumDispatchAge);
  QCOMPARE(telemetry.completedTasks, std::uint64_t{3});
}

void ResourceGovernorTests::schedulerWorkersUseBelowNormalThreadPriorityOnly()
{
#ifdef Q_OS_WIN
  Scheduler::Config config;
  config.hardwareConcurrency = 4;
  config.workerCount = 2;
  config.descriptorLimit = 8;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({
      VolumePlan::ResolvedScope{
        .scopeIndex = 0,
        .deviceKey = QStringLiteral("device:priority-a"),
        .volumeClass = Governor::VolumeClass::Rotational},
      VolumePlan::ResolvedScope{
        .scopeIndex = 1,
        .deviceKey = QStringLiteral("device:priority-b"),
        .volumeClass = Governor::VolumeClass::Rotational},
    })));

  struct Observation final
  {
    DWORD threadId = 0;
    int priority = THREAD_PRIORITY_ERROR_RETURN;
  };
  std::mutex observationMutex;
  std::vector<Observation> observations;
  std::atomic<int> started{0};
  std::promise<void> bothStarted;
  std::promise<void> releaseWorkers;
  const std::shared_future<void> releaseFuture = releaseWorkers.get_future().share();
  const auto task = [&](Governor::Permit) {
    Observation observation;
    observation.threadId = ::GetCurrentThreadId();
    observation.priority = ::GetThreadPriority(::GetCurrentThread());
    {
      const std::lock_guard lock(observationMutex);
      observations.push_back(observation);
    }
    if (started.fetch_add(1) + 1 == 2)
    {
      bothStarted.set_value();
    }
    releaseFuture.wait();
  };

  const DWORD processPriorityBefore = ::GetPriorityClass(::GetCurrentProcess());
  QVERIFY(processPriorityBefore != 0U);
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      task),
    Scheduler::SubmitOutcome::Accepted);
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 1, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      task),
    Scheduler::SubmitOutcome::Accepted);

  const bool concurrent = bothStarted.get_future().wait_for(2s) == std::future_status::ready;
  const DWORD processPriorityDuring = ::GetPriorityClass(::GetCurrentProcess());
  releaseWorkers.set_value();
  const bool idle = scheduler.waitForIdle(2s);
  scheduler.close();
  const DWORD processPriorityAfter = ::GetPriorityClass(::GetCurrentProcess());

  QVERIFY(concurrent);
  QVERIFY(idle);
  QCOMPARE(processPriorityDuring, processPriorityBefore);
  QCOMPARE(processPriorityAfter, processPriorityBefore);
  QCOMPARE(observations.size(), std::size_t{2});
  QVERIFY(observations.at(0).threadId != observations.at(1).threadId);
  for (const Observation& observation : observations)
  {
    QVERIFY(observation.priority != THREAD_PRIORITY_ERROR_RETURN);
    QCOMPARE(observation.priority, THREAD_PRIORITY_BELOW_NORMAL);
  }
#else
  QSKIP("Windows below-normal thread priority is Windows-only.");
#endif
}

void ResourceGovernorTests::schedulerBoundsQueuedDescriptorsAndBytes()
{
  Scheduler::Config config;
  config.hardwareConcurrency = 2;
  config.workerCount = 1;
  config.descriptorLimit = 3;
  config.queuedDescriptorBytesLimit = 1026;
  config.governorLimits.globalQueuedMemoryBytes = 1026;
  config.governorLimits.rotationalReaders = 1;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:bounded"),
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Rotational,
    }})));

  std::promise<void> activeStarted;
  std::promise<void> releaseActive;
  const std::shared_future<void> releaseFuture = releaseActive.get_future().share();
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [&activeStarted, releaseFuture](Governor::Permit) {
        activeStarted.set_value();
        releaseFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);

  const bool active = activeStarted.get_future().wait_for(2s) == std::future_status::ready;
  Scheduler::SubmitOutcome firstQueued = Scheduler::SubmitOutcome::NotConfigured;
  Scheduler::SubmitOutcome secondQueued = Scheduler::SubmitOutcome::NotConfigured;
  Scheduler::SubmitOutcome rejected = Scheduler::SubmitOutcome::NotConfigured;
  Scheduler::TelemetrySnapshot bounded;
  if (active)
  {
    firstQueued = scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 512, .outstandingReadBufferBytes = 1},
      [](Governor::Permit) {});
    secondQueued = scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 512, .outstandingReadBufferBytes = 1},
      [](Governor::Permit) {});
    rejected = scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [](Governor::Permit) {});
    bounded = scheduler.telemetrySnapshot();
  }
  releaseActive.set_value();
  const bool becameIdle = scheduler.waitForIdle(2s);
  scheduler.close();

  QVERIFY(active);
  QCOMPARE(firstQueued, Scheduler::SubmitOutcome::Accepted);
  QCOMPARE(secondQueued, Scheduler::SubmitOutcome::Accepted);
  QCOMPARE(rejected, Scheduler::SubmitOutcome::QueueFull);
  QCOMPARE(bounded.queuedTasks, std::uint64_t{2});
  QCOMPARE(bounded.queuedDescriptorBytes, std::uint64_t{1024});
  QVERIFY(bounded.rejectedTasks >= 1U);
  QVERIFY(becameIdle);
}

void ResourceGovernorTests::schedulerDescriptorLimitIncludesActiveTasks()
{
  Scheduler::Config config;
  config.workerCount = 1;
  config.descriptorLimit = 2;
  config.queuedDescriptorBytesLimit = 4096;
  config.governorLimits.globalQueuedMemoryBytes = 4096;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:descriptor-total"),
      .rootPath = QStringLiteral("C:\\"),
      .volumeClass = Governor::VolumeClass::Rotational}})));

  std::promise<void> started;
  std::promise<void> release;
  const std::shared_future<void> releaseFuture = release.get_future().share();
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [&started, releaseFuture](Governor::Permit) {
        started.set_value();
        releaseFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(started.get_future().wait_for(2s) == std::future_status::ready);
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [](Governor::Permit) {}),
    Scheduler::SubmitOutcome::Accepted);
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [](Governor::Permit) {}),
    Scheduler::SubmitOutcome::QueueFull);
  const Scheduler::TelemetrySnapshot bounded = scheduler.telemetrySnapshot();
  QCOMPARE(bounded.activeTasks + bounded.queuedTasks, std::uint64_t{2});
  release.set_value();
  scheduler.waitForIdle();
}

void ResourceGovernorTests::schedulerMemoryAdmissionIncludesActiveReadBuffers()
{
  Scheduler::Config config;
  config.workerCount = 1;
  config.descriptorLimit = 8;
  config.queuedDescriptorBytesLimit = 1024;
  config.governorLimits.globalQueuedMemoryBytes = 1024;
  config.governorLimits.perVolumeOutstandingBytes = 1024;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:combined-memory"),
      .rootPath = QStringLiteral("C:\\"),
      .volumeClass = Governor::VolumeClass::Rotational}})));

  std::promise<void> started;
  std::promise<void> release;
  const std::shared_future<void> releaseFuture = release.get_future().share();
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 128, .outstandingReadBufferBytes = 640},
      [&started, releaseFuture](Governor::Permit) {
        started.set_value();
        releaseFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(started.get_future().wait_for(2s) == std::future_status::ready);
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 256, .outstandingReadBufferBytes = 1},
      [](Governor::Permit) {}),
    Scheduler::SubmitOutcome::Accepted);
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [](Governor::Permit) {}),
    Scheduler::SubmitOutcome::QueueFull);
  const Scheduler::TelemetrySnapshot bounded = scheduler.telemetrySnapshot();
  QCOMPARE(bounded.admittedMemoryBytes, std::uint64_t{1024});
  QCOMPARE(bounded.queuedDescriptorBytes, std::uint64_t{256});
  QCOMPARE(bounded.activeDescriptorBytes, std::uint64_t{128});
  QCOMPARE(bounded.activeOutstandingReadBufferBytes, std::uint64_t{640});
  QVERIFY(bounded.admittedMemoryBytes <= config.governorLimits.globalQueuedMemoryBytes);
  release.set_value();
  scheduler.waitForIdle();
}

void ResourceGovernorTests::schedulerPerDeviceAdmissionIncludesQueuedDescriptorsAndActiveBuffers()
{
  Scheduler::Config config;
  config.workerCount = 1;
  config.descriptorLimit = 8;
  config.queuedDescriptorBytesLimit = 4096;
  config.governorLimits.globalQueuedMemoryBytes = 4096;
  config.governorLimits.perVolumeOutstandingBytes = 1024;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes(
      {VolumePlan::ResolvedScope{
         .scopeIndex = 0,
         .deviceKey = QStringLiteral("device:combined-a"),
         .rootPath = QStringLiteral("C:\\"),
         .volumeClass = Governor::VolumeClass::Rotational},
       VolumePlan::ResolvedScope{
         .scopeIndex = 1,
         .deviceKey = QStringLiteral("device:combined-b"),
         .rootPath = QStringLiteral("D:\\"),
         .volumeClass = Governor::VolumeClass::Rotational}})));

  std::promise<void> started;
  std::promise<void> release;
  const std::shared_future<void> releaseFuture = release.get_future().share();
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 128, .outstandingReadBufferBytes = 640},
      [&started, releaseFuture](Governor::Permit) {
        started.set_value();
        releaseFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(started.get_future().wait_for(2s) == std::future_status::ready);

  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 256, .outstandingReadBufferBytes = 1},
      [](Governor::Permit) {}),
    Scheduler::SubmitOutcome::Accepted);
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [](Governor::Permit) {}),
    Scheduler::SubmitOutcome::QueueFull);
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 1, .queuedDescriptorBytes = 512, .outstandingReadBufferBytes = 1},
      [](Governor::Permit) {}),
    Scheduler::SubmitOutcome::Accepted);

  const Scheduler::TelemetrySnapshot bounded = scheduler.telemetrySnapshot();
  QCOMPARE(bounded.admittedMemoryBytes, std::uint64_t{1536});
  QCOMPARE(bounded.queuedDescriptorBytes, std::uint64_t{768});
  QCOMPARE(bounded.activeDescriptorBytes, std::uint64_t{128});
  QCOMPARE(bounded.activeOutstandingReadBufferBytes, std::uint64_t{640});
  QVERIFY(bounded.admittedMemoryBytes <= config.governorLimits.globalQueuedMemoryBytes);
  QCOMPARE(bounded.devices.size(), 2);
  QCOMPARE(bounded.devices.at(0).admittedMemoryBytes, std::uint64_t{1024});
  QCOMPARE(bounded.devices.at(0).queuedDescriptorBytes, std::uint64_t{256});
  QCOMPARE(bounded.devices.at(0).activeDescriptorBytes, std::uint64_t{128});
  QCOMPARE(bounded.devices.at(0).activeOutstandingReadBufferBytes, std::uint64_t{640});
  QCOMPARE(bounded.devices.at(1).admittedMemoryBytes, std::uint64_t{512});
  release.set_value();
  scheduler.waitForIdle();
}

void ResourceGovernorTests::schedulerExternalDescriptorsShareTaskCountAndMemoryAdmission()
{
  Scheduler::Config config;
  config.workerCount = 1;
  config.descriptorLimit = 4;
  config.queuedDescriptorBytesLimit = 1024;
  config.governorLimits.globalQueuedMemoryBytes = 1024;
  config.governorLimits.perVolumeOutstandingBytes = 1024;
  config.governorLimits.rotationalReaders = 1;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:external-shared"),
      .rootPath = QStringLiteral("C:\\scope"),
      .volumeClass = Governor::VolumeClass::Rotational}})));

  Scheduler::DescriptorAcquireResult external = scheduler.tryReserveDescriptors(
    Scheduler::DescriptorRequest{
      .scopeIndex = 0, .descriptorCount = 2, .queuedDescriptorBytes = 600});
  QCOMPARE(external.outcome, Scheduler::DescriptorAcquireOutcome::Acquired);
  QVERIFY(external.lease);

  std::promise<void> started;
  std::promise<void> release;
  const std::shared_future<void> releaseFuture = release.get_future().share();
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0,
        .descriptorCount = 2,
        .queuedDescriptorBytes = 400,
        .outstandingReadBufferBytes = 0},
      [&started, releaseFuture](Governor::Permit) {
        started.set_value();
        releaseFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(started.get_future().wait_for(2s) == std::future_status::ready);

  QCOMPARE(
    scheduler
      .tryReserveDescriptors(
        Scheduler::DescriptorRequest{
          .scopeIndex = 0, .descriptorCount = 1, .queuedDescriptorBytes = 1})
      .outcome,
    Scheduler::DescriptorAcquireOutcome::WouldBlock);
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0,
        .descriptorCount = 1,
        .queuedDescriptorBytes = 1,
        .outstandingReadBufferBytes = 0},
      [](Governor::Permit) {}),
    Scheduler::SubmitOutcome::QueueFull);

  const Scheduler::TelemetrySnapshot bounded = scheduler.telemetrySnapshot();
  QCOMPARE(bounded.descriptorLimit, std::size_t{4});
  QCOMPARE(bounded.admittedDescriptorCount, std::uint64_t{4});
  QCOMPARE(bounded.externalDescriptorCount, std::uint64_t{2});
  QCOMPARE(bounded.externalDescriptorBytes, std::uint64_t{600});
  QCOMPARE(bounded.activeDescriptorBytes, std::uint64_t{400});
  QCOMPARE(bounded.admittedMemoryBytes, std::uint64_t{1000});
  QCOMPARE(bounded.devices.size(), 1);
  QCOMPARE(bounded.devices.constFirst().admittedDescriptorCount, std::uint64_t{4});
  QCOMPARE(bounded.devices.constFirst().externalDescriptorBytes, std::uint64_t{600});

  release.set_value();
  QVERIFY(scheduler.waitForIdle(2s));
  const Scheduler::TelemetrySnapshot taskReleased = scheduler.telemetrySnapshot();
  QCOMPARE(taskReleased.admittedDescriptorCount, std::uint64_t{2});
  QCOMPARE(taskReleased.admittedMemoryBytes, std::uint64_t{600});

  external.lease.release();
  const Scheduler::TelemetrySnapshot fullyReleased = scheduler.telemetrySnapshot();
  QCOMPARE(fullyReleased.admittedDescriptorCount, std::uint64_t{0});
  QCOMPARE(fullyReleased.admittedMemoryBytes, std::uint64_t{0});
}

void ResourceGovernorTests::schedulerDescriptorLeaseSplitIsCounterNeutral()
{
  Scheduler::Config config;
  config.workerCount = 1;
  config.descriptorLimit = 4;
  config.queuedDescriptorBytesLimit = 1024;
  config.governorLimits.globalQueuedMemoryBytes = 1024;
  config.governorLimits.perVolumeOutstandingBytes = 1024;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:descriptor-split"),
      .rootPath = QStringLiteral("C:\\scope"),
      .volumeClass = Governor::VolumeClass::Rotational}})));

  Scheduler::DescriptorAcquireResult combined = scheduler.tryReserveDescriptors(
    Scheduler::DescriptorRequest{
      .scopeIndex = 0, .descriptorCount = 2, .queuedDescriptorBytes = 900});
  QCOMPARE(combined.outcome, Scheduler::DescriptorAcquireOutcome::Acquired);
  Scheduler::DescriptorLease split = combined.lease.splitOff(1, 600);
  QVERIFY(split);
  QVERIFY(combined.lease);
  QCOMPARE(split.descriptorCount(), std::size_t{1});
  QCOMPARE(split.queuedDescriptorBytes(), std::uint64_t{600});
  QCOMPARE(combined.lease.descriptorCount(), std::size_t{1});
  QCOMPARE(combined.lease.queuedDescriptorBytes(), std::uint64_t{300});

  const Scheduler::TelemetrySnapshot unchanged = scheduler.telemetrySnapshot();
  QCOMPARE(unchanged.externalDescriptorCount, std::uint64_t{2});
  QCOMPARE(unchanged.externalDescriptorBytes, std::uint64_t{900});
  QVERIFY(!combined.lease.splitOff(1, 300));
  QCOMPARE(combined.lease.descriptorCount(), std::size_t{1});
  QCOMPARE(combined.lease.queuedDescriptorBytes(), std::uint64_t{300});

  combined.lease.release();
  const Scheduler::TelemetrySnapshot oneOwner = scheduler.telemetrySnapshot();
  QCOMPARE(oneOwner.externalDescriptorCount, std::uint64_t{1});
  QCOMPARE(oneOwner.externalDescriptorBytes, std::uint64_t{600});
  split.release();
  QCOMPARE(scheduler.telemetrySnapshot().admittedMemoryBytes, std::uint64_t{0});
}

void ResourceGovernorTests::
  schedulerAtomicDescriptorReplacementPreservesOwnershipAndBufferHeadroom()
{
  Scheduler::Config config;
  config.workerCount = 1;
  config.descriptorLimit = 4;
  config.queuedDescriptorBytesLimit = 1024;
  config.governorLimits.globalQueuedMemoryBytes = 1024;
  config.governorLimits.perVolumeOutstandingBytes = 1024;
  config.governorLimits.rotationalReaders = 1;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:atomic-replacement"),
      .rootPath = QStringLiteral("C:\\scope"),
      .volumeClass = Governor::VolumeClass::Rotational}})));

  std::promise<void> sentinelStarted;
  std::future<void> sentinelStartedFuture = sentinelStarted.get_future();
  std::promise<void> releaseSentinel;
  const std::shared_future<void> releaseSentinelFuture = releaseSentinel.get_future().share();
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 0},
      [&sentinelStarted, releaseSentinelFuture](Governor::Permit) {
        sentinelStarted.set_value();
        releaseSentinelFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(sentinelStartedFuture.wait_for(2s) == std::future_status::ready);

  Scheduler::DescriptorAcquireResult external = scheduler.tryReserveDescriptors(
    Scheduler::DescriptorRequest{
      .scopeIndex = 0, .descriptorCount = 2, .queuedDescriptorBytes = 900});
  QCOMPARE(external.outcome, Scheduler::DescriptorAcquireOutcome::Acquired);
  QVERIFY(external.lease);

  QCOMPARE(
    scheduler.submitReplacingDescriptors(
      Scheduler::TaskRequest{
        .scopeIndex = 0,
        .descriptorCount = 4,
        .queuedDescriptorBytes = 400,
        .outstandingReadBufferBytes = 600},
      external.lease,
      [](Governor::Permit) {}),
    Scheduler::SubmitOutcome::QueueFull);
  QVERIFY(external.lease);
  QCOMPARE(external.lease.descriptorCount(), std::size_t{2});
  QCOMPARE(external.lease.queuedDescriptorBytes(), std::uint64_t{900});

  std::promise<void> replacementRan;
  std::future<void> replacementRanFuture = replacementRan.get_future();
  QCOMPARE(
    scheduler.submitReplacingDescriptors(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 400, .outstandingReadBufferBytes = 600},
      external.lease,
      [&replacementRan](Governor::Permit) { replacementRan.set_value(); }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(!external.lease);

  const Scheduler::TelemetrySnapshot queued = scheduler.telemetrySnapshot();
  QCOMPARE(queued.externalDescriptorCount, std::uint64_t{0});
  QCOMPARE(queued.admittedDescriptorCount, std::uint64_t{2});
  QCOMPARE(queued.activeDescriptorBytes, std::uint64_t{1});
  QCOMPARE(queued.queuedDescriptorBytes, std::uint64_t{400});
  QCOMPARE(queued.admittedMemoryBytes, std::uint64_t{401});
  QCOMPARE(
    scheduler
      .tryReserveDescriptors(
        Scheduler::DescriptorRequest{
          .scopeIndex = 0, .descriptorCount = 1, .queuedDescriptorBytes = 24})
      .outcome,
    Scheduler::DescriptorAcquireOutcome::WouldBlock);

  releaseSentinel.set_value();
  QVERIFY(replacementRanFuture.wait_for(2s) == std::future_status::ready);
  QVERIFY(scheduler.waitForIdle(2s));
  QCOMPARE(scheduler.telemetrySnapshot().admittedMemoryBytes, std::uint64_t{0});
}

void ResourceGovernorTests::schedulerDownsizedDescriptorReplacementWakesBlockedReservation()
{
  Scheduler::Config config;
  config.workerCount = 1;
  config.descriptorLimit = 4;
  config.queuedDescriptorBytesLimit = 4096;
  config.governorLimits.globalQueuedMemoryBytes = 4096;
  config.governorLimits.perVolumeOutstandingBytes = 4096;
  config.governorLimits.rotationalReaders = 1;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:replacement-wake"),
      .rootPath = QStringLiteral("C:\\scope"),
      .volumeClass = Governor::VolumeClass::Rotational}})));

  std::promise<void> sentinelStarted;
  std::promise<void> releaseSentinel;
  const std::shared_future<void> releaseSentinelFuture = releaseSentinel.get_future().share();
  bool sentinelReleased = false;
  std::stop_source stopSource;
  std::future<Scheduler::DescriptorAcquireResult> blockedReservation;
  Scheduler::DescriptorAcquireResult replacementLease;
  Scheduler::DescriptorAcquireResult admittedLease;
  const auto cleanup = qScopeGuard([&]() {
    static_cast<void>(stopSource.request_stop());
    if (!sentinelReleased)
    {
      sentinelReleased = true;
      releaseSentinel.set_value();
    }
    scheduler.cancelPending();
    replacementLease.lease.release();
    admittedLease.lease.release();
    scheduler.close();
    if (blockedReservation.valid())
    {
      blockedReservation.wait();
    }
  });

  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 0},
      [&sentinelStarted, releaseSentinelFuture](Governor::Permit) {
        sentinelStarted.set_value();
        releaseSentinelFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(sentinelStarted.get_future().wait_for(2s) == std::future_status::ready);

  replacementLease = scheduler.tryReserveDescriptors(
    Scheduler::DescriptorRequest{
      .scopeIndex = 0, .descriptorCount = 2, .queuedDescriptorBytes = 200});
  QVERIFY(replacementLease);

  std::promise<void> reservationEntered;
  std::future<void> reservationEnteredFuture = reservationEntered.get_future();
  blockedReservation = std::async(std::launch::async, [&]() {
    reservationEntered.set_value();
    return scheduler.reserveDescriptors(
      Scheduler::DescriptorRequest{
        .scopeIndex = 0, .descriptorCount = 2, .queuedDescriptorBytes = 200},
      stopSource.get_token());
  });
  QVERIFY(reservationEnteredFuture.wait_for(2s) == std::future_status::ready);
  QVERIFY(blockedReservation.wait_for(30ms) == std::future_status::timeout);

  QCOMPARE(
    scheduler.submitReplacingDescriptors(
      Scheduler::TaskRequest{
        .scopeIndex = 0,
        .descriptorCount = 1,
        .queuedDescriptorBytes = 100,
        .outstandingReadBufferBytes = 0},
      replacementLease.lease,
      [](Governor::Permit) {}),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(!replacementLease.lease);
  QVERIFY2(
    blockedReservation.wait_for(500ms) == std::future_status::ready,
    "A downsized descriptor replacement did not wake the state-condition waiter.");
  admittedLease = blockedReservation.get();
  QCOMPARE(admittedLease.outcome, Scheduler::DescriptorAcquireOutcome::Acquired);
  QVERIFY(admittedLease.lease);
  admittedLease.lease.release();

  sentinelReleased = true;
  releaseSentinel.set_value();
  QVERIFY(scheduler.waitForIdle(2s));
}

void ResourceGovernorTests::schedulerDescriptorStopAtWaitBoundaryDoesNotLoseWake()
{
  std::promise<void> waitBoundaryEntered;
  std::future<void> waitBoundaryEnteredFuture = waitBoundaryEntered.get_future();
  std::promise<void> releaseWaitBoundary;
  const std::shared_future<void> releaseWaitBoundaryFuture =
    releaseWaitBoundary.get_future().share();
  std::atomic_bool firstBoundary = true;

  Scheduler::Config config;
  config.workerCount = 1;
  config.descriptorLimit = 1;
  config.queuedDescriptorBytesLimit = 1024;
  config.governorLimits.globalQueuedMemoryBytes = 1024;
  config.governorLimits.perVolumeOutstandingBytes = 1024;
  config.beforeDescriptorWaitForTesting = [&]() {
    if (firstBoundary.exchange(false, std::memory_order_acq_rel))
    {
      waitBoundaryEntered.set_value();
      releaseWaitBoundaryFuture.wait();
    }
  };
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:descriptor-stop-boundary"),
      .rootPath = QStringLiteral("C:\\scope"),
      .volumeClass = Governor::VolumeClass::Rotational}})));

  Scheduler::DescriptorAcquireResult held = scheduler.tryReserveDescriptors(
    Scheduler::DescriptorRequest{
      .scopeIndex = 0, .descriptorCount = 1, .queuedDescriptorBytes = 1024});
  QVERIFY(held);
  std::stop_source stopSource;
  std::future<Scheduler::DescriptorAcquireResult> waiter;
  std::future<bool> stopRequest;
  bool boundaryReleased = false;
  const auto cleanup = qScopeGuard([&]() {
    if (!boundaryReleased)
    {
      boundaryReleased = true;
      releaseWaitBoundary.set_value();
    }
    static_cast<void>(stopSource.request_stop());
    held.lease.release();
    scheduler.close();
    if (waiter.valid())
    {
      waiter.wait();
    }
    if (stopRequest.valid())
    {
      stopRequest.wait();
    }
  });

  waiter = std::async(std::launch::async, [&]() {
    return scheduler.reserveDescriptors(
      Scheduler::DescriptorRequest{
        .scopeIndex = 0, .descriptorCount = 1, .queuedDescriptorBytes = 1024},
      stopSource.get_token());
  });
  QVERIFY(waitBoundaryEnteredFuture.wait_for(2s) == std::future_status::ready);

  stopRequest =
    std::async(std::launch::async, [&stopSource]() { return stopSource.request_stop(); });
  QElapsedTimer stopObserved;
  stopObserved.start();
  while (!stopSource.stop_requested() && stopObserved.elapsed() < 2000)
  {
    std::this_thread::yield();
  }
  QVERIFY(stopSource.stop_requested());

  boundaryReleased = true;
  releaseWaitBoundary.set_value();
  QVERIFY2(
    waiter.wait_for(500ms) == std::future_status::ready,
    "Descriptor cancellation was lost between its predicate check and wait registration.");
  Scheduler::DescriptorAcquireResult cancelled = waiter.get();
  QCOMPARE(cancelled.outcome, Scheduler::DescriptorAcquireOutcome::Cancelled);
  QVERIFY(stopRequest.wait_for(500ms) == std::future_status::ready);
  QVERIFY(stopRequest.get());
}

void ResourceGovernorTests::schedulerExternalDescriptorsEnforcePerDeviceCapAndCancelPromptly()
{
  Scheduler::Config config;
  config.workerCount = 1;
  config.descriptorLimit = 8;
  config.queuedDescriptorBytesLimit = 4096;
  config.governorLimits.globalQueuedMemoryBytes = 4096;
  config.governorLimits.perVolumeOutstandingBytes = 1024;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes(
      {VolumePlan::ResolvedScope{
         .scopeIndex = 0,
         .deviceKey = QStringLiteral("device:external-a"),
         .rootPath = QStringLiteral("C:\\scope"),
         .volumeClass = Governor::VolumeClass::Rotational},
       VolumePlan::ResolvedScope{
         .scopeIndex = 1,
         .deviceKey = QStringLiteral("device:external-b"),
         .rootPath = QStringLiteral("D:\\scope"),
         .volumeClass = Governor::VolumeClass::Rotational}})));

  Scheduler::DescriptorAcquireResult first = scheduler.tryReserveDescriptors(
    Scheduler::DescriptorRequest{
      .scopeIndex = 0, .descriptorCount = 1, .queuedDescriptorBytes = 900});
  Scheduler::DescriptorAcquireResult second = scheduler.tryReserveDescriptors(
    Scheduler::DescriptorRequest{
      .scopeIndex = 1, .descriptorCount = 1, .queuedDescriptorBytes = 1024});
  QVERIFY(first);
  QVERIFY(second);
  QCOMPARE(
    scheduler
      .tryReserveDescriptors(
        Scheduler::DescriptorRequest{
          .scopeIndex = 0, .descriptorCount = 1, .queuedDescriptorBytes = 125})
      .outcome,
    Scheduler::DescriptorAcquireOutcome::WouldBlock);

  std::stop_source stopSource;
  QElapsedTimer cancellationTimer;
  std::future<Scheduler::DescriptorAcquireOutcome> blocked = std::async(std::launch::async, [&]() {
    return scheduler
      .reserveDescriptors(
        Scheduler::DescriptorRequest{
          .scopeIndex = 0, .descriptorCount = 1, .queuedDescriptorBytes = 200},
        stopSource.get_token())
      .outcome;
  });
  QTest::qWait(20);
  cancellationTimer.start();
  QVERIFY(stopSource.request_stop());
  QCOMPARE(blocked.get(), Scheduler::DescriptorAcquireOutcome::Cancelled);
  QVERIFY2(
    cancellationTimer.elapsed() < 500,
    qPrintable(
      QStringLiteral("Descriptor cancellation took %1 ms.").arg(cancellationTimer.elapsed())));

  const Scheduler::TelemetrySnapshot bounded = scheduler.telemetrySnapshot();
  QCOMPARE(bounded.externalDescriptorCount, std::uint64_t{2});
  QCOMPARE(bounded.externalDescriptorBytes, std::uint64_t{1924});
  QCOMPARE(bounded.devices.size(), 2);
  QCOMPARE(bounded.devices.at(0).admittedMemoryBytes, std::uint64_t{900});
  QCOMPARE(bounded.devices.at(1).admittedMemoryBytes, std::uint64_t{1024});
  QVERIFY(
    bounded.devices.at(0).admittedMemoryBytes <= config.governorLimits.perVolumeOutstandingBytes);
  QVERIFY(
    bounded.devices.at(1).admittedMemoryBytes <= config.governorLimits.perVolumeOutstandingBytes);

  first.lease.release();
  second.lease.release();
  QCOMPARE(scheduler.telemetrySnapshot().admittedMemoryBytes, std::uint64_t{0});
}

void ResourceGovernorTests::schedulerDispatchIncludesExternalDescriptorsWithConcurrentBuffers()
{
  for (const bool separateTaskDevice : {false, true})
  {
    Scheduler::Config config;
    config.workerCount = 2;
    config.descriptorLimit = 8;
    config.queuedDescriptorBytesLimit = separateTaskDevice ? 512 : 1024;
    config.governorLimits.globalQueuedMemoryBytes = separateTaskDevice ? 512 : 1024;
    config.governorLimits.perVolumeOutstandingBytes = 512;
    config.governorLimits.rotationalReaders = 2;
    Scheduler scheduler(config);
    QVERIFY(scheduler.configure(
      VolumePlan::fromResolvedScopes(
        {VolumePlan::ResolvedScope{
           .scopeIndex = 0,
           .deviceKey = QStringLiteral("device:external-dispatch-a"),
           .rootPath = QStringLiteral("C:\\scope"),
           .volumeClass = Governor::VolumeClass::Rotational},
         VolumePlan::ResolvedScope{
           .scopeIndex = 1,
           .deviceKey = separateTaskDevice ? QStringLiteral("device:external-dispatch-b")
                                           : QStringLiteral("device:external-dispatch-a"),
           .rootPath = QStringLiteral("D:\\scope"),
           .volumeClass = Governor::VolumeClass::Rotational}})));

    Scheduler::DescriptorAcquireResult external = scheduler.tryReserveDescriptors(
      Scheduler::DescriptorRequest{
        .scopeIndex = 0, .descriptorCount = 1, .queuedDescriptorBytes = 350});
    QVERIFY(external);

    QMutex gateMutex;
    QWaitCondition gateCondition;
    bool releaseFirst = false;
    bool releaseSecond = false;
    std::atomic_int startedTasks = 0;
    const auto releaseTasks = qScopeGuard([&]() {
      QMutexLocker locker(&gateMutex);
      releaseFirst = true;
      releaseSecond = true;
      gateCondition.wakeAll();
    });
    const qsizetype taskScope = separateTaskDevice ? 1 : 0;
    const auto task = [&](Governor::Permit) {
      const int ordinal = startedTasks.fetch_add(1, std::memory_order_acq_rel) + 1;
      QMutexLocker locker(&gateMutex);
      gateCondition.wakeAll();
      while (ordinal == 1 ? !releaseFirst : !releaseSecond)
      {
        gateCondition.wait(&gateMutex, 25);
      }
    };
    QCOMPARE(
      scheduler.submit(
        Scheduler::TaskRequest{
          .scopeIndex = taskScope,
          .descriptorCount = 1,
          .queuedDescriptorBytes = 1,
          .outstandingReadBufferBytes = 100},
        task),
      Scheduler::SubmitOutcome::Accepted);
    QCOMPARE(
      scheduler.submit(
        Scheduler::TaskRequest{
          .scopeIndex = taskScope,
          .descriptorCount = 1,
          .queuedDescriptorBytes = 1,
          .outstandingReadBufferBytes = 100},
        task),
      Scheduler::SubmitOutcome::Accepted);

    QElapsedTimer firstStartTimer;
    firstStartTimer.start();
    while (startedTasks.load(std::memory_order_acquire) < 1 && firstStartTimer.elapsed() < 2'000)
    {
      QTest::qWait(5);
    }
    QCOMPARE(startedTasks.load(std::memory_order_acquire), 1);
    QTest::qWait(100);
    QCOMPARE(startedTasks.load(std::memory_order_acquire), 1);
    const Scheduler::TelemetrySnapshot firstActive = scheduler.telemetrySnapshot();
    QVERIFY(firstActive.admittedMemoryBytes <= config.governorLimits.globalQueuedMemoryBytes);
    for (const Scheduler::DeviceTelemetry& device : firstActive.devices)
    {
      QVERIFY(device.admittedMemoryBytes <= config.governorLimits.perVolumeOutstandingBytes);
    }

    {
      QMutexLocker locker(&gateMutex);
      releaseFirst = true;
      gateCondition.wakeAll();
    }
    QElapsedTimer secondStartTimer;
    secondStartTimer.start();
    while (startedTasks.load(std::memory_order_acquire) < 2 && secondStartTimer.elapsed() < 2'000)
    {
      QTest::qWait(5);
    }
    QCOMPARE(startedTasks.load(std::memory_order_acquire), 2);
    const Scheduler::TelemetrySnapshot secondActive = scheduler.telemetrySnapshot();
    QVERIFY(secondActive.admittedMemoryBytes <= config.governorLimits.globalQueuedMemoryBytes);
    for (const Scheduler::DeviceTelemetry& device : secondActive.devices)
    {
      QVERIFY(device.admittedMemoryBytes <= config.governorLimits.perVolumeOutstandingBytes);
    }

    {
      QMutexLocker locker(&gateMutex);
      releaseSecond = true;
      gateCondition.wakeAll();
    }
    QVERIFY(scheduler.waitForIdle(2s));
    external.lease.release();
    QCOMPARE(scheduler.telemetrySnapshot().admittedMemoryBytes, std::uint64_t{0});
  }
}

void ResourceGovernorTests::schedulerFutureBufferHeadroomKeepsFifoHeadRunnable()
{
  constexpr auto kDeviceKey = "device:fifo-headroom";
  Scheduler::Config config;
  config.workerCount = 1;
  config.descriptorLimit = 8;
  config.queuedDescriptorBytesLimit = 1025;
  config.governorLimits.globalQueuedMemoryBytes = 1025;
  config.governorLimits.perVolumeOutstandingBytes = 1025;
  config.governorLimits.rotationalReaders = 1;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QString::fromLatin1(kDeviceKey),
      .rootPath = QStringLiteral("C:\\"),
      .volumeClass = Governor::VolumeClass::Rotational}})));

  const std::shared_ptr<Governor> governor = scheduler.resourceGovernor();
  QVERIFY(governor != nullptr);

  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1025},
      [](Governor::Permit) {}),
    Scheduler::SubmitOutcome::InvalidRequest);

  std::promise<void> sentinelStarted;
  std::promise<void> releaseSentinel;
  const std::shared_future<void> releaseSentinelFuture = releaseSentinel.get_future().share();
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [&sentinelStarted, releaseSentinelFuture](Governor::Permit) {
        sentinelStarted.set_value();
        releaseSentinelFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(sentinelStarted.get_future().wait_for(2s) == std::future_status::ready);

  std::promise<void> headRan;
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1023},
      [&headRan](Governor::Permit) { headRan.set_value(); }),
    Scheduler::SubmitOutcome::Accepted);
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 0},
      [](Governor::Permit) {}),
    Scheduler::SubmitOutcome::QueueFull);
  QCOMPARE(
    scheduler
      .tryReserveDescriptors(
        Scheduler::DescriptorRequest{
          .scopeIndex = 0, .descriptorCount = 1, .queuedDescriptorBytes = 1})
      .outcome,
    Scheduler::DescriptorAcquireOutcome::WouldBlock);

  QTRY_COMPARE(governor->telemetrySnapshot().outstandingBytes, std::uint64_t{1});
  const Scheduler::TelemetrySnapshot queued = scheduler.telemetrySnapshot();
  QCOMPARE(queued.queuedTasks, std::uint64_t{1});
  QCOMPARE(queued.activeTasks, std::uint64_t{1});
  QCOMPARE(queued.queuedDescriptorBytes, std::uint64_t{1});
  QCOMPARE(queued.activeDescriptorBytes, std::uint64_t{1});
  QCOMPARE(queued.activeOutstandingReadBufferBytes, std::uint64_t{1});
  QCOMPARE(queued.admittedMemoryBytes, std::uint64_t{3});
  QCOMPARE(governor->telemetrySnapshot().queuedMemoryBytes, std::uint64_t{0});

  releaseSentinel.set_value();
  QVERIFY(headRan.get_future().wait_for(2s) == std::future_status::ready);
  QVERIFY(scheduler.waitForIdle(2s));
  const Scheduler::TelemetrySnapshot released = scheduler.telemetrySnapshot();
  QCOMPARE(released.queuedTasks, std::uint64_t{0});
  QCOMPARE(released.activeTasks, std::uint64_t{0});
  QCOMPARE(released.queuedDescriptorBytes, std::uint64_t{0});
  QCOMPARE(released.activeDescriptorBytes, std::uint64_t{0});
  QCOMPARE(released.activeOutstandingReadBufferBytes, std::uint64_t{0});
  QCOMPARE(released.admittedMemoryBytes, std::uint64_t{0});

  std::promise<void> terminalReservationReleased;
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1025, .outstandingReadBufferBytes = 0},
      [&terminalReservationReleased](Governor::Permit) {
        terminalReservationReleased.set_value();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(terminalReservationReleased.get_future().wait_for(2s) == std::future_status::ready);
  QVERIFY(scheduler.waitForIdle(2s));
}

void ResourceGovernorTests::schedulerIndefiniteIdleWaitJoinsActiveTask()
{
  Scheduler::Config config;
  config.workerCount = 1;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:lifetime-join"),
      .rootPath = QStringLiteral("C:\\"),
      .volumeClass = Governor::VolumeClass::Rotational}})));

  std::promise<void> started;
  std::promise<void> release;
  const std::shared_future<void> releaseFuture = release.get_future().share();
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [&started, releaseFuture](Governor::Permit) {
        started.set_value();
        releaseFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(started.get_future().wait_for(2s) == std::future_status::ready);
  std::future<void> joined =
    std::async(std::launch::async, [&scheduler]() { scheduler.waitForIdle(); });
  const bool returnedEarly = joined.wait_for(50ms) == std::future_status::ready;
  release.set_value();
  const bool joinedAfterRelease = joined.wait_for(2s) == std::future_status::ready;
  QVERIFY(!returnedEarly);
  QVERIFY(joinedAfterRelease);
}

void ResourceGovernorTests::schedulerIdleWorkersSleepUntilNotified()
{
  Scheduler::Config config;
  config.workerCount = 4;
  config.governorLimits.rotationalReaders = 1;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:idle-wake"),
      .rootPath = QStringLiteral("C:\\"),
      .volumeClass = Governor::VolumeClass::Rotational}})));

  QTest::qWait(30);
  const std::uint64_t idleBefore = scheduler.telemetrySnapshot().workerWakeups;
  QTest::qWait(60);
  QCOMPARE(scheduler.telemetrySnapshot().workerWakeups, idleBefore);

  std::promise<void> activeStarted;
  std::promise<void> releaseActive;
  const std::shared_future<void> releaseFuture = releaseActive.get_future().share();
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [&activeStarted, releaseFuture](Governor::Permit) {
        activeStarted.set_value();
        releaseFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(activeStarted.get_future().wait_for(2s) == std::future_status::ready);
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [](Governor::Permit) {}),
    Scheduler::SubmitOutcome::Accepted);
  QTest::qWait(30);
  const std::uint64_t blockedBefore = scheduler.telemetrySnapshot().workerWakeups;
  QTest::qWait(60);
  QCOMPARE(scheduler.telemetrySnapshot().workerWakeups, blockedBefore);
  releaseActive.set_value();
  scheduler.waitForIdle();
  QVERIFY(scheduler.telemetrySnapshot().workerWakeups > blockedBefore);
}

void ResourceGovernorTests::schedulerQueuedTaskStopTokenWakesBlockedWorker()
{
  Scheduler::Config config;
  config.workerCount = 2;
  config.governorLimits.rotationalReaders = 1;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:queued-stop-wake"),
      .rootPath = QStringLiteral("C:\\scope"),
      .volumeClass = Governor::VolumeClass::Rotational}})));

  std::promise<void> activeStarted;
  std::promise<void> releaseActive;
  const std::shared_future<void> releaseActiveFuture = releaseActive.get_future().share();
  bool activeReleased = false;
  std::stop_source queuedStopSource;
  const auto cleanup = qScopeGuard([&]() {
    static_cast<void>(queuedStopSource.request_stop());
    scheduler.cancelPending();
    if (!activeReleased)
    {
      activeReleased = true;
      releaseActive.set_value();
    }
    scheduler.close();
  });

  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [&activeStarted, releaseActiveFuture](Governor::Permit) {
        activeStarted.set_value();
        releaseActiveFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(activeStarted.get_future().wait_for(2s) == std::future_status::ready);

  std::atomic_int queuedRuns = 0;
  std::atomic_int cancellationCallbacks = 0;
  std::promise<void> cancelled;
  std::future<void> cancelledFuture = cancelled.get_future();
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0,
        .queuedDescriptorBytes = 1,
        .outstandingReadBufferBytes = 1,
        .stopToken = queuedStopSource.get_token()},
      [&queuedRuns](Governor::Permit) { queuedRuns.fetch_add(1, std::memory_order_relaxed); },
      [&]() {
        if (cancellationCallbacks.fetch_add(1, std::memory_order_acq_rel) == 0)
        {
          cancelled.set_value();
        }
      }),
    Scheduler::SubmitOutcome::Accepted);
  QTRY_COMPARE_WITH_TIMEOUT(scheduler.telemetrySnapshot().queuedTasks, std::uint64_t{1}, 1000);

  const auto cancellationStarted = std::chrono::steady_clock::now();
  QVERIFY(queuedStopSource.request_stop());
  QVERIFY2(
    cancelledFuture.wait_for(500ms) == std::future_status::ready,
    "A queued TaskRequest stop token did not wake the reader-blocked worker.");
  QVERIFY(std::chrono::steady_clock::now() - cancellationStarted < 500ms);
  QCOMPARE(queuedRuns.load(std::memory_order_acquire), 0);
  QCOMPARE(cancellationCallbacks.load(std::memory_order_acquire), 1);
  QCOMPARE(scheduler.telemetrySnapshot().queuedTasks, std::uint64_t{0});

  activeReleased = true;
  releaseActive.set_value();
  QVERIFY(scheduler.waitForIdle(2s));
}

void ResourceGovernorTests::schedulerAdaptiveReaderIncreaseWakesBlockedWorker()
{
  Scheduler::Config config;
  config.workerCount = 2;
  config.governorLimits.nvmeReaders = 1;
  Scheduler scheduler(config);
  const QString deviceKey = QStringLiteral("device:adaptive-wake");
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = deviceKey,
      .rootPath = QStringLiteral("C:\\"),
      .volumeClass = Governor::VolumeClass::Nvme}})));

  std::promise<void> releaseActive;
  bool activeReleased = false;
  const auto releaseOnce = [&]() {
    if (!activeReleased)
    {
      activeReleased = true;
      releaseActive.set_value();
    }
  };
  const auto cleanup = qScopeGuard([&]() {
    releaseOnce();
    scheduler.close();
  });
  const std::shared_future<void> releaseFuture = releaseActive.get_future().share();
  std::promise<void> activeStarted;
  std::future<void> activeStartedFuture = activeStarted.get_future();
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [&activeStarted, releaseFuture](Governor::Permit) {
        activeStarted.set_value();
        releaseFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(activeStartedFuture.wait_for(2s) == std::future_status::ready);

  std::promise<void> newlyAdmittedStarted;
  std::future<void> newlyAdmittedFuture = newlyAdmittedStarted.get_future();
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [&newlyAdmittedStarted](Governor::Permit) { newlyAdmittedStarted.set_value(); }),
    Scheduler::SubmitOutcome::Accepted);
  QTest::qWait(30);

  TestClock::time_point nextRead = TestClock::time_point{} + 1s;
  for (int sample = 0; sample < 48; ++sample)
  {
    scheduler.recordReadSample(
      deviceKey, nativeReadSample(8ULL * 1024ULL * 1024ULL, nextRead, 8ms));
    nextRead += 8ms;
  }
  const bool startedBeforeExistingTaskReleased =
    newlyAdmittedFuture.wait_for(500ms) == std::future_status::ready;
  const Scheduler::TelemetrySnapshot trialTelemetry = scheduler.telemetrySnapshot();

  releaseOnce();
  scheduler.waitForIdle();
  QVERIFY2(
    startedBeforeExistingTaskReleased,
    "The adaptive reader increase did not wake a reader-blocked scheduler worker.");
  QCOMPARE(trialTelemetry.devices.constFirst().readerLimit, std::uint32_t{2});
}

void ResourceGovernorTests::schedulerCancelsBlockingSynchronousRead()
{
#ifdef Q_OS_WIN
  HANDLE readHandle = nullptr;
  HANDLE writeHandle = nullptr;
  SECURITY_ATTRIBUTES attributes{};
  attributes.nLength = sizeof(attributes);
  attributes.bInheritHandle = FALSE;
  QVERIFY(::CreatePipe(&readHandle, &writeHandle, &attributes, 0));

  Scheduler::Config config;
  config.workerCount = 1;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:cancel-io"),
      .rootPath = QStringLiteral("C:\\"),
      .volumeClass = Governor::VolumeClass::Rotational}})));
  std::promise<void> enteringRead;
  std::promise<DWORD> readFinished;
  std::future<DWORD> readResult = readFinished.get_future();
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [readHandle, &enteringRead, &readFinished](Governor::Permit) {
        enteringRead.set_value();
        char byte = 0;
        DWORD bytesRead = 0;
        const BOOL succeeded = ::ReadFile(readHandle, &byte, 1, &bytesRead, nullptr);
        readFinished.set_value(succeeded ? ERROR_SUCCESS : ::GetLastError());
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(enteringRead.get_future().wait_for(2s) == std::future_status::ready);
  QTest::qWait(30);
  const auto started = std::chrono::steady_clock::now();
  scheduler.cancelPending();
  const bool interrupted = readResult.wait_for(500ms) == std::future_status::ready;
  const auto elapsed = std::chrono::steady_clock::now() - started;
  if (!interrupted)
  {
    ::CloseHandle(writeHandle);
    writeHandle = nullptr;
  }
  const DWORD error = readResult.get();
  scheduler.waitForIdle();
  if (readHandle != nullptr)
  {
    ::CloseHandle(readHandle);
  }
  if (writeHandle != nullptr)
  {
    ::CloseHandle(writeHandle);
  }
  QVERIFY(interrupted);
  QVERIFY(elapsed < 500ms);
  QCOMPARE(error, static_cast<DWORD>(ERROR_OPERATION_ABORTED));
#else
  QSKIP("CancelSynchronousIo is Windows-only.");
#endif
}

void ResourceGovernorTests::schedulerCancelPendingSerializesWithClose()
{
  for (int iteration = 0; iteration < 25; ++iteration)
  {
    Scheduler::Config config;
    config.workerCount = 1;
    Scheduler scheduler(config);
    QVERIFY(scheduler.configure(
      VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
        .scopeIndex = 0,
        .deviceKey = QStringLiteral("device:cancel-close"),
        .rootPath = QStringLiteral("C:\\"),
        .volumeClass = Governor::VolumeClass::Rotational}})));

    std::promise<void> release;
    const std::shared_future<void> releaseFuture = release.get_future().share();
    std::future<void> cancel = std::async(std::launch::async, [&scheduler, releaseFuture]() {
      releaseFuture.wait();
      scheduler.cancelPending();
    });
    std::future<void> close = std::async(std::launch::async, [&scheduler, releaseFuture]() {
      releaseFuture.wait();
      scheduler.close();
    });
    release.set_value();
    QVERIFY(cancel.wait_for(2s) == std::future_status::ready);
    QVERIFY(close.wait_for(2s) == std::future_status::ready);
    QVERIFY(scheduler.isClosed());
  }
}

void ResourceGovernorTests::schedulerConcurrentCloseCallersBothWaitForJoin()
{
  Scheduler::Config config;
  config.workerCount = 1;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:concurrent-close"),
      .rootPath = QStringLiteral("C:\\"),
      .volumeClass = Governor::VolumeClass::Rotational}})));

  std::promise<void> activeStarted;
  std::future<void> activeStartedFuture = activeStarted.get_future();
  std::promise<void> releaseActive;
  const std::shared_future<void> releaseActiveFuture = releaseActive.get_future().share();
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 256, .outstandingReadBufferBytes = 0},
      [&activeStarted, releaseActiveFuture](Governor::Permit) {
        activeStarted.set_value();
        releaseActiveFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);
  if (activeStartedFuture.wait_for(2s) != std::future_status::ready)
  {
    releaseActive.set_value();
    QFAIL("The active scheduler task did not start.");
  }

  std::future<void> firstClose =
    std::async(std::launch::async, [&scheduler]() { scheduler.close(); });
  QElapsedTimer closeStarted;
  closeStarted.start();
  while (!scheduler.isClosed() && closeStarted.elapsed() < 2'000)
  {
    QThread::msleep(1);
  }
  if (!scheduler.isClosed())
  {
    releaseActive.set_value();
    firstClose.wait();
    QFAIL("The first close caller did not publish the closed state.");
  }

  std::future<void> secondClose =
    std::async(std::launch::async, [&scheduler]() { scheduler.close(); });
  bool released = false;
  const auto releaseGuard = qScopeGuard([&]() {
    if (!released)
    {
      releaseActive.set_value();
    }
  });

  QVERIFY(firstClose.wait_for(75ms) == std::future_status::timeout);
  QVERIFY(secondClose.wait_for(75ms) == std::future_status::timeout);

  releaseActive.set_value();
  released = true;
  QVERIFY(firstClose.wait_for(2s) == std::future_status::ready);
  QVERIFY(secondClose.wait_for(2s) == std::future_status::ready);
  firstClose.get();
  secondClose.get();

  const Scheduler::TelemetrySnapshot telemetry = scheduler.telemetrySnapshot();
  QCOMPARE(telemetry.activeTasks, std::uint64_t{0});
  QCOMPARE(telemetry.queuedTasks, std::uint64_t{0});
  QVERIFY(telemetry.closed);
}

void ResourceGovernorTests::schedulerWorkerAndExternalCloseSerializeJoinOwnership()
{
  const auto liveWorkers = std::make_shared<std::atomic_int>(0);
  Scheduler::Config config;
  config.workerCount = 1;
  config.liveWorkerCountForTesting = liveWorkers;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:serialized-close-owner"),
      .rootPath = QStringLiteral("C:\\scope"),
      .volumeClass = Governor::VolumeClass::Rotational}})));

  std::promise<void> workerReady;
  std::future<void> workerReadyFuture = workerReady.get_future();
  std::promise<void> externalReady;
  std::future<void> externalReadyFuture = externalReady.get_future();
  std::promise<void> beginClose;
  const std::shared_future<void> beginCloseFuture = beginClose.get_future().share();
  std::promise<void> workerCloseReturned;
  std::future<void> workerCloseReturnedFuture = workerCloseReturned.get_future();
  bool closeReleased = false;
  std::future<void> externalClose;
  const auto cleanup = qScopeGuard([&]() {
    if (!closeReleased)
    {
      closeReleased = true;
      beginClose.set_value();
    }
    scheduler.close();
    if (externalClose.valid())
    {
      externalClose.wait();
    }
  });

  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 0},
      [&](Governor::Permit) {
        workerReady.set_value();
        beginCloseFuture.wait();
        scheduler.close();
        workerCloseReturned.set_value();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(workerReadyFuture.wait_for(2s) == std::future_status::ready);

  externalClose = std::async(std::launch::async, [&]() {
    externalReady.set_value();
    beginCloseFuture.wait();
    scheduler.close();
  });
  QVERIFY(externalReadyFuture.wait_for(2s) == std::future_status::ready);
  closeReleased = true;
  beginClose.set_value();

  QVERIFY2(
    workerCloseReturnedFuture.wait_for(2s) == std::future_status::ready,
    "Worker close did not return while sharing join ownership with an external caller.");
  QVERIFY(externalClose.wait_for(2s) == std::future_status::ready);
  externalClose.get();
  QCOMPARE(liveWorkers->load(std::memory_order_acquire), 0);
  QVERIFY(scheduler.isClosed());
}

void ResourceGovernorTests::schedulerReentrantCloseFromCancellationCallbackDoesNotDeadlock()
{
  Scheduler::Config config;
  config.workerCount = 1;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:reentrant-close"),
      .rootPath = QStringLiteral("C:\\"),
      .volumeClass = Governor::VolumeClass::Rotational}})));

  std::promise<void> activeStarted;
  std::future<void> activeStartedFuture = activeStarted.get_future();
  std::promise<void> releaseActive;
  const std::shared_future<void> releaseActiveFuture = releaseActive.get_future().share();
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 256, .outstandingReadBufferBytes = 0},
      [&activeStarted, releaseActiveFuture](Governor::Permit) {
        activeStarted.set_value();
        releaseActiveFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);
  if (activeStartedFuture.wait_for(2s) != std::future_status::ready)
  {
    releaseActive.set_value();
    QFAIL("The active scheduler task did not start.");
  }

  std::atomic_bool queuedTaskRan = false;
  std::atomic<qint64> nestedCloseNanoseconds = -1;
  std::promise<void> nestedCloseReturned;
  std::future<void> nestedCloseReturnedFuture = nestedCloseReturned.get_future();
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 256, .outstandingReadBufferBytes = 0},
      [&queuedTaskRan](Governor::Permit) { queuedTaskRan.store(true, std::memory_order_release); },
      [&scheduler, &nestedCloseNanoseconds, &nestedCloseReturned]() {
        const auto startedAt = std::chrono::steady_clock::now();
        scheduler.close();
        nestedCloseNanoseconds.store(
          std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - startedAt)
            .count(),
          std::memory_order_release);
        nestedCloseReturned.set_value();
      }),
    Scheduler::SubmitOutcome::Accepted);

  std::future<void> outerClose =
    std::async(std::launch::async, [&scheduler]() { scheduler.close(); });
  bool released = false;
  const auto releaseGuard = qScopeGuard([&]() {
    if (!released)
    {
      releaseActive.set_value();
    }
  });
  QVERIFY(nestedCloseReturnedFuture.wait_for(500ms) == std::future_status::ready);
  QVERIFY(outerClose.wait_for(75ms) == std::future_status::timeout);
  QVERIFY(!queuedTaskRan.load(std::memory_order_acquire));

  releaseActive.set_value();
  released = true;
  QVERIFY(outerClose.wait_for(2s) == std::future_status::ready);
  outerClose.get();
  QVERIFY(!queuedTaskRan.load(std::memory_order_acquire));
  const qint64 nestedCloseMilliseconds =
    nestedCloseNanoseconds.load(std::memory_order_acquire) / 1'000'000;
  QVERIFY2(
    nestedCloseMilliseconds >= 0 && nestedCloseMilliseconds < 500,
    qPrintable(QStringLiteral("Reentrant close took %1 ms.").arg(nestedCloseMilliseconds)));
  QVERIFY(scheduler.isClosed());
}

void ResourceGovernorTests::schedulerWorkerCancellationCallbackDefersJoinWithoutDeadlock()
{
  Scheduler::Config config;
  config.workerCount = 1;
  config.governorLimits.rotationalReaders = 1;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:worker-close"),
      .rootPath = QStringLiteral("C:\\scope"),
      .volumeClass = Governor::VolumeClass::Rotational}})));

  std::promise<void> taskStarted;
  std::promise<void> releaseTask;
  const std::shared_future<void> releaseTaskFuture = releaseTask.get_future().share();
  bool taskReleased = false;
  const auto cleanup = qScopeGuard([&]() {
    scheduler.cancelPending();
    if (!taskReleased)
    {
      taskReleased = true;
      releaseTask.set_value();
    }
    scheduler.close();
  });

  std::atomic_int cancellationCallbacks = 0;
  std::promise<void> callbackReturned;
  std::future<void> callbackReturnedFuture = callbackReturned.get_future();
  QCOMPARE(
    scheduler.submitResumable(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [&taskStarted, releaseTaskFuture](Governor::Permit) {
        taskStarted.set_value();
        releaseTaskFuture.wait();
        return Scheduler::TaskDisposition::Yield;
      },
      [&]() {
        const int invocation = cancellationCallbacks.fetch_add(1, std::memory_order_acq_rel);
        scheduler.close();
        if (invocation == 0)
        {
          callbackReturned.set_value();
        }
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(taskStarted.get_future().wait_for(2s) == std::future_status::ready);

  scheduler.cancelPending();
  taskReleased = true;
  releaseTask.set_value();
  QVERIFY2(
    callbackReturnedFuture.wait_for(500ms) == std::future_status::ready,
    "A worker-thread cancellation callback deadlocked while requesting scheduler close.");

  // An external owner retains the documented full join barrier, including the
  // scheduler-owned closer used to avoid self-joining the callback worker.
  scheduler.close();
  QCOMPARE(cancellationCallbacks.load(std::memory_order_acquire), 1);
  QVERIFY(scheduler.isClosed());
  const Scheduler::TelemetrySnapshot telemetry = scheduler.telemetrySnapshot();
  QCOMPARE(telemetry.queuedTasks, std::uint64_t{0});
  QCOMPARE(telemetry.activeTasks, std::uint64_t{0});
}

void ResourceGovernorTests::schedulerLastOwnerCanBeDestroyedFromWorkerCallback()
{
  const auto liveWorkers = std::make_shared<std::atomic_int>(0);
  Scheduler::Config config;
  config.workerCount = 1;
  config.liveWorkerCountForTesting = liveWorkers;
  auto scheduler = std::make_shared<Scheduler>(config);
  QVERIFY(scheduler->configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:last-owner-worker-close"),
      .rootPath = QStringLiteral("C:\\scope"),
      .volumeClass = Governor::VolumeClass::Rotational}})));

  std::weak_ptr<Scheduler> weakScheduler = scheduler;
  std::promise<void> taskStarted;
  std::future<void> taskStartedFuture = taskStarted.get_future();
  std::promise<void> releaseTask;
  const std::shared_future<void> releaseTaskFuture = releaseTask.get_future().share();
  std::promise<void> ownerDestroyed;
  std::future<void> ownerDestroyedFuture = ownerDestroyed.get_future();
  std::atomic_int cancellationCallbacks = 0;
  bool taskReleased = false;
  const auto cleanup = qScopeGuard([&]() {
    if (!taskReleased)
    {
      taskReleased = true;
      releaseTask.set_value();
    }
    if (const std::shared_ptr<Scheduler> retained = weakScheduler.lock())
    {
      retained->cancelPending();
      retained->close();
    }
  });

  std::shared_ptr<Scheduler> callbackOwner = scheduler;
  QCOMPARE(
    scheduler->submitResumable(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [&taskStarted, releaseTaskFuture](Governor::Permit) {
        taskStarted.set_value();
        releaseTaskFuture.wait();
        return Scheduler::TaskDisposition::Yield;
      },
      [owner = std::move(callbackOwner), &cancellationCallbacks, &ownerDestroyed]() mutable {
        cancellationCallbacks.fetch_add(1, std::memory_order_acq_rel);
        owner.reset();
        ownerDestroyed.set_value();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(taskStartedFuture.wait_for(2s) == std::future_status::ready);

  scheduler->cancelPending();
  scheduler.reset();
  taskReleased = true;
  releaseTask.set_value();
  QVERIFY2(
    ownerDestroyedFuture.wait_for(2s) == std::future_status::ready,
    "Destroying the final scheduler owner from its worker callback deadlocked.");
  QVERIFY(weakScheduler.expired());

  QElapsedTimer workerExit;
  workerExit.start();
  while (liveWorkers->load(std::memory_order_acquire) != 0 && workerExit.elapsed() < 2000)
  {
    std::this_thread::yield();
  }
  QCOMPARE(liveWorkers->load(std::memory_order_acquire), 0);
  QCOMPARE(cancellationCallbacks.load(std::memory_order_acquire), 1);
}

void ResourceGovernorTests::schedulerWorkerLaunchFailureRollsBackStartedThreads()
{
  const auto liveWorkers = std::make_shared<std::atomic_int>(0);
  std::promise<void> workerAtWaitBoundary;
  std::shared_future<void> workerAtWaitBoundaryFuture = workerAtWaitBoundary.get_future().share();
  std::promise<void> releaseWaitBoundary;
  std::shared_future<void> releaseWaitBoundaryFuture = releaseWaitBoundary.get_future().share();
  std::atomic_bool waitBoundarySignalled = false;
  bool waitBoundaryReleased = false;
  std::atomic_int launchAttempts = 0;
  std::atomic_bool observedStartedWorker = false;
  Scheduler::Config config;
  config.workerCount = 3;
  config.liveWorkerCountForTesting = liveWorkers;
  config.beforeWorkerWaitForTesting = [&]() {
    if (!waitBoundarySignalled.exchange(true, std::memory_order_acq_rel))
    {
      workerAtWaitBoundary.set_value();
    }
    releaseWaitBoundaryFuture.wait();
  };
  config.afterRollbackStopRequestForTesting = [&]() {
    if (!waitBoundaryReleased)
    {
      waitBoundaryReleased = true;
      releaseWaitBoundary.set_value();
    }
  };
  config.beforeWorkerLaunchForTesting = [&](const unsigned index) {
    launchAttempts.fetch_add(1, std::memory_order_acq_rel);
    if (index != 1U)
    {
      return;
    }
    if (workerAtWaitBoundaryFuture.wait_for(2s) != std::future_status::ready)
    {
      throw std::runtime_error("worker did not reach rollback wait boundary");
    }
    observedStartedWorker.store(
      liveWorkers->load(std::memory_order_acquire) != 0, std::memory_order_release);
    throw std::runtime_error("injected worker launch failure");
  };

  bool launchFailed = false;
  try
  {
    Scheduler scheduler(config);
  }
  catch (const std::runtime_error& error)
  {
    launchFailed =
      QString::fromUtf8(error.what()) == QStringLiteral("injected worker launch failure");
  }

  QVERIFY(launchFailed);
  QCOMPARE(launchAttempts.load(std::memory_order_acquire), 2);
  QVERIFY(observedStartedWorker.load(std::memory_order_acquire));
  QCOMPARE(liveWorkers->load(std::memory_order_acquire), 0);
}

void ResourceGovernorTests::schedulerTelemetryIsBoundedAndPathRedacted()
{
  Scheduler::Config config;
  config.workerCount = 1;
  Scheduler scheduler(config);
  const QString rawDeviceKey = QStringLiteral("device:private-volume-token");
  const QString rawRoot = QStringLiteral("C:\\private\\account");
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = rawDeviceKey,
      .rootPath = rawRoot,
      .volumeClass = Governor::VolumeClass::FixedSsd}})));

  {
    const std::lock_guard lock(schedulerMessageMutex);
    schedulerMessages.clear();
  }
  const QtMessageHandler previous = qInstallMessageHandler(captureSchedulerMessage);
  const auto restoreHandler = qScopeGuard([previous]() { qInstallMessageHandler(previous); });
  TestClock::time_point nextRead{};
  for (int sample = 0; sample < 40; ++sample)
  {
    scheduler.recordReadSample(
      rawDeviceKey, nativeReadSample(2ULL * 1024ULL * 1024ULL, nextRead, 2ms));
    nextRead += 2ms;
  }

  std::vector<QString> messages;
  {
    const std::lock_guard lock(schedulerMessageMutex);
    messages = schedulerMessages;
  }
  QCOMPARE(messages.size(), std::size_t{1});
  // The steady event is not emitted at every 16-sample governor evaluation.
  // At 2 MiB per sample, another 104 reads take the total since the first
  // event to 256 MiB and trigger exactly one byte-cadence event.
  for (int sample = 0; sample < 104; ++sample)
  {
    scheduler.recordReadSample(
      rawDeviceKey, nativeReadSample(2ULL * 1024ULL * 1024ULL, nextRead, 2ms));
    nextRead += 2ms;
  }
  {
    const std::lock_guard lock(schedulerMessageMutex);
    messages = schedulerMessages;
  }
  QCOMPARE(messages.size(), std::size_t{2});
  for (const QString& message : messages)
  {
    QVERIFY(!message.contains(rawDeviceKey, Qt::CaseInsensitive));
    QVERIFY(!message.contains(rawRoot, Qt::CaseInsensitive));
    QVERIFY(message.contains(QStringLiteral("device_slot=0")));
    QVERIFY(message.contains(QStringLiteral("class=fixed-ssd")));
    QVERIFY(message.contains(QStringLiteral("throughput_bps=")));
    QVERIFY(message.contains(QStringLiteral("p95_ns_per_mib=")));
    QVERIFY(message.contains(QStringLiteral("queue_depth=")));
    QVERIFY(message.contains(QStringLiteral("decision=steady")));
  }
  const Scheduler::TelemetrySnapshot telemetry = scheduler.telemetrySnapshot();
  QCOMPARE(telemetry.devices.size(), qsizetype{1});
  QCOMPARE(
    telemetry.devices.constFirst().recentReadBytesPerSecond, std::uint64_t{1'048'576'000ULL});
}

void ResourceGovernorTests::schedulerConfigurationTelemetryIsBoundedAndPathRedacted()
{
  Scheduler::Config config;
  config.workerCount = 3;
  Scheduler scheduler(config);
  const QString rawDeviceKey = QStringLiteral("device:private-volume-token");
  const QString rawRoot = QStringLiteral("C:\\private\\account");

  {
    const std::lock_guard lock(schedulerMessageMutex);
    schedulerMessages.clear();
  }
  const QtMessageHandler previous = qInstallMessageHandler(captureSchedulerMessage);
  const auto restoreHandler = qScopeGuard([previous]() { qInstallMessageHandler(previous); });
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({
      VolumePlan::ResolvedScope{
        .scopeIndex = 0,
        .deviceKey = rawDeviceKey,
        .rootPath = rawRoot,
        .volumeClass = Governor::VolumeClass::FixedSsd},
      VolumePlan::ResolvedScope{
        .scopeIndex = 1,
        .deviceKey = rawDeviceKey,
        .rootPath = rawRoot + QStringLiteral("\\sibling"),
        .volumeClass = Governor::VolumeClass::FixedSsd},
    })));

  std::vector<QString> messages;
  {
    const std::lock_guard lock(schedulerMessageMutex);
    messages = schedulerMessages;
  }
  QCOMPARE(messages.size(), std::size_t{1});
  const QString& message = messages.front();
  QVERIFY(message.contains(QStringLiteral("configured workers=3 devices=1 scopes=2")));
  QVERIFY(message.contains(QStringLiteral("0:fixed-ssd:scopes=2:readers=2")));
  QVERIFY(message.contains(QStringLiteral("descriptor_limit=")));
  QVERIFY(message.contains(QStringLiteral("global_admission_bytes=")));
  QVERIFY(!message.contains(rawDeviceKey, Qt::CaseInsensitive));
  QVERIFY(!message.contains(rawRoot, Qt::CaseInsensitive));
}

void ResourceGovernorTests::schedulerRoundRobinsSiblingScopes()
{
  Scheduler::Config config;
  config.hardwareConcurrency = 2;
  config.workerCount = 1;
  config.descriptorLimit = 16;
  config.governorLimits.rotationalReaders = 1;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({
      VolumePlan::ResolvedScope{
        .scopeIndex = 0,
        .deviceKey = QStringLiteral("device:siblings"),
        .rootPath = QStringLiteral("D:\\first"),
        .volumeClass = Governor::VolumeClass::Rotational},
      VolumePlan::ResolvedScope{
        .scopeIndex = 1,
        .deviceKey = QStringLiteral("device:siblings"),
        .rootPath = QStringLiteral("D:\\second"),
        .volumeClass = Governor::VolumeClass::Rotational},
    })));

  std::promise<void> sentinelStarted;
  std::promise<void> releaseSentinel;
  const std::shared_future<void> releaseFuture = releaseSentinel.get_future().share();
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [&sentinelStarted, releaseFuture](Governor::Permit) {
        sentinelStarted.set_value();
        releaseFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);

  const bool sentinelActive =
    sentinelStarted.get_future().wait_for(2s) == std::future_status::ready;
  std::mutex orderMutex;
  QVector<int> order;
  QVector<Scheduler::SubmitOutcome> outcomes;
  if (sentinelActive)
  {
    for (const int scope : {0, 0, 1, 1})
    {
      outcomes.push_back(scheduler.submit(
        Scheduler::TaskRequest{
          .scopeIndex = scope, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
        [scope, &orderMutex, &order](Governor::Permit) {
          const std::lock_guard lock(orderMutex);
          order.push_back(scope);
        }));
    }
  }
  releaseSentinel.set_value();
  const bool becameIdle = scheduler.waitForIdle(2s);
  scheduler.close();

  QVERIFY(sentinelActive);
  QCOMPARE(outcomes.size(), qsizetype{4});
  for (const Scheduler::SubmitOutcome outcome : outcomes)
  {
    QCOMPARE(outcome, Scheduler::SubmitOutcome::Accepted);
  }
  QCOMPARE(order.size(), qsizetype{4});
  QVERIFY(order.at(0) != order.at(1));
  QVERIFY(order.at(1) != order.at(2));
  QVERIFY(order.at(2) != order.at(3));
  QVERIFY(becameIdle);
}

void ResourceGovernorTests::schedulerResumableTasksYieldWithoutGrowingBounds()
{
  Scheduler::Config config;
  config.hardwareConcurrency = 2;
  config.workerCount = 1;
  config.descriptorLimit = 3;
  config.governorLimits.rotationalReaders = 1;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({
      VolumePlan::ResolvedScope{
        .scopeIndex = 0,
        .deviceKey = QStringLiteral("device:resumable"),
        .rootPath = QStringLiteral("D:\\first"),
        .volumeClass = Governor::VolumeClass::Rotational},
      VolumePlan::ResolvedScope{
        .scopeIndex = 1,
        .deviceKey = QStringLiteral("device:resumable"),
        .rootPath = QStringLiteral("D:\\second"),
        .volumeClass = Governor::VolumeClass::Rotational},
    })));

  std::promise<void> sentinelStarted;
  std::promise<void> releaseSentinel;
  const std::shared_future<void> releaseFuture = releaseSentinel.get_future().share();
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 1, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [&sentinelStarted, releaseFuture](Governor::Permit) {
        sentinelStarted.set_value();
        releaseFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(sentinelStarted.get_future().wait_for(2s) == std::future_status::ready);

  std::mutex orderMutex;
  QVector<QString> order;
  std::atomic_int firstRuns = 0;
  std::atomic_int secondRuns = 0;
  std::atomic_uint64_t maximumDescriptors = 0;
  std::atomic_uint64_t maximumQueuedBytes = 0;
  const auto observeBounds = [&]() {
    const Scheduler::TelemetrySnapshot telemetry = scheduler.telemetrySnapshot();
    maximumDescriptors.store(
      std::max(
        maximumDescriptors.load(std::memory_order_relaxed),
        telemetry.queuedTasks + telemetry.activeTasks),
      std::memory_order_relaxed);
    maximumQueuedBytes.store(
      std::max(maximumQueuedBytes.load(std::memory_order_relaxed), telemetry.queuedDescriptorBytes),
      std::memory_order_relaxed);
  };
  QCOMPARE(
    scheduler.submitResumable(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [&](Governor::Permit) {
        const int run = firstRuns.fetch_add(1, std::memory_order_relaxed) + 1;
        {
          const std::lock_guard lock(orderMutex);
          order.push_back(QStringLiteral("A%1").arg(run));
        }
        observeBounds();
        return run == 1 ? Scheduler::TaskDisposition::Yield : Scheduler::TaskDisposition::Complete;
      }),
    Scheduler::SubmitOutcome::Accepted);
  QCOMPARE(
    scheduler.submitResumable(
      Scheduler::TaskRequest{
        .scopeIndex = 1, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [&](Governor::Permit) {
        const int run = secondRuns.fetch_add(1, std::memory_order_relaxed) + 1;
        {
          const std::lock_guard lock(orderMutex);
          order.push_back(QStringLiteral("B%1").arg(run));
        }
        observeBounds();
        return run == 1 ? Scheduler::TaskDisposition::Yield : Scheduler::TaskDisposition::Complete;
      }),
    Scheduler::SubmitOutcome::Accepted);

  releaseSentinel.set_value();
  QVERIFY(scheduler.waitForIdle(2s));
  const Scheduler::TelemetrySnapshot finalTelemetry = scheduler.telemetrySnapshot();
  scheduler.close();

  QCOMPARE(
    order,
    QVector<QString>(
      {QStringLiteral("A1"), QStringLiteral("B1"), QStringLiteral("A2"), QStringLiteral("B2")}));
  QCOMPARE(firstRuns.load(), 2);
  QCOMPARE(secondRuns.load(), 2);
  QVERIFY(maximumDescriptors.load() <= 2U);
  QVERIFY(maximumQueuedBytes.load() <= 1U);
  QCOMPARE(finalTelemetry.queuedTasks, std::uint64_t{0});
  QCOMPARE(finalTelemetry.activeTasks, std::uint64_t{0});
  QCOMPARE(finalTelemetry.completedTasks, std::uint64_t{3});
}

void ResourceGovernorTests::schedulerDescriptorAccountingSurvivesYieldAndRelease()
{
  Scheduler::Config config;
  config.workerCount = 1;
  config.descriptorLimit = 4;
  config.queuedDescriptorBytesLimit = 640;
  config.governorLimits.globalQueuedMemoryBytes = 640;
  config.governorLimits.perVolumeOutstandingBytes = 640;
  config.governorLimits.rotationalReaders = 1;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes(
      {VolumePlan::ResolvedScope{
         .scopeIndex = 0,
         .deviceKey = QStringLiteral("device:yield-accounting"),
         .rootPath = QStringLiteral("D:\\first"),
         .volumeClass = Governor::VolumeClass::Rotational},
       VolumePlan::ResolvedScope{
         .scopeIndex = 1,
         .deviceKey = QStringLiteral("device:yield-accounting"),
         .rootPath = QStringLiteral("D:\\second"),
         .volumeClass = Governor::VolumeClass::Rotational}})));

  std::promise<void> firstRunStarted;
  std::promise<void> releaseFirstRun;
  const std::shared_future<void> releaseFirstRunFuture = releaseFirstRun.get_future().share();
  std::promise<void> secondRunStarted;
  std::promise<void> releaseSecondRun;
  const std::shared_future<void> releaseSecondRunFuture = releaseSecondRun.get_future().share();
  std::atomic_int resumableRuns = 0;
  QCOMPARE(
    scheduler.submitResumable(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 384, .outstandingReadBufferBytes = 128},
      [&](Governor::Permit) {
        const int run = resumableRuns.fetch_add(1, std::memory_order_relaxed) + 1;
        if (run == 1)
        {
          firstRunStarted.set_value();
          releaseFirstRunFuture.wait();
          return Scheduler::TaskDisposition::Yield;
        }
        secondRunStarted.set_value();
        releaseSecondRunFuture.wait();
        return Scheduler::TaskDisposition::Complete;
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(firstRunStarted.get_future().wait_for(2s) == std::future_status::ready);

  std::promise<void> siblingStarted;
  std::promise<void> releaseSibling;
  const std::shared_future<void> releaseSiblingFuture = releaseSibling.get_future().share();
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 1, .queuedDescriptorBytes = 128, .outstandingReadBufferBytes = 128},
      [&siblingStarted, releaseSiblingFuture](Governor::Permit) {
        siblingStarted.set_value();
        releaseSiblingFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);

  releaseFirstRun.set_value();
  QVERIFY(siblingStarted.get_future().wait_for(2s) == std::future_status::ready);
  const Scheduler::TelemetrySnapshot yielded = scheduler.telemetrySnapshot();
  QCOMPARE(yielded.queuedTasks, std::uint64_t{1});
  QCOMPARE(yielded.activeTasks, std::uint64_t{1});
  QCOMPARE(yielded.queuedDescriptorBytes, std::uint64_t{384});
  QCOMPARE(yielded.activeDescriptorBytes, std::uint64_t{128});
  QCOMPARE(yielded.activeOutstandingReadBufferBytes, std::uint64_t{128});
  QCOMPARE(yielded.admittedMemoryBytes, std::uint64_t{640});
  QCOMPARE(yielded.devices.size(), 1);
  QCOMPARE(yielded.devices.constFirst().admittedMemoryBytes, std::uint64_t{640});

  releaseSibling.set_value();
  QVERIFY(secondRunStarted.get_future().wait_for(2s) == std::future_status::ready);
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 1, .queuedDescriptorBytes = 128, .outstandingReadBufferBytes = 0},
      [](Governor::Permit) {}),
    Scheduler::SubmitOutcome::Accepted);
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 1, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 0},
      [](Governor::Permit) {}),
    Scheduler::SubmitOutcome::QueueFull);
  const Scheduler::TelemetrySnapshot activeAndQueued = scheduler.telemetrySnapshot();
  QCOMPARE(activeAndQueued.queuedDescriptorBytes, std::uint64_t{128});
  QCOMPARE(activeAndQueued.activeDescriptorBytes, std::uint64_t{384});
  QCOMPARE(activeAndQueued.activeOutstandingReadBufferBytes, std::uint64_t{128});
  QCOMPARE(activeAndQueued.admittedMemoryBytes, std::uint64_t{640});

  releaseSecondRun.set_value();
  QVERIFY(scheduler.waitForIdle(2s));
  const Scheduler::TelemetrySnapshot released = scheduler.telemetrySnapshot();
  QCOMPARE(resumableRuns.load(), 2);
  QCOMPARE(released.queuedTasks, std::uint64_t{0});
  QCOMPARE(released.activeTasks, std::uint64_t{0});
  QCOMPARE(released.queuedDescriptorBytes, std::uint64_t{0});
  QCOMPARE(released.activeDescriptorBytes, std::uint64_t{0});
  QCOMPARE(released.activeOutstandingReadBufferBytes, std::uint64_t{0});
  QCOMPARE(released.admittedMemoryBytes, std::uint64_t{0});

  std::promise<void> yieldedReservationReleased;
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 1, .queuedDescriptorBytes = 640, .outstandingReadBufferBytes = 0},
      [&yieldedReservationReleased](Governor::Permit) { yieldedReservationReleased.set_value(); }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(yieldedReservationReleased.get_future().wait_for(2s) == std::future_status::ready);
  QVERIFY(scheduler.waitForIdle(2s));
}

void ResourceGovernorTests::schedulerCancellationRetiresActiveYieldExactlyOnce()
{
  Scheduler::Config config;
  config.hardwareConcurrency = 2;
  config.workerCount = 1;
  config.queuedDescriptorBytesLimit = 512;
  config.governorLimits.globalQueuedMemoryBytes = 512;
  config.governorLimits.perVolumeOutstandingBytes = 512;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:cancel-yield"),
      .rootPath = QStringLiteral("D:\\scope"),
      .volumeClass = Governor::VolumeClass::Rotational}})));

  std::promise<void> started;
  std::promise<void> release;
  const std::shared_future<void> releaseFuture = release.get_future().share();
  std::atomic_int runs = 0;
  std::atomic_int cancellations = 0;
  QCOMPARE(
    scheduler.submitResumable(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 256, .outstandingReadBufferBytes = 128},
      [&](Governor::Permit) {
        runs.fetch_add(1, std::memory_order_relaxed);
        started.set_value();
        releaseFuture.wait();
        return Scheduler::TaskDisposition::Yield;
      },
      [&]() { cancellations.fetch_add(1, std::memory_order_relaxed); }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(started.get_future().wait_for(2s) == std::future_status::ready);

  const Scheduler::TelemetrySnapshot active = scheduler.telemetrySnapshot();
  QCOMPARE(active.queuedDescriptorBytes, std::uint64_t{0});
  QCOMPARE(active.activeDescriptorBytes, std::uint64_t{256});
  QCOMPARE(active.activeOutstandingReadBufferBytes, std::uint64_t{128});
  QCOMPARE(active.admittedMemoryBytes, std::uint64_t{384});

  scheduler.cancelPending();
  const Scheduler::TelemetrySnapshot cancelling = scheduler.telemetrySnapshot();
  QCOMPARE(cancelling.activeDescriptorBytes, std::uint64_t{256});
  QCOMPARE(cancelling.activeOutstandingReadBufferBytes, std::uint64_t{128});
  QCOMPARE(cancelling.admittedMemoryBytes, std::uint64_t{384});
  release.set_value();
  QVERIFY(scheduler.waitForIdle(2s));
  const Scheduler::TelemetrySnapshot released = scheduler.telemetrySnapshot();

  QCOMPARE(runs.load(), 1);
  QTRY_COMPARE_WITH_TIMEOUT(cancellations.load(), 1, 2000);
  QCOMPARE(cancellations.load(), 1);
  QCOMPARE(released.queuedDescriptorBytes, std::uint64_t{0});
  QCOMPARE(released.activeDescriptorBytes, std::uint64_t{0});
  QCOMPARE(released.activeOutstandingReadBufferBytes, std::uint64_t{0});
  QCOMPARE(released.admittedMemoryBytes, std::uint64_t{0});

  std::promise<void> cancellationReservationReleased;
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 512, .outstandingReadBufferBytes = 0},
      [&cancellationReservationReleased](Governor::Permit) {
        cancellationReservationReleased.set_value();
      }),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(cancellationReservationReleased.get_future().wait_for(2s) == std::future_status::ready);
  QVERIFY(scheduler.waitForIdle(2s));
  scheduler.close();
}

void ResourceGovernorTests::schedulerCancelsPendingCallbacksPromptly()
{
  Scheduler::Config config;
  config.hardwareConcurrency = 2;
  config.workerCount = 1;
  config.governorLimits.rotationalReaders = 1;
  Scheduler scheduler(config);
  QVERIFY(scheduler.configure(
    VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:cancel"),
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Rotational,
    }})));

  std::promise<void> activeStarted;
  std::promise<void> releaseActive;
  const std::shared_future<void> releaseFuture = releaseActive.get_future().share();
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [&activeStarted, releaseFuture](Governor::Permit) {
        activeStarted.set_value();
        releaseFuture.wait();
      }),
    Scheduler::SubmitOutcome::Accepted);

  const bool active = activeStarted.get_future().wait_for(2s) == std::future_status::ready;
  std::atomic_bool pendingRan = false;
  std::promise<void> cancelled;
  std::future<void> cancelledFuture = cancelled.get_future();
  Scheduler::SubmitOutcome pendingOutcome = Scheduler::SubmitOutcome::NotConfigured;
  bool callbackPrompt = false;
  std::chrono::steady_clock::duration cancellationElapsed{};
  if (active)
  {
    pendingOutcome = scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [&pendingRan](Governor::Permit) { pendingRan.store(true, std::memory_order_release); },
      [&cancelled]() { cancelled.set_value(); });
    const auto started = std::chrono::steady_clock::now();
    scheduler.cancelPending();
    callbackPrompt = cancelledFuture.wait_for(500ms) == std::future_status::ready;
    cancellationElapsed = std::chrono::steady_clock::now() - started;
  }
  releaseActive.set_value();
  const bool becameIdle = scheduler.waitForIdle(2s);
  scheduler.close();

  QVERIFY(active);
  QCOMPARE(pendingOutcome, Scheduler::SubmitOutcome::Accepted);
  QVERIFY(callbackPrompt);
  QVERIFY(cancellationElapsed < 500ms);
  QVERIFY(!pendingRan.load(std::memory_order_acquire));
  QVERIFY(becameIdle);
}

void ResourceGovernorTests::schedulerTelemetryResetsForEachConfiguredScan()
{
  Scheduler::Config config;
  config.hardwareConcurrency = 2;
  config.workerCount = 1;
  Scheduler scheduler(config);
  const auto plan = []() {
    return VolumePlan::fromResolvedScopes({VolumePlan::ResolvedScope{
      .scopeIndex = 0,
      .deviceKey = QStringLiteral("device:reset"),
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Rotational,
    }});
  };

  QVERIFY(scheduler.configure(plan()));
  QCOMPARE(
    scheduler.submit(
      Scheduler::TaskRequest{
        .scopeIndex = 0, .queuedDescriptorBytes = 1, .outstandingReadBufferBytes = 1},
      [](Governor::Permit) {}),
    Scheduler::SubmitOutcome::Accepted);
  QVERIFY(scheduler.waitForIdle(2s));
  QCOMPARE(scheduler.telemetrySnapshot().completedTasks, std::uint64_t{1});

  QVERIFY(scheduler.configure(plan()));
  const Scheduler::TelemetrySnapshot reset = scheduler.telemetrySnapshot();
  QCOMPARE(reset.completedTasks, std::uint64_t{0});
  QCOMPARE(reset.failedTasks, std::uint64_t{0});
  QCOMPARE(reset.rejectedTasks, std::uint64_t{0});
  QCOMPARE(reset.queuedTasks, std::uint64_t{0});
  QCOMPARE(reset.activeTasks, std::uint64_t{0});
  scheduler.close();
}

void ResourceGovernorTests::volumeReaderLimitQueuesAndWakesInFifoOrder()
{
  Governor::Limits limits;
  limits.nvmeReaders = 1;
  Governor governor(limits);
  const QString volumeKey = QStringLiteral("test:nvme");
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = volumeKey,
      .rootPath = QStringLiteral("C:\\"),
      .volumeClass = Governor::VolumeClass::Nvme}));

  auto first = governor.reserveWork(requestFor(volumeKey, 1, 1, true));
  auto second = governor.reserveWork(requestFor(volumeKey, 1, 1, true));
  auto third = governor.reserveWork(requestFor(volumeKey, 1, 1, true));
  QVERIFY(first && second && third);
  QCOMPARE(first.permit.beginRead(), Governor::AcquireOutcome::Acquired);

  std::atomic_int sequence = 0;
  auto secondFuture =
    std::async(std::launch::async, [permit = std::move(second.permit), &sequence]() mutable {
      const Governor::AcquireOutcome outcome = permit.beginRead();
      const int order = outcome == Governor::AcquireOutcome::Acquired
                          ? sequence.fetch_add(1, std::memory_order_acq_rel) + 1
                          : -1;
      permit.release();
      return order;
    });
  QTRY_COMPARE_WITH_TIMEOUT(governor.telemetrySnapshot().waitingReaders, std::uint64_t{1}, 1000);
  auto thirdFuture =
    std::async(std::launch::async, [permit = std::move(third.permit), &sequence]() mutable {
      const Governor::AcquireOutcome outcome = permit.beginRead();
      const int order = outcome == Governor::AcquireOutcome::Acquired
                          ? sequence.fetch_add(1, std::memory_order_acq_rel) + 1
                          : -1;
      permit.release();
      return order;
    });

  QTRY_COMPARE_WITH_TIMEOUT(governor.telemetrySnapshot().waitingReaders, std::uint64_t{2}, 1000);
  first.permit.release();
  QVERIFY(secondFuture.wait_for(2s) == std::future_status::ready);
  QVERIFY(thirdFuture.wait_for(2s) == std::future_status::ready);
  QCOMPARE(secondFuture.get(), 1);
  QCOMPARE(thirdFuture.get(), 2);
}

void ResourceGovernorTests::blockedReservationCancelsPromptly()
{
  Governor::Limits limits;
  limits.globalQueuedMemoryBytes = 1024;
  Governor governor(limits);
  const QString volumeKey = QStringLiteral("test:cancel");
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = volumeKey,
      .rootPath = QStringLiteral("C:\\"),
      .volumeClass = Governor::VolumeClass::FixedSsd}));

  auto held = governor.reserveWork(requestFor(volumeKey, 1024, 0, false));
  QVERIFY(held);
  std::atomic_bool cancelled = false;
  auto waiting = std::async(std::launch::async, [&]() {
    return governor.reserveWork(requestFor(volumeKey, 512, 0, false), &cancelled).outcome;
  });
  QTRY_COMPARE_WITH_TIMEOUT(
    governor.telemetrySnapshot().waitingReservations, std::uint64_t{1}, 1000);

  const auto started = std::chrono::steady_clock::now();
  cancelled.store(true, std::memory_order_release);
  governor.notifyWaiters();
  QVERIFY(waiting.wait_for(500ms) == std::future_status::ready);
  QCOMPARE(waiting.get(), Governor::AcquireOutcome::Cancelled);
  QVERIFY(std::chrono::steady_clock::now() - started < 500ms);
  held.permit.release();
}

void ResourceGovernorTests::blockedReservationStopTokenCancelsWithoutExplicitNotify()
{
  Governor::Limits limits;
  limits.globalQueuedMemoryBytes = 1024;
  Governor governor(limits);
  const QString volumeKey = QStringLiteral("test:stop-token-reservation");
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = volumeKey,
      .rootPath = QStringLiteral("C:\\"),
      .volumeClass = Governor::VolumeClass::FixedSsd}));

  auto held = governor.reserveWork(requestFor(volumeKey, 1024, 0, false));
  QVERIFY(held);
  std::stop_source stopSource;
  auto waiting = std::async(std::launch::async, [&]() {
    return governor.reserveWork(requestFor(volumeKey, 512, 0, false), stopSource.get_token())
      .outcome;
  });
  const auto cleanup = qScopeGuard([&]() {
    stopSource.request_stop();
    held.permit.release();
    governor.notifyWaiters();
  });
  QTRY_COMPARE_WITH_TIMEOUT(
    governor.telemetrySnapshot().waitingReservations, std::uint64_t{1}, 1000);

  const auto started = std::chrono::steady_clock::now();
  QVERIFY(stopSource.request_stop());
  QVERIFY(waiting.wait_for(500ms) == std::future_status::ready);
  QCOMPARE(waiting.get(), Governor::AcquireOutcome::Cancelled);
  QVERIFY(std::chrono::steady_clock::now() - started < 500ms);
  QTRY_COMPARE_WITH_TIMEOUT(
    governor.telemetrySnapshot().waitingReservations, std::uint64_t{0}, 500);
}

void ResourceGovernorTests::blockedReaderStopTokenCancelsWithoutExplicitNotify()
{
  Governor::Limits limits;
  limits.rotationalReaders = 1;
  Governor governor(limits);
  const QString volumeKey = QStringLiteral("test:stop-token-reader");
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = volumeKey,
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Rotational}));

  auto active = governor.reserveWork(requestFor(volumeKey, 1, 1, true));
  auto queued = governor.reserveWork(requestFor(volumeKey, 1, 1, true));
  QVERIFY(active && queued);
  QCOMPARE(active.permit.beginRead(), Governor::AcquireOutcome::Acquired);
  std::stop_source stopSource;
  auto waiting = std::async(
    std::launch::async,
    [permit = std::move(queued.permit), stopToken = stopSource.get_token()]() mutable {
      return permit.beginRead(std::move(stopToken));
    });
  const auto cleanup = qScopeGuard([&]() {
    stopSource.request_stop();
    active.permit.release();
    governor.notifyWaiters();
  });
  QTRY_COMPARE_WITH_TIMEOUT(governor.telemetrySnapshot().waitingReaders, std::uint64_t{1}, 1000);

  const auto started = std::chrono::steady_clock::now();
  QVERIFY(stopSource.request_stop());
  QVERIFY(waiting.wait_for(500ms) == std::future_status::ready);
  QCOMPARE(waiting.get(), Governor::AcquireOutcome::Cancelled);
  QVERIFY(std::chrono::steady_clock::now() - started < 500ms);
  QTRY_COMPARE_WITH_TIMEOUT(governor.telemetrySnapshot().waitingReaders, std::uint64_t{0}, 500);
  const Governor::TelemetrySnapshot telemetry = governor.telemetrySnapshot();
  QCOMPARE(telemetry.activePermits, std::uint64_t{1});
  QCOMPARE(telemetry.activeReaders, std::uint64_t{1});
}

void ResourceGovernorTests::closeWakesReaderWaiters()
{
  Governor::Limits limits;
  limits.rotationalReaders = 1;
  Governor governor(limits);
  const QString volumeKey = QStringLiteral("test:hdd");
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = volumeKey,
      .rootPath = QStringLiteral("D:\\"),
      .volumeClass = Governor::VolumeClass::Rotational}));

  auto active = governor.reserveWork(requestFor(volumeKey, 1, 1, true));
  auto queued = governor.reserveWork(requestFor(volumeKey, 1, 1, true));
  QVERIFY(active && queued);
  QCOMPARE(active.permit.beginRead(), Governor::AcquireOutcome::Acquired);
  auto waiting = std::async(std::launch::async, [permit = std::move(queued.permit)]() mutable {
    return permit.beginRead();
  });
  QTRY_COMPARE_WITH_TIMEOUT(governor.telemetrySnapshot().waitingReaders, std::uint64_t{1}, 1000);
  governor.close();
  QVERIFY(waiting.wait_for(500ms) == std::future_status::ready);
  QCOMPARE(waiting.get(), Governor::AcquireOutcome::Closed);
  active.permit.release();
}

void ResourceGovernorTests::nativeReadTelemetryExcludesCpuGaps()
{
  Governor governor;
  const QString volumeKey = QStringLiteral("test:native-read-gaps");
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = volumeKey,
      .rootPath = QStringLiteral("C:\\"),
      .volumeClass = Governor::VolumeClass::Unknown}));

  TestClock::time_point nextRead = TestClock::time_point{} + 1s;
  recordSerialReads(governor, volumeKey, 16, 1024ULL * 1024ULL, 10ms, &nextRead, 90ms);

  const Governor::VolumeTelemetry telemetry = governor.telemetrySnapshot().volumes.constFirst();
  QCOMPARE(telemetry.readSampleCount, std::uint64_t{16});
  QCOMPARE(telemetry.sampledReadNanoseconds, std::uint64_t{160'000'000});
  QCOMPARE(telemetry.recentReadBytesPerSecond, std::uint64_t{104'857'600});
  QCOMPARE(telemetry.p95NanosecondsPerMiB, std::uint64_t{10'000'000});
}

void ResourceGovernorTests::nativeReadTelemetryScalesSubMiBReadsByActualBytes()
{
  Governor governor;
  const QString volumeKey = QStringLiteral("test:native-read-sub-mib");
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = volumeKey,
      .rootPath = QStringLiteral("C:\\"),
      .volumeClass = Governor::VolumeClass::Unknown}));

  const TestClock::time_point startedAt = TestClock::time_point{} + 1s;
  const Governor::ReadSampleResult result =
    governor.recordReadSample(volumeKey, nativeReadSample(512ULL * 1024ULL, startedAt, 10ms));
  QVERIFY(result.accepted);
  QCOMPARE(result.p95NanosecondsPerMiB, std::uint64_t{20'000'000});

  const Governor::VolumeTelemetry telemetry = governor.telemetrySnapshot().volumes.constFirst();
  QCOMPARE(telemetry.sampledReadBytes, std::uint64_t{512ULL * 1024ULL});
  QCOMPARE(telemetry.sampledReadNanoseconds, std::uint64_t{10'000'000});
  QCOMPARE(telemetry.p95NanosecondsPerMiB, std::uint64_t{20'000'000});
}

void ResourceGovernorTests::nativeReadTelemetryUsesNearestRankP95()
{
  Governor governor;
  const QString volumeKey = QStringLiteral("test:native-read-nearest-rank-p95");
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = volumeKey,
      .rootPath = QStringLiteral("C:\\"),
      .volumeClass = Governor::VolumeClass::Unknown}));

  constexpr std::uint64_t BytesPerRead = 2ULL * 1024ULL * 1024ULL;
  TestClock::time_point nextRead = TestClock::time_point{} + 1s;
  recordSerialReads(governor, volumeKey, 30, BytesPerRead, 10ms, &nextRead);
  recordSerialReads(governor, volumeKey, 1, BytesPerRead, 40ms, &nextRead);
  recordSerialReads(governor, volumeKey, 1, BytesPerRead, 80ms, &nextRead);

  const Governor::VolumeTelemetry telemetry = governor.telemetrySnapshot().volumes.constFirst();
  QCOMPARE(telemetry.readSampleCount, std::uint64_t{32});
  QCOMPARE(telemetry.sampledReadBytes, std::uint64_t{64ULL * 1024ULL * 1024ULL});
  // nearest-rank p95 = ceil(0.95 * 32) = the 31st ordered sample
  QCOMPARE(telemetry.p95NanosecondsPerMiB, std::uint64_t{20'000'000});
}

void ResourceGovernorTests::nativeReadTelemetryMergesNestedOutOfOrderIntervals()
{
  Governor governor;
  const QString volumeKey = QStringLiteral("test:native-read-overlap");
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = volumeKey,
      .rootPath = QStringLiteral("C:\\"),
      .volumeClass = Governor::VolumeClass::Unknown}));

  const TestClock::time_point origin = TestClock::time_point{} + 1s;
  const std::array<std::pair<int, int>, 16> intervals = {
    std::pair{24, 30},
    std::pair{2, 4},
    std::pair{0, 20},
    std::pair{21, 25},
    std::pair{19, 21},
    std::pair{8, 12},
    std::pair{4, 9},
    std::pair{12, 16},
    std::pair{16, 19},
    std::pair{1, 3},
    std::pair{5, 7},
    std::pair{10, 14},
    std::pair{14, 18},
    std::pair{22, 23},
    std::pair{26, 28},
    std::pair{28, 29},
  };
  for (const auto [startMilliseconds, endMilliseconds] : intervals)
  {
    const Governor::ReadSampleResult recorded = governor.recordReadSample(
      volumeKey,
      Governor::NativeReadSample{
        .bytesRead = 1024ULL * 1024ULL,
        .startedAt = origin + std::chrono::milliseconds(startMilliseconds),
        .completedAt = origin + std::chrono::milliseconds(endMilliseconds)});
    QVERIFY(recorded.accepted);
  }

  const Governor::VolumeTelemetry telemetry = governor.telemetrySnapshot().volumes.constFirst();
  QCOMPARE(telemetry.readSampleCount, std::uint64_t{16});
  QCOMPARE(telemetry.sampledReadBytes, std::uint64_t{16ULL * 1024ULL * 1024ULL});
  QCOMPARE(telemetry.recentReadBytesPerSecond, std::uint64_t{559'240'533});
}

void ResourceGovernorTests::nativeReadTelemetryRejectsInvalidIntervals()
{
  Governor governor;
  const QString volumeKey = QStringLiteral("test:native-read-invalid");
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = volumeKey,
      .rootPath = QStringLiteral("C:\\"),
      .volumeClass = Governor::VolumeClass::Unknown}));

  const TestClock::time_point origin = TestClock::time_point{} + 1s;
  QVERIFY(!governor
             .recordReadSample(
               volumeKey,
               Governor::NativeReadSample{
                 .bytesRead = 0, .startedAt = origin, .completedAt = origin + 1ms})
             .accepted);
  QVERIFY(
    !governor
       .recordReadSample(
         volumeKey,
         Governor::NativeReadSample{.bytesRead = 1, .startedAt = origin, .completedAt = origin})
       .accepted);
  QVERIFY(!governor
             .recordReadSample(
               volumeKey,
               Governor::NativeReadSample{
                 .bytesRead = 1, .startedAt = origin + 1ms, .completedAt = origin})
             .accepted);
  QVERIFY(!governor
             .recordReadSample(
               QStringLiteral("test:not-registered"),
               Governor::NativeReadSample{
                 .bytesRead = 1, .startedAt = origin, .completedAt = origin + 1ms})
             .accepted);

  const Governor::VolumeTelemetry telemetry = governor.telemetrySnapshot().volumes.constFirst();
  QCOMPARE(telemetry.readSampleCount, std::uint64_t{0});
  QCOMPARE(telemetry.sampledReadBytes, std::uint64_t{0});
  QCOMPARE(telemetry.recentReadBytesPerSecond, std::uint64_t{0});
}

void ResourceGovernorTests::nativeReadTelemetryRejectsSamplesAfterClose()
{
  Governor governor;
  const QString volumeKey = QStringLiteral("test:native-read-after-close");
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = volumeKey,
      .rootPath = QStringLiteral("C:\\"),
      .volumeClass = Governor::VolumeClass::Unknown}));

  const TestClock::time_point origin = TestClock::time_point{} + 1s;
  const auto accepted =
    governor.recordReadSample(volumeKey, nativeReadSample(1024ULL, origin, 1ms));
  QVERIFY(accepted.accepted);
  governor.close();
  QVERIFY(governor.isClosed());

  const auto rejected =
    governor.recordReadSample(volumeKey, nativeReadSample(2048ULL, origin + 2ms, 1ms));
  QVERIFY(!rejected.accepted);

  const Governor::VolumeTelemetry telemetry = governor.telemetrySnapshot().volumes.constFirst();
  QCOMPARE(telemetry.readSampleCount, std::uint64_t{1});
  QCOMPARE(telemetry.sampledReadBytes, std::uint64_t{1024});
  QCOMPARE(telemetry.sampledReadNanoseconds, std::uint64_t{1'000'000});
}

void ResourceGovernorTests::adaptiveReaderLimitUsesBoundedLatencyWindows()
{
  Governor::Limits limits;
  limits.nvmeReaders = 2;
  Governor governor(limits);
  const QString volumeKey = QStringLiteral("test:adaptive");
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = volumeKey,
      .rootPath = QStringLiteral("C:\\"),
      .volumeClass = Governor::VolumeClass::Nvme}));

  auto first = governor.reserveWork(requestFor(volumeKey, 1, 1, true));
  auto second = governor.reserveWork(requestFor(volumeKey, 1, 1, true));
  QVERIFY(first && second);
  QCOMPARE(first.permit.beginRead(), Governor::AcquireOutcome::Acquired);
  QCOMPARE(second.permit.beginRead(), Governor::AcquireOutcome::Acquired);
  TestClock::time_point nextRead = TestClock::time_point{} + 1s;
  recordSerialReads(governor, volumeKey, 32, 8ULL * 1024ULL * 1024ULL, 32ms, &nextRead);

  Governor::TelemetrySnapshot telemetry = governor.telemetrySnapshot();
  QCOMPARE(telemetry.volumes.size(), qsizetype{1});
  QCOMPARE(telemetry.volumes.constFirst().readerLimit, std::uint32_t{2});
  QCOMPARE(telemetry.volumes.constFirst().readSampleCount, std::uint64_t{32});
  QVERIFY(telemetry.volumes.constFirst().p95NanosecondsPerMiB <= 8'000'000ULL);

  recordSerialReads(governor, volumeKey, 16, 8ULL * 1024ULL * 1024ULL, 32ms, &nextRead);
  telemetry = governor.telemetrySnapshot();
  QCOMPARE(telemetry.volumes.constFirst().readerLimit, std::uint32_t{3});

  auto third = governor.reserveWork(requestFor(volumeKey, 1, 1, true));
  QVERIFY(third);
  QCOMPARE(third.permit.beginRead(), Governor::AcquireOutcome::Acquired);

  // The provisional third reader is retained only when the following window
  // proves at least five percent more throughput without a p95 regression.
  recordSerialReads(governor, volumeKey, 16, 8ULL * 1024ULL * 1024ULL, 20ms, &nextRead);
  telemetry = governor.telemetrySnapshot();
  QCOMPARE(telemetry.volumes.constFirst().readerLimit, std::uint32_t{3});

  recordSerialReads(governor, volumeKey, 16, 1024ULL * 1024ULL, 200ms, &nextRead);
  telemetry = governor.telemetrySnapshot();
  QCOMPARE(telemetry.volumes.constFirst().readerLimit, std::uint32_t{2});
  QCOMPARE(telemetry.volumes.constFirst().readSampleCount, std::uint64_t{80});
  first.permit.release();
  second.permit.release();
  third.permit.release();
}

void ResourceGovernorTests::adaptiveReaderLimitRequiresTwoQualifiedWindowsAfterBothFloors()
{
  Governor::Limits limits;
  limits.usbSsdReaders = 2;
  Governor governor(limits);
  const QString volumeKey = QStringLiteral("test:adaptive-byte-floor");
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = volumeKey,
      .rootPath = QStringLiteral("G:\\"),
      .volumeClass = Governor::VolumeClass::UsbSsd}));

  auto first = governor.reserveWork(requestFor(volumeKey, 1, 1, true));
  auto second = governor.reserveWork(requestFor(volumeKey, 1, 1, true));
  QVERIFY(first && second);
  QCOMPARE(first.permit.beginRead(), Governor::AcquireOutcome::Acquired);
  QCOMPARE(second.permit.beginRead(), Governor::AcquireOutcome::Acquired);

  TestClock::time_point nextRead = TestClock::time_point{} + 1s;
  recordSerialReads(governor, volumeKey, 32, 1024ULL * 1024ULL, 4ms, &nextRead);
  QCOMPARE(governor.telemetrySnapshot().volumes.constFirst().readerLimit, std::uint32_t{2});
  recordSerialReads(governor, volumeKey, 16, 1024ULL * 1024ULL, 4ms, &nextRead);
  QCOMPARE(governor.telemetrySnapshot().volumes.constFirst().readerLimit, std::uint32_t{2});
  recordSerialReads(governor, volumeKey, 15, 1024ULL * 1024ULL, 4ms, &nextRead);
  QCOMPARE(governor.telemetrySnapshot().volumes.constFirst().readerLimit, std::uint32_t{2});
  recordSerialReads(governor, volumeKey, 1, 1024ULL * 1024ULL, 4ms, &nextRead);
  QCOMPARE(governor.telemetrySnapshot().volumes.constFirst().readerLimit, std::uint32_t{2});
  recordSerialReads(governor, volumeKey, 15, 1024ULL * 1024ULL, 4ms, &nextRead);
  QCOMPARE(governor.telemetrySnapshot().volumes.constFirst().readerLimit, std::uint32_t{2});
  recordSerialReads(governor, volumeKey, 1, 1024ULL * 1024ULL, 4ms, &nextRead);
  QCOMPARE(governor.telemetrySnapshot().volumes.constFirst().readerLimit, std::uint32_t{3});

  first.permit.release();
  second.permit.release();
}

void ResourceGovernorTests::adaptiveReaderTrialRetainsAggregateGainFromOverlappingReads()
{
  Governor::Limits limits;
  limits.nvmeReaders = 2;
  Governor governor(limits);
  const QString volumeKey = QStringLiteral("test:overlapping-adaptation");
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = volumeKey,
      .rootPath = QStringLiteral("C:\\"),
      .volumeClass = Governor::VolumeClass::Nvme}));

  auto first = governor.reserveWork(requestFor(volumeKey, 1, 1, true));
  auto second = governor.reserveWork(requestFor(volumeKey, 1, 1, true));
  QVERIFY(first && second);
  QCOMPARE(first.permit.beginRead(), Governor::AcquireOutcome::Acquired);
  QCOMPARE(second.permit.beginRead(), Governor::AcquireOutcome::Acquired);

  constexpr std::uint64_t BytesPerRead = 8ULL * 1024ULL * 1024ULL;
  constexpr auto ReadDuration = 12ms;
  TestClock::time_point nextRead = TestClock::time_point{} + 1s;
  recordConcurrentReads(governor, volumeKey, 2, 32, BytesPerRead, ReadDuration, &nextRead);
  recordConcurrentReads(governor, volumeKey, 2, 16, BytesPerRead, ReadDuration, &nextRead);
  QCOMPARE(governor.telemetrySnapshot().volumes.constFirst().readerLimit, std::uint32_t{3});

  auto third = governor.reserveWork(requestFor(volumeKey, 1, 1, true));
  QVERIFY(third);
  QCOMPARE(third.permit.beginRead(), Governor::AcquireOutcome::Acquired);
  recordConcurrentReads(governor, volumeKey, 3, 16, BytesPerRead, ReadDuration, &nextRead);

  const Governor::VolumeTelemetry telemetry = governor.telemetrySnapshot().volumes.constFirst();
  QCOMPARE(telemetry.readerLimit, std::uint32_t{3});
  QCOMPARE(telemetry.readSampleCount, std::uint64_t{64});
  QCOMPARE(telemetry.p95NanosecondsPerMiB, std::uint64_t{1'500'000});
  first.permit.release();
  second.permit.release();
  third.permit.release();
}

void ResourceGovernorTests::adaptiveReaderTrialRollsBackWithoutMeasuredGain()
{
  Governor::Limits limits;
  limits.nvmeReaders = 2;
  Governor governor(limits);
  const QString volumeKey = QStringLiteral("test:trial-rollback");
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = volumeKey,
      .rootPath = QStringLiteral("C:\\"),
      .volumeClass = Governor::VolumeClass::Nvme}));

  auto first = governor.reserveWork(requestFor(volumeKey, 1, 1, true));
  auto second = governor.reserveWork(requestFor(volumeKey, 1, 1, true));
  QVERIFY(first && second);
  QCOMPARE(first.permit.beginRead(), Governor::AcquireOutcome::Acquired);
  QCOMPARE(second.permit.beginRead(), Governor::AcquireOutcome::Acquired);
  TestClock::time_point nextRead = TestClock::time_point{} + 1s;
  recordSerialReads(governor, volumeKey, 48, 8ULL * 1024ULL * 1024ULL, 32ms, &nextRead);
  QCOMPARE(governor.telemetrySnapshot().volumes.constFirst().readerLimit, std::uint32_t{3});

  recordSerialReads(governor, volumeKey, 16, 8ULL * 1024ULL * 1024ULL, 32ms, &nextRead);
  QCOMPARE(governor.telemetrySnapshot().volumes.constFirst().readerLimit, std::uint32_t{2});
  first.permit.release();
  second.permit.release();
}

void ResourceGovernorTests::adaptiveReaderCooldownPreventsTransientRegressionBounce()
{
  Governor::Limits limits;
  limits.nvmeReaders = 1;
  Governor governor(limits);
  const QString volumeKey = QStringLiteral("test:adaptive-cooldown");
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = volumeKey,
      .rootPath = QStringLiteral("C:\\"),
      .volumeClass = Governor::VolumeClass::Nvme}));

  auto first = governor.reserveWork(requestFor(volumeKey, 1, 1, true));
  QVERIFY(first);
  QCOMPARE(first.permit.beginRead(), Governor::AcquireOutcome::Acquired);

  TestClock::time_point nextRead = TestClock::time_point{} + 1s;
  constexpr std::uint64_t BytesPerRead = 8ULL * 1024ULL * 1024ULL;
  recordSerialReads(governor, volumeKey, 32, BytesPerRead, 32ms, &nextRead);
  recordSerialReads(governor, volumeKey, 16, BytesPerRead, 32ms, &nextRead);
  QVERIFY2(
    governor.telemetrySnapshot().volumes.constFirst().readerLimit == std::uint32_t{2},
    "after initial saturated windows");

  auto second = governor.reserveWork(requestFor(volumeKey, 1, 1, true));
  QVERIFY(second);
  QCOMPARE(second.permit.beginRead(), Governor::AcquireOutcome::Acquired);
  // The first +1 trial is proven, which arms the post-change settling
  // interval. A single noisy window must not immediately undo the change.
  recordSerialReads(governor, volumeKey, 16, BytesPerRead, 20ms, &nextRead);
  QVERIFY2(
    governor.telemetrySnapshot().volumes.constFirst().readerLimit == std::uint32_t{2},
    "after successful trial");

  recordSerialReads(governor, volumeKey, 16, BytesPerRead, 30ms, &nextRead);
  QVERIFY2(
    governor.telemetrySnapshot().volumes.constFirst().readerLimit == std::uint32_t{2},
    "after first regression");

  // A second consecutive regressed window is enough to protect the volume,
  // but the four-window/eight-second cooldown prevents an immediate +1/-1
  // oscillation while the reduced limit re-establishes a clean baseline.
  recordSerialReads(governor, volumeKey, 16, BytesPerRead, 30ms, &nextRead);
  QVERIFY2(
    governor.telemetrySnapshot().volumes.constFirst().readerLimit == std::uint32_t{1},
    "after second regression");

  recordSerialReads(governor, volumeKey, 48, BytesPerRead, 200ms, &nextRead);
  QVERIFY2(
    governor.telemetrySnapshot().volumes.constFirst().readerLimit == std::uint32_t{1},
    "during cooldown");

  // Once both floors have elapsed, two new stable windows may start one fresh
  // trial again. This proves the hysteresis is a delay, not a permanent cap.
  recordSerialReads(governor, volumeKey, 16, BytesPerRead, 200ms, &nextRead);
  QVERIFY2(
    governor.telemetrySnapshot().volumes.constFirst().readerLimit == std::uint32_t{1},
    "first post-cooldown window");
  recordSerialReads(governor, volumeKey, 16, BytesPerRead, 200ms, &nextRead);
  QVERIFY2(
    governor.telemetrySnapshot().volumes.constFirst().readerLimit == std::uint32_t{2},
    "second post-cooldown window");

  first.permit.release();
  second.permit.release();
}

void ResourceGovernorTests::readFailureImmediatelyDownshiftsAdaptiveStorage()
{
  Governor governor;
  const QString volumeKey = QStringLiteral("test:failure-downshift");
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = volumeKey,
      .rootPath = QStringLiteral("C:\\"),
      .volumeClass = Governor::VolumeClass::Nvme}));
  QCOMPARE(governor.telemetrySnapshot().volumes.constFirst().readerLimit, std::uint32_t{4});

  governor.recordReadFailure(volumeKey);
  Governor::VolumeTelemetry telemetry = governor.telemetrySnapshot().volumes.constFirst();
  QCOMPARE(telemetry.readerLimit, std::uint32_t{3});

  governor.recordReadFailure(volumeKey);
  governor.recordReadFailure(volumeKey);
  governor.recordReadFailure(volumeKey);
  governor.recordReadFailure(volumeKey);
  telemetry = governor.telemetrySnapshot().volumes.constFirst();
  QCOMPARE(telemetry.readerLimit, std::uint32_t{1});
}

void ResourceGovernorTests::readFailureCooldownStartsAtFailureTime()
{
  Governor::Limits limits;
  limits.nvmeReaders = 1;
  Governor governor(limits);
  const QString volumeKey = QStringLiteral("test:failure-cooldown-origin");
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = volumeKey,
      .rootPath = QStringLiteral("C:\\"),
      .volumeClass = Governor::VolumeClass::Nvme}));

  auto reader = governor.reserveWork(requestFor(volumeKey, 1, 1, true));
  QVERIFY(reader);
  QCOMPARE(reader.permit.beginRead(), Governor::AcquireOutcome::Acquired);

  // Build enough clean evidence to promote from the conservative seed of one
  // reader to two.  The synthetic timestamps deliberately look old relative
  // to the real failure clock below, as they do in deterministic governor
  // tests; a stale sample must never make the failure cooldown already expire.
  TestClock::time_point oldSamples = TestClock::time_point{} + 1s;
  constexpr std::uint64_t BytesPerRead = 8ULL * 1024ULL * 1024ULL;
  recordSerialReads(governor, volumeKey, 48, BytesPerRead, 32ms, &oldSamples);
  QCOMPARE(governor.telemetrySnapshot().volumes.constFirst().readerLimit, std::uint32_t{2});

  governor.recordReadFailure(volumeKey);
  QCOMPARE(governor.telemetrySnapshot().volumes.constFirst().readerLimit, std::uint32_t{1});

  // These samples are only about one second after the real failure.  The
  // sample-count floor has elapsed, but the eight-second wall-clock floor has
  // not.  A cooldown based on the stale old sample timestamp would promote
  // here; one based on the failure timestamp must keep the floor at one.
  TestClock::time_point samplesAfterFailure = std::chrono::steady_clock::now() + 1s;
  recordSerialReads(governor, volumeKey, 32, BytesPerRead, 1ms, &samplesAfterFailure);
  QCOMPARE(governor.telemetrySnapshot().volumes.constFirst().readerLimit, std::uint32_t{1});

  reader.permit.release();
}

void ResourceGovernorTests::singleReadFailureDoesNotCascadeAcrossPostFailureWindow()
{
  Governor::Limits limits;
  limits.nvmeReaders = 2;
  Governor governor(limits);
  const QString volumeKey = QStringLiteral("test:single-failure-rebase");
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = volumeKey,
      .rootPath = QStringLiteral("C:\\"),
      .volumeClass = Governor::VolumeClass::Nvme}));

  auto first = governor.reserveWork(requestFor(volumeKey, 1, 1, true));
  auto second = governor.reserveWork(requestFor(volumeKey, 1, 1, true));
  QVERIFY(first && second);
  QCOMPARE(first.permit.beginRead(), Governor::AcquireOutcome::Acquired);
  QCOMPARE(second.permit.beginRead(), Governor::AcquireOutcome::Acquired);

  constexpr std::uint64_t BytesPerRead = 8ULL * 1024ULL * 1024ULL;
  TestClock::time_point nextRead = TestClock::time_point{} + 1s;
  recordSerialReads(governor, volumeKey, 32, BytesPerRead, 32ms, &nextRead);
  recordSerialReads(governor, volumeKey, 16, BytesPerRead, 32ms, &nextRead);
  QCOMPARE(governor.telemetrySnapshot().volumes.constFirst().readerLimit, std::uint32_t{3});

  auto third = governor.reserveWork(requestFor(volumeKey, 1, 1, true));
  QVERIFY(third);
  QCOMPARE(third.permit.beginRead(), Governor::AcquireOutcome::Acquired);
  recordConcurrentReads(governor, volumeKey, 3, 16, BytesPerRead, 32ms, &nextRead);
  QCOMPARE(governor.telemetrySnapshot().volumes.constFirst().readerLimit, std::uint32_t{3});
  recordConcurrentReads(governor, volumeKey, 3, 15, BytesPerRead, 32ms, &nextRead);

  governor.recordReadFailure(volumeKey);
  Governor::VolumeTelemetry telemetry = governor.telemetrySnapshot().volumes.constFirst();
  QCOMPARE(telemetry.readerLimit, std::uint32_t{2});
  QCOMPARE(telemetry.readSampleCount, std::uint64_t{79});
  QCOMPARE(telemetry.ioFailures, std::uint64_t{1});
  third.permit.release();

  recordConcurrentReads(governor, volumeKey, 2, 17, 1024ULL * 1024ULL, 200ms, &nextRead);
  telemetry = governor.telemetrySnapshot().volumes.constFirst();
  QCOMPARE(telemetry.readerLimit, std::uint32_t{2});
  QCOMPARE(telemetry.readSampleCount, std::uint64_t{96});
  QCOMPARE(telemetry.ioFailures, std::uint64_t{1});
  first.permit.release();
  second.permit.release();
}

void ResourceGovernorTests::telemetryDownshiftRebasesAtReducedReaderLimit()
{
  Governor::Limits limits;
  limits.nvmeReaders = 2;
  Governor governor(limits);
  const QString volumeKey = QStringLiteral("test:telemetry-downshift-rebase");
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = volumeKey,
      .rootPath = QStringLiteral("C:\\"),
      .volumeClass = Governor::VolumeClass::Nvme}));

  auto first = governor.reserveWork(requestFor(volumeKey, 1, 1, true));
  auto second = governor.reserveWork(requestFor(volumeKey, 1, 1, true));
  QVERIFY(first && second);
  QCOMPARE(first.permit.beginRead(), Governor::AcquireOutcome::Acquired);
  QCOMPARE(second.permit.beginRead(), Governor::AcquireOutcome::Acquired);

  constexpr std::uint64_t BytesPerRead = 8ULL * 1024ULL * 1024ULL;
  TestClock::time_point nextRead = TestClock::time_point{} + 1s;
  recordSerialReads(governor, volumeKey, 32, BytesPerRead, 32ms, &nextRead);
  recordSerialReads(governor, volumeKey, 16, BytesPerRead, 32ms, &nextRead);
  QCOMPARE(governor.telemetrySnapshot().volumes.constFirst().readerLimit, std::uint32_t{3});

  auto third = governor.reserveWork(requestFor(volumeKey, 1, 1, true));
  QVERIFY(third);
  QCOMPARE(third.permit.beginRead(), Governor::AcquireOutcome::Acquired);
  recordConcurrentReads(governor, volumeKey, 3, 16, BytesPerRead, 32ms, &nextRead);
  QCOMPARE(governor.telemetrySnapshot().volumes.constFirst().readerLimit, std::uint32_t{3});

  recordConcurrentReads(governor, volumeKey, 3, 16, 1024ULL * 1024ULL, 200ms, &nextRead);
  QCOMPARE(governor.telemetrySnapshot().volumes.constFirst().readerLimit, std::uint32_t{2});
  third.permit.release();

  recordConcurrentReads(governor, volumeKey, 2, 16, 1024ULL * 1024ULL, 200ms, &nextRead);
  const Governor::VolumeTelemetry telemetry = governor.telemetrySnapshot().volumes.constFirst();
  QCOMPARE(telemetry.readerLimit, std::uint32_t{2});
  QCOMPARE(telemetry.readSampleCount, std::uint64_t{96});
  first.permit.release();
  second.permit.release();
}

void ResourceGovernorTests::unsaturatedTailDoesNotDownshiftReaderLimit()
{
  Governor::Limits limits;
  limits.nvmeReaders = 2;
  Governor governor(limits);
  const QString volumeKey = QStringLiteral("test:unsaturated-tail");
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = volumeKey,
      .rootPath = QStringLiteral("C:\\"),
      .volumeClass = Governor::VolumeClass::Nvme}));

  auto first = governor.reserveWork(requestFor(volumeKey, 1, 1, true));
  auto second = governor.reserveWork(requestFor(volumeKey, 1, 1, true));
  QVERIFY(first && second);
  QCOMPARE(first.permit.beginRead(), Governor::AcquireOutcome::Acquired);
  QCOMPARE(second.permit.beginRead(), Governor::AcquireOutcome::Acquired);

  constexpr std::uint64_t BytesPerRead = 8ULL * 1024ULL * 1024ULL;
  TestClock::time_point nextRead = TestClock::time_point{} + 1s;
  recordSerialReads(governor, volumeKey, 32, BytesPerRead, 32ms, &nextRead);
  recordSerialReads(governor, volumeKey, 16, BytesPerRead, 32ms, &nextRead);
  QCOMPARE(governor.telemetrySnapshot().volumes.constFirst().readerLimit, std::uint32_t{3});

  auto third = governor.reserveWork(requestFor(volumeKey, 1, 1, true));
  QVERIFY(third);
  QCOMPARE(third.permit.beginRead(), Governor::AcquireOutcome::Acquired);
  recordConcurrentReads(governor, volumeKey, 3, 16, BytesPerRead, 32ms, &nextRead);
  QCOMPARE(governor.telemetrySnapshot().volumes.constFirst().readerLimit, std::uint32_t{3});

  second.permit.release();
  third.permit.release();
  recordSerialReads(governor, volumeKey, 16, 1024ULL * 1024ULL, 200ms, &nextRead);
  const Governor::VolumeTelemetry telemetry = governor.telemetrySnapshot().volumes.constFirst();
  QCOMPARE(telemetry.readerLimit, std::uint32_t{3});
  QCOMPARE(telemetry.activeReaders, std::uint32_t{1});
  QCOMPARE(telemetry.waitingReaders, std::uint64_t{0});
  QCOMPARE(telemetry.readSampleCount, std::uint64_t{80});
  first.permit.release();
}

void ResourceGovernorTests::conservativeStorageClassesNeverAdapt()
{
  // Unknown media now adapts like Rotational; only Network stays single-file.
  for (const auto& [key, volumeClass] :
       {std::pair{QStringLiteral("test:network"), Governor::VolumeClass::Network}})
  {
    Governor governor;
    QVERIFY(governor.registerVolume(
      Governor::VolumeInfo{
        .key = key, .rootPath = QStringLiteral("//fixture/share"), .volumeClass = volumeClass}));

    auto active = governor.reserveWork(requestFor(key, 1, 1, true));
    QVERIFY(active);
    QCOMPARE(active.permit.beginRead(), Governor::AcquireOutcome::Acquired);
    TestClock::time_point nextRead = TestClock::time_point{} + 1s;
    recordSerialReads(governor, key, 96, 8ULL * 1024ULL * 1024ULL, 8ms, &nextRead);
    governor.recordReadFailure(key);
    const Governor::VolumeTelemetry telemetry = governor.telemetrySnapshot().volumes.constFirst();
    QCOMPARE(telemetry.readerLimit, std::uint32_t{1});
    QCOMPARE(telemetry.readSampleCount, std::uint64_t{96});
    QCOMPARE(telemetry.ioFailures, std::uint64_t{1});
    active.permit.release();
  }
}

void ResourceGovernorTests::unknownStorageTrialsOneReaderAndReadFailureRollsItBack()
{
  Governor governor;
  const QString volumeKey = QStringLiteral("test:unknown-trial");
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = volumeKey,
      .rootPath = QStringLiteral("C:\\"),
      .volumeClass = Governor::VolumeClass::Unknown}));
  QCOMPARE(governor.telemetrySnapshot().volumes.constFirst().readerLimit, std::uint32_t{1});

  auto active = governor.reserveWork(requestFor(volumeKey, 1, 1, true));
  QVERIFY(active);
  QCOMPARE(active.permit.beginRead(), Governor::AcquireOutcome::Acquired);

  // One saturated reader with a stable p95: the first qualified window only
  // records a baseline, the second admits the 1 -> 2 trial.
  constexpr std::uint64_t BytesPerRead = 8ULL * 1024ULL * 1024ULL;
  TestClock::time_point nextRead = TestClock::time_point{} + 1s;
  recordSerialReads(governor, volumeKey, 32, BytesPerRead, 32ms, &nextRead);
  QCOMPARE(governor.telemetrySnapshot().volumes.constFirst().readerLimit, std::uint32_t{1});
  recordSerialReads(governor, volumeKey, 16, BytesPerRead, 32ms, &nextRead);
  QCOMPARE(governor.telemetrySnapshot().volumes.constFirst().readerLimit, std::uint32_t{2});

  // An I/O failure during the trial returns to the known-safe reader count.
  governor.recordReadFailure(volumeKey);
  const Governor::VolumeTelemetry telemetry = governor.telemetrySnapshot().volumes.constFirst();
  QCOMPARE(telemetry.readerLimit, std::uint32_t{1});
  QCOMPARE(telemetry.ioFailures, std::uint64_t{1});
  active.permit.release();
}

void ResourceGovernorTests::manualReaderLimitDisablesAdaptation()
{
  Governor governor;
  const QString volumeKey = QStringLiteral("test:manual");
  QVERIFY(governor.registerVolume(
    Governor::VolumeInfo{
      .key = volumeKey,
      .rootPath = QStringLiteral("C:\\"),
      .volumeClass = Governor::VolumeClass::Nvme}));
  QVERIFY(governor.setVolumeReaderLimit(volumeKey, 6));
  TestClock::time_point nextRead = TestClock::time_point{} + 1s;
  recordSerialReads(governor, volumeKey, 64, 1024ULL * 1024ULL, 200ms, &nextRead);
  const Governor::VolumeTelemetry telemetry = governor.telemetrySnapshot().volumes.constFirst();
  QCOMPARE(telemetry.readerLimit, std::uint32_t{6});
  QVERIFY(telemetry.hasReaderLimitOverride);
  QCOMPARE(telemetry.readSampleCount, std::uint64_t{64});
}

QTEST_GUILESS_MAIN(ResourceGovernorTests)

#include "ResourceGovernorTests.moc"
