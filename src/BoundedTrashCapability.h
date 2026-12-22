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
  // Shared, because a blocked provider can outlive the operation that started it.
  std::shared_ptr<const std::atomic_bool> cancellationToken;
  std::chrono::milliseconds planTimeout{MaximumPlanTimeout};
};

struct BoundedTrashCapabilityResult final
{
  TrashCapability capability{TrashCapability::ScanOnly};
  BoundedTrashCapabilityCompletion completion{BoundedTrashCapabilityCompletion::Completed};
  // True only when a hung provider was moved to the process-lifetime quarantine so that this call
  // could return.
  bool workerQuarantined = false;

  [[nodiscard]] bool completed() const noexcept
  {
    return completion == BoundedTrashCapabilityCompletion::Completed;
  }
};

// Runs the copied resolver (or the native default classifier) on a copied path and opens no scope
// itself. Only one provider runs at a time. A hung one occupies the single quarantine slot, and
// later calls are refused until it finishes.
// A custom resolver that may block must own everything its std::function captures, because the copy
// can outlive this call.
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
