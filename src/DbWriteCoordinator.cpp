#include "DbWriteCoordinator.h"

#include "DatabaseSchema.h"
#include "Diagnostics.h"

#include <QtCore/QElapsedTimer>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QUuid>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <array>
#include <utility>

namespace {

bool configureWriterPragmas(QSqlDatabase& database, QString* errorMessage)
{
  const auto fail = [&](const QString& context, const QSqlError& error = {}) {
    if (errorMessage == nullptr) return false;
    const QString detail = error.text().trimmed();
    *errorMessage = detail.isEmpty() ? context : QStringLiteral("%1: %2").arg(context, detail);
    return false;
  };

  QSqlQuery pragma(database);
  if (!pragma.exec(QStringLiteral("PRAGMA journal_mode = WAL")) || !pragma.next())
  {
    return fail(QStringLiteral("Failed to negotiate SQLite WAL mode"), pragma.lastError());
  }
  const QString journalMode = pragma.value(0).toString().trimmed().toLower();
  if (journalMode != QStringLiteral("wal"))
  {
    return fail(QStringLiteral("SQLite refused WAL mode for the database writer (returned '%1')")
                  .arg(journalMode));
  }
  pragma.finish();

  if (!pragma.exec(QStringLiteral("PRAGMA page_size")) || !pragma.next())
  {
    return fail(QStringLiteral("Failed to query SQLite page size"), pragma.lastError());
  }
  const qint64 pageSize = pragma.value(0).toLongLong();
  pragma.finish();
  if (pageSize <= 0)
  {
    return fail(QStringLiteral("SQLite reported an invalid page size (%1)").arg(pageSize));
  }
  constexpr qint64 kWriterWalAutocheckpointBytes = 64LL * 1024LL * 1024LL;
  const int walAutocheckpointPages = static_cast<int>(
    qBound<qint64>(qint64{1000}, kWriterWalAutocheckpointBytes / pageSize, qint64{65536}));

  struct PragmaSetting final
  {
    QString assignment;
    QString verification;
    int expectedValue = 0;
    QString description;
  };
  const std::array settings{
    PragmaSetting{
      QStringLiteral("PRAGMA synchronous = NORMAL"),
      QStringLiteral("PRAGMA synchronous"),
      1,
      QStringLiteral("SQLite NORMAL synchronous mode")},
    PragmaSetting{
      QStringLiteral("PRAGMA foreign_keys = ON"),
      QStringLiteral("PRAGMA foreign_keys"),
      1,
      QStringLiteral("SQLite foreign-key enforcement")},
    PragmaSetting{
      QStringLiteral("PRAGMA busy_timeout = 100"),
      QStringLiteral("PRAGMA busy_timeout"),
      100,
      QStringLiteral("SQLite busy timeout")},
    // The single writer repeatedly touches discovery/spool index pages on a
    // multi-GB database.  SQLite's ~2 MB default evicts those hot interior
    // pages between transactions; a bounded 64 MiB cache keeps them resident
    // without changing WAL durability or synchronous semantics.
    PragmaSetting{
      QStringLiteral("PRAGMA cache_size = -65536"),
      QStringLiteral("PRAGMA cache_size"),
      -65536,
      QStringLiteral("SQLite writer page cache")},
    // Match the 64 MiB writer cache (far below kWalCheckpointWarningBytes = 448 MiB)
    // so 8-24 MiB progressive scan commits coalesce instead of forcing a PASSIVE
    // checkpoint and random main-DB flushes inside every single COMMIT.
    PragmaSetting{
      QStringLiteral("PRAGMA wal_autocheckpoint = %1").arg(walAutocheckpointPages),
      QStringLiteral("PRAGMA wal_autocheckpoint"),
      walAutocheckpointPages,
      QStringLiteral("SQLite writer WAL autocheckpoint threshold")},
  };
  for (const PragmaSetting& setting : settings)
  {
    if (!pragma.exec(setting.assignment))
    {
      return fail(
        QStringLiteral("Failed to configure %1").arg(setting.description), pragma.lastError());
    }
    pragma.finish();
    if (!pragma.exec(setting.verification) || !pragma.next())
    {
      return fail(
        QStringLiteral("Failed to verify %1").arg(setting.description), pragma.lastError());
    }
    if (pragma.value(0).toInt() != setting.expectedValue)
    {
      return fail(QStringLiteral("SQLite refused %1").arg(setting.description));
    }
    pragma.finish();
  }
  return true;
}

bool configureNewDatabaseAutoVacuum(QSqlDatabase& database, QString* errorMessage)
{
  QSqlQuery schemaVersion(database);
  if (!schemaVersion.exec(QStringLiteral("PRAGMA user_version")) || !schemaVersion.next())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = schemaVersion.lastError().isValid()
                        ? schemaVersion.lastError().text()
                        : QStringLiteral("Failed to read SQLite user_version.");
    }
    return false;
  }

  // SQLite requires auto_vacuum to be selected before the first table is
  // created.  More importantly, switching to WAL first makes this assignment
  // a no-op on a fresh file.  user_version zero means an empty or
  // uninitialized database; every initialized cache carries a non-zero
  // version and keeps its established mode.
  if (schemaVersion.value(0).toInt() != 0)
  {
    return true;
  }
  schemaVersion.finish();

  // A version-zero file that already has tables (an interrupted baseline
  // initialization or a foreign file) keeps its mode; the schema layout gate
  // decides whether it is completed or routed to the confirmed reset.
  QSqlQuery userTables(database);
  if (!userTables.exec(QStringLiteral(
        "SELECT EXISTS(SELECT 1 FROM sqlite_schema "
        "WHERE type='table' AND name NOT LIKE 'sqlite_%')"))
      || !userTables.next())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = userTables.lastError().isValid()
                        ? userTables.lastError().text()
                        : QStringLiteral("Failed to inspect the uninitialized SQLite schema.");
    }
    return false;
  }
  if (userTables.value(0).toBool())
  {
    return true;
  }
  userTables.finish();

  QSqlQuery autoVacuum(database);
  if (!autoVacuum.exec(QStringLiteral("PRAGMA auto_vacuum = INCREMENTAL")))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = autoVacuum.lastError().isValid()
                        ? autoVacuum.lastError().text()
                        : QStringLiteral("Failed to enable incremental SQLite auto-vacuum.");
    }
    return false;
  }
  autoVacuum.finish();
  if (!autoVacuum.exec(QStringLiteral("PRAGMA auto_vacuum")) || !autoVacuum.next()
      || autoVacuum.value(0).toInt() != 2)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = autoVacuum.lastError().isValid()
                        ? autoVacuum.lastError().text()
                        : QStringLiteral("SQLite refused incremental auto-vacuum mode.");
    }
    return false;
  }
  return true;
}

void logDatabaseWriterInitializationTiming(
  const QString& operationId,
  const QString& stage,
  const QString& state,
  const qint64 elapsedMs,
  const bool cancellationRequested,
  const QString& detail = {}) noexcept
{
  try
  {
    QJsonObject fields;
    fields.insert(QStringLiteral("event"), QStringLiteral("database_initialization_stage"));
    fields.insert(QStringLiteral("stage"), stage);
    fields.insert(QStringLiteral("state"), state);
    fields.insert(QStringLiteral("elapsed_ms"), qMax<qint64>(0, elapsedMs));
    fields.insert(QStringLiteral("cancel_requested"), cancellationRequested);
    if (!detail.trimmed().isEmpty())
    {
      fields.insert(
        QStringLiteral("detail"), dedup::diagnostics::sanitizeMessage(detail).left(512));
    }
    const dedup::diagnostics::OperationScope operation(operationId);
    qCInfo(dedup::diagnostics::startup).noquote()
      << QString::fromUtf8(QJsonDocument(fields).toJson(QJsonDocument::Compact));
  }
  catch (...)
  {
    // Startup timing is advisory and must never affect writer initialization.
  }
}

}  // namespace

void DbWriteCoordinator::markStopped(const std::shared_ptr<State>& state)
{
  {
    std::lock_guard lock(state->mutex);
    state->ready = false;
    state->accepting = false;
    state->activeTask.reset();
    state->activeTaskIsTerminal = false;
    state->writerThreadId = {};
    state->stopped = true;
  }
  state->readyCondition.notify_all();
  state->stoppedCondition.notify_all();
}

DbWriteCoordinator::DbWriteCoordinator(QString databasePath, const std::stop_token startupStopToken)
  : DbWriteCoordinator(std::move(databasePath), startupStopToken, {}, {})
{}

DbWriteCoordinator::DbWriteCoordinator(
  QString databasePath,
  const std::stop_token startupStopToken,
  std::function<void()> initializationHook)
  : DbWriteCoordinator(
      std::move(databasePath), startupStopToken, std::move(initializationHook), {})
{}

DbWriteCoordinator::DbWriteCoordinator(
  QString databasePath,
  const std::stop_token startupStopToken,
  std::function<void()> initializationHook,
  std::function<void(QSqlDatabase&)> postForeignKeyHook)
  : m_state(
      std::make_shared<State>(
        std::move(databasePath),
        std::move(initializationHook),
        std::move(postForeignKeyHook)))
  , m_thread([state = m_state]() { run(state); })
{
  std::stop_callback startupStopCallback(
    startupStopToken, [state = m_state]() { state->readyCondition.notify_all(); });
  std::unique_lock lock(m_state->mutex);
  m_state->readyCondition.wait(lock, [this, startupStopToken]() {
    return startupStopToken.stop_requested() || m_state->ready
           || !m_state->initializationError.isEmpty() || m_state->stopped;
  });
  if (startupStopToken.stop_requested())
  {
    m_state->accepting = false;
    m_state->stopRequested = true;
    static_cast<void>(m_state->stopSource.request_stop());
    lock.unlock();
    m_state->condition.notify_all();
  }
}

DbWriteCoordinator::~DbWriteCoordinator()
{
  static_cast<void>(stopAndJoin());
}

bool DbWriteCoordinator::ready() const
{
  std::lock_guard lock(m_state->mutex);
  return m_state->ready && m_state->accepting;
}

QString DbWriteCoordinator::initializationError() const
{
  std::lock_guard lock(m_state->mutex);
  return m_state->initializationError;
}

QString DbWriteCoordinator::databasePath() const
{
  return m_state->databasePath;
}

std::stop_token DbWriteCoordinator::stopToken() const noexcept
{
  return m_state->stopSource.get_token();
}

DbWriteCoordinator::ContinuationPort DbWriteCoordinator::continuationPort() const noexcept
{
  return ContinuationPort(m_state);
}

bool DbWriteCoordinator::ContinuationPort::submit(std::function<void(QSqlDatabase&)> function) const
{
  const std::shared_ptr<State> state = m_state.lock();
  if (!state || !function)
  {
    return false;
  }

  using Callable = std::function<void(QSqlDatabase&)>;
  auto task = std::make_shared<Task<Callable, void>>(
    std::move(function), nullptr, std::stop_token{}, RunningCancellationPolicy::WaitForCompletion);
  std::deque<std::shared_ptr<TaskBase>> retired;
  {
    std::lock_guard lock(state->mutex);
    retired = DbWriteCoordinator::takeCancelledQueuedTasksLocked(*state);
    if (!state->accepting || !state->ready || state->tasks.size() >= kMaximumQueuedTasks)
    {
      return false;
    }
    state->tasks.push_back(std::move(task));
  }
  state->condition.notify_one();
  return true;
}

bool DbWriteCoordinator::ContinuationPort::submitTerminal(
  std::function<void(QSqlDatabase&)> function) const
{
  const std::shared_ptr<State> state = m_state.lock();
  if (!state || !function)
  {
    return false;
  }

  using Callable = std::function<void(QSqlDatabase&)>;
  auto task = std::make_shared<Task<Callable, void>>(
    std::move(function), nullptr, std::stop_token{}, RunningCancellationPolicy::WaitForCompletion);
  {
    std::lock_guard lock(state->mutex);
    if (
      !state->accepting || !state->ready
      || state->terminalTasks.size() >= kMaximumQueuedTerminalTasks)
    {
      return false;
    }
    state->terminalTasks.push_back(std::move(task));
  }
  state->condition.notify_one();
  return true;
}

void DbWriteCoordinator::enqueue(std::shared_ptr<TaskBase> task)
{
  if (!task->pending())
  {
    return;
  }

  const std::shared_ptr<State> state = m_state;
  std::deque<std::shared_ptr<TaskBase>> retired;
  {
    std::lock_guard lock(state->mutex);
    retired = takeCancelledQueuedTasksLocked(*state);
    if (!task->pending())
    {
      return;
    }
    if (!state->accepting || !state->ready || state->tasks.size() >= kMaximumQueuedTasks)
    {
      task->cancel(
        std::make_exception_ptr(
          std::runtime_error("Database write coordinator is unavailable or saturated")));
      return;
    }
    state->tasks.push_back(std::move(task));
  }
  state->condition.notify_one();
}

std::deque<std::shared_ptr<DbWriteCoordinator::TaskBase>>
  DbWriteCoordinator::takeCancelledQueuedTasksLocked(State& state)
{
  std::deque<std::shared_ptr<TaskBase>> retired;
  for (auto queued = state.tasks.begin(); queued != state.tasks.end();)
  {
    if (!(*queued)->pending())
    {
      retired.push_back(std::move(*queued));
      queued = state.tasks.erase(queued);
    }
    else
    {
      ++queued;
    }
  }
  return retired;
}

void DbWriteCoordinator::requestStop()
{
  static_cast<void>(m_state->stopSource.request_stop());
  std::deque<std::shared_ptr<TaskBase>> pending;
  std::shared_ptr<TaskBase> active;
  bool activeIsTerminal = false;
  {
    std::lock_guard lock(m_state->mutex);
    m_state->accepting = false;
    m_state->stopRequested = true;
    pending.swap(m_state->tasks);
    active = m_state->activeTask;
    activeIsTerminal = m_state->activeTaskIsTerminal;
  }
  const std::exception_ptr cancelled = std::make_exception_ptr(Cancelled());
  for (auto& task : pending)
  {
    task->cancel(cancelled);
  }
  if (active && !activeIsTerminal)
  {
    active->cancel(cancelled);
  }
  m_state->condition.notify_all();
}

bool DbWriteCoordinator::close(const std::chrono::milliseconds waitBudget)
{
  const auto deadline =
    std::chrono::steady_clock::now()
    + (waitBudget > std::chrono::milliseconds::zero() ? waitBudget : std::chrono::milliseconds::zero());
  requestStop();
  {
    std::lock_guard lock(m_state->mutex);
    if (m_state->writerThreadId == std::this_thread::get_id())
    {
      return false;
    }
  }
  std::unique_lock joinLock(m_joinMutex, std::defer_lock);
  if (
    waitBudget <= std::chrono::milliseconds::zero() ? !joinLock.try_lock()
                                                    : !joinLock.try_lock_until(deadline))
  {
    return false;
  }
  if (!m_thread.joinable())
  {
    std::lock_guard lock(m_state->mutex);
    return m_state->stopped;
  }
  if (m_thread.get_id() == std::this_thread::get_id())
  {
    return false;
  }

  bool stopped = false;
  {
    std::unique_lock lock(m_state->mutex);
    stopped = m_state->stoppedCondition.wait_until(
      lock, deadline, [state = m_state]() { return state->stopped; });
  }
  if (!stopped)
  {
    // Keep ownership of the still-joinable worker.  A later close()/stopAndJoin() or the destructor
    // must join it; detaching would allow a callback and SQLite connection to outlive this owner.
    return false;
  }
  m_thread.join();
  return true;
}

bool DbWriteCoordinator::stopAndJoin()
{
  requestStop();
  {
    std::lock_guard lock(m_state->mutex);
    if (m_state->writerThreadId == std::this_thread::get_id())
    {
      return false;
    }
  }
  std::lock_guard joinLock(m_joinMutex);
  if (!m_thread.joinable())
  {
    std::lock_guard lock(m_state->mutex);
    return m_state->stopped;
  }
  if (m_thread.get_id() == std::this_thread::get_id())
  {
    return false;
  }
  m_thread.join();
  std::lock_guard lock(m_state->mutex);
  return m_state->stopped;
}

void DbWriteCoordinator::cancelPending(
  const std::shared_ptr<State>& state, const std::exception_ptr& error)
{
  std::deque<std::shared_ptr<TaskBase>> pending;
  std::deque<std::shared_ptr<TaskBase>> terminalPending;
  {
    std::lock_guard lock(state->mutex);
    pending.swap(state->tasks);
    terminalPending.swap(state->terminalTasks);
  }
  for (auto& task : pending)
  {
    task->cancel(error);
  }
  for (auto& task : terminalPending)
  {
    task->cancel(error);
  }
}

void DbWriteCoordinator::run(const std::shared_ptr<State>& state)
{
  // Initialization timing is advisory.  Operation-id generation allocates a UUID and must not be
  // allowed to turn an otherwise usable writer startup into an uncaught worker-thread exception.
  QString initializationOperationId;
  try
  {
    initializationOperationId =
      dedup::diagnostics::createOperationId(QStringLiteral("db-writer-init"));
  }
  catch (...)
  {
    // Keep the empty id; the timing logger is best effort and swallows the corresponding record.
  }
  {
    std::lock_guard lock(state->mutex);
    state->writerThreadId = std::this_thread::get_id();
  }
  if (state->initializationHook)
  {
    try
    {
      state->initializationHook();
    }
    catch (const std::exception& error)
    {
      {
        std::lock_guard lock(state->mutex);
        state->initializationError =
          QStringLiteral("Database writer initialization hook failed: %1")
            .arg(QString::fromUtf8(error.what()));
        state->accepting = false;
      }
      markStopped(state);
      return;
    }
    catch (...)
    {
      {
        std::lock_guard lock(state->mutex);
        state->initializationError =
          QStringLiteral("Database writer initialization hook failed.");
        state->accepting = false;
      }
      markStopped(state);
      return;
    }
  }
  const QString connectionName =
    QStringLiteral("db_writer_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
  database.setDatabaseName(state->databasePath);
  if (!database.open())
  {
    {
      std::lock_guard lock(state->mutex);
      state->initializationError = database.lastError().text();
      state->accepting = false;
    }
    database = QSqlDatabase();
    QSqlDatabase::removeDatabase(connectionName);
    cancelPending(
      state, std::make_exception_ptr(std::runtime_error("Database writer failed to open")));
    markStopped(state);
    return;
  }

  // Foreign-key enforcement is connection-local.  Set and verify it before
  // reading the schema, including the startup-stop path where the regular
  // writer pragma block below is intentionally skipped.
  QString foreignKeyError;
  if (!dedup::enableAndVerifyForeignKeys(database, &foreignKeyError))
  {
    {
      std::lock_guard lock(state->mutex);
      state->initializationError = foreignKeyError;
      state->accepting = false;
    }
    state->readyCondition.notify_all();
    database.close();
    database = QSqlDatabase();
    QSqlDatabase::removeDatabase(connectionName);
    cancelPending(
      state,
      std::make_exception_ptr(std::runtime_error("Database writer foreign-key setup failed")));
    markStopped(state);
    return;
  }

  if (state->postForeignKeyHook)
  {
    state->postForeignKeyHook(database);
  }

  QString schemaVersionError;
  if (!dedup::validateDatabaseSchemaVersion(database, &schemaVersionError))
  {
    {
      std::lock_guard lock(state->mutex);
      state->initializationError = schemaVersionError;
      state->accepting = false;
    }
    state->readyCondition.notify_all();
    database.close();
    database = QSqlDatabase();
    QSqlDatabase::removeDatabase(connectionName);
    cancelPending(
      state,
      std::make_exception_ptr(
        std::runtime_error("Database writer rejected an unsupported schema version")));
    markStopped(state);
    return;
  }

  bool stopRequested = false;
  {
    std::lock_guard lock(state->mutex);
    stopRequested = state->stopRequested;
  }
  if (!stopRequested)
  {
    QString autoVacuumError;
    if (!configureNewDatabaseAutoVacuum(database, &autoVacuumError))
    {
      {
        std::lock_guard lock(state->mutex);
        state->initializationError = autoVacuumError;
        state->accepting = false;
      }
      state->readyCondition.notify_all();
      database.close();
      database = QSqlDatabase();
      QSqlDatabase::removeDatabase(connectionName);
      cancelPending(
        state,
        std::make_exception_ptr(
          std::runtime_error("Database writer auto-vacuum setup failed")));
      markStopped(state);
      return;
    }

    QString pragmaError;
    if (!configureWriterPragmas(database, &pragmaError))
    {
      {
        std::lock_guard lock(state->mutex);
        state->initializationError = pragmaError;
        state->accepting = false;
      }
      state->readyCondition.notify_all();
      database.close();
      database = QSqlDatabase();
      QSqlDatabase::removeDatabase(connectionName);
      cancelPending(
        state, std::make_exception_ptr(std::runtime_error("Database writer pragma setup failed")));
      markStopped(state);
      return;
    }
  }

  QElapsedTimer schemaTimer;
  schemaTimer.start();
  logDatabaseWriterInitializationTiming(
    initializationOperationId,
    QStringLiteral("writer_schema"),
    QStringLiteral("started"),
    0,
    stopRequested);
  QString schemaError;
  if (stopRequested)
  {
    logDatabaseWriterInitializationTiming(
      initializationOperationId,
      QStringLiteral("writer_schema"),
      QStringLiteral("cancelled"),
      schemaTimer.elapsed(),
      true);
  }
  else if (!dedup::ensureDatabaseSchema(database, &schemaError))
  {
    bool stopRequestedAtSchemaFailure = false;
    {
      std::lock_guard lock(state->mutex);
      stopRequestedAtSchemaFailure = state->stopRequested;
    }
    logDatabaseWriterInitializationTiming(
      initializationOperationId,
      QStringLiteral("writer_schema"),
      QStringLiteral("failed"),
      schemaTimer.elapsed(),
      stopRequestedAtSchemaFailure,
      schemaError);
    {
      std::lock_guard lock(state->mutex);
      state->initializationError = schemaError;
      state->accepting = false;
    }
    state->readyCondition.notify_all();
    database.close();
    database = QSqlDatabase();
    QSqlDatabase::removeDatabase(connectionName);
    cancelPending(
      state, std::make_exception_ptr(std::runtime_error("Database schema initialization failed")));
    markStopped(state);
    return;
  }
  else
  {
    bool stopRequestedAfterSchema = false;
    {
      std::lock_guard lock(state->mutex);
      stopRequestedAfterSchema = state->stopRequested;
    }
    logDatabaseWriterInitializationTiming(
      initializationOperationId,
      QStringLiteral("writer_schema"),
      QStringLiteral("completed"),
      schemaTimer.elapsed(),
      stopRequestedAfterSchema);
  }

  {
    std::lock_guard lock(state->mutex);
    if (!state->stopRequested)
    {
      state->ready = true;
    }
  }
  state->readyCondition.notify_all();

  while (true)
  {
    std::shared_ptr<TaskBase> task;
    {
      std::unique_lock lock(state->mutex);
      state->condition.wait(lock, [state]() {
        return state->stopRequested || !state->terminalTasks.empty() || !state->tasks.empty();
      });
      if (!state->terminalTasks.empty())
      {
        task = std::move(state->terminalTasks.front());
        state->terminalTasks.pop_front();
        state->activeTaskIsTerminal = true;
      }
      else if (state->stopRequested)
      {
        break;
      }
      else
      {
        task = std::move(state->tasks.front());
        state->tasks.pop_front();
        state->activeTaskIsTerminal = false;
      }
      state->activeTask = task;
    }
    task->execute(database);
    {
      std::lock_guard lock(state->mutex);
      if (state->activeTask == task)
      {
        state->activeTask.reset();
        state->activeTaskIsTerminal = false;
      }
    }
  }

  cancelPending(state, std::make_exception_ptr(Cancelled()));
  database.close();
  database = QSqlDatabase();
  QSqlDatabase::removeDatabase(connectionName);
  markStopped(state);
}
