#pragma once

#include "FileIdentity.h"

#include <QtCore/QString>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <stop_token>
#include <utility>

namespace dedup {

using TrashCapabilityResolver = std::function<TrashCapability(const QString&)>;

enum class BoundedTrashCapabilityCompletion : std::uint8_t
{
  Completed,
  Cancelled,
  DeadlineExceeded,
  WorkerOccupied,
  QuarantineOccupied,
  WorkerStartFailed,
  InternalFailure,
};

struct BoundedTrashCapabilityOptions final
{
  static constexpr std::chrono::milliseconds MaximumPlanTimeout{400};

  std::stop_token stopToken;
  // Shared ownership is required because a pathologically blocked provider
  // may safely outlive the initiating destructive operation.
  std::shared_ptr<const std::atomic_bool> cancellationToken;
  std::chrono::milliseconds planTimeout{MaximumPlanTimeout};
};

struct BoundedTrashCapabilityResult final
{
  TrashCapability capability{TrashCapability::ScanOnly};
  BoundedTrashCapabilityCompletion completion{BoundedTrashCapabilityCompletion::Completed};
  // True only when a non-cooperative provider is retained in the single
  // process-lifetime quarantine so the initiating call can return boundedly.
  bool workerQuarantined = false;

  [[nodiscard]] bool completed() const noexcept
  {
    return completion == BoundedTrashCapabilityCompletion::Completed;
  }
};

// Runs only the copied resolver (or the native default classifier) against a
// copied locator. No scope is opened by this coordinator itself. At most one
// provider is active; a non-cooperative provider occupies one process-lifetime
// quarantine and every later call fails closed until it completes. A custom
// resolver which may block must own every state captured by its std::function;
// the copied resolver can outlive the initiating call while quarantined.
[[nodiscard]] BoundedTrashCapabilityResult boundedTrashCapabilityForLocator(
  const BoundedTrashCapabilityOptions& options,
  QString locator,
  TrashCapabilityResolver resolver = {});

[[nodiscard]] inline BoundedTrashCapabilityResult
  boundedTrashCapabilityForLocator(QString locator, TrashCapabilityResolver resolver = {})
{
  return boundedTrashCapabilityForLocator(
    BoundedTrashCapabilityOptions{}, std::move(locator), std::move(resolver));
}

}  // namespace dedup
