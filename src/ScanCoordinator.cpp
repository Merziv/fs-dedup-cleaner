#include "ScanCoordinator.h"

#include "Diagnostics.h"

#include <QtConcurrent/QtConcurrentRun>
#include <QtCore/QDebug>
#include <QtCore/QMutexLocker>
#include <QtCore/QScopeGuard>
#include <QtCore/QThreadPool>
#include <utility>

QFuture<ScanResult> ScanCoordinator::start(
  ScanRequest request, std::shared_ptr<ScanControl> control, ProgressCallback progressCallback)
{
  return QtConcurrent::run([request = std::move(request),
                            control = std::move(control),
                            progressCallback = std::move(progressCallback)]() mutable {
    // A scan parks this global-pool thread for hours; give the slot back so
    // UI-adjacent QtConcurrent jobs do not queue behind it.
    QThreadPool::globalInstance()->releaseThread();
    const auto reservePoolThread =
      qScopeGuard([]() { QThreadPool::globalInstance()->reserveThread(); });
    dedup::diagnostics::OperationScope operation(request.context.operationId);
    qCInfo(dedup::diagnostics::scan)
      << "Scan worker started" << request.scopes.size() << request.excludedScopes.size();
    ScanResult result;
    if (control == nullptr)
    {
      result.errorMessage = QStringLiteral("Scan control is unavailable.");
      result.terminationReason = dedup::ScanTerminationReason::Error;
    }
    else
    {
      // QtConcurrent would store an escaped exception and rethrow it from
      // m_scanWatcher.result() on the GUI thread, terminating the process
      // after hours of scanning. Report it as a failed scan instead.
      try
      {
        result = ScanWorker::run(request, progressCallback, control);
      }
      catch (const std::exception& error)
      {
        result = ScanResult{};
        result.errorMessage =
          QStringLiteral("The scan worker failed: %1").arg(QString::fromUtf8(error.what()));
        result.terminationReason = dedup::ScanTerminationReason::Error;
        qCCritical(dedup::diagnostics::scan).noquote() << result.errorMessage;
      }
      catch (...)
      {
        result = ScanResult{};
        result.errorMessage = QStringLiteral("The scan worker failed with an unknown exception.");
        result.terminationReason = dedup::ScanTerminationReason::Error;
        qCCritical(dedup::diagnostics::scan).noquote() << result.errorMessage;
      }
    }
    result.operationId = request.context.operationId;
    result.dataEpoch = request.context.dataEpoch;
    qCInfo(dedup::diagnostics::scan)
      << "Scan worker stopped" << result.cancelled << result.processed << result.total
      << result.skippedCloudFiles << result.skippedUnreadableFiles << result.skippedDirectories
      << result.skippedInvalidEntries
      << "termination=" << static_cast<int>(result.terminationReason)
      << "cancellation-origin=" << static_cast<int>(result.cancellationOrigin)
      << (result.errorMessage.isEmpty() ? QStringLiteral("no-error") : result.errorMessage);
    return result;
  });
}

bool ScanCoordinator::cancel(const std::shared_ptr<ScanControl>& control)
{
  if (control == nullptr)
  {
    return false;
  }
  return control->requestCancellation(dedup::ScanCancellationOrigin::User);
}

void ScanCoordinator::pause(const std::shared_ptr<ScanControl>& control)
{
  if (control == nullptr)
  {
    return;
  }
  QMutexLocker locker(&control->pauseMutex);
  control->pauseRequested.store(true, std::memory_order_release);
  control->pauseCondition.wakeAll();
}

void ScanCoordinator::resume(const std::shared_ptr<ScanControl>& control)
{
  if (control == nullptr)
  {
    return;
  }
  QMutexLocker locker(&control->pauseMutex);
  control->pauseRequested.store(false, std::memory_order_release);
  control->pauseCondition.wakeAll();
}
