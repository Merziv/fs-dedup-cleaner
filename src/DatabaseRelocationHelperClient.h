#pragma once

#include "DatabaseRelocationHelperProtocol.h"

#include <QtCore/QByteArray>
#include <QtCore/QString>
#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <utility>

namespace dedup {

class DatabaseRelocationHelperClient final
{
public:
  enum class ErrorCode : std::uint8_t
  {
    None,
    Cancelled,
    InvalidRequest,
    HelperMissing,
    ProcessLaunch,
    JobPolicy,
    InputWrite,
    OutputRead,
    Protocol,
    TimedOut,
    ResourceLimit,
    ProcessCrashed,
    UnexpectedExit,
    OperationFailed,
  };

  struct Options
  {
    QString helperPath;
    // These options may shorten the policy for deterministic tests, but can
    // never extend the production limits enforced by the client.
    qint64 startTimeoutMs = kDatabaseRelocationHelperStartTimeoutMs;
    qint64 cancellationGraceMs = kDatabaseRelocationHelperCancellationGraceMs;
    qint64 validationWallTimeoutMs = kDatabaseRelocationHelperValidationWallTimeoutMs;
    qint64 copyDeadlineCapMs = kDatabaseRelocationHelperCopyDeadlineCapMs;
  };

  struct Result
  {
    bool success = false;
    bool cancelled = false;
    bool helperFailed = false;
    ErrorCode errorCode = ErrorCode::None;
    int exitCode = -1;
    QString errorMessage;
    QString exceededLimit;
    QByteArray standardError;
    std::optional<DatabaseRelocationHelperEvent> finalEvent;
  };

  DatabaseRelocationHelperClient() = default;
  explicit DatabaseRelocationHelperClient(Options options) : m_options(std::move(options))
  {}

  [[nodiscard]] Result run(
    const DatabaseRelocationHelperRequest& request,
    const std::atomic_bool* cancellationToken = nullptr,
    const std::function<void(const DatabaseRelocationHelperEvent&)>& progressCallback = {}) const;

private:
  Options m_options;
};

}  // namespace dedup
