#pragma once

#include <QtCore/QtGlobal>

// A committed, generation-scoped membership count, not a validation-event
// counter. A packet without a snapshot is distinct from an authoritative
// snapshot of a session whose count is unknown (its membership ledger was
// invalidated, e.g. by a configuration change). Revisions are assigned
// by the operation-owned durable summary only after transaction completion.
struct ScanUniqueCheckedSnapshot final
{
  qint64 sessionId = 0;
  quint64 dataEpoch = 0;
  int generation = 0;
  qint64 count = 0;
  bool known = false;
  bool authoritative = false;
  quint64 revision = 0;
  // Distinct candidates completed by currently admitted validation slots but
  // not yet covered by a durable writer receipt. This is intentionally kept
  // separate from `count`: callers may show the live provisional prefix, but
  // `count` remains the committed high-water mark.
  qint64 provisionalCount = 0;

  bool operator==(const ScanUniqueCheckedSnapshot&) const = default;
};

[[nodiscard]] inline bool mergeScanUniqueCheckedSnapshot(
  ScanUniqueCheckedSnapshot& current, const ScanUniqueCheckedSnapshot& incoming) noexcept
{
  if (!incoming.authoritative || incoming.sessionId <= 0 || incoming.generation <= 0
      || incoming.revision == 0 || incoming.count < 0 || incoming.provisionalCount < 0)
  {
    return false;
  }
  if (current.authoritative)
  {
    // Epoch changes require an explicit reset by the operation owner. Within
    // an epoch SQLite session IDs and generation numbers only move forward.
    if (incoming.dataEpoch != current.dataEpoch || incoming.sessionId < current.sessionId
        || (incoming.sessionId == current.sessionId
            && incoming.generation < current.generation))
    {
      return false;
    }
    const bool sameIdentity = incoming.sessionId == current.sessionId
      && incoming.generation == current.generation;
    if (sameIdentity
        && (incoming.revision <= current.revision
            || (current.known && (!incoming.known || incoming.count < current.count))))
    {
      return false;
    }
  }
  current = incoming;
  // An invalidated, incrementally repopulated ledger is not an exact total.
  // Do not expose its partial count as an authoritative zero/total.
  if (!current.known)
  {
    current.count = 0;
  }
  current.provisionalCount = qMax<qint64>(0, current.provisionalCount);
  return true;
}
