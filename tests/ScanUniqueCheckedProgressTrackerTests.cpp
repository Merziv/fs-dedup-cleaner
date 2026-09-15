#include "ScanUniqueCheckedProgressTracker.h"

#include <QtTest/QTest>

#include <limits>

namespace {

using Tracker = dedup::ScanUniqueCheckedProgressTracker;
using Context = dedup::ScanUniqueCheckedContext;
using Hint = dedup::ScanUniqueCheckedLeaseHint;
using Token = dedup::ScanUniqueCheckedSlotToken;

constexpr Context kContext{17, 9, 3};

Hint validHint(const Context context = kContext, const int checkedGeneration = 2)
{
  return Hint{
    .context = context,
    .membershipPresentAtLease = true,
    .checkedGenerationAtLeaseKnown = true,
    .checkedGenerationAtLease = checkedGeneration,
  };
}

ScanUniqueCheckedSnapshot durableSnapshot(
  const Context context = kContext,
  const qint64 count = 0,
  const bool known = true)
{
  return ScanUniqueCheckedSnapshot{
    .sessionId = context.sessionId,
    .dataEpoch = context.dataEpoch,
    .generation = context.generation,
    .count = count,
    .known = known,
    .authoritative = true,
    .revision = 1,
  };
}

QByteArray key(const int value)
{
  return QByteArrayLiteral("canonical/path/") + QByteArray::number(value);
}

} // namespace

class ScanUniqueCheckedProgressTrackerTests final : public QObject
{
  Q_OBJECT

private slots:
  void recordsOnlyExplicitlyEligibleCandidates();
  void deduplicatesAcrossSlotsAndAbandonRetractsOnlyPendingKeys();
  void reconcilesReceiptAndKeysAtomically();
  void invalidationRejectsStaleCallbacksAndNewGenerationReopens();
  void boundedSlotsAndKeysRemainBounded();
  void successiveLargeSlotsReleaseCommittedTombstones();
  void lateOlderTokensAreSuppressedUntilRetirement();
  void openEmptySlotsSurviveNewAdmissions();
  void unknownAndSaturatingSnapshotsRemainSafe();
};

void ScanUniqueCheckedProgressTrackerTests::recordsOnlyExplicitlyEligibleCandidates()
{
  Tracker tracker;
  QVERIFY(tracker.bindContext(kContext));
  const auto slot = tracker.beginSlot();
  QVERIFY(slot.has_value());

  Hint missingMembership = validHint();
  missingMembership.membershipPresentAtLease = false;
  QCOMPARE(
    static_cast<int>(tracker.recordCompleted(*slot, key(1), missingMembership)),
    static_cast<int>(dedup::ScanUniqueCheckedRecordResult::Rejected));

  Hint unknownCheckedGeneration = validHint();
  unknownCheckedGeneration.checkedGenerationAtLeaseKnown = false;
  QCOMPARE(
    static_cast<int>(tracker.recordCompleted(*slot, key(2), unknownCheckedGeneration)),
    static_cast<int>(dedup::ScanUniqueCheckedRecordResult::Rejected));

  QCOMPARE(
    static_cast<int>(tracker.recordCompleted(*slot, key(3), validHint(kContext, 3))),
    static_cast<int>(dedup::ScanUniqueCheckedRecordResult::Rejected));

  QCOMPARE(
    static_cast<int>(tracker.recordCompleted(*slot, key(4), validHint(kContext, -1))),
    static_cast<int>(dedup::ScanUniqueCheckedRecordResult::Rejected));
  QCOMPARE(
    static_cast<int>(tracker.recordCompleted(*slot, key(5), validHint(kContext, 4))),
    static_cast<int>(dedup::ScanUniqueCheckedRecordResult::Rejected));

  QCOMPARE(
    static_cast<int>(tracker.recordCompleted(*slot, key(1), validHint())),
    static_cast<int>(dedup::ScanUniqueCheckedRecordResult::Recorded));
  QCOMPARE(
    static_cast<int>(tracker.recordCompleted(*slot, key(1), validHint())),
    static_cast<int>(dedup::ScanUniqueCheckedRecordResult::Duplicate));

  const ScanUniqueCheckedSnapshot provisional = tracker.snapshot();
  QVERIFY(provisional.authoritative);
  QVERIFY(!provisional.known);
  QCOMPARE(provisional.count, qint64{0});
  QCOMPARE(provisional.provisionalCount, qint64{1});
  QCOMPARE(tracker.displayCount(), qint64{1});
  QVERIFY(!tracker.closeSlot(*slot));

  QVERIFY(tracker.reconcileCommitted(*slot, durableSnapshot(kContext, 1), {key(1)}));
  const ScanUniqueCheckedSnapshot committed = tracker.snapshot();
  QVERIFY(committed.authoritative);
  QVERIFY(committed.known);
  QCOMPARE(committed.count, qint64{1});
  QCOMPARE(committed.provisionalCount, qint64{0});
  QCOMPARE(tracker.displayCount(), qint64{1});
  QVERIFY(tracker.closeSlot(*slot));
  QCOMPARE(tracker.activeSlotCount(), 0);
  QCOMPARE(tracker.trackedKeyCount(), 0);
}

void ScanUniqueCheckedProgressTrackerTests::deduplicatesAcrossSlotsAndAbandonRetractsOnlyPendingKeys()
{
  Tracker tracker;
  QVERIFY(tracker.bindContext(kContext));
  const auto first = tracker.beginSlot();
  const auto second = tracker.beginSlot();
  QVERIFY(first.has_value());
  QVERIFY(second.has_value());

  QCOMPARE(
    static_cast<int>(tracker.recordCompleted(*first, key(10), validHint())),
    static_cast<int>(dedup::ScanUniqueCheckedRecordResult::Recorded));
  QCOMPARE(
    static_cast<int>(tracker.recordCompleted(*second, key(11), validHint())),
    static_cast<int>(dedup::ScanUniqueCheckedRecordResult::Recorded));
  QCOMPARE(
    static_cast<int>(tracker.recordCompleted(*second, key(10), validHint())),
    static_cast<int>(dedup::ScanUniqueCheckedRecordResult::Duplicate));
  QCOMPARE(tracker.activeSlotCount(), 2);
  QCOMPARE(tracker.snapshot().provisionalCount, qint64{2});

  QVERIFY(tracker.abandonSlot(*first));
  QCOMPARE(tracker.activeSlotCount(), 1);
  QCOMPARE(tracker.snapshot().provisionalCount, qint64{2});
  QVERIFY(!tracker.abandonSlot(*first));

  // A completed/empty slot does not consume the two-slot pending budget.
  QVERIFY(tracker.reconcileCommitted(*second, durableSnapshot(kContext, 2), {key(10), key(11)}));
  QVERIFY(tracker.closeSlot(*second));
  const auto replacement = tracker.beginSlot();
  QVERIFY(replacement.has_value());
  QVERIFY(tracker.closeSlot(*replacement));
}

void ScanUniqueCheckedProgressTrackerTests::reconcilesReceiptAndKeysAtomically()
{
  Tracker tracker;
  QVERIFY(tracker.bindContext(kContext));
  QVERIFY(tracker.seedDurable(durableSnapshot(kContext, 2), {key(20), key(21)}));
  const auto first = tracker.beginSlot();
  const auto second = tracker.beginSlot();
  QVERIFY(first.has_value());
  QVERIFY(second.has_value());
  QCOMPARE(
    static_cast<int>(tracker.recordCompleted(*first, key(22), validHint())),
    static_cast<int>(dedup::ScanUniqueCheckedRecordResult::Recorded));
  QCOMPARE(
    static_cast<int>(tracker.recordCompleted(*second, key(23), validHint())),
    static_cast<int>(dedup::ScanUniqueCheckedRecordResult::Recorded));

  // A stale durable count is rejected without changing either slot's
  // provisional ownership.
  QVERIFY(!tracker.reconcileCommitted(*first, durableSnapshot(kContext, 1), {key(22)}));
  // A writer may commit a key first observed by the other slot. Reconcile all
  // owners, rather than treating the token that noticed it as exclusive.
  QVERIFY(tracker.reconcileCommitted(*first, durableSnapshot(kContext, 3), {key(23)}));
  QCOMPARE(tracker.snapshot().count, qint64{3});
  QCOMPARE(tracker.snapshot().provisionalCount, qint64{1});

  QVERIFY(tracker.reconcileCommitted(*second, durableSnapshot(kContext, 4), {key(22)}));
  QCOMPARE(tracker.snapshot().count, qint64{4});
  QCOMPARE(tracker.snapshot().provisionalCount, qint64{0});
  QVERIFY(tracker.closeSlot(*first));
  QVERIFY(tracker.closeSlot(*second));
}

void ScanUniqueCheckedProgressTrackerTests::invalidationRejectsStaleCallbacksAndNewGenerationReopens()
{
  Tracker tracker;
  QVERIFY(tracker.bindContext(kContext));
  const auto oldSlot = tracker.beginSlot();
  QVERIFY(oldSlot.has_value());
  QCOMPARE(
    static_cast<int>(tracker.recordCompleted(*oldSlot, key(30), validHint())),
    static_cast<int>(dedup::ScanUniqueCheckedRecordResult::Recorded));
  QVERIFY(tracker.invalidate(kContext));
  QVERIFY(tracker.isInvalidated());
  QVERIFY(!tracker.bindContext(kContext));
  QCOMPARE(tracker.snapshot().provisionalCount, qint64{0});
  QCOMPARE(
    static_cast<int>(tracker.recordCompleted(*oldSlot, key(31), validHint())),
    static_cast<int>(dedup::ScanUniqueCheckedRecordResult::Rejected));
  QVERIFY(!tracker.reconcileCommitted(*oldSlot, durableSnapshot(kContext, 1), {key(30)}));
  QVERIFY(!tracker.abandonSlot(*oldSlot));

  const Context nextGeneration{kContext.sessionId, kContext.dataEpoch, kContext.generation + 1};
  QVERIFY(tracker.bindContext(nextGeneration));
  const auto newSlot = tracker.beginSlot();
  QVERIFY(newSlot.has_value());
  QCOMPARE(
    static_cast<int>(tracker.recordCompleted(*newSlot, key(32), validHint(nextGeneration, 3))),
    static_cast<int>(dedup::ScanUniqueCheckedRecordResult::Recorded));
  QCOMPARE(tracker.snapshot().generation, nextGeneration.generation);
  QCOMPARE(
    static_cast<int>(tracker.recordCompleted(*oldSlot, key(33), validHint(kContext, 2))),
    static_cast<int>(dedup::ScanUniqueCheckedRecordResult::Rejected));
}

void ScanUniqueCheckedProgressTrackerTests::boundedSlotsAndKeysRemainBounded()
{
  Tracker tracker;
  QVERIFY(tracker.bindContext(kContext));
  const auto first = tracker.beginSlot();
  const auto second = tracker.beginSlot();
  QVERIFY(first.has_value());
  QVERIFY(second.has_value());
  QCOMPARE(
    static_cast<int>(tracker.recordCompleted(*first, key(40), validHint())),
    static_cast<int>(dedup::ScanUniqueCheckedRecordResult::Recorded));
  QCOMPARE(
    static_cast<int>(tracker.recordCompleted(*second, key(41), validHint())),
    static_cast<int>(dedup::ScanUniqueCheckedRecordResult::Recorded));
  const auto third = tracker.beginSlot();
  QVERIFY(third.has_value());
  QCOMPARE(
    static_cast<int>(tracker.recordCompleted(*third, key(42), validHint())),
    static_cast<int>(dedup::ScanUniqueCheckedRecordResult::CapacityReached));
  QVERIFY(tracker.abandonSlot(*first));
  QCOMPARE(
    static_cast<int>(tracker.recordCompleted(*third, key(42), validHint())),
    static_cast<int>(dedup::ScanUniqueCheckedRecordResult::Recorded));
  QVERIFY(tracker.abandonSlot(*third));
  QVERIFY(tracker.abandonSlot(*second));

  Tracker capped;
  QVERIFY(capped.bindContext(kContext));
  const auto slot = capped.beginSlot();
  QVERIFY(slot.has_value());
  for (int index = 0; index < Tracker::kMaximumTrackedKeys; ++index)
  {
    QCOMPARE(
      static_cast<int>(capped.recordCompleted(*slot, key(index), validHint())),
      static_cast<int>(dedup::ScanUniqueCheckedRecordResult::Recorded));
  }
  QCOMPARE(capped.trackedKeyCount(), Tracker::kMaximumTrackedKeys);
  QCOMPARE(
    static_cast<int>(capped.recordCompleted(*slot, key(Tracker::kMaximumTrackedKeys), validHint())),
    static_cast<int>(dedup::ScanUniqueCheckedRecordResult::CapacityReached));
  QCOMPARE(capped.snapshot().provisionalCount, qint64{Tracker::kMaximumTrackedKeys});
}

void ScanUniqueCheckedProgressTrackerTests::successiveLargeSlotsReleaseCommittedTombstones()
{
  Tracker tracker;
  QVERIFY(tracker.bindContext(kContext));
  constexpr int slotCount = 5;
  constexpr int keysPerSlot = 4096;
  for (int slotIndex = 0; slotIndex < slotCount; ++slotIndex)
  {
    const auto slot = tracker.beginSlot();
    QVERIFY(slot.has_value());
    QVector<QByteArray> committed;
    committed.reserve(keysPerSlot);
    for (int keyIndex = 0; keyIndex < keysPerSlot; ++keyIndex)
    {
      const QByteArray pathKey = key(slotIndex * keysPerSlot + keyIndex + 1000);
      committed.push_back(pathKey);
      QCOMPARE(
        static_cast<int>(tracker.recordCompleted(*slot, pathKey, validHint())),
        static_cast<int>(dedup::ScanUniqueCheckedRecordResult::Recorded));
    }
    QVERIFY(tracker.reconcileCommitted(
      *slot,
      durableSnapshot(kContext, qint64{(slotIndex + 1) * keysPerSlot}),
      committed));
    QVERIFY(tracker.closeSlot(*slot));
    QCOMPARE(tracker.trackedKeyCount(), 0);
  }
}

void ScanUniqueCheckedProgressTrackerTests::lateOlderTokensAreSuppressedUntilRetirement()
{
  Tracker tracker;
  QVERIFY(tracker.bindContext(kContext));
  const auto older = tracker.beginSlot();
  const auto newer = tracker.beginSlot();
  QVERIFY(older.has_value());
  QVERIFY(newer.has_value());
  const QByteArray pathKey = key(7000);
  QCOMPARE(
    static_cast<int>(tracker.recordCompleted(*older, pathKey, validHint())),
    static_cast<int>(dedup::ScanUniqueCheckedRecordResult::Recorded));
  QVERIFY(tracker.reconcileCommitted(*older, durableSnapshot(kContext, 1), {pathKey}));

  // The commit cutoff covers every open token at that boundary, so callbacks
  // from either old token cannot recreate provisional work.
  QCOMPARE(
    static_cast<int>(tracker.recordCompleted(*older, pathKey, validHint())),
    static_cast<int>(dedup::ScanUniqueCheckedRecordResult::Duplicate));
  QCOMPARE(
    static_cast<int>(tracker.recordCompleted(*newer, pathKey, validHint())),
    static_cast<int>(dedup::ScanUniqueCheckedRecordResult::Duplicate));
  QVERIFY(tracker.closeSlot(*older));
  QVERIFY(tracker.closeSlot(*newer));

  // Once the open-token tombstone boundary retires, a fresh lease may carry
  // the key again; its later durable receipt still supplies the absolute
  // count, so the tracker does not accumulate an unbounded historical set.
  const auto fresh = tracker.beginSlot();
  QVERIFY(fresh.has_value());
  QCOMPARE(
    static_cast<int>(tracker.recordCompleted(*fresh, pathKey, validHint())),
    static_cast<int>(dedup::ScanUniqueCheckedRecordResult::Recorded));
  QVERIFY(tracker.abandonSlot(*fresh));
}

void ScanUniqueCheckedProgressTrackerTests::openEmptySlotsSurviveNewAdmissions()
{
  Tracker tracker;
  QVERIFY(tracker.bindContext(kContext));
  const auto first = tracker.beginSlot();
  const auto second = tracker.beginSlot();
  QVERIFY(first.has_value());
  QVERIFY(second.has_value());

  // The first token remains usable after a later empty token is admitted;
  // beginSlot must not prune it as if it were a retired tombstone.
  QCOMPARE(
    static_cast<int>(tracker.recordCompleted(*first, key(8000), validHint())),
    static_cast<int>(dedup::ScanUniqueCheckedRecordResult::Recorded));
  QVERIFY(tracker.abandonSlot(*first));
  QVERIFY(tracker.closeSlot(*second));
}

void ScanUniqueCheckedProgressTrackerTests::unknownAndSaturatingSnapshotsRemainSafe()
{
  Tracker unknown;
  QVERIFY(unknown.bindContext(kContext));
  QVERIFY(unknown.seedDurable(durableSnapshot(kContext, 1234, false), {key(50)}));
  const ScanUniqueCheckedSnapshot unknownSnapshot = unknown.snapshot();
  QVERIFY(unknownSnapshot.authoritative);
  QVERIFY(!unknownSnapshot.known);
  QCOMPARE(unknownSnapshot.count, qint64{0});
  QCOMPARE(unknownSnapshot.provisionalCount, qint64{0});

  Tracker saturated;
  QVERIFY(saturated.bindContext(kContext));
  QVERIFY(saturated.seedDurable(
    durableSnapshot(kContext, std::numeric_limits<qint64>::max()), {}));
  const auto slot = saturated.beginSlot();
  QVERIFY(slot.has_value());
  QCOMPARE(
    static_cast<int>(saturated.recordCompleted(*slot, key(51), validHint())),
    static_cast<int>(dedup::ScanUniqueCheckedRecordResult::Recorded));
  QCOMPARE(saturated.displayCount(), std::numeric_limits<qint64>::max());

  ScanUniqueCheckedSnapshot merged;
  ScanUniqueCheckedSnapshot incoming = durableSnapshot(kContext, 3);
  incoming.provisionalCount = 4;
  QVERIFY(mergeScanUniqueCheckedSnapshot(merged, incoming));
  QCOMPARE(merged.provisionalCount, qint64{4});
  ScanUniqueCheckedSnapshot unknownMerged;
  ScanUniqueCheckedSnapshot unknownIncoming = durableSnapshot(kContext, 100, false);
  unknownIncoming.provisionalCount = 4;
  QVERIFY(mergeScanUniqueCheckedSnapshot(unknownMerged, unknownIncoming));
  QCOMPARE(unknownMerged.count, qint64{0});
  QCOMPARE(unknownMerged.provisionalCount, qint64{4});
  incoming.revision = 2;
  incoming.count = 4;
  incoming.provisionalCount = 5;
  QVERIFY(mergeScanUniqueCheckedSnapshot(merged, incoming));
  QCOMPARE(merged.count, qint64{4});
  QCOMPARE(merged.provisionalCount, qint64{5});
}

QTEST_MAIN(ScanUniqueCheckedProgressTrackerTests)
#include "ScanUniqueCheckedProgressTrackerTests.moc"
