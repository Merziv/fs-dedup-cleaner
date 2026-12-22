#pragma once

#include "DurableScanStateInternal.h"

#include <QtCore/QByteArray>
#include <QtCore/QVector>
#include <algorithm>
#include <optional>

namespace test_support {

// Seeds ledger rows without the plan-fence checks of registerDiscoveryCandidatePathKeys().
inline bool upsertCandidateMembershipKeys(
  QSqlDatabase& database,
  const qint64 sessionId,
  const int planGeneration,
  QVector<QByteArray> pathKeys,
  qint64* changedCount,
  QString* errorMessage,
  const std::optional<int> checkedGeneration = std::nullopt)
{
  std::ranges::sort(pathKeys);
  pathKeys.erase(std::ranges::unique(pathKeys).begin(), pathKeys.end());
  qint64 changed = 0;
  const bool ok = dedup::durable_scan_internal::upsertDiscoveryCandidateMembershipKeys(
    database, sessionId, planGeneration, pathKeys, &changed, errorMessage, checkedGeneration);
  if (changedCount != nullptr)
  {
    *changedCount = changed;
  }
  return ok;
}

}  // namespace test_support
