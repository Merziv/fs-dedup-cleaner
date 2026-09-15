#pragma once

#include <QtCore/QString>
#include <QtSql/QSqlDatabase>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <stop_token>
#include <thread>
#include <type_traits>
#include <utility>

class DbWriteCoordinator final
{
private:
  struct State;

public:
  enum class RunningCancellationPolicy : std::uint8_t
  {
    // Cancellation requested after the writer starts the callable is observed
    // by the callable itself; its future is not released until it returns.
    WaitForCompletion,
    // Audited value-owned callables may release their waiting caller while the
    // single joinable writer retains and finishes the callable.
    ReleaseCallerWhenRunning,
  };

  class Cancelled final : public std::runtime_error
  {
  public:
    Cancelled() : std::runtime_error("Database write was cancelled")
    {}
  };

  // A lifetime-independent, non-owning submission endpoint for bounded
  // continuations that are already running on the writer. It can requeue work
  // fairly without retaining or calling the DbWriteCoordinator object.
  class ContinuationPort final
  {
  public:
    ContinuationPort() = default;
    [[nodiscard]] bool submit(std::function<void(QSqlDatabase&)> function) const;
    // A separately bounded lane for a terminal continuation whose durable
    // outcome must be resolved after acceptance, even if orderly coordinator
    // shutdown begins before the writer can run it. Terminal continuations are
    // prioritized over ordinary queued writes and are drained before SQLite
    // closes. Submission is still rejected once shutdown has linearized.
    [[nodiscard]] bool submitTerminal(std::function<void(QSqlDatabase&)> function) const;

  private:
    friend class DbWriteCoordinator;
    explicit ContinuationPort(std::weak_ptr<State> state) : m_state(std::move(state))
    {}

    std::weak_ptr<State> m_state;
  };

  explicit DbWriteCoordinator(
    QString databasePath, std::stop_token startupStopToken = std::stop_token{});
  ~DbWriteCoordinator();

  DbWriteCoordinator(const DbWriteCoordinator&) = delete;
  DbWriteCoordinator& operator=(const DbWriteCoordinator&) = delete;
  DbWriteCoordinator(DbWriteCoordinator&&) = delete;
  DbWriteCoordinator& operator=(DbWriteCoordinator&&) = delete;

  [[nodiscard]] bool ready() const;
  [[nodiscard]] QString initializationError() const;
  [[nodiscard]] QString databasePath() const;
  // Independent lifetime-safe shutdown observation for work already executing
  // on the writer. The token does not retain the coordinator object.
  [[nodiscard]] std::stop_token stopToken() const noexcept;
  [[nodiscard]] ContinuationPort continuationPort() const noexcept;

  template<typename Function>
  [[nodiscard]] auto
    submit(Function&& function, std::shared_ptr<std::atomic_bool> cancellationToken = {})
      -> std::future<std::invoke_result_t<std::decay_t<Function>, QSqlDatabase&>>
  {
    using Callable = std::decay_t<Function>;
    using Result = std::invoke_result_t<Callable, QSqlDatabase&>;
    auto task = std::make_shared<Task<Callable, Result>>(
      std::forward<Function>(function),
      std::move(cancellationToken),
      std::stop_token{},
      RunningCancellationPolicy::WaitForCompletion);
    std::future<Result> future = task->future();
    enqueue(task);
    return future;
  }

  template<typename Function>
  [[nodiscard]] auto submitCancellable(
    Function&& function,
    std::stop_token cancellationToken,
    const RunningCancellationPolicy runningPolicy = RunningCancellationPolicy::WaitForCompletion)
    -> std::future<std::invoke_result_t<std::decay_t<Function>, QSqlDatabase&>>
  {
    using Callable = std::decay_t<Function>;
    using Result = std::invoke_result_t<Callable, QSqlDatabase&>;
    auto task = std::make_shared<Task<Callable, Result>>(
      std::forward<Function>(function), nullptr, std::move(cancellationToken), runningPolicy);
    std::future<Result> future = task->future();
    enqueue(task);
    return future;
  }

  template<typename Function>
  [[nodiscard]] auto
    execute(Function&& function, std::shared_ptr<std::atomic_bool> cancellationToken = {})
      -> std::invoke_result_t<std::decay_t<Function>, QSqlDatabase&>
  {
    return submit(std::forward<Function>(function), std::move(cancellationToken)).get();
  }

  void requestStop();
  // Returns whether shutdown met the budget. On timeout the coordinator retains its joinable
  // worker; a later close(), stopAndJoin(), or destruction performs the join. It never detaches.
  [[nodiscard]] bool close(std::chrono::milliseconds waitBudget = std::chrono::milliseconds(500));
  // For services that create and exclusively own a coordinator. Requests
  // stop and joins without detaching, so no worker or SQLite handle can
  // outlive the owning operation.
  [[nodiscard]] bool stopAndJoin();

private:
  friend class DbWriteCoordinatorTests;

  class TaskBase
  {
  public:
    virtual ~TaskBase() = default;
    virtual void execute(QSqlDatabase& database) noexcept = 0;
    virtual void cancel(const std::exception_ptr& error) noexcept = 0;
    [[nodiscard]] virtual bool pending() const noexcept = 0;
  };

  template<typename Result>
  class TaskTicket final
  {
  public:
    explicit TaskTicket(const RunningCancellationPolicy policy) : m_runningPolicy(policy)
    {}

    [[nodiscard]] std::future<Result> future()
    {
      return m_promise.get_future();
    }

    [[nodiscard]] bool pending() const noexcept
    {
      return m_phase.load(std::memory_order_acquire) == Phase::Pending;
    }

    [[nodiscard]] bool beginExecution() noexcept
    {
      Phase expected = Phase::Pending;
      return m_phase.compare_exchange_strong(
        expected, Phase::Running, std::memory_order_acq_rel, std::memory_order_acquire);
    }

    void cancel(const std::exception_ptr& error) noexcept
    {
      Phase phase = m_phase.load(std::memory_order_acquire);
      while (true)
      {
        if (phase == Phase::Pending)
        {
          if (
            m_phase.compare_exchange_weak(
              phase, Phase::Cancelled, std::memory_order_acq_rel, std::memory_order_acquire))
          {
            publishException(error);
            return;
          }
          continue;
        }
        if (
          phase == Phase::Running
          && m_runningPolicy == RunningCancellationPolicy::ReleaseCallerWhenRunning)
        {
          if (
            m_phase.compare_exchange_weak(
              phase, Phase::CallerReleased, std::memory_order_acq_rel, std::memory_order_acquire))
          {
            publishException(error);
            return;
          }
          continue;
        }
        return;
      }
    }

    template<typename... Values>
    void completeValue(Values&&... values) noexcept
    {
      if (!claimCallableCompletion())
      {
        return;
      }
      if (!claimPromise())
      {
        finish();
        return;
      }
      try
      {
        m_promise.set_value(std::forward<Values>(values)...);
      }
      catch (...)
      {
        try
        {
          m_promise.set_exception(std::current_exception());
        }
        catch (...)
        {
          // The ticket already owns completion and this noexcept boundary has
          // no further recovery channel. Finish the phase exactly as the
          // normal fallthrough would, then return without propagating.
          finish();
          return;
        }
      }
      finish();
    }

    void completeException(const std::exception_ptr& error) noexcept
    {
      if (!claimCallableCompletion())
      {
        return;
      }
      publishException(error);
      finish();
    }

  private:
    enum class Phase : unsigned char
    {
      Pending,
      Running,
      CallerReleased,
      Completing,
      Cancelled,
      Finished,
    };

    [[nodiscard]] bool claimCallableCompletion() noexcept
    {
      Phase expected = Phase::Running;
      if (
        m_phase.compare_exchange_strong(
          expected, Phase::Completing, std::memory_order_acq_rel, std::memory_order_acquire))
      {
        return true;
      }
      if (expected == Phase::CallerReleased)
      {
        m_phase.store(Phase::Finished, std::memory_order_release);
      }
      return false;
    }

    [[nodiscard]] bool claimPromise() noexcept
    {
      bool expected = false;
      return m_promiseCompleted.compare_exchange_strong(
        expected, true, std::memory_order_acq_rel, std::memory_order_acquire);
    }

    void publishException(const std::exception_ptr& error) noexcept
    {
      if (!claimPromise())
      {
        return;
      }
      try
      {
        m_promise.set_exception(error);
      }
      catch (...)
      {
        // Promise publication is best-effort after this ticket has atomically
        // claimed it; the noexcept arbitration path cannot propagate a second
        // promise-state failure.
        return;
      }
    }

    void finish() noexcept
    {
      m_phase.store(Phase::Finished, std::memory_order_release);
    }

    std::promise<Result> m_promise;
    std::atomic<Phase> m_phase{Phase::Pending};
    std::atomic_bool m_promiseCompleted{false};
    const RunningCancellationPolicy m_runningPolicy;
  };

  template<typename Callable, typename Result>
  class Task final : public TaskBase
  {
  public:
    Task(
      Callable callable,
      std::shared_ptr<std::atomic_bool> flagToken,
      std::stop_token cancellationToken,
      const RunningCancellationPolicy runningPolicy)
      : m_function(std::move(callable))
      , m_flagCancellationToken(std::move(flagToken))
      , m_ticket(std::make_shared<TaskTicket<Result>>(runningPolicy))
    {
      if (m_flagCancellationToken && m_flagCancellationToken->load(std::memory_order_acquire))
      {
        m_ticket->cancel(std::make_exception_ptr(Cancelled()));
      }
      if (cancellationToken.stop_possible())
      {
        m_stopCallback =
          std::make_unique<StopCallback>(std::move(cancellationToken), [ticket = m_ticket]() {
            ticket->cancel(std::make_exception_ptr(Cancelled()));
          });
      }
    }

    [[nodiscard]] std::future<Result> future()
    {
      return m_ticket->future();
    }

    void execute(QSqlDatabase& database) noexcept override
    {
      if (m_flagCancellationToken && m_flagCancellationToken->load(std::memory_order_acquire))
      {
        m_ticket->cancel(std::make_exception_ptr(Cancelled()));
      }
      if (!m_ticket->beginExecution())
      {
        return;
      }
      try
      {
        if constexpr (std::is_void_v<Result>)
        {
          m_function(database);
          m_ticket->completeValue();
        }
        else
        {
          decltype(auto) result = m_function(database);
          if constexpr (std::is_reference_v<Result>)
          {
            m_ticket->completeValue(result);
          }
          else
          {
            m_ticket->completeValue(std::move(result));
          }
        }
      }
      catch (...)
      {
        // A callable that throws mid-transaction must not leave the shared
        // connection inside BEGIN for the next task; a no-op when none is open.
        static_cast<void>(database.rollback());
        m_ticket->completeException(std::current_exception());
      }
    }

    void cancel(const std::exception_ptr& error) noexcept override
    {
      m_ticket->cancel(error);
    }

    [[nodiscard]] bool pending() const noexcept override
    {
      return m_ticket->pending();
    }

  private:
    using StopCallback = std::stop_callback<std::function<void()>>;

    Callable m_function;
    std::shared_ptr<std::atomic_bool> m_flagCancellationToken;
    std::shared_ptr<TaskTicket<Result>> m_ticket;
    std::unique_ptr<StopCallback> m_stopCallback;
  };

  void enqueue(std::shared_ptr<TaskBase> task);

  struct State final
  {
    explicit State(
      QString path,
      std::function<void()> hook = {},
      std::function<void(QSqlDatabase&)> postForeignKeyHook = {})
      : databasePath(std::move(path))
      , initializationHook(std::move(hook))
      , postForeignKeyHook(std::move(postForeignKeyHook))
    {}

    const QString databasePath;
    std::function<void()> initializationHook;
    std::function<void(QSqlDatabase&)> postForeignKeyHook;
    mutable std::mutex mutex;
    std::condition_variable condition;
    std::condition_variable readyCondition;
    std::condition_variable stoppedCondition;
    std::deque<std::shared_ptr<TaskBase>> tasks;
    std::deque<std::shared_ptr<TaskBase>> terminalTasks;
    std::shared_ptr<TaskBase> activeTask;
    bool activeTaskIsTerminal = false;
    std::thread::id writerThreadId;
    QString initializationError;
    bool ready = false;
    bool accepting = true;
    bool stopRequested = false;
    bool stopped = false;
    std::stop_source stopSource;
  };

  [[nodiscard]] static std::deque<std::shared_ptr<TaskBase>>
    takeCancelledQueuedTasksLocked(State& state);

  static constexpr std::size_t kMaximumQueuedTasks = 256;
  static constexpr std::size_t kMaximumQueuedTerminalTasks = 8;
  static void run(const std::shared_ptr<State>& state);
  static void markStopped(const std::shared_ptr<State>& state);
  static void cancelPending(const std::shared_ptr<State>& state, const std::exception_ptr& error);

  // Deterministic test seam for proving that a slow but healthy SQLite startup
  // is not converted into a false failure by an elapsed-time deadline.
  DbWriteCoordinator(
    QString databasePath,
    std::stop_token startupStopToken,
    std::function<void()> initializationHook);
  // Deterministic test seam for observing the writer connection immediately
  // after connection-local safety pragmas have been enabled and verified.
  DbWriteCoordinator(
    QString databasePath,
    std::stop_token startupStopToken,
    std::function<void()> initializationHook,
    std::function<void(QSqlDatabase&)> postForeignKeyHook);

  std::shared_ptr<State> m_state;
  mutable std::timed_mutex m_joinMutex;
  std::thread m_thread;
};
