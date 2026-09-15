#pragma once

#include "SourceVolumeHealthHelperProtocol.h"

#include <QtCore/QString>

#include <atomic>
#include <utility>

namespace dedup {

class SourceVolumeHealthHelperClient final
{
public:
  struct Options final
  {
    QString helperPath;
    qint64 startTimeoutMs = kSourceVolumeHealthHelperStartTimeoutMs;
    qint64 cancellationGraceMs = kSourceVolumeHealthHelperCancellationGraceMs;
    qint64 wallTimeoutMs = kSourceVolumeHealthHelperTimeoutMs;
  };

  struct Result final
  {
    bool success = false;
    bool cancelled = false;
    bool timedOut = false;
    bool helperFailed = false;
    qint64 helperProcessId = 0;
    QString errorMessage;
    SourceVolumeHealthProbeResult probe;
  };

  SourceVolumeHealthHelperClient() = default;
  explicit SourceVolumeHealthHelperClient(Options options) : m_options(std::move(options)) {}

  [[nodiscard]] Result run(
    const QStringList& locators, const std::atomic_bool* cancellationToken = nullptr) const;

private:
  Options m_options;
};

}  // namespace dedup
