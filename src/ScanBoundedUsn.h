#pragma once

// Bounded, cancellable execution of USN journal queries for the scan worker.
// Every native journal call runs on a scheduler-admitted worker with a hard
// return deadline; a non-cooperative call is quarantined instead of blocking
// the scan.

#include "OperationHandleBudget.h"
#include "UsnJournal.h"
#include "WorkScheduler.h"

#include <QtCore/QtGlobal>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <stop_token>
#include <variant>

namespace scan_internal {

enum class BoundedUsnCompletion : std::uint8_t
{
  Completed,
  Cancelled,
  DeadlineExceeded,
  WorkerOccupied,
  QuarantineOccupied,
  WorkerStartFailed,
  InternalFailure,
};

using UsnQueryResult = dedup::UsnJournalResult<dedup::UsnJournalState>;
using UsnReadResult = dedup::UsnJournalResult<dedup::UsnReadPage>;
using UsnResolveResult = dedup::UsnJournalResult<std::filesystem::path>;
using BoundedUsnValue =
  std::variant<std::monostate, UsnQueryResult, UsnReadResult, UsnResolveResult>;

struct BoundedUsnResult final
{
  BoundedUsnResult() = default;
  BoundedUsnResult(BoundedUsnCompletion requestedCompletion, BoundedUsnValue requestedValue)
    : completion(requestedCompletion), value(std::move(requestedValue))
  {}

  BoundedUsnCompletion completion = BoundedUsnCompletion::InternalFailure;
  BoundedUsnValue value;
  // Keeps the scope/device-bound external memory reservation alive for the
  // accumulated journal result until the scan caller has consumed it. This
  // lease intentionally owns no device reader.
  dedup::WorkScheduler::DescriptorLease resultMemoryLease;

  [[nodiscard]] bool completed() const noexcept
  {
    return completion == BoundedUsnCompletion::Completed;
  }

  [[nodiscard]] bool cancelled() const noexcept
  {
    return completion == BoundedUsnCompletion::Cancelled;
  }
};

struct BoundedUsnOptions final
{
  std::stop_token stopToken;
  dedup::WorkScheduler::TaskGroupId taskGroupId = 0;
  std::shared_ptr<const std::atomic_bool> cancellationToken;
  std::chrono::milliseconds timeout{300};
  std::function<void()> beforeNativeOperationForTesting;
  std::function<void(qsizetype, std::uint64_t, std::uint64_t)> observeAdmissionForTesting;
  std::function<void()> afterPromiseCompletionForTesting;
  std::function<UsnQueryResult(const std::filesystem::path&, const std::atomic_bool*)>
    queryOverrideForTesting;
  std::function<UsnReadResult(
    const std::filesystem::path&, const dedup::UsnCheckpoint&, const dedup::UsnReadOptions&)>
    readOverrideForTesting;
  std::function<UsnResolveResult(
    const std::filesystem::path&, const dedup::VolumeFileId&, const std::atomic_bool*)>
    resolveOverrideForTesting;
};

struct BoundedUsnRequest final
{
  enum class Kind : std::uint8_t
  {
    Query,
    ReadSince,
    ResolvePathByFileId,
  };

  Kind kind = Kind::Query;
  std::filesystem::path path;
  dedup::UsnCheckpoint checkpoint;
  dedup::UsnReadOptions readOptions;
  dedup::VolumeFileId identity;
};

[[nodiscard]] BoundedUsnRequest makeUsnQueryRequest(std::filesystem::path path);
[[nodiscard]] BoundedUsnRequest makeUsnReadRequest(
  std::filesystem::path path, dedup::UsnCheckpoint checkpoint, dedup::UsnReadOptions options);
[[nodiscard]] BoundedUsnRequest
  makeUsnResolveRequest(std::filesystem::path path, const dedup::VolumeFileId& identity);

[[nodiscard]] BoundedUsnResult executeScheduledUsn(
  const std::shared_ptr<dedup::WorkScheduler>& scheduler,
  const std::shared_ptr<dedup::OperationHandleBudget>& handleBudget,
  qsizetype scopeIndex,
  BoundedUsnOptions options,
  BoundedUsnRequest request);

}  // namespace scan_internal
