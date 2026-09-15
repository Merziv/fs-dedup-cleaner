#pragma once

#include <QtCore/QString>
#include <cstdint>

namespace dedup {

enum class OperationErrorDomain : std::uint8_t
{
  Startup,
  Database,
  Scan,
  Scope,
  Maintenance,
  Trash,
  Thumbnail,
  Shutdown,
};

enum class OperationErrorCode : std::uint8_t
{
  None,
  Cancelled,
  InvalidInput,
  Unavailable,
  Saturated,
  OpenFailed,
  QueryFailed,
  WriteFailed,
  Timeout,
  ProtocolViolation,
  UnsafeState,
  InternalFailure,
};

struct OperationError final
{
  OperationErrorDomain domain = OperationErrorDomain::Startup;
  OperationErrorCode code = OperationErrorCode::None;
  QString operationId;
  QString message;
  bool retryable = false;
};

}  // namespace dedup
