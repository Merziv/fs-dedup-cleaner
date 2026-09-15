#pragma once

#include <QtCore/QString>
#include <QtCore/QtGlobal>
#include <atomic>
#include <memory>

namespace dedup {

struct OperationContext
{
  QString operationId;
  quint64 dataEpoch = 0;
  std::shared_ptr<std::atomic_bool> cancellationToken;

  [[nodiscard]] bool cancellationRequested() const noexcept
  {
    return cancellationToken != nullptr && cancellationToken->load(std::memory_order_acquire);
  }
};

}  // namespace dedup
