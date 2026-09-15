#pragma once

#include "CloudFileWorkerProtocol.h"
#include <atomic>
#include <functional>

namespace dedup {

class CloudFileWorkerClient final
{
public:
  struct Options final
  {
    QString helperPath;
    qint64 noProgressTimeoutMs = 30'000;
    qint64 cancellationGraceMs = 200;
  };
  using ProgressCallback = std::function<void(const CloudFileProgress&)>;
  // Return false to cancel delivery (for example after durable lease invalidation).
  using DirectoryBatchCallback = std::function<bool(const QVector<NativeDirectoryEntry>&)>;

  CloudFileWorkerClient() = default;
  explicit CloudFileWorkerClient(Options options) : m_options(std::move(options)) {}
  [[nodiscard]] CloudFileWorkerResult run(
    const InspectedFile& authorizedRoot, const CloudFileWorkerRequest& request,
    const std::atomic_bool* cancellationToken = nullptr,
    const ProgressCallback& onProgress = {},
    const DirectoryBatchCallback& onDirectoryBatch = {},
    const std::function<bool()>& cancellationObserver = {}) const;

  // Nonblocking; never causes native source filesystem I/O. Useful for retry admission.
  [[nodiscard]] static bool available();

private:
  Options m_options;
};

} // namespace dedup
