#pragma once

#include <QtCore/QtGlobal>
#include <atomic>
#include <cstdint>
#include <memory>
#include <stop_token>

namespace dedup {

// Process-operation native-handle admission. Callers compute the complete
// worst-case reservation for an operation and acquire it once before opening
// anything; nested acquisition while holding a lease is intentionally unnecessary.
class OperationHandleBudget final
{
  struct State;

public:
  static constexpr qsizetype MaximumHandles = 1'024;

  enum class AcquireOutcome : std::uint8_t
  {
    Acquired,
    Cancelled,
    WouldBlock,
    InvalidRequest,
    RequestTooLarge,
  };

  struct Telemetry
  {
    qsizetype limit = MaximumHandles;
    qsizetype retainedHandles = 0;
    qsizetype liveHandles = 0;
    qsizetype peakLiveHandles = 0;
    qsizetype waitingAcquisitions = 0;
    quint64 totalAcquisitions = 0;
    quint64 totalReleases = 0;
    quint64 cancelledAcquisitions = 0;
    quint64 wouldBlockAcquisitions = 0;
    quint64 invalidRequests = 0;
    quint64 oversizedRequests = 0;
  };

  class Lease final
  {
  public:
    Lease() = default;
    ~Lease() noexcept;
    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;
    Lease(Lease&& other) noexcept;
    Lease& operator=(Lease&& other) noexcept;

    [[nodiscard]] bool valid() const noexcept;
    [[nodiscard]] explicit operator bool() const noexcept
    {
      return valid();
    }
    [[nodiscard]] qsizetype count() const noexcept
    {
      return m_count;
    }
    // Transfers part of this reservation without changing the shared live
    // handle total. The returned lease becomes the lifetime token for the
    // handles it protects; invalid requests leave this lease unchanged.
    [[nodiscard]] Lease splitOff(qsizetype handles) noexcept;
    [[nodiscard]] bool belongsTo(const OperationHandleBudget& budget) const noexcept;
    void release() noexcept;

  private:
    friend class OperationHandleBudget;
    Lease(std::shared_ptr<State> state, qsizetype count) noexcept;

    std::shared_ptr<State> m_state;
    qsizetype m_count = 0;
  };

  struct AcquireResult
  {
    AcquireOutcome outcome = AcquireOutcome::InvalidRequest;
    Lease lease;

    [[nodiscard]] bool acquired() const noexcept
    {
      return outcome == AcquireOutcome::Acquired && lease.valid();
    }
    [[nodiscard]] explicit operator bool() const noexcept
    {
      return acquired();
    }
  };

  explicit OperationHandleBudget(qsizetype retainedHandles = 0, qsizetype limit = MaximumHandles);
  ~OperationHandleBudget() = default;

  OperationHandleBudget(const OperationHandleBudget&) = delete;
  OperationHandleBudget& operator=(const OperationHandleBudget&) = delete;
  OperationHandleBudget(OperationHandleBudget&&) noexcept = default;
  OperationHandleBudget& operator=(OperationHandleBudget&&) noexcept = default;

  [[nodiscard]] AcquireResult acquire(qsizetype handles, std::stop_token stopToken = {});
  [[nodiscard]] AcquireResult acquire(qsizetype handles, const std::atomic_bool* cancelToken);
  [[nodiscard]] AcquireResult tryAcquire(qsizetype handles);

  [[nodiscard]] Telemetry telemetry() const noexcept;
  void notifyWaiters() noexcept;

private:
  [[nodiscard]] static AcquireOutcome validateRequestLocked(State& state, qsizetype handles);
  [[nodiscard]] static bool hasCapacityLocked(const State& state, qsizetype handles) noexcept;
  [[nodiscard]] Lease acquireLocked(qsizetype handles);

  std::shared_ptr<State> m_state;
};

}  // namespace dedup
