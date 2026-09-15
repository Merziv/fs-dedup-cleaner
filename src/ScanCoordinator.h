#pragma once

#include "ScanWorker.h"

#include <QtCore/QFuture>
#include <functional>

class ScanCoordinator final
{
public:
  using ProgressCallback = std::function<void(const ScanProgress&)>;

  ScanCoordinator() = delete;

  [[nodiscard]] static QFuture<ScanResult> start(
    ScanRequest request, std::shared_ptr<ScanControl> control, ProgressCallback progressCallback);
  [[nodiscard]] static bool cancel(const std::shared_ptr<ScanControl>& control);
  static void pause(const std::shared_ptr<ScanControl>& control);
  static void resume(const std::shared_ptr<ScanControl>& control);
};
