#pragma once

#include "ScopeAuthorization.h"

#include <cstdint>
#include <memory>

namespace dedup {

enum class BoundedScopeRevalidationCompletion : std::uint8_t
{
  Matches,
  Changed,
  Cancelled,
  DeadlineExceeded,
  WorkerOccupied,
  QuarantineOccupied,
  WorkerStartFailed,
  InternalFailure,
};

struct BoundedScopeRevalidationResult final
{
  BoundedScopeRevalidationCompletion completion{
    BoundedScopeRevalidationCompletion::InternalFailure};
  bool workerQuarantined = false;

  [[nodiscard]] bool matches() const noexcept
  {
    return completion == BoundedScopeRevalidationCompletion::Matches;
  }

  [[nodiscard]] bool cancelled() const noexcept
  {
    return completion == BoundedScopeRevalidationCompletion::Cancelled;
  }
};

// Reopens one persisted scope through the authorization coordinator, on the same handle budget as
// the retained snapshot. The new authorization has to match the full handle-bound identity. The
// path text alone proves nothing.
[[nodiscard]] BoundedScopeRevalidationResult revalidateAuthorizedScopeBounded(
  ScopeAuthorizationOptions options,
  const std::shared_ptr<const ScopeAuthorizationSnapshot>& snapshot,
  qsizetype scopeIndex);

}  // namespace dedup
