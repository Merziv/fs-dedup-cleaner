#pragma once

#include <QtCore/QtGlobal>

// Committed membership count for one generation. It does not count validation events.
// A packet without a snapshot differs from a snapshot with an unknown count, which means the
// membership ledger was invalidated, for example by a configuration change. The operation's saved
// summary assigns revisions, and only after the transaction completes.
struct ScanUniqueCheckedSnapshot final
{
  qint64 sessionId = 0;
  quint64 dataEpoch = 0;
  int generation = 0;
  qint64 count = 0;
  bool known = false;
  bool authoritative = false;
  quint64 revision = 0;
  // Distinct candidates finished by running validation slots but not yet covered by a saved writer
  // receipt. Callers may show this live prefix. `count` stays the committed high-water mark.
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
    // The operation owner must reset explicitly when the epoch changes. Within an epoch, SQLite
    // session IDs and generation numbers only go up.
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
  // A ledger that was invalidated and is being refilled has no exact total yet, so don't show its
  // partial count as a real zero or total.
  if (!current.known)
  {
    current.count = 0;
  }
  current.provisionalCount = qMax<qint64>(0, current.provisionalCount);
  return true;
}
