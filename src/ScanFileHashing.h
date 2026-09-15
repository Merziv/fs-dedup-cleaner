#pragma once

// Content hashing of authorized, handle-pinned scan candidates.

#include "FileIdentity.h"
#include "FileIdentityQt.h"
#include "OperationHandleBudget.h"
#include "ScanTypes.h"
#include "ScopeAuthorization.h"
#include "WorkScheduler.h"

#include <QtCore/QByteArray>
#include <QtCore/QSize>
#include <QtCore/QString>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>

namespace scan_internal {

// Keep hash reads at one MiB so the actual queued/read-buffer charge remains small and passive
// telemetry retains enough samples to judge short, mixed-device scans without inflating I/O tail
// latency.
inline constexpr std::uint64_t kHashReadChunkBytes = 1ULL * 1024ULL * 1024ULL;

// True for native read errors that indicate media, device, or transport failure.
[[nodiscard]] bool nativeReadErrorIndicatesDeviceFailure(std::uint32_t nativeError) noexcept;

struct HashTask
{
  bool cloudBacked = false;
  QString cloudAttemptToken;
  // Monotonic replay admission order within this bounded scan slot.  Metadata
  // validation may finish out of order, but hard-link canonical selection
  // must remain a property of the deterministic schedule rather than native
  // I/O timing.
  qint64 identityAdmissionSequence = -1;
  qint64 durableJobId = 0;
  int checkedGenerationAtLease = 0;
  bool checkedGenerationAtLeaseKnown = false;
  bool membershipPresentAtLease = false;
  QByteArray cacheValidationRequeuePathKey;
  QString path;
  QByteArray pathKey;
  QString volumeKey;
  dedup::MediaType mediaType = dedup::MediaType::Photo;
  qint64 sizeBytes = 0;
  qint64 createdMs = 0;
  qint64 modifiedMs = 0;
  qint64 accessedMs = 0;
  qint64 oldestMs = 0;
  qint64 newestMs = 0;
  dedup::PhysicalFileIdentity identity;
  dedup::PhysicalFileIdentity parentIdentity;
  std::filesystem::path relativePath;
  int sourceScopeIndex = -1;
};

struct CoherentHashOutcome final
{
  QByteArray digest;
  QSize imageSize;
  QString errorMessage;
  bool cancelled = false;
  bool contentSnapshotChanged = false;
  bool authorizationInvalidated = false;
};

[[nodiscard]] CoherentHashOutcome hashAuthorizedFile(
  const HashTask& task,
  const std::shared_ptr<const dedup::ScopeAuthorizationSnapshot>& authorizationSnapshot,
  dedup::AuthorizedPath& authorizedPath,
  const dedup::OperationHandleBudget::Lease& revalidationHeadroom,
  const std::shared_ptr<dedup::WorkScheduler>& workScheduler,
  const QString& deviceKey,
  const std::atomic_bool* cancelRequested,
  const std::function<void(const QString&)>& afterFirstHashChunk,
  const std::function<void()>& peakHandleObserver);

}  // namespace scan_internal
