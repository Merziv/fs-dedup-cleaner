#pragma once

#include "ScanWorker.h"

#include <atomic>
#include <initializer_list>
#include <memory>

class DbWriteCoordinator;

class ShutdownCoordinator final
{
public:
  ShutdownCoordinator() = delete;

  static void cancel(
    const std::shared_ptr<ScanControl>& scanControl,
    std::initializer_list<std::shared_ptr<std::atomic_bool>> cancellationTokens);
  static void stopWriter(std::shared_ptr<DbWriteCoordinator>* coordinator);
};
