#include "ProgressMailbox.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QEvent>
#include <QtCore/QObject>
#include <QtCore/QtGlobal>
#include <QtTest/QTest>
#include <atomic>
#include <barrier>
#include <chrono>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

namespace {

class MetaCallCounter final : public QObject
{
public:
  int count = 0;

protected:
  bool eventFilter(QObject* watched, QEvent* event) override
  {
    if (event->type() == QEvent::MetaCall)
    {
      ++count;
    }
    return QObject::eventFilter(watched, event);
  }
};

void deliverQueuedMetaCalls(QObject& context)
{
  QCoreApplication::sendPostedEvents(&context, QEvent::MetaCall);
}

struct TrackedPacket
{
  int sequence = 0;
  std::shared_ptr<int> lifetime;
};

using TrackedMailbox = dedup::ProgressMailbox<TrackedPacket>;
using IntMailbox = dedup::ProgressMailbox<int>;

}  // namespace

class ProgressMailboxTests final : public QObject
{
  Q_OBJECT

private slots:
  void coalescesToLatestWithOnePayloadFreeCallback();
  void filtersEpochsAndGatesCancellationAndClose();
  void destructionInvalidatesQueuedCallbackAndProducer();
  void contextDestructionClosesStateWithCallbackQueued();
  void concurrentProducersRetainOnlyFinalPacket();
  void customCoalescerPreservesImportantPayloadState();
  void closeWaitsForInFlightDelivery();
  void deliveryCanAdvanceEpochAndRepublish();
};

void ProgressMailboxTests::coalescesToLatestWithOnePayloadFreeCallback()
{
  MetaCallCounter counter;
  QObject context;
  context.installEventFilter(&counter);

  std::vector<std::pair<quint64, int>> delivered;
  TrackedMailbox mailbox(
    context,
    [&](quint64 epoch, TrackedPacket packet) { delivered.emplace_back(epoch, packet.sequence); },
    7);
  const auto producer = mailbox.producer();

  auto firstLifetime = std::make_shared<int>(1);
  const std::weak_ptr<int> firstWeak = firstLifetime;
  QVERIFY(producer.publish(7, TrackedPacket{1, firstLifetime}));
  firstLifetime.reset();
  QVERIFY(!firstWeak.expired());

  auto secondLifetime = std::make_shared<int>(2);
  const std::weak_ptr<int> secondWeak = secondLifetime;
  QVERIFY(producer.publish(7, TrackedPacket{2, secondLifetime}));
  secondLifetime.reset();

  // Replacing the packet releases the first lifetime immediately. If the Qt
  // callback captured a payload, firstWeak would remain live until dispatch.
  QVERIFY(firstWeak.expired());
  QVERIFY(!secondWeak.expired());
  QCOMPARE(counter.count, 0);

  deliverQueuedMetaCalls(context);

  QCOMPARE(counter.count, 1);
  QCOMPARE(static_cast<int>(delivered.size()), 1);
  QCOMPARE(delivered.front().first, quint64{7});
  QCOMPARE(delivered.front().second, 2);
  QVERIFY(secondWeak.expired());
}

void ProgressMailboxTests::filtersEpochsAndGatesCancellationAndClose()
{
  QObject context;
  std::vector<std::pair<quint64, int>> delivered;
  IntMailbox mailbox(
    context, [&](quint64 epoch, int packet) { delivered.emplace_back(epoch, packet); }, 10);
  const auto producer = mailbox.producer();

  QVERIFY(!producer.publish(9, 9));
  QVERIFY(producer.publish(10, 10));
  QVERIFY(mailbox.beginEpoch(11));
  QCOMPARE(mailbox.activeEpoch(), quint64{11});
  QVERIFY(!producer.publish(10, 100));
  QVERIFY(!mailbox.cancel(10));
  QVERIFY(producer.publish(11, 11));

  // The callback queued for epoch 10 carries no packet and therefore drains
  // the current epoch-11 packet instead of delivering stale epoch-10 data.
  deliverQueuedMetaCalls(context);
  QCOMPARE(static_cast<int>(delivered.size()), 1);
  QCOMPARE(delivered.front(), std::make_pair(quint64{11}, 11));

  QVERIFY(mailbox.cancel(11));
  QVERIFY(!producer.isOpenFor(11));
  QVERIFY(!producer.publish(11, 111));
  QVERIFY(!mailbox.beginEpoch(11));

  QVERIFY(mailbox.beginEpoch(12));
  QVERIFY(!mailbox.cancel(11));
  QVERIFY(producer.publish(12, 12));
  deliverQueuedMetaCalls(context);
  QCOMPARE(static_cast<int>(delivered.size()), 2);
  QCOMPARE(delivered.back(), std::make_pair(quint64{12}, 12));

  mailbox.close();
  QVERIFY(mailbox.isClosed());
  QVERIFY(!producer.isOpenFor(12));
  QVERIFY(!producer.publish(12, 120));
  QVERIFY(!mailbox.beginEpoch(13));
}

void ProgressMailboxTests::destructionInvalidatesQueuedCallbackAndProducer()
{
  MetaCallCounter counter;
  QObject context;
  context.installEventFilter(&counter);

  int deliveryCount = 0;
  TrackedMailbox::Producer producer;
  std::weak_ptr<int> packetWeak;
  {
    TrackedMailbox mailbox(context, [&](quint64, TrackedPacket) { ++deliveryCount; }, 1);
    producer = mailbox.producer();

    auto packetLifetime = std::make_shared<int>(1);
    packetWeak = packetLifetime;
    QVERIFY(producer.publish(1, TrackedPacket{1, packetLifetime}));
    packetLifetime.reset();
    QVERIFY(!packetWeak.expired());
  }

  QVERIFY(packetWeak.expired());
  QVERIFY(producer.expired());
  QVERIFY(!producer.publish(1, TrackedPacket{}));

  // The already-posted Qt event is harmless because it only owns a weak state.
  deliverQueuedMetaCalls(context);
  QCOMPARE(counter.count, 1);
  QCOMPARE(deliveryCount, 0);
}

void ProgressMailboxTests::contextDestructionClosesStateWithCallbackQueued()
{
  int deliveryCount = 0;
  auto context = std::make_unique<QObject>();
  auto mailbox = std::make_unique<IntMailbox>(*context, [&](quint64, int) { ++deliveryCount; }, 5);
  const auto producer = mailbox->producer();

  QVERIFY(producer.publish(5, 5));
  context.reset();

  QVERIFY(mailbox->isClosed());
  QVERIFY(!producer.publish(5, 6));
  mailbox.reset();
  QCOMPARE(deliveryCount, 0);
}

void ProgressMailboxTests::concurrentProducersRetainOnlyFinalPacket()
{
  MetaCallCounter counter;
  QObject context;
  context.installEventFilter(&counter);

  std::vector<int> delivered;
  IntMailbox mailbox(context, [&](quint64, int packet) { delivered.push_back(packet); }, 77);
  const auto producer = mailbox.producer();

  constexpr int ThreadCount = 6;
  constexpr int PacketsPerThread = 1500;
  std::barrier startLine(ThreadCount + 1);
  std::atomic_int accepted = 0;
  std::vector<std::thread> threads;
  threads.reserve(ThreadCount);

  for (int threadIndex = 0; threadIndex < ThreadCount; ++threadIndex)
  {
    threads.emplace_back([&, threadIndex]() {
      startLine.arrive_and_wait();
      for (int packetIndex = 0; packetIndex < PacketsPerThread; ++packetIndex)
      {
        if (producer.publish(77, threadIndex * PacketsPerThread + packetIndex))
        {
          accepted.fetch_add(1, std::memory_order_relaxed);
        }
      }
    });
  }

  startLine.arrive_and_wait();
  for (auto& thread : threads)
  {
    thread.join();
  }

  QCOMPARE(accepted.load(std::memory_order_relaxed), ThreadCount * PacketsPerThread);
  constexpr int FinalPacket = 1'000'000;
  QVERIFY(producer.publish(77, FinalPacket));
  QCOMPARE(counter.count, 0);

  deliverQueuedMetaCalls(context);

  QCOMPARE(counter.count, 1);
  QCOMPARE(static_cast<int>(delivered.size()), 1);
  QCOMPARE(delivered.front(), FinalPacket);
}

void ProgressMailboxTests::customCoalescerPreservesImportantPayloadState()
{
  struct Packet
  {
    int progress = 0;
    bool includesSnapshot = false;
  };

  QObject context;
  std::vector<Packet> delivered;
  dedup::ProgressMailbox<Packet> mailbox(
    context,
    [&](quint64, Packet packet) { delivered.push_back(packet); },
    4,
    +[](Packet& pending, Packet&& next) noexcept {
      if (pending.includesSnapshot && !next.includesSnapshot)
      {
        pending.progress = next.progress;
      }
      else
      {
        pending = std::move(next);
      }
    });

  QVERIFY(mailbox.publish(4, Packet{10, true}));
  QVERIFY(mailbox.publish(4, Packet{20, false}));
  deliverQueuedMetaCalls(context);

  QCOMPARE(delivered.size(), std::size_t{1});
  QCOMPARE(delivered.front().progress, 20);
  QVERIFY(delivered.front().includesSnapshot);
}

void ProgressMailboxTests::closeWaitsForInFlightDelivery()
{
  QObject context;
  std::atomic_bool deliveryEntered = false;
  std::atomic_bool closeReturned = false;
  std::atomic_bool closeReturnedBeforeHandlerExit = false;
  std::atomic_bool observedClosedGate = false;
  IntMailbox::Producer producer;

  IntMailbox mailbox(
    context,
    [&](quint64 epoch, int) {
      deliveryEntered.store(true, std::memory_order_release);
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
      while (producer.isOpenFor(epoch) && std::chrono::steady_clock::now() < deadline)
      {
        std::this_thread::yield();
      }

      observedClosedGate.store(!producer.isOpenFor(epoch), std::memory_order_release);
      closeReturnedBeforeHandlerExit.store(
        closeReturned.load(std::memory_order_acquire), std::memory_order_release);
    },
    3);
  producer = mailbox.producer();

  std::thread closer([&]() {
    while (!deliveryEntered.load(std::memory_order_acquire))
    {
      std::this_thread::yield();
    }
    mailbox.close();
    closeReturned.store(true, std::memory_order_release);
  });

  QVERIFY(producer.publish(3, 3));
  deliverQueuedMetaCalls(context);
  closer.join();

  QVERIFY(observedClosedGate.load(std::memory_order_acquire));
  QVERIFY(!closeReturnedBeforeHandlerExit.load(std::memory_order_acquire));
  QVERIFY(closeReturned.load(std::memory_order_acquire));
  QVERIFY(!producer.publish(3, 4));
}

void ProgressMailboxTests::deliveryCanAdvanceEpochAndRepublish()
{
  QObject context;
  std::vector<std::pair<quint64, int>> delivered;
  bool epochAdvanced = false;
  bool republished = false;
  IntMailbox* mailboxPointer = nullptr;
  IntMailbox::Producer producer;

  IntMailbox mailbox(
    context,
    [&](quint64 epoch, int packet) {
      delivered.emplace_back(epoch, packet);
      if (epoch == 1)
      {
        epochAdvanced = mailboxPointer->beginEpoch(2);
        republished = producer.publish(2, 2);
      }
    },
    1);
  mailboxPointer = &mailbox;
  producer = mailbox.producer();

  QVERIFY(producer.publish(1, 1));
  deliverQueuedMetaCalls(context);
  deliverQueuedMetaCalls(context);

  QVERIFY(epochAdvanced);
  QVERIFY(republished);
  QCOMPARE(static_cast<int>(delivered.size()), 2);
  QCOMPARE(delivered.at(0), std::make_pair(quint64{1}, 1));
  QCOMPARE(delivered.at(1), std::make_pair(quint64{2}, 2));
}

QTEST_GUILESS_MAIN(ProgressMailboxTests)

#include "ProgressMailboxTests.moc"
