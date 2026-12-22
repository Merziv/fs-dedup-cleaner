#include "DatabaseManager.h"
#include "DatabaseSchema.h"
#include "DbWriteCoordinator.h"
#include "PathUtils.h"
#include "ScanWorker.h"

#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QTemporaryDir>
#include <QtCore/QTemporaryFile>
#include <QtCore/QUuid>
#include <QtCore/QVariant>
#include <QtSql/QSqlDatabase>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <QtTest/QTest>
#include <chrono>
#include <condition_variable>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <tuple>

namespace {

using namespace std::chrono_literals;

constexpr qint64 kWriteLockBudgetMs = 500;

bool writeTestFile(const QString& path, const QByteArray& bytes)
{
  QFile file(path);
  if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
  {
    return false;
  }
  return file.write(bytes) == bytes.size();
}

qint64 integerScalar(
  QSqlDatabase& database, const QString& sql, const QVariantList& bindValues, QString* errorMessage)
{
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }

  QSqlQuery query(database);
  if (!query.prepare(sql))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = query.lastError().text();
    }
    return -1;
  }
  for (const QVariant& value : bindValues)
  {
    query.addBindValue(value);
  }
  if (!query.exec())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = query.lastError().text();
    }
    return -1;
  }
  if (!query.next())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("Scalar query returned no row: %1").arg(sql);
    }
    return -1;
  }
  return query.value(0).toLongLong();
}

bool enableForeignKeys(QSqlDatabase& database, QString* errorMessage = nullptr)
{
  QSqlQuery pragma(database);
  if (!pragma.exec(QStringLiteral("PRAGMA foreign_keys = ON")))
  {
    if (errorMessage != nullptr)
      *errorMessage = pragma.lastError().text();
    return false;
  }
  if (!pragma.exec(QStringLiteral("PRAGMA foreign_keys")) || !pragma.next()
      || pragma.value(0).toInt() != 1)
  {
    if (errorMessage != nullptr)
      *errorMessage = QStringLiteral("SQLite foreign-key enforcement is not enabled.");
    return false;
  }
  return true;
}

struct CompletedRunState final
{
  qint64 runId = 0;
  qint64 fileRows = -1;
  QString errorMessage;
};

CompletedRunState readLatestCompletedRun(QSqlDatabase& database)
{
  CompletedRunState state;
  state.runId = integerScalar(
    database,
    QStringLiteral(
      "SELECT COALESCE(MAX(id), 0) FROM scan_runs "
      "WHERE finished_ms > 0"),
    {},
    &state.errorMessage);
  if (!state.errorMessage.isEmpty() || state.runId <= 0)
  {
    return state;
  }

  state.fileRows = integerScalar(
    database,
    QStringLiteral("SELECT COUNT(*) FROM files WHERE last_seen_run = ?"),
    {state.runId},
    &state.errorMessage);
  return state;
}

struct PreservedRunState final
{
  qint64 completedRunRows = -1;
  qint64 completedFileRows = -1;
  qint64 laterRunRows = -1;
  qint64 laterCompletedRunRows = -1;
  QString errorMessage;
};

PreservedRunState readPreservedRunState(QSqlDatabase& database, const qint64 completedRunId)
{
  PreservedRunState state;
  const QVariantList runIdBind{completedRunId};
  state.completedRunRows = integerScalar(
    database,
    QStringLiteral("SELECT COUNT(*) FROM scan_runs WHERE id = ? AND finished_ms > 0"),
    runIdBind,
    &state.errorMessage);
  if (!state.errorMessage.isEmpty())
  {
    return state;
  }

  state.completedFileRows = integerScalar(
    database,
    QStringLiteral("SELECT COUNT(*) FROM files WHERE last_seen_run = ?"),
    runIdBind,
    &state.errorMessage);
  if (!state.errorMessage.isEmpty())
  {
    return state;
  }

  state.laterRunRows = integerScalar(
    database,
    QStringLiteral("SELECT COUNT(*) FROM scan_runs WHERE id > ?"),
    runIdBind,
    &state.errorMessage);
  if (!state.errorMessage.isEmpty())
  {
    return state;
  }

  state.laterCompletedRunRows = integerScalar(
    database,
    QStringLiteral("SELECT COUNT(*) FROM scan_runs WHERE id > ? AND finished_ms > 0"),
    runIdBind,
    &state.errorMessage);
  return state;
}

struct PartialPublicationState final
{
  qint64 originalFullRunRows = -1;
  qint64 originalFullFileRows = -1;
  qint64 partialRunId = 0;
  qint64 laterPartialRunRows = -1;
  qint64 laterFullRunRows = -1;
  qint64 laterUnfinishedRunRows = -1;
  qint64 partialFileRows = -1;
  qint64 totalFileRows = -1;
  qint64 distinctPathKeyRows = -1;
  qint64 remainingStageRows = -1;
  QString errorMessage;
};

PartialPublicationState
  readPartialPublicationState(QSqlDatabase& database, const qint64 originalFullRunId)
{
  PartialPublicationState state;
  const QVariantList originalRunBind{originalFullRunId};
  state.originalFullRunRows = integerScalar(
    database,
    QStringLiteral(
      "SELECT COUNT(*) FROM scan_runs "
      "WHERE id = ? AND finished_ms > 0"),
    originalRunBind,
    &state.errorMessage);
  if (!state.errorMessage.isEmpty())
  {
    return state;
  }

  state.originalFullFileRows = integerScalar(
    database,
    QStringLiteral("SELECT COUNT(*) FROM files WHERE last_seen_run = ?"),
    originalRunBind,
    &state.errorMessage);
  if (!state.errorMessage.isEmpty())
  {
    return state;
  }

  state.partialRunId = integerScalar(
    database,
    QStringLiteral(
      "SELECT COALESCE(MAX(id), 0) FROM scan_runs "
      "WHERE id > ? AND finished_ms > 0 AND is_partial = 1"),
    originalRunBind,
    &state.errorMessage);
  if (!state.errorMessage.isEmpty())
  {
    return state;
  }

  state.laterPartialRunRows = integerScalar(
    database,
    QStringLiteral(
      "SELECT COUNT(*) FROM scan_runs "
      "WHERE id > ? AND finished_ms > 0 AND is_partial = 1"),
    originalRunBind,
    &state.errorMessage);
  if (!state.errorMessage.isEmpty())
  {
    return state;
  }

  state.laterFullRunRows = integerScalar(
    database,
    QStringLiteral(
      "SELECT COUNT(*) FROM scan_runs "
      "WHERE id > ? AND finished_ms > 0 AND is_partial = 0"),
    originalRunBind,
    &state.errorMessage);
  if (!state.errorMessage.isEmpty())
  {
    return state;
  }

  state.laterUnfinishedRunRows = integerScalar(
    database,
    QStringLiteral("SELECT COUNT(*) FROM scan_runs WHERE id > ? AND finished_ms = 0"),
    originalRunBind,
    &state.errorMessage);
  if (!state.errorMessage.isEmpty())
  {
    return state;
  }

  state.partialFileRows = integerScalar(
    database,
    QStringLiteral("SELECT COUNT(*) FROM files WHERE last_seen_run = ?"),
    {state.partialRunId},
    &state.errorMessage);
  if (!state.errorMessage.isEmpty())
  {
    return state;
  }

  state.totalFileRows =
    integerScalar(database, QStringLiteral("SELECT COUNT(*) FROM files"), {}, &state.errorMessage);
  if (!state.errorMessage.isEmpty())
  {
    return state;
  }

  state.distinctPathKeyRows = integerScalar(
    database,
    QStringLiteral("SELECT COUNT(*) FROM (SELECT DISTINCT dir_id, leaf_name FROM files)"),
    {},
    &state.errorMessage);
  if (!state.errorMessage.isEmpty())
  {
    return state;
  }

  state.remainingStageRows = integerScalar(
    database,
    QStringLiteral("SELECT COUNT(*) FROM scan_stage_files WHERE last_seen_run = ?"),
    {state.partialRunId},
    &state.errorMessage);
  return state;
}

bool writerTransactionProbe(QSqlDatabase& database)
{
  if (!database.transaction())
  {
    return false;
  }

  QSqlQuery query(database);
  const bool succeeded =
    query.exec(
      QStringLiteral("CREATE TEMP TABLE IF NOT EXISTS db_concurrency_writer_probe(value INTEGER)"))
    && query.exec(QStringLiteral("INSERT INTO db_concurrency_writer_probe(value) VALUES(1)"));
  return database.rollback() && succeeded;
}

struct BeginImmediateResult final
{
  bool acquired = false;
  qint64 elapsedMs = 0;
  QString errorMessage;
};

BeginImmediateResult
  acquireBeginImmediateWithin(const QString& databasePath, const std::chrono::milliseconds budget)
{
  BeginImmediateResult result;
  QElapsedTimer elapsed;
  elapsed.start();

  const QString connectionName =
    QStringLiteral("database_concurrency_probe_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
  database.setDatabaseName(databasePath);
  if (!database.open())
  {
    result.errorMessage = database.lastError().text();
  }
  else
  {
    {
      QSqlQuery pragma(database);
      if (!pragma.exec(QStringLiteral("PRAGMA busy_timeout = 0")))
      {
        result.errorMessage = pragma.lastError().text();
      }
    }

    const qint64 budgetMs = qMax<qint64>(0, budget.count());
    while (result.errorMessage.isEmpty())
    {
      bool beganImmediate = false;
      {
        QSqlQuery begin(database);
        beganImmediate = begin.exec(QStringLiteral("BEGIN IMMEDIATE"));
        if (!beganImmediate)
        {
          result.errorMessage = begin.lastError().text();
        }
      }

      if (beganImmediate)
      {
        result.acquired = true;
        result.elapsedMs = elapsed.elapsed();
        if (!database.rollback())
        {
          result.errorMessage = database.lastError().text();
        }
        break;
      }

      if (elapsed.elapsed() >= budgetMs)
      {
        break;
      }
      result.errorMessage.clear();
      std::this_thread::sleep_for(1ms);
    }
  }

  if (!result.acquired)
  {
    result.elapsedMs = elapsed.elapsed();
  }
  database.close();
  database = QSqlDatabase();
  QSqlDatabase::removeDatabase(connectionName);
  return result;
}

class ProbeGate final
{
public:
  void enterAndWait()
  {
    std::unique_lock lock(m_mutex);
    m_entered = true;
    m_condition.notify_all();
    m_condition.wait(lock, [this]() { return m_released; });
  }

  [[nodiscard]] bool waitUntilEntered(const std::chrono::milliseconds timeout)
  {
    std::unique_lock lock(m_mutex);
    return m_condition.wait_for(lock, timeout, [this]() { return m_entered; });
  }

  void release()
  {
    {
      std::lock_guard lock(m_mutex);
      m_released = true;
    }
    m_condition.notify_all();
  }

private:
  std::mutex m_mutex;
  std::condition_variable m_condition;
  bool m_entered = false;
  bool m_released = false;
};

class ReleaseProbeGateOnExit final
{
public:
  explicit ReleaseProbeGateOnExit(std::shared_ptr<ProbeGate> gate) : m_gate(std::move(gate))
  {}

  ~ReleaseProbeGateOnExit()
  {
    m_gate->release();
  }

private:
  std::shared_ptr<ProbeGate> m_gate;
};

}  // namespace

class DatabaseConcurrencyTests final : public QObject
{
  Q_OBJECT

private slots:
  void manualTargetCountBindsRunBeforeGenerationSnapshot()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString databasePath =
      QDir(directory.path()).filePath(QStringLiteral("manual-target.sqlite"));
    const QString scope = QDir(directory.path()).filePath(QStringLiteral("scope"));
    const QString path = QDir(scope).filePath(QStringLiteral("cached.jpg"));
    const QByteArray scopePrefix = dedup::binaryPathKeyForDatabase(
                                     QStringView(QDir::cleanPath(scope) + QLatin1Char('/')))
                                     .value_or(QByteArray{});
    const QByteArray pathKey =
      dedup::binaryPathKeyForDatabase(QStringView(path)).value_or(QByteArray{});
    QVERIFY(!scopePrefix.isEmpty());
    QVERIFY(!pathKey.isEmpty());

    const QString connection = QStringLiteral("manual_target_count_%1")
                                 .arg(QUuid::createUuid().toString(QUuid::Id128));
    {
      QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
      database.setDatabaseName(databasePath);
      QVERIFY2(database.open(), qPrintable(database.lastError().text()));
      QString foreignKeyError;
      QVERIFY2(enableForeignKeys(database, &foreignKeyError), qPrintable(foreignKeyError));
      QString schemaError;
      QVERIFY2(dedup::ensureDatabaseSchema(database, &schemaError), qPrintable(schemaError));
      const auto split = dedup::splitCanonicalFilePath(QStringView(path));
      QVERIFY(split.has_value());
      qint64 dirId = 0;
      QVERIFY2(
        dedup::ensureFileDirectoryId(database, split->dirPath, split->dirKey, &dirId, &schemaError),
        qPrintable(schemaError));
      QSqlQuery query(database);
      QVERIFY2(
        query.exec(QStringLiteral(
          "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode) VALUES(1,0,1,0)")),
        qPrintable(query.lastError().text()));
      QVERIFY(query.prepare(QStringLiteral(
        "INSERT INTO files("
        "file_id,dir_id,leaf_name,hash,size_bytes,media_type,volume_serial,last_seen_run,"
        "first_indexed_ms,last_attempt_ms,last_successful_ms,last_manual_run_id) "
        "VALUES(?,?,?,?,?,?,?,?,?,?,?,?)")));
      query.bindValue(0, qint64{1});
      query.bindValue(1, dirId);
      query.bindValue(2, split->leafName);
      query.bindValue(3, QByteArray(32, '\0'));
      query.bindValue(4, qint64{1024});
      query.bindValue(5, 1);
      query.bindValue(6, qint64{777});
      query.bindValue(7, qint64{1});
      query.bindValue(8, qint64{20});
      query.bindValue(9, qint64{10});
      query.bindValue(10, qint64{0});
      query.bindValue(11, qint64{1});  // superseded manual run
      QVERIFY2(query.exec(), qPrintable(query.lastError().text()));

      DatabaseManager::CacheValidationCountRequest request;
      request.runId = 2;
      request.targetGeneration = 1;
      request.scopePathKeyPrefix = scopePrefix;
      request.lane = DatabaseManager::CacheValidationOrderingLane::Timestamped;
      request.timestampLane =
        DatabaseManager::CacheValidationTimestampLane::NeverSuccessfullyVerified;
      request.volumeSerial = 777;
      auto counted = DatabaseManager::countCacheValidationEligibleRowsFromDatabase(
        database, request);
      QVERIFY2(counted.complete, qPrintable(counted.errorMessage));
      QCOMPARE(counted.count, qint64{1});

      request.lane = DatabaseManager::CacheValidationOrderingLane::Untracked;
      request.untrackedOnly = false;
      request.volumeSerial = 0;
      counted = DatabaseManager::countCacheValidationEligibleRowsFromDatabase(database, request);
      QVERIFY2(counted.complete, qPrintable(counted.errorMessage));
      QCOMPARE(counted.count, qint64{1});
      database.close();
    }
    QSqlDatabase::removeDatabase(connection);
  }

  void cancelledScanReleasesWriteLockAndPreservesCompletedRun();
  void cancellationStopsStaleSpoolScavengeBeforeAndDuringStreaming();
  void pendingWriterCancellationReturnsWithinBudgetAndPreservesCompletedRun();
  void cleanupDryRunFilesystemProbeDoesNotOwnWriteTransaction();
  void cacheCleanupReportsAffectedGroups();
  void excludedScopePruningPublishesBoundedWriteSlices();
  void cancellationDuringShadowPublicationPreservesLiveRows();
  void mediaSpecificShadowPublicationPreservesUnaffectedRows();
  void walCheckpointEscalatesOnlyWithoutPinnedReader();
  void walCheckpointFailsClosedForNonRegularSidecar();
};

void DatabaseConcurrencyTests::cancelledScanReleasesWriteLockAndPreservesCompletedRun()
{
  QTemporaryDir directory;
  QVERIFY2(directory.isValid(), "Failed to create the temporary database directory");

  const QString scopePath = QDir(directory.path()).filePath(QStringLiteral("scope"));
  QVERIFY(QDir().mkpath(scopePath));
  const QByteArray duplicateBytes("bounded cancellation duplicate bytes");
  QVERIFY(writeTestFile(QDir(scopePath).filePath(QStringLiteral("a.jpg")), duplicateBytes));
  QVERIFY(writeTestFile(QDir(scopePath).filePath(QStringLiteral("b.jpg")), duplicateBytes));
  const QString unvisitedPath = QDir(scopePath).filePath(QStringLiteral("unvisited.jpg"));
  QVERIFY(
    writeTestFile(unvisitedPath, QByteArrayLiteral("baseline row absent from cancelled scan")));

  const QString databasePath = QDir(directory.path()).filePath(QStringLiteral("scan.sqlite"));
  auto coordinator = std::make_shared<DbWriteCoordinator>(databasePath);
  QVERIFY2(coordinator->ready(), qPrintable(coordinator->initializationError()));

  ScanRequest request;
  request.databasePath = databasePath;
  request.scopes = {scopePath};
  request.writeCoordinator = coordinator;

  const ScanResult completedResult = ScanWorker::run(request, {}, std::make_shared<ScanControl>());
  QVERIFY2(completedResult.errorMessage.isEmpty(), qPrintable(completedResult.errorMessage));
  QVERIFY(!completedResult.cancelled);
  QCOMPARE(completedResult.processed, 3);

  const CompletedRunState completedState =
    coordinator->execute([](QSqlDatabase& database) { return readLatestCompletedRun(database); });
  QVERIFY2(completedState.errorMessage.isEmpty(), qPrintable(completedState.errorMessage));
  QVERIFY(completedState.runId > 0);
  QCOMPARE(completedState.fileRows, qint64{3});
  QVERIFY(QFile::remove(unvisitedPath));

  const auto control = std::make_shared<ScanControl>();
  auto partialCompletion = std::make_shared<std::promise<PartialScanPersistenceResult>>();
  std::future<PartialScanPersistenceResult> partialCompletionFuture =
    partialCompletion->get_future();
  request.partialPersistenceFinished =
    [partialCompletion](const PartialScanPersistenceResult& persistenceResult) {
      partialCompletion->set_value(persistenceResult);
    };
  QElapsedTimer cancellationElapsed;
  bool cancellationRequested = false;
  request.beforePublicationCommitForTesting = [control, &cancellationElapsed, &cancellationRequested]() {
    cancellationRequested = true;
    cancellationElapsed.start();
    static_cast<void>(control->requestCancellation());
  };
  const ScanResult cancelledResult = ScanWorker::run(request, {}, control);

  QVERIFY2(cancelledResult.errorMessage.isEmpty(), qPrintable(cancelledResult.errorMessage));
  QVERIFY(cancelledResult.cancelled);
  QVERIFY(cancellationRequested);
  QVERIFY(cancellationElapsed.isValid());
  QVERIFY(cancelledResult.partialPersistenceScheduled);

  const qint64 cancellationUnwindMs = cancellationElapsed.elapsed();
  QVERIFY2(
    cancellationUnwindMs < kWriteLockBudgetMs,
    qPrintable(QStringLiteral("Scan returned %1 ms after accepted cancellation.")
                 .arg(cancellationUnwindMs)));
  BeginImmediateResult lockProbe;
  if (cancellationUnwindMs < kWriteLockBudgetMs)
  {
    lockProbe = acquireBeginImmediateWithin(
      databasePath, std::chrono::milliseconds(kWriteLockBudgetMs - cancellationUnwindMs));
  }
  const qint64 acquiredAfterCancellationMs = cancellationUnwindMs + lockProbe.elapsedMs;
  const QString lockFailure =
    QStringLiteral(
      "Separate BEGIN IMMEDIATE was not acquired within 500 ms after cancellation "
      "(elapsed=%1 ms, SQLite=%2)")
      .arg(acquiredAfterCancellationMs)
      .arg(lockProbe.errorMessage);
  QVERIFY2(
    lockProbe.acquired && acquiredAfterCancellationMs <= kWriteLockBudgetMs,
    qPrintable(lockFailure));
  QVERIFY2(lockProbe.errorMessage.isEmpty(), qPrintable(lockProbe.errorMessage));

  QVERIFY2(
    partialCompletionFuture.wait_for(10s) == std::future_status::ready,
    "Partial persistence did not complete within 10 seconds");
  const PartialScanPersistenceResult persistenceResult = partialCompletionFuture.get();
  QVERIFY2(persistenceResult.errorMessage.isEmpty(), qPrintable(persistenceResult.errorMessage));
  QCOMPARE(persistenceResult.persistedRows, qint64{2});

  const PartialPublicationState partialState =
    coordinator->execute([completedRunId = completedState.runId](QSqlDatabase& database) {
      return readPartialPublicationState(database, completedRunId);
    });
  QVERIFY2(partialState.errorMessage.isEmpty(), qPrintable(partialState.errorMessage));
  QCOMPARE(partialState.originalFullRunRows, qint64{1});
  QCOMPARE(partialState.laterPartialRunRows, qint64{1});
  QCOMPARE(partialState.laterFullRunRows, qint64{0});
  QCOMPARE(partialState.laterUnfinishedRunRows, qint64{0});
  QVERIFY(partialState.partialRunId > completedState.runId);
  QCOMPARE(partialState.partialFileRows, persistenceResult.persistedRows);
  QCOMPARE(
    partialState.originalFullFileRows + partialState.partialFileRows, completedState.fileRows);
  QCOMPARE(partialState.totalFileRows, completedState.fileRows);
  QCOMPARE(partialState.distinctPathKeyRows, completedState.fileRows);
  QCOMPARE(partialState.remainingStageRows, qint64{0});

  const auto unvisitedSplit = dedup::splitCanonicalFilePath(QStringView(unvisitedPath));
  QVERIFY(unvisitedSplit.has_value());
  const qint64 preservedUnvisitedRows = coordinator->execute(
    [unvisitedSplit, completedRunId = completedState.runId](QSqlDatabase& database) {
      QString errorMessage;
      const qint64 rows = integerScalar(
        database,
        QStringLiteral(
          "SELECT COUNT(*) FROM files "
          "JOIN file_directories AS dir ON dir.dir_id = files.dir_id "
          "WHERE dir.dir_key = ? AND files.leaf_name = ? AND files.last_seen_run = ?"),
        {unvisitedSplit->dirKey, unvisitedSplit->leafName, completedRunId},
        &errorMessage);
      return errorMessage.isEmpty() ? rows : qint64{-1};
    });
  QCOMPARE(preservedUnvisitedRows, qint64{1});
  QVERIFY(
    coordinator->execute([](QSqlDatabase& database) { return writerTransactionProbe(database); }));

  QVERIFY2(coordinator->close(2s), "Database coordinator did not stop after scan cancellation");
}

void DatabaseConcurrencyTests::cancellationStopsStaleSpoolScavengeBeforeAndDuringStreaming()
{
  {
    const auto control = std::make_shared<ScanControl>();
    QVERIFY(control->requestCancellation());
    int visitedEntries = 0;
    ScanRequest request;
    request.beforeStaleSpoolScavengeEntryForTesting = [&visitedEntries]() { ++visitedEntries; };

    const ScanResult cancelled = ScanWorker::run(request, {}, control);

    QVERIFY(cancelled.cancelled);
    QVERIFY2(cancelled.errorMessage.isEmpty(), qPrintable(cancelled.errorMessage));
    QCOMPARE(visitedEntries, 0);
    QCOMPARE(control->state(), ScanControl::State::Finished);
  }

  QTemporaryFile streamedEntry(
    QDir(QDir::tempPath()).filePath(QStringLiteral("fsdc-scan-cancel-hook-XXXXXX.tmp")));
  QVERIFY2(streamedEntry.open(), qPrintable(streamedEntry.errorString()));

  const auto control = std::make_shared<ScanControl>();
  int visitedEntries = 0;
  ScanRequest request;
  request.beforeStaleSpoolScavengeEntryForTesting = [control, &visitedEntries]() {
    ++visitedEntries;
    static_cast<void>(control->requestCancellation());
  };
  QElapsedTimer elapsed;
  elapsed.start();

  const ScanResult cancelled = ScanWorker::run(request, {}, control);

  QVERIFY(cancelled.cancelled);
  QVERIFY2(cancelled.errorMessage.isEmpty(), qPrintable(cancelled.errorMessage));
  QCOMPARE(visitedEntries, 1);
  QVERIFY2(
    elapsed.elapsed() < kWriteLockBudgetMs,
    qPrintable(QStringLiteral("Stale-spool cancellation took %1 ms.").arg(elapsed.elapsed())));
  QCOMPARE(control->state(), ScanControl::State::Finished);
}

void DatabaseConcurrencyTests::
  pendingWriterCancellationReturnsWithinBudgetAndPreservesCompletedRun()
{
  QTemporaryDir directory;
  QVERIFY2(directory.isValid(), "Failed to create the temporary database directory");
  const QString scopePath = QDir(directory.path()).filePath(QStringLiteral("scope"));
  QVERIFY(QDir().mkpath(scopePath));
  const QString originalPath = QDir(scopePath).filePath(QStringLiteral("original.jpg"));
  QVERIFY(writeTestFile(originalPath, QByteArrayLiteral("published before queued writer cancel")));

  const QString databasePath = QDir(directory.path()).filePath(QStringLiteral("pending.sqlite"));
  auto coordinator = std::make_shared<DbWriteCoordinator>(databasePath);
  QVERIFY2(coordinator->ready(), qPrintable(coordinator->initializationError()));
  ScanRequest request;
  request.databasePath = databasePath;
  request.scopes = {scopePath};
  request.writeCoordinator = coordinator;
  const ScanResult baseline = ScanWorker::run(request, {}, std::make_shared<ScanControl>());
  QVERIFY2(baseline.errorMessage.isEmpty(), qPrintable(baseline.errorMessage));

  const CompletedRunState completed =
    coordinator->execute([](QSqlDatabase& database) { return readLatestCompletedRun(database); });
  QVERIFY2(completed.errorMessage.isEmpty(), qPrintable(completed.errorMessage));
  QCOMPARE(completed.fileRows, qint64{1});

  auto writerGate = std::make_shared<ProbeGate>();
  ReleaseProbeGateOnExit releaseWriterGate(writerGate);
  std::future<int> blocker = coordinator->submit([writerGate](QSqlDatabase&) {
    writerGate->enterAndWait();
    return 7;
  });
  QVERIFY2(writerGate->waitUntilEntered(2s), "Writer blocker never became active");

  const auto control = std::make_shared<ScanControl>();
  std::future<ScanResult> scan = std::async(
    std::launch::async, [request, control]() { return ScanWorker::run(request, {}, control); });
  std::this_thread::sleep_for(100ms);
  QVERIFY(scan.wait_for(0ms) != std::future_status::ready);

  QElapsedTimer elapsed;
  elapsed.start();
  QVERIFY(control->requestCancellation());
  const bool returnedWithinBudget = scan.wait_for(500ms) == std::future_status::ready;
  const qint64 cancellationMs = elapsed.elapsed();
  writerGate->release();
  const ScanResult cancelled = scan.get();
  QCOMPARE(blocker.get(), 7);
  QVERIFY2(
    returnedWithinBudget,
    qPrintable(QStringLiteral("Pending writer cancellation took %1 ms.").arg(cancellationMs)));
  QVERIFY(cancelled.cancelled);
  QVERIFY2(cancelled.errorMessage.isEmpty(), qPrintable(cancelled.errorMessage));

  const PreservedRunState preserved =
    coordinator->execute([completedRunId = completed.runId](QSqlDatabase& database) {
      return readPreservedRunState(database, completedRunId);
    });
  QVERIFY2(preserved.errorMessage.isEmpty(), qPrintable(preserved.errorMessage));
  QCOMPARE(preserved.completedRunRows, qint64{1});
  QCOMPARE(preserved.completedFileRows, qint64{1});
  QCOMPARE(preserved.laterCompletedRunRows, qint64{0});
  QVERIFY2(coordinator->close(2s), "Database coordinator did not stop after queued cancellation");
}

void DatabaseConcurrencyTests::cleanupDryRunFilesystemProbeDoesNotOwnWriteTransaction()
{
  QTemporaryDir directory;
  QVERIFY2(directory.isValid(), "Failed to create the temporary database directory");

  const QString scopePath = QDir(directory.path()).filePath(QStringLiteral("scope"));
  QVERIFY(QDir().mkpath(scopePath));
  QVERIFY(writeTestFile(
    QDir(scopePath).filePath(QStringLiteral("cached.jpg")),
    QByteArray("cache cleanup dry-run probe bytes")));

  const QString databasePath = QDir(directory.path()).filePath(QStringLiteral("cleanup.sqlite"));
  auto coordinator = std::make_shared<DbWriteCoordinator>(databasePath);
  QVERIFY2(coordinator->ready(), qPrintable(coordinator->initializationError()));

  ScanRequest request;
  request.databasePath = databasePath;
  request.scopes = {scopePath};
  request.writeCoordinator = coordinator;
  const ScanResult completedResult = ScanWorker::run(request, {}, std::make_shared<ScanControl>());
  QVERIFY2(completedResult.errorMessage.isEmpty(), qPrintable(completedResult.errorMessage));
  QVERIFY(!completedResult.cancelled);
  QCOMPARE(completedResult.processed, 1);

  const CompletedRunState completedState =
    coordinator->execute([](QSqlDatabase& database) { return readLatestCompletedRun(database); });
  QVERIFY2(completedState.errorMessage.isEmpty(), qPrintable(completedState.errorMessage));
  QCOMPARE(completedState.fileRows, qint64{1});

  auto probeGate = std::make_shared<ProbeGate>();
  ReleaseProbeGateOnExit releaseGate(probeGate);
  DatabaseManager::CacheCleanupOptions options;
  options.maxCheckedPaths = 1;
  options.maxElapsedMs = 2000;

  auto cleanupFuture = coordinator->submit([probeGate, options](QSqlDatabase& database) {
    return DatabaseManager::verifyStaleCacheRowsFromDatabase(
      database,
      nullptr,
      [probeGate](const DatabaseManager::CacheValidationRow&) {
        probeGate->enterAndWait();
        return DatabaseManager::CacheValidationObservation{
          .state = dedup::LocalFileState::MissingOrNotRegularFile};
      },
      {},
      options);
  });

  const bool enteredProbe = probeGate->waitUntilEntered(2s);
  QVERIFY2(enteredProbe, "Cleanup did not enter filesystem probing within two seconds");

  const BeginImmediateResult lockProbe =
    acquireBeginImmediateWithin(databasePath, std::chrono::milliseconds(kWriteLockBudgetMs));
  probeGate->release();

  const QString lockFailure =
    QStringLiteral(
      "Dry-run filesystem probing owned a write transaction; separate BEGIN IMMEDIATE "
      "failed within 500 ms (elapsed=%1 ms, SQLite=%2)")
      .arg(lockProbe.elapsedMs)
      .arg(lockProbe.errorMessage);
  QVERIFY2(
    lockProbe.acquired && lockProbe.elapsedMs <= kWriteLockBudgetMs, qPrintable(lockFailure));
  QVERIFY2(lockProbe.errorMessage.isEmpty(), qPrintable(lockProbe.errorMessage));
  QVERIFY2(
    cleanupFuture.wait_for(2s) == std::future_status::ready,
    "Cleanup did not finish within two seconds after releasing the filesystem probe");

  const DatabaseManager::CacheCleanupResult cleanupResult = cleanupFuture.get();
  QVERIFY2(cleanupResult.errorMessage.isEmpty(), qPrintable(cleanupResult.errorMessage));
  QVERIFY(!cleanupResult.cancelled);
  QCOMPARE(cleanupResult.checkedPaths, 1);
  QCOMPARE(cleanupResult.removedPaths, 0);
  QCOMPARE(cleanupResult.stalePathKeys.size(), 1);

  const qint64 remainingRows =
    coordinator
      ->execute([](QSqlDatabase& database) {
        QString errorMessage;
        const qint64 count =
          integerScalar(database, QStringLiteral("SELECT COUNT(*) FROM files"), {}, &errorMessage);
        return std::pair<qint64, QString>{count, errorMessage};
      })
      .first;
  QCOMPARE(remainingRows, completedState.fileRows);

  QVERIFY2(coordinator->close(2s), "Database coordinator did not stop after cleanup dry-run");
}

void DatabaseConcurrencyTests::cacheCleanupReportsAffectedGroups()
{
  QTemporaryDir directory;
  QVERIFY2(directory.isValid(), "Failed to create the temporary database directory");
  const QString scopePath = QDir(directory.path()).filePath(QStringLiteral("scope"));
  QVERIFY(QDir().mkpath(scopePath));
  const QByteArray duplicateBytes("affected-group publication bytes");
  const QString firstPath = QDir(scopePath).filePath(QStringLiteral("a.jpg"));
  const QString secondPath = QDir(scopePath).filePath(QStringLiteral("b.jpg"));
  QVERIFY(writeTestFile(firstPath, duplicateBytes));
  QVERIFY(writeTestFile(secondPath, duplicateBytes));

  const QString databasePath = QDir(directory.path()).filePath(QStringLiteral("affected.sqlite"));
  auto coordinator = std::make_shared<DbWriteCoordinator>(databasePath);
  QVERIFY2(coordinator->ready(), qPrintable(coordinator->initializationError()));
  ScanRequest request;
  request.databasePath = databasePath;
  request.scopes = {scopePath};
  request.writeCoordinator = coordinator;
  const ScanResult scan = ScanWorker::run(request, {}, std::make_shared<ScanControl>());
  QVERIFY2(scan.errorMessage.isEmpty(), qPrintable(scan.errorMessage));
  QVERIFY(!scan.cancelled);

  const auto beforeGroups = coordinator->execute([&](QSqlDatabase& database) {
    QString error;
    const auto groups = DatabaseManager::loadDuplicateGroupsFromDatabase(
      database, dedup::MediaMode::Both, {scopePath}, {}, 10, &error);
    return std::pair{groups, error};
  });
  QVERIFY2(beforeGroups.second.isEmpty(), qPrintable(beforeGroups.second));
  QCOMPARE(beforeGroups.first.size(), 1);
  const QString groupKey = beforeGroups.first.first().key;
  QVERIFY(!groupKey.isEmpty());

  const QByteArray firstPathKey =
    dedup::binaryPathKeyForDatabase(QStringView(firstPath)).value_or(QByteArray{});
  QVERIFY(!firstPathKey.isEmpty());
  DatabaseManager::CacheCleanupResult cleanup;
  cleanup.stalePathKeys = {firstPath};
  cleanup.affectedPathKeys = {firstPathKey};
  DatabaseManager::CacheCleanupResult publication;
  const auto published = coordinator->execute([&](QSqlDatabase& database) {
    QString error;
    const bool success = DatabaseManager::applyCacheValidationResultToDatabase(
      database, cleanup, &error, nullptr, &publication);
    return std::pair{success, error};
  });
  QVERIFY2(published.second.isEmpty(), qPrintable(published.second));
  QVERIFY(published.first);
  QCOMPARE(publication.affectedPathKeys, QVector<QByteArray>{firstPathKey});
  QCOMPARE(publication.affectedDuplicateGroupKeys, QStringList{groupKey});
  QCOMPARE(publication.duplicateGroupCountDelta, qint64{-1});
  QCOMPARE(publication.affectedDuplicateGroups.size(), 1);
  QCOMPARE(publication.affectedDuplicateGroups.first().occurrencesBefore, qint64{2});
  QCOMPARE(publication.affectedDuplicateGroups.first().occurrencesAfter, qint64{1});

  const auto afterGroups = coordinator->execute([&](QSqlDatabase& database) {
    QString error;
    const auto groups = DatabaseManager::loadDuplicateGroupsFromDatabase(
      database, dedup::MediaMode::Both, {scopePath}, {}, 10, &error);
    return std::pair{groups, error};
  });
  QVERIFY2(afterGroups.second.isEmpty(), qPrintable(afterGroups.second));
  QVERIFY(afterGroups.first.isEmpty());
  QVERIFY2(coordinator->close(2s), "Database coordinator did not stop after affected-group test");
}

void DatabaseConcurrencyTests::excludedScopePruningPublishesBoundedWriteSlices()
{
  QTemporaryDir directory;
  QVERIFY2(directory.isValid(), "Failed to create the temporary database directory");

  const QString scopePath = QDir(directory.path()).filePath(QStringLiteral("scope"));
  QVERIFY(QDir().mkpath(scopePath));
  constexpr int kFileCount = 600;
  for (int index = 0; index < kFileCount; ++index)
  {
    QVERIFY(writeTestFile(
      QDir(scopePath).filePath(QStringLiteral("file-%1.jpg").arg(index)),
      QByteArray(index + 1, 'x')));
  }

  const QString databasePath = QDir(directory.path()).filePath(QStringLiteral("prune.sqlite"));
  auto coordinator = std::make_shared<DbWriteCoordinator>(databasePath);
  QVERIFY2(coordinator->ready(), qPrintable(coordinator->initializationError()));

  ScanRequest request;
  request.databasePath = databasePath;
  request.scopes = {scopePath};
  request.writeCoordinator = coordinator;
  const ScanResult completedResult = ScanWorker::run(request, {}, std::make_shared<ScanControl>());
  QVERIFY2(completedResult.errorMessage.isEmpty(), qPrintable(completedResult.errorMessage));
  QCOMPARE(completedResult.processed, kFileCount);

  const auto pruneSlice = [&]() {
    return coordinator->execute([&](QSqlDatabase& database) {
      int deletedRows = 0;
      bool moreRemaining = false;
      QString errorMessage;
      const bool success = DatabaseManager::deleteFilesUnderScopesChunkFromDatabase(
        database, {scopePath}, 256, &deletedRows, &moreRemaining, &errorMessage);
      return std::tuple{success, deletedRows, moreRemaining, errorMessage};
    });
  };

  const auto first = pruneSlice();
  QVERIFY2(std::get<0>(first), qPrintable(std::get<3>(first)));
  QCOMPARE(std::get<1>(first), 256);
  QVERIFY(std::get<2>(first));

  const auto second = pruneSlice();
  QVERIFY2(std::get<0>(second), qPrintable(std::get<3>(second)));
  QCOMPARE(std::get<1>(second), 256);
  QVERIFY(std::get<2>(second));

  const auto third = pruneSlice();
  QVERIFY2(std::get<0>(third), qPrintable(std::get<3>(third)));
  QCOMPARE(std::get<1>(third), 88);
  QVERIFY(!std::get<2>(third));

  const qint64 remainingRows = coordinator->execute([](QSqlDatabase& database) {
    QString errorMessage;
    return integerScalar(database, QStringLiteral("SELECT COUNT(*) FROM files"), {}, &errorMessage);
  });
  QCOMPARE(remainingRows, qint64{0});
  QVERIFY2(coordinator->close(2s), "Database coordinator did not stop after scope pruning");
}

void DatabaseConcurrencyTests::cancellationDuringShadowPublicationPreservesLiveRows()
{
  QTemporaryDir directory;
  QVERIFY2(directory.isValid(), "Failed to create the temporary database directory");
  const QString scopePath = QDir(directory.path()).filePath(QStringLiteral("scope"));
  QVERIFY(QDir().mkpath(scopePath));
  constexpr int kFileCount = 600;
  for (int index = 0; index < kFileCount; ++index)
  {
    QVERIFY(writeTestFile(
      QDir(scopePath).filePath(QStringLiteral("file-%1.jpg").arg(index)),
      QByteArray(index + 1, 'p')));
  }
  const QString unvisitedPath =
    QDir(scopePath).filePath(QStringLiteral("unvisited-before-cancel.jpg"));
  QVERIFY(writeTestFile(
    unvisitedPath, QByteArrayLiteral("baseline row absent from partial publication")));

  const QString databasePath = QDir(directory.path()).filePath(QStringLiteral("publish.sqlite"));
  auto coordinator = std::make_shared<DbWriteCoordinator>(databasePath);
  QVERIFY2(coordinator->ready(), qPrintable(coordinator->initializationError()));
  ScanRequest request;
  request.databasePath = databasePath;
  request.scopes = {scopePath};
  request.writeCoordinator = coordinator;

  const ScanResult completed = ScanWorker::run(request, {}, std::make_shared<ScanControl>());
  QVERIFY2(completed.errorMessage.isEmpty(), qPrintable(completed.errorMessage));
  const CompletedRunState before =
    coordinator->execute([](QSqlDatabase& database) { return readLatestCompletedRun(database); });
  QVERIFY2(before.errorMessage.isEmpty(), qPrintable(before.errorMessage));
  QCOMPARE(before.fileRows, qint64{kFileCount + 1});
  QVERIFY(QFile::remove(unvisitedPath));

  const auto control = std::make_shared<ScanControl>();
  auto partialCompletion = std::make_shared<std::promise<PartialScanPersistenceResult>>();
  std::future<PartialScanPersistenceResult> partialCompletionFuture =
    partialCompletion->get_future();
  request.partialPersistenceFinished =
    [partialCompletion](const PartialScanPersistenceResult& persistenceResult) {
      partialCompletion->set_value(persistenceResult);
    };
  // Keep this as an explicit compatibility-path test. Production resumable
  // scans publish directly in committed batches and do not enter the legacy
  // shadow-table stage.
  request.beforePublicationCommitForTesting = []() {};
  QElapsedTimer cancellationElapsed;
  bool cancelledAfterPublishedBatch = false;
  const ScanResult cancelled = ScanWorker::run(
    request,
    [&](const ScanProgress& progress) {
      if (
        !cancelledAfterPublishedBatch
        && progress.stage == QStringLiteral("Publishing scan results..."))
      {
        cancelledAfterPublishedBatch = true;
        cancellationElapsed.start();
        static_cast<void>(control->requestCancellation());
      }
    },
    control);
  QVERIFY(cancelledAfterPublishedBatch);
  QVERIFY(cancelled.cancelled);
  QVERIFY2(cancelled.errorMessage.isEmpty(), qPrintable(cancelled.errorMessage));
  QVERIFY(cancelled.partialPersistenceScheduled);
  QVERIFY(cancellationElapsed.isValid());
  QVERIFY2(
    cancellationElapsed.elapsed() < kWriteLockBudgetMs,
    qPrintable(QStringLiteral("Shadow-publication cancellation returned after %1 ms.")
                 .arg(cancellationElapsed.elapsed())));

  QVERIFY2(
    partialCompletionFuture.wait_for(10s) == std::future_status::ready,
    "Shadow-publication partial persistence did not complete within 10 seconds");
  const PartialScanPersistenceResult persistenceResult = partialCompletionFuture.get();
  QVERIFY2(persistenceResult.errorMessage.isEmpty(), qPrintable(persistenceResult.errorMessage));
  QCOMPARE(persistenceResult.persistedRows, qint64{kFileCount});

  const CompletedRunState latestCommitted =
    coordinator->execute([](QSqlDatabase& database) { return readLatestCompletedRun(database); });
  QVERIFY2(
    latestCommitted.errorMessage.isEmpty(), qPrintable(latestCommitted.errorMessage));
  QVERIFY(latestCommitted.runId > before.runId);
  QCOMPARE(latestCommitted.fileRows, qint64{kFileCount});

  const PartialPublicationState partialState =
    coordinator->execute([completedRunId = before.runId](QSqlDatabase& database) {
      return readPartialPublicationState(database, completedRunId);
    });
  QVERIFY2(partialState.errorMessage.isEmpty(), qPrintable(partialState.errorMessage));
  QCOMPARE(partialState.originalFullRunRows, qint64{1});
  QCOMPARE(partialState.originalFullFileRows, qint64{1});
  QCOMPARE(partialState.laterPartialRunRows, qint64{1});
  QCOMPARE(partialState.laterFullRunRows, qint64{0});
  QCOMPARE(partialState.laterUnfinishedRunRows, qint64{0});
  QCOMPARE(partialState.partialFileRows, qint64{kFileCount});
  QCOMPARE(partialState.partialFileRows, persistenceResult.persistedRows);
  QCOMPARE(partialState.totalFileRows, qint64{kFileCount + 1});
  QCOMPARE(partialState.distinctPathKeyRows, qint64{kFileCount + 1});
  QCOMPARE(partialState.remainingStageRows, qint64{0});

  const auto unvisitedSplit = dedup::splitCanonicalFilePath(QStringView(unvisitedPath));
  QVERIFY(unvisitedSplit.has_value());
  const qint64 preservedUnvisitedRows =
    coordinator->execute([unvisitedSplit, completedRunId = before.runId](QSqlDatabase& database) {
      QString errorMessage;
      const qint64 rows = integerScalar(
        database,
        QStringLiteral(
          "SELECT COUNT(*) FROM files "
          "JOIN file_directories AS dir ON dir.dir_id = files.dir_id "
          "WHERE dir.dir_key = ? AND files.leaf_name = ? AND files.last_seen_run = ?"),
        {unvisitedSplit->dirKey, unvisitedSplit->leafName, completedRunId},
        &errorMessage);
      return errorMessage.isEmpty() ? rows : qint64{-1};
    });
  QCOMPARE(preservedUnvisitedRows, qint64{1});
  QVERIFY(
    coordinator->execute([](QSqlDatabase& database) { return writerTransactionProbe(database); }));
  QVERIFY2(coordinator->close(2s), "Database coordinator did not stop after publication cancel");
}

void DatabaseConcurrencyTests::mediaSpecificShadowPublicationPreservesUnaffectedRows()
{
  QTemporaryDir directory;
  QVERIFY2(directory.isValid(), "Failed to create the temporary database directory");
  const QString scopePath = QDir(directory.path()).filePath(QStringLiteral("scope"));
  QVERIFY(QDir().mkpath(scopePath));
  QVERIFY(writeTestFile(
    QDir(scopePath).filePath(QStringLiteral("photo.jpg")), QByteArray("photo bytes")));
  QVERIFY(writeTestFile(
    QDir(scopePath).filePath(QStringLiteral("video.mp4")), QByteArray("video bytes")));

  const QString databasePath = QDir(directory.path()).filePath(QStringLiteral("media.sqlite"));
  auto coordinator = std::make_shared<DbWriteCoordinator>(databasePath);
  QVERIFY2(coordinator->ready(), qPrintable(coordinator->initializationError()));
  ScanRequest request;
  request.databasePath = databasePath;
  request.scopes = {scopePath};
  request.writeCoordinator = coordinator;

  request.mediaMode = dedup::MediaMode::Photos;
  ScanResult scan = ScanWorker::run(request, {}, std::make_shared<ScanControl>());
  QVERIFY2(scan.errorMessage.isEmpty(), qPrintable(scan.errorMessage));
  request.mediaMode = dedup::MediaMode::Videos;
  scan = ScanWorker::run(request, {}, std::make_shared<ScanControl>());
  QVERIFY2(scan.errorMessage.isEmpty(), qPrintable(scan.errorMessage));
  request.mediaMode = dedup::MediaMode::Photos;
  scan = ScanWorker::run(request, {}, std::make_shared<ScanControl>());
  QVERIFY2(scan.errorMessage.isEmpty(), qPrintable(scan.errorMessage));

  const auto counts = coordinator->execute([](QSqlDatabase& database) {
    QString error;
    const qint64 photos = integerScalar(
      database, QStringLiteral("SELECT COUNT(*) FROM files WHERE media_type = 1"), {}, &error);
    const qint64 videos =
      error.isEmpty()
        ? integerScalar(
            database, QStringLiteral("SELECT COUNT(*) FROM files WHERE media_type = 2"), {}, &error)
        : -1;
    return std::tuple{photos, videos, error};
  });
  QVERIFY2(std::get<2>(counts).isEmpty(), qPrintable(std::get<2>(counts)));
  QCOMPARE(std::get<0>(counts), qint64{1});
  QCOMPARE(std::get<1>(counts), qint64{1});
  QVERIFY2(coordinator->close(2s), "Database coordinator did not stop after media swaps");
}

void DatabaseConcurrencyTests::walCheckpointEscalatesOnlyWithoutPinnedReader()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString databasePath = QDir(directory.path()).filePath(QStringLiteral("wal.sqlite"));
  const QString writerName = QStringLiteral("wal_writer_%1").arg(QUuid::createUuid().toString());
  QSqlDatabase writer = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), writerName);
  writer.setDatabaseName(databasePath);
  QVERIFY(writer.open());
  QSqlQuery setup(writer);
  QVERIFY(setup.exec(QStringLiteral("PRAGMA journal_mode=WAL")));
  QVERIFY(setup.next());
  setup.finish();
  QVERIFY(setup.exec(QStringLiteral("PRAGMA wal_autocheckpoint=0")));
  QVERIFY(setup.exec(QStringLiteral("CREATE TABLE payload(value BLOB)")));
  QVERIFY(writer.transaction());
  QSqlQuery insert(writer);
  QVERIFY(insert.prepare(QStringLiteral("INSERT INTO payload(value) VALUES(?)")));
  for (int index = 0; index < 64; ++index)
  {
    insert.bindValue(0, QByteArray(64 * 1024, static_cast<char>('a' + index % 20)));
    QVERIFY(insert.exec());
  }
  QVERIFY(writer.commit());

  const QString readerName = QStringLiteral("wal_reader_%1").arg(QUuid::createUuid().toString());
  QSqlDatabase reader = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), readerName);
  reader.setDatabaseName(databasePath);
  reader.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
  QVERIFY(reader.open());
  QSqlQuery pinned(reader);
  QVERIFY(pinned.exec(QStringLiteral("SELECT value FROM payload ORDER BY rowid")));
  QVERIFY(pinned.next());

  QVERIFY(writer.transaction());
  for (int index = 0; index < 16; ++index)
  {
    insert.bindValue(0, QByteArray(64 * 1024, static_cast<char>('z' - index % 20)));
    QVERIFY(insert.exec());
  }
  QVERIFY(writer.commit());

  const auto blocked = DatabaseManager::checkpointWalAtSafeBoundary(writer, 1);
  QVERIFY(blocked.attempted);
  QVERIFY(!blocked.escalatedToTruncate);
  QVERIFY(blocked.busy || blocked.checkpointedFrames < blocked.logFrames);
  QVERIFY(!blocked.blocker.isEmpty());

  pinned.finish();
  reader.close();
  reader = QSqlDatabase();
  QSqlDatabase::removeDatabase(readerName);

  const auto completed = DatabaseManager::checkpointWalAtSafeBoundary(writer, 1);
  QVERIFY(completed.attempted);
  QVERIFY2(completed.errorMessage.isEmpty(), qPrintable(completed.errorMessage));
  QVERIFY(completed.escalatedToTruncate);
  QVERIFY(!completed.busy);
  QCOMPARE(completed.walBytesAfter, qint64{0});

  writer.close();
  writer = QSqlDatabase();
  QSqlDatabase::removeDatabase(writerName);
}

void DatabaseConcurrencyTests::walCheckpointFailsClosedForNonRegularSidecar()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString databasePath = QDir(directory.path()).filePath(QStringLiteral("invalid-wal.sqlite"));
  const QString connectionName =
    QStringLiteral("invalid_wal_checkpoint_%1").arg(QUuid::createUuid().toString());

  QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
  database.setDatabaseName(databasePath);
  QVERIFY2(database.open(), qPrintable(database.lastError().text()));
  QSqlQuery journal(database);
  QVERIFY(journal.exec(QStringLiteral("PRAGMA journal_mode=DELETE")));
  QVERIFY(journal.next());
  QVERIFY(QDir().mkpath(databasePath + QStringLiteral("-wal")));

  const auto result = DatabaseManager::checkpointWalAtSafeBoundary(database, 0);
  QVERIFY(!result.errorMessage.isEmpty());
  QCOMPARE(result.walBytesBefore, qint64{-1});
  QCOMPARE(result.walBytesAfter, qint64{-1});
  QVERIFY(!result.attempted);

  database.close();
  database = QSqlDatabase();
  QSqlDatabase::removeDatabase(connectionName);
  QVERIFY(QDir().rmdir(databasePath + QStringLiteral("-wal")));
}

QTEST_GUILESS_MAIN(DatabaseConcurrencyTests)

#include "DatabaseConcurrencyTests.moc"
