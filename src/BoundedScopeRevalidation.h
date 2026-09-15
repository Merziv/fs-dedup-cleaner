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

// Reopens exactly one persisted scope through the bounded authorization
// coordinator, charging the same operation handle budget as the retained
// snapshot. The temporary authorization must reproduce the complete
// handle-bound namespace identity; locator text alone is never authority.
[[nodiscard]] BoundedScopeRevalidationResult revalidateAuthorizedScopeBounded(
  ScopeAuthorizationOptions options,
  const std::shared_ptr<const ScopeAuthorizationSnapshot>& snapshot,
  qsizetype scopeIndex);

}  // namespace dedup
