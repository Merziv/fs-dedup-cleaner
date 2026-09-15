#pragma once

#include <QtCore/QMetaObject>
#include <QtCore/QObject>
#include <QtCore/QtGlobal>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>

namespace dedup {

// A bounded, latest-only handoff from arbitrary producer threads to one Qt
// object's affinity thread.
//
// The mailbox owns at most one waiting packet. One packet may additionally be
// inside the delivery callback while producers replace the waiting packet. A
// single payload-free QMetaCall is queued at a time; its functor contains only
// a weak pointer to the shared state, so destroying the mailbox while that call
// is queued is safe.
//
// Producers should retain Producer rather than a pointer/reference to the
// mailbox. Producer is copyable, thread-safe, and becomes inert after mailbox
// destruction. beginEpoch(), cancel(), and close() are also thread-safe while
// the mailbox object remains alive. Except when invoked reentrantly by the
// delivery callback, lifecycle calls wait for the delivery they invalidate to
// finish before returning.
//
// Epoch values identify operation lifetimes and must not be reused. A cancelled
// epoch cannot be reopened; beginEpoch() requires a different value. The
// delivery callback runs on deliveryContext's thread and must not throw.
// deliveryContext must be destroyed according to Qt's QObject affinity rules.
template<typename Packet>
class ProgressMailbox final
{
  static_assert(!std::is_reference_v<Packet>, "ProgressMailbox Packet must be an object type");
  static_assert(std::is_move_constructible_v<Packet>, "ProgressMailbox Packet must be movable");

public:
  using Epoch = quint64;
  using Delivery = std::function<void(Epoch, Packet)>;
  using Coalescer = void (*)(Packet&, Packet&&) noexcept;

private:
  struct Envelope final
  {
    Envelope(Epoch packetEpoch, Packet&& packetValue)
      : epoch(packetEpoch), packet(std::move(packetValue))
    {}

    Epoch epoch;
    Packet packet;
  };

  struct State final : std::enable_shared_from_this<State>
  {
    using DeliveryId = std::uint64_t;

    State(QObject* deliveryContext, Delivery delivery, Epoch initialEpoch, Coalescer coalescer)
      : m_context(deliveryContext)
      , m_delivery(std::move(delivery))
      , m_coalescer(coalescer)
      , m_activeEpoch(initialEpoch)
    {}

    [[nodiscard]] bool publish(Epoch epoch, Packet packet)
    {
      auto replacement = std::make_unique<Envelope>(epoch, std::move(packet));
      std::unique_ptr<Envelope> retired;
      std::unique_ptr<Envelope> rejected;

      std::lock_guard lock(m_mutex);
      if (m_closed || m_cancelled || m_context == nullptr || epoch != m_activeEpoch)
      {
        return false;
      }

      if (m_latest != nullptr && m_latest->epoch == epoch && m_coalescer != nullptr)
      {
        m_coalescer(m_latest->packet, std::move(replacement->packet));
      }
      else
      {
        retired = std::move(m_latest);
        m_latest = std::move(replacement);
      }
      if (m_callbackPending)
      {
        return true;
      }

      m_callbackPending = true;
      if (queueDrainLocked())
      {
        return true;
      }

      // invokeMethod() failure means this context can no longer be used as a
      // reliable delivery target. Permanently gate the state rather than
      // accepting packets that can never be observed.
      m_callbackPending = false;
      m_closed = true;
      m_cancelled = true;
      m_context = nullptr;
      rejected = std::move(m_latest);
      return false;
    }

    [[nodiscard]] bool beginEpoch(Epoch epoch)
    {
      std::unique_ptr<Envelope> discarded;
      std::unique_lock lock(m_mutex);
      if (m_closed || epoch == m_activeEpoch)
      {
        return false;
      }

      const DeliveryId waitId = waitableDeliveryLocked();
      m_activeEpoch = epoch;
      m_cancelled = false;
      discarded = std::move(m_latest);

      destroyOutsideLockAndWait(lock, discarded, waitId);
      return true;
    }

    [[nodiscard]] bool cancel(Epoch epoch)
    {
      std::unique_ptr<Envelope> discarded;
      std::unique_lock lock(m_mutex);
      if (m_closed || epoch != m_activeEpoch)
      {
        return false;
      }

      const DeliveryId waitId =
        m_deliveryInProgress && m_deliveryEpoch == epoch ? waitableDeliveryLocked() : 0;
      m_cancelled = true;
      discarded = std::move(m_latest);

      destroyOutsideLockAndWait(lock, discarded, waitId);
      return true;
    }

    void close() noexcept
    {
      closeImpl(false);
    }

    void contextDestroyed() noexcept
    {
      closeImpl(true);
    }

    [[nodiscard]] bool isOpenFor(Epoch epoch) const
    {
      std::lock_guard lock(m_mutex);
      return !m_closed && !m_cancelled && m_context != nullptr && epoch == m_activeEpoch;
    }

    [[nodiscard]] bool isClosed() const
    {
      std::lock_guard lock(m_mutex);
      return m_closed;
    }

    [[nodiscard]] Epoch activeEpoch() const
    {
      std::lock_guard lock(m_mutex);
      return m_activeEpoch;
    }

  private:
    [[nodiscard]] bool queueDrainLocked()
    {
      if (m_context == nullptr)
      {
        return false;
      }

      const std::weak_ptr<State> weakState = this->shared_from_this();
      return QMetaObject::invokeMethod(
        m_context,
        [weakState]() noexcept {
          if (const auto state = weakState.lock())
          {
            state->drain();
          }
        },
        Qt::QueuedConnection);
    }

    void drain() noexcept
    {
      std::unique_ptr<Envelope> delivery;
      std::unique_ptr<Envelope> discarded;

      {
        std::lock_guard lock(m_mutex);
        if (!m_callbackPending || m_deliveryInProgress)
        {
          return;
        }

        if (
          m_closed || m_cancelled || m_context == nullptr || m_latest == nullptr
          || m_latest->epoch != m_activeEpoch)
        {
          discarded = std::move(m_latest);
          m_callbackPending = false;
        }
        else
        {
          delivery = std::move(m_latest);
          m_deliveryInProgress = true;
          m_deliveryThread = std::this_thread::get_id();
          m_deliveryEpoch = delivery->epoch;
          ++m_lastDeliveryId;
          if (m_lastDeliveryId == 0)
          {
            ++m_lastDeliveryId;
          }
          m_currentDeliveryId = m_lastDeliveryId;
          // m_callbackPending remains true while the callback executes. This
          // prevents both producer races and nested event-loop processing from
          // creating another queued drain before this one is complete.
        }
      }

      if (delivery == nullptr)
      {
        return;
      }

      try
      {
        m_delivery(delivery->epoch, std::move(delivery->packet));
      }
      catch (...)
      {
        finishDelivery();
        std::terminate();
      }

      finishDelivery();
    }

    void finishDelivery() noexcept
    {
      std::unique_ptr<Envelope> discarded;
      std::lock_guard lock(m_mutex);

      m_deliveryInProgress = false;
      m_deliveryThread = {};
      m_deliveryEpoch = 0;
      m_currentDeliveryId = 0;

      if (
        m_closed || m_cancelled || m_context == nullptr || m_latest == nullptr
        || m_latest->epoch != m_activeEpoch)
      {
        discarded = std::move(m_latest);
        m_callbackPending = false;
      }
      else if (!queueDrainLocked())
      {
        m_callbackPending = false;
        m_closed = true;
        m_cancelled = true;
        m_context = nullptr;
        discarded = std::move(m_latest);
      }

      m_deliveryFinished.notify_all();
    }

    [[nodiscard]] DeliveryId waitableDeliveryLocked() const noexcept
    {
      if (!m_deliveryInProgress || m_deliveryThread == std::this_thread::get_id())
      {
        return 0;
      }
      return m_currentDeliveryId;
    }

    void destroyOutsideLockAndWait(
      std::unique_lock<std::mutex>& lock, std::unique_ptr<Envelope>& discarded, DeliveryId waitId)
    {
      if (waitId == 0)
      {
        return;
      }

      lock.unlock();
      discarded.reset();
      lock.lock();
      m_deliveryFinished.wait(
        lock, [this, waitId]() { return !m_deliveryInProgress || m_currentDeliveryId != waitId; });
    }

    void closeImpl(bool contextWasDestroyed) noexcept
    {
      std::unique_ptr<Envelope> discarded;
      std::unique_lock lock(m_mutex);
      const DeliveryId waitId = waitableDeliveryLocked();

      m_closed = true;
      m_cancelled = true;
      discarded = std::move(m_latest);
      if (contextWasDestroyed)
      {
        m_context = nullptr;
        if (!m_deliveryInProgress)
        {
          m_callbackPending = false;
        }
      }

      destroyOutsideLockAndWait(lock, discarded, waitId);
    }

    mutable std::mutex m_mutex;
    std::condition_variable m_deliveryFinished;
    QObject* m_context = nullptr;
    const Delivery m_delivery;
    const Coalescer m_coalescer = nullptr;
    Epoch m_activeEpoch = 0;
    Epoch m_deliveryEpoch = 0;
    std::unique_ptr<Envelope> m_latest;
    std::thread::id m_deliveryThread;
    DeliveryId m_lastDeliveryId = 0;
    DeliveryId m_currentDeliveryId = 0;
    bool m_callbackPending = false;
    bool m_deliveryInProgress = false;
    bool m_cancelled = false;
    bool m_closed = false;
  };

public:
  class Producer final
  {
  public:
    Producer() = default;

    [[nodiscard]] bool publish(Epoch epoch, Packet packet) const
    {
      const auto state = m_state.lock();
      return state != nullptr && state->publish(epoch, std::move(packet));
    }

    [[nodiscard]] bool isOpenFor(Epoch epoch) const
    {
      const auto state = m_state.lock();
      return state != nullptr && state->isOpenFor(epoch);
    }

    [[nodiscard]] bool expired() const noexcept
    {
      return m_state.expired();
    }

  private:
    friend class ProgressMailbox;

    explicit Producer(const std::shared_ptr<State>& state) : m_state(state)
    {}

    std::weak_ptr<State> m_state;
  };

  explicit ProgressMailbox(
    QObject& deliveryContext,
    Delivery delivery,
    Epoch initialEpoch = 0,
    Coalescer coalescer = nullptr)
    : m_state(createState(&deliveryContext, std::move(delivery), initialEpoch, coalescer))
  {
    const std::weak_ptr<State> weakState = m_state;
    m_contextDestroyedConnection =
      QObject::connect(&deliveryContext, &QObject::destroyed, [weakState](QObject*) noexcept {
        if (const auto state = weakState.lock())
        {
          state->contextDestroyed();
        }
      });

    if (!m_contextDestroyedConnection)
    {
      m_state->contextDestroyed();
      throw std::runtime_error("ProgressMailbox could not monitor its delivery context");
    }
  }

  ~ProgressMailbox() noexcept
  {
    if (m_state != nullptr)
    {
      m_state->close();
    }
    QObject::disconnect(m_contextDestroyedConnection);
    m_state.reset();
  }

  ProgressMailbox(const ProgressMailbox&) = delete;
  ProgressMailbox& operator=(const ProgressMailbox&) = delete;
  ProgressMailbox(ProgressMailbox&&) = delete;
  ProgressMailbox& operator=(ProgressMailbox&&) = delete;

  [[nodiscard]] Producer producer() const noexcept
  {
    return Producer(m_state);
  }

  [[nodiscard]] bool publish(Epoch epoch, Packet packet) const
  {
    return m_state->publish(epoch, std::move(packet));
  }

  [[nodiscard]] bool beginEpoch(Epoch epoch)
  {
    return m_state->beginEpoch(epoch);
  }

  [[nodiscard]] bool cancel(Epoch epoch)
  {
    return m_state->cancel(epoch);
  }

  void close() noexcept
  {
    m_state->close();
  }

  [[nodiscard]] bool isOpenFor(Epoch epoch) const
  {
    return m_state->isOpenFor(epoch);
  }

  [[nodiscard]] bool isClosed() const
  {
    return m_state->isClosed();
  }

  [[nodiscard]] Epoch activeEpoch() const
  {
    return m_state->activeEpoch();
  }

private:
  [[nodiscard]] static std::shared_ptr<State> createState(
    QObject* deliveryContext, Delivery delivery, Epoch initialEpoch, Coalescer coalescer)
  {
    if (!delivery)
    {
      throw std::invalid_argument("ProgressMailbox requires a delivery callback");
    }
    return std::make_shared<State>(deliveryContext, std::move(delivery), initialEpoch, coalescer);
  }

  std::shared_ptr<State> m_state;
  QMetaObject::Connection m_contextDestroyedConnection;
};

}  // namespace dedup
