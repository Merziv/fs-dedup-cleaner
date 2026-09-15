#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QHash>
#include <QtCore/QSet>
#include <QtCore/QVector>

namespace dedup {

struct JournalCursorCandidate final
{
  QByteArray volumeKey;
  qint64 cursorUsn = 0;
  bool pageFullyProcessed = false;
};

struct JournalFallbackScopeCandidate final
{
  QByteArray volumeKey;
  int scopeOrdinal = -1;
  bool includedAndEnabled = false;
};

// A queried journal fence is not a processed cursor. Only pages whose records
// were completely resolved and accepted by the delta pipeline may contribute
// a durable cursor.
[[nodiscard]] inline QHash<QByteArray, qint64>
  acceptedJournalCursors(const QVector<JournalCursorCandidate>& candidates)
{
  QHash<QByteArray, qint64> accepted;
  accepted.reserve(candidates.size());
  for (const JournalCursorCandidate& candidate : candidates)
  {
    if (
      candidate.pageFullyProcessed && !candidate.volumeKey.isEmpty()
      && candidate.cursorUsn >= 0)
    {
      accepted.insert(candidate.volumeKey, candidate.cursorUsn);
    }
  }
  return accepted;
}

// Journal failure is volume-local. Every enabled root on an affected volume
// must fall back, while roots on healthy journal volumes retain their cursor
// and delta work.
[[nodiscard]] inline QSet<int> affectedJournalFallbackScopes(
  const QVector<JournalFallbackScopeCandidate>& scopes,
  const QSet<QByteArray>& fallbackVolumeKeys)
{
  QSet<int> affected;
  for (const JournalFallbackScopeCandidate& scope : scopes)
  {
    if (
      scope.includedAndEnabled && scope.scopeOrdinal >= 0
      && fallbackVolumeKeys.contains(scope.volumeKey))
    {
      affected.insert(scope.scopeOrdinal);
    }
  }
  return affected;
}

[[nodiscard]] inline bool journalReconciliationCanComplete(
  const bool moreJournalPagesPending, const QSet<QByteArray>& fallbackVolumeKeys) noexcept
{
  return !moreJournalPagesPending && fallbackVolumeKeys.isEmpty();
}

}  // namespace dedup
