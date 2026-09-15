#include "ShutdownCoordinator.h"

#include "DbWriteCoordinator.h"
#include "Diagnostics.h"
#include "ScanCoordinator.h"

#include <QtCore/QDebug>
#include <chrono>

void ShutdownCoordinator::cancel(
  const std::shared_ptr<ScanControl>& scanControl,
  const std::initializer_list<std::shared_ptr<std::atomic_bool>> cancellationTokens)
{
  if (scanControl != nullptr)
  {
    scanControl->requestShutdown();
  }
  for (const std::shared_ptr<std::atomic_bool>& token : cancellationTokens)
  {
    if (token != nullptr)
    {
      token->store(true, std::memory_order_release);
    }
  }
  qCInfo(dedup::diagnostics::scheduler) << "Asynchronous callback gates closed for shutdown";
}

void ShutdownCoordinator::stopWriter(std::shared_ptr<DbWriteCoordinator>* coordinator)
{
  if (coordinator == nullptr || *coordinator == nullptr)
  {
    return;
  }
  (*coordinator)->requestStop();
  static_cast<void>((*coordinator)->close());
  coordinator->reset();
}
