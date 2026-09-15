#include "DatabaseSchema.h"
#include "DbWriteCoordinator.h"
#include "Diagnostics.h"

#include <QtCore/QFile>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QTemporaryDir>
#include <QtCore/QUuid>
#include <QtCore/qscopeguard.h>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <QtTest/QTest>
#include <atomic>
#include <barrier>
#include <chrono>
#include <condition_variable>
#include <future>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;

struct CallbackGate final
{
  void release()
  {
    {
      std::lock_guard lock(mutex);
      released = true;
    }
    condition.notify_all();
  }

  void waitUntilReleased()
  {
    std::unique_lock lock(mutex);
    condition.wait(lock, [this]() { return released; });
  }

  std::mutex mutex;
  std::condition_variable condition;
  std::promise<void> started;
  bool released = false;
};

class ReleaseGateOnExit final
{
public:
  explicit ReleaseGateOnExit(std::shared_ptr<CallbackGate> gate) : m_gate(std::move(gate))
  {}

  ~ReleaseGateOnExit()
  {
    m_gate->release();
  }

private:
  std::shared_ptr<CallbackGate> m_gate;
};

template<typename Result>
QString cancellationFailure(std::future<Result>& future)
{
  try
  {
    if constexpr (std::is_void_v<Result>)
    {
      future.get();
    }
    else
    {
      static_cast<void>(future.get());
    }
  }
  catch (const DbWriteCoordinator::Cancelled&)
  {
    return {};
  }
  catch (const std::exception& error)
  {
    return QStringLiteral("Expected DbWriteCoordinator::Cancelled, got: %1")
      .arg(QString::fromLocal8Bit(error.what()));
  }
  catch (...)
  {
    return QStringLiteral("Expected DbWriteCoordinator::Cancelled, got a non-standard exception");
  }
  return QStringLiteral(
    "Expected DbWriteCoordinator::Cancelled, but the future completed normally");
}

struct SerializationProbe final
{
  std::atomic_int activeCallbacks{0};
  std::atomic_int maximumActiveCallbacks{0};
  std::mutex observationsMutex;
  std::set<QString> connectionNames;
  std::set<std::thread::id> workerThreads;
};

struct ThrowOnMove final
{
  ThrowOnMove() = default;
  ThrowOnMove(const ThrowOnMove&) = delete;
  ThrowOnMove& operator=(const ThrowOnMove&) = delete;
  ThrowOnMove(ThrowOnMove&&) noexcept = default;
  ThrowOnMove& operator=(ThrowOnMove&&)
  {
    throw std::runtime_error("throwing result move");
  }
};

class ActiveCallback final
{
public:
  explicit ActiveCallback(std::shared_ptr<SerializationProbe> probe) : m_probe(std::move(probe))
  {
    const int active = m_probe->activeCallbacks.fetch_add(1, std::memory_order_acq_rel) + 1;
    int observedMaximum = m_probe->maximumActiveCallbacks.load(std::memory_order_relaxed);
    while (observedMaximum < active
           && !m_probe->maximumActiveCallbacks.compare_exchange_weak(
             observedMaximum, active, std::memory_order_relaxed))
    {
    }
  }

  ~ActiveCallback()
  {
    m_probe->activeCallbacks.fetch_sub(1, std::memory_order_acq_rel);
  }

private:
  std::shared_ptr<SerializationProbe> m_probe;
};

}  // namespace

class DbWriteCoordinatorTests final : public QObject
{
  Q_OBJECT

private slots:
  void writerSchemaTimingHasOneStartedAndOneCompletedBoundary();
  void serializesOneWritableConnectionAcrossConcurrentSubmissions();
  void slowHealthyInitializationIsNotRejectedByElapsedTime();
  void writerConnectionEnablesForeignKeys();
  void writerConnectionConfiguresBoundedWalAutocheckpoint();
  void startupStopTokenCancelsBeforeReadinessWait();
  void startupStopTokenCancelsDuringSlowInitialization();
  void preCancelledStartupStillEnablesForeignKeysBeforeStopping();
  void rejectsWriterWhenWalModeCannotBeNegotiated();
  void nonBaselineSchemaWriterPreservesCacheContent();
  void rejectsPreCancelledTaskWithoutInvokingCallback();
  void requestStopCancelsQueuedFuturesPromptly();
  void stopTokenCancelsPendingTaskPromptly();
  void cancelledPendingTasksDoNotExhaustQueueCapacity();
  void terminalContinuationIsAcceptedWhenNormalQueueIsSaturated();
  void requestStopDrainsAcceptedTerminalContinuation();
  void throwingResultMoveReachesFuture();
  void throwingTaskRollsBackItsOpenTransaction();
  void releasePolicyCompletionCancellationRaceIsExactlyOnce();
  void defaultRunningCancellationWaitsForCallable();
  void runningReleasePolicyReleasesCallerAndStillJoins();
  void closeReturnsWithinBudgetForNonCooperativeCallback();
  void concurrentCloseCallsJoinExactlyOnce();
};

void DbWriteCoordinatorTests::writerSchemaTimingHasOneStartedAndOneCompletedBoundary()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  QString error;
  QVERIFY2(dedup::diagnostics::initialize(
             {.directory = directory.filePath(QStringLiteral("logs"))}, &error),
           qPrintable(error));
  const auto diagnosticsGuard = qScopeGuard([]() { dedup::diagnostics::shutdown(); });
  const QString logPath = dedup::diagnostics::activeLogFilePath();
  {
    DbWriteCoordinator coordinator(directory.filePath(QStringLiteral("timed.sqlite")));
    QVERIFY2(coordinator.ready(), qPrintable(coordinator.initializationError()));
  }
  dedup::diagnostics::shutdown();

  QFile log(logPath);
  QVERIFY(log.open(QIODevice::ReadOnly));
  QString operationId;
  QStringList states;
  while (!log.atEnd())
  {
    const QJsonObject record = QJsonDocument::fromJson(log.readLine()).object();
    const QJsonObject event = QJsonDocument::fromJson(
      record.value(QStringLiteral("message")).toString().toUtf8()).object();
    if (event.value(QStringLiteral("event")).toString()
          != QStringLiteral("database_initialization_stage")
        || event.value(QStringLiteral("stage")).toString() != QStringLiteral("writer_schema"))
    {
      continue;
    }
    const QString observedOperation = record.value(QStringLiteral("operation_id")).toString();
    QVERIFY(!observedOperation.isEmpty());
    if (operationId.isEmpty())
    {
      operationId = observedOperation;
    }
    QCOMPARE(observedOperation, operationId);
    QVERIFY(event.value(QStringLiteral("elapsed_ms")).toDouble(-1) >= 0);
    QVERIFY(!event.value(QStringLiteral("cancel_requested")).toBool(true));
    states.push_back(event.value(QStringLiteral("state")).toString());
  }
  QCOMPARE(states, QStringList({QStringLiteral("started"), QStringLiteral("completed")}));
}

void DbWriteCoordinatorTests::serializesOneWritableConnectionAcrossConcurrentSubmissions()
{
  QTemporaryDir directory;
  QVERIFY2(directory.isValid(), "Failed to create the temporary database directory");

  DbWriteCoordinator coordinator(directory.filePath(QStringLiteral("serialized.sqlite")));
  QVERIFY2(coordinator.ready(), qPrintable(coordinator.initializationError()));

  const QString setupError = coordinator.execute([](QSqlDatabase& database) {
    QSqlQuery query(database);
    if (!query.exec(
          QStringLiteral("CREATE TABLE db_write_coordinator_probe (sequence INTEGER PRIMARY KEY)")))
    {
      return query.lastError().text();
    }
    return QString{};
  });
  QVERIFY2(setupError.isEmpty(), qPrintable(setupError));

  constexpr int kSubmissionCount = 24;
  auto probe = std::make_shared<SerializationProbe>();
  std::barrier submissionBarrier(kSubmissionCount + 1);
  std::vector<std::future<QString>> futures(kSubmissionCount);
  std::vector<std::jthread> submitters;
  submitters.reserve(kSubmissionCount);

  for (int sequence = 0; sequence < kSubmissionCount; ++sequence)
  {
    submitters.emplace_back([&coordinator, &futures, &submissionBarrier, probe, sequence]() {
      submissionBarrier.arrive_and_wait();
      futures[sequence] = coordinator.submit([probe, sequence](QSqlDatabase& database) {
        ActiveCallback activeCallback(probe);
        {
          std::lock_guard lock(probe->observationsMutex);
          probe->connectionNames.insert(database.connectionName());
          probe->workerThreads.insert(std::this_thread::get_id());
        }

        if (!database.isOpen())
        {
          return QStringLiteral("Coordinator supplied a closed database connection");
        }

        std::this_thread::sleep_for(10ms);
        QSqlQuery query(database);
        query.prepare(
          QStringLiteral("INSERT INTO db_write_coordinator_probe (sequence) VALUES (?)"));
        query.addBindValue(sequence);
        if (!query.exec())
        {
          return query.lastError().text();
        }
        return QString{};
      });
    });
  }

  submissionBarrier.arrive_and_wait();
  submitters.clear();

  for (auto& future : futures)
  {
    QVERIFY2(future.valid(), "Concurrent submission did not produce a valid future");
    QVERIFY2(
      future.wait_for(5s) == std::future_status::ready,
      "A serialized database write did not complete within five seconds");
    const QString writeError = future.get();
    QVERIFY2(writeError.isEmpty(), qPrintable(writeError));
  }

  const auto [rowCount, countError] = coordinator.execute([](QSqlDatabase& database) {
    QSqlQuery query(database);
    if (
      !query.exec(QStringLiteral("SELECT COUNT(*) FROM db_write_coordinator_probe"))
      || !query.next())
    {
      return std::pair<qlonglong, QString>{-1, query.lastError().text()};
    }
    return std::pair<qlonglong, QString>{query.value(0).toLongLong(), {}};
  });
  QVERIFY2(countError.isEmpty(), qPrintable(countError));
  QCOMPARE(rowCount, static_cast<qlonglong>(kSubmissionCount));
  QCOMPARE(probe->maximumActiveCallbacks.load(std::memory_order_acquire), 1);

  {
    std::lock_guard lock(probe->observationsMutex);
    QCOMPARE(static_cast<int>(probe->connectionNames.size()), 1);
    QCOMPARE(static_cast<int>(probe->workerThreads.size()), 1);
    QVERIFY2(
      !probe->connectionNames.begin()->isEmpty(),
      "Coordinator callbacks must receive a named Qt SQL connection");
  }

  QVERIFY2(coordinator.close(2s), "Coordinator did not stop after all writes completed");
}

void DbWriteCoordinatorTests::slowHealthyInitializationIsNotRejectedByElapsedTime()
{
  QTemporaryDir directory;
  QVERIFY2(directory.isValid(), "Failed to create the temporary database directory");

  // This deliberately exceeds the former production readiness deadline. The
  // hook runs before SQLite is opened, so the fixture is deterministic and
  // does not need a multi-gigabyte database or WAL to reproduce slow startup.
  constexpr auto kSlowInitialization = 5250ms;
  const auto started = std::chrono::steady_clock::now();
  DbWriteCoordinator coordinator(
    directory.filePath(QStringLiteral("slow_healthy_startup.sqlite")),
    std::stop_token{},
    [kSlowInitialization]() { std::this_thread::sleep_for(kSlowInitialization); });
  const auto elapsed = std::chrono::steady_clock::now() - started;

  QVERIFY2(
    elapsed >= 5s,
    "The deterministic slow-start fixture did not exceed the former five-second deadline");
  QVERIFY2(coordinator.ready(), qPrintable(coordinator.initializationError()));
  QVERIFY2(
    !coordinator.initializationError().contains(QStringLiteral("timed out"), Qt::CaseInsensitive),
    qPrintable(coordinator.initializationError()));
  QCOMPARE(coordinator.execute([](QSqlDatabase&) { return 43; }), 43);
  QVERIFY2(coordinator.close(2s), "Slowly initialized coordinator did not stop cleanly");
}

void DbWriteCoordinatorTests::writerConnectionEnablesForeignKeys()
{
  QTemporaryDir directory;
  QVERIFY2(directory.isValid(), "Failed to create the temporary database directory");

  DbWriteCoordinator coordinator(directory.filePath(QStringLiteral("foreign_keys.sqlite")));
  QVERIFY2(coordinator.ready(), qPrintable(coordinator.initializationError()));

  const int foreignKeys = coordinator.execute([](QSqlDatabase& database) {
    QSqlQuery query(database);
    if (!query.exec(QStringLiteral("PRAGMA foreign_keys")) || !query.next())
    {
      return -1;
    }
    return query.value(0).toInt();
  });
  QCOMPARE(foreignKeys, 1);
  QVERIFY2(coordinator.close(2s), "Foreign-key-enabled writer did not stop cleanly");
}

void DbWriteCoordinatorTests::writerConnectionConfiguresBoundedWalAutocheckpoint()
{
  QTemporaryDir directory;
  QVERIFY2(directory.isValid(), "Failed to create the temporary database directory");

  const auto readPragmaInt = [](QSqlDatabase& database, const QString& pragmaSql) {
    QSqlQuery query(database);
    if (!query.exec(pragmaSql) || !query.next())
    {
      return -1;
    }
    return query.value(0).toInt();
  };

  // 1. Default 4 KiB page database receives 16384 pages (64 MiB), matching the
  // writer page cache and staying well below the 448 MiB WAL warning threshold.
  const QString defaultPath = directory.filePath(QStringLiteral("wal_autocheckpoint_4k.sqlite"));
  {
    DbWriteCoordinator coordinator(defaultPath);
    QVERIFY2(coordinator.ready(), qPrintable(coordinator.initializationError()));

    const auto pragmas = coordinator.execute([&](QSqlDatabase& database) {
      return std::pair{
        readPragmaInt(database, QStringLiteral("PRAGMA page_size")),
        readPragmaInt(database, QStringLiteral("PRAGMA wal_autocheckpoint")),
      };
    });
    QCOMPARE(pragmas.first, 4096);
    QCOMPARE(pragmas.second, 16384);

    // 3. Write > 6 MiB across 3 commits (exceeding SQLite's old 4 MiB default
    // but below 64 MiB) and confirm a concurrent read-only connection sees all
    // committed rows immediately.
    const QString writeError = coordinator.execute([](QSqlDatabase& database) {
      QSqlQuery query(database);
      if (!query.exec(QStringLiteral(
            "CREATE TABLE wal_visibility_probe(id INTEGER PRIMARY KEY, payload BLOB)")))
      {
        return query.lastError().text();
      }
      const QByteArray payload(128 * 1024, 'x');
      for (int batch = 0; batch < 3; ++batch)
      {
        if (!database.transaction())
        {
          return database.lastError().text();
        }
        QSqlQuery insert(database);
        if (!insert.prepare(QStringLiteral("INSERT INTO wal_visibility_probe(payload) VALUES(?)")))
        {
          database.rollback();
          return insert.lastError().text();
        }
        for (int row = 0; row < 18; ++row)
        {
          insert.bindValue(0, payload);
          if (!insert.exec())
          {
            const QString error = insert.lastError().text();
            database.rollback();
            return error;
          }
        }
        if (!database.commit())
        {
          const QString error = database.lastError().text();
          database.rollback();
          return error;
        }
      }
      return QString{};
    });
    QVERIFY2(writeError.isEmpty(), qPrintable(writeError));

    const QString readerConnection =
      QStringLiteral("wal_autocheckpoint_reader_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
    qint64 visibleRows = -1;
    {
      QSqlDatabase reader = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), readerConnection);
      reader.setDatabaseName(defaultPath);
      reader.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
      QVERIFY2(reader.open(), qPrintable(reader.lastError().text()));
      QSqlQuery count(reader);
      QVERIFY2(
        count.exec(QStringLiteral("SELECT COUNT(*) FROM wal_visibility_probe")) && count.next(),
        qPrintable(count.lastError().text()));
      visibleRows = count.value(0).toLongLong();
      count.finish();
      reader.close();
    }
    QSqlDatabase::removeDatabase(readerConnection);
    QCOMPARE(visibleRows, qint64{54});
    QVERIFY2(coordinator.close(2s), "Default writer did not stop cleanly");
  }

  // 2. A database with a larger page size scales pages down so the byte target
  // stays bounded at <= 64 MiB.
  const QString largePagePath = directory.filePath(QStringLiteral("wal_autocheckpoint_16k.sqlite"));
  {
    const QString seedConnection =
      QStringLiteral("wal_autocheckpoint_16k_seed_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
    {
      QSqlDatabase seed = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), seedConnection);
      seed.setDatabaseName(largePagePath);
      QVERIFY2(seed.open(), qPrintable(seed.lastError().text()));
      QSqlQuery query(seed);
      QVERIFY2(query.exec(QStringLiteral("PRAGMA page_size = 16384")), qPrintable(query.lastError().text()));
      QVERIFY2(
        query.exec(QStringLiteral("CREATE TABLE page_size_probe(id INTEGER PRIMARY KEY)")),
        qPrintable(query.lastError().text()));
      query.finish();
      seed.close();
    }
    QSqlDatabase::removeDatabase(seedConnection);

    DbWriteCoordinator coordinator(largePagePath);
    QVERIFY2(coordinator.ready(), qPrintable(coordinator.initializationError()));
    const auto pragmas = coordinator.execute([&](QSqlDatabase& database) {
      return std::pair{
        readPragmaInt(database, QStringLiteral("PRAGMA page_size")),
        readPragmaInt(database, QStringLiteral("PRAGMA wal_autocheckpoint")),
      };
    });
    QCOMPARE(pragmas.first, 16384);
    QCOMPARE(pragmas.second, 4096);
    QVERIFY(static_cast<qint64>(pragmas.first) * pragmas.second <= 64LL * 1024LL * 1024LL);
    QVERIFY2(coordinator.close(2s), "16 KiB writer did not stop cleanly");
  }
}

void DbWriteCoordinatorTests::startupStopTokenCancelsBeforeReadinessWait()
{
  QTemporaryDir directory;
  QVERIFY2(directory.isValid(), "Failed to create the temporary database directory");

  std::stop_source startupCancellation;
  QVERIFY(startupCancellation.request_stop());
  const auto started = std::chrono::steady_clock::now();
  DbWriteCoordinator coordinator(
    directory.filePath(QStringLiteral("cancelled-startup.sqlite")),
    startupCancellation.get_token());
  const auto elapsed = std::chrono::steady_clock::now() - started;

  QVERIFY2(
    elapsed < 250ms,
    "A pre-cancelled database writer startup did not bypass the readiness wait promptly");
  QVERIFY(!coordinator.ready());
  QVERIFY(coordinator.stopToken().stop_requested());
  QVERIFY(coordinator.stopAndJoin());
}

void DbWriteCoordinatorTests::preCancelledStartupStillEnablesForeignKeysBeforeStopping()
{
  QTemporaryDir directory;
  QVERIFY2(directory.isValid(), "Failed to create the temporary database directory");

  std::stop_source startupCancellation;
  QVERIFY(startupCancellation.request_stop());
  auto foreignKeysObserved = std::make_shared<std::promise<int>>();
  std::future<int> observed = foreignKeysObserved->get_future();
  DbWriteCoordinator coordinator(
    directory.filePath(QStringLiteral("pre_cancelled_foreign_keys.sqlite")),
    startupCancellation.get_token(),
    {},
    [foreignKeysObserved](QSqlDatabase& database) {
      QSqlQuery query(database);
      int foreignKeys = -1;
      if (query.exec(QStringLiteral("PRAGMA foreign_keys")) && query.next())
      {
        foreignKeys = query.value(0).toInt();
      }
      foreignKeysObserved->set_value(foreignKeys);
    });

  QVERIFY(!coordinator.ready());
  QVERIFY2(coordinator.stopAndJoin(), "Pre-cancelled writer did not stop cleanly");
  QVERIFY2(
    observed.wait_for(0ms) == std::future_status::ready,
    "Pre-cancelled startup did not reach the post-FK observation point");
  QCOMPARE(observed.get(), 1);
}

void DbWriteCoordinatorTests::startupStopTokenCancelsDuringSlowInitialization()
{
  QTemporaryDir directory;
  QVERIFY2(directory.isValid(), "Failed to create the temporary database directory");

  std::stop_source startupCancellation;
  auto hookStarted = std::make_shared<std::promise<void>>();
  std::future<void> hookStartedFuture = hookStarted->get_future();
  std::atomic_bool cancellationRequested{false};
  std::jthread canceller(
    [&startupCancellation, &hookStartedFuture, &cancellationRequested]() {
      if (hookStartedFuture.wait_for(2s) != std::future_status::ready)
      {
        return;
      }
      cancellationRequested.store(
        startupCancellation.request_stop(), std::memory_order_release);
    });

  const auto started = std::chrono::steady_clock::now();
  DbWriteCoordinator coordinator(
    directory.filePath(QStringLiteral("cancelled_slow_startup.sqlite")),
    startupCancellation.get_token(),
    [hookStarted, token = startupCancellation.get_token()]() {
      hookStarted->set_value();
      while (!token.stop_requested())
      {
        std::this_thread::sleep_for(1ms);
      }
    });
  const auto elapsed = std::chrono::steady_clock::now() - started;
  canceller.join();

  QVERIFY(cancellationRequested.load(std::memory_order_acquire));
  QVERIFY2(elapsed < 1s, "Cancellation did not interrupt a slow writer readiness wait promptly");
  QVERIFY(!coordinator.ready());
  QVERIFY(coordinator.stopToken().stop_requested());
  QVERIFY(coordinator.stopAndJoin());
}

void DbWriteCoordinatorTests::rejectsWriterWhenWalModeCannotBeNegotiated()
{
  DbWriteCoordinator coordinator(QStringLiteral(":memory:"));
  QVERIFY(!coordinator.ready());
  QVERIFY2(
    coordinator.initializationError().contains(QStringLiteral("WAL"), Qt::CaseInsensitive),
    qPrintable(coordinator.initializationError()));
  QVERIFY2(coordinator.close(2s), "Rejected writer thread did not join cleanly");
}

void DbWriteCoordinatorTests::nonBaselineSchemaWriterPreservesCacheContent()
{
  // A non-baseline cache is routed to the confirmed clean reset; the writer
  // may open it (Recycle Bin journal recovery still needs it) but must not
  // rewrite its version or content before the user confirms. Every cache this
  // application wrote is already WAL, so the writer's journal_mode=WAL request
  // is a no-op for real caches and is deliberately not asserted here.
  QTemporaryDir directory;
  QVERIFY2(directory.isValid(), "Failed to create the temporary database directory");
  const QString databasePath = directory.filePath(QStringLiteral("non-baseline.sqlite"));
  const int foreignVersion = dedup::kCurrentDatabaseSchemaVersion + 1;
  const QString setupConnection =
    QStringLiteral("non_baseline_setup_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  {
    QSqlDatabase setup = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), setupConnection);
    setup.setDatabaseName(databasePath);
    QVERIFY2(setup.open(), qPrintable(setup.lastError().text()));
    QSqlQuery query(setup);
    QVERIFY2(
      query.exec(QStringLiteral("PRAGMA journal_mode = WAL")),
      qPrintable(query.lastError().text()));
    QVERIFY2(
      query.exec(QStringLiteral("CREATE TABLE sentinel(value TEXT NOT NULL)")),
      qPrintable(query.lastError().text()));
    QVERIFY2(
      query.exec(QStringLiteral("INSERT INTO sentinel(value) VALUES('unchanged')")),
      qPrintable(query.lastError().text()));
    QVERIFY2(
      query.exec(QStringLiteral("PRAGMA user_version = %1").arg(foreignVersion)),
      qPrintable(query.lastError().text()));
    setup.close();
  }
  QSqlDatabase::removeDatabase(setupConnection);

  {
    DbWriteCoordinator coordinator(databasePath);
    QVERIFY2(coordinator.ready(), qPrintable(coordinator.initializationError()));
    QVERIFY2(coordinator.close(2s), "Non-baseline writer thread did not join cleanly");
  }

  const QString verifyConnection =
    QStringLiteral("non_baseline_verify_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  {
    QSqlDatabase verify = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), verifyConnection);
    verify.setDatabaseName(databasePath);
    QVERIFY2(verify.open(), qPrintable(verify.lastError().text()));
    QSqlQuery query(verify);
    QVERIFY(query.exec(QStringLiteral("PRAGMA user_version")));
    QVERIFY(query.next());
    QCOMPARE(query.value(0).toInt(), foreignVersion);
    QVERIFY(query.exec(QStringLiteral("SELECT COUNT(*) FROM sqlite_schema")));
    QVERIFY(query.next());
    QCOMPARE(query.value(0).toInt(), 1);
    QVERIFY(query.exec(QStringLiteral("SELECT value FROM sentinel")));
    QVERIFY(query.next());
    QCOMPARE(query.value(0).toString(), QStringLiteral("unchanged"));
    QVERIFY(!query.next());
    verify.close();
  }
  QSqlDatabase::removeDatabase(verifyConnection);
}

void DbWriteCoordinatorTests::rejectsPreCancelledTaskWithoutInvokingCallback()
{
  QTemporaryDir directory;
  QVERIFY2(directory.isValid(), "Failed to create the temporary database directory");

  DbWriteCoordinator coordinator(directory.filePath(QStringLiteral("pre_cancelled.sqlite")));
  QVERIFY2(coordinator.ready(), qPrintable(coordinator.initializationError()));

  auto cancellationToken = std::make_shared<std::atomic_bool>(true);
  auto callbackCalls = std::make_shared<std::atomic_int>(0);
  auto future = coordinator.submit(
    [callbackCalls](QSqlDatabase&) {
      callbackCalls->fetch_add(1, std::memory_order_relaxed);
      return 42;
    },
    cancellationToken);

  QVERIFY2(
    future.wait_for(2s) == std::future_status::ready,
    "The pre-cancelled task did not resolve within two seconds");
  const QString failure = cancellationFailure(future);
  QVERIFY2(failure.isEmpty(), qPrintable(failure));
  QCOMPARE(callbackCalls->load(std::memory_order_acquire), 0);
  QVERIFY2(coordinator.close(2s), "Coordinator did not stop after rejecting the task");
}

void DbWriteCoordinatorTests::requestStopCancelsQueuedFuturesPromptly()
{
  QTemporaryDir directory;
  QVERIFY2(directory.isValid(), "Failed to create the temporary database directory");

  DbWriteCoordinator coordinator(directory.filePath(QStringLiteral("queued_cancel.sqlite")));
  QVERIFY2(coordinator.ready(), qPrintable(coordinator.initializationError()));

  auto gate = std::make_shared<CallbackGate>();
  ReleaseGateOnExit releaseGate(gate);
  std::future<void> started = gate->started.get_future();
  auto activeFuture = coordinator.submit([gate](QSqlDatabase&) {
    gate->started.set_value();
    gate->waitUntilReleased();
  });
  QVERIFY2(
    started.wait_for(2s) == std::future_status::ready,
    "The blocking callback was not accepted and started");

  constexpr int kQueuedTaskCount = 16;
  auto queuedCallbackCalls = std::make_shared<std::atomic_int>(0);
  std::vector<std::future<int>> queuedFutures;
  queuedFutures.reserve(kQueuedTaskCount);
  for (int task = 0; task < kQueuedTaskCount; ++task)
  {
    queuedFutures.push_back(coordinator.submit([queuedCallbackCalls, task](QSqlDatabase&) {
      queuedCallbackCalls->fetch_add(1, std::memory_order_relaxed);
      return task;
    }));
  }

  const auto stopStarted = std::chrono::steady_clock::now();
  coordinator.requestStop();
  const auto stopElapsed = std::chrono::steady_clock::now() - stopStarted;
  QVERIFY2(stopElapsed < 1s, "requestStop took at least one second to cancel queued tasks");

  for (auto& future : queuedFutures)
  {
    QVERIFY2(
      future.wait_for(0ms) == std::future_status::ready,
      "A queued future was not cancelled by the time requestStop returned");
    const QString failure = cancellationFailure(future);
    QVERIFY2(failure.isEmpty(), qPrintable(failure));
  }
  QCOMPARE(queuedCallbackCalls->load(std::memory_order_acquire), 0);

  gate->release();
  QVERIFY2(
    activeFuture.wait_for(2s) == std::future_status::ready,
    "The owned blocking callback did not exit after its release signal");
  activeFuture.get();
  QVERIFY2(coordinator.close(2s), "Coordinator did not stop after the active callback exited");
}

void DbWriteCoordinatorTests::stopTokenCancelsPendingTaskPromptly()
{
  QTemporaryDir directory;
  QVERIFY2(directory.isValid(), "Failed to create the temporary database directory");

  DbWriteCoordinator coordinator(directory.filePath(QStringLiteral("pending_ticket.sqlite")));
  QVERIFY2(coordinator.ready(), qPrintable(coordinator.initializationError()));

  auto gate = std::make_shared<CallbackGate>();
  ReleaseGateOnExit releaseGate(gate);
  std::future<void> started = gate->started.get_future();
  auto activeFuture = coordinator.submit([gate](QSqlDatabase&) {
    gate->started.set_value();
    gate->waitUntilReleased();
  });
  QVERIFY2(started.wait_for(2s) == std::future_status::ready, "Blocking callback did not start");

  std::stop_source cancellation;
  auto callbackCalls = std::make_shared<std::atomic_int>(0);
  auto pendingFuture = coordinator.submitCancellable(
    [callbackCalls](QSqlDatabase&) {
      callbackCalls->fetch_add(1, std::memory_order_relaxed);
      return 17;
    },
    cancellation.get_token());

  const auto cancelStarted = std::chrono::steady_clock::now();
  QVERIFY(cancellation.request_stop());
  const auto cancelElapsed = std::chrono::steady_clock::now() - cancelStarted;
  QVERIFY2(cancelElapsed < 250ms, "Pending ticket cancellation took at least 250 ms");
  QVERIFY2(
    pendingFuture.wait_for(0ms) == std::future_status::ready,
    "Pending cancellable future was not ready when request_stop returned");
  const QString failure = cancellationFailure(pendingFuture);
  QVERIFY2(failure.isEmpty(), qPrintable(failure));
  QCOMPARE(callbackCalls->load(std::memory_order_acquire), 0);

  gate->release();
  QVERIFY2(
    activeFuture.wait_for(2s) == std::future_status::ready, "Blocking callback did not exit");
  activeFuture.get();
  QVERIFY2(coordinator.close(2s), "Coordinator did not join after pending cancellation");
}

void DbWriteCoordinatorTests::cancelledPendingTasksDoNotExhaustQueueCapacity()
{
  QTemporaryDir directory;
  QVERIFY2(directory.isValid(), "Failed to create the temporary database directory");

  DbWriteCoordinator coordinator(directory.filePath(QStringLiteral("cancelled_capacity.sqlite")));
  QVERIFY2(coordinator.ready(), qPrintable(coordinator.initializationError()));

  auto gate = std::make_shared<CallbackGate>();
  ReleaseGateOnExit releaseGate(gate);
  std::future<void> started = gate->started.get_future();
  auto activeFuture = coordinator.submit([gate](QSqlDatabase&) {
    gate->started.set_value();
    gate->waitUntilReleased();
  });
  QVERIFY2(started.wait_for(2s) == std::future_status::ready, "Blocking callback did not start");

  constexpr int kQueueCapacity = 256;
  auto cancelledCallbackCalls = std::make_shared<std::atomic_int>(0);
  std::vector<std::stop_source> cancellations(kQueueCapacity);
  std::vector<std::future<int>> cancelledFutures;
  cancelledFutures.reserve(kQueueCapacity);
  for (int task = 0; task < kQueueCapacity; ++task)
  {
    cancelledFutures.push_back(coordinator.submitCancellable(
      [cancelledCallbackCalls, task](QSqlDatabase&) {
        cancelledCallbackCalls->fetch_add(1, std::memory_order_relaxed);
        return task;
      },
      cancellations[task].get_token()));
  }

  for (auto& cancellation : cancellations)
  {
    QVERIFY(cancellation.request_stop());
  }
  for (auto& future : cancelledFutures)
  {
    QVERIFY2(
      future.wait_for(0ms) == std::future_status::ready,
      "A cancelled queued future was not ready when request_stop returned");
    const QString failure = cancellationFailure(future);
    QVERIFY2(failure.isEmpty(), qPrintable(failure));
  }

  auto replacementCalls = std::make_shared<std::atomic_int>(0);
  auto continuationFinished = std::make_shared<std::promise<void>>();
  std::future<void> continuationFuture = continuationFinished->get_future();
  QVERIFY2(
    coordinator.continuationPort().submit(
      [continuationFinished](QSqlDatabase&) { continuationFinished->set_value(); }),
    "Continuation submission was rejected by already-cancelled queued tasks");
  auto replacementFuture = coordinator.submit([replacementCalls](QSqlDatabase&) {
    replacementCalls->fetch_add(1, std::memory_order_relaxed);
    return 313;
  });
  QVERIFY2(
    replacementFuture.wait_for(0ms) == std::future_status::timeout,
    "Replacement submission was rejected instead of waiting behind the active writer");

  gate->release();
  QVERIFY2(
    activeFuture.wait_for(2s) == std::future_status::ready, "Blocking callback did not exit");
  activeFuture.get();
  QVERIFY2(
    continuationFuture.wait_for(2s) == std::future_status::ready,
    "Replacement continuation did not run");
  QVERIFY2(replacementFuture.wait_for(2s) == std::future_status::ready, "Replacement did not run");
  QCOMPARE(replacementFuture.get(), 313);
  QCOMPARE(cancelledCallbackCalls->load(std::memory_order_acquire), 0);
  QCOMPARE(replacementCalls->load(std::memory_order_acquire), 1);
  QVERIFY2(coordinator.close(2s), "Coordinator did not join after queue-capacity recovery");
}

void DbWriteCoordinatorTests::terminalContinuationIsAcceptedWhenNormalQueueIsSaturated()
{
  QTemporaryDir directory;
  QVERIFY2(directory.isValid(), "Failed to create the temporary database directory");

  DbWriteCoordinator coordinator(directory.filePath(QStringLiteral("terminal_capacity.sqlite")));
  QVERIFY2(coordinator.ready(), qPrintable(coordinator.initializationError()));

  auto gate = std::make_shared<CallbackGate>();
  ReleaseGateOnExit releaseGate(gate);
  std::future<void> started = gate->started.get_future();
  auto activeFuture = coordinator.submit([gate](QSqlDatabase&) {
    gate->started.set_value();
    gate->waitUntilReleased();
  });
  QVERIFY2(started.wait_for(2s) == std::future_status::ready, "Blocking callback did not start");

  constexpr int kNormalQueueCapacity = 256;
  auto normalCallbackCalls = std::make_shared<std::atomic_int>(0);
  std::vector<std::future<void>> normalFutures;
  normalFutures.reserve(kNormalQueueCapacity);
  for (int task = 0; task < kNormalQueueCapacity; ++task)
  {
    normalFutures.push_back(coordinator.submit([normalCallbackCalls](QSqlDatabase&) {
      normalCallbackCalls->fetch_add(1, std::memory_order_relaxed);
    }));
    QVERIFY2(
      normalFutures.back().wait_for(0ms) == std::future_status::timeout,
      "Normal queue saturated before its documented capacity");
  }

  auto terminalFinished = std::make_shared<std::promise<void>>();
  std::future<void> terminalFuture = terminalFinished->get_future();
  QVERIFY2(
    coordinator.continuationPort().submitTerminal(
      [terminalFinished](QSqlDatabase&) { terminalFinished->set_value(); }),
    "Terminal continuation was rejected by saturation of the independent normal queue");

  gate->release();
  QVERIFY2(
    activeFuture.wait_for(2s) == std::future_status::ready, "Blocking callback did not exit");
  activeFuture.get();
  QVERIFY2(
    terminalFuture.wait_for(2s) == std::future_status::ready,
    "Accepted terminal continuation did not run");

  coordinator.requestStop();
  for (auto& future : normalFutures)
  {
    if (future.wait_for(0ms) != std::future_status::ready)
    {
      continue;
    }
    try
    {
      future.get();
    }
    catch (const DbWriteCoordinator::Cancelled&)
    {}
  }
  QVERIFY2(coordinator.close(2s), "Coordinator did not stop after terminal lane saturation test");
}

void DbWriteCoordinatorTests::requestStopDrainsAcceptedTerminalContinuation()
{
  QTemporaryDir directory;
  QVERIFY2(directory.isValid(), "Failed to create the temporary database directory");

  DbWriteCoordinator coordinator(directory.filePath(QStringLiteral("terminal_stop.sqlite")));
  QVERIFY2(coordinator.ready(), qPrintable(coordinator.initializationError()));

  auto gate = std::make_shared<CallbackGate>();
  ReleaseGateOnExit releaseGate(gate);
  std::future<void> started = gate->started.get_future();
  auto activeFuture = coordinator.submit([gate](QSqlDatabase&) {
    gate->started.set_value();
    gate->waitUntilReleased();
  });
  QVERIFY2(started.wait_for(2s) == std::future_status::ready, "Blocking callback did not start");

  constexpr int kNormalTaskCount = 16;
  auto normalCallbackCalls = std::make_shared<std::atomic_int>(0);
  std::vector<std::future<int>> normalFutures;
  normalFutures.reserve(kNormalTaskCount);
  for (int task = 0; task < kNormalTaskCount; ++task)
  {
    normalFutures.push_back(coordinator.submit([normalCallbackCalls, task](QSqlDatabase&) {
      normalCallbackCalls->fetch_add(1, std::memory_order_relaxed);
      return task;
    }));
  }

  auto terminalCallbackCalls = std::make_shared<std::atomic_int>(0);
  auto terminalFinished = std::make_shared<std::promise<void>>();
  std::future<void> terminalFuture = terminalFinished->get_future();
  QVERIFY2(
    coordinator.continuationPort().submitTerminal(
      [terminalCallbackCalls, terminalFinished](QSqlDatabase&) {
        terminalCallbackCalls->fetch_add(1, std::memory_order_relaxed);
        terminalFinished->set_value();
      }),
    "Terminal continuation was not accepted before shutdown");

  coordinator.requestStop();
  for (auto& future : normalFutures)
  {
    QVERIFY2(
      future.wait_for(0ms) == std::future_status::ready,
      "Ordinary queued future was not cancelled when stop was requested");
    const QString failure = cancellationFailure(future);
    QVERIFY2(failure.isEmpty(), qPrintable(failure));
  }
  QCOMPARE(normalCallbackCalls->load(std::memory_order_acquire), 0);
  QVERIFY2(
    terminalFuture.wait_for(50ms) == std::future_status::timeout,
    "Terminal continuation ran concurrently with the active writer callback");

  gate->release();
  QVERIFY2(
    activeFuture.wait_for(2s) == std::future_status::ready, "Blocking callback did not exit");
  activeFuture.get();
  QVERIFY2(
    terminalFuture.wait_for(2s) == std::future_status::ready,
    "Accepted terminal continuation was discarded during orderly shutdown");
  QCOMPARE(terminalCallbackCalls->load(std::memory_order_acquire), 1);
  QVERIFY2(coordinator.close(2s), "Coordinator did not join after draining terminal work");
}

void DbWriteCoordinatorTests::throwingResultMoveReachesFuture()
{
  QTemporaryDir directory;
  QVERIFY2(directory.isValid(), "Failed to create the temporary database directory");

  DbWriteCoordinator coordinator(directory.filePath(QStringLiteral("throwing_result.sqlite")));
  QVERIFY2(coordinator.ready(), qPrintable(coordinator.initializationError()));

  auto future = coordinator.submit([](QSqlDatabase&) { return ThrowOnMove{}; });
  QVERIFY2(future.wait_for(2s) == std::future_status::ready, "Throwing result did not resolve");
  try
  {
    static_cast<void>(future.get());
    QFAIL("Throwing result move unexpectedly completed normally");
  }
  catch (const std::runtime_error& error)
  {
    QCOMPARE(QString::fromLocal8Bit(error.what()), QStringLiteral("throwing result move"));
  }
  catch (...)
  {
    QFAIL("Throwing result move did not preserve the original exception");
  }
  QVERIFY2(coordinator.close(2s), "Coordinator did not join after throwing-result test");
}

void DbWriteCoordinatorTests::throwingTaskRollsBackItsOpenTransaction()
{
  QTemporaryDir directory;
  QVERIFY2(directory.isValid(), "Failed to create the temporary database directory");

  DbWriteCoordinator coordinator(
    directory.filePath(QStringLiteral("throwing_transaction.sqlite")));
  QVERIFY2(coordinator.ready(), qPrintable(coordinator.initializationError()));

  QVERIFY(coordinator.execute([](QSqlDatabase& database) {
    return QSqlQuery(database).exec(QStringLiteral("CREATE TABLE rows(value INTEGER)"));
  }));
  auto throwing = coordinator.submit([](QSqlDatabase& database) {
    if (!database.transaction()
        || !QSqlQuery(database).exec(QStringLiteral("INSERT INTO rows VALUES(1)")))
    {
      throw std::logic_error("fixture could not open its transaction");
    }
    throw std::runtime_error("callable failed inside its transaction");
  });
  QVERIFY_THROWS_EXCEPTION(std::runtime_error, throwing.get());

  // The next task must find the shared connection outside any transaction and
  // the thrown task's row gone.
  const QString nextError = coordinator.execute([](QSqlDatabase& database) -> QString {
    if (!database.transaction())
    {
      return QStringLiteral("transaction: ") + database.lastError().text();
    }
    QSqlQuery insert(database);
    if (!insert.exec(QStringLiteral("INSERT INTO rows VALUES(2)")))
    {
      return QStringLiteral("insert: ") + insert.lastError().text();
    }
    if (!database.commit())
    {
      return QStringLiteral("commit: ") + database.lastError().text();
    }
    return {};
  });
  QVERIFY2(nextError.isEmpty(), qPrintable(nextError));
  const QStringList values = coordinator.execute([](QSqlDatabase& database) {
    QStringList rows;
    QSqlQuery query(database);
    if (query.exec(QStringLiteral("SELECT value FROM rows ORDER BY value")))
    {
      while (query.next())
      {
        rows << query.value(0).toString();
      }
    }
    return rows;
  });
  QCOMPARE(values, QStringList{QStringLiteral("2")});
  QVERIFY2(coordinator.close(2s), "Coordinator did not join after throwing-transaction test");
}

void DbWriteCoordinatorTests::releasePolicyCompletionCancellationRaceIsExactlyOnce()
{
  QTemporaryDir directory;
  QVERIFY2(directory.isValid(), "Failed to create the temporary database directory");

  DbWriteCoordinator coordinator(directory.filePath(QStringLiteral("completion_race.sqlite")));
  QVERIFY2(coordinator.ready(), qPrintable(coordinator.initializationError()));

  constexpr int kRaceCount = 100;
  for (int race = 0; race < kRaceCount; ++race)
  {
    auto gate = std::make_shared<CallbackGate>();
    std::future<void> started = gate->started.get_future();
    auto callbackFinished = std::make_shared<std::promise<void>>();
    std::future<void> finished = callbackFinished->get_future();
    std::stop_source cancellation;
    auto future = coordinator.submitCancellable(
      [callbackFinished, gate](QSqlDatabase&) {
        gate->started.set_value();
        gate->waitUntilReleased();
        callbackFinished->set_value();
        return 29;
      },
      cancellation.get_token(),
      DbWriteCoordinator::RunningCancellationPolicy::ReleaseCallerWhenRunning);
    QVERIFY2(started.wait_for(2s) == std::future_status::ready, "Race callback did not start");

    std::barrier raceStart(2);
    std::jthread cancelThread([&cancellation, &raceStart]() {
      raceStart.arrive_and_wait();
      static_cast<void>(cancellation.request_stop());
    });
    raceStart.arrive_and_wait();
    gate->release();
    cancelThread.join();

    QVERIFY2(future.wait_for(2s) == std::future_status::ready, "Race future did not resolve");
    try
    {
      QCOMPARE(future.get(), 29);
    }
    catch (const DbWriteCoordinator::Cancelled&)
    {}
    catch (...)
    {
      QFAIL("Completion/cancellation race produced an unexpected future exception");
    }
    QVERIFY2(finished.wait_for(2s) == std::future_status::ready, "Race callback did not finish");
  }

  QVERIFY2(coordinator.close(2s), "Coordinator did not join after completion races");
}

void DbWriteCoordinatorTests::defaultRunningCancellationWaitsForCallable()
{
  QTemporaryDir directory;
  QVERIFY2(directory.isValid(), "Failed to create the temporary database directory");

  DbWriteCoordinator coordinator(directory.filePath(QStringLiteral("running_wait.sqlite")));
  QVERIFY2(coordinator.ready(), qPrintable(coordinator.initializationError()));

  auto gate = std::make_shared<CallbackGate>();
  ReleaseGateOnExit releaseGate(gate);
  std::future<void> started = gate->started.get_future();
  std::stop_source cancellation;
  auto future = coordinator.submitCancellable(
    [gate](QSqlDatabase&) {
      gate->started.set_value();
      gate->waitUntilReleased();
      return 73;
    },
    cancellation.get_token());
  QVERIFY2(started.wait_for(2s) == std::future_status::ready, "Cancellable callback did not start");

  QVERIFY(cancellation.request_stop());
  QVERIFY2(
    future.wait_for(100ms) == std::future_status::timeout,
    "Default running cancellation released the caller before the callback finished");

  gate->release();
  QVERIFY2(future.wait_for(2s) == std::future_status::ready, "Running callback did not finish");
  QCOMPARE(future.get(), 73);
  QVERIFY2(coordinator.close(2s), "Coordinator did not join after default cancellation policy");
}

void DbWriteCoordinatorTests::runningReleasePolicyReleasesCallerAndStillJoins()
{
  QTemporaryDir directory;
  QVERIFY2(directory.isValid(), "Failed to create the temporary database directory");

  DbWriteCoordinator coordinator(directory.filePath(QStringLiteral("running_release.sqlite")));
  QVERIFY2(coordinator.ready(), qPrintable(coordinator.initializationError()));

  auto gate = std::make_shared<CallbackGate>();
  ReleaseGateOnExit releaseGate(gate);
  std::future<void> started = gate->started.get_future();
  auto callbackCalls = std::make_shared<std::atomic_int>(0);
  auto callbackFinished = std::make_shared<std::promise<void>>();
  std::future<void> finished = callbackFinished->get_future();
  std::stop_source cancellation;
  auto future = coordinator.submitCancellable(
    [callbackCalls, callbackFinished, gate](QSqlDatabase&) {
      callbackCalls->fetch_add(1, std::memory_order_relaxed);
      gate->started.set_value();
      gate->waitUntilReleased();
      callbackFinished->set_value();
      return 91;
    },
    cancellation.get_token(),
    DbWriteCoordinator::RunningCancellationPolicy::ReleaseCallerWhenRunning);
  QVERIFY2(
    started.wait_for(2s) == std::future_status::ready, "Release-policy callback did not start");

  const auto cancelStarted = std::chrono::steady_clock::now();
  QVERIFY(cancellation.request_stop());
  const auto cancelElapsed = std::chrono::steady_clock::now() - cancelStarted;
  QVERIFY2(cancelElapsed < 250ms, "Running caller release took at least 250 ms");
  QVERIFY2(
    future.wait_for(0ms) == std::future_status::ready,
    "Release-policy future was not ready when request_stop returned");
  const QString failure = cancellationFailure(future);
  QVERIFY2(failure.isEmpty(), qPrintable(failure));
  QCOMPARE(callbackCalls->load(std::memory_order_acquire), 1);

  // Repeated shutdown cancellation is idempotent: it neither double-completes
  // the promise nor detaches the still-running callable.
  coordinator.requestStop();
  QVERIFY2(
    !coordinator.close(50ms),
    "Coordinator reported a joined writer while the released callable was blocked");
  QCOMPARE(callbackCalls->load(std::memory_order_acquire), 1);

  gate->release();
  QVERIFY2(
    finished.wait_for(2s) == std::future_status::ready,
    "Writer did not retain and finish the released callable");
  const auto stoppedDeadline = std::chrono::steady_clock::now() + 2s;
  while (!coordinator.close(0ms) && std::chrono::steady_clock::now() < stoppedDeadline)
  {
    std::this_thread::sleep_for(5ms);
  }
  QVERIFY2(coordinator.close(0ms), "Released callable's writer did not join cleanly");
  QCOMPARE(callbackCalls->load(std::memory_order_acquire), 1);
}

void DbWriteCoordinatorTests::closeReturnsWithinBudgetForNonCooperativeCallback()
{
  QTemporaryDir directory;
  QVERIFY2(directory.isValid(), "Failed to create the temporary database directory");

  DbWriteCoordinator coordinator(directory.filePath(QStringLiteral("bounded_close.sqlite")));
  QVERIFY2(coordinator.ready(), qPrintable(coordinator.initializationError()));

  auto gate = std::make_shared<CallbackGate>();
  ReleaseGateOnExit releaseGate(gate);
  std::future<void> started = gate->started.get_future();
  auto activeFuture = coordinator.submit([gate](QSqlDatabase&) {
    gate->started.set_value();
    gate->waitUntilReleased();
  });
  QVERIFY2(
    started.wait_for(2s) == std::future_status::ready,
    "The deliberately non-cooperative callback did not start");

  const auto closeStarted = std::chrono::steady_clock::now();
  const bool stoppedWithinBudget = coordinator.close(500ms);
  const auto closeElapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::steady_clock::now() - closeStarted);

  QVERIFY2(!stoppedWithinBudget, "close unexpectedly reported a stopped blocked callback");
  QVERIFY2(
    closeElapsed < 1500ms,
    qPrintable(QStringLiteral("close(500ms) returned after %1 ms").arg(closeElapsed.count())));
  QVERIFY2(
    activeFuture.wait_for(0ms) == std::future_status::timeout,
    "The callback must still be blocked when bounded close returns");

  gate->release();
  QVERIFY2(
    activeFuture.wait_for(2s) == std::future_status::ready,
    "The owner-bound callback did not exit shortly after the assertion and release signal");
  activeFuture.get();

  const auto stoppedDeadline = std::chrono::steady_clock::now() + 2s;
  while (!coordinator.close(0ms) && std::chrono::steady_clock::now() < stoppedDeadline)
  {
    std::this_thread::sleep_for(5ms);
  }
  QVERIFY2(
    coordinator.close(0ms),
    "The owner-bound worker did not finish after its callback state was released");
}

void DbWriteCoordinatorTests::concurrentCloseCallsJoinExactlyOnce()
{
  QTemporaryDir directory;
  QVERIFY2(directory.isValid(), "Failed to create the temporary database directory");

  DbWriteCoordinator coordinator(directory.filePath(QStringLiteral("concurrent_close.sqlite")));
  QVERIFY2(coordinator.ready(), qPrintable(coordinator.initializationError()));

  std::barrier closeStart(3);
  std::atomic_bool firstClosed{false};
  std::atomic_bool secondClosed{false};
  std::jthread first([&]() {
    closeStart.arrive_and_wait();
    firstClosed.store(coordinator.close(2s), std::memory_order_release);
  });
  std::jthread second([&]() {
    closeStart.arrive_and_wait();
    secondClosed.store(coordinator.close(2s), std::memory_order_release);
  });
  closeStart.arrive_and_wait();
  first.join();
  second.join();

  QVERIFY2(firstClosed.load(std::memory_order_acquire), "First concurrent close failed");
  QVERIFY2(secondClosed.load(std::memory_order_acquire), "Second concurrent close failed");
  QVERIFY2(coordinator.close(0ms), "Coordinator was not left in a joined stopped state");
}

QTEST_GUILESS_MAIN(DbWriteCoordinatorTests)

#include "DbWriteCoordinatorTests.moc"
