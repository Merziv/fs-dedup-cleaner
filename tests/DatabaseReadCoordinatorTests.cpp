#include "DatabaseReadCoordinator.h"

#include <QtTest/QTest>

#include <atomic>
#include <chrono>
#include <optional>

namespace {

using namespace std::chrono_literals;

}  // namespace

class DatabaseReadCoordinatorTests final : public QObject
{
  Q_OBJECT

private slots:
  void leaseRecordsOwnerAndReleases();
  void barrierClosesAdmissionAndCancelsReaders();
  void timeoutReportsRemainingOwner();
  void releaseIsIdempotentAndNestedBarriersRemainClosed();
};

void DatabaseReadCoordinatorTests::leaseRecordsOwnerAndReleases()
{
  DatabaseReadCoordinator coordinator;
  auto lease = coordinator.tryAcquire(
    DatabaseReadKind::ProgressiveGroups, QStringLiteral("groups-17"), 42);
  QVERIFY(lease.has_value());
  QVERIFY(lease->isValid());
  QCOMPARE(coordinator.activeReaderCount(), 1);
  const DatabaseReadOwner owner = lease->owner();
  QCOMPARE(owner.kind, DatabaseReadKind::ProgressiveGroups);
  QCOMPARE(owner.operationId, QStringLiteral("groups-17"));
  QCOMPARE(owner.generation, 42);
  QVERIFY(owner.leaseId != 0);
  QVERIFY(!owner.startedAtUtc.isNull());
  QVERIFY(owner.processId > 0);
  QVERIFY(lease->updateProcessIdentity(owner.processId + 1, quintptr{0x1234}));
  const DatabaseReadOwner helperOwner = lease->owner();
  QCOMPARE(helperOwner.processId, owner.processId + 1);
  QCOMPARE(helperOwner.threadId, quintptr{0x1234});

  lease->release();
  lease->release();
  QVERIFY(!lease->isValid());
  QCOMPARE(coordinator.activeReaderCount(), 0);
}

void DatabaseReadCoordinatorTests::barrierClosesAdmissionAndCancelsReaders()
{
  DatabaseReadCoordinator coordinator;
  std::optional<DatabaseReadCoordinator::Lease> lease;
  std::atomic_int cancellations{0};
  lease = coordinator.tryAcquire(
    DatabaseReadKind::SelectedFiles,
    QStringLiteral("files-1"),
    3,
    [&]() {
      ++cancellations;
      lease->release();
    });
  QVERIFY(lease.has_value());

  auto barrier = coordinator.beginBarrier(QStringLiteral("checkpoint"));
  QVERIFY(barrier.isActive());
  QVERIFY(!coordinator.admissionOpen());
  QVERIFY(!coordinator.tryAcquire(DatabaseReadKind::BulkMark, QStringLiteral("blocked"), 4));
  const auto result = barrier.cancelAndWait(2s);
  QVERIFY(result.drained);
  QVERIFY(!result.timedOut);
  QVERIFY(result.cancellationIssued);
  QCOMPARE(cancellations.load(), 1);
  QCOMPARE(result.activeReaders, 0);
  barrier.release();
  QVERIFY(coordinator.admissionOpen());
}

void DatabaseReadCoordinatorTests::timeoutReportsRemainingOwner()
{
  DatabaseReadCoordinator coordinator;
  auto lease = coordinator.tryAcquire(
    DatabaseReadKind::LocationIndex, QStringLiteral("locations-5"), 9);
  QVERIFY(lease.has_value());

  auto barrier = coordinator.beginBarrier(QStringLiteral("checkpoint"));
  const auto result = barrier.cancelAndWait(1ms);
  QVERIFY(!result.drained);
  QVERIFY(result.timedOut);
  QCOMPARE(result.activeReaders, 1);
  QCOMPARE(result.remainingOwners.size(), 1);
  QCOMPARE(result.remainingOwners.front().operationId, QStringLiteral("locations-5"));
  QVERIFY(result.remainingOwners.front().ageMs >= 0);
  lease->release();
  const auto drained = barrier.cancelAndWait(50ms);
  QVERIFY(drained.drained);
}

void DatabaseReadCoordinatorTests::releaseIsIdempotentAndNestedBarriersRemainClosed()
{
  DatabaseReadCoordinator coordinator;
  auto first = coordinator.beginBarrier(QStringLiteral("first"));
  auto second = coordinator.beginBarrier(QStringLiteral("second"));
  QVERIFY(coordinator.barrierActive());
  first.release();
  first.release();
  QVERIFY(coordinator.barrierActive());
  QVERIFY(!coordinator.tryAcquire(DatabaseReadKind::Other, QStringLiteral("still-blocked"), 1));
  second.release();
  second.release();
  QVERIFY(!coordinator.barrierActive());
  auto lease = coordinator.tryAcquire(DatabaseReadKind::Other, QStringLiteral("open"), 2);
  QVERIFY(lease.has_value());
}

QTEST_MAIN(DatabaseReadCoordinatorTests)
#include "DatabaseReadCoordinatorTests.moc"
