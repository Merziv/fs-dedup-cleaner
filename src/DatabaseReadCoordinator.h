#pragma once

#include <QtCore/QDateTime>
#include <QtCore/QString>
#include <QtCore/QVector>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

// Coordinates application-owned SQLite readers with writer checkpoint
// boundaries.  A lease is deliberately independent of QSqlDatabase: the
// caller owns the connection and uses the lease to make its lifetime visible
// to checkpoint coordination.  This keeps the coordinator usable by both
// in-process queries and a future query-helper process.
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
  // Zero means the coordinator records the current process/thread.  Non-zero
  // values let a supervising process register a read performed by a bounded
  // query helper and retain the helper PID in diagnostics.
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

    // Updates the recorded owner after a supervising process starts a query
    // helper.  A zero threadId keeps the thread recorded at acquisition time.
    // Returns false when this lease has already been released or processId is
    // invalid.
    [[nodiscard]] bool updateProcessIdentity(qint64 processId, quintptr threadId = 0) noexcept;

    // Idempotent.  It is safe to release a lease from a cancellation callback
    // invoked by cancelActiveReaders().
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

    // Requests cancellation from every active application-owned reader.  The
    // callbacks execute without the coordinator mutex held.  A callback may
    // therefore close its database and release its lease synchronously.
    [[nodiscard]] bool cancelActiveReaders() const noexcept;

    // Cancels readers and waits for all leases to leave, up to timeout.  A
    // timeout is a diagnostic result; it never forcefully invalidates a live
    // lease or SQLite connection.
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

  // Admission is rejected while one or more barriers are active.  The
  // callback is optional; if supplied it must close the underlying reader and
  // release the lease (directly or asynchronously) when cancellation is
  // requested.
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

// Public names used by services that do not need to spell the coordinator's
// nested implementation types.
using DatabaseReadLease = DatabaseReadCoordinator::Lease;
using DatabaseReadBarrier = DatabaseReadCoordinator::Barrier;
