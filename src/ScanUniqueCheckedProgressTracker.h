#pragma once

#include "ScanUniqueCheckedSnapshot.h"

#include <QtCore/QByteArray>
#include <QtCore/QHash>
#include <QtCore/QSet>
#include <QtCore/QVector>
#include <QtCore/QtGlobal>

#include <cstdint>
#include <algorithm>
#include <limits>
#include <mutex>
#include <optional>
#include <utility>

namespace dedup {

// The operation-owned identity carried by every live unique-progress update.
// It is deliberately independent from filesystem paths and performs no path
// or database work; callers must provide an already canonical path key.
struct ScanUniqueCheckedContext final
{
  qint64 sessionId = 0;
  quint64 dataEpoch = 0;
  int generation = 0;

  bool isValid() const noexcept
  {
    return sessionId > 0 && generation > 0;
  }

  bool operator==(const ScanUniqueCheckedContext&) const = default;
};

// Immutable lease-time facts. Missing or unknown facts are intentionally not
// guessed: a candidate contributes to live unique progress only when all
// three checks are explicitly true and it belongs to the current context.
struct ScanUniqueCheckedLeaseHint final
{
  ScanUniqueCheckedContext context;
  bool membershipPresentAtLease = false;
  bool checkedGenerationAtLeaseKnown = false;
  int checkedGenerationAtLease = 0;
};

struct ScanUniqueCheckedSlotToken final
{
  ScanUniqueCheckedContext context;
  quint64 slotId = 0;

  bool isValid() const noexcept
  {
    return context.isValid() && slotId != 0;
  }
};

enum class ScanUniqueCheckedRecordResult : std::uint8_t
{
  Rejected,
  Recorded,
  Duplicate,
  CapacityReached,
};

// Bounded, thread-safe operation-owned tracker for a live unique-membership
// prefix. It stores at most 8192 canonical keys and at most two active slot
// ownership sets. Durable receipts and their exact committed keys are applied
// under one lock, so a writer boundary cannot expose a count that still
// includes the same key as provisional work.
class ScanUniqueCheckedProgressTracker final
{
public:
  static constexpr int kMaximumTrackedKeys = 8192;
  static constexpr int kMaximumActiveSlots = 2;
  static constexpr int kMaximumOpenSlotRecords = kMaximumActiveSlots + 2;

  ScanUniqueCheckedProgressTracker() = default;
  ScanUniqueCheckedProgressTracker(const ScanUniqueCheckedProgressTracker&) = delete;
  ScanUniqueCheckedProgressTracker& operator=(const ScanUniqueCheckedProgressTracker&) = delete;

  // Binds a new operation context. Identity moves monotonically by epoch,
  // session, then generation. Rebinding an older context is rejected; binding
  // the same invalidated context is also rejected until an explicit seed is
  // accepted, preserving the invalidation tombstone.
  bool bindContext(const ScanUniqueCheckedContext& context)
  {
    if (!context.isValid())
    {
      return false;
    }
    std::lock_guard lock(m_mutex);
    if (m_bound)
    {
      if (isOlder(context, m_context))
      {
        return false;
      }
      if (context == m_context)
      {
        return !m_invalidated;
      }
    }
    clearStateLocked();
    m_context = context;
    m_bound = true;
    m_invalidated = false;
    m_receiptAdmissionOpen = true;
    m_snapshot.revision = ++m_revision;
    return true;
  }

  [[nodiscard]] ScanUniqueCheckedContext context() const
  {
    std::lock_guard lock(m_mutex);
    return m_context;
  }

  [[nodiscard]] bool isInvalidated() const
  {
    std::lock_guard lock(m_mutex);
    return m_invalidated;
  }

  // Seeds an authoritative durable count and, when available, a bounded exact
  // key set. An explicit seed is the only same-context operation that reopens
  // receipt admission after invalidate(). A same-context observation preserves
  // active slots and provisional ownership; only an explicit writer
  // reconciliation may remove exact keys.
  bool seedDurable(
    const ScanUniqueCheckedSnapshot& durable,
    const QVector<QByteArray>& exactCommittedKeys = {})
  {
    std::lock_guard lock(m_mutex);
    if (!validDurableIdentityLocked(durable))
    {
      return false;
    }
    const bool reopeningInvalidated = m_invalidated;
    if (!exactCommittedKeys.isEmpty() && pendingSlotCountLocked() != 0)
    {
      // Exact-key removal belongs to reconcileCommitted(), not a progress
      // query that may have raced an active validation slot.
      return false;
    }
    if (!reopeningInvalidated && m_snapshot.authoritative && m_snapshot.known
        && (!durable.known || durable.count < m_snapshot.count))
    {
      return false;
    }
    QSet<QByteArray> normalized;
    if (!normalizeKeys(exactCommittedKeys, normalized)
        || normalized.size() > kMaximumTrackedKeys)
    {
      return false;
    }
    if (reopeningInvalidated)
    {
      clearStateLocked();
      m_invalidated = false;
    }
    QSet<QByteArray> finalKeys;
    finalKeys.reserve(kMaximumTrackedKeys);
    for (auto it = m_committedKeys.cbegin(); it != m_committedKeys.cend(); ++it)
    {
      finalKeys.insert(it.key());
    }
    for (auto it = m_provisionalOwners.cbegin(); it != m_provisionalOwners.cend(); ++it)
    {
      finalKeys.insert(it.key());
    }
    for (const QByteArray& key : std::as_const(normalized))
    {
      finalKeys.insert(key);
    }
    if (finalKeys.size() > kMaximumTrackedKeys)
    {
      return false;
    }
    for (const QByteArray& key : std::as_const(normalized))
    {
      m_committedKeys.insert(key, highestOpenSlotIdLocked());
    }
    m_trackedKeyCount = finalKeys.size();
    m_snapshot.sessionId = m_context.sessionId;
    m_snapshot.dataEpoch = m_context.dataEpoch;
    m_snapshot.generation = m_context.generation;
    m_snapshot.count = durable.known ? qMax<qint64>(0, durable.count) : 0;
    m_snapshot.known = durable.known;
    m_snapshot.authoritative = true;
    m_snapshot.provisionalCount = m_provisionalOwners.size();
    m_receiptAdmissionOpen = true;
    m_snapshot.revision = ++m_revision;
    return true;
  }

  bool observeDurable(const ScanUniqueCheckedSnapshot& durable)
  {
    return seedDurable(durable);
  }

  // Invalidates the current plan without releasing its identity tombstone.
  // Every existing slot token becomes stale and all uncommitted/known-key
  // state is dropped. A later callback for the same identity cannot reopen it.
  bool invalidate(const ScanUniqueCheckedContext& context)
  {
    std::lock_guard lock(m_mutex);
    if (!m_bound || context != m_context)
    {
      return false;
    }
    clearStateLocked();
    m_snapshot.sessionId = context.sessionId;
    m_snapshot.dataEpoch = context.dataEpoch;
    m_snapshot.generation = context.generation;
    m_snapshot.authoritative = false;
    m_snapshot.known = false;
    m_snapshot.count = 0;
    m_snapshot.provisionalCount = 0;
    m_invalidated = true;
    m_receiptAdmissionOpen = false;
    m_snapshot.revision = ++m_revision;
    return true;
  }

  [[nodiscard]] std::optional<ScanUniqueCheckedSlotToken> beginSlot()
  {
    std::lock_guard lock(m_mutex);
    if (!m_bound || m_invalidated || m_activeSlots.size() >= kMaximumOpenSlotRecords)
    {
      return std::nullopt;
    }
    quint64 slotId = m_nextSlotId++;
    if (slotId == 0)
    {
      slotId = m_nextSlotId++;
    }
    const ScanUniqueCheckedSlotToken token{m_context, slotId};
    m_activeSlots.insert(slotId, {});
    return token;
  }

  ScanUniqueCheckedRecordResult recordCompleted(
    const ScanUniqueCheckedSlotToken& token,
    const QByteArray& canonicalPathKey,
    const ScanUniqueCheckedLeaseHint& hint)
  {
    std::lock_guard lock(m_mutex);
    if (!validSlotLocked(token) || canonicalPathKey.isEmpty()
        || hint.context != m_context
        || !hint.membershipPresentAtLease
        || !hint.checkedGenerationAtLeaseKnown
        || hint.checkedGenerationAtLease < 0
        || hint.checkedGenerationAtLease >= m_context.generation)
    {
      return ScanUniqueCheckedRecordResult::Rejected;
    }
    auto provisional = m_provisionalOwners.find(canonicalPathKey);
    if (provisional != m_provisionalOwners.end())
    {
      QSet<quint64>& owners = provisional.value();
      if (owners.contains(token.slotId))
      {
        return ScanUniqueCheckedRecordResult::Duplicate;
      }
      if (m_activeSlots[token.slotId].isEmpty()
          && pendingSlotCountLocked() >= kMaximumActiveSlots)
      {
        return ScanUniqueCheckedRecordResult::CapacityReached;
      }
      owners.insert(token.slotId);
      m_activeSlots[token.slotId].insert(canonicalPathKey);
      publishProvisionalLocked();
      return ScanUniqueCheckedRecordResult::Duplicate;
    }
    const auto committed = m_committedKeys.constFind(canonicalPathKey);
    if (committed != m_committedKeys.cend() && token.slotId <= committed.value())
    {
      // Older callbacks are suppressed by the commit boundary. A newer slot
      // may legitimately observe the same path again and will be reconciled
      // against the next absolute durable receipt.
      return ScanUniqueCheckedRecordResult::Duplicate;
    }
    if (m_activeSlots[token.slotId].isEmpty()
        && pendingSlotCountLocked() >= kMaximumActiveSlots)
    {
      return ScanUniqueCheckedRecordResult::CapacityReached;
    }
    if (trackedKeyCountLocked() >= kMaximumTrackedKeys)
    {
      return ScanUniqueCheckedRecordResult::CapacityReached;
    }
    m_provisionalOwners.insert(canonicalPathKey, {token.slotId});
    m_activeSlots[token.slotId].insert(canonicalPathKey);
    if (!m_committedKeys.contains(canonicalPathKey))
    {
      ++m_trackedKeyCount;
    }
    publishProvisionalLocked();
    return ScanUniqueCheckedRecordResult::Recorded;
  }

  // Atomically reconciles a durable writer receipt and the exact canonical
  // keys committed by that writer. Keys are removed from the slot's
  // provisional ownership before entering the bounded committed set.
  bool reconcileCommitted(
    const ScanUniqueCheckedSlotToken& token,
    const ScanUniqueCheckedSnapshot& durable,
    const QVector<QByteArray>& exactCommittedKeys)
  {
    std::lock_guard lock(m_mutex);
    if (!validSlotLocked(token) || !validDurableIdentityLocked(durable)
        || !m_receiptAdmissionOpen)
    {
      return false;
    }
    const bool durableKnown = durable.known;
    const qint64 durableCount = durableKnown ? qMax<qint64>(0, durable.count) : 0;
    if (m_snapshot.authoritative && m_snapshot.known
        && (!durableKnown || durableCount < m_snapshot.count))
    {
      return false;
    }
    QSet<QByteArray> normalized;
    if (!normalizeKeys(exactCommittedKeys, normalized))
    {
      return false;
    }
    QSet<QByteArray> finalKeys;
    finalKeys.reserve(kMaximumTrackedKeys);
    for (auto it = m_committedKeys.cbegin(); it != m_committedKeys.cend(); ++it)
    {
      finalKeys.insert(it.key());
    }
    for (auto it = m_provisionalOwners.cbegin(); it != m_provisionalOwners.cend(); ++it)
    {
      if (!normalized.contains(it.key()))
      {
        finalKeys.insert(it.key());
      }
    }
    for (const QByteArray& key : std::as_const(normalized))
    {
      finalKeys.insert(key);
    }
    if (finalKeys.size() > kMaximumTrackedKeys)
    {
      return false;
    }
    const quint64 tombstoneCutoff = highestOpenSlotIdLocked();
    for (const QByteArray& key : std::as_const(normalized))
    {
      const auto provisional = m_provisionalOwners.find(key);
      if (provisional != m_provisionalOwners.end())
      {
        const QSet<quint64> owners = provisional.value();
        for (const quint64 owner : owners)
        {
          const auto slot = m_activeSlots.find(owner);
          if (slot != m_activeSlots.end())
          {
            slot.value().remove(key);
          }
        }
        m_provisionalOwners.erase(provisional);
      }
      m_committedKeys.insert(key, tombstoneCutoff);
    }
    m_trackedKeyCount = finalKeys.size();
    m_snapshot.sessionId = m_context.sessionId;
    m_snapshot.dataEpoch = m_context.dataEpoch;
    m_snapshot.generation = m_context.generation;
    m_snapshot.count = durableCount;
    m_snapshot.known = durableKnown;
    m_snapshot.authoritative = true;
    m_snapshot.provisionalCount = m_provisionalOwners.size();
    m_snapshot.revision = ++m_revision;
    return true;
  }

  // Closes only an empty slot. A non-empty slot must either be reconciled or
  // explicitly abandoned so a caller cannot silently lose a provisional key.
  bool closeSlot(const ScanUniqueCheckedSlotToken& token)
  {
    std::lock_guard lock(m_mutex);
    if (!validSlotLocked(token))
    {
      return false;
    }
    auto slot = m_activeSlots.find(token.slotId);
    if (slot == m_activeSlots.end() || !slot.value().isEmpty())
    {
      return false;
    }
    m_activeSlots.erase(slot);
    pruneCommittedTombstonesLocked();
    return true;
  }

  bool retire(const ScanUniqueCheckedSlotToken& token)
  {
    return closeSlot(token);
  }

  bool retireSlot(const ScanUniqueCheckedSlotToken& token)
  {
    return closeSlot(token);
  }

  // Drops only the slot's uncommitted keys. A stale callback is a no-op and
  // cannot retract a newer slot's key with a reused path.
  bool abandonSlot(const ScanUniqueCheckedSlotToken& token)
  {
    std::lock_guard lock(m_mutex);
    if (!validSlotLocked(token))
    {
      return false;
    }
    const auto slot = m_activeSlots.find(token.slotId);
    if (slot == m_activeSlots.end())
    {
      return false;
    }
    for (const QByteArray& key : std::as_const(*slot))
    {
      const auto owner = m_provisionalOwners.find(key);
      if (owner != m_provisionalOwners.end())
      {
        owner.value().remove(token.slotId);
        if (owner.value().isEmpty())
        {
          if (!m_committedKeys.contains(key))
          {
            --m_trackedKeyCount;
          }
          m_provisionalOwners.erase(owner);
        }
      }
    }
    m_activeSlots.erase(slot);
    publishProvisionalLocked();
    pruneCommittedTombstonesLocked();
    return true;
  }

  [[nodiscard]] ScanUniqueCheckedSnapshot snapshot() const
  {
    std::lock_guard lock(m_mutex);
    ScanUniqueCheckedSnapshot result = m_snapshot;
    result.provisionalCount = m_provisionalOwners.size();
    return result;
  }

  [[nodiscard]] qint64 displayCount() const
  {
    const ScanUniqueCheckedSnapshot value = snapshot();
    if (value.count > std::numeric_limits<qint64>::max() - value.provisionalCount)
    {
      return std::numeric_limits<qint64>::max();
    }
    return value.count + value.provisionalCount;
  }

  [[nodiscard]] int activeSlotCount() const
  {
    std::lock_guard lock(m_mutex);
    return pendingSlotCountLocked();
  }

  [[nodiscard]] int trackedKeyCount() const
  {
    std::lock_guard lock(m_mutex);
    return trackedKeyCountLocked();
  }

private:
  static bool isOlder(
    const ScanUniqueCheckedContext& candidate,
    const ScanUniqueCheckedContext& current) noexcept
  {
    return candidate.dataEpoch < current.dataEpoch
      || (candidate.dataEpoch == current.dataEpoch
          && (candidate.sessionId < current.sessionId
              || (candidate.sessionId == current.sessionId
                  && candidate.generation < current.generation)));
  }

  bool validDurableIdentityLocked(const ScanUniqueCheckedSnapshot& durable) const noexcept
  {
    return m_bound && durable.authoritative
      && durable.sessionId == m_context.sessionId
      && durable.dataEpoch == m_context.dataEpoch
      && durable.generation == m_context.generation
      && durable.count >= 0 && durable.provisionalCount >= 0
      && durable.provisionalCount <= kMaximumTrackedKeys;
  }

  bool validSlotLocked(const ScanUniqueCheckedSlotToken& token) const noexcept
  {
    return m_bound && !m_invalidated && token.isValid()
      && token.context == m_context && m_activeSlots.contains(token.slotId);
  }

  int trackedKeyCountLocked() const noexcept
  {
    return m_trackedKeyCount;
  }

  int pendingSlotCountLocked() const noexcept
  {
    int pending = 0;
    for (auto it = m_activeSlots.cbegin(); it != m_activeSlots.cend(); ++it)
    {
      if (!it.value().isEmpty())
      {
        ++pending;
      }
    }
    return pending;
  }

  quint64 highestOpenSlotIdLocked() const noexcept
  {
    quint64 highest = 0;
    for (auto it = m_activeSlots.cbegin(); it != m_activeSlots.cend(); ++it)
    {
      highest = qMax(highest, it.key());
    }
    return highest;
  }

  void pruneCommittedTombstonesLocked()
  {
    for (auto it = m_committedKeys.begin(); it != m_committedKeys.end();)
    {
      bool olderOpen = false;
      for (auto slot = m_activeSlots.cbegin(); slot != m_activeSlots.cend(); ++slot)
      {
        if (slot.key() <= it.value())
        {
          olderOpen = true;
          break;
        }
      }
      if (!olderOpen)
      {
        if (!m_provisionalOwners.contains(it.key()))
        {
          --m_trackedKeyCount;
        }
        it = m_committedKeys.erase(it);
      }
      else
      {
        ++it;
      }
    }
  }

  static bool normalizeKeys(
    const QVector<QByteArray>& keys,
    QSet<QByteArray>& output)
  {
    output.clear();
    for (const QByteArray& key : keys)
    {
      if (key.isEmpty())
      {
        return false;
      }
      output.insert(key);
      if (output.size() > kMaximumTrackedKeys)
      {
        return false;
      }
    }
    return true;
  }

  void clearStateLocked()
  {
    m_activeSlots.clear();
    m_provisionalOwners.clear();
    m_committedKeys.clear();
    m_trackedKeyCount = 0;
    m_snapshot = {};
  }

  void publishProvisionalLocked()
  {
    m_snapshot.sessionId = m_context.sessionId;
    m_snapshot.dataEpoch = m_context.dataEpoch;
    m_snapshot.generation = m_context.generation;
    m_snapshot.authoritative = true;
    m_snapshot.provisionalCount = m_provisionalOwners.size();
    m_snapshot.revision = ++m_revision;
  }

  mutable std::mutex m_mutex;
  ScanUniqueCheckedContext m_context;
  ScanUniqueCheckedSnapshot m_snapshot;
  QHash<quint64, QSet<QByteArray>> m_activeSlots;
  QHash<QByteArray, QSet<quint64>> m_provisionalOwners;
  QHash<QByteArray, quint64> m_committedKeys;
  quint64 m_nextSlotId = 1;
  quint64 m_revision = 0;
  int m_trackedKeyCount = 0;
  bool m_bound = false;
  bool m_invalidated = false;
  bool m_receiptAdmissionOpen = false;
};

} // namespace dedup
