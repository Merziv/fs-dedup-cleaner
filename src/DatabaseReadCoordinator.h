#pragma once

#include <QtCore/QDateTime>
#include <QtCore/QString>
#include <QtCore/QVector>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

// Coordinates our SQLite readers with writer checkpoints. A lease knows nothing about QSqlDatabase:
// the caller owns the connection and holds the lease while it is open. That way in-process queries
// and a query helper process can both use it.
enum class DatabaseReadKind : std::uint8_t
{
  ProgressiveGroups,
  SelectedFiles,
  BulkMark,
  LocationIndex,
  Other,
};

[[nodiscard]] QString databaseReadKindName(DatabaseReadKind kind);

struct DatabaseReadOwner final
{
  std::uint64_t leaseId = 0;
  DatabaseReadKind kind = DatabaseReadKind::Other;
  QString operationId;
  qint64 generation = 0;
  QDateTime startedAtUtc;
  qint64 ageMs = 0;
  quintptr threadId = 0;
  qint64 processId = 0;
  bool cancellationRequested = false;
};

struct DatabaseReadRegistration final
{
  DatabaseReadKind kind = DatabaseReadKind::Other;
  QString operationId;
  qint64 generation = 0;
  // Zero records the current process/thread. A supervising process sets it when registering a read
  // done by a query helper, so diagnostics show the helper's PID.
  qint64 processId = 0;
  quintptr threadId = 0;
  std::function<void()> cancellationCallback;
};

struct DatabaseReadBarrierResult final
{
  bool drained = true;
  bool timedOut = false;
  bool cancellationIssued = false;
  qint64 waitedMs = 0;
  int activeReaders = 0;
  QString barrierId;
  QString reason;
  QVector<DatabaseReadOwner> remainingOwners;
};

class DatabaseReadCoordinator final
{
private:
  struct State;

public:
  static constexpr std::chrono::milliseconds kDefaultDrainTimeout{2000};

  class Lease final
  {
  public:
    Lease() = default;
    ~Lease();

    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;
    Lease(Lease&& other) noexcept;
    Lease& operator=(Lease&& other) noexcept;

    [[nodiscard]] bool isValid() const noexcept;
    [[nodiscard]] std::uint64_t id() const noexcept;
    [[nodiscard]] DatabaseReadOwner owner() const;
    [[nodiscard]] bool cancellationRequested() const noexcept;

    // Updates the recorded owner after a query helper was started. A zero threadId keeps the thread
    // recorded at acquisition. Returns false when the lease was already released or processId is
    // invalid.
    [[nodiscard]] bool updateProcessIdentity(qint64 processId, quintptr threadId = 0) noexcept;

    // Idempotent. Safe to call from a cancellation callback run by cancelActiveReaders().
    void release() noexcept;

  private:
    friend class DatabaseReadCoordinator;
    Lease(std::shared_ptr<State> state, std::uint64_t leaseId) noexcept;

    std::shared_ptr<State> m_state;
    std::uint64_t m_leaseId = 0;
  };

  class Barrier final
  {
  public:
    Barrier() = default;
    ~Barrier();

    Barrier(const Barrier&) = delete;
    Barrier& operator=(const Barrier&) = delete;
    Barrier(Barrier&& other) noexcept;
    Barrier& operator=(Barrier&& other) noexcept;

    [[nodiscard]] bool isActive() const noexcept;
    [[nodiscard]] QString id() const;

    // Asks every active reader to cancel. Callbacks run without the coordinator mutex, so they may
    // close their database and release their lease synchronously.
    [[nodiscard]] bool cancelActiveReaders() const noexcept;

    // Cancels readers and waits up to timeout for all leases to be released. A timeout is only
    // reported. It never invalidates a live lease or SQLite connection.
    [[nodiscard]] DatabaseReadBarrierResult cancelAndWait(
      std::chrono::milliseconds timeout = kDefaultDrainTimeout) const;

    // Idempotent and safe to call from cleanup paths more than once.
    void release() noexcept;

  private:
    friend class DatabaseReadCoordinator;
    Barrier(std::shared_ptr<State> state, std::uint64_t barrierId, QString reason) noexcept;

    std::shared_ptr<State> m_state;
    std::uint64_t m_barrierId = 0;
    QString m_id;
    QString m_reason;
  };

  DatabaseReadCoordinator();
  ~DatabaseReadCoordinator() = default;

  DatabaseReadCoordinator(const DatabaseReadCoordinator&) = delete;
  DatabaseReadCoordinator& operator=(const DatabaseReadCoordinator&) = delete;
  DatabaseReadCoordinator(DatabaseReadCoordinator&&) = delete;
  DatabaseReadCoordinator& operator=(DatabaseReadCoordinator&&) = delete;

  // Refused while a barrier is active. The callback is optional. If given, it must close the reader
  // and release the lease, directly or asynchronously, when cancellation is requested.
  [[nodiscard]] std::optional<Lease> tryAcquire(
    DatabaseReadKind kind,
    QString operationId,
    qint64 generation,
    std::function<void()> cancellationCallback = {});

  [[nodiscard]] std::optional<Lease> tryAcquire(DatabaseReadRegistration registration);

  [[nodiscard]] Barrier beginBarrier(QString reason = {});

  // Convenience methods for callers that do not retain a Barrier object.
  [[nodiscard]] bool cancelActiveReaders() noexcept;
  [[nodiscard]] DatabaseReadBarrierResult waitForDrain(
    std::chrono::milliseconds timeout = kDefaultDrainTimeout) const;

  [[nodiscard]] bool admissionOpen() const noexcept;
  [[nodiscard]] bool barrierActive() const noexcept;
  [[nodiscard]] int activeReaderCount() const noexcept;
  [[nodiscard]] QVector<DatabaseReadOwner> activeReaders() const;

private:
  friend class Lease;
  friend class Barrier;

  std::shared_ptr<State> m_state;
};

using DatabaseReadLease = DatabaseReadCoordinator::Lease;
using DatabaseReadBarrier = DatabaseReadCoordinator::Barrier;
